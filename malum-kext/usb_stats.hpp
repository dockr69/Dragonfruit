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
 * attributed to the window its endpoint's next start falls in; a flush clears it (an abort is no transfer).
 *
 * A second line describes the bulk IN side by transfer block (NTB), to tell what limits it: bytes and datagrams per
 * NTB, the most in flight, how often no NTB was left to send and how long that lasted, the time the controller had
 * one with the rate over that time (wire), and the CPU time to copy and clean one NTB (prep). */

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

struct NtbStats {
    uint64_t starts = 0, datagrams = 0, prep_us = 0;
    uint64_t done = 0, bytes = 0, busy_us = 0, empty = 0, idle_us = 0;
    uint32_t max_flight = 0;
};

/* Datagrams in an NTB of the format Apple's host and device drivers use between themselves ("ncmx"; layout read
 * from AppleUSBNCMEncoder and -Decoder in the kernelcache): the header's word at 12 is the first entry, each entry is
 * 44 bytes ("ncxt" or "ncxr", the next entry's offset from this one at 4, 0 last). Entries only move forward, so a
 * bad block ends the walk. */
inline uint32_t apple_ntb_datagrams(const uint8_t *p, uint32_t len) noexcept {
    constexpr uint32_t kEntry = 44u;
    const auto le32 = [p](uint32_t at) {
        return static_cast<uint32_t>(p[at] | p[at + 1u] << 8 | p[at + 2u] << 16) |
               static_cast<uint32_t>(p[at + 3u]) << 24;
    };
    uint32_t at = le32(12u), n = 0u;
    while (at >= 16u && at <= len && len - at >= kEntry && p[at] == 'n' && p[at + 1u] == 'c' && p[at + 2u] == 'x' &&
           (p[at + 3u] == 't' || p[at + 3u] == 'r')) {
        ++n;
        const uint32_t next = le32(at + 4u);
        if (next < kEntry || next > len - at) break;
        at += next;
    }
    return n;
}

/* Datagrams in an NTB, from the NDP its header names (NCM 1.0 §3.2, §3.3): 0 for anything that does not fit. */
inline uint32_t ntb_datagrams(const uint8_t *p, uint32_t len) noexcept {
    const auto le16 = [p](uint32_t at) { return static_cast<uint32_t>(p[at] | p[at + 1u] << 8); };
    if (len < 16u) return 0u;
    if (p[0] == 'n' && p[1] == 'c' && p[2] == 'm' && p[3] == 'x') return apple_ntb_datagrams(p, len);
    const bool wide = p[0] == 'n' && p[1] == 'c' && p[2] == 'm' && p[3] == 'h';
    if (!wide && !(p[0] == 'N' && p[1] == 'C' && p[2] == 'M' && p[3] == 'H')) return 0u;
    const uint32_t ndp = wide ? le16(12u) | le16(14u) << 16 : le16(10u);
    const uint32_t head = wide ? 16u : 8u, entry = wide ? 8u : 4u;
    if (ndp > len || len - ndp < head) return 0u;
    const uint32_t ndp_len = le16(ndp + 4u);
    if (ndp_len < head + entry || ndp_len > len - ndp) return 0u;
    return (ndp_len - head) / entry - 1u; /* the last entry closes the list */
}

/* The host's SetNtbInputSize (class request 0x86, NCM 1.0 §6.2.7): the largest NTB it takes, and with the
 * 8 byte form the most datagrams in one (0: no limit). */
