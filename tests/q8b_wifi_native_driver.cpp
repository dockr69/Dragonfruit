/* Host test for the Q8B native Wi-Fi worker (malum-kext/q8b_wifi_native.cpp), step 1 of
 * docs/research/2026-12-24-q8b-wifi-native-plan.md: registration order, a failure in every step
 * (nothing stays half-registered and the boot goes on), jobs queued before the worker starts, and
 * the radio-off/on acknowledgement. The worker itself is compiled in against stubbed KPIs and a fake
 * start_mac80211_service; the real ScanEvents and WCL beacon writer are linked in unchanged. Each
 * scenario runs as its own process because the worker polls forever by design. */

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unistd.h>

#include "vma2_kpi.hpp"

/* The kernel resolves these two data symbols through the linker script (vma2_kpi_addrs.ld); the host
 * test completes the opaque types and gives them stand-ins so the inline DeviceTree read links. The
 * worker translation unit only ever sees the forward declarations, so there is a single definition. */
namespace malum {
struct OSMetaClass {
    uint64_t storage[4];
};
struct IOLock {
    std::mutex m;
};
} // namespace malum
extern "C" const malum::OSMetaClass kpi_gMetaClass_OSData{};
extern "C" const malum::IORegistryPlane *const kpi_gIODTPlane = nullptr;

#include "q8b_wifi_native.hpp"
#include "usb_mac.hpp"
#include "wifi_io80211_26b131.hpp"
#include "wifi_native_skywalk.hpp"
#include "wifi_native_registry.hpp"

namespace host {

#define CHECK(condition)                                                                                     \
    do {                                                                                                     \
        if (!(condition)) {                                                                                  \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                             \
            std::fflush(nullptr);                                                                            \
            std::_Exit(1);                                                                                   \
        }                                                                                                    \
    } while (false)

/* Stub-controlled state, set by each scenario before start_if_requested(). */
int g_boot_arg = -1;       /* value of malum_q8b_wifi; -1: the argument is absent */
bool g_on_board = true;    /* the DeviceTree names an SC8280XP */
const char *g_serial = ""; /* the NVMe "Serial Number" */
bool g_lock_alloc_fail = false;
bool g_thread_create_fail = false;
bool g_reg_result = true;         /* what the fake start_mac80211_service returns */
bool g_scan_before_start = false; /* the fake queues a scan while registering */

std::atomic<int> g_threads_created{0};
std::atomic<int> g_alloc_count{0};
std::atomic<int> g_lock_freed{0};

/* What the fake start_mac80211_service saw at the moment of registration. */
malum::wifi_native::native::StationEndpoint *g_station_seen = nullptr;
uint8_t g_address_at_start[6]{};
bool g_radio_up_at_start = false;
malum::IOLock *g_lock_at_start = nullptr;
std::atomic<int> g_start_calls{0};

struct ScanEventRecord {
    void *context;
    uint32_t type;
    uint8_t payload[8];
    size_t count;
};
ScanEventRecord g_events[16];
std::atomic<int> g_event_count{0};
std::mutex g_events_mutex;
const void *g_dropped[8]{};
std::atomic<int> g_dropped_count{0};

/* Opaque fake objects: only ever handed back through the stubs below, never dereferenced. */
constexpr uintptr_t kFakeDict = 0x1001;
constexpr uintptr_t kFakeNvme = 0x1002;
constexpr uintptr_t kFakeString = 0x1003;
constexpr uintptr_t kFakeDtEntry = 0x1004;
constexpr uintptr_t kFakeOsData = 0x1005;
std::atomic<int> g_nvme_releases{0};

/* "Qualcomm SC8280XP", the name the loader's DeviceTree gives the SoC (q8b_pcie.hpp on_board). */
const char kSocName[] = "Qualcomm SC8280XP";

template <typename Pred> bool wait_for(Pred pred, int timeout_ms = 3000) {
    for (int waited = 0; waited < timeout_ms; waited += 5) {
        if (pred()) return true;
        usleep(5000);
    }
    return pred();
}

} // namespace host

/* ---- KPI stubs (extern "C" to match the declarations in vma2_kpi.hpp) ---- */

extern "C" void malum_darwin_iolog_tramp(const char *fmt, const uint64_t *, size_t) {
    std::fprintf(stderr, "[klog] %s\n", fmt);
}

extern "C" void kpi_OSObject_release(const malum::OSObject *object) {
    if (object == reinterpret_cast<const malum::OSObject *>(host::kFakeNvme)) host::g_nvme_releases++;
}

