/* Host driver for malum-kext/usb_epq.hpp: the per-endpoint request FIFO under usbdev_q8b, against a fake
 * hardware start and a fake owner that may queue again from inside its completion. */

#include "usb_epq.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace malum::usbdev_q8b;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                          \
            return false;                                                                                    \
        }                                                                                                    \
    } while (0)

namespace {

struct Done {
    void *tag;
    uint32_t actual;
    int32_t status;
    uint32_t slot;
};

EpQueue g_q{};
std::vector<void *> g_started;
std::vector<Done> g_done;
int32_t g_start_result = 0;
std::vector<uint32_t> g_slots;
bool g_requeue = false;
uint32_t g_depth = 0, g_max_depth = 0;

int32_t fake_start(uint8_t, void *tag, uint32_t slot) noexcept {
    if (g_start_result == 0) g_started.push_back(tag), g_slots.push_back(slot);
    return g_start_result;
}

void fake_complete(uint8_t addr, void *tag, uint32_t actual, int32_t status, uint32_t slot) noexcept;
constexpr EpOps kOps{fake_start, fake_complete};

void fake_complete(uint8_t addr, void *tag, uint32_t actual, int32_t status, uint32_t slot) noexcept {
    g_done.push_back({tag, actual, status, slot});
    if (++g_depth > g_max_depth) g_max_depth = g_depth;
    if (g_requeue && g_done.size() < 1000u) (void)epq_enqueue(g_q, addr, tag, kOps);
    --g_depth;
}

void *tag(uintptr_t n) {
    return reinterpret_cast<void *>(0x1000u + n);
}

void reset() {
    g_q = EpQueue{};
    g_started.clear();
    g_slots.clear();
    g_done.clear();
    g_start_result = 0;
    g_requeue = false;
    g_depth = g_max_depth = 0;
}

/* Review finding 4: a completion the hardware reported for a transfer an abort already ended must not end
 * the request queued after the abort. */
bool stale_completion_is_dropped() {
    reset();
    CHECK(epq_enqueue(g_q, 0x81, tag(1), kOps));
    const uint32_t first = g_q.starts;
    epq_flush(g_q, 0x81, -1, true, kOps); /* abort */
    CHECK(g_done.size() == 1u && g_done[0].tag == tag(1) && g_done[0].status == -1);
    CHECK(epq_enqueue(g_q, 0x81, tag(2), kOps));
    CHECK(!epq_done(g_q, 0x81, 512, 0, first, kOps)); /* the aborted transfer's late completion */
    CHECK(g_done.size() == 1u && g_q.count == 1u && g_q.inflight == 1u);
    CHECK(epq_done(g_q, 0x81, 64, 0, g_q.starts, kOps));
    CHECK(g_done.size() == 2u && g_done[1].tag == tag(2) && g_done[1].actual == 64u);
    return true;
}

/* Review finding 5: requests queued again from inside an aborted completion are not started (and then
 * aborted) while the flush runs; they start once, afterwards. */
bool flush_does_not_start_requeued_requests() {
    reset();
    CHECK(epq_enqueue(g_q, 0x02, tag(1), kOps));
    CHECK(epq_enqueue(g_q, 0x02, tag(2), kOps));
    CHECK(g_started.size() == 1u);
    g_requeue = true;
    epq_flush(g_q, 0x02, -1, true, kOps);
    g_requeue = false;
    CHECK(g_done.size() == 2u);         /* each request aborted once */
    CHECK(g_q.count == 2u && g_q.inflight == 1u); /* both back in the queue, the first started */
    CHECK(g_started.size() == 2u && g_started[1] == tag(1));
    return true;
}

/* Review finding 5: a refused start whose completion queues again neither recurses nor spins forever. */
bool refused_start_with_requeue_is_bounded() {
    reset();
    g_start_result = -2;
    g_requeue = true;
    CHECK(epq_enqueue(g_q, 0x02, tag(1), kOps));
    CHECK(g_max_depth == 1u);
    CHECK(g_done.size() <= kQueueDepth + 1u);
    CHECK(g_q.inflight == 0u && g_q.count == 1u); /* left queued for the next kick */
    return true;
}

/* A flush without restart leaves requeued requests for the next activation (deactivate, reset, cable). */
bool flush_without_restart_keeps_queue() {
    reset();
    CHECK(epq_enqueue(g_q, 0x02, tag(1), kOps));
    g_requeue = true;
    epq_flush(g_q, 0x02, -1, false, kOps);
    g_requeue = false;
    CHECK(g_q.count == 1u && g_q.inflight == 0u && g_started.size() == 1u);
    epq_kick(g_q, 0x02, kOps);
    CHECK(g_q.inflight == 1u && g_started.size() == 2u);
    return true;
}

/* Four transfers in flight: completions in order, each with the ticket and the buffer of its own start. */
bool depth_keeps_four_in_flight() {
    reset();
    g_q.depth = 4;
    for (uintptr_t i = 1; i <= 6; ++i)
        CHECK(epq_enqueue(g_q, 0x81, tag(i), kOps));
    CHECK(g_started.size() == 4u && (g_slots == std::vector<uint32_t>{0, 1, 2, 3}));
    CHECK(!epq_done(g_q, 0x81, 1, 0, 2u, kOps)); /* not the oldest */
    for (uintptr_t i = 1; i <= 6; ++i) {
        CHECK(epq_done(g_q, 0x81, static_cast<uint32_t>(i), 0, static_cast<uint32_t>(i), kOps));
        CHECK(g_done.back().tag == tag(i) && g_done.back().slot == (i - 1u) % 4u);
        CHECK(g_started.size() == (i + 4u < 6u ? i + 4u : 6u));
    }
    CHECK((g_slots == std::vector<uint32_t>{0, 1, 2, 3, 0, 1}));
    return true;
}

/* An abort with several in flight hands each request back once; their late completions match nothing queued
 * after it, and requeued requests start only after the flush. */
bool depth_flush_hands_back_once() {
    reset();
    g_q.depth = 4;
    for (uintptr_t i = 1; i <= 6; ++i)
        CHECK(epq_enqueue(g_q, 0x81, tag(i), kOps));
    g_requeue = true;
    epq_flush(g_q, 0x81, -1, true, kOps);
    g_requeue = false;
    CHECK(g_done.size() == 6u && g_q.count == 6u && g_started.size() == 8u);
    for (uint32_t i = 0; i < 6u; ++i)
        CHECK(g_done[i].tag == tag(i + 1u) && g_done[i].status == -1);
    for (uint32_t stale = 1; stale <= 4u; ++stale)
        CHECK(!epq_done(g_q, 0x81, 1, 0, stale, kOps));
    CHECK(epq_done(g_q, 0x81, 1, 0, 5u, kOps) && g_done.back().tag == tag(1));
    return true;
}

/* A start refused while others are in flight waits its turn: it is not handed back ahead of them. */
bool depth_refusal_keeps_the_order() {
    reset();
    g_q.depth = 4;
    CHECK(epq_enqueue(g_q, 0x81, tag(1), kOps) && epq_enqueue(g_q, 0x81, tag(2), kOps));
    g_start_result = -2;
    CHECK(epq_enqueue(g_q, 0x81, tag(3), kOps));
    CHECK(g_done.empty() && g_q.count == 3u);
    CHECK(epq_done(g_q, 0x81, 1, 0, 1u, kOps) && g_done.size() == 1u);
    CHECK(epq_done(g_q, 0x81, 1, 0, 2u, kOps));
    CHECK(g_done.size() == 3u && g_done[2].tag == tag(3) && g_done[2].status == -2 && g_q.count == 0u);
    return true;
}

struct Case {
    const char *name;
    bool (*fn)();
};

constexpr Case kCases[] = {
    {"stale_completion_is_dropped", stale_completion_is_dropped},
    {"flush_does_not_start_requeued_requests", flush_does_not_start_requeued_requests},
    {"refused_start_with_requeue_is_bounded", refused_start_with_requeue_is_bounded},
    {"flush_without_restart_keeps_queue", flush_without_restart_keeps_queue},
    {"depth_keeps_four_in_flight", depth_keeps_four_in_flight},
    {"depth_flush_hands_back_once", depth_flush_hands_back_once},
    {"depth_refusal_keeps_the_order", depth_refusal_keeps_the_order},
};

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    for (const Case &c : kCases)
        if (std::strcmp(c.name, argv[1]) == 0) return c.fn() ? 0 : 1;
    std::fprintf(stderr, "unknown case %s\n", argv[1]);
    return 2;
}
