// dwc3_dev against a register model, one case per host unittest (tests/test_q8b_usb.py TestDwc3Dev).
// The model records every register write; DCTL.CSFTRST and DEPCMD.CMDACT clear on their own unless a case
// says otherwise, and events are injected into the event buffer as the hardware would write them.
#include "dwc3_dev.hpp"
#include "dwc3_fifo.hpp"

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace malum;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                          \
            return false;                                                                                    \
        }                                                                                                    \
    } while (0)

namespace {

constexpr uint32_t DCFG = 0xc700, DCTL = 0xc704, DEVTEN = 0xc708, DSTS = 0xc70c, DALEPENA = 0xc720;
constexpr uint32_t GCTL = 0xc110, GEVNTADRLO = 0xc400, GEVNTADRHI = 0xc404, GEVNTSIZ = 0xc408,
                   GEVNTCOUNT = 0xc40c, GUSB3PIPECTL = 0xc2c0;
constexpr uint32_t kRunStop = 1u << 31, kCsftrst = 1u << 30, kCmdAct = 1u << 10;
constexpr uint64_t kDmaPa = 0x80000000ull;
constexpr uint64_t kSingleRequestTrace = 0x47afca879c99751full;

struct Write {
    bool core;
    uint32_t off, val;
};

std::map<uint32_t, uint32_t> g_core, g_qs;
std::vector<Write> g_writes;
bool g_csftrst_sticks = false;
bool g_never_halts = false; /* a core that keeps DEVCTRLHLT clear */
uint32_t g_evt_pos = 0, g_evt_pending = 0;
alignas(4096) uint8_t g_dma[malum::dwc3::kDmaBytes];
std::vector<std::string> g_calls;
uint32_t g_last_ticket = 0;
bool g_start_too_soon = false;
int g_end_pending_phys = -1;
uint32_t g_last_end_wait[32] = {};

constexpr uint32_t dep_cmd_reg(uint32_t phys) {
    return 0xc80cu + 0x10u * phys;
}

uint32_t g_dsts_reads_halted = 0; /* DSTS reads that saw HALTED, the wait connect(false) must do */
uint32_t core_rd(uint32_t off) noexcept {
    if (off == GEVNTCOUNT) return g_evt_pending;
    if (off == DSTS) { /* the controller halts once RUN_STOP is clear: DSTS.DEVCTRLHLT (bit 22) */
        /* the core halts once RUN_STOP is clear and every event is acknowledged (GEVNTCOUNT 0) */
        const bool halted = !(g_core[DCTL] & kRunStop) && g_evt_pending == 0 && !g_never_halts;
        const uint32_t v = (g_core[DSTS] & ~(1u << 22)) | (halted ? (1u << 22) : 0u);
        if (v & (1u << 22)) ++g_dsts_reads_halted;
        return v;
    }
    return g_core[off];
}
void core_wr(uint32_t off, uint32_t v) noexcept {
    g_writes.push_back({true, off, v});
    if (off >= 0xc800u && off < 0xca00u && (off & 0xfu) == 0xcu && (v & 0xfu) == 6u) {
        const uint32_t phys = (off - 0xc80cu) / 0x10u;
        /* a StartTransfer right after an EndTransfer on the same endpoint, without the wait, is an error */
        for (size_t i = g_writes.size() - 1; i-- > 0;)
            if (g_writes[i].core && g_writes[i].off == off) {
                if ((g_writes[i].val & 0xfu) == 8u && g_last_end_wait[phys] < 100u) g_start_too_soon = true;
                break;
            }
    }
    if (off >= 0xc800u && off < 0xca00u && (off & 0xfu) == 0xcu && (v & 0xfu) == 8u)
        g_end_pending_phys = static_cast<int>((off - 0xc80cu) / 0x10u),
        g_last_end_wait[g_end_pending_phys] = 0;
    if (off == DCTL && (v & kCsftrst) && !g_csftrst_sticks) v &= ~kCsftrst;
    if (off == GEVNTADRLO) g_evt_pos = 0; /* a new event buffer is written from its start */
    if (off >= 0xc800u && off < 0xca00u && (off & 0xfu) == 0xcu) {
        const uint32_t phys = (off - 0xc80cu) / 0x10u;
        /* DEPCMD reads back the parameter bits as written; StartTransfer returns its resource index. */
        v &= ~kCmdAct;
        if ((v & 0xfu) == 6u) v = (v & ~(0x7fu << 16)) | ((phys + 1u) << 16);
    }
    if (off == GEVNTCOUNT) {
        g_evt_pending -= v;
        g_evt_pos = (g_evt_pos + v) % 4096u;
        return;
    }
    g_core[off] = v;
}
uint32_t qs_rd(uint32_t off) noexcept {
    return g_qs[off];
}
void qs_wr(uint32_t off, uint32_t v) noexcept {
    g_writes.push_back({false, off, v});
    g_qs[off] = v;
}
int g_setup_synced_at = -1; /* register writes before the setup buffer was first cleaned */
void nop_sync(void *va, uint32_t len) noexcept {
    const uint8_t *p = static_cast<uint8_t *>(va), *setup = g_dma + 4096 + 2048;
    if (g_setup_synced_at < 0 && p <= setup && p + len >= setup + 8) g_setup_synced_at = static_cast<int>(g_writes.size());
}
void nop() noexcept {}
/* Time waited after the last EndTransfer, per endpoint. */
void nop_delay(uint32_t us) noexcept {
    if (g_end_pending_phys >= 0) g_last_end_wait[g_end_pending_phys] += us;
}

void inject(uint32_t raw) {
    std::memcpy(g_dma + (g_evt_pos + g_evt_pending) % 4096u, &raw, 4);
    g_evt_pending += 4;
}
constexpr uint32_t dev_event(uint32_t type, uint32_t info = 0) {
    return 1u | (type << 8) | (info << 16);
}
constexpr uint32_t ep_event(uint32_t phys, uint32_t type, uint32_t status = 0, uint32_t param = 0) {
    return (phys << 1) | (type << 6) | (status << 12) | (param << 16);
}

dwc3::Env env() {
    return dwc3::Env{{core_rd, core_wr}, {qs_rd, qs_wr}, {g_dma, kDmaPa, sizeof(g_dma)}, nop_sync, nop, nop,
                     nop_delay};
}

/* Index of the first write to `off` with all of `bits` set, at or after `from`; -1 if none. */
int find(bool core, uint32_t off, uint32_t bits = 0, int from = 0) {
    for (size_t i = static_cast<size_t>(from); i < g_writes.size(); ++i)
        if (g_writes[i].core == core && g_writes[i].off == off && (g_writes[i].val & bits) == bits)
            return static_cast<int>(i);
    return -1;
}
/* DEPCMD writes for a physical endpoint, as (command code, par0). */
std::vector<std::pair<uint32_t, uint32_t>> cmds(uint32_t phys) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    for (size_t i = 0; i < g_writes.size(); ++i)
        if (g_writes[i].core && g_writes[i].off == dep_cmd_reg(phys)) {
            uint32_t par0 = 0;
            for (size_t j = i; j-- > 0;)
                if (g_writes[j].core && g_writes[j].off == dep_cmd_reg(phys) - 4u) {
                    par0 = g_writes[j].val;
                    break;
                }
            out.push_back({g_writes[i].val & 0xfu, par0});
        }
    return out;
}

