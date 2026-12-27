/* DWC3 device mode for the Q8B USB gadget: the UsbHw backend under usbdev_q8b. Register and field facts follow
 * Linux drivers/usb/dwc3/core.h and gadget.h (facts only, no code taken); the control-transfer phases follow
 * the databook as Linux documents it: the data stage starts when the function queues it, the status stage
 * only after the controller reported XferNotReady(Status).
 *
 * DMA area layout: event buffer (4 KiB), two TRBs per physical endpoint, the 8-byte setup packet.
 *
 * With Env::queue > 1 a bulk endpoint keeps one transfer running over its own ring in Env::ring: the first request
 * starts it, later ones are added with UpdateTransfer, and it only ends with EndTransfer. No TRB has LST. A request
 * is done when the controller has cleared HWO in its TRBs; events only say when to look. */

#include "dwc3_dev.hpp"
#include "dwc3_fifo.hpp"
#include "dwc3_proto.hpp"

namespace malum::dwc3 {

namespace {

using usbdev_q8b::UsbHw;

constexpr uint32_t GCTL = 0xc110u, GUSB2PHYCFG = 0xc200u, GUSB3PIPECTL = 0xc2c0u, GRXTHRCFG = 0xc10cu,
                   GHWPARAMS0 = 0xc140u, GHWPARAMS1 = 0xc144u, GHWPARAMS3 = 0xc14cu, GHWPARAMS6 = 0xc158u,
                   GTXFIFOSIZ0 = 0xc300u, GHWPARAMS7 = 0xc15cu, GEVNTADRLO = 0xc400u, GEVNTADRHI = 0xc404u,
                   GEVNTSIZ = 0xc408u, GEVNTCOUNT = 0xc40cu, DCFG = 0xc700u, DCTL = 0xc704u, DEVTEN = 0xc708u,
                   DSTS = 0xc70cu, DALEPENA = 0xc720u;
constexpr uint32_t kTxFifoDepthMask = 0x7fffu; /* DWC_usb31: bit 15 is TXFRAMNUM, kept */
constexpr uint32_t kGctlPrtcapMask = 3u << 12, kGctlPrtcapDevice = 2u << 12;
constexpr uint32_t kDctlRunStop = 1u << 31, kDctlCsftrst = 1u << 30;
constexpr uint32_t kDcfgSpeedMask = 7u, kDcfgDevaddrMask = 0x7fu << 3;
constexpr uint32_t kDcfgNumpShift = 17u, kDcfgNumpMask = 0x1fu << kDcfgNumpShift;
constexpr uint32_t kGrxPktCntSel = 1u << 26; /* DWC_usb31 */
constexpr uint32_t kDstsHalted = 1u << 22;
constexpr uint32_t kDevtenDisconnect = 1u << 0, kDevtenReset = 1u << 1, kDevtenConnectDone = 1u << 2,
                   kDevtenLinkState = 1u << 3;
constexpr uint32_t kPipeSusphy = 1u << 17, kPipeUxExitPx = 1u << 27;
constexpr uint32_t kCmdAct = 1u << 10;
/* Qualcomm qscratch (Linux dwc3-qcom.c): VBUS valid and session valid forced, SuperSpeed lane power present. */
constexpr uint32_t QS_HS_PHY_CTRL = 0x10u, QS_SS_PHY_CTRL = 0x30u;
constexpr uint32_t kQsUtmiVbusValid = 1u << 20, kQsSwSessvldSel = 1u << 28, kQsLane0PwrPresent = 1u << 24;

constexpr uint32_t kEventBytes = 4096u;
/* 64 bytes (one cache line) per physical endpoint: the controller is not coherent, so two endpoints' TRBs must
 * never share a line that one side's clean could write back over the other's completion. */
constexpr uint32_t kTrbStride = 64u, kTrbOffset = 4096u, kSetupOffset = kTrbOffset + 32u * kTrbStride;
constexpr uint32_t kEndTransferWaitUs = 100u; /* databook, as Linux documents it: EndTransfer without IOC */
constexpr uint32_t kPollStepUs = 100u, kPollSteps = 1000u; /* 100 ms */
constexpr uint32_t kCmdSteps = 1000u;                      /* 1 ms at 1 us */
constexpr uint32_t kChunk = 32u;                           /* events handled per locked pass */
constexpr uint8_t kRingData = kRingTrbs - 1u;              /* the last TRB of a ring is the Link TRB */
static_assert(2u * kMaxQueue < kRingData, "a full queue must leave a TRB the controller stops at");

enum class Ep0 : uint8_t { Idle, Setup, Data, StatusWait, Status };

struct EpState {
    bool active, busy;
    uint8_t type, resource;
    uint16_t mps;
    uint32_t req_len, trb_len;
    uint32_t starts; /* accepted queue calls: the completion ticket (usb_hw.hpp on_complete) */
    bool queued;     /* a ring endpoint */
};

/* The requests in a ring endpoint's ring, oldest first. */
struct Ring {
    uint32_t len[kMaxQueue];
    uint8_t zlp;            /* bit per len[] slot: the request has a second, zero-length TRB */
    uint8_t first, count;   /* oldest slot in len[], requests in flight */
    uint8_t deq, enq;       /* TRB index of the oldest request, and of the next one */
    bool broken;            /* the transfer was ended under them: dev_poll reports them */
};

struct Action {
    enum Kind : uint8_t { Cable, Reset, ConnectDone, Setup, Complete } kind;
    uint8_t addr;
    bool ok;
    uint32_t value, ticket;
    uint8_t setup[8];
};

Env g_env{};
bool g_ready = false, g_cable_pending = false;
bool g_stopped = false; /* hw_halt ran: the gadget never goes back on the bus */
EpState g_ep[32]{};
Ring g_ring[32]{};
uint32_t g_evt_pos = 0, g_dsts_speed = 0;
uint32_t g_ticks = 0, g_frame = 0, g_quiet = 0, g_replugs = 0, g_off_bus = 0; /* host watch, in dev_poll calls */
bool g_ss = false, g_ss_proven = false; /* ask for Env::speed now; SuperSpeed has carried the network */
uint32_t g_ss_fails = 0;
uint64_t g_activity = 0; /* +1 per accepted queue call and per event pass, under the lock */
RingCounts g_in_ring{};
BulkInFifo g_bulk_fifo{};
bool g_fifo_laid = false; /* the FIFOs carry our layout, so it is kept up at every speed */
Ep0 g_ep0 = Ep0::Idle;
Ep0Plan g_plan{};
bool g_status_ready = false, g_status_req = false;
uint8_t g_status_addr = 0;

uint32_t rd(uint32_t off) noexcept {
    return g_env.core.rd(off);
}
void wr(uint32_t off, uint32_t v) noexcept {
    g_env.core.wr(off, v);
}
uint8_t phys_of(uint8_t addr) noexcept {
    return phys_ep(addr & 0x0fu, (addr & 0x80u) != 0);
}
uint8_t addr_of(uint8_t phys) noexcept {
    return static_cast<uint8_t>((phys >> 1) | ((phys & 1u) << 7));
}
Trb *trbs(uint8_t phys) noexcept {
    return reinterpret_cast<Trb *>(g_env.dma.va + kTrbOffset + kTrbStride * phys);
}
uint64_t trb_pa(uint8_t phys) noexcept {
    return g_env.dma.pa + kTrbOffset + kTrbStride * phys;
}
uint16_t ep0_mps() noexcept {
    return g_dsts_speed >= 4u ? 512u : 64u;
}
uint32_t round_up(uint32_t len, uint16_t mps) noexcept {
    return mps ? (len + mps - 1u) / mps * mps : len;
}

/* The ring memory is uncached: these order the TRB words for the controller. */
void trb_write_barrier() noexcept {
#if defined(__aarch64__)
    __asm__ volatile("dmb oshst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}
void trb_read_barrier() noexcept {
#if defined(__aarch64__)
    __asm__ volatile("dmb oshld" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}
volatile Trb *ring_trb(uint8_t phys, uint8_t i) noexcept {
    return reinterpret_cast<volatile Trb *>(g_env.ring.va + kRingStride * phys) + i;
}
uint64_t ring_pa(uint8_t phys, uint8_t i = 0u) noexcept {
    return g_env.ring.pa + kRingStride * phys + 16u * i;
}
uint8_t ring_next(uint8_t i) noexcept {
    return static_cast<uint8_t>((i + 1u) % kRingData);
}
/* The control word last: the controller takes the TRB once it sees HWO. */
void put_trb(uint8_t phys, uint8_t i, const Trb &t) noexcept {
    volatile Trb *p = ring_trb(phys, i);
    p->bpl = t.bpl;
    p->bph = t.bph;
    p->size = t.size;
    trb_write_barrier();
    p->ctrl = t.ctrl;
}
/* Only while the endpoint has no transfer: nothing of the ring is the controller's then. */
void ring_reset(uint8_t phys) noexcept {
    for (uint8_t i = 0; i < kRingData; ++i)
        put_trb(phys, i, Trb{});
    put_trb(phys, kRingData, make_link_trb(ring_pa(phys)));
    g_ring[phys] = Ring{};
}

/* Polls until (reg & mask) == want, at most kPollSteps * kPollStepUs. */
bool poll(uint32_t off, uint32_t mask, uint32_t want) noexcept {
    for (uint32_t i = 0; i < kPollSteps; ++i) {
        if ((rd(off) & mask) == want) return true;
        g_env.delay_us(kPollStepUs);
    }
    return (rd(off) & mask) == want;
}

/* DEPCMDPAR2/1/0 then DEPCMD; true when CMDACT cleared with status 0. */
bool dep_cmd(uint8_t phys, const DepCmd &c) noexcept {
    const uint32_t base = 0xc800u + 0x10u * phys;
    wr(base + 0x0u, c.par2);
    wr(base + 0x4u, c.par1);
    wr(base + 0x8u, c.par0);
    wr(base + 0xcu, c.cmd);
    for (uint32_t i = 0; i < kCmdSteps; ++i) {
        const uint32_t v = rd(base + 0xcu);
        if (!(v & kCmdAct)) {
            if ((c.cmd & 0xfu) == 6u)
                g_ep[phys].resource = static_cast<uint8_t>((v >> 16) & 0x7fu); /* StartTransfer */
            return ((v >> 12) & 0xfu) == 0u;
        }
        g_env.delay_us(1u);
    }
    return false;
}

bool start_trbs(uint8_t phys, uint32_t count) noexcept {
    g_env.sync(trbs(phys), 16u * count);
    g_ep[phys].busy = dep_cmd(phys, start_transfer(trb_pa(phys)));
    return g_ep[phys].busy;
}

void stop_transfer(uint8_t phys) noexcept {
    if (!g_ep[phys].busy) return;
    DepCmd c = end_transfer(g_ep[phys].resource, true);
    c.cmd &= ~(1u << 8); /* no CMDIOC: wait the fixed time instead of the CmdComplete event */
    (void)dep_cmd(phys, c);
    g_env.delay_us(kEndTransferWaitUs); /* before the next StartTransfer on this endpoint */
    g_ep[phys].busy = false;
}

/* Ends the transfer and forgets the requests in the ring: the caller hands them back. */
void end_transfer_on(uint8_t phys) noexcept {
    stop_transfer(phys);
    g_ring[phys].count = 0u;
    g_ring[phys].broken = false;
}

/* One request into the ring of a bulk endpoint: StartTransfer if none is running, else UpdateTransfer. */
bool queue_ring(uint8_t phys, uint64_t dma, uint32_t len, bool zlp) noexcept {
    EpState &e = g_ep[phys];
    Ring &r = g_ring[phys];
    if (r.broken || r.count >= g_env.queue) return false;
    const bool in = (phys & 1u) != 0u, extra = in && zlp;
    if (!e.busy) ring_reset(phys);
    const uint8_t at = r.enq;
    /* The zero-length TRB first: the controller waits at the data TRB, so the pair appears at once. */
    if (extra) put_trb(phys, ring_next(at), make_bulk_trb(dma, 0u, false, false));
    put_trb(phys, at, make_bulk_trb(dma, in ? len : round_up(len, e.mps), extra, !in));
    if (!e.busy) {
        e.busy = dep_cmd(phys, start_transfer(ring_pa(phys, at)));
        if (!e.busy) return false;
    } else if (!dep_cmd(phys, update_transfer(e.resource))) {
        stop_transfer(phys);
        r.broken = r.count != 0u;
        return false;
    }
    const uint8_t slot = static_cast<uint8_t>((r.first + r.count) % kMaxQueue);
    r.len[slot] = len;
    r.zlp = static_cast<uint8_t>(extra ? r.zlp | 1u << slot : r.zlp & ~(1u << slot));
    ++r.count;
    r.enq = extra ? ring_next(ring_next(at)) : ring_next(at);
    ++e.starts;
    __atomic_add_fetch(&g_activity, 1u, __ATOMIC_RELAXED); /* an accepted start */
    return true;
}

/* The next setup packet: an 8-byte ControlSetup TRB on physical endpoint 0. */
void arm_setup() noexcept {
    if (g_ep0 == Ep0::Setup && g_ep[0].busy) { /* already waiting for a setup packet: keep that TRB */
        g_status_ready = g_status_req = false;
        return;
    }
    end_transfer_on(0);
    end_transfer_on(1);
    trbs(0)[0] = make_trb(g_env.dma.pa + kSetupOffset, 8u, TrbType::ControlSetup, true, true, false);
    g_ep[0].req_len = g_ep[0].trb_len = 8u;
    g_ep0 = start_trbs(0, 1) ? Ep0::Setup : Ep0::Idle;
    g_status_ready = g_status_req = false;
}

void start_status() noexcept {
    const uint8_t phys = g_plan.status_in ? 1u : 0u;
    trbs(phys)[0] = make_trb(g_env.dma.pa + kSetupOffset, 0u, g_plan.status_type, true, true, false);
    g_ep[phys].req_len = g_ep[phys].trb_len = 0u;
    if (start_trbs(phys, 1)) g_ep0 = Ep0::Status;
}

void end_all(bool include_ep0) noexcept {
    for (uint8_t phys = include_ep0 ? 0u : 2u; phys < 32u; ++phys)
        end_transfer_on(phys);
}

uint32_t usb_speed() noexcept {
    switch (g_dsts_speed) {
    case 1u:
        return 1u; /* full */
    case 4u:
    case 5u:
        return 3u; /* SuperSpeed (Plus) */
    default:
        return 2u; /* high */
    }
}

/* ---- UsbHw ---- */

struct Locked {
    Locked() noexcept { g_env.lock(); }
    ~Locked() { g_env.unlock(); }
};

/* ---- transmit FIFOs (dwc3_fifo.hpp); the caller holds the lock ---- */

struct FifoRam {
    uint32_t base, words, width, count;
};
FifoRam fifo_ram() noexcept {
    const uint32_t first = rd(GTXFIFOSIZ0);
    const bool single_port = (rd(GHWPARAMS1) >> 23 & 1u) != 0u;
    return FifoRam{(first >> 16) + (first & kTxFifoDepthMask),
                   single_port ? rd(GHWPARAMS6) >> 16 : rd(GHWPARAMS7) & 0xffffu,
                   ((rd(GHWPARAMS0) >> 8) & 0xffu) / 8u, (rd(GHWPARAMS3) >> 18) & 0x1fu};
}

void set_fifo(uint32_t n, uint32_t start, uint32_t depth) noexcept {
    const uint32_t old = rd(GTXFIFOSIZ0 + 4u * n),
                   want = start << 16 | (old & 0xffffu & ~kTxFifoDepthMask) | depth;
    if (old != want) wr(GTXFIFOSIZ0 + 4u * n, want);
}

/* At connect done, before the host configures: every FIFO but 0 to its small place. Not under a running transfer. */
void lay_out_fifos() noexcept {
    const FifoRam ram = fifo_ram();
    FifoPlan plan;
    if (!plan_tx_fifos(ram.base, ram.words, ram.width, ram.count, plan))
        return; /* the log shows what is left */
    for (uint32_t phys = 3u; phys < 32u; phys += 2u)
        if (g_ep[phys].busy) return;
    for (uint32_t n = 1u; n < ram.count; ++n)
        set_fifo(n, plan.start[n], plan.depth[n]);
    g_fifo_laid = true;
}

/* IN endpoint num opens: the large area if it is a bulk endpoint and no other open one has it, else its small place.
 * Only FIFOs without a transfer are written. False: the FIFO cannot hold one packet of mps. */
bool place_fifo(uint8_t num, uint8_t type, uint16_t mps) noexcept {
    const FifoRam ram = fifo_ram();
    FifoPlan plan;
    if (g_fifo_laid && plan_tx_fifos(ram.base, ram.words, ram.width, ram.count, plan) && num < ram.count) {
        bool large = type == 2u;
        for (uint32_t n = 1u; n < ram.count; ++n) {
            if (n == num || (rd(GTXFIFOSIZ0 + 4u * n) >> 16) != plan.bulk_start) continue;
            const EpState &other = g_ep[2u * n + 1u];
            if (other.busy || (other.active && other.type == 2u))
                large = false;
            else
                set_fifo(n, plan.start[n], plan.depth[n]);
        }
        set_fifo(num, large ? plan.bulk_start : plan.start[num], large ? plan.bulk_depth : plan.depth[num]);
    }
    if (ram.width == 0u || num >= ram.count) return true; /* nothing known about this FIFO */
    const uint32_t depth = rd(GTXFIFOSIZ0 + 4u * num) & kTxFifoDepthMask;
    if (type == 2u) {
        const uint32_t packet = tx_fifo_words(1024u, 1u, ram.width) - 1u;
        g_bulk_fifo = BulkInFifo{static_cast<uint16_t>(depth), static_cast<uint16_t>(ram.words), num,
                                 static_cast<uint8_t>((depth - 1u) / packet), g_bulk_fifo.opens};
        __atomic_store_n(&g_bulk_fifo.opens, static_cast<uint8_t>(g_bulk_fifo.opens + 1u), __ATOMIC_RELEASE);
    }
    return !g_fifo_laid || depth >= tx_fifo_words(mps, 1u, ram.width);
}

bool hw_activate(uint8_t addr, uint8_t type, uint16_t mps) noexcept {
    Locked l;
    const uint8_t phys = phys_of(addr), num = addr & 0x0fu;
    if (num == 0u) return true;
    if (type == 2u) mps = g_dsts_speed == 1u ? 64u : g_dsts_speed >= 4u ? 1024u : 512u;
    if (type == 3u && g_dsts_speed == 1u && mps > 64u) mps = 64u;
    /* packets per burst less one: IOUSBDeviceFamily announces 15 (bMaxBurst) for the bulk endpoints */
    const uint8_t burst = type == 2u && g_dsts_speed >= 4u ? 15u : 0u;
    const bool in = (addr & 0x80u) != 0;
    const bool queued = g_env.queue > 1u && type == 2u;
    end_transfer_on(phys); /* M5: reconfigured while a transfer runs */
    if (in && !place_fifo(num, type, mps)) return false;
    if (!dep_cmd(phys, depcfg(phys, type, mps, in ? num : 0u, burst, false, queued)) ||
        !dep_cmd(phys, depxfercfg()))
        return false;
    wr(DALEPENA, rd(DALEPENA) | (1u << phys));
    g_ep[phys] = EpState{true, false, type, g_ep[phys].resource, mps, 0u, 0u, g_ep[phys].starts, queued};
    return true;
}

void hw_abort(uint8_t addr) noexcept {
    Locked l;
    if ((addr & 0x0fu) == 0u)
        arm_setup();
    else
        end_transfer_on(phys_of(addr));
}

void hw_deactivate(uint8_t addr) noexcept {
    hw_abort(addr);
    Locked l;
    const uint8_t phys = phys_of(addr);
    if (phys < 2u) return;
    wr(DALEPENA, rd(DALEPENA) & ~(1u << phys));
    g_ep[phys].active = false;
}

bool queue_ep0(uint8_t addr, uint64_t dma, uint32_t len, bool zlp) noexcept {
    const bool in = (addr & 0x80u) != 0;
    if (g_ep0 == Ep0::Data && in == g_plan.data_in) {
        const uint8_t phys = in ? 1u : 0u;
        const bool extra = in && zlp; /* IN data short of wLength in whole packets ends with a zero-length one */
        const uint32_t trb_len = in ? len : round_up(len, ep0_mps());
        trbs(phys)[0] = make_trb(dma, trb_len, TrbType::ControlData, !extra, !extra, extra);
        if (extra) trbs(phys)[1] = make_trb(dma, 0u, TrbType::ControlData, true, true, false);
        g_ep[phys].req_len = len;
        g_ep[phys].trb_len = trb_len;
        if (!start_trbs(phys, extra ? 2u : 1u)) return false;
        ++g_ep[phys].starts;
        return true;
    }
    if (g_ep0 == Ep0::StatusWait && len == 0u && in == g_plan.status_in) {
        g_status_req = true;
        g_status_addr = addr;
        ++g_ep[phys_of(addr)].starts;
        if (g_status_ready) start_status();
        return true;
    }
    return false;
}

bool hw_queue(uint8_t addr, uint64_t dma, uint32_t len, bool zlp) noexcept {
    Locked l;
    if ((addr & 0x0fu) == 0u) {
        const bool ok = queue_ep0(addr, dma, len, zlp);
        if (ok) __atomic_add_fetch(&g_activity, 1u, __ATOMIC_RELAXED); /* an accepted start */
        return ok;
    }
    const uint8_t phys = phys_of(addr);
    EpState &e = g_ep[phys];
    if (e.active && e.queued) return queue_ring(phys, dma, len, zlp);
    if (!e.active || e.busy) return false;
    const bool in = (addr & 0x80u) != 0, extra = in && zlp;
    e.req_len = len;
    e.trb_len = in ? len : round_up(len, e.mps); /* an OUT TRB takes whole packets */
    trbs(phys)[0] = make_trb(dma, e.trb_len, TrbType::Normal, !extra, !extra, extra);
    if (extra) trbs(phys)[1] = make_trb(dma, 0u, TrbType::Normal, true, true, false);
    if (!start_trbs(phys, extra ? 2u : 1u)) return false;
    ++e.starts;
    __atomic_add_fetch(&g_activity, 1u, __ATOMIC_RELAXED); /* an accepted start */
    return true;
}

void hw_stall(uint8_t addr, bool on) noexcept {
    Locked l;
    if ((addr & 0x0fu) == 0u) {
        if (on) {
            (void)dep_cmd(0, set_stall()); /* a control endpoint clears its own stall at the next setup */
            g_ep[0].busy = g_ep[1].busy = false;
            arm_setup();
        }
        return;
    }
    if (on && g_ep[phys_of(addr)].queued) end_transfer_on(phys_of(addr));
    (void)dep_cmd(phys_of(addr), on ? set_stall() : clear_stall());
}

void hw_set_address(uint8_t addr) noexcept {
    Locked l;
    wr(DCFG, (rd(DCFG) & ~kDcfgDevaddrMask) | (static_cast<uint32_t>(addr & 0x7fu) << 3));
}

void hw_connect(bool on) noexcept {
    Locked l;
    if (on && g_stopped) return; /* tested under the same lock hw_halt sets it under: no racing reconnect */
    const uint32_t dctl = rd(DCTL) & ~kDctlCsftrst;
    wr(DCTL, on ? (dctl | kDctlRunStop) : (dctl & ~kDctlRunStop));
    if (!on) (void)poll(DSTS, kDstsHalted, kDstsHalted);
}

void hw_ep0_idle() noexcept {
    Locked l;
    if (g_ep0 == Ep0::Idle) arm_setup();
}

void hw_ready() noexcept {
    Locked l;
    g_cable_pending = true; /* VBUS is forced valid: the cable is reported from the poll thread */
}

/* ---- events ---- */

void push(Action *out, uint32_t &n, Action a) noexcept {
    if (n < 2u * kChunk) out[n++] = a;
}

void device_event(const Event &e, Action *out, uint32_t &n) noexcept {
    switch (e.type) {
    case kDevEvtDisconnect:
        end_all(false);
        wr(DCFG, rd(DCFG) & ~kDcfgDevaddrMask);
        arm_setup();
        push(out, n, Action{Action::Cable, 0, false, 0, 0, {}});
        push(out, n, Action{Action::Cable, 0, true, 1, 0, {}}); /* ready for the next host */
        break;
    case kDevEvtReset:
        end_all(false);
        wr(DCFG, rd(DCFG) & ~kDcfgDevaddrMask);
        arm_setup();
        push(out, n, Action{Action::Reset, 0, true, 0, 0, {}});
        break;
    case kDevEvtConnectDone:
        g_dsts_speed = rd(DSTS) & 7u;
        if (g_dsts_speed >= 4u || g_fifo_laid) lay_out_fifos();
        (void)dep_cmd(0, depcfg(0, 0, ep0_mps(), 0, 0, true));
        (void)dep_cmd(1, depcfg(1, 0, ep0_mps(), 0, 0, true));
        push(out, n, Action{Action::ConnectDone, 0, true, usb_speed(), 0, {}});
        break;
    default: /* link state changes need no action at high speed */
        break;
    }
}

/* Packets of 1 KiB the receive RAM holds beside a setup packet and the clock crossing (Linux
 * dwc3_gadget_setup_nump), at least one: SuperSpeed acknowledges carry it, and 0 tells the host to send nothing. */
uint32_t rx_packets() noexcept {
    const uint32_t bytes = (rd(GHWPARAMS7) >> 16) * ((rd(GHWPARAMS0) >> 8) & 0xffu) / 8u;
    const uint32_t n = bytes > 40u ? (bytes - 40u) / 1024u : 0u;
    return n == 0u ? 1u : n < 16u ? n : 16u;
}

/* From soft reset to an armed endpoint 0, off the bus. The caller holds the lock. */
bool core_start() noexcept {
    for (EpState &e : g_ep) {
        const uint32_t starts = e.starts; /* the completion ticket goes on: the family's queues count along */
        e = EpState{};
        e.starts = starts;
    }
    for (Ring &r : g_ring)
        r = Ring{};
    wr(DCTL, (rd(DCTL) & ~kDctlRunStop) | kDctlCsftrst);
    if (!poll(DCTL, kDctlCsftrst, 0u)) return false;
    wr(GCTL, (rd(GCTL) & ~kGctlPrtcapMask) | kGctlPrtcapDevice);
    g_env.qscratch.wr(QS_HS_PHY_CTRL, g_env.qscratch.rd(QS_HS_PHY_CTRL) | kQsUtmiVbusValid | kQsSwSessvldSel);
    g_env.qscratch.wr(QS_SS_PHY_CTRL, g_env.qscratch.rd(QS_SS_PHY_CTRL) | kQsLane0PwrPresent);
    /* The PHY's clock stays on (SUSPHY, ENBLSLPM clear): the firmware leaves these differently from start to start. */
    wr(GUSB2PHYCFG, rd(GUSB2PHYCFG) & ~(1u << 6 | 1u << 8));
    uint32_t dcfg = rd(DCFG) & ~(kDcfgSpeedMask | kDcfgDevaddrMask); /* high speed (0), address 0 */
    if (g_ss) {
        wr(GUSB3PIPECTL, rd(GUSB3PIPECTL) & ~(kPipeSusphy | kPipeUxExitPx)); /* the SuperSpeed PHY stays awake */
        wr(GRXTHRCFG, rd(GRXTHRCFG) & ~kGrxPktCntSel);
        dcfg = (dcfg & ~kDcfgNumpMask) | g_env.speed | rx_packets() << kDcfgNumpShift;
    }
    wr(DCFG, dcfg);
    for (uint32_t i = 0; i < kEventBytes; ++i)
        g_env.dma.va[i] = 0u;
    g_env.sync(g_env.dma.va, kSetupOffset + 64u); /* the setup buffer too: a dirty line would overwrite the first packet */
    wr(GEVNTADRLO, static_cast<uint32_t>(g_env.dma.pa));
    wr(GEVNTADRHI, static_cast<uint32_t>(g_env.dma.pa >> 32));
    wr(GEVNTSIZ, kEventBytes); /* interrupt mask clear; the events are polled */
    wr(GEVNTCOUNT, rd(GEVNTCOUNT) & 0xfffcu);
    g_evt_pos = 0u;
    wr(DEVTEN, kDevtenDisconnect | kDevtenReset | kDevtenConnectDone | kDevtenLinkState);
    g_dsts_speed = 0u;
    if (!dep_cmd(0, depstartcfg()) || !dep_cmd(0, depcfg(0, 0, 64, 0, 0, false)) ||
        !dep_cmd(1, depcfg(1, 0, 64, 0, 0, false)) || !dep_cmd(0, depxfercfg()) || !dep_cmd(1, depxfercfg()))
        return false;
    wr(DALEPENA, rd(DALEPENA) | 3u);
    g_ep[0].active = g_ep[1].active = true;
    arm_setup();
    g_ready = g_ep0 == Ep0::Setup;
    return g_ready;
}

/* The host watch (dwc3_dev.hpp dev_poll). True: went off the bus. `back`: time to return. */
bool host_watch(Action *out, uint32_t &n, bool &back) noexcept {
    constexpr uint32_t kEvery = 64u;
    if (g_off_bus) {
        if (--g_off_bus) return false;
        back = core_start(); /* a new start of the controller: replugging the cable alone did not bring it back */
        if (!back) { /* tried again at the next interval */
            g_ready = true;
            g_off_bus = kQuietMs;
        }
        if (back) push(out, n, Action{Action::Cable, 0, true, 1, 0, {}});
        return false;
    }
    if (++g_ticks % kEvery) return false;
    if (!(rd(DCTL) & kDctlRunStop)) {
        g_quiet = 0;
        return false;
    }
    const uint32_t dsts = rd(DSTS), frame = (dsts >> 3) & 0x3fffu;
    bool bulk = false; /* the network is open: the host set the interface with the data endpoints */
    for (const EpState &e : g_ep)
        bulk |= e.active && e.type == 2u;
    /* DSTS counts frames below SuperSpeed only; there a link in U0 to U2 is the sign of life. */
    const bool moving = g_dsts_speed >= 4u ? ((dsts >> 18) & 0xfu) < 3u : frame != g_frame;
    const bool alive = bulk && moving && (rd(DCFG) & kDcfgDevaddrMask);
    g_frame = frame;
    if (alive) {
        g_quiet = g_replugs = g_ss_fails = 0;
        g_ss_proven |= g_dsts_speed >= 4u;
        return false;
    }
    g_quiet += kEvery;
    if (g_quiet < (g_replugs < kQuickReplugs ? kQuietMs : kSlowQuietMs)) return false;
    g_quiet = 0;
    ++g_replugs;
    if (g_ss_proven)
        g_ss = g_replugs % 2u != 0u;
    else if (g_ss && ++g_ss_fails >= kSsTries)
        g_ss = false;
    end_all(false);
    wr(DCFG, rd(DCFG) & ~kDcfgDevaddrMask);
    wr(DCTL, rd(DCTL) & ~(kDctlRunStop | kDctlCsftrst));
    push(out, n, Action{Action::Cable, 0, false, 0, 0, {}});
    g_off_bus = kOffBusMs;
    return true;
}

void ep0_event(const Event &e, Action *out, uint32_t &n) noexcept {
    if (e.type == kEpEvtXferNotReady) {
        if ((e.status & 3u) == 2u) { /* Status phase */
            g_status_ready = true;
            if (g_ep0 == Ep0::StatusWait && g_status_req) start_status();
        }
        return;
    }
    if (e.type != kEpEvtXferComplete) return;
    EpState &ep = g_ep[e.ep];
    ep.busy = false;
    const bool ok = (e.status & 1u) == 0u;
    if (g_ep0 == Ep0::Setup && e.ep == 0u) {
        g_env.sync(g_env.dma.va + kSetupOffset, 8u);
        Action a{Action::Setup, 0, ok, 0, 0, {}};
        for (int i = 0; i < 8; ++i)
            a.setup[i] = g_env.dma.va[kSetupOffset + i];
        g_plan = ep0_plan(a.setup);
        g_ep0 = g_plan.has_data ? Ep0::Data : Ep0::StatusWait;
        push(out, n, a);
    } else if (g_ep0 == Ep0::Data) {
        g_env.sync(trbs(e.ep), 16u);
        const uint32_t moved = ep.trb_len - trb_remaining(trbs(e.ep)[0]);
        g_ep0 = Ep0::StatusWait;
        push(
            out, n,
            Action{
                Action::Complete, addr_of(e.ep), ok, moved < ep.req_len ? moved : ep.req_len, ep.starts, {}});
    } else if (g_ep0 == Ep0::Status) {
        g_ep0 = Ep0::Idle;
        push(out, n, Action{Action::Complete, g_status_addr, ok, 0, g_ep[phys_of(g_status_addr)].starts, {}});
    }
}

/* Reports the oldest request as moved (from its TRB) or failed, and takes it out of the ring. */
void ring_pop(uint8_t phys, bool done, bool ok, Action *out, uint32_t &n) noexcept {
    EpState &ep = g_ep[phys];
    Ring &r = g_ring[phys];
    const bool zlp = (r.zlp >> r.first & 1u) != 0u;
    const uint32_t len = r.len[r.first];
    const uint32_t trb_len = (phys & 1u) ? len : round_up(len, ep.mps);
    const uint32_t moved = done ? trb_len - (ring_trb(phys, r.deq)->size & 0x00ffffffu) : 0u;
    push(out, n,
         Action{Action::Complete, addr_of(phys), ok, moved < len ? moved : len, ep.starts - r.count + 1u, {}});
    r.deq = zlp ? ring_next(ring_next(r.deq)) : ring_next(r.deq);
    r.first = static_cast<uint8_t>((r.first + 1u) % kMaxQueue);
    --r.count;
}

/* The controller has handed back every TRB of the oldest request. */
bool ring_head_done(uint8_t phys) noexcept {
    const Ring &r = g_ring[phys];
    if (ring_trb(phys, r.deq)->ctrl & 1u) return false; /* HWO */
    if ((r.zlp >> r.first & 1u) && (ring_trb(phys, ring_next(r.deq))->ctrl & 1u)) return false;
    trb_read_barrier();
    return true;
}

/* Requests whose transfer was ended by a refused UpdateTransfer, as far as there is room. */
void report_broken(Action *out, uint32_t &n) noexcept {
    for (uint8_t phys = 2u; phys < 32u; ++phys) {
        Ring &r = g_ring[phys];
        while (r.broken && r.count != 0u && n < 2u * kChunk) {
            const bool done = ring_head_done(phys);
            ring_pop(phys, done, done, out, n);
        }
        if (r.count == 0u) r.broken = false;
    }
}

void ep_event(const Event &e, Action *out, uint32_t &n) noexcept {
    if (e.ep < 2u) {
        ep0_event(e, out, n);
        return;
    }
    EpState &ep = g_ep[e.ep];
    if (ep.queued) {
        /* A late event of an ended transfer finds no request, or only TRBs still owned. */
        if (e.type != kEpEvtXferInProgress || !ep.busy) return;
        const uint32_t before = g_ring[e.ep].count;
        while (g_ring[e.ep].count != 0u && ring_head_done(e.ep))
            ring_pop(e.ep, true, (e.status & 1u) == 0u, out, n);
        const uint32_t left = g_ring[e.ep].count;
        if ((e.ep & 1u) != 0u && before != left) {
            ++g_in_ring.reaps;
            g_in_ring.done += before - left;
            g_in_ring.dry += left == 0u ? 1u : 0u;
            g_in_ring.left += left;
        }
        return;
    }
    if (e.type != kEpEvtXferComplete || !ep.busy) return; /* an ended transfer's late event */
    ep.busy = false;
    g_env.sync(trbs(e.ep), 32u);
    const uint32_t moved = ep.trb_len - trb_remaining(trbs(e.ep)[0]);
    push(out, n,
         Action{Action::Complete,
                addr_of(e.ep),
                (e.status & 1u) == 0u,
                moved < ep.req_len ? moved : ep.req_len,
                ep.starts,
                {}});
}

void run(const Action &a) noexcept {
    switch (a.kind) {
    case Action::Cable:
        usbdev_q8b::on_cable(a.value != 0u);
        break;
    case Action::Reset:
        usbdev_q8b::on_reset();
        break;
    case Action::ConnectDone:
        usbdev_q8b::on_connect_done(a.value);
        break;
    case Action::Setup:
        usbdev_q8b::on_setup(a.setup);
        break;
    case Action::Complete:
        usbdev_q8b::on_complete(a.addr, a.value, a.ok, a.ticket);
        break;
    }
}

} // namespace

bool dev_init(const Env &env) noexcept {
    if (!env.dma.va || env.dma.bytes < kDmaBytes || (env.dma.pa & 0xfffu)) return false;
    if (env.queue == 0u || env.queue > kMaxQueue) return false;
    if (env.queue > 1u && (!env.ring.va || env.ring.bytes < kRingAreaBytes || (env.ring.pa & 0xfffu))) return false;
    g_env = env;
    Locked l;
    g_ready = false;
    g_stopped = false;
    g_ticks = g_frame = g_quiet = g_replugs = g_off_bus = g_ss_fails = 0u;
    g_ss = env.speed != 0u;
    g_ss_proven = false;
    g_in_ring = RingCounts{};
    g_bulk_fifo = BulkInFifo{};
    g_fifo_laid = false;
    for (EpState &e : g_ep)
        e.starts = 0u;
    return core_start();
}

/* The core holds DEVCTRLHLT off while events are unacknowledged, so they are dropped while it halts (nothing is
 * reported any more). Without a halt within the poll budget a core soft reset stops the device DMA. */
bool hw_halt() noexcept {
    Locked l;
    g_stopped = true;
    g_ready = false; /* dev_poll reports nothing more */
    for (uint8_t phys = 2u; phys < 32u; ++phys) /* ring transfers never end by themselves */
        if (g_ep[phys].queued) end_transfer_on(phys);
    wr(DCTL, rd(DCTL) & ~(kDctlRunStop | kDctlCsftrst));
    for (uint32_t i = 0; i < kPollSteps; ++i) {
        if (rd(DSTS) & kDstsHalted) return true;
        const uint32_t pending = rd(GEVNTCOUNT) & 0xfffcu;
        if (pending) {
            g_evt_pos = (g_evt_pos + pending) % kEventBytes;
            wr(GEVNTCOUNT, pending);
        }
        g_env.delay_us(kPollStepUs);
    }
    wr(DCTL, (rd(DCTL) & ~kDctlRunStop) | kDctlCsftrst);
    (void)poll(DCTL, kDctlCsftrst, 0u);
    return false;
}

UsbHw dev_backend() noexcept {
    return UsbHw{hw_activate,    hw_deactivate, hw_abort,    hw_queue, hw_stall,
                 hw_set_address, hw_connect,    hw_ep0_idle, hw_ready, hw_halt, g_env.queue};
}

uint64_t dev_activity() noexcept {
    return __atomic_load_n(&g_activity, __ATOMIC_RELAXED);
}

BulkInFifo dev_bulk_in_fifo() noexcept {
    /* The count first: it is released after the values, so a new count comes with them. */
    const uint8_t opens = __atomic_load_n(&g_bulk_fifo.opens, __ATOMIC_ACQUIRE);
    BulkInFifo f = g_bulk_fifo;
    f.opens = opens;
    return f;
}

RingCounts dev_take_in_ring_counts() noexcept {
    const RingCounts c = g_in_ring;
    g_in_ring = RingCounts{};
    return c;
}

bool dev_superspeed() noexcept {
    return __atomic_load_n(&g_dsts_speed, __ATOMIC_RELAXED) >= 4u;
}

bool dev_poll() noexcept {
    if (!g_ready) return false;
    bool replugged = false, back = false, first = true;
    Action actions[2u * kChunk];
    for (;;) {
        uint32_t n = 0u;
        bool more;
        {
            Locked l;
            if (g_cable_pending) {
                g_cable_pending = false;
                push(actions, n, Action{Action::Cable, 0, true, 1, 0, {}});
            }
            if (first) replugged = host_watch(actions, n, back);
            first = false;
            const uint32_t pending = rd(GEVNTCOUNT) & 0xfffcu;
            const uint32_t take = pending < 4u * kChunk ? pending : 4u * kChunk;
            if (take) g_env.sync(g_env.dma.va, kEventBytes);
            uint32_t done = 0u;
            for (; done < take; done += 4u) {
                /* a ring endpoint reports up to a queue of requests per event: it stays unread without room */
                if (g_env.queue > 1u && n + kMaxQueue > 2u * kChunk) break;
                const uint8_t *p = g_env.dma.va + (g_evt_pos + done) % kEventBytes;
                const uint32_t raw = p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
                const Event e = decode_event(raw);
                if (e.device && ((raw >> 1) & 0x7fu) != 0u) continue; /* not a device-specific event */
                if (e.device)
                    device_event(e, actions, n);
                else
                    ep_event(e, actions, n);
            }
            report_broken(actions, n);
            if (done) {
                g_evt_pos = (g_evt_pos + done) % kEventBytes;
                wr(GEVNTCOUNT, done);
                __atomic_add_fetch(&g_activity, 1u, __ATOMIC_RELAXED); /* events were processed */
            }
            more = done < pending;
        }
        for (uint32_t i = 0; i < n; ++i)
            run(actions[i]);
        if (back) hw_connect(true); /* the family's goOnBus normally did it already */
        if (!more) return replugged;
    }
}

} // namespace malum::dwc3
