#pragma once
/* Native AUX transactions (DPCD reads and writes) of the Q8B's DisplayPort controller 2. Free of kernel calls;
 * host-tested in tests/q8b_dp_replug.cpp. The caller calls only while the block is clocked and is its only AUX user.
 *
 * Facts, no code, from Linux drivers/gpu/drm/msm/dp (dp_reg.h, dp_aux.c, dp_ctrl.c) and sc8280xp.dtsi
 * displayport-controller@ae9a000. [board: unproven] */
#include <stdint.h>

namespace malum::q8b_dp {

enum class Region : uint8_t { kAhb, kAux, kLink, kGpio };

struct Bus {
    void *ctx;
    uint32_t (*rd)(void *ctx, Region r, uint32_t off);
    void (*wr)(void *ctx, Region r, uint32_t off, uint32_t value);
    void (*delay_us)(void *ctx, uint32_t us);
    /* fmt takes up to three unsigned 32-bit values */
    void (*log)(void *ctx, const char *fmt, uint32_t a, uint32_t b, uint32_t c);
};

enum class Aux : uint8_t {
    kOk,
    kBadArgument,  // no access to the hardware
    kOff,          // the AUX channel is not enabled; nothing written
    kTimeout,      // no completion after all attempts
    kRefused,      // the sink answered NACK or DEFER, or the controller reported an error, after all attempts
    kShortReply,   // fewer bytes than asked
};

inline constexpr uint32_t kAuxMaxBytes = 16;

Aux dpcd_read(const Bus &b, uint32_t addr, uint8_t *data, uint32_t len) noexcept;
Aux dpcd_write(const Bus &b, uint32_t addr, const uint8_t *data, uint32_t len) noexcept;

} // namespace malum::q8b_dp