bool init_sequence() {
    CHECK(dwc3::dev_init(env()));
    const int rst = find(true, DCTL, kCsftrst);
    const int gctl = find(true, GCTL);
    CHECK(rst >= 0 && gctl > rst && ((g_core[GCTL] >> 12) & 3u) == 2u);
    const int hs = find(false, 0x10, (1u << 20) | (1u << 28)), ss = find(false, 0x30, 1u << 24);
    CHECK(hs > gctl && ss > gctl);
    CHECK(find(true, DCFG) > gctl && (g_core[DCFG] & 7u) == 0u);
    CHECK(g_core[GEVNTADRLO] == static_cast<uint32_t>(kDmaPa) && g_core[GEVNTADRHI] == 0u);
    CHECK((g_core[GEVNTSIZ] & 0xffffu) == 4096u && !(g_core[GEVNTSIZ] & (1u << 31)));
    CHECK(g_core[DEVTEN] == 0x0fu); /* disconnect, reset, connect done, link state */
    const auto ep0 = cmds(0), ep1 = cmds(1);
    CHECK(ep0.size() >= 4 && ep0[0].first == 9u); /* DEPSTARTCFG, DEPCFG, DEPXFERCFG, STARTTRANSFER */
    CHECK(ep0[1].first == 1u && ep1.size() >= 2 && ep1[0].first == 1u);
    CHECK(ep0[2].first == 2u && ep1[1].first == 2u);
    CHECK(ep0.back().first == 6u); /* the first setup TRB */
    CHECK((g_core[DALEPENA] & 3u) == 3u);
    CHECK(find(true, DCTL, kRunStop) < 0);
    dwc3::dev_backend().connect(true);
    CHECK(find(true, DCTL, kRunStop) >= 0);
    return true;
}

bool soft_reset_timeout_is_bounded() {
    g_csftrst_sticks = true;
    CHECK(!dwc3::dev_init(env()));
    CHECK(find(true, DCTL, kRunStop) < 0);
    CHECK(cmds(0).empty());
    return true;
}

bool full_speed_uses_mps_64() {
    CHECK(dwc3::dev_init(env()));
    g_core[DSTS] = 1u; /* CONNECTSPD full speed */
    inject(dev_event(2));
    dwc3::dev_poll();
    CHECK(!g_calls.empty() && g_calls.back() == "connect_done 1");
    CHECK(dwc3::dev_backend().activate(0x81, 2, 512));
    const auto ep3 = cmds(3);
    CHECK(!ep3.empty() && ep3[0].first == 1u && ((ep3[0].second >> 3) & 0x7ffu) == 64u);
    CHECK(((ep3[0].second >> 22) & 0xfu) == 0u && !dwc3::dev_superspeed());
    return true;
}

bool reset_returns_ep0_to_setup() {
    CHECK(dwc3::dev_init(env()));
    const size_t starts = cmds(0).size();
    inject(ep_event(0, 1)); /* setup TRB completes */
    dwc3::dev_poll();
    CHECK(!g_calls.empty() && g_calls.back().rfind("setup", 0) == 0);
    inject(dev_event(1));
    dwc3::dev_poll();
    CHECK(g_calls.back() == "reset");
    const auto ep0 = cmds(0);
    CHECK(ep0.size() > starts && ep0.back().first == 6u);
    CHECK((g_core[DCFG] & (0x7fu << 3)) == 0u);
    return true;
}

/* Before power goes away (shutdown_q8b) the gadget leaves the bus: RUN_STOP clear, then the wait for
 * DSTS.DEVCTRLHLT, as Linux's dwc3_gadget_run_stop(false). */
bool disconnect_halts_the_controller() {
    CHECK(dwc3::dev_init(env()));
    dwc3::dev_backend().connect(true);
    CHECK(g_core[DCTL] & kRunStop);
    g_dsts_reads_halted = 0;
    dwc3::dev_backend().connect(false);
    CHECK(!(g_core[DCTL] & kRunStop));
    CHECK(g_dsts_reads_halted >= 1u);
    return true;
}

/* shutdown_q8b: halt() acknowledges the events that hold the halt off, and the gadget stays off the bus. */
bool halt_acks_events_and_latches() {
    CHECK(dwc3::dev_init(env()));
    const auto hw = dwc3::dev_backend();
    hw.connect(true);
    inject(dev_event(0));
    inject(dev_event(4));
    CHECK(hw.halt());
    CHECK(!(g_core[DCTL] & kRunStop) && g_evt_pending == 0);
    const size_t before = g_writes.size();
    hw.connect(true); /* the stack asking to go on the bus again, e.g. a racing goOnBus */
    CHECK(!(g_core[DCTL] & kRunStop));
    for (size_t i = before; i < g_writes.size(); ++i)
        CHECK(!(g_writes[i].core && g_writes[i].off == DCTL && (g_writes[i].val & kRunStop)));
    return true;
}

/* No DEVCTRLHLT in time: a core soft reset stops the DMA, and halt() says the halt was not clean. */
bool halt_falls_back_to_soft_reset() {
    CHECK(dwc3::dev_init(env()));
    const auto hw = dwc3::dev_backend();
    hw.connect(true);
    g_never_halts = true;
    const size_t before = g_writes.size();
    CHECK(!hw.halt());
    bool reset = false;
    for (size_t i = before; i < g_writes.size(); ++i)
        reset |= g_writes[i].core && g_writes[i].off == DCTL && (g_writes[i].val & kCsftrst);
    CHECK(reset && !(g_core[DCTL] & kRunStop));
    return true;
}

bool disconnect_ends_transfers() {
    CHECK(dwc3::dev_init(env()));
    const auto hw = dwc3::dev_backend();
    CHECK(hw.activate(0x81, 2, 512));
    CHECK(hw.queue(0x81, 0x90000000ull, 1500, false));
    CHECK(cmds(3).back().first == 6u);
    inject(dev_event(0));
    dwc3::dev_poll();
    CHECK(cmds(3).back().first == 8u); /* ENDTRANSFER */
    int cable_off = 0;
    for (const auto &c : g_calls)
        cable_off += c == "cable 0";
    CHECK(cable_off == 1);
    return true;
}

