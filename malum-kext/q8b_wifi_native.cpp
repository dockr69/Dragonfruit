/* See q8b_wifi_native.hpp. Step 1 of the native Wi-Fi plan: the IO80211 registration path of
 * wifi_native_registry.cpp is reused. This file owns the StationEndpoint and a small worker that
 * answers radio power and status, answers a scan empty, reports a join as failed, and discards keys and
 * packets. There is no radio in this step, so the worker polls (the registry's wake_worker is a no-op without the SDIO dat1 kick).
 * No network name, BSSID or full MAC address goes to the log. */
#include "q8b_wifi_native.hpp"

#include "kheap.hpp"
#include "q8b_pcie.hpp"
#include "usb_mac.hpp"
#include "vma2_kpi.hpp"
#include "wifi_io80211_26b131.hpp"
#include "wifi_native_registry.hpp"
#include "wifi_native_skywalk.hpp"
#include "wifi_native_scan_worker.hpp"
#include "wifi_native_wcl_kernel.hpp"

namespace malum::q8b_wifi_native {

namespace {

using malum::wifi_native::erase_secret;
using malum::wifi_native::native::post_stock_scan_event;
using malum::wifi_native::native::ScanEvents;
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
    bool scan_done = false;
    bool join_failed = false;
    uint8_t bssid[6]{};
};

/* Takes the queued requests. There is no radio in this step: power is acknowledged (the registry
 * already set radio_up), a scan ends empty, a join fails, and keys are wiped unused. */
Replies take_requests(StationEndpoint &station) noexcept {
    Replies replies;
    kpi_IOLockLock(station.lock);
    station.power_pending = false;
    replies.scan_done = station.scan_pending;
    station.scan_pending = false;
    station.scan_abort_pending = false;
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

void worker(void *context) noexcept {
    auto *station = static_cast<StationEndpoint *>(context);
    station_mac(station->address); /* the registry reads station.address when it starts the station */
    for (unsigned i = 0; i < 6u; ++i)
        station->radio_address[i] = station->address[i];
    /* The station is still owned exclusively here: set the radio "on" before registering, so the menu
     * never sees a window in which the interface exists but reports the radio off. */
    station->radio_up = true;
    station->power_target = true;
    klog("[Q8B-WIFI-NATIVE] registering the Wi-Fi interface (step 1: radio and status only)\n");
    if (!start_mac80211_service(*station)) {
        klog("[Q8B-WIFI-NATIVE] registration failed; nothing is published\n");
        kpi_IOLockFree(station->lock);
        station->lock = nullptr;
        kpi_IOExitThread();
        return;
    }
    for (;;) {
        const Replies replies = take_requests(*station);
        if (replies.scan_done) {
            /* No network is reported, only the done event. Step 2 fills it. */
            ScanEvents events(post_stock_scan_event, &station->wcl, station->scan_event);
            events.complete(kIOReturnSuccess);
        }
        if (replies.join_failed) report_join_failure(*station, replies.bssid);
        drop_packets(*station);
        kpi_IOSleep(10);
    }
}

StationEndpoint *g_station = nullptr;

} // namespace

void start_if_requested() noexcept {
    int on = 0;
    if (!kpi_PE_parse_boot_argn("malum_q8b_wifi", &on, sizeof(on)) || on != 2) return;
    if (!malum::q8b_pcie::on_board()) {
        klog("[Q8B-WIFI-NATIVE] not an SC8280XP: skipped\n");
        return;
    }
    if (g_station) return; /* one station per boot */
    auto *station = malum::kheap::array<StationEndpoint>(1);
    if (!station) {
        klog("[Q8B-WIFI-NATIVE] no memory for the station\n");
        return;
    }
    station->lock = kpi_IOLockAlloc();
    if (!station->lock) {
        klog("[Q8B-WIFI-NATIVE] no lock for the station\n");
        return;
    }
    station->radio = nullptr; /* no ControlLink in this step */
    station->dat1 = nullptr;  /* no SDIO interrupt; the worker polls */
    if (!kpi_IOCreateThread(worker, station)) {
        klog("[Q8B-WIFI-NATIVE] no thread for the worker\n");
        kpi_IOLockFree(station->lock);
        station->lock = nullptr;
        return;
    }
    g_station = station; /* published only once every step above succeeded */
}

} // namespace malum::q8b_wifi_native
