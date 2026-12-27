/* Q8B USB gadget on the board: the DWC3 that /chosen/malum-usb names (make_bundle.py --usb-gadget) runs in
 * device mode (dwc3_dev) under Apple's device stack (usbdev_q8b). The loader has already checked that the
 * controller's stream reaches memory untranslated (the dma flag); the controller is not DMA-coherent
 * (sc8280xp.dtsi has no dma-coherent on it), so every DMA buffer gets explicit cache maintenance. */

#include "usb_q8b.hpp"
#include "dwc3_dev.hpp"
#include "malum_platform.hpp"
#include "q8b_devtree.hpp"
#include "usb3_probe.hpp"
#include "usbdev_q8b.hpp"
#include "vma2_kpi.hpp"

namespace malum::usb_q8b {

namespace {

constexpr uint64_t kCoreBytes = 0xcd00u, kQscratchBytes = 0x400u;
constexpr uint32_t kIOMemoryPhysicallyContiguous = 0x10u, kIODirectionBoth = 3u;

MmioRegion g_core, g_qs, g_gcc, g_phy, g_cc_dir;
IOLock *g_lock = nullptr;
platform::UncachedDmaRegion g_ring; /* the bulk TRB rings, with malum_usb_queue > 1 */
bool g_irq_mode = false; /* boot arg malum_usb_irq=1 — adaptive polling */
uint32_t g_poll_wake = 0; /* the poll sleep's wait event; nothing ever signals it, only the deadline ends it */

uint32_t core_rd(uint32_t off) noexcept {
    return g_core.rd32(off);
}
void core_wr(uint32_t off, uint32_t v) noexcept {
    g_core.wr32(off, v);
}
uint32_t qs_rd(uint32_t off) noexcept {
    return g_qs.rd32(off);
}
void qs_wr(uint32_t off, uint32_t v) noexcept {
    g_qs.wr32(off, v);
}
void sync(void *va, uint32_t len) noexcept {
    cpu_cache_clean_inv(va, len);
}
void lock() noexcept {
    kpi_IOLockLock(g_lock);
}
void unlock() noexcept {
    kpi_IOLockUnlock(g_lock);
}
void delay_us(uint32_t us) noexcept {
    kpi_IODelay(us);
}

/* malum_usb3_probe: the values once more a minute after the start; the first lines have left the kernel's message
 * buffer by the time anybody can log in. Written before the poll thread exists. */
constexpr uint64_t kProbeAgainUs = 60000000ull;
uint32_t g_probe = 0u;
uint64_t g_core_base = 0u;
void usb3_probe_run(uint32_t level, uint64_t core_base) noexcept;

/* The bulk IN FIFO, whenever the network opens, and with malum_usb_stats=1 again after each stats line so it is still
 * in the kernel's message buffer. */
uint8_t g_fifo_opens = 0u;
void log_bulk_fifo(const dwc3::BulkInFifo &f) noexcept {
    klog("[Q8B-USB] bulk IN FIFO %u: %u words, %u of 16 packets of 1 KiB (RAM %u words)\n", f.num, f.depth, f.packets,
         f.ram);
}
void log_stats_extra() noexcept {
    const dwc3::RingCounts c = dwc3::dev_take_in_ring_counts();
    klog("[Q8B-USB] IN ring: reaps=%u ntbs=%u dry=%u left=%u\n", c.reaps, c.done, c.dry, c.left);
    log_bulk_fifo(dwc3::dev_bulk_in_fifo());
}

/* a bounded timer sleep, as the network and bluetooth workers use it: the wait is queued before the
 * block, so the deadline always ends it and no core spins. Honest note: sub-millisecond granularity depends
 * on the kernel's timer tick; with a 1 ms tick the fast path degrades to 1 ms, which the stats show. */
void poll_sleep(uint32_t us) noexcept {
    uint64_t at = 0u, delta = 0u;
    kpi_clock_get_uptime(&at);
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(us) * 1000u, &delta);
    if (kpi_assert_wait_deadline(&g_poll_wake, kThreadUnint, at + delta) == kThreadWaiting)
        (void)kpi_thread_block(nullptr);
}

/* Events are polled: no interrupt handler is registered for the controller's SPI. */
void poll_thread(void *) noexcept {
    uint64_t last_act = 0u, last_act_us = 0u; /* the activity marker and when it last changed */
    for (;;) {
        const uint32_t dsts = core_rd(0xc70cu);
        if (dwc3::dev_poll())
            klog("[Q8B-USB] no host answers: controller restarted (DSTS 0x%x DCTL 0x%x PHYCFG 0x%x HS_PHY 0x%x)\n", dsts,
                 core_rd(0xc704u), core_rd(0xc200u), qs_rd(0x10u));
        if (g_probe != 0u && now_usec() >= kProbeAgainUs) {
            usb3_probe_run(g_probe, g_core_base);
            g_probe = 0u;
        }
        if (usbdev_q8b::stats_tick()) log_stats_extra(); /* the throughput lines, when malum_usb_stats=1 */
        const dwc3::BulkInFifo fifo = dwc3::dev_bulk_in_fifo();
        if (fifo.opens != g_fifo_opens) {
            g_fifo_opens = fifo.opens;
            log_bulk_fifo(fifo);
        }
        if (!g_irq_mode) { /* off: exactly the old sleep */
            kpi_IOSleep(1u);
            continue;
        }
        const uint64_t now = now_usec();
        const uint64_t act = dwc3::dev_activity();
        if (act != last_act) {
            last_act = act;
            last_act_us = now;
        }
        const uint32_t us = dwc3::poll_delay_us(now - last_act_us, dwc3::dev_superspeed());
        if (us == dwc3::kSpinPollUs)
            kpi_IODelay(us);
        else
            poll_sleep(us);
    }
}

/* Read-only USB 3 values (boot arg malum_usb3_probe). 1 reads the DWC3 core registers the
 * gadget already maps; 2 additionally reads the GCC power/clock state and, only when phy_touchable
 * says the domain is on and all four clocks run, the QMP PHY's USB3 PCS status — a read with the domain or
 * the pipe clock off can hang the bus. A protocol line names every access before it happens.
 * The decoders and the addresses are in usb3_probe.hpp, host-tested. */
void usb3_probe_run(uint32_t level, uint64_t core_base) noexcept {
    using namespace usb3_probe;
    klog("[Q8B-USB] usb3 probe level %u (read-only)\n", level);
    klog("[Q8B-USB] usb3 probe: read GHWPARAMS3 at 0x%llx+0x%x\n", core_base, kGhwparams3);
    const uint32_t ghwp = core_rd(kGhwparams3);
    klog("[Q8B-USB] usb3 probe: GHWPARAMS3 0x%x -> SSPHY_IFC %s\n", ghwp, ssphy_ifc_name(ghwp));
    klog("[Q8B-USB] usb3 probe: read GUSB3PIPECTL at 0x%llx+0x%x\n", core_base, kGusb3pipectl);
    const uint32_t pipe = core_rd(kGusb3pipectl);
    klog("[Q8B-USB] usb3 probe: GUSB3PIPECTL 0x%x -> SUSPHY %u\n", pipe, susphy(pipe) ? 1u : 0u);
    klog("[Q8B-USB] usb3 probe: read DCFG at 0x%llx+0x%x\n", core_base, kDcfg);
    const uint32_t dcfg = core_rd(kDcfg);
    klog("[Q8B-USB] usb3 probe: DCFG 0x%x -> speed %s\n", dcfg, speed_name(speed_field(dcfg)));
    klog("[Q8B-USB] usb3 probe: read DSTS at 0x%llx+0x%x\n", core_base, kDsts);
    const uint32_t dsts = core_rd(kDsts);
    klog("[Q8B-USB] usb3 probe: DSTS 0x%x -> ConnectSpd %s\n", dsts, speed_name(speed_field(dsts)));
    if (level < 2u) return;
    if (!g_gcc.valid() && !g_gcc.map(kGccBase, kGccBytes)) {
        klog("[Q8B-USB] usb3 probe: GCC could not be mapped, PHY state unknown\n");
        return;
    }
    klog("[Q8B-USB] usb3 probe: read USB30_PRIM GDSC at 0x%llx+0x%x\n", kGccBase, kGccGdsc);
    const uint32_t gdsc = g_gcc.rd32(kGccGdsc);
    klog("[Q8B-USB] usb3 probe: GDSC 0x%x -> PWR_ON %u\n", gdsc, (gdsc & kGccGdscPwrOn) ? 1u : 0u);
    uint32_t clks[kGccPhyClkCount];
    for (uint32_t i = 0; i < kGccPhyClkCount; ++i) {
        clks[i] = g_gcc.rd32(kGccPhyClks[i]);
        klog("[Q8B-USB] usb3 probe: clock %s (0x%x) 0x%x -> %s\n", kGccPhyClkNames[i], kGccPhyClks[i], clks[i],
             (clks[i] & kGccClkEn) == 0u ? "disabled" : (clks[i] & kGccClkOff) != 0u ? "enabled, halted" : "running");
    }
    if (!phy_touchable(gdsc, clks)) {
        klog("[Q8B-USB] usb3 probe: PHY not touched (domain or clock off; a read could hang the bus)\n");
        return;
    }
    if (!g_phy.valid() && !g_phy.map(kQmpPhyBase, kQmpPhyBytes)) {
        klog("[Q8B-USB] usb3 probe: QMP PHY could not be mapped, state unknown\n");
        return;
    }
    klog("[Q8B-USB] usb3 probe: read USB3 PCS_STATUS1 at 0x%llx+0x%x\n", kQmpPhyBase, kPhyPcsStatus1Off);
    const uint32_t st1 = g_phy.rd32(kPhyPcsStatus1Off);
    klog("[Q8B-USB] usb3 probe: PCS_STATUS1 0x%x -> PHY %s\n", st1, (st1 & kPhyPhyStatus) ? "not ready" : "ready");
    if (!g_cc_dir.valid() && !g_cc_dir.map(kCcDirGpio, kGpioBytes)) return;
    klog("[Q8B-USB] usb3 probe: PHY mode 0x%x TYPEC_CTRL 0x%x, CC_DIR line %u\n", g_phy.rd32(kPhyModeCtrl),
         g_phy.rd32(kPhyTypecCtrl), g_cc_dir.rd32(kGpioIo) & 1u);
}

/* The DCFG speed to ask for (boot arg malum_usb3). SuperSpeed needs the PHY the firmware started: running clocks
 * and PHYSTATUS clear. The kext does not start the PHY itself, so anything else stays at high speed. */
uint32_t wanted_speed() noexcept {
    using namespace usb3_probe;
    uint32_t arg = 0u;
    if (!kpi_PE_parse_boot_argn("malum_usb3", &arg, sizeof(arg))) return 0u;
    const uint32_t speed = dcfg_speed(arg, core_rd(kGhwparams3));
    if (speed == 0u) return 0u;
    if (!g_gcc.valid() && !g_gcc.map(kGccBase, kGccBytes)) return 0u;
    uint32_t clks[kGccPhyClkCount];
    for (uint32_t i = 0; i < kGccPhyClkCount; ++i)
        clks[i] = g_gcc.rd32(kGccPhyClks[i]);
    if (!phy_touchable(g_gcc.rd32(kGccGdsc), clks) || (!g_phy.valid() && !g_phy.map(kQmpPhyBase, kQmpPhyBytes)) ||
        (g_phy.rd32(kPhyPcsStatus1Off) & kPhyPhyStatus)) {
        klog("[Q8B-USB] USB 3 PHY not running: staying at high speed\n");
        return 0u;
    }
    return speed;
}

bool dma_area(dwc3::DmaArea &out) noexcept {
    IOBufferMemoryDescriptor *md = kpi_IOBufferMemoryDescriptor_withOptions(
        kIOMemoryPhysicallyContiguous | kIODirectionBoth, dwc3::kDmaBytes, 4096u);
    if (!md) return false;
    IOByteCount seg = 0u;
    out.va = static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(md));
    out.pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(reinterpret_cast<IOMemoryDescriptor *>(md), 0u,
                                                              &seg, 0u);
    out.bytes = dwc3::kDmaBytes;
    return out.va && out.pa && seg >= dwc3::kDmaBytes; /* kept for the kernel's lifetime */
}

