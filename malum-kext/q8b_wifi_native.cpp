/* See q8b_wifi_native.hpp. Step 1 of the native Wi-Fi plan: the IO80211 registration path in
 * wifi_native_registry.cpp is reused unchanged. This file owns the StationEndpoint and a small worker
 * that answers radio power and status, answers a scan empty, and refuses a join. There is no radio in
 * this step, so the worker polls (the registry's wake_worker is a no-op without the SDIO dat1 kick).
 * No network name, BSSID or full MAC address goes to the log. */
#include "q8b_wifi_native.hpp"

#include "kheap.hpp"
#include "q8b_pcie.hpp"
#include "usb_mac.hpp"
#include "vma2_kpi.hpp"
#include "wifi_native_registry.hpp"
#include "wifi_native_scan_worker.hpp"
#include "wifi_native_wcl_kernel.hpp"

namespace malum::q8b_wifi_native {

namespace {

using malum::wifi_native::native::post_stock_scan_event;
using malum::wifi_native::native::ScanEvents;
using malum::wifi_native::native::start_mac80211_service;
using malum::wifi_native::native::StationEndpoint;

void release(void *o) noexcept {
    if (o) kpi_OSObject_release(static_cast<const malum::OSObject *>(o));
}

/* The board serial from the NVMe controller, read the way eth_q8b.cpp and usbdev_q8b.cpp read it. */
const char *board_serial(size_t &n) noexcept {
    malum::OSDictionary *match = kpi_IOService_serviceMatching("MalumQ8BNVMeController", nullptr);
    malum::IOService *nvme = match ? kpi_IOService_copyMatchingService(match) : nullptr;
    release(match);
    const malum::OSObject *s = nvme ? kpi_IORegistryEntry_getProperty(nvme, "Serial Number") : nullptr;
    const char *serial = s ? kpi_OSString_getCStringNoCopy(s) : nullptr;
    n = 0u;
    while (serial && serial[n] != '\0' && n < 64u) ++n;
    return serial ? serial : "";
}

/* A stable locally administered unicast address from the board serial, kept apart from USB's and
 * Ethernet's by the "/wifi" tag, the same way eth::derive_mac tags "/eth<N>". The tag also keeps an
 * empty serial from falling back to USB's fixed address. */
void station_mac(uint8_t out[6]) noexcept {
    size_t n = 0u;
    const char *serial = board_serial(n);
    uint8_t buf[64 + 5];
    size_t k = 0u;
    for (; k < n && k < 64u; ++k) buf[k] = static_cast<uint8_t>(serial[k]);
    const uint8_t tag[5] = {'/', 'w', 'i', 'f', 'i'};
    for (uint8_t c : tag) buf[k++] = c;
    malum::usb_mac::derive(buf, k, out);
}

/* Answers the queued requests under the lock. There is no radio in this step: power is acknowledged
 * (the registry already set radio_up), a scan is marked for an empty answer, and a join is refused.
 * Returns true when the caller should post the empty scan-done event; it does so outside the lock so
 * the IO80211 command gate never runs while the lock is held. */
bool service(StationEndpoint &station) noexcept {
    bool scan = false;
    kpi_IOLockLock(station.lock);
    station.power_pending = false; /* no radio in this step: a power request is acknowledged at once;
                                    * the registry already set radio_up and power_target together */
    if (station.scan_pending || station.scan_running) {
        station.scan_pending = false;
        station.scan_running = false;
        scan = true;
    }
    station.scan_abort_pending = false;
    if (station.join_pending) {
        station.join_pending = false; /* refused: nothing is associated, step 3 joins over the MT7925 */
        station.associated = false;
        station.connected = false;
    }
    station.leave_pending = false;
    station.leave_involuntary = false;
    station.join_abort_pending = false;
    station.mac_pending = false;
    station.country_pending = false;
    kpi_IOLockUnlock(station.lock);
    return scan;
}

void worker(void *context) noexcept {
    auto *station = static_cast<StationEndpoint *>(context);
    station_mac(station->address); /* the registry reads station.address when it starts the station */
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
        if (service(*station)) {
            /* Answer the scan empty: no network is reported, only the done event. Step 2 fills it. */
            ScanEvents events(post_stock_scan_event, &station->wcl, station->scan_event);
            events.complete(kIOReturnSuccess);
        }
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