#ifndef MODUOS_AMD64_MSR_H
#define MODUOS_AMD64_MSR_H

#include <stdint.h>

static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void wrmsr(uint32_t msr, uint64_t val) {
    uint32_t lo = (uint32_t)val;
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile ("wrmsr" :: "c"(msr), "a"(lo), "d"(hi));
}

/* MSR constants */
#define MSR_IA32_EFER   0xC0000080
#define MSR_IA32_STAR   0xC0000081
#define MSR_IA32_LSTAR  0xC0000082
#define MSR_IA32_FMASK  0xC0000084

#ifndef MSR_IA32_FS_BASE
#define MSR_IA32_FS_BASE        0xC0000100
#endif

/* GS base MSRs (used for per-CPU data + SWAPGS) */
#ifndef MSR_IA32_GS_BASE
#define MSR_IA32_GS_BASE        0xC0000101
#endif
#ifndef MSR_IA32_KERNEL_GS_BASE
#define MSR_IA32_KERNEL_GS_BASE 0xC0000102
#endif

#define EFER_SCE        (1ULL << 0)

#endif
