/* Maps the registers the replug watch uses and runs it on a thread of its own; see q8b_dp_replug_kext.hpp. */
#include "q8b_dp_replug_kext.hpp"
#include "q8b_dp_replug.hpp"
#include "vma2_kpi.hpp"

namespace malum::q8b_dp_replug_kext {

namespace {

using namespace malum::q8b_dp;

/* In the order of Region. DP2's ahb, aux and link regions (sc8280xp.dtsi); TLMM GPIO 2 (pinctrl-sc8280xp.c). */
constexpr struct {
    uint64_t phys;
    uint32_t size;
} kRegions[] = {{0x0ae9a000, 0x200}, {0x0ae9a200, 0x200}, {0x0ae9a400, 0x600}, {0x0f102000, 0x1000}};
constexpr uint32_t kNumRegions = sizeof(kRegions) / sizeof(kRegions[0]);

/* Both set before the thread exists; afterwards the thread is their only user. */
MmioRegion g_regs[kNumRegions];
Watch g_watch;

uint32_t rd(void *, Region r, uint32_t off) {
    const auto i = static_cast<uint32_t>(r);
    return off + 4 <= kRegions[i].size ? g_regs[i].rd32(off) : 0;
}
void wr(void *, Region r, uint32_t off, uint32_t value) {
    const auto i = static_cast<uint32_t>(r);
    if (r != Region::kGpio && off + 4 <= kRegions[i].size) g_regs[i].wr32(off, value);
}
void delay_us(void *, uint32_t us) {
    if (us >= 1000)
        kpi_IOSleep(us / 1000);
    else
        kpi_IODelay(us);
}
void log(void *, const char *fmt, uint32_t a, uint32_t b, uint32_t c) {
    klog(fmt, a, b, c);
}

void run(void *) noexcept {
    const Bus bus{nullptr, rd, wr, delay_us, log};
    for (;;) {
        tick(bus, g_watch);
        kpi_IOSleep(kTickMs);
    }
}

} // namespace

void start_if_requested() noexcept {
    int mode = 0;
    if (!kpi_PE_parse_boot_argn("malum_dp_replug", &mode, sizeof(mode)) || mode == 0) return;
    if (mode != 1 && mode != 2) {
        klog("[Q8B-DPR] off: malum_dp_replug=%d is neither 1 (watch) nor 2 (retrain)\n", mode);
        return;
    }
    for (uint32_t i = 0; i < kNumRegions; ++i)
        if (!g_regs[i].map(kRegions[i].phys, kRegions[i].size)) {
            klog("[Q8B-DPR] off: mapping 0x%llx failed\n", kRegions[i].phys);
            return;
        }
    g_watch.mode = static_cast<Mode>(mode);
    if (!kpi_IOCreateThread(run, nullptr)) {
        klog("[Q8B-DPR] off: no thread\n");
        return;
    }
    klog("[Q8B-DPR] watching the HDMI port (mode %d)\n", mode);
}

} // namespace malum::q8b_dp_replug_kext
