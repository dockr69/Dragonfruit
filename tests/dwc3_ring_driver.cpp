// dwc3_dev with several requests per bulk endpoint (Env::queue, boot arg malum_usb_queue) against a model of the
// controller's side of a TRB ring: it owns a TRB while HWO is set, follows Link TRBs, continues a chain, and
// rejects StartTransfer on a running transfer, UpdateTransfer or EndTransfer without one, a driver write to a TRB
// it owns, and any cache maintenance on the ring (tests/test_q8b_usb.py TestDwc3Ring).
#include "dwc3_dev.hpp"
#include "usb_epq.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace malum;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                          \
            return false;                                                                                    \
        }                                                                                                    \
    } while (0)

namespace {

constexpr uint32_t DCTL = 0xc704, DSTS = 0xc70c, GEVNTCOUNT = 0xc40c;
constexpr uint32_t kRunStop = 1u << 31, kCsftrst = 1u << 30, kCmdAct = 1u << 10;
constexpr uint32_t kHwo = 1u << 0, kLst = 1u << 1, kChn = 1u << 2, kCsp = 1u << 3, kIsp = 1u << 10, kIoc = 1u << 11;
constexpr uint64_t kDmaPa = 0x80000000ull, kRingPa = 0x88000000ull;

struct Hw {
    bool running;
    uint64_t next; /* the TRB the controller looks at */
    uint32_t end_wait;
    bool ended; /* EndTransfer seen, the next StartTransfer must have waited */
    std::map<uint32_t, std::array<uint32_t, 4>> owned; /* ring index -> TRB as handed over */
};

struct Cmd {
    uint32_t phys, code, par0, par1, resource;
};

struct Moved {
    uint32_t phys;
    uint64_t dma;
    uint32_t bytes;
};

struct Done {
    uint32_t addr, actual, ticket;
    bool ok;
};

std::map<uint32_t, uint32_t> g_core, g_qs;
Hw g_hw_ep[32];
std::vector<Cmd> g_cmds;
std::vector<Moved> g_wire;
std::vector<Done> g_done;
std::vector<std::string> g_bad; /* broken rules */
std::vector<std::string> g_log; /* EndTransfer, SetStall and RUN_STOP clear, in order */
uint32_t g_evt_pos = 0, g_evt_pending = 0;
int g_fail_update = -1; /* physical endpoint whose next UpdateTransfer reports an error */
alignas(4096) uint8_t g_dma[dwc3::kDmaBytes];
alignas(4096) uint8_t g_ring[dwc3::kRingAreaBytes];
void (*g_complete_hook)(const Done &) = nullptr;

void bad(const char *what, uint32_t phys) {
    g_bad.push_back(std::string(what) + " on physical endpoint " + std::to_string(phys));
}

std::array<uint32_t, 4> ring_trb(uint32_t phys, uint32_t i) {
    std::array<uint32_t, 4> t{};
    std::memcpy(t.data(), g_ring + phys * dwc3::kRingStride + 16u * i, 16);
    return t;
}
void check_owned(uint32_t phys) {
    for (const auto &[i, t] : g_hw_ep[phys].owned)
        if (ring_trb(phys, i) != t) bad("the driver wrote a TRB the controller owns", phys);
}
void take_ownership(uint32_t phys) {
    for (uint32_t i = 0; i < dwc3::kRingTrbs; ++i)
        if (ring_trb(phys, i)[3] & kHwo) g_hw_ep[phys].owned[i] = ring_trb(phys, i);
}

uint32_t core_rd(uint32_t off) noexcept {
    if (off == GEVNTCOUNT) return g_evt_pending;
    if (off == DSTS) {
        const bool halted = !(g_core[DCTL] & kRunStop) && g_evt_pending == 0;
        return (g_core[DSTS] & ~(1u << 22)) | (halted ? (1u << 22) : 0u);
    }
    return g_core[off];
}

void command(uint32_t phys, uint32_t &v) {
    const uint32_t base = 0xc800u + 0x10u * phys, code = v & 0xfu, resource = (v >> 16) & 0x7fu;
    Hw &h = g_hw_ep[phys];
    g_cmds.push_back({phys, code, g_core[base + 8u], g_core[base + 4u], resource});
    v &= ~(kCmdAct | (0xfu << 12));
    if (code == 4u) g_log.push_back("stall " + std::to_string(phys));
    if (phys < 2u) return; /* endpoint 0 is tests/dwc3_dev_driver.cpp's */
    if (code == 6u) {
        const uint64_t at = static_cast<uint64_t>(g_core[base + 8u]) << 32 | g_core[base + 4u];
        if (h.running) bad("StartTransfer on a running transfer", phys);
        if (h.ended && h.end_wait < 100u) bad("StartTransfer without the EndTransfer wait", phys);
        h = Hw{true, at, 0, false, {}};
        v = (v & ~(0x7fu << 16)) | ((phys + 1u) << 16);
        if (at >= kRingPa && at < kRingPa + sizeof(g_ring)) take_ownership(phys);
    } else if (code == 7u) {
        if (!h.running) bad("UpdateTransfer without a transfer", phys);
        if (resource != phys + 1u) bad("UpdateTransfer names the wrong resource", phys);
        check_owned(phys);
        if (g_fail_update == static_cast<int>(phys)) {
            g_fail_update = -1;
            v |= 1u << 12;
        } else {
            take_ownership(phys);
        }
    } else if (code == 8u) {
        if (!h.running) bad("EndTransfer without a transfer", phys);
        if (resource != phys + 1u) bad("EndTransfer names the wrong resource", phys);
        g_log.push_back("end " + std::to_string(phys));
        h.running = false;
        h.ended = true;
        h.end_wait = 0;
        h.owned.clear();
    }
}

void core_wr(uint32_t off, uint32_t v) noexcept {
    if (off == DCTL && (v & kCsftrst)) v &= ~kCsftrst;
    if (off == DCTL && (g_core[DCTL] & kRunStop) && !(v & kRunStop)) g_log.push_back("stop");
    if (off == 0xc400u) g_evt_pos = 0;
    if (off == GEVNTCOUNT) {
        g_evt_pending -= v;
        g_evt_pos = (g_evt_pos + v) % 4096u;
        return;
    }
    if (off >= 0xc800u && off < 0xca00u && (off & 0xfu) == 0xcu) command((off - 0xc80cu) / 0x10u, v);
    g_core[off] = v;
}
uint32_t qs_rd(uint32_t off) noexcept {
    return g_qs[off];
}
void qs_wr(uint32_t off, uint32_t v) noexcept {
    g_qs[off] = v;
}
void sync(void *va, uint32_t len) noexcept {
    const uint8_t *p = static_cast<uint8_t *>(va);
    if (p < g_ring + sizeof(g_ring) && p + len > g_ring) bad("cache maintenance on the ring", 0);
}
void nop() noexcept {}
void delay_us(uint32_t us) noexcept {
    for (Hw &h : g_hw_ep)
        h.end_wait += us;
}

void inject(uint32_t raw) {
    std::memcpy(g_dma + (g_evt_pos + g_evt_pending) % 4096u, &raw, 4);
    g_evt_pending += 4;
}
constexpr uint32_t dev_event(uint32_t type) {
    return 1u | (type << 8);
}
constexpr uint32_t ep_event(uint32_t phys, uint32_t type, uint32_t status = 0) {
    return (phys << 1) | (type << 6) | (status << 12);
}
constexpr uint32_t in_progress(uint32_t phys, uint32_t status = 0) {
    return ep_event(phys, 2, status);
}

/* The controller moves one request's data: on OUT the host sends `bytes` (short or zero-length ends the TRB), on IN
 * the TRBs of one chain go out. false: not running, or the next TRB is not the controller's. An IOC or ISP/IMI
 * completion leaves an XferInProgress event unless `event` is false. */
bool hw_move(uint32_t phys, uint32_t bytes = 0xffffffffu, bool event = true) {
    Hw &h = g_hw_ep[phys];
    if (!h.running) return false;
    bool notify = false;
    for (uint32_t links = 0;;) {
        const uint64_t off = h.next - kRingPa - phys * dwc3::kRingStride;
        if (h.next < kRingPa || off >= dwc3::kRingStride || off % 16u) {
            bad("the controller left its ring", phys);
            return false;
        }
        const uint32_t i = static_cast<uint32_t>(off / 16u);
        std::array<uint32_t, 4> t = ring_trb(phys, i);
        if (!(t[3] & kHwo)) return false;
        if (((t[3] >> 4) & 0x3fu) == 8u) { /* Link TRB: never written back */
            h.next = static_cast<uint64_t>(t[1]) << 32 | t[0];
            if (++links > 1u) {
                bad("Link TRBs in a circle", phys);
                return false;
            }
            continue;
        }
        check_owned(phys);
        if (((t[3] >> 4) & 0x3fu) != 1u) bad("not a Normal TRB", phys);
        if (t[3] & kLst) bad("LST in a ring", phys);
        const uint32_t size = t[2] & 0xffffffu;
        const bool out = (phys & 1u) == 0u;
        const uint32_t moved = out && bytes < size ? bytes : size;
        if (out && moved < size && !(t[3] & kCsp)) bad("short packet without continue-on-short", phys);
        g_wire.push_back({phys, static_cast<uint64_t>(t[1]) << 32 | t[0], moved});
        t[2] = (t[2] & ~0xffffffu) | (size - moved);
        t[3] &= ~kHwo;
        std::memcpy(g_ring + phys * dwc3::kRingStride + 16u * i, t.data(), 16);
        h.owned.erase(i);
        h.next += 16u;
        notify |= (t[3] & kIoc) || (moved < size && (t[3] & kIsp));
        if (!(t[3] & kChn)) break;
    }
    if (notify && event) inject(in_progress(phys));
    return true;
}

dwc3::Env env(uint32_t queue) {
    dwc3::Env e{{core_rd, core_wr}, {qs_rd, qs_wr}, {g_dma, kDmaPa, sizeof(g_dma)}, sync, nop, nop, delay_us};
    e.queue = queue;
    e.ring = {g_ring, kRingPa, sizeof(g_ring)};
    return e;
}

usbdev_q8b::UsbHw g_hw{};

bool start(uint32_t queue, uint32_t speed = 0) {
    dwc3::Env e = env(queue);
    e.speed = speed;
    if (!dwc3::dev_init(e)) return false;
    g_hw = dwc3::dev_backend();
    g_hw.connect(true);
    g_core[DSTS] = speed;
    inject(dev_event(2));
    (void)dwc3::dev_poll();
    return g_hw.activate(0x81, 2, 512) && g_hw.activate(0x02, 2, 512); /* physical 3 (IN) and 4 (OUT) */
}

void poll() {
    (void)dwc3::dev_poll();
}
std::vector<Cmd> cmds(uint32_t phys, uint32_t code = 0) {
    std::vector<Cmd> out;
    for (const Cmd &c : g_cmds)
        if (c.phys == phys && (code == 0 || c.code == code)) out.push_back(c);
    return out;
}
uint64_t buf(uint32_t n) {
    return 0xa0000000ull + 0x10000ull * n;
}
size_t log_index(const std::string &s) {
    for (size_t i = 0; i < g_log.size(); ++i)
        if (g_log[i] == s) return i;
    return g_log.size();
}

/* The first request by StartTransfer, the rest by UpdateTransfer; the depth is the limit. Only bulk endpoints get
 * XferInProgress, without XferComplete; no TRB carries LST. */
bool queues_ahead() {
    CHECK(start(4));
    CHECK(g_hw.activate(0x83, 3, 16));
    CHECK(cmds(3, 1).size() == 1u && (cmds(3, 1)[0].par1 & 0x700u) == 0x200u);
    CHECK(cmds(4, 1).size() == 1u && (cmds(4, 1)[0].par1 & 0x700u) == 0x200u);
    CHECK((cmds(7, 1)[0].par1 & 0x700u) == 0x100u);
    for (uint32_t i = 0; i < 4u; ++i)
        CHECK(g_hw.queue(0x81, buf(i), 1000, false));
    CHECK(!g_hw.queue(0x81, buf(4), 1000, false));
    CHECK(cmds(3, 6).size() == 1u && cmds(3, 7).size() == 3u);
    for (uint32_t i = 0; i < 4u; ++i) {
        const auto t = ring_trb(3, i);
        CHECK(t[0] == static_cast<uint32_t>(buf(i)) && t[2] == 1000u);
        CHECK((t[3] & (kHwo | kIoc)) == (kHwo | kIoc) && !(t[3] & (kLst | kChn)));
    }
    const auto link = ring_trb(3, dwc3::kRingTrbs - 1u);
    CHECK(((link[3] >> 4) & 0x3fu) == 8u && (link[3] & kHwo) && link[0] == kRingPa + 3u * dwc3::kRingStride);
    /* interrupt endpoints stay as they were: one transfer, its TRB in the cached area */
    CHECK(g_hw.queue(0x83, buf(9), 16, false) && !g_hw.queue(0x83, buf(9), 16, false));
    CHECK(cmds(7, 6).size() == 1u && cmds(7, 6)[0].par1 < kRingPa);
    return true;
}

/* One event may stand for several finished TRBs, and later events for none: completions follow the TRBs, in
 * order. A TRB the controller still owns is not reported. */
bool completions_follow_the_trbs() {
    CHECK(start(4));
    for (uint32_t i = 0; i < 4u; ++i)
        CHECK(g_hw.queue(0x81, buf(i), 100 + i, false));
    inject(in_progress(3));
    poll();
    CHECK(g_done.empty());
    CHECK(hw_move(3, 0, false) && hw_move(3, 0, false) && hw_move(3, 0, true));
    poll();
    CHECK(g_done.size() == 3u);
    for (uint32_t i = 0; i < 3u; ++i)
        CHECK(g_done[i].addr == 0x81u && g_done[i].actual == 100u + i && g_done[i].ticket == i + 1u && g_done[i].ok);
    inject(in_progress(3));
    inject(in_progress(3));
    poll();
    CHECK(g_done.size() == 3u);
    CHECK(g_hw.queue(0x81, buf(4), 104, false));
    CHECK(hw_move(3) && hw_move(3));
    poll();
    CHECK(g_done.size() == 5u && g_done[4].ticket == 5u && g_done[4].actual == 104u);
    CHECK(cmds(3, 6).size() == 1u); /* one transfer all along, also after the ring ran empty */
    CHECK(g_hw.queue(0x81, buf(5), 105, false) && cmds(3, 7).size() == 5u);
    CHECK(hw_move(3));
    poll();
    CHECK(g_done.size() == 6u && g_done[5].actual == 105u);
    CHECK(g_hw.queue(0x81, buf(6), 106, false) && hw_move(3, 0, false));
    inject(in_progress(3, 1)); /* bus error */
    poll();
    CHECK(g_done.size() == 7u && !g_done[6].ok);
    return true;
}

/* Far more requests than the ring holds, the queue kept full. */
bool ring_wraps() {
    CHECK(start(4));
    uint32_t queued = 0, moved = 0;
    for (uint32_t i = 0; i < 4u; ++i, ++queued)
        CHECK(g_hw.queue(0x81, buf(queued), 1000, false));
    for (uint32_t round = 0; round < 200u; ++round) {
        const uint32_t n = 1u + round % 4u;
        for (uint32_t k = 0; k < n; ++k, ++moved)
            CHECK(hw_move(3));
        poll();
        CHECK(g_done.size() == moved && g_done.back().ticket == moved);
        for (uint32_t k = 0; k < n; ++k, ++queued)
            CHECK(g_hw.queue(0x81, buf(queued), 1000, false));
    }
    for (uint32_t i = 0; i < moved; ++i)
        CHECK(g_wire[i].dma == buf(i) && g_wire[i].bytes == 1000u);
    CHECK(cmds(3, 6).size() == 1u && cmds(3, 8).empty());
    return true;
}

/* Whole-packet IN requests chain a zero-length TRB; with 31 TRBs per ring the pairs also straddle the Link TRB. */
bool zlp_pairs_cross_the_link() {
    CHECK(start(4));
    uint32_t queued = 0, moved = 0;
    bool crossed = false;
    for (uint32_t i = 0; i < 4u; ++i, ++queued)
        CHECK(g_hw.queue(0x81, buf(queued), 1024, true));
    CHECK(!g_hw.queue(0x81, buf(99), 1024, true));
    for (; moved < 100u;) {
        const size_t before = g_wire.size();
        const uint64_t first = g_hw_ep[3].next;
        CHECK(hw_move(3));
        CHECK(g_wire.size() == before + 2u);
        CHECK(g_wire[before].dma == buf(moved) && g_wire[before].bytes == 1024u && g_wire[before + 1u].bytes == 0u);
        crossed |= first == kRingPa + 3u * dwc3::kRingStride + 30u * 16u;
        ++moved;
        poll();
        CHECK(g_done.size() == moved && g_done.back().actual == 1024u && g_done.back().ticket == moved);
        CHECK(g_hw.queue(0x81, buf(queued++), 1024, true));
    }
    CHECK(crossed);
    return true;
}

/* OUT TRBs take whole packets with CSP and ISP/IMI: a short or zero-length packet completes only its own TRB. */
bool short_out_packet_in_the_middle() {
    CHECK(start(4));
    for (uint32_t i = 0; i < 4u; ++i)
        CHECK(g_hw.queue(0x02, buf(i), 16000, false));
    for (uint32_t i = 0; i < 4u; ++i) {
        const auto t = ring_trb(4, i);
        CHECK(t[2] == 16384u && (t[3] & (kCsp | kIsp | kIoc)) == (kCsp | kIsp | kIoc) && !(t[3] & (kLst | kChn)));
    }
    CHECK(hw_move(4, 16000) && hw_move(4, 700) && hw_move(4, 0) && hw_move(4, 16384));
    poll();
    const uint32_t want[] = {16000u, 700u, 0u, 16000u}; /* never more than the request holds */
    CHECK(g_done.size() == 4u);
    for (uint32_t i = 0; i < 4u; ++i)
        CHECK(g_done[i].addr == 0x02u && g_done[i].actual == want[i] && g_done[i].ticket == i + 1u);
    return true;
}

/* An abort ends the transfer once, waits, and reports nothing; events for it that are still in the buffer are
 * dropped, also when they are read after new requests are in the ring, which starts at its first TRB again. */
bool abort_with_several_in_flight() {
    CHECK(start(4));
    for (uint32_t i = 0; i < 4u; ++i)
        CHECK(g_hw.queue(0x81, buf(i), 100, false));
    CHECK(hw_move(3) && hw_move(3)); /* events pending, not yet read */
    g_hw.abort(0x81);
    g_hw.abort(0x81);
    CHECK(cmds(3, 8).size() == 1u && g_hw_ep[3].end_wait >= 100u);
    for (uint32_t i = 4; i < 8u; ++i)
        CHECK(g_hw.queue(0x81, buf(i), 200, false));
    CHECK(cmds(3, 6).size() == 2u && cmds(3, 6)[1].par1 == kRingPa + 3u * dwc3::kRingStride);
    inject(in_progress(3));
    poll();
    CHECK(g_done.empty());
    CHECK(hw_move(3));
    poll();
    CHECK(g_done.size() == 1u && g_done[0].actual == 200u && g_done[0].ticket == 5u);
    return true;
}

/* Bus reset and disconnect with both directions busy: one EndTransfer each, nothing reported by the backend. */
bool reset_and_disconnect_while_busy() {
    for (const uint32_t event : {1u, 0u}) {
        g_cmds.clear();
        g_done.clear();
        g_evt_pending = 0;
        for (Hw &h : g_hw_ep)
            h = Hw{};
        CHECK(start(4));
        for (uint32_t i = 0; i < 3u; ++i)
            CHECK(g_hw.queue(0x81, buf(i), 100, false) && g_hw.queue(0x02, buf(8 + i), 512, false));
        CHECK(hw_move(3) && hw_move(4, 100));
        g_evt_pending = 0; /* the reset is read first */
        inject(dev_event(event));
        inject(in_progress(3));
        inject(in_progress(4));
        poll();
        CHECK(cmds(3, 8).size() == 1u && cmds(4, 8).size() == 1u && g_done.empty());
        CHECK(g_hw.queue(0x81, buf(5), 100, false) && cmds(3, 6).size() == 2u);
        CHECK(hw_move(3));
        poll();
        CHECK(g_done.size() == 1u && g_done[0].ticket == 4u);
    }
    return true;
}

/* Halt (stall), deactivate, reactivation and shutdown end a running ring transfer first, once. */
bool stall_deactivate_and_halt_end_transfers() {
    CHECK(start(4));
    CHECK(g_hw.queue(0x81, buf(0), 100, false) && g_hw.queue(0x81, buf(1), 100, false));
    g_hw.stall(0x81, true);
    CHECK(cmds(3, 8).size() == 1u && log_index("end 3") < log_index("stall 3"));
    g_hw.stall(0x81, false);
    CHECK(g_hw.queue(0x81, buf(2), 100, false) && cmds(3, 6).size() == 2u);
    g_hw.deactivate(0x81);
    CHECK(cmds(3, 8).size() == 2u && !g_hw.queue(0x81, buf(3), 100, false));
    CHECK(g_hw.activate(0x81, 2, 512) && g_hw.queue(0x81, buf(3), 100, false));
    CHECK(g_hw.activate(0x81, 2, 512)); /* reconfigured while busy */
    CHECK(cmds(3, 8).size() == 3u);
    for (uint32_t i = 0; i < 4u; ++i)
        CHECK(g_hw.queue(0x81, buf(i), 100, false));
    CHECK(g_hw.queue(0x02, buf(8), 512, false));
    g_log.clear();
    CHECK(g_hw.halt());
    CHECK(log_index("end 3") < log_index("stop") && log_index("end 4") < log_index("stop"));
    CHECK(cmds(3, 8).size() == 4u && cmds(4, 8).size() == 1u && g_done.empty());
    return true;
}

/* A refused UpdateTransfer: the transfer is ended and everything in flight is reported once from the poll
 * thread, finished ones as they are, the others as failed; the endpoint works again afterwards. */
bool update_failure_hands_everything_back() {
    CHECK(start(4));
    for (uint32_t i = 0; i < 3u; ++i)
        CHECK(g_hw.queue(0x81, buf(i), 100, false));
    CHECK(hw_move(3, 0, false));
    g_fail_update = 3;
    CHECK(!g_hw.queue(0x81, buf(3), 100, false));
    CHECK(cmds(3, 8).size() == 1u && g_done.empty());
    CHECK(!g_hw.queue(0x81, buf(3), 100, false)); /* not before the old ones are reported */
    poll();
    CHECK(g_done.size() == 3u && g_done[0].ok && g_done[0].actual == 100u && !g_done[1].ok && !g_done[2].ok);
    CHECK(g_done[0].ticket == 1u && g_done[1].ticket == 2u && g_done[2].ticket == 3u && g_done[2].actual == 0u);
    poll();
    CHECK(g_done.size() == 3u);
    CHECK(g_hw.queue(0x81, buf(3), 100, false) && cmds(3, 6).size() == 2u && hw_move(3));
    poll();
    CHECK(g_done.size() == 4u && g_done[3].ticket == 4u && g_done[3].ok);
    return true;
}

bool same_at_superspeed() {
    CHECK(start(4, 4));
    CHECK(((cmds(3, 1)[0].par0 >> 3) & 0x7ffu) == 1024u && (cmds(3, 1)[0].par1 & 0x700u) == 0x200u);
    for (uint32_t i = 0; i < 4u; ++i)
        CHECK(g_hw.queue(0x02, buf(i), 1000, false) && ring_trb(4, i)[2] == 1024u);
    CHECK(hw_move(4, 1000) && hw_move(4, 1024));
    poll();
    CHECK(g_done.size() == 2u && g_done[0].actual == 1000u && g_done[1].actual == 1000u);
    return true;
}

/* More finished requests than one poll pass can carry: none is lost. */
bool many_completions_in_one_poll() {
    CHECK(start(8));
    for (uint8_t num = 3; num < 13u; ++num) {
        CHECK(g_hw.activate(static_cast<uint8_t>(0x80u | num), 2, 512));
        for (uint32_t i = 0; i < 8u; ++i)
            CHECK(g_hw.queue(static_cast<uint8_t>(0x80u | num), buf(i), 100, false));
    }
    for (uint32_t num = 3; num < 13u; ++num)
        for (uint32_t i = 0; i < 8u; ++i)
            CHECK(hw_move(2 * num + 1, 0, i == 7u));
    poll();
    CHECK(g_done.size() == 80u);
    return true;
}

bool init_needs_a_ring() {
    dwc3::Env e = env(4);
    e.ring = {};
    CHECK(!dwc3::dev_init(e));
    e = env(dwc3::kMaxQueue + 1u);
    CHECK(!dwc3::dev_init(e));
    e = env(1);
    e.ring = {};
    CHECK(dwc3::dev_init(e) && dwc3::dev_backend().bulk_depth == 1u);
    CHECK(dwc3::dev_init(env(4)) && dwc3::dev_backend().bulk_depth == 4u);
    return true;
}

/* ---- the FIFO of usbdev_q8b on top of the backend ---- */

struct Side {
    uint8_t addr;
    uint32_t phys;
    usbdev_q8b::EpQueue q;
    uint32_t queued, done;    /* tags are 1, 2, 3, ... per endpoint */
    uint32_t slot_tag[8];     /* bounce buffer -> the request in it, 0 free */
    bool broken;
};
Side g_side[2];

Side &side(uint8_t addr) {
    return g_side[addr == 0x81u ? 0 : 1];
}
int32_t glue_start(uint8_t addr, void *tag, uint32_t slot) noexcept {
    Side &s = side(addr);
    if (s.slot_tag[slot]) s.broken = true; /* a bounce buffer handed out twice */
    if (!g_hw.queue(addr, buf(slot + (addr == 0x81u ? 0u : 8u)), 512, false)) return -1;
    s.slot_tag[slot] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(tag));
    return 0;
}
void glue_complete(uint8_t addr, void *tag, uint32_t, int32_t status, uint32_t slot) noexcept {
    Side &s = side(addr);
    const uint32_t n = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(tag));
    if (n != ++s.done) s.broken = true; /* every request exactly once, in order */
    if (status == 0 && s.slot_tag[slot] != n) s.broken = true;
    if (s.slot_tag[slot] == n) s.slot_tag[slot] = 0;
}
constexpr usbdev_q8b::EpOps kGlue{glue_start, glue_complete};

