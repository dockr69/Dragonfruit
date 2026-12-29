/* A swap that is shown at the next tick without holding the display's command gate until then. The client's SwapEnd
 * returns at once, and the thread that runs next() reports the swap when its time has come, as AppleParavirtDisplay
 * does from its host's vsync interrupt. Os: lock, unlock, sleep(channel), wake(channel), now_us, wait_until(us). */
#pragma once

#include <stdint.h>

namespace malum::display::iomfb {

/* The tick after the last one; 0: it has passed, or there was none, and a swap is shown at once. */
constexpr uint64_t next_tick(uint64_t last_us, uint64_t period_us, uint64_t now_us) noexcept {
    const uint64_t next = last_us + period_us;
    return last_us != 0u && now_us < next ? next : 0u;
}

/* Whether a swap (its layer updates: bit 0 the picture, bit 1 the cursor) is shown at a tick of its own. A display
 * controller takes a new cursor position into the tick that comes anyway. */
constexpr bool takes_tick(uint8_t updates) noexcept {
    return (updates & 3u) != 2u;
}

/* How the display controller scans a picture out: `lines` in all, the blank begins with line `blank_at`. */
struct Raster {
    uint32_t lines = 0u, blank_at = 0u;
};
/* From an INTF block's HSYNC_CTL (period in the high half), VSYNC_PERIOD_F0 and DISPLAY_V_END_F0 (both in pixel clocks).
 * False: these are not a running mode's. */
constexpr bool raster_of(uint32_t hsync_ctl, uint32_t vsync_period, uint32_t v_end, Raster &r) noexcept {
    const uint32_t line = hsync_ctl >> 16;
    if (line == 0u || v_end >= vsync_period) return false;
    r = Raster{vsync_period / line, v_end / line + 1u};
    return r.lines >= 200u && r.lines <= 10000u && r.blank_at < r.lines;
}
/* The beginning of a blank for a swap due at target_us: the first one from then on, `line` being scanned out at now_us.
 * One that passed just before target_us is meant, too: the clock and the display do not run alike. */
constexpr uint64_t blank_for(uint64_t target_us, uint64_t now_us, uint32_t line, Raster r, uint64_t period_us) noexcept {
    if (line >= r.lines || period_us == 0u) return target_us;
    const uint32_t left = line < r.blank_at ? r.blank_at - line : r.lines - line + r.blank_at;
    const uint64_t first = now_us + left * period_us / r.lines, slack = period_us / 8u;
    if (target_us <= first) return first - target_us >= period_us - slack ? target_us : first;
    return first + (target_us - first + period_us - slack) / period_us * period_us;
}

/* How many ticks lay between a picture and the one before: 1, 2, 3, more. After a quarter of a second without one,
 * nobody was waiting for it, and the gap is not counted. */
struct Intervals {
    uint32_t after[4]{};
    uint64_t last_us = 0u;
    constexpr void shown(uint64_t at_us, uint64_t period_us) noexcept {
        const uint64_t gap = at_us - last_us;
        if (last_us != 0u && at_us > last_us && gap < 250000u) {
            const uint64_t ticks = (gap + period_us / 2u) / period_us;
            ++after[ticks <= 1u ? 0u : ticks >= 4u ? 3u : ticks - 1u];
        }
        last_us = at_us;
    }
};

template <typename Os> struct SwapTimer {
    Os os;
    void *swap = nullptr;
    uint64_t at_us = 0u;

    /* With the gate held; one at a time, the display has one current swap. */
    void arm(void *request, uint64_t at) noexcept {
        os.lock();
        swap = request;
        at_us = at;
        os.wake(this);
        os.unlock();
    }
    /* On the timer's thread, without the gate: the swap whose time has come. */
    void *next() noexcept {
        os.lock();
        while (!swap)
            os.sleep(this);
        void *const request = swap;
        const uint64_t at = at_us;
        swap = nullptr;
        os.unlock();
        os.wait_until(at);
        return request;
    }
};

} // namespace malum::display::iomfb
