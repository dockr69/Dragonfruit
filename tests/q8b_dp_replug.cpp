/* Host scenarios for malum-kext/q8b_dp_aux and q8b_dp_replug against a model of the DP2 controller and of the
 * DP-to-HDMI converter's DPCD. Register offsets and DPCD addresses are literals on purpose.
 * Usage: q8b_dp_replug <scenario>; prints "<scenario> PASS" or FAIL lines. */
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "q8b_dp_replug.hpp"

using namespace malum::q8b_dp;

namespace {

int g_failures;
#define CHECK(c) ((c) ? void() : (void)(++g_failures, std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c)))

struct Model {
    std::map<uint32_t, uint32_t> reg[4];
    uint8_t dpcd[0x800]{};
    std::vector<uint8_t> fifo;
    size_t read_pos = 0;
    int writes = 0;        // register writes of any kind
    int link_writes = 0;
    uint32_t delayed_us = 0;
    std::vector<std::pair<uint32_t, uint8_t>> dpcd_log;  // address, first byte
    std::vector<uint32_t> state_log;                     // STATE_CTRL values
    std::string log;
    /* behaviour */
    bool aux_dead = false;
    int refuse = 0;              // this many transactions end in NACK_DEFER
    uint8_t want_level = 0x0;    // drive level the sink needs for clock recovery
    bool eq_fails = false;
    bool never_ready = false;

    uint32_t &at(Region r, uint32_t off) { return reg[static_cast<int>(r)][off]; }

    /* The state UEFI leaves: 4 lanes at HBR3, level 0x0a, trained, video running, monitor there. */
    Model() {
        at(Region::kGpio, 0) = 1u << 2;  // function edp_hot
        at(Region::kGpio, 4) = 1;
        at(Region::kAux, 0x30) = 1;      // AUX enabled
        at(Region::kLink, 0x00) = 0x02000001;
        at(Region::kLink, 0x08) = 3u << 4;
        at(Region::kLink, 0x40) = 1;
        want_level = 0x0a;
        dpcd[0x000] = 0x14;
        dpcd[0x001] = 0x1e;
        dpcd[0x002] = 0xc4;  // enhanced framing, TPS3, 4 lanes
        dpcd[0x003] = 0x81;  // TPS4, downspread
        dpcd[0x005] = 0x01;  // downstream port
        dpcd[0x100] = 0x1e;
        dpcd[0x101] = 0x84;
        for (int i = 0; i < 4; ++i) dpcd[0x103 + i] = 0x0a;
        dpcd[0x107] = 0x10;
        dpcd[0x108] = 0x01;
        dpcd[0x200] = 0x01;
        trained();
    }
    void trained() {
        dpcd[0x202] = 0x77;
        dpcd[0x203] = 0x77;
        dpcd[0x204] = 0x01;
    }
    void unplug() {
        at(Region::kGpio, 4) = 0;
        std::memset(dpcd + 0x100, 0, 0x10);
        std::memset(dpcd + 0x200, 0, 0x10);
        aux_dead = true;
    }
    void plug() {
        at(Region::kGpio, 4) = 1;
        aux_dead = false;
        dpcd[0x200] = 1;
    }

    void train_step() {
        const uint32_t state = at(Region::kLink, 0x04);
        const uint8_t pattern = dpcd[0x102] & 0x0f;
        if (!pattern) return;
        const uint32_t bit = pattern == 7 ? 8u : 1u << (pattern - 1);
        const bool driven = state == bit && dpcd[0x103] == want_level && dpcd[0x100] == 0x1e;
        if (!driven) return;
        uint8_t lane = 0x01;
        if (pattern != 1 && !eq_fails) lane = 0x07;
        dpcd[0x202] = dpcd[0x203] = static_cast<uint8_t>(lane | lane << 4);
        dpcd[0x204] = lane == 0x07;
    }