/* Random enqueues, controller progress, late polls, aborts and resets with a fixed seed. */
bool fifo_and_backend_agree() {
    CHECK(start(4));
    g_side[0] = Side{0x81, 3, {}, 0, 0, {}, false};
    g_side[1] = Side{0x02, 4, {}, 0, 0, {}, false};
    for (Side &s : g_side)
        s.q.depth = 4;
    g_complete_hook = [](const Done &d) {
        (void)usbdev_q8b::epq_done(side(static_cast<uint8_t>(d.addr)).q, static_cast<uint8_t>(d.addr), d.actual,
                                   d.ok ? 0 : -1, d.ticket, kGlue);
    };
    auto flush = [](Side &s, bool restart) {
        g_hw.abort(s.addr);
        usbdev_q8b::epq_flush(s.q, s.addr, -2, restart, kGlue);
    };
    uint32_t seed = 1, aborts = 0;
    for (uint32_t step = 0; step < 20000u; ++step) {
        seed = seed * 1103515245u + 12345u;
        const uint32_t r = (seed >> 16) % 100u;
        Side &s = g_side[(seed >> 8) & 1u];
        if (r < 35u) {
            if (usbdev_q8b::epq_enqueue(s.q, s.addr, reinterpret_cast<void *>(uintptr_t{s.queued + 1u}), kGlue))
                ++s.queued;
        } else if (r < 70u) {
            (void)hw_move(s.phys, s.phys == 4u && r < 45u ? 100u : 512u);
        } else if (r < 90u) {
            if (g_evt_pending < 2048u) poll();
        } else if (r < 93u) {
            flush(s, true);
            ++aborts;
        } else if (r < 94u) {
            inject(dev_event(1));
            poll();
            flush(g_side[0], false);
            flush(g_side[1], false);
        } else {
            usbdev_q8b::epq_kick(s.q, s.addr, kGlue);
        }
        if (g_evt_pending >= 2048u) poll();
        CHECK(!g_side[0].broken && !g_side[1].broken && g_bad.empty());
    }
    for (Side &s : g_side) {
        for (uint32_t i = 0; i < 64u && s.q.count != 0u; ++i) {
            usbdev_q8b::epq_kick(s.q, s.addr, kGlue);
            (void)hw_move(s.phys, 512);
            poll();
        }
        CHECK(!s.broken && s.done == s.queued && s.queued > 1000u);
    }
    CHECK(aborts > 100u);
    return true;
}

