#pragma once
/* The radio side of tests/q8b_wifi_native_driver.cpp: the fake MT7925 (mt7925_fake.hpp) with beacons on the air,
 * the board functions of q8b_wifi_hw.hpp standing in front of it, and the Bluetooth gate open. The card is only
 * touched by the driver's worker thread; a test sets it up before the start or hands work to that thread. */
#include "mt7925_fake.hpp"
#include "wlan_frames_build.hpp"

#include <unistd.h>

#include <atomic>

#include "../malum-kext/mt7925_bt_usb.hpp"
#include "../malum-kext/mt7925_link.hpp"
#include "../malum-kext/q8b_wifi_hw.hpp"

namespace card {

struct OnAir {
    Bytes frame; /* from the frame control field on */
    uint8_t channel;
    int dbm;
};

Fake g_fake;
std::vector<OnAir> g_air;
bool g_bring_up_fails = false;
std::atomic<bool> g_hold_scan{false}; /* the card never says a scan is done */
std::atomic<int> g_scans{0}, g_cancels{0}, g_master_offs{0};
std::atomic<bool> g_master{false};
std::vector<Bytes> g_interfaces; /* every DEV_INFO the card got */

/* Real waiting, so that a scan the card never ends is still running when the test acts on it. */
void wait_us(void *, uint32_t us) {
    usleep(us);
}

void scan_done() {
    Bytes e(kEventHeader + 4, 0);
    e[kEventEid] = kEventScanDone;
    CHECK(g_fake.receive(kRxqMcu, e));
}

void command(const Bytes &m) {
    const uint16_t cid = static_cast<uint16_t>(m[34] | m[35] << 8);
    const Bytes p(m.begin() + kUniHeader, m.end());
    g_fake.event(m[39], {static_cast<uint8_t>(cid), 0, 0, 0, 0, 0, 0, 0});
    if (cid == kUniDevInfo) g_interfaces.push_back(p);
    if (cid != kUniScan) return;
    if (p[4] == 2) { /* cancel */
        ++g_cancels;
        scan_done();
        return;
    }
    ++g_scans;
    for (size_t at = 4; at + 4 <= p.size(); at += p[at + 2] | p[at + 3] << 8) {
        if (p[at] != 12) continue;
        const uint8_t band = p[at + 8];
        for (unsigned i = 0; i < p[at + 5]; ++i) {
            const uint8_t number = p[at + 9 + 2 * i];
            for (const auto &a : g_air)
                if (a.channel == number && (a.channel > 14) == (band == 2))
                    CHECK(g_fake.receive(kRxqData, rx_buffer(a.frame, a.channel, a.dbm)));
        }
    }
    if (!g_hold_scan) scan_done();
}

} // namespace card

namespace malum::bt_usb {
bt_wlan_gate::Bt gate_phase() noexcept {
    return bt_wlan_gate::Bt::kOff;
}
} // namespace malum::bt_usb

namespace malum::q8b_wifi_hw {

bool open_card(mt7925::Io &io) noexcept {
    card::g_fake.on_uni = card::command;
    card::g_fake.reg[0xf0140] = kWfsysResetB | kWfsysInitDone;
    io = {&card::g_fake, rd, wr, card::wait_us, nullptr, 0x200000};
    return true;
}
bool state_readable(const mt7925::Io &) noexcept {
    return true;
}
bool stage(const char *, mt7925::Err e) noexcept {
    return e == mt7925::Err::kOk;
}
bool bring_up(mt7925::Dev &dev, mt7925::Io &io, mt7925::Capability &cap, const uint8_t *address) noexcept {
    static mt7925::Work work;
    dev.work = &work;
    dev.io = io;
    dev.pool = {card::g_fake.mem.data(), kPa, kPoolBytes};
    card::g_master = true;
    if (card::g_bring_up_fails) return false;
    CHECK(address);
    cap.has_5ghz = 1;
    return mt7925::wfsys_reset(dev.io) == mt7925::Err::kOk && mt7925::dma_start(dev) == mt7925::Err::kOk &&
           mt7925::add_interface(dev, address) == mt7925::Err::kOk;
}
bool mastering() noexcept {
    return card::g_master;
}
void master_off(const mt7925::Io &) noexcept {
    card::g_master = false;
    ++card::g_master_offs;
}

} // namespace malum::q8b_wifi_hw
