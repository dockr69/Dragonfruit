#pragma once
/* IEEE 802.11 as far as a station needs it to read what comes from the air. Every length is taken from the
 * buffer's size, never from the frame alone. Pure: host-tested and fuzzed (tests/wlan_driver.cpp). */
#include <stddef.h>
#include <stdint.h>

namespace malum::wlan {

inline constexpr uint32_t kMacHeader = 24, kBeaconFixed = 12; /* timestamp, interval, capability */
inline constexpr uint8_t kBand2g = 1, kBand5g = 2, kBand6g = 3; /* also the card's numbers */

/* RSN suite types under the 00-0F-AC OUI */
inline constexpr uint8_t kCipherTkip = 2, kCipherCcmp = 4;
inline constexpr uint32_t kAkm8021x = 1u << 1, kAkmPsk = 1u << 2, kAkmFtPsk = 1u << 4, kAkmPskSha256 = 1u << 6,
                          kAkmSae = 1u << 8, kAkmOwe = 1u << 18, kAkmSaeExt = 1u << 24;
inline constexpr uint16_t kMfpRequired = 1u << 6, kMfpCapable = 1u << 7;

struct Rsn {
    bool present;
    uint8_t group;    /* cipher type */
    uint32_t pairwise; /* bit per cipher type */
    uint32_t akm;      /* bit per AKM type */
    uint16_t capabilities;
};
/* The body of an RSN element (id 48). False if it is cut short where a count promises more. */
bool parse_rsn(const uint8_t *body, uint32_t len, Rsn &rsn) noexcept;

enum class Security : uint8_t { kOpen, kWep, kWpa, kWpa2Psk, kWpa3Sae, kWpa2Wpa3, k8021x, kOwe, kOther };
const char *security_name(Security s) noexcept;

inline constexpr uint32_t kRsnMax = 64;
/* Channel width, as the card and Linux (IEEE80211_STA_RX_BW_*) number them */
enum class Width : uint8_t { k20, k40, k80, k160 };

struct Bss {
    uint8_t bssid[6];
    uint8_t ssid[32];
    uint8_t ssid_len;
    uint8_t channel; /* 0: the frame does not say */
    uint8_t band;    /* set by the caller */
    int8_t signal;   /* set by the caller, dBm */
    uint16_t capability, interval;
    Security security;
    Rsn rsn;
    uint8_t rsn_element[kRsnMax]; /* as sent: the handshake compares it (a longer one is not kept) */
    uint8_t rsn_len;
    /* 802.11n, from the HT capabilities and WMM elements */
    bool ht, wmm;
    uint16_t ht_capability;
    uint8_t ht_ampdu, ht_mcs[2]; /* A-MPDU parameters; the streams 1 and 2 it receives */
    /* the channel's width and the number of its centre; 20 MHz where the elements contradict each other */
    Width width;
    uint8_t centre;
    /* 802.11ac, from the VHT capabilities: two bits per stream in the maps, 3 for "not supported" */
    bool vht;
    uint32_t vht_capability;
    uint16_t vht_rx_map, vht_tx_map;
};
/* What is left of `bss` for an 802.11n station in 20 MHz. */
void narrow(Bss &bss) noexcept;
/* The highest rate of two streams in Mbit/s: 802.11n (up to 40 MHz), or 802.11ac. */
uint32_t link_mbps(Width width, bool vht) noexcept;
/* A beacon or probe response, from the frame control field on. */
bool parse_beacon(const uint8_t *frame, uint32_t len, Bss &bss) noexcept;

/* The RSN element of our association request: CCMP, pre-shared key, no management frame protection. */
inline constexpr uint32_t kRsnElement = 22;
void build_rsn(uint8_t out[kRsnElement]) noexcept;
/* Whether this driver can join: WPA2-PSK (or the WPA2 half of a mixed network) with CCMP for both ciphers and
 * no required management frame protection. WPA3-SAE comes later: it needs more authentication frames and MFP. */
bool joinable(const Bss &bss) noexcept;

/* Management frames of the join, from the frame control on; `out` needs kMgmtMax bytes; returns the length. */
inline constexpr uint32_t kMgmtMax = 256;
uint32_t build_auth(uint8_t *out, const uint8_t own[6], const uint8_t bssid[6]) noexcept;
uint32_t build_assoc(uint8_t *out, const uint8_t own[6], const Bss &bss, bool ht = false,
                     bool long_ampdu = false) noexcept;
/* Asks for a block-ack session of `tid`: immediate, without A-MSDU, no timeout. */
uint32_t build_addba_request(uint8_t *out, const uint8_t own[6], const uint8_t bssid[6], uint8_t dialog,
                             uint8_t tid, uint16_t buffers, uint16_t ssn) noexcept;
/* The answer to a block-ack request: `status` 0 accepts `buffers` frames of `tid`, without A-MSDU. */
uint32_t build_addba_response(uint8_t *out, const uint8_t own[6], const uint8_t bssid[6], uint8_t dialog,
                              uint8_t tid, uint16_t status, uint16_t buffers) noexcept;
uint32_t build_deauth(uint8_t *out, const uint8_t own[6], const uint8_t bssid[6], uint16_t reason) noexcept;

enum class Mgmt : uint8_t { kNone, kAuth, kAssoc, kDeauth, kDisassoc, kAddba, kDelba, kAddbaAnswer };
/* One access category's channel access parameters: AIFS in slots, the contention windows as exponents, the
 * transmit opportunity in 32 us. */
struct Edca {
    uint8_t aifs, cw_min, cw_max;
    uint16_t txop;
};
struct MgmtInfo {
    Mgmt kind;
    uint16_t status, aid, reason, algorithm, sequence;
    bool ht, vht;  /* an association answer with HT, and with VHT capabilities */
    bool has_edca; /* and with WMM parameters, by access category: best effort, background, video, voice */
    Edca edca[4];
    uint8_t dialog, tid;       /* block ack */
    bool immediate, initiator; /* of an answer; of a DELBA: the sender began the session */
    uint16_t ssn, size;
};
/* What a frame from our access point to us (or to all) says; kNone for everything else. */
MgmtInfo parse_mgmt(const uint8_t *frame, uint32_t len, const uint8_t own[6], const uint8_t bssid[6]) noexcept;

inline constexpr uint32_t kEthHeader = 14, kEthMax = 1514;
inline constexpr uint16_t kEtherEapol = 0x888e;
/* A data frame from the access point as an Ethernet frame; 0 if it is none, not ours, or does not fit. */
uint32_t to_ethernet(const uint8_t *frame, uint32_t len, const uint8_t bssid[6], uint8_t *out, uint32_t cap) noexcept;

/* The element `id` in `ies`, null if absent; `len` its body's length. */
const uint8_t *find_element(const uint8_t *ies, uint32_t size, uint8_t id, uint32_t &len) noexcept;

/* What the scan keeps: nothing that names a network, the BSSID only to count each one once. */
struct ScanEntry {
    uint8_t bssid[6];
    uint8_t band, channel;
    int8_t signal;
    Security security;
};
inline constexpr uint32_t kScanEntries = 96;
struct ScanTable {
    ScanEntry entry[kScanEntries];
    uint32_t count, dropped; /* dropped: new ones that did not fit */
};
void scan_add(ScanTable &t, const Bss &bss) noexcept;

} // namespace malum::wlan
