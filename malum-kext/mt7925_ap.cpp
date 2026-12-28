/* See mt7925_ap.hpp. */
#include "mt7925_ap.hpp"

#include "mt7925_rx.hpp"

namespace malum::mt7925 {

namespace {

constexpr uint16_t kReasonLeaving = 3, kReasonInactive = 4, kReasonNotAuthenticated = 6,
                   kReasonHandshake = 15;
/* What a new station is told about the group key's packet numbers. The card counts them and does not say where it is,
 * so this is 0: group frames sent before the station joined could be replayed to it. */
constexpr uint8_t kNoGroupRsc[6] = {};

void copy(uint8_t *to, const uint8_t *from, uint32_t n) noexcept {
    for (uint32_t i = 0; i < n; ++i)
        to[i] = from[i];
}
bool same(const uint8_t *a, const uint8_t *b, uint32_t n) noexcept {
    for (uint32_t i = 0; i < n; ++i)
        if (a[i] != b[i]) return false;
    return true;
}
uint8_t record_of(const Ap &ap, const ApClient &c) noexcept {
    return static_cast<uint8_t>(kWlanPeer + (&c - ap.client));
}
uint8_t basic_rate(const Ap &ap) noexcept {
    return ap.net.band == wlan::kBand2g ? kRateCck1 : kRateOfdm6;
}
bool is_eapol(const uint8_t *eth) noexcept {
    return (uint32_t(eth[12]) << 8 | eth[13]) == wlan::kEtherEapol;
}

ApClient *find(Ap &ap, const uint8_t mac[6]) noexcept {
    for (ApClient &c : ap.client)
        if (c.state != ClientState::kFree && same(c.mac, mac, 6)) return &c;
    return nullptr;
}

void drop(Ap &ap, ApClient &c, uint16_t reason) noexcept { /* reason 0: it left by itself */
    if (c.state == ClientState::kFree) return;
    if (reason) {
        uint8_t frame[wlan::kMgmtMax];
        const uint32_t n = wlan::build_deauth(frame, ap.own, c.mac, reason);
        copy(frame + 16, ap.own, 6); /* the network's address, which is ours */
        (void)send_mgmt(*ap.dev, ap.tx, frame, n, basic_rate(ap), kWlanSelf);
    }
    (void)sta_remove(*ap.dev, record_of(ap, c));
    c.auth.reset();
    c.state = ClientState::kFree;
}

Err send_group(Ap &ap, const uint8_t *frame, uint32_t len) noexcept {
    uint8_t *const out = ap.dev->work->air;
    const uint32_t n = wlan::group_frame(out, sizeof(ap.dev->work->air), ap.own, frame, len);
    return n ? send_group_data(*ap.dev, ap.tx, out, n, basic_rate(ap)) : Err::kTooLong;
}

/* Whether the card decrypted this frame with the station's key, and its number is new. */
bool fresh(Ap &ap, ApClient &c, const RxFrame &rx) noexcept {
    if (rx.sec_mode != kCipherCcmpMcu || rx.key_id || !rx.has_pn) return false;
    uint64_t pn = 0;
    for (const uint8_t b : rx.pn)
        pn = pn << 8 | b;
    uint64_t &last = c.pn[rx.has_sn ? rx.tid & 7u : 0u];
    if (pn <= last) {
        ++ap.replayed;
        return false;
    }
    last = pn;
    return true;
}

void take_data(Ap &ap, ApClient &c, const RxFrame &rx, const uint8_t *eth, uint32_t len) noexcept {
    if (len < wlan::kEthHeader || len > wlan::kEthMax || !same(eth + 6, c.mac, 6)) { /* not its own address */
        ++ap.dropped;
        return;
    }
    if (is_eapol(eth)) {
        if (c.state != ClientState::kHandshake || len > kApEapolBytes || !same(eth, ap.own, 6)) return;
        if (ap.eapols == kApEapols) {
            ++ap.overrun;
            return;
        }
        auto &e = ap.eapol[ap.eapols++];
        e.client = static_cast<uint8_t>(&c - ap.client);
        e.len = static_cast<uint16_t>(len);
        copy(e.data, eth, len);
        return;
    }
    if (c.state != ClientState::kUp || !fresh(ap, c, rx)) {
        ++ap.dropped;
        return;
    }
    c.quiet_ms = 0;
    const bool group = eth[0] & 1u;
    if (group || !same(eth, ap.own, 6)) { /* the other stations only hear us */
        const ApClient *const to = group ? nullptr : find(ap, eth);
        if (group || to) (void)ap_send(ap, eth, len);
        if (to) return;
    }
    ++ap.delivered;
    if (ap.host.data) ap.host.data(ap.host.ctx, eth, len);
}

/* One received buffer. Sends no command: it may run while one waits for its answer. */
void take(Ap &ap, const uint8_t *buf, uint32_t len) noexcept {
    if (tx_done(ap.tx, buf, len)) return;
    RxFrame rx;
    if (!ap.on || !parse_rx(buf, len, rx)) return;
    const bool management = !rx.header_translated && !(rx.data[0] & 0x0cu);
    if (rx.fcs_error || rx.icv_error || rx.mic_error || rx.amsdu || (rx.cipher_mismatch && !management)) {
        ++ap.dropped;
        return;
    }
    if (rx.header_translated) {
        const uint32_t i = uint32_t(rx.wlan_idx) - kWlanPeer;
        if (i < kApClients && ap.client[i].state != ClientState::kFree)
            take_data(ap, ap.client[i], rx, rx.data, rx.len);
        return;
    }
    if (!management) {
        uint8_t *const eth = ap.dev->work->eth;
        const uint32_t n = wlan::station_to_ethernet(rx.data, rx.len, ap.own, eth, kEthBytes);
        ApClient *const c = n ? find(ap, rx.data + 10) : nullptr;
        if (!c) return;
        ++ap.raw;
        take_data(ap, *c, rx, eth, n);
        return;
    }
    const wlan::Request r = wlan::parse_request(rx.data, rx.len, ap.own, ap.net);
    if (r.kind == wlan::Ask::kNone) return;
    const bool probe = r.kind == wlan::Ask::kProbe;
    if (ap.requests >= (probe ? kApProbes : kApRequests)) {
        ap.overrun += !probe;
        return;
    }
    ap.request[ap.requests++] = r;
}

void stray(void *context, const uint8_t *buf, uint32_t len) noexcept {
    (void)tx_done(static_cast<Ap *>(context)->tx, buf, len);
}

/* Dev::spill */
bool spill(void *context) noexcept {
    Ap &ap = *static_cast<Ap *>(context);
    uint8_t *const buf = ap.dev->work->frame;
    uint32_t len = 0;
    if (!ring_peek(*ap.dev, ap.dev->rx_data, buf, kRxBufBytes, len)) return false;
    ring_release(*ap.dev, ap.dev->rx_data);
    take(ap, buf, len < kRxBufBytes ? len : kRxBufBytes);
    return true;
}

/* A place for a station that starts: its own, a free one, or the one of another that did not get far. */
ApClient *place(Ap &ap, const uint8_t mac[6]) noexcept {
    if (ApClient *own = find(ap, mac)) return own;
    ApClient *best = nullptr;
    for (ApClient &c : ap.client) {
        if (c.state == ClientState::kFree) return &c;
        if (c.state == ClientState::kAuthenticated && (!best || c.quiet_ms > best->quiet_ms)) best = &c;
    }
    return best;
}

Err to_client(Ap &ap, const ApClient &c, const uint8_t *frame, uint32_t len, bool protect) noexcept {
    return send_data(*ap.dev, ap.tx, frame, len, protect, c.wmm, record_of(ap, c));
}

void answer(Ap &ap, const wlan::Request &r) noexcept {
    uint8_t out[wlan::kMacHeader + 12 + wlan::kApBodyMax];
    const auto reply = [&](uint32_t n) {
        (void)send_mgmt(*ap.dev, ap.tx, out, n, basic_rate(ap), kWlanSelf);
    };
    const auto refuse = [&](uint16_t status) { ++ap.refused, ap.last_status = status; };
    switch (r.kind) {
    case wlan::Ask::kNone:
        return;
    case wlan::Ask::kProbe:
        ++ap.probes;
        reply(wlan::build_probe_answer(out, ap.net, ap.own, r.from));
        return;
    case wlan::Ask::kAuth: {
        uint16_t status = r.algorithm ? wlan::kStatusAlgorithm : r.sequence != 1 ? wlan::kStatusSequence : 0;
        ApClient *const c = status ? nullptr : place(ap, r.from);
        if (!status && !c) status = wlan::kStatusFull;
        if (c) {
            drop(ap, *c, 0);
            copy(c->mac, r.from, 6);
            c->state = ClientState::kAuthenticated;
            c->wmm = false;
            c->quiet_ms = 0;
            if (ap_client_update(*ap.dev, ap.net.band, record_of(ap, *c), c->mac, 0, false, false) !=
                Err::kOk) {
                c->state = ClientState::kFree;
                status = wlan::kStatusRefused;
            }
        }
        if (status) refuse(status);
        reply(wlan::build_auth_answer(out, ap.own, r.from, status));
        return;
    }
    case wlan::Ask::kAssoc: {
        ApClient *const c = find(ap, r.from);
        if (!c) { /* it thinks it is authenticated: it must start again */
            const uint32_t n = wlan::build_deauth(out, ap.own, r.from, kReasonNotAuthenticated);
            copy(out + 16, ap.own, 6);
            reply(n);
            return;
        }
        if (c->state == ClientState::kUp)
            return; /* a repeated or forged request; one that lost us starts anew */
        uint16_t status = wlan::judge_association(r, ap.net);
        const uint8_t index = record_of(ap, *c);
        const uint16_t aid = static_cast<uint16_t>(c - ap.client + 1);
        uint8_t nonce[32], rsn[wlan::kRsnElement];
        if (!status) {
            ap.host.random(nonce, sizeof(nonce));
            wlan::ap_rsn(rsn);
            c->wmm = r.wmm;
            if (!c->auth.start(ap.pmk, ap.own, c->mac, r.rsn, r.rsn_len, rsn, sizeof(rsn), nonce, ap.gtk,
                               1) ||
                ap_client_update(*ap.dev, ap.net.band, index, c->mac, aid, r.wmm, true) != Err::kOk)
                status = wlan::kStatusRefused;
        }
        reply(wlan::build_assoc_answer(out, ap.net, ap.own, r.from, status, aid, r.wmm));
        if (status) {
            refuse(status);
            drop(ap, *c, 0);
            return;
        }
        c->state = ClientState::kHandshake;
        c->wait_ms = c->quiet_ms = 0;
        for (uint64_t &pn : c->pn)
            pn = 0;
        (void)to_client(ap, *c, c->auth.frame(), c->auth.frame_len(), false);
        return;
    }
    case wlan::Ask::kLeave:
        if (ApClient *const c = find(ap, r.from)) drop(ap, *c, 0);
        return;
    }
}

void handshake(Ap &ap, ApClient &c, const uint8_t *frame, uint32_t len) noexcept {
    if (c.state != ClientState::kHandshake) return;
    const bool wrong = c.auth.wrong_password();
    switch (c.auth.input(frame, len, kNoGroupRsc)) {
    case wlan::Authenticator::Step::kNone:
        if (!wrong && c.auth.wrong_password()) ++ap.wrong_password;
        return;
    case wlan::Authenticator::Step::kSend:
        c.wait_ms = 0;
        (void)to_client(ap, c, c.auth.frame(), c.auth.frame_len(), false);
        return;
    case wlan::Authenticator::Step::kDone:
        if (set_key(*ap.dev, c.mac, true, 0, c.auth.tk(), nullptr, record_of(ap, c)) != Err::kOk) {
            drop(ap, c, kReasonHandshake);
            return;
        }
        c.state = ClientState::kUp;
        c.quiet_ms = 0;
        ++ap.joined;
        return;
    case wlan::Authenticator::Step::kFailed:
        drop(ap, c, kReasonHandshake);
        return;
    }
}

void clock(Ap &ap, ApClient &c, uint32_t ms) noexcept {
    c.quiet_ms += ms;
    switch (c.state) {
    case ClientState::kFree:
        return;
    case ClientState::kAuthenticated:
        if (c.quiet_ms >= kApStartMs) drop(ap, c, 0);
        return;
    case ClientState::kHandshake:
        c.wait_ms += ms;
        if (c.wait_ms < kEapolWaitMs) return;
        c.wait_ms = 0;
        if (c.auth.repeat(kNoGroupRsc))
            (void)to_client(ap, c, c.auth.frame(), c.auth.frame_len(), false);
        else
            drop(ap, c, kReasonHandshake);
        return;
    case ClientState::kUp:
        if (c.quiet_ms >= kApQuietMs) drop(ap, c, kReasonInactive);
        return;
    }
}

} // namespace

Err ap_start(Ap &ap, const wlan::ApNetwork &net, const uint8_t pmk[32]) noexcept {
    uint8_t body[wlan::kApBodyMax];
    uint32_t tim_at = 0;
    const uint32_t len = wlan::build_beacon_body(body, net, tim_at);
    if (!len || !ap.host.random) return Err::kTooLong;
    if (ap.on) return Err::kNotReady;
    ap.net = net;
    copy(ap.pmk, pmk, sizeof(ap.pmk));
    ap.host.random(ap.gtk, sizeof(ap.gtk));
    ap.requests = ap.eapols = 0;
    for (ApClient &c : ap.client)
        c.auth.reset(), c.state = ClientState::kFree;
    ap.dev->stray = stray;
    ap.dev->stray_context = &ap;
    ap.dev->spill = spill;
    wlan::Bss bss{};
    bss.band = net.band, bss.channel = bss.centre = net.channel, bss.interval = net.interval;
    copy(bss.bssid, ap.own, 6);
    Err e = remove_interface(*ap.dev, ap.own);
    if (e == Err::kOk) e = add_interface(*ap.dev, ap.own, true);
    if (e == Err::kOk) e = set_fixed_rates(ap.dev->io);
    if (e == Err::kOk) e = ap_bss_update(*ap.dev, bss, ap.own, false);
    if (e == Err::kOk) e = ap_beacon_times(*ap.dev, net.interval, net.dtim);
    if (e == Err::kOk) e = ap_group_update(*ap.dev);
    if (e == Err::kOk) e = set_key(*ap.dev, ap.own, false, 1, ap.gtk, nullptr);
    if (e == Err::kOk) e = ap_beacon(*ap.dev, body, len, tim_at);
    /* as Linux has it: only after the BSS record, or the firmware does not send */
    if (e == Err::kOk) e = set_edca(*ap.dev, wlan::kApEdca);
    ap.on = e == Err::kOk;
    return e;
}

void ap_stop(Ap &ap) noexcept {
    ap.on = false; /* first: nothing that arrives during the goodbyes is taken */
    for (ApClient &c : ap.client)
        drop(ap, c, kReasonLeaving);
    ap.requests = ap.eapols = 0; /* the keys go: no handshake may start without them */
    for (uint8_t &b : ap.pmk)
        *static_cast<volatile uint8_t *>(&b) = 0;
    for (uint8_t &b : ap.gtk)
        *static_cast<volatile uint8_t *>(&b) = 0;
}

bool ap_poll(Ap &ap, uint32_t elapsed_ms) noexcept {
    bool any = false;
    uint8_t *const buf = ap.dev->work->frame;
    Ring *const rings[] = {&ap.dev->rx_mcu, &ap.dev->rx_data};
    for (Ring *ring : rings)
        for (uint32_t i = 0; i < ring->entries; ++i) {
            uint32_t len = 0;
            if (ring_receive(*ap.dev, *ring, buf, kRxBufBytes, len, 0) != Err::kOk) break;
            any = true;
            take(ap, buf, len < kRxBufBytes ? len : kRxBufBytes);
        }
    for (uint32_t i = 0; i < elapsed_ms && i < kApTxLimitMs; ++i)
        tx_age(ap.tx, kApTxLimitMs);
    if (!ap.on) return any;
    /* A command on the way may add to both lists, so each entry leaves before it is looked at. The number of turns
     * is fixed: a flood waits for the next call. */
    for (uint32_t turns = ap.requests; turns && ap.requests; --turns) {
        const wlan::Request r = ap.request[0];
        --ap.requests;
        for (uint32_t i = 0; i < ap.requests; ++i)
            ap.request[i] = ap.request[i + 1];
        answer(ap, r);
    }
    for (uint32_t turns = ap.eapols; turns && ap.eapols; --turns) {
        const auto e = ap.eapol[0];
        --ap.eapols;
        for (uint32_t i = 0; i < ap.eapols; ++i)
            ap.eapol[i] = ap.eapol[i + 1];
        /* the place may have a new owner since */
        ApClient &c = ap.client[e.client];
        if (same(e.data + 6, c.mac, 6)) handshake(ap, c, e.data, e.len);
    }
    for (ApClient &c : ap.client)
        clock(ap, c, elapsed_ms);
    return any;
}

Err ap_send(Ap &ap, const uint8_t *frame, uint32_t len) noexcept {
    if (len < wlan::kEthHeader || len > wlan::kEthMax) return Err::kTooLong;
    Err e = Err::kNotReady;
    if (!ap.on) return e;
    if (frame[0] & 1u) {
        if (ap_joined(ap)) e = send_group(ap, frame, len);
    } else if (const ApClient *const c = find(ap, frame); c && c->state == ClientState::kUp) {
        e = to_client(ap, *c, frame, len, true);
    }
    if (e == Err::kOk) ++ap.sent;
    return e;
}

uint32_t ap_joined(const Ap &ap) noexcept {
    uint32_t n = 0;
    for (const ApClient &c : ap.client)
        n += c.state == ClientState::kUp;
    return n;
}

} // namespace malum::mt7925
