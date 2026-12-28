/* The access point's beacon, read back by the parser our own station uses, and the commands that start it. */
#include "mt7925_fake.hpp"

#include "../malum-kext/mt7925_sta.hpp"
#include "../malum-kext/wlan_ap.hpp"
#include "wlan_frames_build.hpp"

using namespace malum;

namespace {

const uint8_t kOwn[6] = {2, 0, 0, 0, 0, 0x55};

wlan::ApNetwork network(uint8_t band, uint8_t channel, const char *name = "malum") {
    wlan::ApNetwork n{};
    n.ssid_len = static_cast<uint8_t>(strlen(name));
    memcpy(n.ssid, name, n.ssid_len);
    n.band = band, n.channel = channel, n.interval = 100, n.dtim = 1;
    return n;
}

void beacons() {
    for (const auto &[band, channel] : {std::pair<uint8_t, uint8_t>{1, 6}, {2, 36}}) {
        const auto n = network(band, channel, "a name that is 32 characters long");
        CHECK(!wlan::ap_valid(n)); /* 33 */
        for (const char *name : {"m", "a name that is 32 characters lon"}) {
            const auto net = network(band, channel, name);
            uint8_t body[wlan::kApBodyMax];
            uint32_t tim = 0;
            const uint32_t len = wlan::build_beacon_body(body, net, tim);
            CHECK(len && len <= sizeof(body) && body[tim] == 5 && body[tim + 1] == 4 && body[tim + 3] == 1);
            Bytes frame = {0x80, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
            for (int i = 0; i < 2; ++i) frame.insert(frame.end(), kOwn, kOwn + 6);
            frame.insert(frame.end(), 2 + 8, 0); /* sequence, timestamp */
            frame.insert(frame.end(), {100, 0});
            frame.insert(frame.end(), body, body + len);
            wlan::Bss b{};
            CHECK(wlan::parse_beacon(frame.data(), static_cast<uint32_t>(frame.size()), b));
            b.band = band;
            CHECK(b.security == wlan::Security::kWpa2Psk && wlan::joinable(b) && b.wmm && !b.ht);
            CHECK(b.ssid_len == net.ssid_len && !memcmp(b.ssid, net.ssid, b.ssid_len));
            CHECK(b.channel == (band == 1 ? channel : 0)); /* without 802.11n a 5 GHz beacon does not say */
        }
    }
    uint8_t body[wlan::kApBodyMax];
    uint32_t tim = 0;
    for (const auto &n : {network(1, 0), network(1, 14), network(2, 52), network(2, 37), network(2, 149),
                          network(3, 37), network(1, 6, "")})
        CHECK(!wlan::build_beacon_body(body, n, tim));
}

void commands() {
    static Fake f;
    std::vector<std::pair<uint16_t, Bytes>> seen;
    f.on_uni = [&seen](const Bytes &m) {
        const uint16_t cid = static_cast<uint16_t>(m[34] | m[35] << 8);
        seen.push_back({cid, Bytes(m.begin() + kUniHeader, m.end())});
        f.event(m[39], {static_cast<uint8_t>(cid), 0, 0, 0, 0, 0, 0, 0});
    };
    Dev d = make(f);
    CHECK(wfsys_reset(d.io) == Err::kOk && dma_start(d) == Err::kOk);
    CHECK(add_interface(d, kOwn, true) == Err::kOk && seen.size() == 2);
    CHECK(seen[1].first == kUniBssInfo && Fake::le32(&seen[1].second[12]) == 0x10002u);
    CHECK(seen[0].second[1] == 0xff && seen[1].second[11] == 0xff);
    seen.clear();
    wlan::Bss b{};
    b.band = 1, b.channel = b.centre = 6, b.interval = 100;
    memcpy(b.bssid, kOwn, 6);
    CHECK(ap_bss_update(d, b, kOwn, false) == Err::kOk);
    const Bytes &bss = seen[0].second;
    CHECK(seen[0].first == kUniBssInfo && bss[4] == 0 && Fake::le32(&bss[12]) == 0x10002u && !bss[16] && bss[11] == 0xff);
    CHECK(!memcmp(&bss[18], kOwn, 6) && bss[24] == kWlanSelf && bss[30] == kWlanSelf);
    CHECK(ap_beacon_times(d, 100, 1) == Err::kOk);
    CHECK(seen[1].second[4] == 27 && seen[2].second[4] == 22 && seen[2].second[8] == 100 && seen[2].second[10] == 1);
    CHECK(ap_group_update(d) == Err::kOk);
    const Bytes &sta = seen[3].second;
    CHECK(seen[3].first == kUniStaRec && sta[1] == kWlanSelf && sta[5] == 0xe && Fake::le32(&sta[12]) == 0x10020u);
    CHECK(sta[20] == 0xff && sta[25] == 0xff);
    uint8_t body[wlan::kApBodyMax];
    uint32_t tim = 0;
    const uint32_t len = wlan::build_beacon_body(body, network(1, 6), tim);
    CHECK(ap_beacon(d, body, len, tim) == Err::kOk);
    const Bytes &bcn = seen[4].second;
    CHECK(bcn.size() == 528 && bcn[4] == 7 && (bcn[6] | bcn[7] << 8) == 524 && bcn[8] == tim && bcn[14] == 1 &&
          bcn[15] == 1 && bcn[16] == len && !memcmp(&bcn[18], body, len));
    CHECK(ap_beacon(d, body, kBeaconMax + 1, tim) == Err::kTooLong && ap_beacon(d, body, len, len) == Err::kTooLong);
    CHECK(seen.size() == 5);
}

} // namespace

int main() {
    beacons();
    commands();
    puts("ap: OK");
}
