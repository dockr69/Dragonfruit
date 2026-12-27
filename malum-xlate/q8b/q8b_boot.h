/* Decisions of the Q8B loader that need no firmware, tested on the host (tests/test_q8b_boot.py): the DSP start guard
 * and the values of the boot time record. */
#ifndef MALUM_Q8B_BOOT_H
#define MALUM_Q8B_BOOT_H

#include <stdint.h>

/* qebspil starts the DSPs inside ExitBootServices, where nothing of ours can time out: a hang there repeats with
 * every start. The loader therefore marks the attempt in a UEFI variable first and clears it after ExitBootServices
 * returned (a file cannot be written by then). A marker found again means that start did not come through. The first
 * such start leaves the DSPs off once, so that a single power cut heals itself; the second leaves them off until
 * \malum\dsp-retry asks again, so a firmware that always hangs does so twice and never again. */
#define MQ8B_DSP_GUARD_MAGIC 0x3147444dU /* "MDG1" */
#define MQ8B_DSP_GUARD_MAX_HANGS 2U

struct mq8b_dsp_state {
    uint32_t magic;
    uint8_t pending; /* 1 from before the DSP start until ExitBootServices returned */
    uint8_t hangs;   /* starts that did not come through since the last one that did */
    uint8_t zero[2];
};

enum {
    MQ8B_DSP_START = 0,
    MQ8B_DSP_SKIP_ONCE = 1,
    MQ8B_DSP_LATCHED = 2,
};

struct mq8b_dsp_plan {
    int decision; /* MQ8B_DSP_* */
    int write;    /* store `next` before going on */
    struct mq8b_dsp_state next;
};

/* data/size: the variable as read, NULL if there is none; anything that is not the marker counts as none. retry: the
 * user asked for another attempt. */
struct mq8b_dsp_plan mq8b_dsp_guard_plan(const void *data, uint64_t size, int retry);

/* Whether SetVariable is offered after ExitBootServices: `supported` is EFI_RT_PROPERTIES_TABLE's mask, NULL if the
 * firmware publishes no such table (then every runtime service is). */
int mq8b_runtime_set_variable(const uint32_t *supported);

/* Counter ticks as microseconds; 0 without a frequency. */
uint64_t mq8b_ticks_us(uint64_t ticks, uint64_t freq);

/* The boot record's dsp-guard word: bits 0..7 decision + 1 (0: no guard), bit 8 the marker was armed, bit 9 it was
 * cleared after ExitBootServices, bits 16..23 starts that did not come through. */
uint64_t mq8b_dsp_guard_word(uint32_t decision, int armed, int cleared, uint32_t hangs);

#endif
