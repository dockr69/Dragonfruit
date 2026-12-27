// Host tests of the Q8B video block probe (malum-kext/q8b_video_state.hpp) against a model of the SC8280XP
// registers it touches. An access the SoC could not answer counts as a hang.
#include "q8b_video_state.hpp"

#include <cstdint>
#include <cstdio>
#include <map>
#include <utility>

using namespace malum::q8b_video;

namespace {

constexpr uint32_t kOff = 1u << 31;

struct Fake {
    std::map<std::pair<int, uint32_t>, uint32_t> reg;
    bool mvs0c_gdsc_works = true, mvs0c_clk_works = true, ahb_works = true;
    int hangs = 0, writes = 0, codec_reads = 0, unannounced = 0;
    bool announced = false;

    uint32_t &r(Block b, uint32_t off) { return reg[{static_cast<int>(b), off}]; }
    bool clock_runs(Block b, uint32_t off) { return !(r(b, off) & kOff); }

    /* As after UEFI: GCC's video interface clocks on, everything inside videocc off and collapsed. */
    Fake() {
        r(Block::kGcc, kGccVideoBcr) = 0;
        r(Block::kGcc, kGccVideoAhb) = 1;
        r(Block::kGcc, kGccVideoAxi0) = kOff;
        r(Block::kGcc, kGccVideoXo) = kOff;
        r(Block::kVideocc, kCcAhb) = kOff;
        r(Block::kVideocc, kCcXo) = kOff;
        r(Block::kVideocc, kCcMvs0Cmd) = kOff;
        r(Block::kVideocc, kCcMvs0Cfg) = 0;
        r(Block::kVideocc, kCcMvs0cGdscr) = 1;
        r(Block::kVideocc, kCcMvs0Gdscr) = 1;
        r(Block::kVideocc, kCcMvs0cClk) = kOff;
        r(Block::kVideocc, kCcMvs0Clk) = kOff;
        r(Block::kCodec, kWrapperHwVersion) = 0x60050000u;
    }

    bool reachable(Block b) {
        if (b == Block::kGcc) return true;
        if (!clock_runs(Block::kGcc, kGccVideoAhb)) return false;
        if (b == Block::kVideocc) return true;
        return (r(Block::kVideocc, kCcMvs0cGdscr) & kOff) && clock_runs(Block::kVideocc, kCcMvs0cClk) &&
               (r(Block::kGcc, kGccVideoAxi0) & 1u);
    }
};

uint32_t rd(void *ctx, Block b, uint32_t off) {
    Fake &f = *static_cast<Fake *>(ctx);
    if (!f.reachable(b)) {
        ++f.hangs;
        return 0;
    }
    if (b == Block::kCodec) {
        ++f.codec_reads;
        if (!f.announced) ++f.unannounced;
    }
    return f.r(b, off);
}

void wr(void *ctx, Block b, uint32_t off, uint32_t v) {
    Fake &f = *static_cast<Fake *>(ctx);
    if (!f.reachable(b) || b == Block::kCodec) {
        ++f.hangs;
        return;
    }
    ++f.writes;
    if (!f.announced) ++f.unannounced;
    f.announced = false;
    const bool gdsc = b == Block::kVideocc && (off == kCcMvs0cGdscr || off == kCcMvs0Gdscr);
    if (gdsc) {
        const bool on = !(v & 1u) && f.mvs0c_gdsc_works;
        f.r(b, off) = (v & ~kOff) | (on ? kOff : 0u); /* bit 31 is PWR_ON */
        return;
    }
    bool runs = v & 1u;
    if (b == Block::kVideocc && off == kCcMvs0cClk)
        runs = runs && f.mvs0c_clk_works && (f.r(b, kCcMvs0cGdscr) & kOff);
    if (b == Block::kGcc && off == kGccVideoAhb) runs = runs && f.ahb_works;
    f.r(b, off) = (v & ~kOff) | (runs ? 0u : kOff);
}

void delay(void *, uint32_t) {}

void note(void *ctx, const char *, Block, uint32_t) { static_cast<Fake *>(ctx)->announced = true; }

Env env(Fake &f) { return {&f, rd, wr, delay, note}; }

int g_failed = 0;

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                           \
            ++g_failed;                                                                                                \
        }                                                                                                              \
    } while (0)

/* The registers the probe may change are as it found them. */
bool restored(Fake &f, const Fake &before) {
    for (auto &[key, value] : f.reg) {
        const auto it = before.reg.find(key);
        const uint32_t was = it == before.reg.end() ? 0u : it->second;
        if (value != was) {
            std::printf("  block %d +0x%x: 0x%08x, was 0x%08x\n", key.first, key.second, value, was);
            return false;
        }
    }
    return true;
}

