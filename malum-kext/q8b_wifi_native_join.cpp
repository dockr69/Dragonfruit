/* Joining, the handshake and the data path for macOS (see q8b_wifi_native_state.hpp). The contract with macOS is the
 * Pi 5 worker's (wifi_native_boot.cpp): macOS hands over the PMK with the join, the kext runs the WPA2 handshake
 * (wifi_native_wpa2.cpp) and tells macOS "associated", then "connected" only once both keys are in the card.
 * No network name, BSSID, key or full MAC address goes to the log. */
#include "q8b_wifi_native_state.hpp"

#include "vma2_kpi.hpp"
#include "wifi_io80211_26b131.hpp"
#include "wifi_link_report.hpp"
#include "wifi_native_skywalk.hpp"
#include "wifi_native_wcl_join.hpp"

namespace malum::q8b_wifi_native {

namespace {

namespace mt = malum::mt7925;
using namespace malum::wifi_native::native;
using malum::wifi_native::ByteView;
using malum::wifi_native::erase_secret;
using malum::wifi_native::LinkChange;
using malum::wifi_native::load_le16;
using malum::wifi_native::mac_tag;
using malum::wifi_native::same_bytes;
using malum::wifi_native::ScanBss;

constexpr uint64_t kHandshakeUs = 8000000u, kReportUs = 5000000u, kStatsUs = 10000000u;
constexpr uint16_t kReasonUnspecified = 1, kReasonHandshakeTimeout = 15; /* IEEE 802.11 reason codes */
/* the most the association allows: legacy, or two streams of 802.11n in 20 MHz */
constexpr uint32_t kLegacyMbps = 54, kHtMbps = 144;
constexpr unsigned kTxPerPass = 32;

/* ---- what macOS is told ---- */

void post(Native &n, uint32_t type, const uint8_t *bytes, size_t count) noexcept {
    post_stock_scan_event(&n.station.wcl, type, {bytes, count});
}

void post_link_status(Native &n, const uint8_t *bssid, bool up, uint32_t reason) noexcept {
    uint8_t link[kLinkStatusIndBytes];
    write_link_status_ind(link, bssid, up, reason);
    post(n, kMessageLinkStatusInd, link, sizeof(link));
}

void post_connect_complete(Native &n, const uint8_t *bssid, uint16_t status, uint16_t reason) noexcept {
    uint8_t connect[kConnectCompleteBytes];
    write_connect_complete_event(connect, status, reason, bssid);
    post(n, kMessageConnectComplete, connect, sizeof(connect));
}

void post_association(Native &n, const uint8_t *bssid, uint16_t status, uint16_t reason) noexcept {
    uint8_t assoc[kAssocEventBytes];
    write_assoc_event(assoc, status, reason, true, bssid);
    post(n, kMessageAssocComplete, assoc, sizeof(assoc));
    uint8_t set_ssid[kSetSsidEventBytes];
    write_set_ssid_event(set_ssid, status, reason, bssid);
    post(n, kMessageSetSsidComplete, set_ssid, sizeof(set_ssid));
}

/* A join that never associated: the three events that end it. */
void post_join_failure(Native &n, const uint8_t *bssid) noexcept {
    post_association(n, bssid, 1, kReasonUnspecified);
    post_connect_complete(n, bssid, 1, kReasonUnspecified);
}

void post_deauth(Native &n, uint16_t reason, const uint8_t *bssid) noexcept {
    uint8_t deauth[kDeauthDisassocBytes];
    write_deauth_disassoc_event(deauth, reason, bssid, true);
    post(n, kMessageDeauthDisassoc, deauth, sizeof(deauth));
    post_link_status(n, bssid, false, reason);
}

/* A new period of the 802.11n report. */
void restart_stats(Native &n) noexcept {
    n.stats_us = now_usec();
    n.stats_rx = n.station.rx_packets;
    n.stats_tx = n.station.tx_packets;
    n.rounds = n.longest_gap_ms = n.scans = 0;
    n.link.burst = 0;
}

/* ---- frames ---- */

void on_eapol(void *context, const uint8_t *frame, uint32_t len) noexcept {
    Native &n = *static_cast<Native *>(context);
    if (!n.wpa2.armed()) return;
    Wpa2Supplicant::Result result{};
    n.wpa2.process_eapol({frame, len}, aes128_decrypt_block, result);
    using Action = Wpa2Supplicant::Action;
    if (result.action == Action::SendM2 || result.action == Action::InstallPtkGtkAndSendM4 ||
        result.action == Action::InstallGtkAndSendG2)
        /* sent by the worker after this pass: the card's buffer is still being read */
        (void)stage_pending_eapol(n.eapol, result);
    else
        klog("[Q8B-WIFI-NATIVE] EAPOL frame of %u bytes not answered%s\n", len,
             result.action == Action::MicMismatch ? ": wrong MIC" : "");
    erase_secret(&result, sizeof(result));
}

void on_data(void *context, const uint8_t *frame, uint32_t len) noexcept {
    Native &n = *static_cast<Native *>(context);
    if (!n.station.pool || !n.station.rx) return;
    auto *packet = fill_skywalk_packet(*n.station.pool, {frame, len});
    if (!packet) return; /* no buffer: the frame is dropped, as on a full queue */
    n.rx_group[n.rx_grouped++] = packet;
    if (n.rx_grouped == kRxGroup) deliver_received(n);
}

/* What service_pending_eapol (wifi_native_wpa2.hpp) asks of a link. */
struct CardLink {
    enum class Tx : uint8_t { Sent, Blocked, Failed };
    mt::Link &link;
    Tx send_data(ByteView frame) noexcept {
        const mt::Err e = mt::send(link, frame.bytes, static_cast<uint32_t>(frame.count));
        return e == mt::Err::kOk ? Tx::Sent : e == mt::Err::kNoBuffer ? Tx::Blocked : Tx::Failed;
    }
    bool set_ccmp_key(bool pairwise, unsigned index, const uint8_t *key, const uint8_t *rsc) noexcept {
        return mt::install_key(link, pairwise, static_cast<uint8_t>(index), key, rsc) == mt::Err::kOk;
    }
    bool authorize() noexcept { return link.state == mt::LinkState::kUp || mt::authorize(link); }
};

PacketTransmission send_from_macos(void *context, ByteView frame) noexcept {
    Native &n = *static_cast<Native *>(context);
    const bool eapol = frame.count >= 14 && frame.bytes[12] == 0x88 && frame.bytes[13] == 0x8e;
    const mt::LinkState state = n.link.state;
    if (state != mt::LinkState::kUp && !(eapol && state == mt::LinkState::kAssociated))
        return PacketTransmission::Dropped;
    const mt::Err e = mt::send(n.link, frame.bytes, static_cast<uint32_t>(frame.count));
    if (e == mt::Err::kNoBuffer) return PacketTransmission::Retry;
    return e == mt::Err::kOk ? PacketTransmission::Sent : PacketTransmission::Dropped;
}

/* ---- the join ---- */

/* The station's record of the connection, gone. Called with the lock held. */
void forget_access_point(StationEndpoint &station) noexcept {
    station.associated = false;
    station.connected = false;
    station.connect_complete_sent = false;
    station.cached_rssi = 0;
    station.cached_rate_mbps = 0;
    station.active_beacon_len = 0;
    station.active_rsn_len = 0;
    mem_zero(&station.active_bss, sizeof(station.active_bss));
}

void forget_pmk(StationEndpoint &station) noexcept {
    kpi_IOLockLock(station.lock);
    erase_secret(station.cached_pmk, sizeof(station.cached_pmk));
    station.cached_pmk_len = 0;
    kpi_IOLockUnlock(station.lock);
}

enum class Interrupt : uint8_t { kNone, kReplaced, kCancelled };

/* Whether macOS has moved on while the worker was busy with a join. */
Interrupt interrupted(Native &n) noexcept {
    if (stop_requested(n)) return Interrupt::kCancelled;
    kpi_IOLockLock(n.station.lock);
    const Interrupt i = n.station.join_pending ? Interrupt::kReplaced
                        : n.station.join_abort_pending || n.station.leave_pending || !n.station.radio_up
                            ? Interrupt::kCancelled
                            : Interrupt::kNone;
    kpi_IOLockUnlock(n.station.lock);
    return i;
}

struct Search {
    Native &n;
    const WclJoinRequest &request;
    uint32_t rank; /* of the best so far; UINT32_MAX: none */
};

void on_candidate(void *context, const wlan::Bss &bss, const uint8_t *ies, uint32_t size) noexcept {
    auto &s = *static_cast<Search *>(context);
    const ByteView ssid = s.request.ssid;
    if (bss.ssid_len != ssid.count || !same_bytes(bss.ssid, ssid.bytes, ssid.count) || !wlan::joinable(bss) ||
        (bss.band != wlan::kBand2g && bss.band != wlan::kBand5g))
        return;
    ScanBss seen{};
    for (unsigned i = 0; i < 6; ++i)
        seen.bssid[i] = bss.bssid[i];
    seen.chanspec =
        primary_scan_chanspec(bss.channel, bss.band == wlan::kBand2g ? kChannel2Ghz : kChannel5Ghz);
    const uint32_t rank = s.request.candidate_rank(seen);
    if (rank == UINT32_MAX || rank > s.rank || (rank == s.rank && bss.signal <= s.n.found.signal)) return;
    seen.control_channel = bss.channel;
    seen.rssi = bss.signal;
    seen.beacon_interval = bss.interval;
    seen.capability = bss.capability;
    seen.ssid = {bss.ssid, bss.ssid_len};
    seen.information_elements = whole_elements(ies, size);
    const size_t bytes = write_wcl_beacon(seen, s.n.found_beacon, sizeof(s.n.found_beacon));
    if (!bytes) return;
    s.n.found_beacon_len = bytes;
    s.n.found = bss;
    s.rank = rank;
}

bool search_stop(void *context) noexcept {
    return interrupted(static_cast<Search *>(context)->n) != Interrupt::kNone;
}

void pass_to_link(void *context, const uint8_t *buf, uint32_t len) noexcept {
    mt::receive(static_cast<Search *>(context)->n.link, buf, len);
}

/* The access point macOS named: first on the candidates' channels, then on all of them. */
bool find_access_point(Native &n, const WclJoinRequest &request) noexcept {
    Search search{n, request, UINT32_MAX};
    for (unsigned pass = 0; pass < 2 && search.rank == UINT32_MAX; ++pass) {
        constexpr uint8_t kBands[] = {wlan::kBand2g, wlan::kBand5g};
        for (const uint8_t band : kBands) {
            if (band == wlan::kBand5g && !n.cap.has_5ghz) continue;
            if (search_stop(&search)) return false;
            uint8_t channels[16]; /* at most 10 candidates */
            uint32_t count = 0;
            for (unsigned i = 0; pass == 0 && i < request.candidate_count && count < sizeof(channels); ++i) {
                WclJoinCandidate candidate{};
                if (!request.candidate_at(i, candidate)) continue;
                const bool five = (candidate.chanspec & 0xc000u) == 0xc000u;
                const unsigned primary = wcl_primary_channel(candidate.chanspec);
                if (primary && five == (band == wlan::kBand5g))
                    channels[count++] = static_cast<uint8_t>(primary);
            }
            if (pass == 0 && !count) continue;
            const mt::ScanHooks hooks{
                &search, on_candidate, pass_to_link, search_stop, pass ? nullptr : channels, count};
            n.table.count = n.table.dropped = 0;
            mt::ScanStats stats{};
            const mt::Err e = mt::scan(n.dev, band, n.table, stats, nullptr, &hooks);
            if (e != mt::Err::kOk) klog("[Q8B-WIFI-NATIVE] scan for a join: %s\n", mt::err_name(e));
        }
    }
    return search.rank != UINT32_MAX;
}

/* What macOS may ask about the access point in use. */
void remember_access_point(Native &n, const uint8_t (&rsn)[wlan::kRsnElement]) noexcept {
    auto &station = n.station;
    const int16_t rssi = n.link.signal ? n.link.signal : n.found.signal;
    kpi_IOLockLock(station.lock);
    forget_access_point(station);
    for (unsigned i = 0; i < 6; ++i)
        station.active_bss.bssid[i] = n.found.bssid[i];
    station.active_bss.chanspec = load_le16(n.found_beacon + 4);
    station.active_bss.channel = n.found.channel;
    station.active_bss.rssi = rssi;
    mem_copy(station.active_beacon, n.found_beacon, n.found_beacon_len);
    station.active_beacon_len = n.found_beacon_len;
    mem_copy(station.active_rsn, rsn, sizeof(rsn));
    station.active_rsn_len = sizeof(rsn);
    station.cached_rssi = rssi;
    station.cached_noise = 0;
    station.cached_rate_mbps = n.link.ht ? kHtMbps : kLegacyMbps;
    station.associated = true;
    kpi_IOLockUnlock(station.lock);
}

struct Join {
    uint8_t request[kWclAssociateBytes];
    uint8_t pmk[32];
    bool usable_pmk;
};

void join(Native &n, const Join &j) noexcept {
    WclJoinRequest request{};
    WclJoinCandidate candidate{};
    const bool readable =
        read_wcl_join_request({j.request, sizeof(j.request)}, request) == JoinRequestResult::Valid;
    const uint8_t *named =
        readable && request.candidate_at(0, candidate) ? candidate.bssid : malum::wifi_native::kAnyBssid;
    const char *refused = nullptr;
    if (!readable || !request.candidate_count)
        refused = "no usable request";
    else if (request.authentication != PersonalAuthentication::Wpa2Psk)
        refused = "only WPA2-PSK is supported";
    else if (!j.usable_pmk)
        refused = "macOS gave no 32-byte key";
    else if (n.address_unset)
        refused = "the card did not take the address";
    else if (!find_access_point(n, request))
        refused = "no such access point this driver can join";
    if (const Interrupt i = interrupted(n); i != Interrupt::kNone) {
        if (i == Interrupt::kCancelled) post_join_failure(n, named);
        return; /* replaced: macOS would take a failure for the next network's */
    }
    if (refused) {
        klog("[Q8B-WIFI-NATIVE] join refused: %s\n", refused);
        post_join_failure(n, named);
        return;
    }

    uint8_t rsn[wlan::kRsnElement];
    wlan::build_rsn(rsn);
    uint64_t seed = 0;
    kpi_read_random(&seed, sizeof(seed));
    /* armed before the association: message 1 can arrive with the answer to it */
    if (!n.wpa2.arm(j.pmk, n.found.bssid, n.link.own, {rsn, sizeof(rsn)}, seed)) {
        post_join_failure(n, n.found.bssid);
        return;
    }
    mt::join_bss(n.link, n.found);
    const Interrupt i = interrupted(n);
    if (n.link.state != mt::LinkState::kAssociated || i != Interrupt::kNone) {
        klog("[Q8B-WIFI-NATIVE] join did not associate: %s (status %u, reason %u)\n",
             mt::fail_name(n.link.fail), n.link.status, n.link.reason);
        const uint8_t bssid[6] = {n.found.bssid[0], n.found.bssid[1], n.found.bssid[2],
                                  n.found.bssid[3], n.found.bssid[4], n.found.bssid[5]};
        drop_connection(n);
        if (i != Interrupt::kReplaced) post_join_failure(n, bssid);
        return;
    }
    remember_access_point(n, rsn);
    n.phase = Phase::kHandshake;
    n.deadline_us = now_usec() + kHandshakeUs;
    klog("[Q8B-WIFI-NATIVE] associated (bssid=%04x), waiting for the handshake\n", mac_tag(n.found.bssid));
    klog("[Q8B-WIFI-NATIVE] link: band=%s GHz channel=%u ap_ht=%u ap_wmm=%u ht=%u\n",
         n.found.band == wlan::kBand2g ? "2.4" : "5", n.found.channel, n.found.ht, n.found.wmm, n.link.ht);
    post_association(n, n.found.bssid, 0, 0);
    post_link_status(n, n.found.bssid, true, 0);
}

void current_bssid(Native &n, uint8_t (&bssid)[6]) noexcept {
    kpi_IOLockLock(n.station.lock);
    mem_copy(bssid, n.station.active_bss.bssid, sizeof(bssid));
    kpi_IOLockUnlock(n.station.lock);
}

} // namespace

void wire_link(Native &n) noexcept {
    n.link.host = {&n, on_eapol, on_data};
}

void drop_connection(Native &n) noexcept {
    mt::leave(n.link);
    n.wpa2.reset();
    erase_secret(&n.eapol, sizeof(n.eapol));
    erase_secret(&n.keys, sizeof(n.keys));
    n.phase = Phase::kIdle;
    kpi_IOLockLock(n.station.lock);
    forget_access_point(n.station);
    kpi_IOLockUnlock(n.station.lock);
}

void take_keys(Native &n) noexcept {
    auto &station = n.station;
    kpi_IOLockLock(station.lock);
    while (station.key_head != station.key_tail) {
        auto &item = station.key_ring[station.key_head];
        if (item.cipher_type == 6u || item.cipher_type == 9u || item.cipher_type == kCipherSaePassword) {
            erase_secret(station.cached_pmk, sizeof(station.cached_pmk));
            const bool fits = item.key_len && item.key_len <= sizeof(station.cached_pmk);
            if (fits) mem_copy(station.cached_pmk, item.key_data, item.key_len);
            station.cached_pmk_len = fits ? item.key_len : 0u;
            station.cached_pmk_passphrase = item.cipher_type == 9u;
            station.cached_sae_password = item.cipher_type == kCipherSaePassword;
        } /* the session keys come from our handshake; macOS's "clear" is done by leaving */
        erase_secret(&item, sizeof(item));
        station.key_head = (station.key_head + 1u) % StationEndpoint::kKeyRingSize;
    }
    kpi_IOLockUnlock(station.lock);
}

void take_address(Native &n) noexcept {
    auto &station = n.station;
    uint8_t address[6];
    kpi_IOLockLock(station.lock);
    const bool pending = station.mac_pending;
    station.mac_pending = false;
    mem_copy(address, station.pending_address, sizeof(address));
    kpi_IOLockUnlock(station.lock);
    if (!pending) return;
    if (same_bytes(address, n.link.own, 6)) {
        n.address_unset = false;
        return;
    }
    if (n.phase != Phase::kIdle) {
        uint8_t bssid[6];
        current_bssid(n, bssid);
        drop_connection(n);
        post_link_status(n, bssid, false, 0);
    }
    if (mt::remove_interface(n.dev, n.link.own) != mt::Err::kOk ||
        mt::add_interface(n.dev, address) != mt::Err::kOk) {
        klog("[Q8B-WIFI-NATIVE] the card did not take the new address\n");
        (void)mt::add_interface(n.dev, n.link.own);
        n.address_unset = true;
        return;
    }
    mem_copy(n.link.own, address, sizeof(address));
    n.address_unset = false;
    kpi_IOLockLock(station.lock);
    mem_copy(station.radio_address, address, sizeof(address));
    kpi_IOLockUnlock(station.lock);
}

void take_leave(Native &n) noexcept {
    auto &station = n.station;
    kpi_IOLockLock(station.lock);
    const bool leave = station.leave_pending, abort = station.join_abort_pending, off = !station.radio_up;
    station.leave_pending = false;
    station.join_abort_pending = false;
    station.power_pending = false; /* nothing to switch: with the radio off nothing is sent or scanned */
    uint8_t bssid[6];
    mem_copy(bssid, station.active_bss.bssid, sizeof(bssid));
    kpi_IOLockUnlock(station.lock);
    if (off) forget_pmk(station);
    if (!leave && !abort) return;
    const Phase was = n.phase;
    if (was == Phase::kIdle) return;
    drop_connection(n);
    forget_pmk(station);
    post_link_status(n, bssid, false, 0);
    klog("[Q8B-WIFI-NATIVE] left the network (leave=%u abort=%u)\n", leave, abort);
}

void service_join(Native &n) noexcept {
    auto &station = n.station;
    Join j{};
    kpi_IOLockLock(station.lock);
    const bool pending = station.join_pending;
    if (pending) {
        station.join_pending = false;
        mem_copy(j.request, station.join_request, sizeof(j.request));
        erase_secret(station.join_request, sizeof(station.join_request));
        j.usable_pmk = station.cached_pmk_len == sizeof(j.pmk) && !station.cached_pmk_passphrase &&
                       !station.cached_sae_password;
        if (j.usable_pmk) mem_copy(j.pmk, station.cached_pmk, sizeof(j.pmk));
    }
    kpi_IOLockUnlock(station.lock);
    if (!pending) return;
    if (n.phase != Phase::kIdle) {
        uint8_t bssid[6];
        current_bssid(n, bssid);
        drop_connection(n);
        post_link_status(n, bssid, false, 0);
    }
    join(n, j);
    if (n.phase == Phase::kIdle) {
        n.wpa2.reset();
        erase_secret(&n.eapol, sizeof(n.eapol));
        kpi_IOLockLock(station.lock);
        const bool replaced = station.join_pending; /* its key may already be in place */
        kpi_IOLockUnlock(station.lock);
        if (!replaced) forget_pmk(station);
    }
    erase_secret(&j, sizeof(j));
}

void service_eapol(Native &n) noexcept {
    if (!n.eapol.active) return;
    if (n.link.state != mt::LinkState::kAssociated && n.link.state != mt::LinkState::kUp) {
        erase_secret(&n.eapol, sizeof(n.eapol)); /* the link ended while its keys were waiting */
        return;
    }
    CardLink link{n.link};
    const EapolStep step = service_pending_eapol(n.eapol, n.keys, link, now_usec());
    if (!step.done) return;
    klog("[Q8B-WIFI-NATIVE] handshake reply sent=%u new_keys=%u installed=%u\n", step.sent, step.keys,
         step.installed);
    erase_secret(&n.eapol, sizeof(n.eapol));
}

void service_link(Native &n) noexcept {
    if (n.phase == Phase::kIdle) return;
    uint8_t bssid[6];
    current_bssid(n, bssid);
    const bool down = n.link.state == mt::LinkState::kDown;
    const uint16_t reason =
        n.link.fail == mt::LinkFail::kDeauthenticated && n.link.reason ? n.link.reason : kReasonUnspecified;
    if (n.phase == Phase::kConnected) {
        if (!down) return;
        klog("[Q8B-WIFI-NATIVE] link lost: %s (reason %u)\n", mt::fail_name(n.link.fail), n.link.reason);
        drop_connection(n);
        post_deauth(n, reason, bssid);
        return;
    }
    if (n.link.state == mt::LinkState::kUp) {
        n.phase = Phase::kConnected;
        n.report_us = now_usec();
        n.reported_heard = n.link.heard;
        n.reported_rx = n.station.rx_packets;
        n.reported_tx = n.station.tx_packets;
        restart_stats(n);
        kpi_IOLockLock(n.station.lock);
        n.station.connected = true;
        n.station.connect_complete_sent = true;
        kpi_IOLockUnlock(n.station.lock);
        klog("[Q8B-WIFI-NATIVE] connected (bssid=%04x)\n", mac_tag(bssid));
        post_connect_complete(n, bssid, 0, 0);
        return;
    }
    if (!down && now_usec() < n.deadline_us) return;
    /* a wrong password ends here: the access point repeats message 1, deauthenticates or says nothing */
    const uint16_t why = down ? reason : kReasonHandshakeTimeout;
    klog("[Q8B-WIFI-NATIVE] handshake failed (reason %u): wrong password?\n", why);
    drop_connection(n);
    forget_pmk(n.station);
    post_connect_complete(n, bssid, 1, why);
    post_link_status(n, bssid, false, why);
}

void service_tx(Native &n) noexcept {
    auto &station = n.station;
    if (!station.tx) return;
    for (unsigned i = 0; i < kTxPerPass; ++i) {
        kpi_IOLockLock(station.lock);
        auto *packet = station.tx_waiting.front();
        kpi_IOLockUnlock(station.lock);
        if (!packet) return;
        const PacketTransmission done = transmit_skywalk_packet(*station.tx, *packet, send_from_macos, &n);
        if (done == PacketTransmission::Retry) return;
        kpi_IOLockLock(station.lock);
        if (done == PacketTransmission::Sent) ++station.tx_packets;
        station.tx_waiting.pop();
        kpi_IOLockUnlock(station.lock);
    }
}

void deliver_received(Native &n) noexcept {
    const uint32_t count = n.rx_grouped;
    if (!count) return;
    n.rx_grouped = 0;
    if (!deliver_skywalk_packets(*n.station.pool, *n.station.rx, n.rx_group, count)) return;
    kpi_IOLockLock(n.station.lock);
    n.station.rx_packets += count;
    kpi_IOLockUnlock(n.station.lock);
}

namespace {

/* What arrived, by kind, and why frames went no further: to tell what the access point sends (RxDiag). */
void report_kinds(const mt::RxDiag &d) noexcept {
    const auto &e = d.types[0], &r = d.types[1];
    klog("[Q8B-WIFI-NATIVE] ht types: event ring frame=%u tx=%u event=%u other=%u, data ring frame=%u tx=%u "
         "event=%u other=%u\n",
         e[mt::kDiagFrame], e[mt::kDiagTxNotice], e[mt::kDiagEvent], e[mt::kDiagOtherType], r[mt::kDiagFrame],
         r[mt::kDiagTxNotice], r[mt::kDiagEvent], r[mt::kDiagOtherType]);
    klog("[Q8B-WIFI-NATIVE] ht mgmt: assoc=%u probe=%u beacon=%u auth=%u deauth=%u disassoc=%u action=%u, "
         "protected=%u htc=%u bar=%u control=%u\n",
         d.mgmt[1], d.mgmt[5], d.mgmt[8], d.mgmt[11], d.mgmt[12], d.mgmt[10], d.mgmt[13], d.hidden, d.htc,
         d.bar, d.control);
    const auto *a = d.action;
    klog("[Q8B-WIFI-NATIVE] ht action: %u/%u=%u %u/%u=%u %u/%u=%u %u/%u=%u more=%u\n", a[0].category,
         a[0].code, a[0].count, a[1].category, a[1].code, a[1].count, a[2].category, a[2].code, a[2].count,
         a[3].category, a[3].code, a[3].count, d.action_more);
    klog("[Q8B-WIFI-NATIVE] ht bad: fcs=%u icv=%u mic=%u cipher=%u key=%u last_fc=0x%04x last_sec=%u, "
         "unparsed=%u length=%u station=%u convert=%u, repeated=%u\n",
         d.bad_fcs, d.bad_icv, d.bad_mic, d.bad_cipher, d.bad_key, d.bad_fc, d.bad_sec, d.unparsed, d.length,
         d.station, d.convert, d.duplicates);
}

/* With malum_q8b_wifi_ht=1, every 10 s with traffic: what reception did with 802.11n. Counts since the driver
 * started, except the loop's, which are those of the period. */
void report_reception(Native &n) noexcept {
    if (!n.link.reorder || n.phase != Phase::kConnected || now_usec() - n.stats_us < kStatsUs) return;
    const bool traffic = n.station.rx_packets != n.stats_rx || n.station.tx_packets != n.stats_tx;
    if (traffic) {
        const mt::Link &l = n.link;
        const mt::Reorder &r = *l.reorder;
        klog("[Q8B-WIFI-NATIVE] ht rx: addba accepted=%u declined=%u failed=%u, sn=%u no_sn=%u, reordered=%u "
             "missed=%u\n",
             l.addba_taken, l.addba_declined, l.addba_failed, l.numbered, l.unnumbered, r.reordered,
             r.missed);
        klog("[Q8B-WIFI-NATIVE] ht drops: replayed=%u old=%u unprotected=%u bad=%u no_pn=%u amsdu=%u\n",
             l.replayed, r.stale, l.unprotected, l.bad, l.no_pn, l.amsdu);
        klog("[Q8B-WIFI-NATIVE] ht loop: rounds=%u longest_gap_ms=%u most_per_round=%u ring_full=%u "
             "scans=%u\n",
             n.rounds, n.longest_gap_ms, l.burst, l.ring_full, n.scans);
        if (l.diag) report_kinds(*l.diag);
    }
    restart_stats(n);
}

} // namespace

void service_report(Native &n) noexcept {
    report_reception(n);
    if (n.phase != Phase::kConnected || now_usec() - n.report_us < kReportUs) return;
    n.report_us = now_usec();
    /* real counts only: with the access point gone they stay at zero and macOS leaves by itself */
    LinkChange change{};
    change.rx = static_cast<uint32_t>(n.station.rx_packets - n.reported_rx);
    change.firmware.tx = static_cast<uint32_t>(n.station.tx_packets - n.reported_tx);
    change.firmware.beacons = n.link.heard - n.reported_heard;
    change.firmware_known = true;
    n.reported_rx = n.station.rx_packets;
    n.reported_tx = n.station.tx_packets;
    n.reported_heard = n.link.heard;
    kpi_IOLockLock(n.station.lock);
    if (n.link.signal < 0) n.station.cached_rssi = n.link.signal;
    const int16_t rssi = n.station.cached_rssi;
    kpi_IOLockUnlock(n.station.lock);
    uint8_t message[kLinkQualityBytes];
    write_link_quality(message, change, rssi, 0, n.link.ht ? kHtMbps : kLegacyMbps);
    post(n, kMessageLinkQuality, message, sizeof(message));
}

} // namespace malum::q8b_wifi_native