inline bool ntb_input_size(const uint8_t setup[8], const uint8_t *data, uint32_t len, uint32_t &bytes,
                           uint32_t &datagrams) noexcept {
    if (setup[0] != 0x21u || setup[1] != 0x86u || len < 4u) return false;
    bytes = static_cast<uint32_t>(data[0] | data[1] << 8 | data[2] << 16) | static_cast<uint32_t>(data[3])
                                                                                << 24;
    datagrams = len >= 6u ? static_cast<uint32_t>(data[4] | data[5] << 8) : 0u;
    return true;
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

    /* The bulk IN side by NTB (the first line counts the same starts, with interrupt IN among them). An NTB the
     * hardware accepted: flight is how many it now holds, prep_us the copy and cache clean. */
    void record_ntb_start(uint64_t now_us, uint32_t datagrams, uint32_t flight, uint32_t prep_us) noexcept {
        ++ntb_.starts;
        ntb_.datagrams += datagrams;
        ntb_.prep_us += prep_us;
        if (flight > ntb_.max_flight) ntb_.max_flight = flight;
        if (!busy_) {
            busy_ = true;
            busy_since_ = now_us;
        }
        if (empty_) {
            empty_ = false;
            ntb_.idle_us += now_us - empty_since_;
        }
    }
    /* An NTB went out; in_flight: the hardware still holds another. */
    void record_ntb_done(uint64_t now_us, uint32_t len, bool in_flight) noexcept {
        ++ntb_.done;
        ntb_.bytes += len;
        if (busy_) ntb_.busy_us += now_us - busy_since_;
        busy_ = in_flight;
        busy_since_ = now_us;
    }
    /* Handed back, and the family had nothing to send in its place. */
    void record_ntb_queue_empty(uint64_t now_us) noexcept {
        ++ntb_.empty;
        empty_ = true;
        empty_since_ = now_us;
    }
    /* An abort: neither time on the wire nor an idle queue. */
    void record_ntb_abort() noexcept { busy_ = empty_ = false; }

    /* flush/abort handed the endpoint's queue back: a pending wait must not become a gap. */
    void clear_pending(uint8_t addr) noexcept { wait_[slot(addr)].pending = false; }

    /* True when a line is due (the window elapsed and traffic followed the last reset): formats it into
     * out (NUL-terminated, truncated to out_sz - 1) and resets the window. out may be null to only ask.
     * The line names the real elapsed window in ms. */
    bool report(uint64_t now_us, char *out, uint32_t out_sz, char *in = nullptr,
                uint32_t in_sz = 0u) noexcept {
        if (!open_ || now_us - window_start < kWindowUs) return false;
        if (out != nullptr && out_sz != 0u) format(now_us - window_start, out, out_sz);
        if (in != nullptr && in_sz != 0u) format_ntb(now_us - window_start, in, in_sz);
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
    /* Empty when no NTB was started or finished in the window. */
    void format_ntb(uint64_t window_us, char *out, uint32_t out_sz) noexcept {
        detail::Line line{out, out + out_sz - 1u};
        const NtbStats &n = ntb_;
        const auto field = [&line](const char *name, uint64_t v) {
            line.str(name);
            line.num(v);
        };
        if (n.starts != 0u || n.done != 0u) {
            field("IN ntb ", window_us / 1000ull);
            field("ms: n=", n.done);
            field(" bytes/ntb=", n.done ? n.bytes / n.done : 0u);
            field(" dgrams/ntb=", n.starts ? n.datagrams / n.starts : 0u);
            field(" flight<=", n.max_flight);
            field(" empty=", n.empty);
            field(" idle=", n.idle_us);
            field("us busy=", n.busy_us);
            field("us wire=", n.busy_us ? n.bytes * 8u / n.busy_us : 0u);
            field("Mbit/s prep=", n.starts ? n.prep_us / n.starts : 0u);
            line.str("us");
        }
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
        ntb_ = NtbStats{}; /* a running busy or idle span goes on into the next window */
        open_ = false;
        window_start = 0u;
    }

    DirStats dir_[2];
    Wait wait_[32];
    NtbStats ntb_;
    bool busy_ = false, empty_ = false;
    uint64_t busy_since_ = 0, empty_since_ = 0;
    bool open_ = false;
    uint64_t window_start = 0;
};

} // namespace malum::usb_stats
