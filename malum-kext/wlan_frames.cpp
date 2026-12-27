/* See wlan_frames.hpp. */
#include "wlan_frames.hpp"

namespace malum::wlan {

namespace {

constexpr uint8_t kIeHtCapability = 45, kCategoryBlockAck = 3;
constexpr uint8_t kIeSsid = 0, kIeDsParams = 3, kIeRsn = 48, kIeHtOperation = 61, kIeVendor = 221,
                  kIeExtension = 255, kExtHeOperation = 36;
constexpr uint16_t kCapPrivacy = 1u << 4;

uint32_t le16(const uint8_t *p) noexcept {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8;
}
bool rsn_oui(const uint8_t *p) noexcept {
    return p[0] == 0x00 && p[1] == 0x0f && p[2] == 0xac;
}
void copy(uint8_t *to, const uint8_t *from, uint32_t n) noexcept {
    for (uint32_t i = 0; i < n; ++i)
        to[i] = from[i];
}

/* A count and that many 4-byte suites at `at`: the known types as bits. */
bool suites(const uint8_t *body, uint32_t len, uint32_t &at, uint32_t &bits) noexcept {
    if (len - at < 2) return false;
    const uint32_t n = le16(body + at);
    at += 2;
    if (n > (len - at) / 4) return false;
    for (uint32_t i = 0; i < n; ++i, at += 4)
        if (rsn_oui(body + at) && body[at + 3] < 32) bits |= 1u << body[at + 3];
    return true;
}

Security classify(const Bss &b, bool wpa1) noexcept {
    if (b.rsn.present) {
        const bool psk = b.rsn.akm & (kAkmPsk | kAkmPskSha256 | kAkmFtPsk), sae = b.rsn.akm & (kAkmSae | kAkmSaeExt);
        if (psk && sae) return Security::kWpa2Wpa3;
        if (sae) return Security::kWpa3Sae;
        if (psk) return Security::kWpa2Psk;
        if (b.rsn.akm & kAkm8021x) return Security::k8021x;
        if (b.rsn.akm & kAkmOwe) return Security::kOwe;
        return Security::kOther;
    }
    if (wpa1) return Security::kWpa;
    return b.capability & kCapPrivacy ? Security::kWep : Security::kOpen;
}

} // namespace

const char *security_name(Security s) noexcept {
    switch (s) {
    case Security::kOpen: return "open";
    case Security::kWep: return "WEP";
    case Security::kWpa: return "WPA";
    case Security::kWpa2Psk: return "WPA2-PSK";
    case Security::kWpa3Sae: return "WPA3-SAE";
    case Security::kWpa2Wpa3: return "WPA2/WPA3";
    case Security::k8021x: return "802.1X";
    case Security::kOwe: return "OWE";
    case Security::kOther: break;
    }
    return "other";
}

const uint8_t *find_element(const uint8_t *ies, uint32_t size, uint8_t id, uint32_t &len) noexcept {
    for (uint32_t at = 0; size - at >= 2;) {
        const uint32_t n = ies[at + 1];
        if (n > size - at - 2) break;
        if (ies[at] == id) {
            len = n;
            return ies + at + 2;
        }
        at += 2 + n;
    }
    len = 0;
    return nullptr;
}

bool parse_rsn(const uint8_t *body, uint32_t len, Rsn &rsn) noexcept {
    rsn = {};
    /* everything after the version is optional; the defaults are CCMP and 802.1X */
    if (len < 2 || le16(body) != 1) return false;
    rsn.present = true;
    rsn.group = kCipherCcmp;
    rsn.pairwise = 1u << kCipherCcmp;
    rsn.akm = kAkm8021x;
    uint32_t at = 2;
    if (at == len) return true;
    if (len - at < 4) return false;
    rsn.group = rsn_oui(body + at) ? body[at + 3] : 0;
    at += 4;
    if (at == len) return true;
    rsn.pairwise = 0;
    if (!suites(body, len, at, rsn.pairwise)) return false;
    if (at == len) return true;
    rsn.akm = 0;
    if (!suites(body, len, at, rsn.akm)) return false;
    if (len - at >= 2) rsn.capabilities = static_cast<uint16_t>(le16(body + at));
    return true;
}

bool parse_beacon(const uint8_t *frame, uint32_t len, Bss &bss) noexcept {
    bss = {};
    if (len < kMacHeader + kBeaconFixed || (frame[0] != 0x80 && frame[0] != 0x50)) return false;
    copy(bss.bssid, frame + 16, 6);
    bss.interval = static_cast<uint16_t>(le16(frame + kMacHeader + 8));
    bss.capability = static_cast<uint16_t>(le16(frame + kMacHeader + 10));
    const uint8_t *ies = frame + kMacHeader + kBeaconFixed;
    const uint32_t size = len - kMacHeader - kBeaconFixed;
    uint32_t n = 0;

    const uint8_t *e = find_element(ies, size, kIeSsid, n);
    if (e && n <= sizeof(bss.ssid)) {
        copy(bss.ssid, e, n);
        bss.ssid_len = static_cast<uint8_t>(n);
    }
    if ((e = find_element(ies, size, kIeDsParams, n)) && n >= 1)
        bss.channel = e[0];
    else if ((e = find_element(ies, size, kIeHtOperation, n)) && n >= 1)
        bss.channel = e[0];

    bool wpa1 = false, bad_rsn = false;
    for (uint32_t at = 0; size - at >= 2;) {
        const uint32_t id = ies[at], bytes = ies[at + 1];
        if (bytes > size - at - 2) break;
        const uint8_t *body = ies + at + 2;
        if (id == kIeRsn && !bss.rsn_len && bytes + 2 <= kRsnMax) {
            copy(bss.rsn_element, ies + at, bytes + 2);
            bss.rsn_len = static_cast<uint8_t>(bytes + 2);
        }
        if (id == kIeRsn && !bss.rsn.present && !parse_rsn(body, bytes, bss.rsn)) bad_rsn = true;
        if (id == kIeVendor && bytes >= 4 && body[0] == 0x00 && body[1] == 0x50 && body[2] == 0xf2 && body[3] == 1)
            wpa1 = true;
        if (id == kIeVendor && bytes >= 5 && body[0] == 0x00 && body[1] == 0x50 && body[2] == 0xf2 &&
            body[3] == 2 && (body[4] == 0 || body[4] == 1)) /* WMM information or parameters */
            bss.wmm = true;
        /* HE operation: id, parameters(3), color(1), MCS(2), then VHT info(3), co-hosted(1), 6 GHz info, by flags */
        if (id == kIeExtension && bytes >= 7 && body[0] == kExtHeOperation && !bss.channel) {
            const uint32_t params = uint32_t(body[1]) | uint32_t(body[2]) << 8 | uint32_t(body[3]) << 16;
            const uint32_t skip = 7u + (params & (1u << 14) ? 3u : 0u) + (params & (1u << 15) ? 1u : 0u);
            if ((params & (1u << 17)) && bytes > skip) bss.channel = body[skip];
        }
        at += 2 + bytes;
    }
    if ((e = find_element(ies, size, kIeHtCapability, n)) && n >= 26) {
        bss.ht = true;
        bss.ht_capability = static_cast<uint16_t>(le16(e));
        bss.ht_ampdu = e[2];
        bss.ht_mcs[0] = e[3], bss.ht_mcs[1] = e[4];
    }
    bss.security = bad_rsn && !bss.rsn.present ? Security::kOther : classify(bss, wpa1);
    if (bad_rsn) bss.rsn = {};
    return true;
}

void build_rsn(uint8_t out[kRsnElement]) noexcept {
    static constexpr uint8_t kElement[kRsnElement] = {
        48,   20,   1,    0,    /* RSN version 1 */
        0x00, 0x0f, 0xac, 4,    /* group CCMP */
        1,    0,    0x00, 0x0f, 0xac, 4, /* pairwise CCMP */
        1,    0,    0x00, 0x0f, 0xac, 2, /* pre-shared key */
        0,    0};
    copy(out, kElement, kRsnElement);
}

bool joinable(const Bss &b) noexcept {
    return (b.security == Security::kWpa2Psk || b.security == Security::kWpa2Wpa3) && (b.rsn.akm & kAkmPsk) &&
           b.rsn.group == kCipherCcmp && (b.rsn.pairwise & (1u << kCipherCcmp)) &&
           !(b.rsn.capabilities & kMfpRequired);
}

namespace {

void put16(uint8_t *p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
uint32_t header(uint8_t *out, uint8_t fc, const uint8_t own[6], const uint8_t bssid[6]) noexcept {
    for (uint32_t i = 0; i < kMacHeader; ++i)
        out[i] = 0;
    out[0] = fc;
    copy(out + 4, bssid, 6);
    copy(out + 10, own, 6);
    copy(out + 16, bssid, 6);
    return kMacHeader;
}
bool same(const uint8_t *a, const uint8_t *b) noexcept {
    for (int i = 0; i < 6; ++i)
        if (a[i] != b[i]) return false;
    return true;
}

} // namespace

uint32_t build_auth(uint8_t *out, const uint8_t own[6], const uint8_t bssid[6]) noexcept {
    uint32_t at = header(out, 0xb0, own, bssid);
    put16(out + at, 0), put16(out + at + 2, 1), put16(out + at + 4, 0); /* open system, first of two */
    return at + 6;
}

uint32_t build_assoc(uint8_t *out, const uint8_t own[6], const Bss &b, bool ht, bool long_ampdu) noexcept {
    /* without `ht` a legacy station: no aggregation and no block-ack sessions to keep. No VHT or HE yet. */
    static constexpr uint8_t k2g[] = {0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24};
    static constexpr uint8_t k2gMore[] = {0x30, 0x48, 0x60, 0x6c};
    static constexpr uint8_t k5g[] = {0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
    uint32_t at = header(out, 0x00, own, b.bssid);
    put16(out + at, b.band == kBand2g ? 0x0431 : 0x0011), put16(out + at + 2, 10); /* capability, listen interval */
    at += 4;
    out[at++] = 0, out[at++] = b.ssid_len;
    copy(out + at, b.ssid, b.ssid_len);
    at += b.ssid_len;
    out[at++] = 1, out[at++] = 8;
    copy(out + at, b.band == kBand2g ? k2g : k5g, 8);
    at += 8;
    if (b.band == kBand2g) {
        out[at++] = 50, out[at++] = sizeof(k2gMore);
        copy(out + at, k2gMore, sizeof(k2gMore));
        at += sizeof(k2gMore);
    }
    build_rsn(out + at);
    at += kRsnElement;
    if (!ht) return at;
    /* HT capabilities: 20 MHz, short guard interval, no power saving of streams, A-MSDU up to 3839 bytes;
     * MCS 0 to 15. A-MPDU up to 32 KiB with 2 us between frames; with the large receive ring 64 KiB and Linux's
     * spacing (mt76: none at 5 GHz, mt7925/init.c: 1 us at 2.4 GHz). */
    out[at++] = kIeHtCapability, out[at++] = 26;
    for (int i = 0; i < 26; ++i)
        out[at + i] = 0;
    put16(out + at, 0x002c);
    out[at + 2] = !long_ampdu ? 0x12 : b.band == kBand2g ? 0x0f : 0x03;
    out[at + 3] = out[at + 4] = 0xff;
    at += 26;
    static constexpr uint8_t kWmmInfo[] = {221, 7, 0x00, 0x50, 0xf2, 2, 0, 1, 0};
    copy(out + at, kWmmInfo, sizeof(kWmmInfo));
    return at + sizeof(kWmmInfo);
}

uint32_t build_addba_request(uint8_t *out, const uint8_t own[6], const uint8_t bssid[6], uint8_t dialog,
                             uint8_t tid, uint16_t buffers, uint16_t ssn) noexcept {
    uint32_t at = header(out, 0xd0, own, bssid);
    out[at++] = kCategoryBlockAck, out[at++] = 0, out[at++] = dialog;
    put16(out + at, 2u | (tid & 0xfu) << 2 | (buffers & 0x3ffu) << 6); /* immediate block ack */
    put16(out + at + 2, 0);                                            /* no timeout */
    put16(out + at + 4, (ssn & 0xfffu) << 4);
    return at + 6;
}

uint32_t build_addba_response(uint8_t *out, const uint8_t own[6], const uint8_t bssid[6], uint8_t dialog,
                              uint8_t tid, uint16_t status, uint16_t buffers) noexcept {
    uint32_t at = header(out, 0xd0, own, bssid);
    out[at++] = kCategoryBlockAck, out[at++] = 1, out[at++] = dialog;
    put16(out + at, status);
    put16(out + at + 2, 2u | (tid & 0xfu) << 2 | (buffers & 0x3ffu) << 6); /* immediate block ack */
    put16(out + at + 4, 0);                                                /* no timeout */
    return at + 6;
}

uint32_t build_deauth(uint8_t *out, const uint8_t own[6], const uint8_t bssid[6], uint16_t reason) noexcept {
    uint32_t at = header(out, 0xc0, own, bssid);
    put16(out + at, reason);
    return at + 2;
}

namespace {

/* The WMM parameter element (vendor 00:50:f2, type 2, subtype 1) among the elements of an association answer. */
bool wmm_parameters(const uint8_t *ies, uint32_t size, Edca (&out)[4]) noexcept {
    static constexpr uint8_t kHead[] = {0x00, 0x50, 0xf2, 2, 1, 1};
    for (uint32_t at = 0; size - at >= 2;) {
        const uint32_t n = ies[at + 1];
        if (n > size - at - 2) break;
        const uint8_t *e = ies + at + 2;
        at += 2 + n;
        if (ies[at - n - 2] != 221 || n < 24 || !same(e, kHead)) continue;
        for (uint32_t i = 0; i < 4; ++i) {
            const uint8_t *r = e + 8 + 4 * i;
            /* by access category index, the order the card takes them in (mt7925_conf_tx) */
            out[(r[0] >> 5) & 3u] = {static_cast<uint8_t>(r[0] & 0x0fu), static_cast<uint8_t>(r[1] & 0x0fu),
                                     static_cast<uint8_t>(r[1] >> 4), static_cast<uint16_t>(le16(r + 2))};
        }
        return true;
    }
    return false;
}

} // namespace

MgmtInfo parse_mgmt(const uint8_t *frame, uint32_t len, const uint8_t own[6], const uint8_t bssid[6]) noexcept {
    MgmtInfo m{};
    if (len < kMacHeader + 2 || (frame[1] & 0x40)) return m; /* protected frames are the card's business */
    static constexpr uint8_t kAll[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const bool to_us = same(frame + 4, own), to_all = same(frame + 4, kAll);
    if (!same(frame + 10, bssid) || !(to_us || to_all)) return m;
    /* the order bit of a management frame: an HT control field sits between the header and the body */
    const uint32_t head = kMacHeader + (!(frame[0] & 0x0c) && (frame[1] & 0x80) ? 4u : 0u);
    if (len < head + 2) return m;
    const uint8_t *body = frame + head;
    const uint32_t n = len - head;
    if (frame[0] == 0xd0 && to_us && n >= 3 && body[0] == kCategoryBlockAck) {
        if (body[1] == 0 && n >= 9) {
            const uint32_t params = le16(body + 3);
            m.kind = Mgmt::kAddba;
            m.dialog = body[2];
            m.tid = static_cast<uint8_t>((params >> 2) & 0xfu);
            m.size = static_cast<uint16_t>(params >> 6);
            m.ssn = static_cast<uint16_t>(le16(body + 7) >> 4);
        } else if (body[1] == 1 && n >= 9) {
            const uint32_t params = le16(body + 5);
            m.kind = Mgmt::kAddbaAnswer;
            m.dialog = body[2];
            m.status = static_cast<uint16_t>(le16(body + 3));
            m.immediate = params & 2u;
            m.tid = static_cast<uint8_t>((params >> 2) & 0xfu);
            m.size = static_cast<uint16_t>(params >> 6);
        } else if (body[1] == 2 && n >= 6) {
            m.kind = Mgmt::kDelba;
            m.initiator = le16(body + 2) & 1u << 11;
            m.tid = static_cast<uint8_t>(le16(body + 2) >> 12);
        }
    } else if (frame[0] == 0xb0 && to_us && n >= 6) {
        m.kind = Mgmt::kAuth;
        m.algorithm = static_cast<uint16_t>(le16(body));
        m.sequence = static_cast<uint16_t>(le16(body + 2));
        m.status = static_cast<uint16_t>(le16(body + 4));
    } else if (frame[0] == 0x10 && to_us && n >= 6) {
        m.kind = Mgmt::kAssoc;
        m.status = static_cast<uint16_t>(le16(body + 2));
        m.aid = static_cast<uint16_t>(le16(body + 4) & 0x3fffu);
        uint32_t bytes = 0;
        m.ht = find_element(body + 6, n - 6, kIeHtCapability, bytes) && bytes >= 26;
        m.has_edca = wmm_parameters(body + 6, n - 6, m.edca);
    } else if (frame[0] == 0xc0 || frame[0] == 0xa0) {
        m.kind = frame[0] == 0xc0 ? Mgmt::kDeauth : Mgmt::kDisassoc;
        m.reason = static_cast<uint16_t>(le16(body));
    }
    return m;
}

uint32_t to_ethernet(const uint8_t *frame, uint32_t len, const uint8_t bssid[6], uint8_t *out, uint32_t cap) noexcept {
    static constexpr uint8_t kSnap[6] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00};
    if (len < kMacHeader || (frame[0] & 0x0c) != 0x08 || (frame[0] & 0x40)) return 0; /* data with a body */
    if ((frame[1] & 0x03) != 0x02 || (frame[1] & 0x04) || (frame[22] & 0x0f) || !same(frame + 10, bssid))
        return 0; /* from the access point, whole */
    uint32_t at = kMacHeader;
    if (frame[0] & 0x80) { /* QoS control; an A-MSDU is not expected without aggregation */
        if (len - at < 2 || (frame[at] & 0x80)) return 0;
        at += 2;
        if (frame[1] & 0x80) at += 4; /* HT control */
    }
    if (frame[1] & 0x40) at += 8; /* a CCMP header the card left in */
    if (len < at || len - at < 8 || !same(frame + at, kSnap)) return 0;
    const uint32_t body = len - at - 8;
    if (cap < kEthHeader || body > cap - kEthHeader) return 0;
    copy(out, frame + 4, 6);       /* to */
    copy(out + 6, frame + 16, 6);  /* from */
    copy(out + 12, frame + at + 6, 2);
    copy(out + kEthHeader, frame + at + 8, body);
    return kEthHeader + body;
}

void scan_add(ScanTable &t, const Bss &bss) noexcept {
    ScanEntry *e = nullptr;
    for (uint32_t i = 0; i < t.count && !e; ++i) {
        bool same = true;
        for (int k = 0; k < 6; ++k)
            same = same && t.entry[i].bssid[k] == bss.bssid[k];
        if (same) e = &t.entry[i];
    }
    if (e && bss.signal <= e->signal) return;
    if (!e) {
        if (t.count >= kScanEntries) {
            ++t.dropped;
            return;
        }
        e = &t.entry[t.count++];
        copy(e->bssid, bss.bssid, 6);
    }
    e->band = bss.band;
    e->channel = bss.channel;
    e->signal = bss.signal;
    e->security = bss.security;
}

} // namespace malum::wlan