/* Bulk IN reaps, for malum_usb_stats: how many requests each found done, and whether the ring had nothing left
 * (the controller was out of work). OUT and empty events are not counted; taking the counts starts them anew. */
bool reap_counts_tell_a_dry_ring() {
    CHECK(start(4));
    for (uint32_t i = 0; i < 4u; ++i)
        CHECK(g_hw.queue(0x81, buf(i), 1000, false));
    CHECK(hw_move(3));
    poll();
    dwc3::RingCounts c = dwc3::dev_take_in_ring_counts();
    CHECK(c.reaps == 1u && c.done == 1u && c.dry == 0u && c.left == 3u);
    CHECK(hw_move(3) && hw_move(3) && hw_move(3));
    inject(in_progress(3));
    poll();
    CHECK(g_hw.queue(0x02, buf(9), 512, false) && hw_move(4, 100));
    poll();
    c = dwc3::dev_take_in_ring_counts();
    CHECK(c.reaps == 1u && c.done == 3u && c.dry == 1u && c.left == 0u);
    CHECK(dwc3::dev_take_in_ring_counts().reaps == 0u);
    return true;
}

struct Case {
    const char *name;
    bool (*fn)();
};

const Case kCases[] = {
    {"queues_ahead", queues_ahead},
    {"completions_follow_the_trbs", completions_follow_the_trbs},
    {"ring_wraps", ring_wraps},
    {"reap_counts_tell_a_dry_ring", reap_counts_tell_a_dry_ring},
    {"zlp_pairs_cross_the_link", zlp_pairs_cross_the_link},
    {"short_out_packet_in_the_middle", short_out_packet_in_the_middle},
    {"abort_with_several_in_flight", abort_with_several_in_flight},
    {"reset_and_disconnect_while_busy", reset_and_disconnect_while_busy},
    {"stall_deactivate_and_halt_end_transfers", stall_deactivate_and_halt_end_transfers},
    {"update_failure_hands_everything_back", update_failure_hands_everything_back},
    {"same_at_superspeed", same_at_superspeed},
    {"many_completions_in_one_poll", many_completions_in_one_poll},
    {"init_needs_a_ring", init_needs_a_ring},
    {"fifo_and_backend_agree", fifo_and_backend_agree},
};

} // namespace

namespace malum::usbdev_q8b {
void on_cable(bool) noexcept {}
void on_reset() noexcept {}
void on_connect_done(uint32_t) noexcept {}
void on_setup(const uint8_t[8]) noexcept {}
void on_complete(uint8_t addr, uint32_t actual, bool ok, uint32_t ticket) noexcept {
    const Done d{addr, actual, ticket, ok};
    g_done.push_back(d);
    if (g_complete_hook) g_complete_hook(d);
}
} // namespace malum::usbdev_q8b

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    for (const Case &c : kCases)
        if (std::strcmp(c.name, argv[1]) == 0) {
            const bool ok = c.fn();
            for (const std::string &b : g_bad)
                std::fprintf(stderr, "model: %s\n", b.c_str());
            return ok && g_bad.empty() ? 0 : 1;
        }
    std::fprintf(stderr, "unknown case %s\n", argv[1]);
    return 2;
}
