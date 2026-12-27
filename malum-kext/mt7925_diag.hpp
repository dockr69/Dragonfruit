#pragma once
/* What arrives from the card, counted: for the 802.11n report of the worker. Frame types, categories and reasons
 * only, never an address or a name. Optional (Link::diag), and only read by the report. Pure: host-tested. */
#include <stdint.h>

#include "mt7925_rx.hpp"

namespace malum::mt7925 {

/* Packet types of the receive descriptor */
enum : uint32_t { kDiagFrame, kDiagTxNotice, kDiagEvent, kDiagOtherType, kDiagTypes };
inline constexpr uint32_t kDiagActions = 4;

struct RxDiag {
    uint32_t types[2][kDiagTypes]; /* [0]: the event ring, [1]: the data ring */
    /* 802.11 headers the card left in place: management frames by subtype, block-ack requests, other control
     * frames, management frames that are protected or carry an HT control field */
    uint32_t mgmt[16], bar, control, hidden, htc;
    struct {
        uint8_t category, code;
        uint32_t count;
    } action[kDiagActions]; /* action frames of the access point, the first kinds seen */
    uint32_t action_more;
    /* frames that did not go up */
    uint32_t bad_fcs, bad_icv, bad_mic, bad_cipher, bad_key;
    uint16_t bad_fc; /* frame control of the last one with an error */
    uint8_t bad_sec; /* security mode of the last one with an unexpected key or cipher */
    uint32_t unparsed, length, station, convert;
    uint32_t duplicates;  /* of the replayed ones: marked as sent again, with the number just taken */
    uint16_t last_sn[16]; /* per TID, the last one taken, plus 1 */
};

/* One buffer from a receive ring; `bssid` is the access point's. */
void diag_buffer(RxDiag &d, bool data_ring, const uint8_t *buf, uint32_t len,
                 const uint8_t bssid[6]) noexcept;
/* A frame the card reports an error for. */
void diag_error(RxDiag &d, const RxFrame &rx) noexcept;

} // namespace malum::mt7925
