#pragma once
/* The connection cases of tests/q8b_wifi_native_driver.cpp, which includes this inside namespace host after the
 * stubs and the helpers these use. */

/* ---- connecting, against the fake access point of q8b_wifi_native_card.hpp ---- */

using card::g_ap;
using malum::wifi_native::native::g_completed;
using malum::wifi_native::native::g_delivered;
using malum::wifi_native::native::g_packets_mutex;
using malum::wifi_native::native::kMessageDeauthDisassoc;
using malum::wifi_native::native::kMessageLinkQuality;
using malum::wifi_native::native::kMessageLinkStatusInd;
using malum::wifi_native::native::PacketTransmission;

/* The card belongs to the worker: the test hands it what happens on the air. */
void on_worker(const std::function<void()> &job) {
    std::atomic<bool> done{false};
    {
        std::lock_guard<std::mutex> guard(g_jobs_mutex);
        g_jobs.push_back([&] {
            job();
            done = true;
        });
    }
    CHECK(wait_for([&] { return done.load(); }));
}

int count_events(uint32_t type, int from = 0) {
    int n = 0;
    for (int i = from; i < g_event_count.load(); ++i)
        n += g_events[i].type == type;
    return n;
}

const ScanEventRecord &last_event(uint32_t type) {
    for (int i = g_event_count.load(); i-- > 0;)
        if (g_events[i].type == type) return g_events[i];
    CHECK(!"no such event");
    return g_events[0];
}

template <typename Read> bool locked_wait(StationEndpoint &station, Read read) {
    return wait_for([&] {
        kpi_IOLockLock(station.lock);
        const bool done = read();
        kpi_IOLockUnlock(station.lock);
        return done;
    });
}

StationEndpoint *on_the_air() {
    card::g_air.push_back({beacon(1, "test", 36, true, kPsk), 36, -48});
    return started();
}

void ask_to_join(StationEndpoint &station, const uint8_t *pmk = g_ap.pmk, uint8_t auth = 0x08) {
    kpi_IOLockLock(station.lock);
    std::memcpy(station.cached_pmk, pmk, 32);
    station.cached_pmk_len = 32;
    station.cached_pmk_passphrase = station.cached_sae_password = false;
    queue_join(station, card::AccessPoint::kBssid);
    station.join_request[0x14] = auth;
    if (auth == 0) station.join_request[0x15] = 0;
    kpi_IOLockUnlock(station.lock);
}

void connected(StationEndpoint &station) {
    ask_to_join(station);
    CHECK(wait_for([] { return count_events(kMessageConnectComplete) == 1; }));
    CHECK(last_event(kMessageConnectComplete).payload[0] == 0);
    CHECK(locked_wait(station, [&] { return station.connected; }));
}

bool pmk_gone(StationEndpoint &station) {
    bool zero = station.cached_pmk_len == 0;
    for (uint8_t byte : station.cached_pmk)
        zero = zero && byte == 0;
    return zero;
}

void send_from_macos(StationEndpoint &station, ::IOSkywalkPacket &packet) {
    kpi_IOLockLock(station.lock);
    CHECK(station.tx_waiting.push(0, &packet));
    kpi_IOLockUnlock(station.lock);
}

size_t completed() {
    std::lock_guard<std::mutex> guard(g_packets_mutex);
    return g_completed.size();
}

size_t delivered() {
    std::lock_guard<std::mutex> guard(g_packets_mutex);
    return g_delivered.size();
}

Bytes ethernet_from_us(const StationEndpoint &station, uint16_t type) {
    Bytes f = {2, 9, 9, 9, 9, 9};
    f.insert(f.end(), station.radio_address, station.radio_address + 6);
    f.push_back(static_cast<uint8_t>(type >> 8));
    f.push_back(static_cast<uint8_t>(type));
    f.resize(60, 0x33);
    return f;
}

