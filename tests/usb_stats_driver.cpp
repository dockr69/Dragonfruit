// usb_stats against host cases (tests/test_q8b_usb.py TestUsbStats): the per-direction throughput counters
// under usbdev_q8b (boot arg malum_usb_stats=1). One case per host unittest; the case name is argv[1].
#include "usb_stats.hpp"

#include <cstdio>
#include <cstring>

using namespace malum;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                          \
            return false;                                                                                    \
        }                                                                                                    \
    } while (0)

namespace {

/* The ring keeps the last kRing samples: the statistics follow recent traffic, not the oldest. */
bool ring_cap() {
    usb_stats::StatRing<uint32_t> r;
    for (uint32_t i = 1u; i <= usb_stats::kRing; ++i) r.push(i); /* fills the ring with 1..512 */
    CHECK(r.count == usb_stats::kRing);
    for (uint32_t i = 0u; i < 100u; ++i) r.push(1000u + i); /* overwrites the 100 oldest samples */
    auto s = usb_stats::ring_stats(r);
    CHECK(s.min == 101u && s.max == 1099u); /* 412 old + 100 new samples remain */
    for (uint32_t i = 0u; i < usb_stats::kRing; ++i) r.push(2000u + i); /* evicts every old sample */
    s = usb_stats::ring_stats(r);
    CHECK(s.min == 2000u && s.max == 2000u + usb_stats::kRing - 1u);
    CHECK(s.median == 2255u); /* 512 samples 2000..2511: (2255 + 2256) / 2 rounded down */
    return true;
}

bool ring_median_odd_even() {
    usb_stats::StatRing<uint64_t> r;
    r.push(5ull);
    r.push(1ull);
    r.push(3ull);
    auto s = usb_stats::ring_stats(r);
    CHECK(s.min == 1u && s.max == 5u && s.median == 3u);
    r.push(2ull);
    s = usb_stats::ring_stats(r);
    CHECK(s.median == 2u); /* [1, 2, 3, 5]: (2 + 3) / 2 rounded down */
    usb_stats::StatRing<uint64_t> empty;
    s = usb_stats::ring_stats(empty);
    CHECK(s.min == 0u && s.max == 0u && s.median == 0u);
    return true;
}

/* Counts and sizes per direction; the report line names both, with min/median/max. */
bool window_counts_and_sizes() {
    usb_stats::UsbStats st;
    st.record_start(0x02, 65536u, 1000u); /* OUT: opens the window */
    st.record_start(0x02, 1024u, 2000u);
    st.record_start(0x82, 16384u, 3000u); /* IN */
    char line[512];
    CHECK(st.report(1000u + usb_stats::kWindowUs, line, sizeof(line)));
    std::printf("%s\n", line);
    CHECK(std::strstr(line, "stats 10000ms: OUT n=2 sz 1024/33280/65536 gap -") != nullptr);
    CHECK(std::strstr(line, "IN n=1 sz 16384/16384/16384 gap -") != nullptr);
    return true;
}

/* At most one line per window: a second report before the window elapsed says nothing. */
bool one_line_per_window() {
    usb_stats::UsbStats st;
    st.record_start(0x82, 512u, 1000u);
    CHECK(st.report(1000u + usb_stats::kWindowUs - 1u, nullptr, 0u) == false);
    CHECK(st.report(1000u + usb_stats::kWindowUs, nullptr, 0u) == true);
    CHECK(st.report(1000u + usb_stats::kWindowUs + 1u, nullptr, 0u) == false); /* window reset, no traffic */
    st.record_start(0x82, 512u, 2000u + usb_stats::kWindowUs);
    CHECK(st.report(3000u + 2u * usb_stats::kWindowUs, nullptr, 0u) == true);
    return true;
}

/* No traffic: no line, however long the window. */
bool quiet_window_says_nothing() {
    usb_stats::UsbStats st;
    CHECK(st.report(1000u + 100u * usb_stats::kWindowUs, nullptr, 0u) == false);
    return true;
}

/* A completion that leaves requests queued opens the wait measurement; the next start closes it. */
bool wait_gap_recorded() {
    usb_stats::UsbStats st;
    st.record_start(0x02, 1024u, 1000u);
    st.record_complete(0x02, true, 2000u); /* requests still queued at the completion */
    st.record_start(0x02, 1024u, 2250u);   /* 250 us later: the gap */
    st.record_complete(0x02, false, 3000u); /* nothing queued: no gap */
    st.record_start(0x02, 1024u, 4000u);
    char line[512];
    CHECK(st.report(1000u + usb_stats::kWindowUs + 10000u, line, sizeof(line)));
    std::printf("%s\n", line);
    CHECK(std::strstr(line, "gap 250/250/250") != nullptr);
    return true;
}

/* Aborts and deactivations flush the queue: a pending wait must not become a gap. */
bool flush_clears_pending_wait() {
    usb_stats::UsbStats st;
    st.record_start(0x82, 1024u, 1000u);
    st.record_complete(0x82, true, 2000u);
    st.clear_pending(0x82); /* flush(0x82) */
    st.record_start(0x82, 1024u, 9000u);
    char line[512];
    CHECK(st.report(1000u + usb_stats::kWindowUs + 10000u, line, sizeof(line)));
    std::printf("%s\n", line);
    CHECK(std::strstr(line, "IN n=2") != nullptr);
    CHECK(std::strstr(line, "gap -") != nullptr); /* no gap sample was taken */
    return true;
}

/* IN and OUT are counted apart; a wait on one endpoint does not touch the other. */
bool directions_are_separate() {
    usb_stats::UsbStats st;
    st.record_start(0x02, 100u, 1000u); /* OUT */
    st.record_complete(0x02, true, 1100u);
    st.record_start(0x82, 200u, 1200u); /* IN starts; the OUT wait stays pending */
    st.record_start(0x02, 300u, 1600u); /* OUT closes its own gap: 500 us */
    char line[512];
    CHECK(st.report(1000u + usb_stats::kWindowUs + 10000u, line, sizeof(line)));
    std::printf("%s\n", line);
    CHECK(std::strstr(line, "OUT n=2") != nullptr && std::strstr(line, "IN n=1") != nullptr);
    CHECK(std::strstr(line, "gap 500/500/500") != nullptr);
    return true;
}

struct Case {
    const char *name;
    bool (*fn)();
};

const Case kCases[] = {
    {"ring_cap", ring_cap},
    {"ring_median_odd_even", ring_median_odd_even},
    {"window_counts_and_sizes", window_counts_and_sizes},
    {"one_line_per_window", one_line_per_window},
    {"quiet_window_says_nothing", quiet_window_says_nothing},
    {"wait_gap_recorded", wait_gap_recorded},
    {"flush_clears_pending_wait", flush_clears_pending_wait},
    {"directions_are_separate", directions_are_separate},
};

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    for (const Case &c : kCases)
        if (std::strcmp(c.name, argv[1]) == 0) return c.fn() ? 0 : 1;
    std::fprintf(stderr, "unknown case %s\n", argv[1]);
    return 2;
}