/* Boot arg malum_usb_queue: env.queue and the uncached ring memory it needs; 1 (one transfer at a time) when the
 * argument is absent or that memory cannot be had uncached. */
void setup_queue(dwc3::Env &env) noexcept {
    uint32_t queue = 1u;
    if (!kpi_PE_parse_boot_argn("malum_usb_queue", &queue, sizeof(queue)) || queue <= 1u) return;
    if (queue > dwc3::kMaxQueue) queue = dwc3::kMaxQueue;
    if (!g_ring.alloc(dwc3::kRingAreaBytes) || memory_attribute(g_ring.as<void>()) == 0xffu) {
        klog("[Q8B-USB] no uncached memory for the TRB rings: one transfer at a time\n");
        return;
    }
    env.queue = queue;
    env.ring = {g_ring.as<uint8_t>(), g_ring.phys, dwc3::kRingAreaBytes};
    klog("[Q8B-USB] %u requests per bulk endpoint in flight (TRB rings, attribute 0x%x)\n", queue,
         memory_attribute(g_ring.as<void>()));
}

} // namespace

bool start_gadget() noexcept {
    uint64_t reg[4] = {};
    uint32_t sid = 0u, dma = 0u;
    if (!q8b_devtree::read_property("/chosen/malum-usb", "reg", reg, sizeof(reg))) return false; /* none */
    (void)q8b_devtree::read_property("/chosen/malum-usb", "sid", &sid, sizeof(sid));
    (void)q8b_devtree::read_property("/chosen/malum-usb", "dma", &dma, sizeof(dma));
    klog("[Q8B-USB] gadget DWC3 0x%llx qscratch 0x%llx SID 0x%x\n", reg[0], reg[2], sid);
    if (dma != 1u) {
        klog("[Q8B-USB] gadget off: the loader found no untranslated route for SID 0x%x\n", sid);
        return false;
    }
    if (reg[1] < kCoreBytes || reg[3] < kQscratchBytes || !g_core.map(reg[0], kCoreBytes) ||
        !g_qs.map(reg[2], kQscratchBytes)) {
        klog("[Q8B-USB] gadget registers could not be mapped\n");
        return false;
    }
    dwc3::Env env{{core_rd, core_wr}, {qs_rd, qs_wr}, {}, sync, lock, unlock, delay_us};
    g_lock = kpi_IOLockAlloc();
    if (!g_lock || !dma_area(env.dma)) {
        klog("[Q8B-USB] gadget DMA memory could not be allocated\n");
        return false;
    }
    klog("[Q8B-USB] GSNPSID 0x%x GCTL 0x%x DSTS 0x%x PHYCFG 0x%x HS_PHY 0x%x before init\n", core_rd(0xc120u),
         core_rd(0xc110u), core_rd(0xc70cu), core_rd(0xc200u), qs_rd(0x10u));
    uint32_t probe = 0u;
    if (kpi_PE_parse_boot_argn("malum_usb3_probe", &probe, sizeof(probe)) && probe != 0u) {
        g_probe = probe >= 2u ? 2u : 1u;
        g_core_base = reg[0];
        usb3_probe_run(g_probe, g_core_base); /* read-only; before init, so a failed init still reports */
    }
    env.speed = wanted_speed();
    setup_queue(env);
    if (!dwc3::dev_init(env)) {
        klog("[Q8B-USB] DWC3 device-mode init failed (soft reset or endpoint 0 command)\n");
        return false;
    }
    klog("[Q8B-USB] DWC3 in device mode, up to %s speed\n", usb3_probe::speed_name(env.speed));
    uint32_t irq_mode = 0u;
    g_irq_mode = kpi_PE_parse_boot_argn("malum_usb_irq", &irq_mode, sizeof(irq_mode)) && irq_mode == 1u;
    if (g_irq_mode)
        klog("[Q8B-USB] irq mode on: adaptive polling, 100 us while active (no interrupt: the device tree "
             "names no DWC3 IRQ)\n");
    if (!usbdev_q8b::start(dwc3::dev_backend())) return false;
    (void)kpi_IOCreateThread(poll_thread, nullptr);
    return true;
}

} // namespace malum::usb_q8b
