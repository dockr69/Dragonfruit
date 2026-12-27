/* q8b_boot.h: freestanding, no firmware calls. */
#include "q8b_boot.h"

struct mq8b_dsp_plan mq8b_dsp_guard_plan(const void *data, uint64_t size, int retry) {
    struct mq8b_dsp_state s = {.magic = MQ8B_DSP_GUARD_MAGIC};
    const uint8_t *b = (const uint8_t *)data;
    if (!retry && b && size == sizeof(s) &&
        (b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24) == MQ8B_DSP_GUARD_MAGIC) {
        s.pending = b[4];
        s.hangs = b[5];
    }
    struct mq8b_dsp_plan p = {.decision = MQ8B_DSP_START, .write = 1, .next = s};
    if (s.pending) {
        if (p.next.hangs < 0xff) ++p.next.hangs;
        p.next.pending = 0;
        p.decision = p.next.hangs >= MQ8B_DSP_GUARD_MAX_HANGS ? MQ8B_DSP_LATCHED : MQ8B_DSP_SKIP_ONCE;
    } else if (s.hangs >= MQ8B_DSP_GUARD_MAX_HANGS) {
        p.decision = MQ8B_DSP_LATCHED;
        p.write = 0;
    } else {
        p.next.pending = 1;
    }
    return p;
}

int mq8b_runtime_set_variable(const uint32_t *supported) {
    return !supported || (*supported & 0x40U) != 0; /* EFI_RT_SUPPORTED_SET_VARIABLE */
}

uint64_t mq8b_ticks_us(uint64_t ticks, uint64_t freq) {
    if (!freq) return 0;
    return ticks / freq * 1000000U + ticks % freq * 1000000U / freq;
}

uint64_t mq8b_dsp_guard_word(uint32_t decision, int armed, int cleared, uint32_t hangs) {
    return (uint64_t)(decision + 1U) | (uint64_t)(armed != 0) << 8 | (uint64_t)(cleared != 0) << 9 |
           (uint64_t)(hangs & 0xffU) << 16;
}