/* No host: off the bus after kQuietMs, back kOffBusMs later; after kQuickReplugs attempts the slow pace. */
bool silent_host_replugs() {
    CHECK(dwc3::dev_init(env()));
    const auto hw = dwc3::dev_backend();
    for (uint32_t i = 0; i < 2 * dwc3::kQuietMs; ++i)
        CHECK(!dwc3::dev_poll()); /* off the bus: nothing to watch */
    hw.connect(true);
    uint32_t replugs = 0, off = 0;
    for (uint32_t i = 0; i < 100000u; ++i) {
        replugs += dwc3::dev_poll();
        off += !(g_core[DCTL] & kRunStop);
    }
    CHECK(replugs == dwc3::kQuickReplugs);
    CHECK(off == replugs * dwc3::kOffBusMs);
    CHECK(g_core[DCTL] & kRunStop);
    int resets = 0;
    for (const auto &w : g_writes)
        resets += w.core && w.off == DCTL && (w.val & kCsftrst);
    CHECK(resets == 1 + int(replugs)); /* the controller is started anew each time */
    int on = 0, gone = 0;
    for (const auto &c : g_calls)
        on += c == "cable 1", gone += c == "cable 0";
    CHECK(on == int(replugs) && gone == int(replugs));
    return true;
}
/* An address and running frames: left alone. The frames stop: replug. halt(): never back on the bus. */
bool live_host_is_left_alone() {
    CHECK(dwc3::dev_init(env()));
    const auto hw = dwc3::dev_backend();
    hw.connect(true);
    hw.set_address(5);
    CHECK(hw.activate(0x81, 2, 512));
    for (uint32_t t = 1; t <= 2; ++t) {
        CHECK(hw.queue(0x81, 0x90000000ull, 100, false));
        inject(ep_event(3, 1));
        (void)dwc3::dev_poll();
        CHECK(g_last_ticket == t);
    }
    for (uint32_t i = 0; i < 3 * dwc3::kQuietMs; ++i) {
        g_core[DSTS] = (g_core[DSTS] & ~(0x3fffu << 3)) | ((i * 8u) & 0x3fffu) << 3;
        CHECK(!dwc3::dev_poll());
    }
    uint32_t replugs = 0;
    for (uint32_t i = 0; i < dwc3::kQuietMs + 100u; ++i)
        replugs += dwc3::dev_poll();
    CHECK(replugs == 1u && !(g_core[DCTL] & kRunStop) && !(g_core[DCFG] & (0x7fu << 3)));
    for (uint32_t i = 0; i < dwc3::kOffBusMs; ++i)
        (void)dwc3::dev_poll();
    CHECK(g_core[DCTL] & kRunStop);
    CHECK(hw.activate(0x81, 2, 512) && hw.queue(0x81, 0x90000000ull, 100, false));
    inject(ep_event(3, 1));
    (void)dwc3::dev_poll();
    CHECK(g_last_ticket == 3u); /* two starts before the restart: the count goes on */
    (void)hw.halt();
    for (uint32_t i = 0; i < 2 * dwc3::kQuietMs; ++i)
        CHECK(!dwc3::dev_poll());
    CHECK(!(g_core[DCTL] & kRunStop));
    return true;
}

/* The host is there and sends frames, but gave up before it opened the network's bulk endpoints: replug. */
bool half_configured_host_replugs() {
    CHECK(dwc3::dev_init(env()));
    const auto hw = dwc3::dev_backend();
    hw.connect(true);
    hw.set_address(5);
    CHECK(hw.activate(0x82, 3, 16)); /* the notification endpoint alone is not a network */
    uint32_t replugs = 0;
    for (uint32_t i = 0; i < dwc3::kQuietMs + 100u; ++i) {
        g_core[DSTS] = (g_core[DSTS] & ~(0x3fffu << 3)) | ((i * 8u) & 0x3fffu) << 3;
        replugs += dwc3::dev_poll();
    }
    CHECK(replugs == 1u);
    return true;
}

/* Env::speed (boot arg malum_usb3): the speed field, and the SuperSpeed PHY kept awake, before the core goes on
 * the bus; without it neither the field nor the PHY register is written. */
bool superspeed_is_asked_for() {
    constexpr uint32_t kSusphy = 1u << 17, kUxExitPx = 1u << 27;
    g_core[GUSB3PIPECTL] = kSusphy | kUxExitPx | 0x2u;
    dwc3::Env e = env();
    CHECK(dwc3::dev_init(e));
    CHECK((g_core[DCFG] & 7u) == 0u && find(true, GUSB3PIPECTL) < 0);
    for (const uint32_t speed : {4u, 5u}) {
        g_writes.clear();
        e.speed = speed;
        CHECK(dwc3::dev_init(e));
        CHECK((g_core[DCFG] & 7u) == speed);
        CHECK(g_core[GUSB3PIPECTL] == 0x2u);
        dwc3::dev_backend().connect(true);
        const int run = find(true, DCTL, kRunStop);
        CHECK(run > find(true, DCFG) && run > find(true, GUSB3PIPECTL));
    }
    return true;
}

/* The count of packets an OUT endpoint offers the host (DCFG.NUMP) comes from the receive RAM: with 0 a SuperSpeed
 * host never sends the status stage of a control read. */
bool superspeed_offers_packets() {
    dwc3::Env e = env();
    CHECK(dwc3::dev_init(e));
    CHECK(((g_core[DCFG] >> 17) & 0x1fu) == 0u && find(true, 0xc10c) < 0); /* high speed: untouched */
    e.speed = 5u;
    g_core[0xc140] = 64u << 8; /* GHWPARAMS0: 8 bytes per RAM word */
    const std::pair<uint32_t, uint32_t> depth_nump[] = {{0x800u, 15u}, {0x400u, 7u}, {0x4000u, 16u}, {0u, 1u}, {4u, 1u}};
    for (const auto &[depth, nump] : depth_nump) {
        g_core[0xc15c] = depth << 16 | 0x7u; /* GHWPARAMS7: RAM2 depth */
        g_core[0xc10c] = 1u << 26 | 1u;      /* GRXTHRCFG.PKTCNTSEL (DWC_usb31) set */
        g_core[DCFG] = 0x1fu << 17;
        CHECK(dwc3::dev_init(e));
        CHECK(((g_core[DCFG] >> 17) & 0x1fu) == nump);
        CHECK(g_core[0xc10c] == 1u);
    }
    return true;
}

/* The setup buffer leaves the cache before the controller may write it: a dirty line would later overwrite the
 * first setup packet. */
bool first_setup_survives_the_cache() {
    CHECK(dwc3::dev_init(env()));
    CHECK(g_setup_synced_at >= 0);
    const int start = find(true, dep_cmd_reg(0), 6u);
    CHECK(start >= 0 && g_setup_synced_at <= start);
    return true;
}