void case_connect() {
    StationEndpoint *station = on_the_air();
    connected(*station);
    const uint32_t order[5] = {kMessageAssocComplete, kMessageSetSsidComplete, kMessageLinkStatusInd,
                               kMessageConnectComplete};
    CHECK(g_event_count.load() == 4);
    for (int i = 0; i < 4; ++i)
        CHECK(g_events[i].type == order[i]);
    CHECK(g_events[0].payload[0] == 0 && g_events[1].payload[0] == 0);
    CHECK(g_ap.m2.load() == 1 && g_ap.m4.load() == 1);
    CHECK(std::memcmp(g_ap.station, station->address, 6) == 0); /* the address macOS knows */
    kpi_IOLockLock(station->lock);
    CHECK(station->associated && station->active_bss.channel == 36 && station->cached_rssi < 0);
    CHECK(station->active_beacon_len > kWclBeaconHeaderBytes && station->active_rsn_len == 22);
    CHECK(station->active_rsn[0] == 48 &&
          std::memcmp(station->active_bss.bssid, card::AccessPoint::kBssid, 6) == 0);
    kpi_IOLockUnlock(station->lock);

    on_worker([] { g_ap.ethernet(0x0800, Bytes(40, 0x44)); });
    CHECK(wait_for([] { return delivered() == 1; }));
    CHECK(g_delivered[0].size() == 14 + 40 && g_delivered[0][12] == 8 && g_delivered[0][14] == 0x44);
    CHECK(std::memcmp(g_delivered[0].data(), station->address, 6) == 0);
    CHECK(locked_wait(*station, [&] { return station->rx_packets == 1; }));

    ::IOSkywalkPacket out{ethernet_from_us(*station, 0x0800)};
    send_from_macos(*station, out);
    CHECK(wait_for([] { return completed() == 1; }));
    CHECK(g_completed[0].second == PacketTransmission::Sent);
    on_worker([&] { CHECK(g_ap.data.size() == 1 && g_ap.data[0] == out.frame && g_ap.data_protected[0]); });
    CHECK(locked_wait(*station, [&] { return station->tx_packets == 1; }));

    on_worker([] { g_ap.group_message(); }); /* the group key is renewed */
    CHECK(wait_for([] { return g_ap.g2.load() == 1; }));
    CHECK(count_events(kMessageConnectComplete) == 1 && delivered() == 1); /* EAPOL is not macOS's */

    const int before = g_event_count.load();
    g_clock_skip_us += 5100000;
    CHECK(wait_for([&] { return count_events(kMessageLinkQuality, before) == 1; }));
}

void case_wrong_password() {
    StationEndpoint *station = on_the_air();
    uint8_t other[32];
    std::memcpy(other, g_ap.pmk, 32);
    other[0] ^= 1;
    ask_to_join(*station, other);
    CHECK(wait_for([] { return count_events(kMessageConnectComplete) == 1; }));
    CHECK(last_event(kMessageConnectComplete).payload[0] == 1);
    CHECK(wait_for([] { return count_events(kMessageLinkStatusInd) == 2; })); /* up, then down */
    CHECK(locked_wait(*station,
                      [&] { return !station->connected && !station->associated && pmk_gone(*station); }));
    CHECK(g_ap.m4.load() == 0 && count_events(kMessageDeauthDisassoc) == 0);
}

/* The access point says nothing after message 2: the handshake times out. */
void case_handshake_timeout() {
    g_ap.silent_m2 = true;
    StationEndpoint *station = on_the_air();
    ask_to_join(*station);
    CHECK(wait_for([] { return g_ap.m2.load() == 1; }));
    CHECK(count_events(kMessageConnectComplete) == 0);
    ::IOSkywalkPacket early{ethernet_from_us(*station, 0x0800)};
    send_from_macos(*station, early);
    CHECK(wait_for([] { return completed() == 1; }));
    CHECK(g_completed[0].second == PacketTransmission::Dropped); /* no keys, no data */
    g_clock_skip_us += 9000000;
    CHECK(wait_for([] { return count_events(kMessageConnectComplete) == 1; }));
    CHECK(last_event(kMessageConnectComplete).payload[0] == 1);
    CHECK(locked_wait(*station, [&] { return !station->associated && pmk_gone(*station); }));
    CHECK(wait_for([] { return g_ap.deauths.load() == 1; }));
}

void case_no_answer() {
    g_ap.silent_auth = true;
    StationEndpoint *station = on_the_air();
    ask_to_join(*station);
    CHECK(wait_for([] { return count_events(kMessageConnectComplete) == 1; }));
    CHECK(g_event_count.load() == 3 && g_events[0].payload[0] == 1);
    CHECK(locked_wait(*station, [&] { return !station->associated && pmk_gone(*station); }));
}

/* What this driver cannot do is refused, and nothing is sent to the access point. */
void case_unsupported() {
    StationEndpoint *station = on_the_air();
    ask_to_join(*station, g_ap.pmk, 0); /* open */
    CHECK(wait_for([] { return count_events(kMessageConnectComplete) == 1; }));
    CHECK(last_event(kMessageConnectComplete).payload[0] == 1 && g_ap.auths.load() == 0);
    kpi_IOLockLock(station->lock);
    queue_join(*station, card::AccessPoint::kBssid); /* without any key */
    kpi_IOLockUnlock(station->lock);
    CHECK(wait_for([] { return count_events(kMessageConnectComplete) == 2; }));
    CHECK(last_event(kMessageConnectComplete).payload[0] == 1 && g_ap.auths.load() == 0);
}