void pass(const char *name, int failed_before) {
    if (g_failed == failed_before) std::printf("PASS %s\n", name);
}

void reads_only() {
    const int before = g_failed;
    Fake f;
    const Fake start = f;
    const State s = read_state(env(f));
    CHECK(s.videocc_read && !f.hangs && !f.writes && !f.codec_reads);
    CHECK(s.gcc_ahb == 1u && s.mvs0c_gdscr == 1u && s.mvs0c_clk == kOff);
    CHECK(restored(f, start));
    pass("reads_only", before);
}

void reads_nothing_behind_a_closed_interface() {
    const int before = g_failed;
    for (const uint32_t bad : {0u, 1u}) {
        Fake f;
        if (bad)
            f.r(Block::kGcc, kGccVideoBcr) = 1;
        else
            f.r(Block::kGcc, kGccVideoAhb) = kOff;
        const State s = read_state(env(f));
        CHECK(!s.videocc_read && !f.hangs && !f.writes && !f.codec_reads);
    }
    pass("reads_nothing_behind_a_closed_interface", before);
}

void version_then_everything_off_again() {
    const int before = g_failed;
    Fake f;
    const Fake start = f;
    const Power p = power_and_read_version(env(f));
    CHECK(p.result == Result::kOk && p.version == 0x60050000u && p.restored);
    CHECK(f.codec_reads == 1 && !f.hangs && !f.unannounced);
    CHECK(restored(f, start));
    CHECK(version_major(p.version) == 6u && version_minor(p.version) == 5u && version_step(p.version) == 0u);
    pass("version_then_everything_off_again", before);
}

void leaves_on_what_was_on() {
    const int before = g_failed;
    Fake f;
    f.r(Block::kVideocc, kCcAhb) = 1;
    f.r(Block::kVideocc, kCcXo) = 1;
    f.r(Block::kGcc, kGccVideoXo) = 1;
    const Fake start = f;
    CHECK(power_and_read_version(env(f)).result == Result::kOk);
    CHECK(restored(f, start) && !f.hangs);
    pass("leaves_on_what_was_on", before);
}

void power_failures_end_before_the_codec() {
    const int before = g_failed;
    {
        Fake f;
        f.mvs0c_gdsc_works = false;
        const Fake start = f;
        const Power p = power_and_read_version(env(f));
        CHECK(p.result == Result::kGdscTimeout && p.restored && !f.codec_reads && !f.hangs && restored(f, start));
    }
    {
        Fake f;
        f.mvs0c_clk_works = false;
        const Fake start = f;
        const Power p = power_and_read_version(env(f));
        CHECK(p.result == Result::kClockTimeout && p.restored && !f.codec_reads && !f.hangs && restored(f, start));
    }
    {
        Fake f;
        f.r(Block::kGcc, kGccVideoAhb) = kOff;
        f.ahb_works = false;
        const Fake start = f;
        const Power p = power_and_read_version(env(f));
        CHECK(p.result == Result::kClockTimeout && !f.codec_reads && !f.hangs && restored(f, start));
    }
    pass("power_failures_end_before_the_codec", before);
}

void refuses_states_nobody_expects() {
    const int before = g_failed;
    const struct {
        Block block;
        uint32_t off, value;
    } cases[] = {
        {Block::kGcc, kGccVideoBcr, 1},                /* block reset asserted */
        {Block::kGcc, kGccVideoAxi0, kOff | 4u},       /* AXI reset asserted */
        {Block::kVideocc, kCcMvs0cClk, kOff | 4u},     /* core reset asserted */
        {Block::kVideocc, kCcMvs0Cfg, 0x100},          /* root runs from a PLL nobody set up */
        {Block::kVideocc, kCcMvs0cGdscr, 1u | 2u},     /* GDSC under hardware control */
    };
    for (const auto &c : cases) {
        Fake f;
        f.r(c.block, c.off) = c.value;
        const Fake start = f;
        const Power p = power_and_read_version(env(f));
        CHECK(p.result == Result::kRefused && !f.writes && !f.codec_reads && !f.hangs && restored(f, start));
    }
    pass("refuses_states_nobody_expects", before);
}

} // namespace

int main() {
    reads_only();
    reads_nothing_behind_a_closed_interface();
    version_then_everything_off_again();
    leaves_on_what_was_on();
    power_failures_end_before_the_codec();
    refuses_states_nobody_expects();
    return g_failed ? 1 : 0;
}