/* A host connected at SuperSpeed: endpoint 0 takes 512 bytes, bulk endpoints 1024. */
bool superspeed_packet_sizes() {
    dwc3::Env e = env();
    e.speed = 4u;
    CHECK(dwc3::dev_init(e));
    g_core[DSTS] = 4u;
    inject(dev_event(2));
    dwc3::dev_poll();
    CHECK(!g_calls.empty() && g_calls.back() == "connect_done 3");
    CHECK(((cmds(0).back().second >> 3) & 0x7ffu) == 512u && ((cmds(1).back().second >> 3) & 0x7ffu) == 512u);
    CHECK(dwc3::dev_backend().activate(0x81, 2, 512));
    CHECK(((cmds(3)[0].second >> 3) & 0x7ffu) == 1024u);
    CHECK(((cmds(3)[0].second >> 22) & 0xfu) == 15u); /* the companion descriptor's bMaxBurst */
    CHECK(dwc3::dev_backend().activate(0x82, 3, 16));
    CHECK(((cmds(5)[0].second >> 22) & 0xfu) == 0u);
    CHECK(((cmds(0).back().second >> 22) & 0xfu) == 0u);
    CHECK(dwc3::dev_superspeed());
    return true;
}

/* The DCFG speed field at each time the core goes back on the bus while no host answers. */
std::vector<uint32_t> speeds_while_silent(uint32_t replugs) {
    std::vector<uint32_t> out;
    for (uint32_t i = 0; i < 400000u && out.size() < replugs; ++i) {
        const bool was_off = !(g_core[DCTL] & kRunStop);
        (void)dwc3::dev_poll();
        if (was_off && (g_core[DCTL] & kRunStop)) out.push_back(g_core[DCFG] & 7u);
    }
    return out;
}

/* No network at SuperSpeed: after kSsTries attempts the gadget asks for high speed and stays there. */
bool superspeed_falls_back() {
    dwc3::Env e = env();
    e.speed = 5u;
    CHECK(dwc3::dev_init(e));
    dwc3::dev_backend().connect(true);
    CHECK((g_core[DCFG] & 7u) == 5u);
    CHECK(dwc3::kSsTries == 2u);
    CHECK((speeds_while_silent(5) == std::vector<uint32_t>{5u, 0u, 0u, 0u, 0u}));
    return true;
}

/* DSTS counts no frames at SuperSpeed: there a link in U0 to U2 is the sign of life. */
bool superspeed_link_state_is_alive() {
    dwc3::Env e = env();
    e.speed = 5u;
    CHECK(dwc3::dev_init(e));
    const auto hw = dwc3::dev_backend();
    hw.connect(true);
    g_core[DSTS] = 5u;
    inject(dev_event(2));
    (void)dwc3::dev_poll();
    hw.set_address(1);
    CHECK(hw.activate(0x82, 2, 1024));
    for (const uint32_t link : {0u, 1u, 2u}) {
        g_core[DSTS] = 5u | link << 18;
        for (uint32_t i = 0; i < 2 * dwc3::kQuietMs; ++i)
            CHECK(!dwc3::dev_poll());
    }
    for (const uint32_t link : {3u, 4u, 5u, 6u}) {
        CHECK(dwc3::dev_init(e));
        hw.connect(true);
        g_core[DSTS] = 5u;
        inject(dev_event(2));
        (void)dwc3::dev_poll();
        hw.set_address(1);
        CHECK(hw.activate(0x82, 2, 1024));
        g_core[DSTS] = 5u | link << 18;
        uint32_t replugs = 0;
        for (uint32_t i = 0; i < dwc3::kQuietMs + 100u; ++i)
            replugs += dwc3::dev_poll();
        CHECK(replugs == 1u);
    }
    return true;
}

/* SuperSpeed has carried the network before and the host went away: both speeds in turn, so that neither a sleeping
 * Mac nor a worse cable leaves the board without a link. */
bool proven_superspeed_is_tried_again() {
    dwc3::Env e = env();
    e.speed = 4u;
    CHECK(dwc3::dev_init(e));
    const auto hw = dwc3::dev_backend();
    hw.connect(true);
    g_core[DSTS] = 4u;
    inject(dev_event(2));
    (void)dwc3::dev_poll();
    hw.set_address(5);
    CHECK(hw.activate(0x81, 2, 1024));
    for (uint32_t i = 0; i < 1000u; ++i)
        CHECK(!dwc3::dev_poll());
    g_core[DSTS] = 4u | 5u << 18; /* the host is gone: receiver detection */
    CHECK((speeds_while_silent(4) == std::vector<uint32_t>{4u, 0u, 4u, 0u}));
    return true;
}

/* GET_DESCRIPTOR(device, 18): setup, IN data, then the OUT status only after XferNotReady(Status). */
bool control_in_transfer() {
    CHECK(dwc3::dev_init(env()));
    const uint8_t setup[8] = {0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 0x12, 0x00};
    std::memcpy(g_dma + 4096 + 2048, setup, 8);
    inject(ep_event(0, 1));
    dwc3::dev_poll();
    CHECK(g_calls.back() == "setup 80 06");
    const auto hw = dwc3::dev_backend();
    CHECK(hw.queue(0x80, 0x90000000ull, 18, false));
    CHECK(cmds(1).back().first == 6u);
    uint32_t trb[4];
    std::memcpy(trb, g_dma + 4096 + 64, 16);
    CHECK(((trb[3] >> 4) & 0x3fu) == 5u && trb[2] == 18u); /* ControlData, 18 bytes */
    trb[2] = 0;                                            /* all moved */
    std::memcpy(g_dma + 4096 + 64, trb, 16);
    inject(ep_event(1, 1));
    dwc3::dev_poll();
    CHECK(g_calls.back() == "complete 128 18 ok" && g_last_ticket == 1u); /* first start on phys 1 */
    const size_t before = cmds(0).size();
    CHECK(hw.queue(0x00, 0x90000000ull, 0, false));
    CHECK(cmds(0).size() == before); /* not before XferNotReady(Status) */
    inject(ep_event(0, 3, 2));
    dwc3::dev_poll();
    CHECK(cmds(0).size() == before + 1 && cmds(0).back().first == 6u);
    std::memcpy(trb, g_dma + 4096, 16);
    CHECK(((trb[3] >> 4) & 0x3fu) == 4u); /* ControlStatus3 */
    inject(ep_event(0, 1));
    dwc3::dev_poll();
    CHECK(g_calls.back() == "complete 0 0 ok" && g_last_ticket == 1u); /* first start on phys 0 */
    hw.ep0_idle();
    std::memcpy(trb, g_dma + 4096, 16);
    CHECK(((trb[3] >> 4) & 0x3fu) == 2u && cmds(0).back().first == 6u); /* the next setup */
    return true;
}

/* Final review M2: control IN data shorter than wLength and a whole number of packets ends with a zero-length
 * packet: a chained ControlData TRB pair, the length counted from the first TRB. */
