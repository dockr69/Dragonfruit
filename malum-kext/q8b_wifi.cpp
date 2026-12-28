/* See q8b_wifi.hpp. Nothing here is proven on the board: it rests on what the probe levels 1 to 8 are there to
 * show. No network name, BSSID or full MAC address goes to the log. */
#include "q8b_wifi.hpp"

#include "bt_wlan_gate.hpp"
#include "kheap.hpp"
#include "mt7925_bt_usb.hpp"
#include "mt7925_radio.hpp"
#include "q8b_pcie.hpp"
#include "q8b_wifi_hw.hpp"
#include "q8b_wifi_net.hpp"
#include "vma2_kpi.hpp"
#include "wlan_ap.hpp"

namespace malum::q8b_wifi {

namespace {

namespace mt = malum::mt7925;
namespace hw = malum::q8b_wifi_hw;
namespace wlan = malum::wlan;
namespace net = malum::q8b_wifi_net;

mt::Dev g_dev{};
mt::Capability g_cap{};
/* on the heap: the kext's static memory is small */
wlan::ScanTable *g_scan_table = nullptr;
mt::Link g_link{};
bool g_access_point = false; /* malum_q8b_wifi_ap=1 */

uint32_t bands() noexcept {
    return 1u << wlan::kBand2g | (g_cap.has_5ghz ? 1u << wlan::kBand5g : 0u) |
           (g_cap.has_6ghz ? 1u << wlan::kBand6g : 0u);
}

/* Every band the card has, passively, then one line per network without anything that names it. */
void scan_all() noexcept {
    static const char *const kBandName[] = {"?", "2.4", "5", "6"};
    g_scan_table->count = g_scan_table->dropped = 0;
    for (uint8_t band = wlan::kBand2g; band <= wlan::kBand6g; ++band) {
        if (!(bands() & (1u << band))) continue;
        klog("[Q8B-WIFI] next: passive scan, %s GHz\n", kBandName[band]);
        mt::ScanStats st{};
        const mt::Err e = mt::scan(g_dev, band, *g_scan_table, st);
        klog("[Q8B-WIFI] scan %s GHz: %s; %u frames, %u beacons, %u by the firmware, strongest %d dBm, %u ms\n", kBandName[band],
             mt::err_name(e), st.frames, st.beacons, st.by_mcu, st.strongest, st.ms);
        for (uint32_t k = 0; k < mt::kKinds; ++k)
            if (st.kinds[k]) klog("[Q8B-WIFI] management frames of subtype %u: %u\n", k, st.kinds[k]);
        if (st.unreadable)
            klog("[Q8B-WIFI] %u buffers were no frame, the first began %08x %08x %08x %08x\n", st.unreadable,
                 st.first[0], st.first[1], st.first[2], st.first[3]);
    }
    if (!g_scan_table->count) hw::dump(g_dev);
    klog("[Q8B-WIFI] %u networks (%u more did not fit)\n", g_scan_table->count, g_scan_table->dropped);
    for (uint32_t i = 0; i < g_scan_table->count; ++i) {
        const wlan::ScanEntry &n = g_scan_table->entry[i];
        klog("[Q8B-WIFI] %u: %s GHz channel %u, %d dBm, %s\n", i + 1, kBandName[n.band < 4 ? n.band : 0], n.channel,
             n.signal, wlan::security_name(n.security));
        kpi_IOSleep(2);
    }
}

/* The MT7925 shares one chip between its PCIe WLAN and its USB Bluetooth, and a WLAN reset during the
 * Bluetooth firmware download breaks Bluetooth (bt_wlan_gate.hpp). */
void wait_for_bluetooth() noexcept {
    namespace gate = malum::bt_wlan_gate;
    const gate::Outcome o = gate::wait([] { return malum::bt_usb::gate_phase(); }, [] { return now_usec(); },
                                       [] { kpi_IOSleep(50u); });
    klog("[Q8B-WIFI] starting after %llu ms at the gate: %s\n",
         static_cast<unsigned long long>(o.waited_us / 1000u), gate::why(o.bt));
}

/* malum_q8b_wifi_ap=1, an experiment: the card as an access point that only sends its beacon on channel 6. Nobody can
 * join yet: nothing answers an authentication. Runs until the restart. */
bool announce_network() noexcept {
    constexpr char kName[] = "malum-q8b";
    wlan::ApNetwork net{};
    net.ssid_len = sizeof(kName) - 1;
    for (uint32_t i = 0; i < net.ssid_len; ++i)
        net.ssid[i] = static_cast<uint8_t>(kName[i]);
    net.band = wlan::kBand2g, net.channel = 6, net.interval = 100, net.dtim = 1;
    uint8_t body[wlan::kApBodyMax];
    uint32_t tim_at = 0;
    const uint32_t len = wlan::build_beacon_body(body, net, tim_at);
    wlan::Bss bss{};
    bss.band = net.band, bss.channel = bss.centre = net.channel, bss.interval = net.interval;
    for (int i = 0; i < 6; ++i)
        bss.bssid[i] = g_cap.mac[i];
    return len && hw::stage("station interface off", mt::remove_interface(g_dev, g_cap.mac)) &&
           hw::stage("access point interface", mt::add_interface(g_dev, g_cap.mac, true)) &&
           hw::stage("fixed rates", mt::set_fixed_rates(g_dev.io)) &&
           hw::stage("access point BSS", mt::ap_bss_update(g_dev, bss, g_cap.mac, false)) &&
           hw::stage("beacon times", mt::ap_beacon_times(g_dev, net.interval, net.dtim)) &&
           hw::stage("group record", mt::ap_group_update(g_dev)) &&
           hw::stage("beacon", mt::ap_beacon(g_dev, body, len, tim_at)) &&
           /* as Linux has it: only after the BSS record, or the firmware does not send */
           hw::stage("channel access", mt::set_edca(g_dev, wlan::kApEdca));
}

void run(void *) noexcept {
    wait_for_bluetooth();
    mt::Io io{};
    if (!(g_scan_table = kheap::array<wlan::ScanTable>(1))) return;
    if (!hw::open_card(io) || !hw::state_readable(io)) return;
    if (hw::bring_up(g_dev, io, g_cap, nullptr) &&
        hw::stage("channel list", mt::set_domain(g_dev, bands()))) {
        if (g_access_point) {
            klog("[Q8B-WIFI] access point: %s\n", announce_network() ? "the beacon is on" : "failed");
            return; /* the card goes on by itself until quiesce() */
        }
        scan_all();
        g_link.dev = &g_dev;
        g_link.bands = bands();
        for (int i = 0; i < 6; ++i)
            g_link.own[i] = g_cap.mac[i];
        if (net::start(g_link, *g_scan_table)) {
            net::run(); /* returns at restart or power off, with the card stopped */
            return;
        }
    }
    if (g_dev.pool.va) {
        hw::dump(g_dev);
        hw::master_off(g_dev.io);
    }
    klog("[Q8B-WIFI] driver stopped\n");
}

} // namespace

void start_if_requested() noexcept {
    int on = 0;
    if (!kpi_PE_parse_boot_argn("malum_q8b_wifi", &on, sizeof(on)) || on != 1) return;
    int ap = 0;
    g_access_point = kpi_PE_parse_boot_argn("malum_q8b_wifi_ap", &ap, sizeof(ap)) && ap == 1;
    if (!malum::q8b_pcie::on_board()) {
        klog("[Q8B-WIFI] not an SC8280XP: driver skipped\n");
        return;
    }
    if (!kpi_IOCreateThread(run, nullptr)) klog("[Q8B-WIFI] no thread for the driver\n");
}

void quiesce() noexcept {
    if (g_access_point && hw::mastering()) hw::master_off(g_dev.io);
}

} // namespace malum::q8b_wifi
