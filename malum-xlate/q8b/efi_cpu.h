#pragma once
/* The CPU's ID registers, for the loader's report and its checks. */
#include <stdint.h>

struct cpu_ids {
    uint64_t current_el, midr, mpidr, mmfr0, isar0, isar1, isar2, pfr0, pfr1, cntfrq;
};

static inline void read_cpu_ids(struct cpu_ids *c) {
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(c->current_el));
    __asm__ volatile("mrs %0, midr_el1" : "=r"(c->midr));
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(c->mpidr));
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(c->mmfr0));
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(c->isar0));
    __asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(c->isar1));
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(c->pfr0));
    __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(c->pfr1));
    __asm__ volatile("mrs %0, S3_0_C0_C6_2" : "=r"(c->isar2)); /* ID_AA64ISAR2_EL1 */
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(c->cntfrq));
    c->current_el = (c->current_el >> 2) & 3;
}

/* The counter every core reads, running since reset; cntfrq ticks per second. */
static inline uint64_t q8b_counter(void) {
    uint64_t v;
    __asm__ volatile("isb\nmrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static inline int tgran16_supported(const struct cpu_ids *c) {
    uint64_t t = (c->mmfr0 >> 20) & 0xf; /* 0: absent, 1: 16 KiB, 2: 16 KiB with 52-bit addresses */
    return t == 1 || t == 2;
}

/* Writes [start, start + size) back to memory and drops it from the caches, for whoever reads it uncached. */
static inline void clean_inval_to_poc(uint64_t start, uint64_t size) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t line = 4ULL << ((ctr >> 16) & 0xf); /* DminLine, in words */
    for (uint64_t p = start & ~(line - 1); p < start + size; p += line)
        __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