bool control_in_zlp() {
    constexpr uint32_t kLst = 1u << 1, kChn = 1u << 2, kIoc = 1u << 11; /* TRB control (dwc3 databook) */
    CHECK(dwc3::dev_init(env()));
    const uint8_t setup[8] = {0x80, 0x06, 0x00, 0x02, 0x00, 0x00, 0xff, 0x00}; /* wLength 255 */
    std::memcpy(g_dma + 4096 + 2048, setup, 8);
    inject(ep_event(0, 1));
    dwc3::dev_poll();
    const auto hw = dwc3::dev_backend();
    CHECK(hw.queue(0x80, 0x90000000ull, 64, true));
    uint32_t t0[4], t1[4];
    std::memcpy(t0, g_dma + 4096 + 64, 16);
    std::memcpy(t1, g_dma + 4096 + 64 + 16, 16);
    CHECK(((t0[3] >> 4) & 0x3fu) == 5u && t0[2] == 64u);
    CHECK((t0[3] & kChn) && !(t0[3] & kLst) && !(t0[3] & kIoc));
    CHECK(((t1[3] >> 4) & 0x3fu) == 5u && t1[2] == 0u && (t1[3] & kLst) && (t1[3] & kIoc));
    t0[2] = 0;
    std::memcpy(g_dma + 4096 + 64, t0, 16);
    inject(ep_event(1, 1));
    dwc3::dev_poll();
    CHECK(g_calls.back() == "complete 128 64 ok");
    return true;
}

/* The StartTransfer parameter 1 (TRB address low word) last written for an endpoint. */
uint32_t last_start_trb(uint32_t phys) {
    uint32_t par1 = 0;
    for (size_t i = 0; i < g_writes.size(); ++i) {
        if (g_writes[i].core && g_writes[i].off == dep_cmd_reg(phys) - 8u) par1 = g_writes[i].val;
    }
    return par1;
}

/* Review finding 1: an endpoint pair's TRBs must not share a 64-byte cache line (no dma-coherent). */
bool trbs_do_not_share_cache_lines() {
    CHECK(dwc3::dev_init(env()));
    const auto hw = dwc3::dev_backend();
    CHECK(hw.activate(0x02, 2, 512) && hw.activate(0x82, 2, 512));
    CHECK(hw.queue(0x02, 0x90000000ull, 512, false) && hw.queue(0x82, 0x90010000ull, 512, false));
    const uint32_t out = last_start_trb(4), in = last_start_trb(5);
    CHECK(out % 64u == 0u && in % 64u == 0u && out / 64u != in / 64u);
    return true;
}

/* Review finding 2: only StartTransfer yields the resource index EndTransfer must name. */
bool resource_survives_other_commands() {
    CHECK(dwc3::dev_init(env()));
    const auto hw = dwc3::dev_backend();
    CHECK(hw.activate(0x81, 2, 512));
    CHECK(hw.queue(0x81, 0x90000000ull, 1500, false));
    hw.stall(0x81, true);
    hw.stall(0x81, false);
    hw.abort(0x81);
    uint32_t end = 0;
    for (const auto &w : g_writes)
        if (w.core && w.off == dep_cmd_reg(3) && (w.val & 0xfu) == 8u) end = w.val;
    CHECK(((end >> 16) & 0x7fu) == 4u); /* the model's resource for physical endpoint 3 */
    return true;
}

/* Review finding 3: no StartTransfer right after an EndTransfer; an armed setup TRB survives a reset. */
bool end_transfer_is_waited_for() {
    CHECK(dwc3::dev_init(env()));
    const auto hw = dwc3::dev_backend();
    CHECK(hw.activate(0x81, 2, 512));
    CHECK(hw.queue(0x81, 0x90000000ull, 1500, false));
    hw.abort(0x81);
    CHECK(hw.queue(0x81, 0x90000000ull, 1500, false));
    CHECK(!g_start_too_soon);
    const size_t ep0_cmds = cmds(0).size();
    inject(dev_event(1)); /* reset while the first setup TRB is armed */
    dwc3::dev_poll();
    CHECK(cmds(0).size() == ep0_cmds);
    CHECK(!g_start_too_soon);
    return true;
}

/* Final review M5: reactivating an endpoint with a transfer running ends that transfer first. */
bool activate_ends_running_transfer() {
    CHECK(dwc3::dev_init(env()));
    const auto hw = dwc3::dev_backend();
    CHECK(hw.activate(0x81, 2, 512));
    CHECK(hw.queue(0x81, 0x90000000ull, 1500, false));
    const uint32_t phys = 3; /* 0x81 */
    const size_t before = cmds(phys).size();
    CHECK(hw.activate(0x81, 2, 512));
    CHECK(cmds(phys).size() > before && cmds(phys)[before].first == 8u); /* EndTransfer before SetEpConfig */
    CHECK(hw.queue(0x81, 0x90000000ull, 1500, false));
    CHECK(!g_start_too_soon);
    return true;
}

/* Final review M8: a bulk IN transfer of whole packets is a Normal TRB chained to a zero-length one. */
bool bulk_in_zlp_pair() {
    constexpr uint32_t kLst = 1u << 1, kChn = 1u << 2, kIoc = 1u << 11;
    CHECK(dwc3::dev_init(env()));
    const auto hw = dwc3::dev_backend();
    CHECK(hw.activate(0x81, 2, 512));
    CHECK(hw.queue(0x81, 0x90000000ull, 1024, true));
    const uint32_t phys = 3;
    uint32_t t0[4], t1[4];
    std::memcpy(t0, g_dma + 4096 + 64 * phys, 16);
    std::memcpy(t1, g_dma + 4096 + 64 * phys + 16, 16);
    CHECK(((t0[3] >> 4) & 0x3fu) == 1u && t0[2] == 1024u && (t0[3] & kChn) && !(t0[3] & (kLst | kIoc)));
    CHECK(((t1[3] >> 4) & 0x3fu) == 1u && t1[2] == 0u && (t1[3] & kLst) && (t1[3] & kIoc));
    t0[2] = 0;
    std::memcpy(g_dma + 4096 + 64 * phys, t0, 16);
    inject(ep_event(phys, 1));
    dwc3::dev_poll();
    CHECK(g_calls.back() == "complete 129 1024 ok");
    CHECK(hw.queue(0x81, 0x90000000ull, 1000, false)); /* not whole packets: one TRB, last */
    std::memcpy(t0, g_dma + 4096 + 64 * phys, 16);
    CHECK(t0[2] == 1000u && (t0[3] & kLst) && !(t0[3] & kChn));
    return true;
}

