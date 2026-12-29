#pragma once
/* Replug of the monitor on the Q8B's HDMI port (DisplayPort 2, Chrontel CH7218A, HDMI): notices it and, on request,
 * trains the DisplayPort link again with the rate, lane count and drive levels UEFI had trained it with, which the
 * converter's DPCD still states before the first unplug. The PHY is not touched, so a converter that asks for other
 * drive levels stays untrained, and no mode is ever changed. Free of kernel calls; host-tested.
 *
 * HPD: the converter's hot-plug line is TLMM GPIO 2, function edp_hot (radxa/kernel linux-7.0.11,
 * sc8280xp-radxa-dragon-q8b.dts, dp-hpd-default-state). The training order and register bits are facts from Linux
 * msm/dp/dp_ctrl.c, DPCD addresses from the DisplayPort standard as named in drm_dp.h. [board: unproven] */
#include "q8b_dp_aux.hpp"

namespace malum::q8b_dp {

enum class Mode : uint8_t { kWatch = 1, kRetrain = 2 };

/* What UEFI's training left in the converter. */
struct Snapshot {
    bool valid;
    uint8_t rev, caps2, caps3, dfp;        // DPCD 0x000, 0x002, 0x003, 0x005
    uint8_t bw, lanes;                     // 0x100, 0x101
    uint8_t lane_set[4];                   // 0x103..0x106
    uint8_t coding[2];                     // 0x107, 0x108
    uint8_t edp_config;                    // 0x10a
};

enum class Train : uint8_t {
    kOk,
    kNoSnapshot,      // nothing written
    kLinkOff,         // controller's main link off or in reset; nothing written
    kAux,             // a DPCD access failed
    kNoPattern,       // the controller did not report the training pattern
    kClockRecovery,
    kEqualisation,
    kNoVideo,         // trained, but the controller did not report ready for video
};

/* On every failure after the first write the training pattern is cleared and the controller sends video again. */
Train retrain(const Bus &b, const Snapshot &s) noexcept;

struct Watch {
    Mode mode = Mode::kWatch;
    Snapshot snap{};
    bool started = false;
    bool sample = false, pin = false;  // last raw and debounced HPD level
    uint32_t wait = 0;                 // ticks until the next look at the sink
    bool pending = false;              // a retrain is due
    bool given_up = false;             // until the next HPD edge or sink count change
    bool sink_gone = false;            // the converter reported no monitor
    bool said_no_snapshot = false;
    uint32_t bad = 0, attempts = 0;
    uint32_t last_status = 0;          // to log changes only
    uint32_t last_hpd_block = 0;
    Aux last_aux = Aux::kOk;
};

inline constexpr uint32_t kTickMs = 500;
inline constexpr uint32_t kTicksConnected = 4, kTicksDisconnected = 20;
inline constexpr uint32_t kMaxAttempts = 3;

/* One step of the watch, every kTickMs. */
void tick(const Bus &b, Watch &w) noexcept;

} // namespace malum::q8b_dp
