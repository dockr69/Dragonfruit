#pragma once
/* The per-endpoint request FIFO under usbdev_q8b: up to `depth` transfers in flight (the oldest requests), the
 * rest queued. KPI-free so the host tests drive it (tests/usb_epq_driver.cpp). Everything runs on the
 * controller's work loop.
 *
 * - Each start the hardware accepts gets the next ticket (starts); transfers complete in the order started, and a
 *   completion names the ticket of the transfer it ends, so one the hardware reported before an abort cannot end
 *   the request queued after it.
 * - Each transfer in flight has its own buffer slot, 0 to depth - 1, given to start and to complete.
 * - While a request is handed back (complete) or the queue is flushed, nothing starts: the owner may queue
 *   again from inside its completion, and that request waits for the kick that follows. */

#include <stdint.h>

namespace malum::usbdev_q8b {

inline constexpr uint32_t kQueueDepth = 16u;

struct EpQueue {
    void *q[kQueueDepth];
    uint32_t head, count;
    uint32_t inflight; /* the first `inflight` requests from head are on the hardware */
    bool hold;
    uint32_t starts; /* hardware starts accepted on this endpoint: the ticket of the newest one in flight */
    uint32_t depth;  /* transfers in flight at most; 0 as 1. Changed only with none in flight, with slot */
    uint32_t slot;   /* the buffer slot of the request at head */
};

struct EpOps {
    /* Starts tag on the hardware: 0, or the status to hand it back with. */
    int32_t (*start)(uint8_t addr, void *tag, uint32_t slot) noexcept;
    /* Hands tag back to its owner, who may queue again from inside. */
    void (*complete)(uint8_t addr, void *tag, uint32_t actual, int32_t status, uint32_t slot) noexcept;
};

inline void epq_finish(EpQueue &e, uint8_t addr, uint32_t actual, int32_t status, const EpOps &ops) noexcept {
    if (e.count == 0u) return;
    void *tag = e.q[e.head];
    const uint32_t slot = e.slot;
    e.head = (e.head + 1u) % kQueueDepth;
    --e.count;
    if (e.inflight != 0u) {
        --e.inflight;
        e.slot = (slot + 1u) % (e.depth ? e.depth : 1u);
    }
    const bool held = e.hold;
    e.hold = true;
    ops.complete(addr, tag, actual, status, slot);
    e.hold = held;
}

/* Starts waiting requests while fewer than depth are in flight. A refused one waits while others are in flight
 * (handing it back would overtake them); at the head it is handed back and the next tried, at most kQueueDepth
 * times, so an owner that requeues every failure cannot spin. */
inline void epq_kick(EpQueue &e, uint8_t addr, const EpOps &ops) noexcept {
    const uint32_t depth = e.depth ? e.depth : 1u;
    for (uint32_t tries = 0u; tries < kQueueDepth && !e.hold && e.inflight < depth && e.inflight < e.count; ++tries) {
        const int32_t err = ops.start(addr, e.q[(e.head + e.inflight) % kQueueDepth], (e.slot + e.inflight) % depth);
        if (err == 0) {
            ++e.starts;
            ++e.inflight;
        } else if (e.inflight != 0u) {
            return;
        } else {
            epq_finish(e, addr, 0u, err, ops);
        }
    }
}

inline bool epq_enqueue(EpQueue &e, uint8_t addr, void *tag, const EpOps &ops) noexcept {
    if (e.count == kQueueDepth) return false;
    e.q[(e.head + e.count) % kQueueDepth] = tag;
    ++e.count;
    epq_kick(e, addr, ops);
    return true;
}

/* The hardware finished the transfer with this ticket: hand it back and start the next. False for a stale
 * completion (nothing in flight, or not the oldest transfer's ticket), which is dropped. */
inline bool epq_done(EpQueue &e, uint8_t addr, uint32_t actual, int32_t status, uint32_t ticket,
                     const EpOps &ops) noexcept {
    if (e.inflight == 0u || ticket != e.starts - e.inflight + 1u) return false;
    epq_finish(e, addr, actual, status, ops);
    epq_kick(e, addr, ops);
    return true;
}

/* Hands back every request queued when it is called (the hardware has already ended those in flight);
 * those queued again meanwhile stay, and start now only if restart. */
inline void epq_flush(EpQueue &e, uint8_t addr, int32_t status, bool restart, const EpOps &ops) noexcept {
    const bool held = e.hold;
    e.hold = true;
    for (uint32_t n = e.count; n != 0u && e.count != 0u; --n)
        epq_finish(e, addr, 0u, status, ops);
    e.inflight = 0u;
    e.hold = held;
    if (restart) epq_kick(e, addr, ops);
}

} // namespace malum::usbdev_q8b
