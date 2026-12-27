#pragma once
/* The layout of the DWC3's transmit FIFOs in device mode (GTXFIFOSIZn), KPI-free (tests/dwc3_dev_driver.cpp). A bulk
 * IN burst only holds what its FIFO does: with the one packet the Q8B's firmware leaves the NCM bulk IN, the board
 * sent 1.95 Gbit/s at SuperSpeed Plus, with 16 packets 5.0 Gbit/s.
 *
 * The layout does not depend on which endpoints are open, so nothing has to move once one of them runs: FIFO 0 stays
 * as it is, FIFOs 1 and up are packed behind it (one 1 KiB packet for the low numbers, 128 bytes for the rest), and
 * the end of the RAM is kept for the one bulk IN endpoint, whose FIFO alone is rewritten when it opens. A FIFO's
 * start address is its own, so they need not be in the order of their numbers (as Linux dwc3's tx-fifo-resize, which
 * allocates in the order the endpoints are enabled and writes GTXFIFOSIZ without a flush; facts only). */

#include <stdint.h>

namespace malum::dwc3 {

inline constexpr uint32_t kTxFifos = 16u, kBulkTxPackets = 16u, kSmallTxBytes = 128u;

/* Words of `width` bytes for `packets` packets of `bytes`: each with its bus words and one more, and one for the
 * FIFO, as the hardware's own sizes (131 words for one 1 KiB packet on a 64 bit bus). */
inline constexpr uint32_t tx_fifo_words(uint32_t bytes, uint32_t packets, uint32_t width) noexcept {
    return packets * ((bytes + width) / width + 1u) + 1u;
}

struct FifoPlan {
    uint32_t start[kTxFifos], depth[kTxFifos]; /* FIFOs 1 to count - 1 */
    uint32_t bulk_start, bulk_depth, packets;  /* the bulk IN area and the 1 KiB packets it holds */
};

/* base: the first word behind FIFO 0; ram: the words of the RAM. False, out untouched: more FIFOs than known, or no
 * room for at least two packets of bulk IN beside a small FIFO for every other endpoint. */
inline bool plan_tx_fifos(uint32_t base, uint32_t ram, uint32_t width, uint32_t count,
                          FifoPlan &out) noexcept {
    if (width == 0u || count < 2u || count > kTxFifos) return false;
    const uint32_t small = tx_fifo_words(kSmallTxBytes, 1u, width), one = tx_fifo_words(1024u, 1u, width);
    const uint32_t floors = base + (count - 1u) * small;
    uint32_t packets = kBulkTxPackets;
    while (packets >= 2u && floors + tx_fifo_words(1024u, packets, width) > ram)
        --packets;
    if (packets < 2u) return false;
    out = FifoPlan{};
    out.packets = packets;
    out.bulk_depth = tx_fifo_words(1024u, packets, width);
    out.bulk_start = ram - out.bulk_depth;
    uint32_t spare = out.bulk_start - floors, at = base;
    for (uint32_t n = 1u; n < count; ++n) {
        out.start[n] = at;
        out.depth[n] = small;
        if (spare >= one - small) {
            out.depth[n] = one;
            spare -= one - small;
        }
        at += out.depth[n];
    }
    return true;
}

} // namespace malum::dwc3