/* Final review M8: a control OUT data stage takes whole packets and reports the bytes that came. */
bool control_out_data_stage() {
    CHECK(dwc3::dev_init(env()));
    const uint8_t setup[8] = {0x21, 0x20, 0x00, 0x00, 0x00, 0x00, 0x07, 0x00}; /* class OUT, 7 bytes */
    std::memcpy(g_dma + 4096 + 2048, setup, 8);
    inject(ep_event(0, 1));
    dwc3::dev_poll();
    CHECK(g_calls.back() == "setup 21 20");
    const auto hw = dwc3::dev_backend();
    CHECK(!hw.queue(0x80, 0x90000000ull, 7, false)); /* wrong direction for this setup */
    CHECK(hw.queue(0x00, 0x90000000ull, 7, false));
    uint32_t t[4];
    std::memcpy(t, g_dma + 4096, 16);
    CHECK(((t[3] >> 4) & 0x3fu) == 5u && t[2] == 64u); /* ControlData, one whole packet */
    t[2] = 64u - 7u;
    std::memcpy(g_dma + 4096, t, 16);
    inject(ep_event(0, 1));
    dwc3::dev_poll();
    CHECK(g_calls.back() == "complete 0 7 ok");
    return true;
}

/* (malum_usb_irq=1): the activity marker the poll thread watches: +1 per accepted queue call and per
 * event pass, nothing for refused calls or idle polls. */
bool activity_counts_queue_and_events() {
    CHECK(dwc3::dev_init(env()));
    const auto hw = dwc3::dev_backend();
    hw.connect(true);
    const uint64_t a0 = dwc3::dev_activity();
    CHECK(hw.activate(0x81, 2, 512));
    CHECK(hw.queue(0x81, 0x90000000ull, 100, false));
    CHECK(dwc3::dev_activity() == a0 + 1u); /* the accepted start */
    CHECK(!hw.queue(0x81, 0x90000000ull, 100, false)); /* busy: refused, no marker */
    CHECK(dwc3::dev_activity() == a0 + 1u);
    inject(ep_event(3, 1));
    (void)dwc3::dev_poll();
    CHECK(dwc3::dev_activity() == a0 + 2u); /* one pass that processed events */
    (void)dwc3::dev_poll();
    CHECK(dwc3::dev_activity() == a0 + 2u); /* an idle poll: nothing */
    return true;
}

/* the poll delay policy — fast while the activity marker is recent, the usual 1 ms otherwise. */
bool poll_delay_policy() {
    CHECK(dwc3::kActivityWindowUs == 2000u && dwc3::kFastPollUs == 100u && dwc3::kSlowPollUs == 1000u);
    CHECK(dwc3::poll_delay_us(0u) == dwc3::kFastPollUs);
    CHECK(dwc3::poll_delay_us(dwc3::kActivityWindowUs - 1u) == dwc3::kFastPollUs);
    CHECK(dwc3::poll_delay_us(dwc3::kActivityWindowUs) == dwc3::kSlowPollUs);
    CHECK(dwc3::poll_delay_us(1000000u) == dwc3::kSlowPollUs);
    /* SuperSpeed: a block takes some 10 us, so the thread stays on the processor between blocks, not longer */
    CHECK(dwc3::kSpinWindowUs == 200u && dwc3::kSpinPollUs == 5u);
    CHECK(dwc3::poll_delay_us(0u, true) == dwc3::kSpinPollUs);
    CHECK(dwc3::poll_delay_us(dwc3::kSpinWindowUs - 1u, true) == dwc3::kSpinPollUs);
    CHECK(dwc3::poll_delay_us(dwc3::kSpinWindowUs, true) == dwc3::kFastPollUs);
    CHECK(dwc3::poll_delay_us(dwc3::kActivityWindowUs, true) == dwc3::kSlowPollUs);
    return true;
}

/* One request at a time (the default): every register write and every bulk and interrupt TRB over a scripted
 * session, as one FNV-1a value taken from the driver before requests could be queued. */
bool single_request_trace_unchanged() {
    uint64_t hash = 0xcbf29ce484222325ull;
    const auto mix = [&hash](uint32_t v) {
        for (int i = 0; i < 4; ++i)
            hash = (hash ^ ((v >> (8 * i)) & 0xffu)) * 0x100000001b3ull;
    };
    const auto trbs = [&mix](uint32_t phys) {
        for (uint32_t i = 0; i < 8u; ++i) {
            uint32_t w = 0;
            std::memcpy(&w, g_dma + 4096 + 64 * phys + 4 * i, 4);
            mix(w);
        }
    };
    dwc3::Env e = env();
    e.speed = 4u;
    CHECK(dwc3::dev_init(e));
    const auto hw = dwc3::dev_backend();
    hw.connect(true);
    g_core[DSTS] = 4u;
    inject(dev_event(2));
    (void)dwc3::dev_poll();
    hw.set_address(3);
    CHECK(hw.activate(0x81, 2, 1024) && hw.activate(0x02, 2, 1024) && hw.activate(0x83, 3, 16));
    for (uint32_t round = 0; round < 3u; ++round) {
        CHECK(hw.queue(0x81, 0x90000000ull, 2048, true) && hw.queue(0x02, 0x90010000ull, 3000, false));
        CHECK(hw.queue(0x83, 0x90020000ull, 16, false) && !hw.queue(0x81, 0x90000000ull, 4, false));
        trbs(3), trbs(4), trbs(7);
        inject(ep_event(3, 1));
        inject(ep_event(4, 1));
        inject(ep_event(7, 1));
        (void)dwc3::dev_poll();
        CHECK(hw.queue(0x81, 0x90000000ull, 100, false) && hw.queue(0x02, 0x90010000ull, 1024, false));
        trbs(3), trbs(4);
        if (round == 0u) hw.abort(0x81), hw.abort(0x02);
        if (round == 1u) hw.stall(0x81, true), hw.stall(0x81, false), hw.abort(0x81), hw.abort(0x02);
        if (round == 2u) inject(dev_event(1)), (void)dwc3::dev_poll();
        inject(ep_event(3, 1));
        (void)dwc3::dev_poll();
    }
    CHECK(hw.queue(0x81, 0x90000000ull, 100, false));
    hw.deactivate(0x81);
    CHECK(hw.queue(0x02, 0x90010000ull, 1024, false));
    inject(dev_event(0));
    (void)dwc3::dev_poll();
    CHECK(hw.halt());
    for (const Write &w : g_writes)
        mix(w.core), mix(w.off), mix(w.val);
    for (const std::string &c : g_calls)
        for (const char ch : c)
            mix(static_cast<uint8_t>(ch));
    if (hash != kSingleRequestTrace) std::fprintf(stderr, "trace 0x%llx\n", static_cast<unsigned long long>(hash));
    CHECK(hash == kSingleRequestTrace);
    return true;
}

/* ---- bulk IN transmit FIFO ---- */

constexpr uint32_t GHWPARAMS0 = 0xc140, GHWPARAMS1 = 0xc144, GHWPARAMS3 = 0xc14c, GHWPARAMS6 = 0xc158,
                   GHWPARAMS7 = 0xc15c, GTXFIFOSIZ = 0xc300;
/* The depths the Q8B's firmware leaves: 16 FIFOs that fill all 3462 words of 8 bytes. */
constexpr uint32_t kFactory[16] = {67,  781, 131, 781, 131, 261, 131, 131,
                                   131, 131, 131, 131, 131, 131, 131, 131};

