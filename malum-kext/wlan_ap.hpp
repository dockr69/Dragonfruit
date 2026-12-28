#pragma once
/* IEEE 802.11 frames of an access point: what it sends about itself. Pure: host-tested against the station's own
 * parser (tests/wlan_ap_driver.cpp). */
#include "wlan_frames.hpp"

namespace malum::wlan {

struct ApNetwork {
    uint8_t ssid[32];
    uint8_t ssid_len; /* 1 to 32 */
    uint8_t band, channel;
    uint16_t interval; /* in 1.024 ms */
    uint8_t dtim;
};
/* False for a name, band or channel that cannot be. 2.4 and 5 GHz, 20 MHz. */
bool ap_valid(const ApNetwork &net) noexcept;

/* An access point's own channel access (802.11-2020 table 9-155 and 10.2.3.2): best effort, background, video, voice */
inline constexpr Edca kApEdca[4] = {{3, 4, 6, 0}, {7, 4, 10, 0}, {1, 3, 4, 94}, {1, 2, 3, 47}};

inline constexpr uint32_t kApBodyMax = 160;
/* A beacon from its capability field on, WPA2-PSK with CCMP; `tim_at`: where the TIM element is. `out` needs
 * kApBodyMax bytes. Returns the length, 0 if the network is not valid. */
uint32_t build_beacon_body(uint8_t *out, const ApNetwork &net, uint32_t &tim_at) noexcept;

} // namespace malum::wlan