void case_leave() {
    StationEndpoint *station = on_the_air();
    connected(*station);
    const int before = g_event_count.load();
    kpi_IOLockLock(station->lock);
    station->leave_pending = true;
    kpi_IOLockUnlock(station->lock);
    CHECK(locked_wait(*station,
                      [&] { return !station->connected && !station->associated && pmk_gone(*station); }));
    CHECK(wait_for([&] { return count_events(kMessageLinkStatusInd, before) == 1; }));
    CHECK(wait_for([] { return g_ap.deauths.load() == 1; }));
    ::IOSkywalkPacket late{ethernet_from_us(*station, 0x0800)};
    send_from_macos(*station, late);
    CHECK(wait_for([] { return completed() == 1; }));
    CHECK(g_completed[0].second == PacketTransmission::Dropped);
}

void case_deauthenticated() {
    StationEndpoint *station = on_the_air();
    connected(*station);
    on_worker([] { g_ap.management(0xc0, {3, 0}); });
    CHECK(wait_for([] { return count_events(kMessageDeauthDisassoc) == 1; }));
    CHECK(locked_wait(*station, [&] { return !station->connected && !station->associated; }));
    CHECK(count_events(kMessageConnectComplete) == 1);
}

void case_power_off_connected() {
    StationEndpoint *station = on_the_air();
    connected(*station);
    const int before = g_event_count.load();
    kpi_IOLockLock(station->lock);
    station->radio_up = false;
    station->power_pending = station->leave_pending = true;
    kpi_IOLockUnlock(station->lock);
    CHECK(wait_for([&] { return count_events(kMessageLinkStatusInd, before) == 1; }));
    CHECK(locked_wait(*station, [&] { return !station->connected && pmk_gone(*station); }));
}

/* A scan while connected: the link stays, and data goes on afterwards. */
void case_scan_connected() {
    StationEndpoint *station = on_the_air();
    connected(*station);
    const int before = g_event_count.load();
    queue_scan(*station);
    CHECK(scan_end(before) == 0);
    CHECK(count_events(kWclBeacon, before) == 1);
    on_worker([] { g_ap.ethernet(0x0800, Bytes(30, 1)); });
    CHECK(wait_for([] { return delivered() == 1; }));
    CHECK(count_events(kMessageDeauthDisassoc) == 0);
}

/* macOS takes a private address before joining: the card must answer to it. */
void case_private_address() {
    StationEndpoint *station = on_the_air();
    const uint8_t chosen[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    kpi_IOLockLock(station->lock);
    std::memcpy(station->pending_address, chosen, 6);
    station->mac_pending = true;
    kpi_IOLockUnlock(station->lock);
    connected(*station);
    CHECK(std::memcmp(g_ap.station, chosen, 6) == 0);
    on_worker([&] {
        const Bytes &last = card::g_interfaces.back();
        CHECK(std::memcmp(last.data() + 10, chosen, 6) == 0);
    });
}

/* The join is cancelled while the access point is silent. */
void case_abort_join() {
    g_ap.silent_m2 = true;
    StationEndpoint *station = on_the_air();
    ask_to_join(*station);
    CHECK(wait_for([] { return g_ap.m2.load() == 1; }));
    const int before = g_event_count.load();
    kpi_IOLockLock(station->lock);
    station->join_abort_pending = true;
    kpi_IOLockUnlock(station->lock);
    CHECK(wait_for([&] { return count_events(kMessageLinkStatusInd, before) == 1; }));
    CHECK(locked_wait(*station, [&] { return !station->associated && pmk_gone(*station); }));
    CHECK(count_events(kMessageConnectComplete) == 0);
}

void case_tx() {
    StationEndpoint *station = started();
    static ::IOSkywalkPacket a{Bytes(60, 1)}, b{Bytes(60, 2)};
    send_from_macos(*station, a);
    send_from_macos(*station, b);
    CHECK(wait_for([] { return completed() == 2; }));
    CHECK(g_completed[0].first == &a && g_completed[1].first == &b);
    CHECK(g_completed[0].second == PacketTransmission::Dropped);
    CHECK(locked_wait(*station, [&] { return station->tx_waiting.count() == 0; }));
}
