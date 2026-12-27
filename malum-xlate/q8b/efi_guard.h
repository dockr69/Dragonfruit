/* The DSP start guard's firmware side (q8b_boot.h has the decision). Off unless \malum\dsp-guard is on the volume. */
#ifndef EFI_GUARD_H
#define EFI_GUARD_H

#include "efi.h"
#include "q8b_boot.h"

struct mq8b_guard {
    int active; /* \malum\dsp-guard is there and the variable could be read */
    int armed;  /* the marker is stored and ExitBootServices has to come back */
    int cleared;
    uint32_t decision, hangs;
};

/* Before the DSP driver is loaded. Returns nonzero if the DSPs have to stay off this start; every failure to read or
 * write the marker starts them as without the guard. */
int mq8b_guard_begin(struct mq8b_guard *g, efi_file *root);

/* Clears an armed marker. Uses runtime services only and prints nothing: the caller is past ExitBootServices. */
void mq8b_guard_clear(struct mq8b_guard *g);

#endif
