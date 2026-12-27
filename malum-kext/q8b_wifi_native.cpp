/* See q8b_wifi_native.hpp. This file brings the card up, registers the interface and runs the worker: radio power,
 * scans (q8b_wifi_native_scan.cpp), a join reported as failed, keys and packets discarded. The card is polled.
 * No network name, BSSID or full MAC address goes to the log. */
#include "q8b_wifi_native.hpp"

#include "bt_wlan_gate.hpp"
#include "kheap.hpp"
#include "mt7925_bt_usb.hpp"
#include "q8b_pcie.hpp"
#include "q8b_wifi_hw.hpp"
#include "q8b_wifi_native_state.hpp"
#include "usb_mac.hpp"
#include "vma2_kpi.hpp"
#include "wifi_io80211_26b131.hpp"
#include "wifi_native_skywalk.hpp"
#include "wifi_native_scan_worker.hpp"
#include "wifi_native_wcl_kernel.hpp"

namespace malum::q8b_wifi_native {

bool stop_requested(const Native &n) noexcept {
    return __atomic_load_n(&n.stop, __ATOMIC_ACQUIRE);
}

namespace {

namespace mt = malum::mt7925;
namespace hw = malum::q8b_wifi_hw;
using malum::wifi_native::erase_secret;
using malum::wifi_native::native::post_stock_scan_event;
using malum::wifi_native::native::start_mac80211_service;
using malum::wifi_native::native::StationEndpoint;
using malum::wifi_native::native::transmit_skywalk_packet;

void release(void *o) noexcept {
    if (o) kpi_OSObject_release(static_cast<const malum::OSObject *>(o));
}

/* A stable locally administered unicast address from the board serial (the NVMe controller's, as for
 * USB and Ethernet). The "/wifi" tag keeps it apart from theirs, also when there is no serial. */
void station_mac(uint8_t out[6]) noexcept {
    malum::OSDictionary *match = kpi_IOService_serviceMatching("MalumQ8BNVMeController", nullptr);
    malum::IOService *nvme = match ? kpi_IOService_copyMatchingService(match) : nullptr;
    release(match);
    const malum::OSObject *property = nvme ? kpi_IORegistryEntry_getProperty(nvme, "Serial Number") : nullptr;
    const char *serial = property ? kpi_OSString_getCStringNoCopy(property) : nullptr;
    constexpr uint8_t tag[] = {'/', 'w', 'i', 'f', 'i'};
    uint8_t seed[64 + sizeof(tag)];
    size_t length = 0u;
    while (serial && length < 64u && serial[length] != '\0') {
        seed[length] = static_cast<uint8_t>(serial[length]);
        ++length;
    }
    for (uint8_t c : tag)
        seed[length++] = c;
    release(nvme);
    malum::usb_mac::derive(seed, length, out);
}

/* What the worker still has to tell macOS once the lock is dropped: the IO80211 command gate never
 * runs while the lock is held. */
struct Replies {
    bool join_failed = false;
    uint8_t bssid[6]{};
};

/* Takes the queued requests but the scan: power is acknowledged (the registry already set radio_up; off stops
 * scanning and nothing is sent), a join fails, and keys are wiped unused. */
Replies take_requests(StationEndpoint &station) noexcept {
    Replies replies;
    kpi_IOLockLock(station.lock);
    station.power_pending = false;
    if (station.join_pending) {
        station.join_pending = false;
        replies.join_failed = true;
        malum::wifi_native::native::WclJoinRequest request{};
        malum::wifi_native::native::WclJoinCandidate candidate{};
        if (malum::wifi_native::native::read_wcl_join_request(
                {station.join_request, sizeof(station.join_request)}, request) ==
                malum::wifi_native::native::JoinRequestResult::Valid &&
            request.candidate_at(0, candidate))
            for (unsigned i = 0; i < 6u; ++i)
                replies.bssid[i] = candidate.bssid[i];
        erase_secret(station.join_request, sizeof(station.join_request));
    }
    erase_secret(station.cached_pmk, sizeof(station.cached_pmk));
    station.cached_pmk_len = 0u;
    while (station.key_head != station.key_tail) {
        erase_secret(&station.key_ring[station.key_head], sizeof(station.key_ring[0]));
        station.key_head = (station.key_head + 1u) % StationEndpoint::kKeyRingSize;
    }
    station.leave_pending = false;
    station.leave_involuntary = false;
    station.join_abort_pending = false;
    if (station.mac_pending) {
        station.mac_pending = false;
        for (unsigned i = 0; i < 6u; ++i)
            station.radio_address[i] = station.pending_address[i];
    }
    station.country_pending = false;
    kpi_IOLockUnlock(station.lock);
    return replies;
}

/* The three events that end a join, with the status and reason the Pi 5's worker reports for a join it
 * could not submit (post_assoc_failure in wifi_native_boot.cpp). */
void report_join_failure(StationEndpoint &station, const uint8_t *bssid) noexcept {
    using namespace malum::wifi_native::native;
    uint8_t assoc[kAssocEventBytes];
    write_assoc_event(assoc, 1, 1, true, bssid);
    post_stock_scan_event(&station.wcl, kMessageAssocComplete, {assoc, sizeof(assoc)});
    uint8_t set_ssid[kSetSsidEventBytes];
    write_set_ssid_event(set_ssid, 1, 1, bssid);
    post_stock_scan_event(&station.wcl, kMessageSetSsidComplete, {set_ssid, sizeof(set_ssid)});
    uint8_t connect[kConnectCompleteBytes];
    write_connect_complete_event(connect, 1, 1, bssid);
    post_stock_scan_event(&station.wcl, kMessageConnectComplete, {connect, sizeof(connect)});
}

/* Completes what macOS has submitted as dropped, so that its packets return to the pool. */
void drop_packets(StationEndpoint &station) noexcept {
    for (;;) {
        kpi_IOLockLock(station.lock);
        auto *packet = station.tx ? station.tx_waiting.front() : nullptr;
        if (packet) station.tx_waiting.pop();
        kpi_IOLockUnlock(station.lock);
        if (!packet) return;
        (void)transmit_skywalk_packet(*station.tx, *packet, nullptr, nullptr);
    }
}

/* The MT7925 shares one chip between its PCIe WLAN and its USB Bluetooth, and a WLAN reset during the
 * Bluetooth firmware download breaks Bluetooth (bt_wlan_gate.hpp). */
void wait_for_bluetooth() noexcept {
    namespace gate = malum::bt_wlan_gate;
    const gate::Outcome o = gate::wait([] { return malum::bt_usb::gate_phase(); }, [] { return now_usec(); },
                                       [] { kpi_IOSleep(50u); });
    klog("[Q8B-WIFI-NATIVE] starting after %llu ms at the gate: %s\n",
         static_cast<unsigned long long>(o.waited_us / 1000u), gate::why(o.bt));
}

/* The card up to the point where it scans, with the interface's address as macOS will know it. */
bool open_radio(Native &n) noexcept {
    mt::Io io{};
    if (!hw::open_card(io) || !hw::state_readable(io) || !hw::bring_up(n.dev, io, n.cap, n.station.address))
        return false;
    const uint32_t bands = 1u << wlan::kBand2g | (n.cap.has_5ghz ? 1u << wlan::kBand5g : 0u);
    return hw::stage("channel list", mt::set_domain(n.dev, bands));
}

void close_card(Native &n) noexcept {
    if (hw::mastering()) hw::master_off(n.dev.io);
}

void step(Native &n) noexcept {
    const Replies replies = take_requests(n.station);
    const uint64_t now = now_usec();
    const uint32_t elapsed = static_cast<uint32_t>((now - n.polled_us) / 1000u);
    n.polled_us += uint64_t{elapsed} * 1000u;
    (void)mt::poll(n.link, elapsed); /* keeps the card's receive rings empty */
    if (replies.join_failed) report_join_failure(n.station, replies.bssid);
    complete_dropped_scans(n);
    service_scan(n);
    drop_packets(n.station);
}

void worker(void *context) noexcept {
    auto &n = *static_cast<Native *>(context);
    auto *station = &n.station;
    station_mac(station->address); /* the registry reads station.address when it starts the station */
    for (unsigned i = 0; i < 6u; ++i)
        station->radio_address[i] = n.link.own[i] = station->address[i];
    wait_for_bluetooth();
    bool up = !stop_requested(n) && open_radio(n);
    if (!up) {
        klog("[Q8B-WIFI-NATIVE] the card did not come up; nothing is published\n");
    } else {
        n.link.dev = &n.dev;
        fill_channels(station->channels, n.cap.has_5ghz);
        /* The station is still owned exclusively here: set the radio "on" before registering, so the menu
         * never sees a window in which the interface exists but reports the radio off. */
        station->radio_up = true;
        station->power_target = true;
        klog("[Q8B-WIFI-NATIVE] registering the Wi-Fi interface (scan; joining is not connected yet)\n");
        up = start_mac80211_service(*station);
        if (!up) klog("[Q8B-WIFI-NATIVE] registration failed; nothing is published\n");
    }
    if (up) {
        n.polled_us = now_usec();
        while (!stop_requested(n)) {
            step(n);
            kpi_IOSleep(10);
        }
    } else {
        kpi_IOLockFree(station->lock);
        station->lock = nullptr;
    }
    close_card(n);
    __atomic_store_n(&n.stopped, true, __ATOMIC_RELEASE);
    kpi_IOExitThread();
}

Native *g_native = nullptr;

} // namespace

void start_if_requested() noexcept {
    int on = 0;
    if (!kpi_PE_parse_boot_argn("malum_q8b_wifi", &on, sizeof(on)) || on != 2) return;
    if (!malum::q8b_pcie::on_board()) {
        klog("[Q8B-WIFI-NATIVE] not an SC8280XP: skipped\n");
        return;
    }
    if (g_native) return; /* one station per boot */
    auto *native = malum::kheap::array<Native>(1);
    if (!native) {
        klog("[Q8B-WIFI-NATIVE] no memory for the station\n");
        return;
    }
    auto *station = &native->station;
    station->lock = kpi_IOLockAlloc();
    if (!station->lock) {
        klog("[Q8B-WIFI-NATIVE] no lock for the station\n");
        return;
    }
    station->radio = nullptr; /* no ControlLink in this step */
    station->dat1 = nullptr;  /* no SDIO interrupt; the worker polls */
    if (!kpi_IOCreateThread(worker, native)) {
        klog("[Q8B-WIFI-NATIVE] no thread for the worker\n");
        kpi_IOLockFree(station->lock);
        station->lock = nullptr;
        return;
    }
    g_native = native; /* published only once every step above succeeded */
}

void quiesce() noexcept {
    Native *n = g_native;
    if (!n) return;
    __atomic_store_n(&n->stop, true, __ATOMIC_RELEASE);
    for (unsigned ms = 0; ms < 3000u && !__atomic_load_n(&n->stopped, __ATOMIC_ACQUIRE); ms += 10u)
        kpi_IOSleep(10);
    /* The worker stops the card itself; if it cannot, the DMA still has to end before the reset. */
    if (!__atomic_load_n(&n->stopped, __ATOMIC_ACQUIRE)) close_card(*n);
}

} // namespace malum::q8b_wifi_native
