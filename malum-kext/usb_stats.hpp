#pragma once
/* USB throughput statistics (boot arg malum_usb_stats=1): per direction (bit 7 of the endpoint address)
 * the number of requests, their sizes and the time between the end of one transfer and the start of the next
 * when a request waited, each as min/median/max over the last kRing samples. At most one line per kWindowUs,
 * reported from the controller's work loop. KPI-free so the host tests drive it (tests/usb_stats_driver.cpp).
 *
 * Recording happens where usbdev_q8b starts and completes requests (the work loop) and the report runs on
 * the same work loop, so no locking is needed; with the switch off the caller never gets here. The median is
 * the exact median of the ring's samples (an even count averages the two middle values, rounded down); the
 * ring caps the samples at the last kRing per direction and metric. A wait left open by a completion is
 * attributed to the window its endpoint's next start falls in; a flush clears it (an abort is no transfer). */

#include <stdint.h>

namespace malum::usb_stats {

inline constexpr uint32_t kRing = 512u;
inline constexpr uint64_t kWindowUs = 10000000ull; /* 10 s */

template <typename T> struct StatRing {
    T buf[kRing];
    uint32_t count = 0, head = 0;

    void push(T v) noexcept {
        buf[head] = v;
        head = head + 1u == kRing ? 0u : head + 1u;
        if (count < kRing) ++count;
    }
    void reset() noexcept {
        count = 0u;
        head = 0u;
    }
};

template <typename T> struct RingStats {
    T min = 0, median = 0, max = 0;
};

/* The exact min/median/max of the ring's samples: insertion sort in place (at most kRing entries, once per
 * report). The sample set is unchanged, so the ring keeps holding the last kRing samples. */
template <typename T> RingStats<T> ring_stats(StatRing<T> &r) noexcept {
    for (uint32_t i = 1u; i < r.count; ++i) {
        const T v = r.buf[i];
        uint32_t j = i;
        while (j != 0u && r.buf[j - 1u] > v) {
            r.buf[j] = r.buf[j - 1u];
            --j;
        }
        r.buf[j] = v;
    }
    RingStats<T> s{};
    if (r.count == 0u) return s;
    s.min = r.buf[0];
    s.max = r.buf[r.count - 1u];
    s.median = r.count % 2u != 0u
                   ? r.buf[r.count / 2u]
                   : static_cast<T>((r.buf[r.count / 2u - 1u] + r.buf[r.count / 2u]) / 2);
    return s;
}

struct DirStats {
    uint64_t count = 0;          /* requests the hardware accepted in this window */
    StatRing<uint32_t> sizes;    /* request sizes, bytes */
    StatRing<uint64_t> gaps;     /* wait gaps, us: completion with a queued request to the next start */
    bool wait_pending = false;   /* a completion left requests queued */
    uint64_t wait_ts = 0;        /* when that completion happened */
};

/* Bounds-checked line building: no libc, the kext logs the result with klog("%s"). */
namespace detail {

struct Line {
    char *p, *end;

    void str(const char *s) noexcept {
        while (*s != '\0' && p != end) *p++ = *s++;
    }
    void num(uint64_t v) noexcept {
        char tmp[20];
        uint32_t n = 0;
        do {
            tmp[n++] = static_cast<char>('0' + v % 10u);
            v /= 10u;
        } while (v != 0u);
        while (n != 0u && p != end) *p++ = tmp[--n];
    }
    template <typename T> void triplet(const RingStats<T> &s, bool has) noexcept {
        if (!has) {
            str("-");
            return;
        }
        num(static_cast<uint64_t>(s.min));
        str("/");
        num(static_cast<uint64_t>(s.median));
        str("/");
        num(static_cast<uint64_t>(s.max));
    }
};

} // namespace detail

class UsbStats {
public:
    /* A request the hardware accepted on this endpoint: counted, its size recorded, and the wait its
     * endpoint left open by an earlier completion closed. Opens the window on the first request. */
    void record_start(uint8_t addr, uint32_t len, uint64_t now_us) noexcept {
        DirStats &d = dir(addr);
        if (!open_) {
            open_ = true;
            window_start = now_us;
        }
        ++d.count;
        d.sizes.push(len);
        Wait &w = wait_[slot(addr)];
        if (w.pending) {
            d.gaps.push(now_us - w.ts);
            w.pending = false;
        }
    }

    /* A request completed; more_queued: the endpoint's queue still held requests at the completion, so
     * the next start on it measures how long they waited. */
    void record_complete(uint8_t addr, bool more_queued, uint64_t now_us) noexcept {
        if (!more_queued) return;
        Wait &w = wait_[slot(addr)];
        w.pending = true;
        w.ts = now_us;
    }

    /* flush/abort handed the endpoint's queue back: a pending wait must not become a gap. */
    void clear_pending(uint8_t addr) noexcept { wait_[slot(addr)].pending = false; }

    /* True when a line is due (the window elapsed and traffic followed the last reset): formats it into
     * out (NUL-terminated, truncated to out_sz - 1) and resets the window. out may be null to only ask.
     * The line names the real elapsed window in ms. */
    bool report(uint64_t now_us, char *out, uint32_t out_sz) noexcept {
        if (!open_ || now_us - window_start < kWindowUs) return false;
        if (out != nullptr && out_sz != 0u) format(now_us - window_start, out, out_sz);
        reset();
        return true;
    }

private:
    struct Wait {
        bool pending = false;
        uint64_t ts = 0;
    };

    /* The endpoint index usbdev_q8b uses: ((addr & 0x0f) << 1) | (addr >> 7). */
    static uint32_t slot(uint8_t addr) noexcept {
        return static_cast<uint32_t>(((addr & 0x0fu) << 1) | (addr >> 7));
    }
    DirStats &dir(uint8_t addr) noexcept {
        return dir_[(addr >> 7) & 1u]; /* 0 = OUT, 1 = IN */
    }

    void format(uint64_t window_us, char *out, uint32_t out_sz) noexcept {
        detail::Line line{out, out + out_sz - 1u};
        line.str("stats ");
        line.num(window_us / 1000ull);
        line.str("ms: OUT n=");
        line.num(dir_[0].count);
        triplet(line, dir_[0]);
        line.str(" | IN n=");
        line.num(dir_[1].count);
        triplet(line, dir_[1]);
        *line.p = '\0';
    }
    template <typename L> static void triplet(L &line, DirStats &d) noexcept {
        const auto sz = ring_stats(d.sizes);
        const auto gp = ring_stats(d.gaps);
        line.str(" sz ");
        line.triplet(sz, d.sizes.count != 0u);
        line.str(" gap ");
        line.triplet(gp, d.gaps.count != 0u);
    }

    void reset() noexcept {
        for (DirStats &d : dir_) {
            d.count = 0u;
            d.sizes.reset();
            d.gaps.reset();
        }
        open_ = false;
        window_start = 0u;
    }

    DirStats dir_[2];
    Wait wait_[32];
    bool open_ = false;
    uint64_t window_start = 0;
};

} // namespace malum::usb_stats
