/* Stations that search, join, talk and leave (mt7925_ap.cpp), against the fake card. The stations' handshake is this
 * project's own (wifi_native_wpa2.cpp). */
#include "mt7925_fake.hpp"

#include "../malum-kext/mt7925_control.hpp"
#include "../malum-kext/wifi_native_wpa2.hpp"
#include "wlan_frames_build.hpp"

using namespace malum;
using Supplicant = wifi_native::native::Wpa2Supplicant;

namespace {

const uint8_t kOwn[6] = {2, 0, 0, 0, 0, 0x55}, kAll[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
const uint8_t kPmk[32] = {7, 7, 7};

struct Sent {
    Bytes frame, txwi;
    uint32_t wlan() const { return Fake::le32(&txwi[4]) & 0xfff; }
    bool sealed() const { return txwi[12] & 2; }
};
struct World {
    Fake f;
    Dev d;
    Ap ap{};
    std::vector<std::pair<uint16_t, Bytes>> uni;
    std::vector<Sent> sent;
    std::vector<Bytes> up;
    World() {
        f.on_uni = [this](const Bytes &m) {
            const uint16_t cid = static_cast<uint16_t>(m[34] | m[35] << 8);
            uni.push_back({cid, Bytes(m.begin() + kUniHeader, m.end())});
            f.event(m[39], {static_cast<uint8_t>(cid), 0, 0, 0, 0, 0, 0, 0});
        };
        f.on_tx = [this](uint32_t, const Bytes &t) {
            const uint32_t len = (t[44] | t[45] << 8) & 0xfff;
            const uint8_t *p = f.at(Fake::le32(&t[40]), len);
            sent.push_back({Bytes(p, p + len), Bytes(t.begin(), t.begin() + 32)});
            Bytes n; /* "that one is done" */
            word(n, 12 | 1u << 16 | 6u << 27), word(n, 4u << 16);
            word(n, static_cast<uint32_t>(t[32] | (t[33] & 0x7f) << 8) | 0x7fffu << 15);
            CHECK(f.receive(kRxqMcu, n));
        };
        d = make(f);
        CHECK(wfsys_reset(d.io) == Err::kOk && dma_start(d) == Err::kOk);
        ap.dev = &d;
        memcpy(ap.own, kOwn, 6);
        ap.host = {
            this,
            [](void *c, const uint8_t *p, uint32_t n) { static_cast<World *>(c)->up.emplace_back(p, p + n); },
            [](void *b, uint32_t n) { memset(b, 0x5a, n); }};
        CHECK(ap_start(ap, net(), kPmk) == Err::kOk && ap.on);
    }
    static wlan::ApNetwork net() {
        wlan::ApNetwork n{};
        n.ssid_len = 5, memcpy(n.ssid, "malum", 5);
        n.band = 1, n.channel = 6, n.interval = 100, n.dtim = 1;
        return n;
    }
    void air(const uint8_t *p, uint32_t n) { CHECK(f.receive(kRxqData, rx_buffer(Bytes(p, p + n), 6, -50))); }
    void poll(uint32_t ms = 1) { (void)ap_poll(ap, ms); }
    /* records of the kind `cid` for `wlan` with an element `tag` */
    size_t records(uint8_t wlan, uint8_t tag) const {
        size_t n = 0;
        for (const auto &[cid, p] : uni)
            if (cid == kUniStaRec && p[1] == wlan)
                for (size_t at = 8; at + 4 <= p.size(); at += p[at + 2] | p[at + 3] << 8)
                    n += p[at] == tag;
        return n;
    }
};

struct Sta {
    World &w;
    uint8_t mac[6];
    Supplicant wpa;
    uint64_t pn = 0;
    uint8_t wlan = 0; /* the card's record */
    Sta(World &world, uint8_t n) : w(world), mac{2, 0, 0, 0, 1, n} {}
    void auth() {
        uint8_t f[wlan::kMgmtMax];
        w.air(f, wlan::build_auth(f, mac, kOwn));
        w.poll();
    }
    void assoc() {
        uint8_t f[wlan::kMgmtMax];
        wlan::Bss b{};
        const auto n = World::net();
        b.band = 1, b.channel = 6, b.ssid_len = n.ssid_len;
        memcpy(b.ssid, n.ssid, b.ssid_len), memcpy(b.bssid, kOwn, 6);
        w.air(f, wlan::build_assoc(f, mac, b));
        w.poll();
    }
    /* a data frame, as the card hands it over */
    void data(const Bytes &eth, bool sealed, uint64_t number = 0) {
        CHECK(w.f.receive(kRxqData, rx_buffer(eth, 6, -50, 5, 2, wlan, sealed ? 4 : 0, true, number)));
    }
    /* the last frame we were sent, through the station's own code */
    Supplicant::Result hear() {
        Supplicant::Result r;
        const Sent &s = w.sent.back();
        CHECK(!memcmp(s.frame.data(), mac, 6) && !s.sealed());
        wlan = static_cast<uint8_t>(s.wlan());
        wpa.process_eapol({s.frame.data(), s.frame.size()}, wifi_native::native::aes128_decrypt_block, r);
        return r;
    }
    void say(const Supplicant::Result &r) {
        CHECK(r.reply_len);
        data(Bytes(r.reply, r.reply + r.reply_len), false);
        w.poll();
    }
    void arm(const uint8_t *pmk = kPmk) {
        uint8_t rsn[wlan::kRsnElement];
        wlan::ap_rsn(rsn); /* ours and the access point's are the same bytes */
        CHECK(wpa.arm(pmk, kOwn, mac, {rsn, sizeof(rsn)}, 1));
    }
    void join() {
        arm(), auth(), assoc();
        say(hear()), say(hear());
        const ApClient &c = w.ap.client[wlan - kWlanPeer];
        CHECK(c.state == ClientState::kUp && !memcmp(c.mac, mac, 6));
    }
    Bytes eth(const uint8_t *to, uint8_t fill) const {
        Bytes v(to, to + 6);
        v.insert(v.end(), mac, mac + 6);
        v.insert(v.end(), {8, 0});
        v.insert(v.end(), 50, fill);
        return v;
    }
};

void starts() {
    static World w;
    CHECK(w.records(kWlanSelf, 0x27) == 1); /* the group key */
    CHECK(ap_start(w.ap, World::net(), kPmk) == Err::kNotReady);
    /* a search is answered from the network's own record */
    Bytes probe = {0x40, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0, 1, 9};
    probe.insert(probe.end(), 6, 0xff);
    probe.insert(probe.end(), {0, 0, 0, 0});
    w.air(probe.data(), static_cast<uint32_t>(probe.size()));
    w.poll();
    CHECK(w.sent.size() == 1 && w.sent[0].frame[0] == 0x50 && w.sent[0].wlan() == kWlanSelf &&
          w.ap.probes == 1);
    const Bytes hello = Sta(w, 1).eth(kAll, 1);
    CHECK(ap_send(w.ap, hello.data(), static_cast<uint32_t>(hello.size())) == Err::kNotReady); /* nobody */
}

void joins_and_talks() {
    static World w;
    Sta a(w, 1), b(w, 2);
    a.join(), b.join();
    CHECK(a.wlan == kWlanPeer && b.wlan == kWlanPeer + 1 && ap_joined(w.ap) == 2 && w.ap.joined == 2);
    CHECK(w.records(a.wlan, 0x27) == 1 && w.records(b.wlan, 0x27) == 1);
    /* the record says that the other side is a station, and has its address */
    for (const auto &[cid, p] : w.uni)
        if (cid == kUniStaRec && p[1] == b.wlan && p[8] == 0 && p[2] > 1)
            CHECK(Fake::le32(&p[12]) == 0x10001u && !memcmp(&p[20], b.mac, 6));
    /* up */
    a.data(a.eth(kOwn, 1), true, 1);
    w.poll();
    CHECK(w.up.size() == 1 && w.up[0] == a.eth(kOwn, 1));
    a.data(a.eth(kOwn, 2), true, 1); /* replayed */
    a.data(a.eth(kOwn, 3), false);   /* in the clear */
    a.data(b.eth(kOwn, 4), true, 2); /* under another's address */
    w.poll();
    CHECK(w.up.size() == 1 && w.ap.replayed == 1);
    /* down, to one and to all */
    Bytes down = a.eth(a.mac, 5);
    memcpy(&down[6], kOwn, 6);
    CHECK(ap_send(w.ap, down.data(), static_cast<uint32_t>(down.size())) == Err::kOk);
    CHECK(w.sent.back().frame == down && w.sent.back().wlan() == a.wlan && w.sent.back().sealed());
    memcpy(&down[0], kAll, 6);
    CHECK(ap_send(w.ap, down.data(), static_cast<uint32_t>(down.size())) == Err::kOk);
    const Sent &g = w.sent.back();
    CHECK(g.wlan() == kWlanSelf && g.sealed() && (g.txwi[12] & 0x10) && g.frame[0] == 8 &&
          g.frame[1] == 0x42);
    CHECK(g.frame.size() == down.size() - 14 + 32 && !memcmp(&g.frame[4], kAll, 6) &&
          !memcmp(&g.frame[10], kOwn, 6) && !memcmp(&g.frame[16], &down[6], 6) &&
          !memcmp(&g.frame[30], &down[12], down.size() - 12));
    down[0] = 2, down[5] = 99; /* nobody has this address */
    CHECK(ap_send(w.ap, down.data(), static_cast<uint32_t>(down.size())) == Err::kNotReady);
    /* from one station to the other, and to all: the others and the host */
    const size_t before = w.sent.size();
    a.data(a.eth(b.mac, 6), true, 3);
    w.poll();
    CHECK(w.up.size() == 1 && w.sent.size() == before + 1 && w.sent.back().wlan() == b.wlan);
    a.data(a.eth(kAll, 7), true, 4);
    w.poll();
    CHECK(w.up.size() == 2 && w.sent.size() == before + 2 && w.sent.back().wlan() == kWlanSelf);
    /* the longest frame fits both ways */
    Bytes big = a.eth(kAll, 8);
    big.resize(wlan::kEthMax);
    CHECK(ap_send(w.ap, big.data(), wlan::kEthMax) == Err::kOk &&
          ap_send(w.ap, big.data(), wlan::kEthMax + 1) == Err::kTooLong);
    /* one leaves, the other stays */
    uint8_t f[wlan::kMgmtMax];
    w.air(f, wlan::build_deauth(f, a.mac, kOwn, 3));
    w.poll();
    CHECK(ap_joined(w.ap) == 1 && w.records(a.wlan, 0x25) >= 1 && !w.ap.client[0].auth.done());
    a.data(a.eth(kOwn, 9), true, 9);
    w.poll();
    CHECK(w.up.size() == 2);
    Sta again(w, 1);
    again.join(); /* and comes back into the same place */
    CHECK(again.wlan == kWlanPeer);
    again.data(again.eth(kOwn, 10), true, 1); /* its numbers start over with the new key */
    w.poll();
    CHECK(w.up.size() == 3);
    ap_stop(w.ap);
    CHECK(!ap_joined(w.ap) && w.sent.back().frame[0] == 0xc0 && !w.ap.pmk[0] && !w.ap.gtk[0]);
    /* a request that waited, and one that comes later, find nobody: the keys are zeros now */
    w.ap.request[0] = {}, w.ap.request[0].kind = wlan::Ask::kAuth, w.ap.request[0].sequence = 1;
    w.ap.requests = 1;
    const size_t quiet = w.sent.size();
    w.poll();
    a.auth(), a.assoc();
    CHECK(w.sent.size() == quiet && w.ap.client[0].state == ClientState::kFree);
}

void raw_frames() { /* the same handshake where the card did not translate the header */
    static World w;
    Sta a(w, 1);
    a.arm(), a.auth(), a.assoc();
    const auto m2 = a.hear();
    Bytes raw = {0x08, 0x01, 0, 0};
    raw.insert(raw.end(), kOwn, kOwn + 6);
    raw.insert(raw.end(), a.mac, a.mac + 6);
    raw.insert(raw.end(), kOwn, kOwn + 6);
    raw.insert(raw.end(), {0, 0, 0xaa, 0xaa, 3, 0, 0, 0});
    raw.insert(raw.end(), m2.reply + 12, m2.reply + m2.reply_len);
    w.air(raw.data(), static_cast<uint32_t>(raw.size()));
    w.poll();
    CHECK(w.ap.raw == 1 && a.hear().action == Supplicant::Action::InstallPtkGtkAndSendM4);
    uint8_t out[kEthBytes];
    CHECK(wlan::station_to_ethernet(raw.data(), static_cast<uint32_t>(raw.size()), kOwn, out,
                                    m2.reply_len - 1) == 0);
    raw[22] = 1; /* a piece */
    CHECK(wlan::station_to_ethernet(raw.data(), static_cast<uint32_t>(raw.size()), kOwn, out, sizeof(out)) ==
          0);
}

void failures() {
    static World w;
    /* a wrong password: message 2 does not count, message 1 is repeated, then goodbye */
    Sta a(w, 1);
    uint8_t other[32] = {8};
    a.arm(other), a.auth(), a.assoc();
    a.say(a.hear());
    CHECK(w.ap.wrong_password == 1 && w.ap.client[0].state == ClientState::kHandshake);
    for (uint32_t i = 1; i < wlan::kEapolTries; ++i) {
        const size_t n = w.sent.size();
        w.poll(kEapolWaitMs);
        CHECK(w.sent.size() == n + 1 && w.sent.back().frame[12] == 0x88);
    }
    w.poll(kEapolWaitMs);
    CHECK(w.sent.back().frame[0] == 0xc0 && w.sent.back().frame[24] == 15 &&
          w.ap.client[0].state == ClientState::kFree);
    /* an association from nowhere */
    a.assoc();
    CHECK(w.sent.back().frame[0] == 0xc0 && w.sent.back().frame[24] == 6);
    /* data before the keys */
    a.arm(), a.auth(), a.assoc(), (void)a.hear();
    a.data(a.eth(kOwn, 1), true, 1);
    w.poll();
    CHECK(w.up.empty());
    /* full: stations that only began make room, joined ones do not */
    w.poll(kEapolWaitMs * 5);
    static World v;
    for (uint8_t i = 1; i <= kApClients; ++i) {
        Sta s(v, i);
        s.join();
    }
    Sta late(v, 9);
    late.auth();
    CHECK(v.sent.back().frame[0] == 0xb0 && v.sent.back().frame[28] == wlan::kStatusFull &&
          ap_joined(v.ap) == kApClients);
    v.poll(kApQuietMs); /* silence frees the places */
    CHECK(!ap_joined(v.ap));
    for (uint8_t i = 1; i <= 2 * kApClients; ++i)
        Sta(v, i).auth();
    CHECK(v.sent.back().frame[28] == 0);
    v.poll(kApStartMs);
    for (const ApClient &c : v.ap.client)
        CHECK(c.state == ClientState::kFree);
    /* a flood of searches does not push a join aside */
    uint8_t f[wlan::kMgmtMax];
    Bytes probe = {0x40, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0, 1, 9};
    probe.insert(probe.end(), 6, 0xff);
    probe.insert(probe.end(), {0, 0, 0, 0});
    for (int i = 0; i < 12; ++i)
        v.air(probe.data(), static_cast<uint32_t>(probe.size()));
    v.air(f, wlan::build_auth(f, late.mac, kOwn));
    v.poll();
    CHECK(v.ap.client[0].state == ClientState::kAuthenticated && !memcmp(v.ap.client[0].mac, late.mac, 6));
}

void control_interface() {
    static World w;
    mwq_ap_state st{};
    const auto state = [&] { return control_ap(w.ap, MWQ_AP_STATE, nullptr, 0, &st, sizeof(st)); };
    mwq_ap_start s{};
    s.ssid_len = 5, s.channel = 11, s.pmk[0] = 1;
    memcpy(s.ssid, "malum", 5);
    const auto start = [&](size_t n = sizeof(mwq_ap_start)) {
        return control_ap(w.ap, MWQ_AP_START, &s, static_cast<uint32_t>(n), nullptr, 0);
    };
    CHECK(state() == ControlResult::kOk && st.abi == MWQ_ABI && st.on == 1 && !st.stations);
    CHECK(start() == ControlResult::kNotReady); /* it runs */
    ap_stop(w.ap);
    CHECK(start(sizeof(s) - 1) == ControlResult::kBadArgument);
    CHECK(control_ap(w.ap, MWQ_AP_STATE, nullptr, 0, &st, 4) == ControlResult::kBadArgument);
    for (const auto &[len, channel] :
         {std::pair<uint32_t, uint32_t>{0, 6}, {33, 6}, {5, 0}, {5, 12}, {5, 262}, {5, 36}}) {
        s.ssid_len = len, s.channel = channel;
        CHECK(start() == ControlResult::kBadArgument && !w.ap.on);
    }
    s.ssid_len = 5, s.channel = 11;
    CHECK(start() == ControlResult::kOk && w.ap.net.channel == 11 && w.ap.pmk[0] == 1 && w.ap.on);
    CHECK(control_ap(w.ap, MWQ_JOIN, &s, sizeof(s), nullptr, 0) == ControlResult::kNotReady);
}

void noise() {
    static World w;
    Sta a(w, 1);
    a.join();
    srand(1);
    for (int i = 0; i < 30000; ++i) {
        Bytes z(static_cast<size_t>(24 + rand() % 200));
        for (auto &c : z)
            c = static_cast<uint8_t>(rand());
        static const uint8_t kKinds[] = {0x00, 0x08, 0x40, 0x88, 0xb0, 0xc0};
        z[0] = kKinds[rand() % 6], z[1] &= 1;
        memcpy(&z[4], kOwn, 6), memcpy(&z[16], kOwn, 6), z[10] = 2;
        CHECK(w.f.receive(kRxqData, rx_buffer(z, 6, -50, static_cast<uint32_t>(rand() % 16), 2,
                                              static_cast<uint32_t>(rand() % 6), rand() % 2 ? 4 : 0,
                                              rand() % 2, static_cast<uint64_t>(rand()))));
        w.poll(static_cast<uint32_t>(rand() % 50));
        w.uni.clear(), w.sent.clear(), w.up.clear();
    }
    CHECK(w.ap.on);
}

} // namespace

int main() {
    starts();
    joins_and_talks();
    raw_frames();
    failures();
    control_interface();
    noise();
    puts("access point: OK");
}
