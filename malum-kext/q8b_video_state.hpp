#pragma once
/* Power and clock state of the SC8280XP video codec block (Iris2/VPU2), and the shortest way to its hardware
 * version register and back. KPI-free behind an MMIO Env (host tests: tests/test_q8b_video.py).
 *
 * An access the SoC cannot answer stops it, so the order is fixed: GCC is always readable; videocc is touched only
 * with GCC's video AHB clock running; the codec only with its GDSC on and its core clock running.
 *
 * Addresses, bit positions and order are facts taken from Linux (arch/arm64/boot/dts/qcom/sc8280xp.dtsi,
 * drivers/clk/qcom/gcc-sc8280xp.c, videocc-sm8350.c, gdsc.c, drivers/media/platform/qcom/iris and venus); no code
 * from it is copied. */

#include <stdint.h>

namespace malum::q8b_video {

inline constexpr uint64_t kGccPhys = 0x00100000, kVideoccPhys = 0x0abf0000, kCodecPhys = 0x0aa00000;
/* The codec's "wrapper" register file; all this module reads of the codec. */
inline constexpr uint64_t kWrapperPhys = kCodecPhys + 0xb0000;

enum class Block : uint8_t { kGcc, kVideocc, kCodec };

/* GCC: block reset, the AHB and crystal clocks videocc needs, the codec's AXI clock. */
inline constexpr uint32_t kGccVideoBcr = 0x28000, kGccVideoAhb = 0x28004, kGccVideoAxi0 = 0x28010,
                          kGccVideoXo = 0x28028;
/* videocc: its own AHB and crystal branches, the root of the codec's clocks, the controller's (mvs0c) and the
 * decoder core's (mvs0) power switch and clock. */
inline constexpr uint32_t kCcAhb = 0xe58, kCcXo = 0xf34, kCcMvs0Cmd = 0xb94, kCcMvs0Cfg = 0xb98,
                          kCcMvs0cGdscr = 0xbf8, kCcMvs0cClk = 0xc34, kCcMvs0Gdscr = 0xd18,
                          kCcMvs0Clk = 0xd34;
/* In the wrapper. */
inline constexpr uint32_t kWrapperHwVersion = 0;

inline constexpr uint32_t kCbcrEnable = 1u << 0, kCbcrReset = 1u << 2, kCbcrOff = 1u << 31;
inline constexpr uint32_t kGdscCollapse = 1u << 0, kGdscHwControl = 1u << 1, kGdscOverride = 1u << 2,
                          kGdscPowerOn = 1u << 31;
inline constexpr uint32_t kRootSourceMask = 7u << 8; /* 0: the 19.2 MHz crystal, else a PLL */

struct Env {
    void *ctx;
    uint32_t (*rd)(void *ctx, Block b, uint32_t off);
    void (*wr)(void *ctx, Block b, uint32_t off, uint32_t v);
    void (*delay_us)(void *ctx, uint32_t us);
    /* Before every write and before the codec is read: what comes next, for the log. */
    void (*note)(void *ctx, const char *what, Block b, uint32_t off);
};

struct State {
    uint32_t gcc_bcr, gcc_ahb, gcc_axi0, gcc_xo;
    bool videocc_read; /* false: the fields below were not touched */
    uint32_t cc_ahb, cc_xo, mvs0_cmd, mvs0_cfg, mvs0c_gdscr, mvs0c_clk, mvs0_gdscr, mvs0_clk;
};

inline bool clock_running(uint32_t cbcr) noexcept {
    return (cbcr & kCbcrEnable) && !(cbcr & kCbcrOff);
}

/* Reads only. */
inline State read_state(const Env &e) noexcept {
    State s{};
    s.gcc_bcr = e.rd(e.ctx, Block::kGcc, kGccVideoBcr);
    s.gcc_ahb = e.rd(e.ctx, Block::kGcc, kGccVideoAhb);
    s.gcc_axi0 = e.rd(e.ctx, Block::kGcc, kGccVideoAxi0);
    s.gcc_xo = e.rd(e.ctx, Block::kGcc, kGccVideoXo);
    if ((s.gcc_bcr & 1u) || !clock_running(s.gcc_ahb)) return s;
    s.videocc_read = true;
    s.cc_ahb = e.rd(e.ctx, Block::kVideocc, kCcAhb);
    s.cc_xo = e.rd(e.ctx, Block::kVideocc, kCcXo);
    s.mvs0_cmd = e.rd(e.ctx, Block::kVideocc, kCcMvs0Cmd);
    s.mvs0_cfg = e.rd(e.ctx, Block::kVideocc, kCcMvs0Cfg);
    s.mvs0c_gdscr = e.rd(e.ctx, Block::kVideocc, kCcMvs0cGdscr);
    s.mvs0c_clk = e.rd(e.ctx, Block::kVideocc, kCcMvs0cClk);
    s.mvs0_gdscr = e.rd(e.ctx, Block::kVideocc, kCcMvs0Gdscr);
    s.mvs0_clk = e.rd(e.ctx, Block::kVideocc, kCcMvs0Clk);
    return s;
}

enum class Result : uint8_t {
    kOk,
    kRefused, /* a reset is asserted, the root runs from a PLL or the GDSC is not under software control */
    kClockTimeout, /* a branch did not start */
    kGdscTimeout,  /* the controller's power switch did not come on */
};

inline const char *result_name(Result r) noexcept {
    switch (r) {
    case Result::kOk:
        return "ok";
    case Result::kRefused:
        return "refused: state not as expected";
    case Result::kClockTimeout:
        return "a clock did not start";
    case Result::kGdscTimeout:
        return "MVS0C GDSC did not power on";
    }
    return "?";
}

struct Power {
    Result result;
    uint32_t version; /* valid with kOk only */
    bool restored;    /* every bit this changed reads as before again */
};

inline uint32_t version_major(uint32_t v) noexcept {
    return (v & 0x78000000u) >> 28;
}
inline uint32_t version_minor(uint32_t v) noexcept {
    return (v & 0x0fff0000u) >> 16;
}
inline uint32_t version_step(uint32_t v) noexcept {
    return v & 0xffffu;
}

namespace detail {

inline constexpr uint32_t kPollStepUs = 10, kClockPolls = 200, kGdscPolls = 1000; /* 2 ms, 10 ms */

inline bool poll(const Env &e, Block b, uint32_t off, uint32_t mask, uint32_t want, uint32_t polls) noexcept {
    for (uint32_t i = 0;; ++i) {
        if ((e.rd(e.ctx, b, off) & mask) == want) return true;
        if (i == polls) return false;
        e.delay_us(e.ctx, kPollStepUs);
    }
}

/* One bit 0 this module flipped, to flip back. */
struct Change {
    Block block;
    bool gdsc;
    bool wait; /* wait for the status bit on the way back */
    uint32_t off;
};

struct Undo {
    Change change[8];
    uint32_t n;
};

inline void set_bit0(const Env &e, Block b, uint32_t off, bool set) noexcept {
    const uint32_t v = e.rd(e.ctx, b, off);
    e.wr(e.ctx, b, off, set ? v | 1u : v & ~1u);
}

/* Enables a branch that is off and remembers it. `wait`: the branch reports its state in bit 31. */
inline bool branch_on(const Env &e, Undo &u, const char *what, Block b, uint32_t off, bool wait) noexcept {
    if (!(e.rd(e.ctx, b, off) & kCbcrEnable)) {
        e.note(e.ctx, what, b, off);
        set_bit0(e, b, off, true);
        u.change[u.n++] = {b, false, wait, off};
    }
    return !wait || poll(e, b, off, kCbcrOff, 0, kClockPolls);
}

inline bool undo(const Env &e, Undo &u) noexcept {
    bool ok = true;
    while (u.n) {
        const Change &c = u.change[--u.n];
        e.note(e.ctx, c.gdsc ? "collapse the GDSC again" : "disable the clock again", c.block, c.off);
        set_bit0(e, c.block, c.off, c.gdsc);
        if (c.gdsc)
            ok = poll(e, c.block, c.off, kGdscPowerOn, 0, kGdscPolls) && ok;
        else if (c.wait)
            ok = poll(e, c.block, c.off, kCbcrOff, kCbcrOff, kClockPolls) && ok;
    }
    return ok;
}

inline bool refused(const State &s) noexcept {
    if ((s.gcc_bcr & 1u) || (s.gcc_axi0 & kCbcrReset)) return true;
    return s.videocc_read && ((s.mvs0c_clk & kCbcrReset) || (s.mvs0_cfg & kRootSourceMask) ||
                              (s.mvs0c_gdscr & (kGdscHwControl | kGdscOverride)));
}

inline Result read_version(const Env &e, Undo &u, uint32_t &version) noexcept {
    /* GCC's side first: without it videocc is not reachable */
    if (!branch_on(e, u, "GCC video AHB clock", Block::kGcc, kGccVideoAhb, true))
        return Result::kClockTimeout;
    const State s = read_state(e);
    if (!s.videocc_read || refused(s)) return Result::kRefused;
    if (!branch_on(e, u, "GCC video XO clock", Block::kGcc, kGccVideoXo, true) ||
        !branch_on(e, u, "videocc XO clock", Block::kVideocc, kCcXo, true) ||
        !branch_on(e, u, "videocc AHB clock", Block::kVideocc, kCcAhb, true))
        return Result::kClockTimeout;
    if (s.mvs0c_gdscr & kGdscCollapse) {
        e.note(e.ctx, "power on the MVS0C GDSC", Block::kVideocc, kCcMvs0cGdscr);
        set_bit0(e, Block::kVideocc, kCcMvs0cGdscr, false);
        u.change[u.n++] = {Block::kVideocc, true, true, kCcMvs0cGdscr};
    }
    if (!poll(e, Block::kVideocc, kCcMvs0cGdscr, kGdscPowerOn, kGdscPowerOn, kGdscPolls))
        return Result::kGdscTimeout;
    e.delay_us(e.ctx, 1);
    /* Linux does not check the AXI clock's status bit either: it need not toggle without traffic */
    (void)branch_on(e, u, "GCC video AXI0 clock", Block::kGcc, kGccVideoAxi0, false);
    if (!branch_on(e, u, "videocc MVS0C clock", Block::kVideocc, kCcMvs0cClk, true))
        return Result::kClockTimeout;
    e.note(e.ctx, "read the codec's hardware version", Block::kCodec, kWrapperHwVersion);
    version = e.rd(e.ctx, Block::kCodec, kWrapperHwVersion);
    return Result::kOk;
}

} // namespace detail

/* Switches on what the controller needs, reads the version register and undoes every change in reverse order.
 * The decoder core's GDSC (mvs0) and clock stay off; no reset is pulsed and no rate is set. */
inline Power power_and_read_version(const Env &e) noexcept {
    Power p{};
    detail::Undo u{};
    const State s = read_state(e);
    if (detail::refused(s))
        p.result = Result::kRefused;
    else
        p.result = detail::read_version(e, u, p.version);
    p.restored = detail::undo(e, u);
    return p;
}

} // namespace malum::q8b_video
