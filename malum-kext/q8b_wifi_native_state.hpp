#pragma once
/* The state of the Q8B native Wi-Fi driver, shared by its source files. One thread, the worker, owns all of it and
 * the card; macOS's requests arrive in `station` under station.lock (wifi_native_registry.cpp). */
#include "mt7925_link.hpp"
#include "wifi_native_registry.hpp"

namespace malum::q8b_wifi_native {

struct Native {
    wifi_native::native::StationEndpoint station;
    mt7925::Dev dev;
    mt7925::Capability cap;
    mt7925::Link link;
    wlan::ScanTable table;
    uint64_t polled_us;
    bool stop, stopped; /* atomic: quiesce() asks, the worker answers */
};

bool stop_requested(const Native &n) noexcept;

/* q8b_wifi_native_scan.cpp */
/* The channels macOS is told about: 2.4 and 5 GHz of the card's world domain. */
void fill_channels(wifi_native::native::FirmwareScanChannels &channels, bool has_5ghz) noexcept;
/* The elements of a beacon that fit the record macOS takes: whole ones only, at most kWclBeaconIeMax bytes. */
wifi_native::ByteView whole_elements(const uint8_t *ies, uint32_t size) noexcept;
/* A queued scan, from the request to exactly one "scan done". Blocks while the card scans. */
void service_scan(Native &n) noexcept;
/* One "scan done" for every queued scan that was cancelled before it started. */
void complete_dropped_scans(Native &n) noexcept;

} // namespace malum::q8b_wifi_native