void board_fifos(uint32_t ram = 3462u, uint32_t base = 0u) {
    g_core[GHWPARAMS0] = 64u << 8;
    g_core[GHWPARAMS3] = 16u << 18;
    g_core[base ? GHWPARAMS6 : GHWPARAMS7] = base ? ram << 16 : ram;
    g_core[GHWPARAMS1] = base ? 1u << 23 : 0u;
    uint32_t at = base;
    for (uint32_t n = 0; n < 16u; ++n) {
        g_core[GTXFIFOSIZ + 4u * n] = at << 16 | kFactory[n];
        at += kFactory[n];
    }
}
uint32_t fifo_depth(uint32_t n) {
    return g_core[GTXFIFOSIZ + 4u * n] & 0x7fffu;
}
uint32_t fifo_start(uint32_t n) {
    return g_core[GTXFIFOSIZ + 4u * n] >> 16;
}
/* Every FIFO inside the RAM, none over another. */
bool fifos_valid(uint32_t ram = 3462u) {
    for (uint32_t n = 0; n < 16u; ++n) {
        if (fifo_start(n) + fifo_depth(n) > ram) return false;
        for (uint32_t m = n + 1u; m < 16u; ++m)
            if (fifo_depth(n) && fifo_depth(m) && fifo_start(n) < fifo_start(m) + fifo_depth(m) &&
                fifo_start(m) < fifo_start(n) + fifo_depth(n))
                return false;
    }
    return true;
}
int fifo_writes(int from) {
    int n = 0;
    for (size_t i = static_cast<size_t>(from); i < g_writes.size(); ++i)
        n += g_writes[i].core && g_writes[i].off >= GTXFIFOSIZ && g_writes[i].off < GTXFIFOSIZ + 64u;
    return n;
}
void connect_at(uint32_t speed) {
    g_core[DSTS] = speed;
    inject(dev_event(1)); /* bus reset, then connect done */
    inject(dev_event(2));
    (void)dwc3::dev_poll();
}
bool fifo_start_up(uint32_t speed, uint32_t ram = 3462u, uint32_t base = 0u) {
    board_fifos(ram, base);
    dwc3::Env e = env();
    e.speed = 4u;
    if (!dwc3::dev_init(e)) return false;
    dwc3::dev_backend().connect(true);
    connect_at(speed);
    return true;
}

bool fifo_plan_of_the_board() {
    dwc3::FifoPlan p{};
    CHECK(dwc3::plan_tx_fifos(67u, 3462u, 8u, 16u, p));
    CHECK(p.packets == 16u && p.bulk_depth == 2081u && p.bulk_start == 3462u - 2081u);
    for (uint32_t n = 1; n < 16u; ++n)
        CHECK(p.depth[n] == (n <= 9u ? 131u : 19u));
    CHECK(p.start[1] == 67u && p.start[15] + p.depth[15] <= p.bulk_start);
    return true;
}

/* Any RAM size: what is planned lies inside it without overlap and every FIFO holds a 128 byte packet; where not even
 * two 1 KiB packets fit beside that, nothing is planned. */
bool fifo_plan_limits() {
    dwc3::FifoPlan p{};
    uint32_t planned = 0;
    for (uint32_t ram = 0; ram < 6000u; ++ram) {
        if (!dwc3::plan_tx_fifos(67u, ram, 8u, 16u, p)) {
            CHECK(ram < 67u + 15u * 19u + 261u);
            continue;
        }
        ++planned;
        CHECK(p.packets >= 2u && p.packets <= 16u && p.bulk_depth == p.packets * 130u + 1u);
        uint32_t at = 67u;
        for (uint32_t n = 1; n < 16u; ++n) {
            CHECK(p.start[n] == at && p.depth[n] >= 19u);
            at += p.depth[n];
        }
        CHECK(at <= p.bulk_start && p.bulk_start + p.bulk_depth == ram);
    }
    CHECK(planned != 0u);
    CHECK(dwc3::plan_tx_fifos(67u, 1000u, 8u, 16u, p) && p.packets == 4u);
    CHECK(!dwc3::plan_tx_fifos(67u, 3462u, 0u, 16u, p) && !dwc3::plan_tx_fifos(67u, 3462u, 8u, 1u, p));
    CHECK(!dwc3::plan_tx_fifos(67u, 3462u, 8u, 17u, p) && !dwc3::plan_tx_fifos(4000u, 3462u, 8u, 16u, p));
    return true;
}

/* SuperSpeed: the bulk IN endpoint gets 16 packets; the interrupt IN endpoint activated after it moves only its own
 * FIFO, and so does activating again. */
bool fifo_bulk_in_gets_16_packets() {
    CHECK(fifo_start_up(4u));
    const auto hw = dwc3::dev_backend();
    CHECK(fifos_valid() && fifo_depth(0) == 67u);
    int before = static_cast<int>(g_writes.size());
    CHECK(hw.activate(0x82, 2, 1024));
    CHECK(fifo_depth(2) == 2081u && fifos_valid() && fifo_writes(before) == 1);
    CHECK(dwc3::dev_bulk_in_fifo().num == 2u && dwc3::dev_bulk_in_fifo().packets == 16u);
    CHECK(dwc3::dev_bulk_in_fifo().depth == 2081u && dwc3::dev_bulk_in_fifo().ram == 3462u);
    before = static_cast<int>(g_writes.size());
    CHECK(hw.activate(0x81, 3, 64));
    CHECK(fifo_depth(1) == 131u && fifo_depth(2) == 2081u && fifos_valid() && fifo_writes(before) <= 1);
    CHECK(hw.queue(0x81, 0x90000000ull, 16, false));
    before = static_cast<int>(g_writes.size());
    CHECK(hw.activate(0x82, 2, 1024)); /* again, with the interrupt transfer running */
    CHECK(fifo_depth(2) == 2081u && fifos_valid() && fifo_writes(before) <= 1);
    CHECK(find(true, GTXFIFOSIZ + 4u, 0, before) < 0);
    return true;
}

/* USB 3 -> USB 2 -> USB 3, and new configurations: the layout stays valid and the bulk FIFO stays large. */
bool fifo_survives_speed_changes() {
    CHECK(fifo_start_up(4u));
    const auto hw = dwc3::dev_backend();
    for (const uint32_t speed : {4u, 0u, 5u, 0u}) {
        connect_at(speed);
        CHECK(fifos_valid());
        CHECK(hw.activate(0x82, 2, 512) && hw.activate(0x81, 3, 64));
        CHECK(fifo_depth(2) == 2081u && fifo_depth(1) == 131u && fifos_valid());
        hw.deactivate(0x82);
        hw.deactivate(0x81);
    }
    return true;
}

