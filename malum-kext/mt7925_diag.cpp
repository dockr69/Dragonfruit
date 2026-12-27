/* See mt7925_diag.hpp. */
#include "mt7925_diag.hpp"

namespace malum::mt7925 {

namespace {

void count_action(RxDiag &d, uint8_t category, uint8_t code) noexcept {
    for (auto &a : d.action)
        if (!a.count || (a.category == category && a.code == code)) {
            a.category = category, a.code = code;
            ++a.count;
            return;
        }
    ++d.action_more;
}

} // namespace

void diag_buffer(RxDiag &d, bool data_ring, const uint8_t *buf, uint32_t len,
                 const uint8_t bssid[6]) noexcept {
    if (len < 4) return;
    const uint32_t d0 =
        uint32_t(buf[0]) | uint32_t(buf[1]) << 8 | uint32_t(buf[2]) << 16 | uint32_t(buf[3]) << 24;
    const uint32_t type = d0 >> 27;
    RxFrame rx;
    const bool frame = parse_rx(buf, len, rx);
    ++d.types[data_ring][frame       ? kDiagFrame
                         : type == 6 ? kDiagTxNotice
                         : type == 7 ? kDiagEvent
                                     : kDiagOtherType];
    if (!frame || rx.header_translated || rx.len < 16) return;
    const uint8_t fc = rx.data[0], flags = rx.data[1];
    if ((fc & 0x0cu) == 0x04u) {
        ++(fc == 0x84 ? d.bar : d.control);
        return;
    }
    if ((fc & 0x0cu) != 0 || rx.len < 24) return;
    ++d.mgmt[fc >> 4];
    if (flags & 0x40u) ++d.hidden;
    if (flags & 0x80u) ++d.htc;
    if (fc != 0xd0 || (flags & 0x40u)) return;
    for (uint32_t i = 0; i < 6; ++i)
        if (rx.data[10 + i] != bssid[i]) return;
    const uint32_t at = 24u + (flags & 0x80u ? 4u : 0u);
    if (rx.len >= at + 2) count_action(d, rx.data[at], rx.data[at + 1]);
}

void diag_error(RxDiag &d, const RxFrame &rx) noexcept {
    d.bad_fcs += rx.fcs_error;
    d.bad_icv += rx.icv_error;
    d.bad_mic += rx.mic_error;
    d.bad_cipher += rx.cipher_mismatch;
    d.bad_fc = rx.header_translated || rx.len < 2
                   ? rx.fc
                   : static_cast<uint16_t>(rx.data[0] | uint16_t(rx.data[1]) << 8);
}

} // namespace malum::mt7925
