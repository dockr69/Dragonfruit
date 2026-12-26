#pragma once
/* Q8B Wi-Fi in the macOS menu (IO80211), step 1 of docs/research/2026-12-24-q8b-wifi-native-plan.md:
 * register the Wi-Fi interface and answer "radio on/off" and status. Scan and join are answered empty
 * or refused; the MT7925 is not touched here. Enabled with boot-arg malum_q8b_wifi=2 (1 keeps the
 * malum-wifid helper unchanged, 0 or absent is off). The IO80211 registration path is reused unchanged
 * from wifi_native_registry.cpp; this namespace owns the StationEndpoint and a small worker. */

namespace malum::q8b_wifi_native {

/* Registers the interface and starts the worker, only with malum_q8b_wifi=2 on an SC8280XP.
 * Silent for any other value. Never blocks the caller and never fails the boot. */
void start_if_requested() noexcept;

} // namespace malum::q8b_wifi_native