extern "C" void kpi_bzero(void *dst, size_t len) {
    std::memset(dst, 0, len);
}

extern "C" void *kpi_IOMallocData(size_t size) {
    host::g_alloc_count++;
    return std::malloc(size);
}

extern "C" malum::IOLock *kpi_IOLockAlloc(void) {
    if (host::g_lock_alloc_fail) return nullptr;
    return new malum::IOLock;
}

extern "C" void kpi_IOLockLock(malum::IOLock *lock) {
    lock->m.lock();
}

extern "C" void kpi_IOLockUnlock(malum::IOLock *lock) {
    lock->m.unlock();
}

extern "C" void kpi_IOLockFree(malum::IOLock *lock) {
    host::g_lock_freed++;
    delete lock;
}

extern "C" int kpi_PE_parse_boot_argn(const char *name, void *out, int max_len) {
    if (std::strcmp(name, "malum_q8b_wifi") != 0 || host::g_boot_arg < 0 ||
        max_len < static_cast<int>(sizeof(int)))
        return 0;
    std::memcpy(out, &host::g_boot_arg, sizeof(host::g_boot_arg));
    return 1;
}

extern "C" void *kpi_IOCreateThread(malum::IOThreadFunc fn, void *arg) {
    if (host::g_thread_create_fail) return nullptr;
    host::g_threads_created++;
    std::thread(fn, arg).detach();
    return reinterpret_cast<void *>(0x7e3);
}

extern "C" void kpi_IOExitThread(void) {}

extern "C" void kpi_IOSleep(unsigned int milliseconds) {
    usleep(milliseconds * 1000u);
}

extern "C" malum::OSDictionary *kpi_IOService_serviceMatching(const char *, malum::OSDictionary *) {
    return reinterpret_cast<malum::OSDictionary *>(host::kFakeDict);
}

extern "C" malum::IOService *kpi_IOService_copyMatchingService(malum::OSDictionary *) {
    return reinterpret_cast<malum::IOService *>(host::kFakeNvme);
}

extern "C" const malum::OSObject *kpi_IORegistryEntry_getProperty(const void *self, const char *key) {
    if (self == reinterpret_cast<const void *>(host::kFakeNvme) && std::strcmp(key, "Serial Number") == 0)
        return reinterpret_cast<const malum::OSObject *>(host::kFakeString);
    if (self == reinterpret_cast<const void *>(host::kFakeDtEntry) &&
        std::strcmp(key, "product-soc-name") == 0)
        return reinterpret_cast<const malum::OSObject *>(host::kFakeOsData);
    return nullptr;
}

extern "C" const char *kpi_OSString_getCStringNoCopy(const malum::OSObject *) {
    return host::g_serial;
}

extern "C" const malum::OSObject *kpi_OSMetaClassBase_safeMetaCast(const malum::OSObject *me,
                                                                   const malum::OSMetaClass *) {
    return me;
}

extern "C" malum::IORegistryEntry *kpi_IORegistryEntry_fromPath(const char *, const malum::IORegistryPlane *,
                                                                char *, int *, malum::IORegistryEntry *) {
    return host::g_on_board ? reinterpret_cast<malum::IORegistryEntry *>(host::kFakeDtEntry) : nullptr;
}

extern "C" unsigned int kpi_OSData_getLength(const malum::OSObject *) {
    return static_cast<unsigned int>(sizeof(host::kSocName));
}

extern "C" const void *kpi_OSData_getBytesNoCopy(const malum::OSObject *) {
    return host::kSocName;
}

/* ---- the fake IO80211 registration path and WCL event sink (same namespace as the declarations) ---- */

namespace malum::wifi_native::native {

using host::ScanEventRecord;

bool start_mac80211_service(StationEndpoint &station) noexcept {
    host::g_start_calls++;
    host::g_station_seen = &station;
    std::memcpy(host::g_address_at_start, station.address, sizeof(host::g_address_at_start));
    host::g_radio_up_at_start = station.radio_up;
    host::g_lock_at_start = station.lock;
    if (host::g_scan_before_start) {
        /* the registry publishes the station and a scan request lands before the worker's first poll */
        kpi_IOLockLock(station.lock);
        station.scan_pending = true;
        kpi_IOLockUnlock(station.lock);
    }
    return host::g_reg_result;
}

void post_stock_scan_event(void *context, uint32_t type, ByteView payload) noexcept {
    std::lock_guard<std::mutex> guard(host::g_events_mutex);
    const int n = host::g_event_count.load();
    if (n < 16) {
        ScanEventRecord &record = host::g_events[n];
        record.context = context;
        record.type = type;
        record.count = payload.count < sizeof(record.payload) ? payload.count : sizeof(record.payload);
        std::memcpy(record.payload, payload.bytes, record.count);
        host::g_event_count.store(n + 1);
    }
}

PacketTransmission transmit_skywalk_packet(::IOSkywalkTxCompletionQueue &, ::IOSkywalkPacket &packet,
                                           SendFrame send, void *) noexcept {
    if (!send) host::g_dropped[host::g_dropped_count++ % 8] = &packet;
    return PacketTransmission::Dropped;
}

} // namespace malum::wifi_native::native

