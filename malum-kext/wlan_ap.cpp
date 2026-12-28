/* See wlan_ap.hpp. */
#include "wlan_ap.hpp"

namespace malum::wlan {

namespace {

struct Out {
    uint8_t *p;
    uint32_t at;
    void byte(uint32_t v) noexcept { p[at++] = static_cast<uint8_t>(v); }
    void element(uint8_t id, const uint8_t *body, uint32_t n) noexcept {
        byte(id), byte(n);
        for (uint32_t i = 0; i < n; ++i)
            byte(body[i]);
    }
};

/* basic rates with the high bit: 1, 2, 5.5, 11 at 2.4 GHz; 6, 12, 24 at 5 GHz */
constexpr uint8_t k2g[] = {0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24}, k2gMore[] = {0x30, 0x48, 0x60, 0x6c};
constexpr uint8_t k5g[] = {0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
/* WMM with 802.11's usual parameters for an access point's stations */
constexpr uint8_t kWmm[] = {0x00, 0x50, 0xf2, 2, 1, 1, 0, 0,          0x03, 0xa4, 0, 0, 0x27, 0xa4, 0, 0,
                            0x42, 0x43, 0x5e, 0, 0x62, 0x32, 0x2f, 0};

} // namespace

bool ap_valid(const ApNetwork &n) noexcept {
    if (!n.ssid_len || n.ssid_len > sizeof(n.ssid) || n.interval < 20 || n.interval > 1000 || !n.dtim)
        return false;
    if (n.band == kBand2g) return n.channel >= 1 && n.channel <= 13;
    /* 52 to 144 need radar detection, which this driver does not have */
    return n.band == kBand5g && n.channel % 4 == 0 && n.channel >= 36 && n.channel <= 48;
}

uint32_t build_beacon_body(uint8_t *out, const ApNetwork &n, uint32_t &tim_at) noexcept {
    if (!ap_valid(n)) return 0;
    const bool g = n.band == kBand2g;
    Out o{out, 0};
    o.byte(g ? 0x11 | 0x20 : 0x11), o.byte(g ? 0x04 : 0x00); /* an ESS with privacy; short preamble, short slots */
    o.element(0, n.ssid, n.ssid_len);
    o.element(1, g ? k2g : k5g, 8);
    if (g) o.element(3, &n.channel, 1);
    tim_at = o.at;
    const uint8_t tim[] = {0, n.dtim, 0, 0};
    o.element(5, tim, sizeof(tim));
    if (g) {
        const uint8_t erp = 0;
        o.element(42, &erp, 1);
        o.element(50, k2gMore, sizeof(k2gMore));
    }
    o.at += build_rsn(out + o.at);
    o.element(221, kWmm, sizeof(kWmm));
    return o.at;
}

} // namespace malum::wlan