    void transaction() {
        uint32_t &status = at(Region::kAhb, 0x20);
        if (aux_dead) return;
        if (refuse > 0) {
            --refuse;
            status |= 1u << 12;
            return;
        }
        CHECK(fifo.size() >= 4);
        const bool read = fifo[0] & 0x10;
        const uint32_t addr = (fifo[0] & 0x0fu) << 16 | fifo[1] << 8 | fifo[2];
        const uint32_t len = fifo[3] + 1u;
        CHECK(len <= 16 && addr + len <= sizeof(dpcd));
        if (read) {
            CHECK(fifo.size() == 4);
            train_step();
            fifo.assign(dpcd + addr, dpcd + addr + len);
        } else {
            CHECK(fifo.size() == 4 + len);
            std::memcpy(dpcd + addr, fifo.data() + 4, len);
            dpcd_log.emplace_back(addr, fifo[4]);
        }
        status |= 1u << 3;
    }
};

uint32_t rd(void *ctx, Region r, uint32_t off) {
    auto &m = *static_cast<Model *>(ctx);
    if (r == Region::kAux && off == 0x34 && !m.fifo.empty()) {
        if (m.read_pos == 0) {
            ++m.read_pos;
            return 0xdeadbeef;  // the first word is not data
        }
        const uint32_t i = static_cast<uint32_t>(m.read_pos++ - 1);
        return i < m.fifo.size() ? static_cast<uint32_t>(m.fifo[i]) << 8 | i << 16 : 0xff0000u;
    }
    if (r == Region::kLink && off == 0x40) {
        const uint32_t state = m.at(Region::kLink, 0x04);
        const uint32_t video = !m.never_ready && (state == 0x80 || state == 0) ? 1u : 0u;
        return video | (state & 0xf) << 3;
    }
    return m.at(r, off);
}

void wr(void *ctx, Region r, uint32_t off, uint32_t v) {
    auto &m = *static_cast<Model *>(ctx);
    ++m.writes;
    CHECK(r != Region::kGpio);
    if (r == Region::kLink) ++m.link_writes;
    if (r == Region::kAux && off == 0x34) {
        if (v & 1) {
            m.read_pos = 0;
            return;
        }
        if (v & 0x80000000u) m.fifo.clear();
        m.fifo.push_back(static_cast<uint8_t>(v >> 8));
        return;
    }
    if (r == Region::kAhb && (off == 0x20 || off == 0x24)) {
        /* status n, its ack n+1, its mask n+2 */
        uint32_t &s = m.at(r, off);
        uint32_t acked = 0, masks = 0;
        for (uint32_t n = 0; n < 30; n += 3) {
            if (v & 1u << (n + 1)) acked |= 1u << n;
            masks |= 1u << (n + 2);
        }
        s = (s & ~masks & ~acked) | (v & masks);
        return;
    }
    m.at(r, off) = v;
    if (r == Region::kAux && off == 0x38 && v & 0x200) m.transaction();
    if (r == Region::kLink && off == 0x04) {
        m.state_log.push_back(v);
        if (v == 0x100) m.at(Region::kAhb, 0x24) |= 1u << 3;
    }
}

void delay_us(void *ctx, uint32_t us) {
    static_cast<Model *>(ctx)->delayed_us += us;
}
void log_line(void *ctx, const char *fmt, uint32_t a, uint32_t b, uint32_t c) {
    char line[256];
    std::snprintf(line, sizeof(line), fmt, a, b, c);
    static_cast<Model *>(ctx)->log += line;
}
Bus bus(Model &m) { return {&m, rd, wr, delay_us, log_line}; }

bool logged(const Model &m, const char *s) { return m.log.find(s) != std::string::npos; }

void run(Model &m, Watch &w, int ticks) {
    for (int i = 0; i < ticks; ++i) tick(bus(m), w);
}

void aux_read_write() {
    Model m;
    uint8_t d[16]{};
    CHECK(dpcd_read(bus(m), 0x100, d, 2) == Aux::kOk);
    CHECK(d[0] == 0x1e && d[1] == 0x84);
    const uint8_t v[2] = {0x55, 0x66};
    CHECK(dpcd_write(bus(m), 0x600, v, 2) == Aux::kOk);
    CHECK(m.dpcd[0x600] == 0x55 && m.dpcd[0x601] == 0x66);
    CHECK(m.at(Region::kAhb, 0x20) == 0);  // nothing left pending, masks as found
}

void aux_failures_are_bounded() {
    Model m;
    uint8_t d[16]{};
    m.refuse = 2;
    CHECK(dpcd_read(bus(m), 0x100, d, 1) == Aux::kOk);
    m.refuse = 100;
    CHECK(dpcd_read(bus(m), 0x100, d, 1) == Aux::kRefused);
    CHECK(100 - m.refuse == 7);
    m.refuse = 0;
    m.aux_dead = true;
    m.delayed_us = 0;
    CHECK(dpcd_read(bus(m), 0x100, d, 1) == Aux::kTimeout);
    CHECK(m.delayed_us >= 7 * 10000u && m.delayed_us < 200000u);
    const int before = m.writes;
    CHECK(dpcd_read(bus(m), 0x100, d, 17) == Aux::kBadArgument);
    CHECK(dpcd_read(bus(m), 0x100000, d, 1) == Aux::kBadArgument);
    m.at(Region::kAux, 0x30) = 0;
    CHECK(dpcd_read(bus(m), 0x100, d, 1) == Aux::kOff);
    CHECK(m.writes == before);
}

Snapshot uefi_snapshot() {
    return {true, 0x14, 0xc4, 0x81, 0x01, 0x1e, 0x84, {0x0a, 0x0a, 0x0a, 0x0a}, {0x10, 0x01}, 0};
}

void retrain_sequence() {
    Model m;
    m.unplug();
    m.plug();
    CHECK(retrain(bus(m), uefi_snapshot()) == Train::kOk);
    CHECK(m.dpcd[0x100] == 0x1e && m.dpcd[0x101] == 0x84 && m.dpcd[0x102] == 0);
    CHECK(m.dpcd[0x600] == 1);
    CHECK((m.state_log == std::vector<uint32_t>{0x100, 0, 0x1, 0, 0x8, 0, 0x80}));
    std::vector<uint8_t> patterns;
    for (const auto &w : m.dpcd_log)
        if (w.first == 0x102) patterns.push_back(w.second);
    CHECK((patterns == std::vector<uint8_t>{0x21, 0x07, 0x00}));
    CHECK(m.at(Region::kLink, 0x00) == 0x02000001);
    CHECK(logged(m, "clock recovery ok") && logged(m, "equalisation ok") && logged(m, "video"));
}

void retrain_tps_follows_caps() {
    Model m;
    Snapshot s = uefi_snapshot();
    s.caps3 = 0x01;
    CHECK(retrain(bus(m), s) == Train::kOk);
    CHECK((m.state_log == std::vector<uint32_t>{0x100, 0, 0x1, 0, 0x4, 0, 0x80}));
    m.state_log.clear();
    s.caps2 = 0x84;
    CHECK(retrain(bus(m), s) == Train::kOk);
    CHECK((m.state_log == std::vector<uint32_t>{0x100, 0, 0x1, 0, 0x2, 0, 0x80}));
}

/* Whatever fails, the pattern is cleared and the controller sends video again. */
void check_restored(Model &m) {
    CHECK(m.dpcd[0x102] == 0);
    CHECK(m.at(Region::kLink, 0x04) == 0x80);
}

void retrain_failures() {
    {
        Model m;
        m.unplug();
        m.plug();
        m.want_level = 0x01;
        m.dpcd[0x206] = m.dpcd[0x207] = 0x11;
        CHECK(retrain(bus(m), uefi_snapshot()) == Train::kClockRecovery);
        CHECK(logged(m, "asks for drive levels 0x11 0x11"));
        check_restored(m);
    }
    {
        Model m;
        m.unplug();
        m.plug();
        m.eq_fails = true;
        CHECK(retrain(bus(m), uefi_snapshot()) == Train::kEqualisation);
        check_restored(m);
    }
    {
        Model m;
        m.aux_dead = true;
        CHECK(retrain(bus(m), uefi_snapshot()) == Train::kAux);
        CHECK(m.link_writes == 0);
    }
    {
        Model m;
        m.never_ready = true;
        CHECK(retrain(bus(m), uefi_snapshot()) == Train::kNoVideo);
        check_restored(m);
    }
    {
        Model m;
        m.at(Region::kLink, 0x00) = 0;
        CHECK(retrain(bus(m), uefi_snapshot()) == Train::kLinkOff);
        CHECK(m.writes == 0);
        CHECK(retrain(bus(m), Snapshot{}) == Train::kNoSnapshot);
        CHECK(m.writes == 0);
    }
}

void watch_takes_snapshot_and_stays_quiet() {
    Model m;
    Watch w;
    w.mode = Mode::kRetrain;
    run(m, w, 40);
    CHECK(w.snap.valid && w.snap.bw == 0x1e && w.snap.lanes == 0x84 && w.snap.lane_set[0] == 0x0a);
    CHECK(m.link_writes == 0 && m.dpcd_log.empty());
    CHECK(logged(m, "snapshot"));
    const size_t size = m.log.size();
    run(m, w, 40);
    CHECK(m.log.size() == size);  // only changes are logged
}

void watch_without_trained_link_has_no_snapshot() {
    Model m;
    std::memset(m.dpcd + 0x100, 0, 0x10);
    std::memset(m.dpcd + 0x202, 0, 3);
    Watch w;
    w.mode = Mode::kRetrain;
    run(m, w, 10);
    m.at(Region::kGpio, 4) = 0;
    run(m, w, 3);
    m.at(Region::kGpio, 4) = 1;
    run(m, w, 30);
    CHECK(!w.snap.valid);
    CHECK(m.link_writes == 0 && m.dpcd_log.empty());
    CHECK(logged(m, "no snapshot: rate code 0x00") && logged(m, "nothing to train from"));
    CHECK(m.log.find("no snapshot: rate") == m.log.rfind("no snapshot: rate"));
}

void watch_mode_never_writes_the_link() {
    Model m;
    Watch w;
    run(m, w, 6);
    m.unplug();
    run(m, w, 6);
    m.plug();
    run(m, w, 30);
    CHECK(m.link_writes == 0 && m.dpcd_log.empty());
    CHECK(logged(m, "HPD pin 1 -> 0") && logged(m, "HPD pin 0 -> 1") && logged(m, "would retrain"));
}

void watch_retrains_after_replug() {
    Model m;
    Watch w;
    w.mode = Mode::kRetrain;
    run(m, w, 6);
    m.unplug();
    run(m, w, 45);
    CHECK(m.link_writes == 0);
    m.plug();
    run(m, w, 6);
    CHECK(m.dpcd[0x202] == 0x77 && m.dpcd[0x204] == 1);
    CHECK(logged(m, "retrain ok"));
    const int writes = m.link_writes;
    run(m, w, 40);
    CHECK(m.link_writes == writes);  // once
}

/* The converter may keep its hot-plug line up and only say through DPCD that the monitor went. */
void watch_retrains_on_sink_count() {
    Model m;
    Watch w;
    w.mode = Mode::kRetrain;
    run(m, w, 6);
    m.dpcd[0x200] = 0;
    run(m, w, 10);
    CHECK(m.link_writes == 0);
    m.dpcd[0x200] = 1;
    run(m, w, 6);
    CHECK(logged(m, "retrain ok"));
}

void watch_retrains_a_lost_link_and_gives_up() {
    Model m;
    Watch w;
    w.mode = Mode::kRetrain;
    run(m, w, 6);
    m.want_level = 0x01;
    std::memset(m.dpcd + 0x202, 0, 3);
    run(m, w, 200);
    int tries = 0;
    for (size_t at = 0; (at = m.log.find("retrain failed", at)) != std::string::npos; ++at) ++tries;
    CHECK(tries == 3);
    CHECK(logged(m, "giving up"));
    check_restored(m);
    /* a new plug starts over */
    m.want_level = 0x0a;
    m.unplug();
    run(m, w, 45);
    m.plug();
    run(m, w, 6);
    CHECK(logged(m, "retrain ok"));
}

} // namespace

int main(int argc, char **argv) {
    const std::map<std::string, void (*)()> all = {
        {"aux_read_write", aux_read_write},
        {"aux_failures_are_bounded", aux_failures_are_bounded},
        {"retrain_sequence", retrain_sequence},
        {"retrain_tps_follows_caps", retrain_tps_follows_caps},
        {"retrain_failures", retrain_failures},
        {"watch_takes_snapshot_and_stays_quiet", watch_takes_snapshot_and_stays_quiet},
        {"watch_without_trained_link_has_no_snapshot", watch_without_trained_link_has_no_snapshot},
        {"watch_mode_never_writes_the_link", watch_mode_never_writes_the_link},
        {"watch_retrains_after_replug", watch_retrains_after_replug},
        {"watch_retrains_on_sink_count", watch_retrains_on_sink_count},
        {"watch_retrains_a_lost_link_and_gives_up", watch_retrains_a_lost_link_and_gives_up},
    };
    const auto it = argc == 2 ? all.find(argv[1]) : all.end();
    if (it == all.end()) return 2;
    it->second();
    if (!g_failures) std::printf("%s PASS\n", argv[1]);
    return g_failures ? 1 : 0;
}
