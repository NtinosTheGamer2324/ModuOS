#include "moduos/arch/AMD64/gdt.h"
#include "moduos/arch/AMD64/cpu.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/debug.h"
#include "moduos/kernel/macros.h"
#include <stddef.h>

uint64_t g_syscall_rsp0 = 0;

/*
 * Proper AMD64 GDT + TSS for ring3 + syscall/sysret.
 *
 * In long mode, base/limit of CS/DS are mostly ignored, but access rights/DPL still matter.
 * We still need valid descriptors for:
 *  - kernel code (DPL0)
 *  - kernel data (DPL0)
 *  - user code (DPL3)
 *  - user data (DPL3)
 *  - 64-bit TSS descriptor (for RSP0 stack switching)
 */

struct __attribute__((packed)) gdt_ptr {
    uint16_t limit;
    uint64_t base;
};

/* 8-byte segment descriptors: 6 fixed entries plus two per CPU TSS. */
static uint64_t gdt[6 + 2 * SMP_MAX_CPUS];

/* 64-bit TSS */
struct __attribute__((packed)) tss64 {
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist1;
    uint64_t ist2;
    uint64_t ist3;
    uint64_t ist4;
    uint64_t ist5;
    uint64_t ist6;
    uint64_t ist7;
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iopb_offset;
};

static struct tss64 tss[SMP_MAX_CPUS];

/* Dedicated per-CPU stack for #DF (IST1).  Without it a fault taken on a bad
 * kernel stack cannot be delivered and the CPU triple-faults silently. */
#define IST_STACK_SIZE 8192
static uint8_t ist1_stack[SMP_MAX_CPUS][IST_STACK_SIZE] __attribute__((aligned(16)));

static uint64_t gdt_make_code_desc(uint8_t dpl) {
    /*
     * 64-bit code segment:
     *  P=1, DPL=dpl, S=1, type=0xA (exec/read)
     *  L=1 (64-bit), D=0
     */
    uint64_t desc = 0;
    desc |= (uint64_t)0xA << 40;          /* type */
    desc |= (uint64_t)1   << 44;          /* S */
    desc |= (uint64_t)(dpl & 3) << 45;    /* DPL */
    desc |= (uint64_t)1   << 47;          /* P */
    desc |= (uint64_t)1   << 53;          /* L */
    return desc;
}

static uint64_t gdt_make_data_desc(uint8_t dpl) {
    /*
     * Data segment:
     *  P=1, DPL=dpl, S=1, type=0x2 (read/write)
     */
    uint64_t desc = 0;
    desc |= (uint64_t)0x2 << 40;
    desc |= (uint64_t)1   << 44;
    desc |= (uint64_t)(dpl & 3) << 45;
    desc |= (uint64_t)1   << 47;
    return desc;
}

static void gdt_set_tss_desc(int idx, uint64_t base, uint32_t limit) {
    /* 16-byte TSS descriptor consumes two GDT slots */
    uint64_t low = 0;
    uint64_t high = 0;

    low |= (limit & 0xFFFFULL);
    low |= (base & 0xFFFFFFULL) << 16;

    low |= (uint64_t)0x9 << 40;          /* type = 64-bit available TSS */
    low |= (uint64_t)0   << 44;          /* S = 0 (system) */
    low |= (uint64_t)0   << 45;          /* DPL = 0 */
    low |= (uint64_t)1   << 47;          /* P */

    low |= (uint64_t)((limit >> 16) & 0xF) << 48;
    low |= (uint64_t)((base >> 24) & 0xFF) << 56;

    high |= (base >> 32) & 0xFFFFFFFFULL;

    gdt[idx] = low;
    gdt[idx + 1] = high;
}

void amd64_tss_set_rsp0(uint64_t rsp0) {
    cpu_local_t *local = cpu_local_get();
    uint32_t cpu = 0;

    if (local && local->cpu_num < SMP_MAX_CPUS)
        cpu = (uint32_t)local->cpu_num;

    tss[cpu].rsp0 = rsp0;
    g_syscall_rsp0 = rsp0;
}

void amd64_tss_set_rsp0_for_cpu(uint32_t cpu, uint64_t rsp0) {
    if (cpu >= SMP_MAX_CPUS)
        return;
    tss[cpu].rsp0 = rsp0;
}

static void gdt_load(uint16_t tss_sel) {
    struct gdt_ptr gp;
    gp.limit = (uint16_t)(sizeof(gdt) - 1);
    gp.base = (uint64_t)(uintptr_t)&gdt[0];

    __asm__ volatile ("lgdt %0" : : "m"(gp));

    /* Reload segment registers. CS reload requires far return/jump. */
    __asm__ volatile (
        "mov %0, %%ax\n"
        "mov %%ax, %%ds\n"
        "mov %%ax, %%es\n"
        "mov %%ax, %%ss\n"
        "mov %%ax, %%fs\n"
        "mov %%ax, %%gs\n"
        :
        : "i"(KERNEL_DS)
        : "ax", "memory"
    );

    /* Far return to reload CS */
    __asm__ volatile (
        "pushq %0\n"
        "leaq 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        :
        : "i"(KERNEL_CS)
        : "rax", "memory"
    );

    __asm__ volatile ("ltr %0" : : "r"(tss_sel));
}

void amd64_gdt_load_for_cpu(uint32_t cpu) {
    if (cpu >= SMP_MAX_CPUS)
        return;
    gdt_load(TSS_SEL_CPU(cpu));
}

void amd64_gdt_init(void) {
    /* Null */
    gdt[0] = 0;

    /* Kernel code/data */
    gdt[1] = gdt_make_code_desc(0);
    gdt[2] = gdt_make_data_desc(0);

    /* User data/code (layout chosen to satisfy SYSRET selector derivation)
     * USER_DS = 0x23 (index 4), USER_CS = 0x2B (index 5)
     */
    gdt[3] = gdt_make_data_desc(3);
    gdt[4] = gdt_make_data_desc(3); /* USER_DS (index 4) */
    gdt[5] = gdt_make_code_desc(3); /* USER_CS (index 5) */

    /* One 16-byte TSS descriptor per CPU, starting at index 6. */
    for (uint32_t cpu = 0; cpu < SMP_MAX_CPUS; cpu++) {
        uint8_t *p = (uint8_t*)&tss[cpu];
        for (size_t i = 0; i < sizeof(tss[cpu]); i++)
            p[i] = 0;
        tss[cpu].iopb_offset = (uint16_t)sizeof(tss[cpu]);
        tss[cpu].ist1 = (uint64_t)(uintptr_t)&ist1_stack[cpu][IST_STACK_SIZE];
        gdt_set_tss_desc(6 + 2 * (int)cpu,
                         (uint64_t)(uintptr_t)&tss[cpu],
                         (uint32_t)(sizeof(tss[cpu]) - 1));
    }

    gdt_load(TSS_SEL_CPU(0));

    COM_LOG_OK(COM1_PORT, "AMD64 GDT+TSS initialized");
}
