#pragma once
/* DWC3 (Synopsys DWC_usb3x) in device mode behind the Q8B USB gadget: the UsbHw backend usbdev_q8b drives.
 * No KPI calls: register access, DMA memory, cache maintenance, locking and delays come in through Env, so
 * tests/dwc3_dev_driver.cpp runs it against a register model. Register facts: Linux drivers/usb/dwc3/core.h and
 * gadget.h (facts only). One transfer per endpoint at a time unless Env::queue says more for bulk endpoints;
 * events are polled, not taken by interrupt. */

#include "usb_hw.hpp"

#include <stdint.h>

namespace malum::dwc3 {

struct Mmio {
    uint32_t (*rd)(uint32_t off) noexcept;
    void (*wr)(uint32_t off, uint32_t v) noexcept;
};

/* Physically contiguous, 4 KiB aligned, at least kDmaBytes: the event buffer, the TRBs and the setup packet. */
struct DmaArea {
    uint8_t *va;
    uint64_t pa;
    uint32_t bytes;
};
inline constexpr uint32_t kDmaBytes = 16384u;

/* Bulk endpoints with Env::queue > 1 (boot arg malum_usb_queue) take that many requests at a time from a TRB ring
 * per physical endpoint: kRingTrbs - 1 transfer TRBs and a Link TRB back to the first. The rings live in Env::ring,
 * which must be mapped uncached: the CPU submits TRBs while the controller writes its results into their
 * neighbours, and a write-back of a cached line would overwrite those. */
inline constexpr uint32_t kMaxQueue = usbdev_q8b::kMaxBulkDepth, kRingTrbs = 32u, kRingStride = 16u * kRingTrbs;
inline constexpr uint32_t kRingAreaBytes = 32u * kRingStride;

struct Env {
    Mmio core, qscratch;
    DmaArea dma;
    void (*sync)(void *va, uint32_t len) noexcept; /* clean+invalidate: the controller is not DMA-coherent */
    void (*lock)() noexcept;
    void (*unlock)() noexcept;
    void (*delay_us)(uint32_t us) noexcept;
    uint32_t speed = 0u; /* DCFG speed asked for: 0 high speed, 4 SuperSpeed, 5 SuperSpeed Plus (PHY ready) */
    uint32_t queue = 1u; /* requests in flight per bulk endpoint, 1 to kMaxQueue; 1: one transfer at a time */
    DmaArea ring{};      /* queue > 1: kRingAreaBytes, 4 KiB aligned, uncached; never handed to sync */
};

/* Soft reset, device mode, VBUS valid forced through qscratch, Env::speed, event buffer, endpoint 0 and its
 * first setup TRB. The controller stays off the bus until UsbHw::connect(true) sets DCTL.RUN_STOP. False when
 * a bounded poll times out or a command fails; nothing is started then. */
bool dev_init(const Env &env) noexcept;

usbdev_q8b::UsbHw dev_backend() noexcept;

/* One pass over the pending events; reports them through usbdev_q8b::on_* with the lock released. Call it about
 * once a millisecond: it also counts the time a host has been silent. A gadget on the bus that no host has
 * addressed, whose start-of-frame count stands still, or whose bulk endpoints no host opened (the Mac gave up after
 * three SET_CONFIGURATIONs while the board was busy starting), goes off the bus for half a second, is started anew
 * and goes back on (the Mac missed the board after some restarts, and replugging the cable did not help). First
 * after kQuietMs, after kQuickReplugs attempts only every kSlowQuietMs, so a sleeping or absent host is left alone.
 * True on each such attempt. */
inline constexpr uint32_t kQuietMs = 10000u, kSlowQuietMs = 300000u, kQuickReplugs = 5u, kOffBusMs = 500u;
/* With Env::speed set, kSsTries attempts without a network go back to high speed for good, so a cable or a host that
 * cannot do SuperSpeed never costs the link. Once SuperSpeed has carried the network, both speeds take turns. */
inline constexpr uint32_t kSsTries = 2u;
bool dev_poll() noexcept;

/* Boot arg malum_usb_irq=1: the poll thread's delay policy. While the activity marker is recent the
 * poll thread sleeps kFastPollUs instead of kSlowPollUs: polling speeds up under traffic and costs nothing
 * when idle. No interrupt is taken: the Apple device tree names no DWC3 node, so there is no interrupt to
 * take; polling stays the fallback and the silent-host watch. */
inline constexpr uint32_t kActivityWindowUs = 2000u, kFastPollUs = 100u, kSlowPollUs = 1000u;
/* At SuperSpeed a block passes in some 10 us and one transfer runs at a time, so a sleep between blocks is most of
 * the time: within kSpinWindowUs of the last block the thread waits kSpinPollUs without giving up the processor. */
inline constexpr uint32_t kSpinWindowUs = 200u, kSpinPollUs = 5u;
inline uint32_t poll_delay_us(uint64_t activity_age_us, bool superspeed = false) noexcept {
    if (superspeed && activity_age_us < kSpinWindowUs) return kSpinPollUs;
    return activity_age_us < kActivityWindowUs ? kFastPollUs : kSlowPollUs;
}

/* Queue calls the hardware accepted and event passes that ran, each +1 under the lock (the poll thread
 * reads it without the lock). dev_init leaves it running: it only ever grows. */
uint64_t dev_activity() noexcept;

/* The bulk IN endpoint's transmit FIFO as it was last opened: FIFO number, its words, the 1 KiB packets they hold,
 * the words of the whole RAM, and how often one has been opened (the poll thread logs on a change). From the first
 * SuperSpeed connection on, the FIFOs are laid out anew (dwc3_fifo.hpp); before that the hardware's sizes stay. */
struct BulkInFifo {
    uint16_t depth, ram;
    uint8_t num, packets, opens;
};
BulkInFifo dev_bulk_in_fifo() noexcept;

/* Reaps of bulk IN rings, for malum_usb_stats, since the last call: passes that found requests done, how many they
 * found, how many of those passes found every queued one done (dry: the controller had nothing left), and the
 * requests the others still had with the controller. Poll thread only, which also writes them. */
struct RingCounts {
    uint32_t reaps, done, dry, left;
};
RingCounts dev_take_in_ring_counts() noexcept;

/* The host is connected at SuperSpeed or SuperSpeed Plus. */
bool dev_superspeed() noexcept;

} // namespace malum::dwc3