/* USB 2 without SuperSpeed before: the hardware's sizes stay. */
bool fifo_left_alone_at_high_speed() {
    CHECK(fifo_start_up(0u));
    const auto hw = dwc3::dev_backend();
    CHECK(hw.activate(0x82, 2, 512) && hw.activate(0x81, 3, 64));
    CHECK(fifo_writes(0) == 0 && dwc3::dev_bulk_in_fifo().packets == 1u);
    return true;
}

/* Only one bulk IN endpoint has the large area; the next takes it when the first is gone. */
bool fifo_second_bulk_in() {
    CHECK(fifo_start_up(4u));
    const auto hw = dwc3::dev_backend();
    CHECK(hw.activate(0x82, 2, 1024) && hw.activate(0x84, 2, 1024));
    CHECK(fifo_depth(2) == 2081u && fifo_depth(4) == 131u && fifos_valid());
    CHECK(dwc3::dev_bulk_in_fifo().num == 4u && dwc3::dev_bulk_in_fifo().packets == 1u);
    hw.deactivate(0x82);
    CHECK(hw.activate(0x84, 2, 1024));
    CHECK(fifo_depth(4) == 2081u && fifo_depth(2) == 131u && fifos_valid());
    return true;
}

/* A connect done while an IN transfer runs moves nothing; TXFRAMNUM (bit 15) is kept. */
bool fifo_not_moved_under_a_transfer() {
    CHECK(fifo_start_up(0u));
    const auto hw = dwc3::dev_backend();
    CHECK(hw.activate(0x83, 3, 64) && hw.queue(0x83, 0x90000000ull, 16, false));
    g_core[DSTS] = 4u;
    int before = static_cast<int>(g_writes.size());
    inject(dev_event(2));
    (void)dwc3::dev_poll();
    CHECK(fifo_writes(before) == 0);
    hw.abort(0x83);
    g_core[GTXFIFOSIZ + 8u] |= 1u << 15;
    connect_at(4u);
    CHECK(hw.activate(0x82, 2, 1024));
    CHECK(fifo_depth(2) == 2081u && (g_core[GTXFIFOSIZ + 8u] & (1u << 15)) && fifos_valid());
    return true;
}

/* Little RAM and RAM shared with the receive FIFO; an endpoint whose packet does not fit its FIFO is refused. */
bool fifo_small_and_single_port_ram() {
    CHECK(fifo_start_up(4u, 4000u, 512u));
    auto hw = dwc3::dev_backend();
    CHECK(hw.activate(0x82, 2, 1024));
    CHECK(fifo_depth(2) == 2081u && fifo_start(1) == 579u && fifos_valid(4000u));
    g_writes.clear();
    CHECK(fifo_start_up(4u, 1000u));
    hw = dwc3::dev_backend();
    g_writes.clear();
    CHECK(hw.activate(0x82, 2, 1024));
    CHECK(fifo_depth(2) == 521u && dwc3::dev_bulk_in_fifo().packets == 4u);
    CHECK(!hw.activate(0x8a, 3, 512) && hw.activate(0x8b, 3, 64));
    return true;
}

struct Case {
    const char *name;
    bool (*fn)();
};

const Case kCases[] = {
    {"init_sequence", init_sequence},
    {"soft_reset_timeout_is_bounded", soft_reset_timeout_is_bounded},
    {"full_speed_uses_mps_64", full_speed_uses_mps_64},
    {"reset_returns_ep0_to_setup", reset_returns_ep0_to_setup},
    {"disconnect_halts_the_controller", disconnect_halts_the_controller},
    {"halt_acks_events_and_latches", halt_acks_events_and_latches},
    {"halt_falls_back_to_soft_reset", halt_falls_back_to_soft_reset},
    {"disconnect_ends_transfers", disconnect_ends_transfers},
    {"silent_host_replugs", silent_host_replugs},
    {"live_host_is_left_alone", live_host_is_left_alone},
    {"half_configured_host_replugs", half_configured_host_replugs},
    {"superspeed_is_asked_for", superspeed_is_asked_for},
    {"superspeed_offers_packets", superspeed_offers_packets},
    {"first_setup_survives_the_cache", first_setup_survives_the_cache},
    {"superspeed_link_state_is_alive", superspeed_link_state_is_alive},
    {"superspeed_packet_sizes", superspeed_packet_sizes},
    {"superspeed_falls_back", superspeed_falls_back},
    {"proven_superspeed_is_tried_again", proven_superspeed_is_tried_again},
    {"control_in_transfer", control_in_transfer},
    {"control_in_zlp", control_in_zlp},
    {"activate_ends_running_transfer", activate_ends_running_transfer},
    {"bulk_in_zlp_pair", bulk_in_zlp_pair},
    {"control_out_data_stage", control_out_data_stage},
    {"trbs_do_not_share_cache_lines", trbs_do_not_share_cache_lines},
    {"resource_survives_other_commands", resource_survives_other_commands},
    {"end_transfer_is_waited_for", end_transfer_is_waited_for},
    {"activity_counts_queue_and_events", activity_counts_queue_and_events},
    {"poll_delay_policy", poll_delay_policy},
    {"fifo_plan_of_the_board", fifo_plan_of_the_board},
    {"fifo_plan_limits", fifo_plan_limits},
    {"fifo_bulk_in_gets_16_packets", fifo_bulk_in_gets_16_packets},
    {"fifo_survives_speed_changes", fifo_survives_speed_changes},
    {"fifo_left_alone_at_high_speed", fifo_left_alone_at_high_speed},
    {"fifo_second_bulk_in", fifo_second_bulk_in},
    {"fifo_not_moved_under_a_transfer", fifo_not_moved_under_a_transfer},
    {"fifo_small_and_single_port_ram", fifo_small_and_single_port_ram},
    {"single_request_trace_unchanged", single_request_trace_unchanged},
};

} // namespace

/* usbdev_q8b's side, recorded. */
namespace malum::usbdev_q8b {
void on_cable(bool attached) noexcept {
    g_calls.push_back(attached ? "cable 1" : "cable 0");
}
void on_reset() noexcept {
    g_calls.push_back("reset");
}
void on_connect_done(uint32_t speed) noexcept {
    g_calls.push_back("connect_done " + std::to_string(speed));
}
void on_setup(const uint8_t setup[8]) noexcept {
    char b[32];
    std::snprintf(b, sizeof(b), "setup %02x %02x", setup[0], setup[1]);
    g_calls.push_back(b);
}
void on_complete(uint8_t addr, uint32_t actual, bool ok, uint32_t ticket) noexcept {
    g_last_ticket = ticket;
    g_calls.push_back("complete " + std::to_string(addr) + " " + std::to_string(actual) +
                      (ok ? " ok" : " err"));
}
} // namespace malum::usbdev_q8b

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    for (const Case &c : kCases)
        if (std::strcmp(c.name, argv[1]) == 0) return c.fn() ? 0 : 1;
    std::fprintf(stderr, "unknown case %s\n", argv[1]);
    return 2;
}
