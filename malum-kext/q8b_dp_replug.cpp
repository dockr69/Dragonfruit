/* Replug of the monitor on the Q8B's HDMI port; see q8b_dp_replug.hpp. */
#include "q8b_dp_replug.hpp"

namespace malum::q8b_dp {

namespace {

constexpr uint32_t kMainlinkCtrl = 0x00, kStateCtrl = 0x04, kConfiguration = 0x08, kMainlinkReady = 0x40;  // link
constexpr uint32_t kIntrStatus2 = 0x24;                                                              // ahb
constexpr uint32_t kHpdStatus = 0x04;                                                                // aux
constexpr uint32_t kGpioCfg = 0x00, kGpioIo = 0x04;
constexpr uint32_t kMainlinkEnable = 1u << 0, kMainlinkReset = 1u << 1, kFrameBoundary = 1u << 25;
constexpr uint32_t kSendVideo = 1u << 7, kPushIdle = 1u << 8;
/* INTR_STATUS2: status bit n, ack n + 1, mask n + 2, for events 0, 3, 6 and 9; "idle pattern sent" is 3. */
constexpr uint32_t kIdleSent = 1u << 3, kIdleSentAck = 1u << 4, kIdleSentMask = 1u << 5, kStatus2Masks = 0x924;

constexpr uint32_t kDpcdCaps = 0x000, kDpcdLinkBw = 0x100, kDpcdPattern = 0x102, kDpcdLaneSet = 0x103,
                   kDpcdCoding = 0x107, kDpcdEdpConfig = 0x10a, kDpcdSinkCount = 0x200, kDpcdPower = 0x600;
constexpr uint8_t kScramblingOff = 0x20;

constexpr uint32_t kIdleWaitUs = 100000, kStateWaitUs = 100000, kTrainWaitUs = 1000, kTrainTries = 5;

void say(const Bus &b, const char *fmt, uint32_t x = 0, uint32_t y = 0, uint32_t z = 0) {
    if (b.log) b.log(b.ctx, fmt, x, y, z);
}

uint32_t link_rd(const Bus &b, uint32_t off) { return b.rd(b.ctx, Region::kLink, off); }
void link_wr(const Bus &b, uint32_t off, uint32_t v) { b.wr(b.ctx, Region::kLink, off, v); }

bool wait_bits(const Bus &b, Region r, uint32_t off, uint32_t bits, uint32_t limit_us) {
    for (uint32_t waited = 0;; waited += 100) {
        if (b.rd(b.ctx, r, off) & bits) return true;
        if (waited >= limit_us) return false;
        b.delay_us(b.ctx, 100);
    }
}

bool mainlink_on(const Bus &b) {
    return (link_rd(b, kMainlinkCtrl) & (kMainlinkEnable | kMainlinkReset)) == kMainlinkEnable;
}

bool write(const Bus &b, uint32_t addr, const uint8_t *data, uint32_t len) {
    const Aux a = dpcd_write(b, addr, data, len);
    if (a != Aux::kOk) say(b, "[Q8B-DPR] DPCD write 0x%03x failed (aux %u)\n", addr, static_cast<uint32_t>(a));
    return a == Aux::kOk;
}

/* DPCD 0x200..0x207: sink count, interrupt vector, lane status 0/1 and 2/3, alignment, sink status, adjust. */
Aux read_status(const Bus &b, uint8_t (&s)[8]) { return dpcd_read(b, kDpcdSinkCount, s, sizeof(s)); }

/* Every lane in use has all of `bits`: 1 clock recovery, 2 equalisation, 4 symbol lock. */
bool lanes_have(const uint8_t (&s)[8], uint32_t lanes, uint32_t bits) {
    for (uint32_t i = 0; i < lanes; ++i)
        if ((s[2 + i / 2] >> (4 * (i & 1)) & bits) != bits) return false;
    return true;
}

bool link_good(const uint8_t (&s)[8], uint32_t lanes) { return lanes_have(s, lanes, 7) && (s[4] & 1); }

/* One training phase: the controller sends the pattern, the sink is told, and reports how it locks. */
Train train(const Bus &b, const Snapshot &snap, uint32_t pattern, Train failed) {
    const uint32_t lanes = snap.lanes & 0x1f;
    const uint32_t bit = pattern == 4 ? 8u : 1u << (pattern - 1);
    link_wr(b, kStateCtrl, 0);
    link_wr(b, kStateCtrl, bit);
    if (!wait_bits(b, Region::kLink, kMainlinkReady, bit << 3, kStateWaitUs)) {
        say(b, "[Q8B-DPR] step pattern %u: controller not ready (MAINLINK_READY 0x%x)\n", pattern,
            link_rd(b, kMainlinkReady));
        return Train::kNoPattern;
    }
    /* training pattern 4 has code 7 and is sent scrambled */
    const uint8_t code = pattern == 4 ? 7 : static_cast<uint8_t>(pattern | kScramblingOff);
    if (!write(b, kDpcdPattern, &code, 1) || !write(b, kDpcdLaneSet, snap.lane_set, lanes)) return Train::kAux;
    uint8_t s[8]{};
    for (uint32_t i = 0; i < kTrainTries; ++i) {
        b.delay_us(b.ctx, kTrainWaitUs);
        if (read_status(b, s) != Aux::kOk) return Train::kAux;
        if (pattern == 1 ? lanes_have(s, lanes, 1) : link_good(s, lanes)) return Train::kOk;
    }
    say(b, "[Q8B-DPR] pattern %u failed: lane status 0x%04x, align 0x%x\n", pattern,
        static_cast<uint32_t>(s[3]) << 8 | s[2], s[4]);
    say(b, "[Q8B-DPR] sink asks for drive levels 0x%02x 0x%02x, UEFI's lane 0 was 0x%02x (PHY is not programmed)\n",
        s[6], s[7], snap.lane_set[0]);
    return failed;
}

Train run_phases(const Bus &b, const Snapshot &s) {
    const uint8_t link[2] = {s.bw, s.lanes};
    if (!write(b, kDpcdLinkBw, link, 2) || !write(b, kDpcdCoding, s.coding, 2)) return Train::kAux;
    if (s.edp_config && !write(b, kDpcdEdpConfig, &s.edp_config, 1)) return Train::kAux;
    Train r = train(b, s, 1, Train::kClockRecovery);
    if (r != Train::kOk) return r;
    say(b, "[Q8B-DPR] step clock recovery ok\n");
    const uint32_t eq = s.rev >= 0x14 && (s.caps3 & 0x80) ? 4 : s.rev >= 0x12 && (s.caps2 & 0x40) ? 3 : 2;
    r = train(b, s, eq, Train::kEqualisation);
    if (r == Train::kOk) say(b, "[Q8B-DPR] step equalisation ok (pattern %u)\n", eq);
    return r;
}

} // namespace

Train retrain(const Bus &b, const Snapshot &s) noexcept {
    if (!s.valid) return Train::kNoSnapshot;
    if (!mainlink_on(b)) {
        say(b, "[Q8B-DPR] controller's main link is off (MAINLINK_CTRL 0x%x): not trained\n",
            link_rd(b, kMainlinkCtrl));
        return Train::kLinkOff;
    }
    const uint8_t d0 = 1;
    if (!write(b, kDpcdPower, &d0, 1)) return Train::kAux;
    b.delay_us(b.ctx, 1000);
    say(b, "[Q8B-DPR] step sink powered\n");

    /* Idle pattern only because this controller was sending: on one that never did, it can reset the SoC
     * (Linux msm/dp/dp_display.c, on a related chip). Unmasked for the wait, as Linux has it. */
    const uint32_t masks = b.rd(b.ctx, Region::kAhb, kIntrStatus2) & kStatus2Masks;
    b.wr(b.ctx, Region::kAhb, kIntrStatus2, masks | kIdleSentMask | kIdleSentAck);
    link_wr(b, kStateCtrl, kPushIdle);
    const bool idle = wait_bits(b, Region::kAhb, kIntrStatus2, kIdleSent, kIdleWaitUs);
    b.wr(b.ctx, Region::kAhb, kIntrStatus2, masks | kIdleSentAck);
    say(b, "[Q8B-DPR] step push idle %u\n", idle ? 1u : 0u);

    uint32_t ctrl = link_rd(b, kMainlinkCtrl) & ~(kMainlinkEnable | kMainlinkReset);
    link_wr(b, kMainlinkCtrl, ctrl);
    link_wr(b, kMainlinkCtrl, ctrl | kMainlinkReset);
    link_wr(b, kMainlinkCtrl, ctrl);
    link_wr(b, kMainlinkCtrl, ctrl | kMainlinkEnable | kFrameBoundary);
    say(b, "[Q8B-DPR] step main link reset, MAINLINK_CTRL 0x%x\n", link_rd(b, kMainlinkCtrl));

    Train result = run_phases(b, s);
    const uint8_t none = 0;
    if (!write(b, kDpcdPattern, &none, 1) && result == Train::kOk) result = Train::kAux;
    link_wr(b, kStateCtrl, 0);
    link_wr(b, kStateCtrl, kSendVideo);
    const bool video = wait_bits(b, Region::kLink, kMainlinkReady, 1, kStateWaitUs);
    say(b, "[Q8B-DPR] step video %u (MAINLINK_READY 0x%x)\n", video ? 1u : 0u, link_rd(b, kMainlinkReady));
    return result == Train::kOk && !video ? Train::kNoVideo : result;
}

namespace {

void take_snapshot(const Bus &b, Watch &w, const uint8_t (&status)[8]) {
    Snapshot s{};
    uint8_t caps[6]{}, link[11]{};  // link: 0x100..0x10a
    if (dpcd_read(b, kDpcdCaps, caps, sizeof(caps)) != Aux::kOk) return;
    if (dpcd_read(b, kDpcdLinkBw, link, sizeof(link)) != Aux::kOk) return;
    s.rev = caps[0];
    s.caps2 = caps[2];
    s.caps3 = caps[3];
    s.dfp = caps[5];
    s.bw = link[0];
    s.lanes = link[1];
    for (int i = 0; i < 4; ++i) s.lane_set[i] = link[3 + i];
    s.coding[0] = link[7];
    s.coding[1] = link[8];
    s.edp_config = link[10];
    const uint32_t lanes = s.lanes & 0x1f;
    const bool rate_known = s.bw == 0x06 || s.bw == 0x0a || s.bw == 0x14 || s.bw == 0x1e;
    s.valid = rate_known && (lanes == 1 || lanes == 2 || lanes == 4) &&
              (link_rd(b, kConfiguration) >> 4 & 3) + 1 == lanes && mainlink_on(b) &&
              (link_rd(b, kMainlinkReady) & 1) && link_good(status, lanes);
    if (!s.valid) {
        if (!w.said_no_snapshot)
            say(b, "[Q8B-DPR] no snapshot: rate code 0x%02x, lane count 0x%02x, CONFIGURATION 0x%x\n", s.bw, s.lanes,
                link_rd(b, kConfiguration));
        w.said_no_snapshot = true;
        return;
    }
    w.snap = s;
    say(b, "[Q8B-DPR] snapshot: rate code 0x%02x, lane count 0x%02x, DPCD rev 0x%02x\n", s.bw, s.lanes, s.rev);
    say(b, "[Q8B-DPR] snapshot: drive levels 0x%02x 0x%02x, downstream port 0x%x\n", s.lane_set[0], s.lane_set[1],
        s.dfp);
}

/* One look at the sink: logs what changed and decides whether a retrain is due. */
void check_sink(const Bus &b, Watch &w) {
    uint8_t s[8]{};
    const Aux a = read_status(b, s);
    if (a != w.last_aux)
        say(b, "[Q8B-DPR] AUX %u (0 ok, 2 off, 3 no answer, 4 refused, 5 short)\n", static_cast<uint32_t>(a));
    w.last_aux = a;
    if (a != Aux::kOk) return;

    const uint32_t packed = static_cast<uint32_t>(s[0]) << 24 | static_cast<uint32_t>(s[3]) << 16 |
                            static_cast<uint32_t>(s[2]) << 8 | s[4];
    if (packed != w.last_status) {
        say(b, "[Q8B-DPR] sink count %u, lane status 0x%04x, align 0x%02x\n", s[0] & 0x3fu, packed >> 8 & 0xffff, s[4]);
        w.last_status = packed;
    }
    if (!w.snap.valid) {
        take_snapshot(b, w, s);
        return;
    }
    /* only a converter with a downstream port uses the sink count to say that the monitor went */
    if ((w.snap.dfp & 1) && !(s[0] & 0x3f)) {
        w.sink_gone = true;
        w.pending = false;
        return;
    }
    if (w.sink_gone) {
        w.sink_gone = false;
        w.pending = true;
        w.given_up = false;
        w.attempts = 0;
        say(b, "[Q8B-DPR] the sink is back\n");
    }
    w.bad = link_good(s, w.snap.lanes & 0x1f) ? 0 : w.bad + 1;
    if (w.bad >= 2 && !w.pending && !w.given_up) {
        w.pending = true;
        say(b, "[Q8B-DPR] link lost\n");
    }
    if (!w.pending) return;

    if (w.mode != Mode::kRetrain) {
        say(b, "[Q8B-DPR] would retrain now (malum_dp_replug=2)\n");
        w.pending = false;
        w.given_up = true;
        return;
    }
    ++w.attempts;
    say(b, "[Q8B-DPR] retrain, attempt %u\n", w.attempts);
    const Train r = retrain(b, w.snap);
    if (r == Train::kOk) {
        say(b, "[Q8B-DPR] retrain ok: does the monitor show the picture?\n");
        w.pending = false;
        w.attempts = w.bad = 0;
    } else {
        say(b, "[Q8B-DPR] retrain failed: %u\n", static_cast<uint32_t>(r));
        if (w.attempts >= kMaxAttempts) {
            say(b, "[Q8B-DPR] giving up until the next plug\n");
            w.pending = false;
            w.given_up = true;
        }
    }
}

} // namespace

void tick(const Bus &b, Watch &w) noexcept {
    const bool level = b.rd(b.ctx, Region::kGpio, kGpioIo) & 1;
    if (!w.started) {
        w.started = true;
        w.sample = w.pin = level;
        say(b, "[Q8B-DPR] start: HPD pin %u, GPIO config 0x%x (function %u)\n", level ? 1u : 0u,
            b.rd(b.ctx, Region::kGpio, kGpioCfg), b.rd(b.ctx, Region::kGpio, kGpioCfg) >> 2 & 0xf);
        say(b, "[Q8B-DPR] start: MAINLINK_CTRL 0x%x READY 0x%x CONFIGURATION 0x%x\n", link_rd(b, kMainlinkCtrl),
            link_rd(b, kMainlinkReady), link_rd(b, kConfiguration));
    }
    const uint32_t block = b.rd(b.ctx, Region::kAux, kHpdStatus) >> 29;
    if (block != w.last_hpd_block) {
        say(b, "[Q8B-DPR] controller's HPD state %u\n", block);
        w.last_hpd_block = block;
    }
    /* two equal samples, so that a short interrupt pulse is not taken for an unplug */
    if (level == w.sample && level != w.pin) {
        w.pin = level;
        say(b, "[Q8B-DPR] HPD pin %u -> %u\n", level ? 0u : 1u, level ? 1u : 0u);
        w.attempts = w.bad = 0;
        w.given_up = false;
        w.pending = level && w.snap.valid;
        if (level && !w.snap.valid) say(b, "[Q8B-DPR] no snapshot: nothing to train from\n");
        w.wait = level ? 0 : kTicksDisconnected;
    }
    w.sample = level;
    if (w.wait) {
        --w.wait;
        return;
    }
    w.wait = (w.pin ? kTicksConnected : kTicksDisconnected) - 1;
    check_sink(b, w);
}

} // namespace malum::q8b_dp
