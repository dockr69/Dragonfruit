/* See q8b_video_probe.hpp and q8b_video_state.hpp. The SC8280XP can stop on a read nothing answers, so every
 * write and the one codec read are logged before the access. The kernel's message buffer loses the first half
 * minute of a start, so the findings are logged once more after a minute. */
#include "q8b_video_probe.hpp"

#include "q8b_pcie.hpp"
#include "q8b_video_state.hpp"
#include "vma2_kpi.hpp"

namespace malum::q8b_video_probe {

namespace {

namespace video = malum::q8b_video;

constexpr uint32_t kLogDrainMs = 20; /* lets the line go out before an access that may never return */
constexpr uint32_t kRepeatMs = 60000;
constexpr uint32_t kGccVideoPage = 0x28000, kMapSize = 0x1000;

MmioRegion g_gcc, g_videocc, g_wrapper;

struct Report {
    int level;
    video::State state;
    video::Power power;
} g_report;

const MmioRegion &region(video::Block b) noexcept {
    return b == video::Block::kGcc ? g_gcc : b == video::Block::kVideocc ? g_videocc : g_wrapper;
}
/* The GCC window starts at the video registers. */
uint32_t at(video::Block b, uint32_t off) noexcept {
    return b == video::Block::kGcc ? off - kGccVideoPage : off;
}

uint32_t rd(void *, video::Block b, uint32_t off) {
    return region(b).rd32(at(b, off));
}
void wr(void *, video::Block b, uint32_t off, uint32_t v) {
    region(b).wr32(at(b, off), v);
}
void delay_us(void *, uint32_t us) {
    kpi_IODelay(us);
}
void note(void *, const char *what, video::Block b, uint32_t off) {
    klog("[Q8B-VIDEO] next: %s (%s +0x%x)\n", what,
         b == video::Block::kGcc       ? "gcc"
         : b == video::Block::kVideocc ? "videocc"
                                       : "codec wrapper",
         off);
    kpi_IOSleep(kLogDrainMs);
}

constexpr video::Env kEnv{nullptr, rd, wr, delay_us, note};

void print(const Report &r) noexcept {
    const video::State &s = r.state;
    klog("[Q8B-VIDEO] gcc: BCR 0x%08x ahb 0x%08x axi0 0x%08x xo 0x%08x\n", s.gcc_bcr, s.gcc_ahb, s.gcc_axi0,
         s.gcc_xo);
    if (s.videocc_read) {
        klog("[Q8B-VIDEO] videocc: ahb 0x%08x xo 0x%08x mvs0 root cmd 0x%08x cfg 0x%08x\n", s.cc_ahb, s.cc_xo,
             s.mvs0_cmd, s.mvs0_cfg);
        klog("[Q8B-VIDEO] videocc: mvs0c gdsc 0x%08x clk 0x%08x, mvs0 gdsc 0x%08x clk 0x%08x\n",
             s.mvs0c_gdscr, s.mvs0c_clk, s.mvs0_gdscr, s.mvs0_clk);
    } else {
        klog("[Q8B-VIDEO] videocc not read: its AHB clock is off or the block is in reset\n");
    }
    if (r.level < 2) return;
    const video::Power &p = r.power;
    if (p.result == video::Result::kOk)
        klog("[Q8B-VIDEO] codec hardware version 0x%08x (%u.%u.%u)\n", p.version,
             video::version_major(p.version), video::version_minor(p.version),
             video::version_step(p.version));
    else
        klog("[Q8B-VIDEO] codec version not read: %s\n", video::result_name(p.result));
    klog("[Q8B-VIDEO] switched off again: %s\n", p.restored ? "yes" : "NO, something stayed on");
}

void repeat(void *) noexcept {
    kpi_IOSleep(kRepeatMs);
    klog("[Q8B-VIDEO] again, from the start of this boot:\n");
    print(g_report);
}

} // namespace

void run_if_requested(bool gop_found) noexcept {
    int level = 0;
    if (!kpi_PE_parse_boot_argn("malum_q8b_video", &level, sizeof(level)) || level < 1 || level > 2) return;
    if (!malum::q8b_pcie::on_board()) {
        klog("[Q8B-VIDEO] not an SC8280XP: probe skipped\n");
        return;
    }
    /* videocc sits in the MMCX power domain; a picture from the firmware shows that it is up */
    if (!gop_found) {
        klog("[Q8B-VIDEO] no GOP framebuffer, the multimedia power rail may be off: probe skipped\n");
        return;
    }
    if (!g_gcc.map(video::kGccPhys + kGccVideoPage, kMapSize) ||
        !g_videocc.map(video::kVideoccPhys, kMapSize) || !g_wrapper.map(video::kWrapperPhys, kMapSize)) {
        klog("[Q8B-VIDEO] mapping the registers failed: probe skipped\n");
        return;
    }
    klog("[Q8B-VIDEO] probe %d: reading gcc 0x%llx and videocc 0x%llx\n", level,
         static_cast<unsigned long long>(video::kGccPhys + kGccVideoPage),
         static_cast<unsigned long long>(video::kVideoccPhys));
    kpi_IOSleep(kLogDrainMs);
    g_report.level = level;
    g_report.state = video::read_state(kEnv);
    if (level >= 2) {
        klog("[Q8B-VIDEO] powering the controller for one register read\n");
        g_report.power = video::power_and_read_version(kEnv);
    }
    print(g_report);
    if (!kpi_IOCreateThread(repeat, nullptr)) klog("[Q8B-VIDEO] no thread: the lines are not repeated\n");
}

} // namespace malum::q8b_video_probe