namespace host {

using malum::wifi_native::native::kMessageAssocComplete;
using malum::wifi_native::native::kMessageConnectComplete;
using malum::wifi_native::native::kMessageSetSsidComplete;
using malum::wifi_native::native::kWclScanDone;
using malum::wifi_native::native::StationEndpoint;

/* The MAC the worker must derive: the board serial with the "/wifi" tag, FNV-1a, locally administered. */
void expected_wifi_mac(uint8_t out[6], const char *serial) {
    uint8_t buf[64 + 5];
    size_t k = 0;
    for (; *serial && k < 64; ++serial)
        buf[k++] = static_cast<uint8_t>(*serial);
    const uint8_t tag[5] = {'/', 'w', 'i', 'f', 'i'};
    for (uint8_t c : tag)
        buf[k++] = c;
    malum::usb_mac::derive(buf, k, out);
}

void case_order() {
    g_boot_arg = 2;
    g_serial = "TESTSERIAL01";
    malum::q8b_wifi_native::start_if_requested();
    CHECK(wait_for([] { return g_start_calls.load() == 1; }));
    /* the address is set before the registry reads it, and is a stable locally administered unicast
     * address derived from the board serial with the "/wifi" tag */
    uint8_t expected[6];
    expected_wifi_mac(expected, g_serial);
    for (int i = 0; i < 6; ++i)
        CHECK(g_address_at_start[i] == expected[i]);
    CHECK((g_address_at_start[0] & 0x02u) != 0u); /* locally administered */
    CHECK((g_address_at_start[0] & 0x01u) == 0u); /* unicast */
    /* the tag keeps it apart from the USB address derived from the same serial */
    uint8_t usb[6];
    malum::usb_mac::derive(reinterpret_cast<const uint8_t *>(g_serial), std::strlen(g_serial), usb);
    CHECK(std::memcmp(usb, g_address_at_start, 6) != 0);
    /* the radio is already "on" and the lock in place at the moment of publication */
    CHECK(g_radio_up_at_start);
    CHECK(g_lock_at_start != nullptr);
    CHECK(g_nvme_releases.load() == 1); /* the matched service is given back */
    std::puts("order: OK");
}

void case_off() {
    g_boot_arg = 2;
    g_serial = "TESTSERIAL01";
    malum::q8b_wifi_native::start_if_requested();
    CHECK(wait_for([] { return g_start_calls.load() == 1; }));
    StationEndpoint *station = g_station_seen;
    /* the menu switches the radio off, the way the registry's power_requested does */
    kpi_IOLockLock(station->lock);
    station->radio_up = false;
    station->power_target = false;
    station->power_pending = true;
    station->leave_pending = true;
    kpi_IOLockUnlock(station->lock);
    /* the worker acknowledges: nothing is left pending and the menu keeps showing "off" */
    CHECK(wait_for([&] {
        kpi_IOLockLock(station->lock);
        const bool done = !station->power_pending && !station->leave_pending;
        kpi_IOLockUnlock(station->lock);
        return done;
    }));
    kpi_IOLockLock(station->lock);
    const bool up = station->radio_up;
    kpi_IOLockUnlock(station->lock);
    CHECK(!up);
    /* and back on */
    kpi_IOLockLock(station->lock);
    station->radio_up = true;
    station->power_target = true;
    station->power_pending = true;
    kpi_IOLockUnlock(station->lock);
    CHECK(wait_for([&] {
        kpi_IOLockLock(station->lock);
        const bool done = !station->power_pending;
        kpi_IOLockUnlock(station->lock);
        return done;
    }));
    std::puts("off: OK");
}

void case_scan() {
    g_boot_arg = 2;
    g_serial = "TESTSERIAL01";
    g_scan_before_start = true; /* a scan request lands while registering, before the worker's first poll */
    malum::q8b_wifi_native::start_if_requested();
    CHECK(wait_for([] { return g_event_count.load() > 0; }));
    CHECK(g_event_count.load() == 1); /* exactly one event: the empty scan-done, no beacon at all */
    const ScanEventRecord &record = g_events[0];
    CHECK(record.type == kWclScanDone);
    CHECK(record.count == 4);
    CHECK(record.payload[0] == 0 && record.payload[1] == 0 && record.payload[2] == 0 &&
          record.payload[3] == 0);
    CHECK(record.context == static_cast<void *>(&g_station_seen->wcl));
    std::puts("scan: OK");
}

/* A WPA2 join with one candidate access point, as macOS words it. */
void queue_join(StationEndpoint &station, const uint8_t *bssid) {
    std::memset(station.join_request, 0, sizeof(station.join_request));
    station.join_request[0x14] = 0x08; /* WPA2-PSK */
    station.join_request[0x1c] = 4;    /* SSID length */
    std::memcpy(station.join_request + 0x20, "test", 4);
    station.join_request[0x214] = 1; /* one candidate */
    std::memcpy(station.join_request + 0x218 + 4, bssid, 6);
    station.join_pending = true;
}

StationEndpoint *started() {
    g_boot_arg = 2;
    g_serial = "TESTSERIAL01";
    malum::q8b_wifi_native::start_if_requested();
    CHECK(wait_for([] { return g_start_calls.load() == 1; }));
    return g_station_seen;
}

/* A join is refused with the events macOS waits for, and the key it came with does not stay in memory. */
void case_join() {
    StationEndpoint *station = started();
    const uint8_t bssid[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    kpi_IOLockLock(station->lock);
    std::memset(station->cached_pmk, 0x5a, sizeof(station->cached_pmk));
    station->cached_pmk_len = 32;
    queue_join(*station, bssid);
    kpi_IOLockUnlock(station->lock);
    CHECK(wait_for([] { return g_event_count.load() >= 3; }));
    CHECK(g_event_count.load() == 3);
    const uint32_t types[3] = {kMessageAssocComplete, kMessageSetSsidComplete, kMessageConnectComplete};
    for (int i = 0; i < 3; ++i) {
        CHECK(g_events[i].type == types[i]);
        CHECK(g_events[i].payload[0] == 1); /* status: failed */
    }
    CHECK(std::memcmp(g_events[2].payload + 4, bssid, 4) == 0);
    kpi_IOLockLock(station->lock);
    CHECK(!station->join_pending && !station->associated && !station->connected);
    CHECK(station->cached_pmk_len == 0);
    for (uint8_t byte : station->cached_pmk)
        CHECK(byte == 0);
    kpi_IOLockUnlock(station->lock);
}

/* Keys macOS hands over are dropped and wiped, so the ring never fills up. */
void case_keys() {
    StationEndpoint *station = started();
    kpi_IOLockLock(station->lock);
    for (unsigned i = 0; i < 3; ++i) {
        station->key_ring[i].key_len = 16;
        std::memset(station->key_ring[i].key_data, 0x5a, sizeof(station->key_ring[i].key_data));
    }
    station->key_tail = 3;
    kpi_IOLockUnlock(station->lock);
    CHECK(wait_for([&] {
        kpi_IOLockLock(station->lock);
        const bool done = station->key_head == station->key_tail;
        kpi_IOLockUnlock(station->lock);
        return done;
    }));
    kpi_IOLockLock(station->lock);
    for (unsigned i = 0; i < 3; ++i)
        for (uint8_t byte : station->key_ring[i].key_data)
            CHECK(byte == 0);
    kpi_IOLockUnlock(station->lock);
}

/* Packets macOS submits are completed as dropped: there is no radio to send them. */
void case_tx() {
    StationEndpoint *station = started();
    static char packets[2], queue;
    kpi_IOLockLock(station->lock);
    station->tx = reinterpret_cast<::IOSkywalkTxCompletionQueue *>(&queue);
    CHECK(station->tx_waiting.push(0, reinterpret_cast<::IOSkywalkPacket *>(&packets[0])));
    CHECK(station->tx_waiting.push(2, reinterpret_cast<::IOSkywalkPacket *>(&packets[1])));
    kpi_IOLockUnlock(station->lock);
    CHECK(wait_for([] { return g_dropped_count.load() == 2; }));
    CHECK(g_dropped[0] == &packets[0] && g_dropped[1] == &packets[1]);
    CHECK(wait_for([&] {
        kpi_IOLockLock(station->lock);
        const bool done = station->tx_waiting.count() == 0;
        kpi_IOLockUnlock(station->lock);
        return done;
    }));
}

/* The registry hands the interface radio_address when it is enabled. */
void case_address() {
    StationEndpoint *station = started();
    CHECK(std::memcmp(station->radio_address, station->address, 6) == 0);
    const uint8_t chosen[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    kpi_IOLockLock(station->lock);
    std::memcpy(station->pending_address, chosen, 6);
    station->mac_pending = true;
    kpi_IOLockUnlock(station->lock);
    CHECK(wait_for([&] {
        kpi_IOLockLock(station->lock);
        const bool done = !station->mac_pending && std::memcmp(station->radio_address, chosen, 6) == 0;
        kpi_IOLockUnlock(station->lock);
        return done;
    }));
}

void case_bootarg_ignored(int value, bool present) {
    g_boot_arg = present ? value : -1;
    g_on_board = true;
    malum::q8b_wifi_native::start_if_requested();
    usleep(50000); /* give a wrongly started worker the chance to run */
    CHECK(g_threads_created.load() == 0);
    CHECK(g_start_calls.load() == 0);
    CHECK(g_alloc_count.load() == 0);
    std::puts("bootarg: OK");
}

void case_notboard() {
    g_boot_arg = 2;
    g_on_board = false;
    malum::q8b_wifi_native::start_if_requested();
    usleep(50000);
    CHECK(g_threads_created.load() == 0);
    CHECK(g_start_calls.load() == 0);
    CHECK(g_alloc_count.load() == 0);
    std::puts("notboard: OK");
}

void case_errlock() {
    g_boot_arg = 2;
    g_serial = "TESTSERIAL01";
    g_lock_alloc_fail = true;
    malum::q8b_wifi_native::start_if_requested();
    usleep(50000);
    CHECK(g_threads_created.load() == 0); /* no worker thread ... */
    CHECK(g_start_calls.load() == 0);     /* ... and nothing registered */
    CHECK(g_alloc_count.load() == 1);     /* the station was allocated but never published */
    std::puts("errlock: OK");
}

void case_errthread() {
    g_boot_arg = 2;
    g_serial = "TESTSERIAL01";
    g_thread_create_fail = true;
    malum::q8b_wifi_native::start_if_requested();
    usleep(50000);
    CHECK(g_threads_created.load() == 0);
    CHECK(g_start_calls.load() == 0);
    CHECK(g_lock_freed.load() == 1); /* the lock was given back */
    std::puts("errthread: OK");
}

void case_errreg() {
    g_boot_arg = 2;
    g_serial = "TESTSERIAL01";
    g_reg_result = false; /* the registration fails */
    malum::q8b_wifi_native::start_if_requested();
    CHECK(wait_for([] { return g_lock_freed.load() == 1; }));
    CHECK(g_start_calls.load() == 1);
    CHECK(g_event_count.load() == 0); /* nothing published, so no scan event either */
    std::puts("errreg: OK");
}

} // namespace host

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <case>\n", argv[0]);
        return 2;
    }
    const char *name = argv[1];
    if (!std::strcmp(name, "order")) {
        host::case_order();
    } else if (!std::strcmp(name, "off")) {
        host::case_off();
    } else if (!std::strcmp(name, "scan")) {
        host::case_scan();
    } else if (!std::strcmp(name, "join")) {
        host::case_join();
    } else if (!std::strcmp(name, "keys")) {
        host::case_keys();
    } else if (!std::strcmp(name, "tx")) {
        host::case_tx();
    } else if (!std::strcmp(name, "address")) {
        host::case_address();
    } else if (!std::strcmp(name, "bootarg1")) {
        host::case_bootarg_ignored(1, true);
    } else if (!std::strcmp(name, "bootarg0")) {
        host::case_bootarg_ignored(0, true);
    } else if (!std::strcmp(name, "absent")) {
        host::case_bootarg_ignored(0, false);
    } else if (!std::strcmp(name, "notboard")) {
        host::case_notboard();
    } else if (!std::strcmp(name, "errlock")) {
        host::case_errlock();
    } else if (!std::strcmp(name, "errthread")) {
        host::case_errthread();
    } else if (!std::strcmp(name, "errreg")) {
        host::case_errreg();
    } else {
        std::fprintf(stderr, "unknown case: %s\n", name);
        return 2;
    }
    /* The worker polls forever by design (a kernel driver is never torn down), so the process ends
     * here instead of joining the thread. _Exit skips the leak check, which would otherwise flag the
     * never-freed kernel-style allocations and the still-running poller; the streams are flushed
     * first so the scenario's result line is not lost. */
    std::fflush(nullptr);
    std::_Exit(0);
}
