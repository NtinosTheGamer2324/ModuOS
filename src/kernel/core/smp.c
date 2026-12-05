#include "moduos/kernel/smp.h"
#include "moduos/kernel/percpu.h"
#include "moduos/arch/AMD64/cpu.h"
#include "moduos/arch/AMD64/gdt.h"
#include "moduos/arch/AMD64/msr.h"
#include "moduos/arch/AMD64/syscall/syscall64.h"
#include "moduos/arch/AMD64/interrupts/idt.h"
#include "moduos/arch/AMD64/interrupts/timer.h"
#include "moduos/arch/AMD64/apic/apic.h"
#include "moduos/arch/AMD64/apic/madt.h"
#include "moduos/drivers/power/acpi_pm_timer.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/interrupts/irq_lock.h"
#include "moduos/kernel/io/io.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/kernel/debug.h"
#include "moduos/kernel/process/process_new.h"

#define AP_STACK_SIZE            16384
#define AP_TRAMPOLINE_PARAMS     0x0F00
#define AP_TRAMPOLINE_STACK      0x0E00
#define AP_TRAMPOLINE_PARAM_SIZE 0x100

/* Tokens make a status write from an older startup attempt distinguishable
 * from the current one. */
#define AP_TOKEN_BASE            0x5A5A000000000000ULL
#define AP_STATUS_FAILED         0xFFFFFFFFFFFFFFFFULL

#define CR0_TS                   (1ULL << 3)
#define CR4_PAE                  (1ULL << 5)
#define CR4_OSXSAVE              (1ULL << 18)
#define EFER_LME                 (1ULL << 8)
#define EFER_LMA                 (1ULL << 10)
#define EFER_NXE                 (1ULL << 11)

/*
 * Parameter block at AP_TRAMPOLINE_PARAMS in the copied trampoline page.
 * Offsets are consumed by ap_trampoline.asm.
 */
typedef struct {
    uint64_t entry;
    uint64_t arg;
    uint64_t stack_top;
    uint64_t cr3;
    uint64_t cr0;
    uint64_t cr4;
    uint64_t efer;
    uint64_t xcr0;
} ap_trampoline_params_t;

typedef struct {
    uint32_t cpu;
    uint32_t apic_id;
    uint32_t uid;
    uint64_t token;
    uint64_t stack_top;
    uint64_t cr3;
    volatile uint64_t status;
} ap_context_t;

extern uint8_t ap_trampoline_start[];
extern uint8_t ap_trampoline_end[];
extern uint64_t kernel_get_mb2_ptr(void);

/* Scheduler entry points used from the AP idle loop. */
extern void schedule(void);
extern int  should_reschedule(void);

static cpu_local_t g_bsp_cpu;
static cpu_local_t g_ap_cpu[SMP_MAX_CPUS];
static uint8_t g_ap_stack[SMP_MAX_CPUS][AP_STACK_SIZE]
    __attribute__((aligned(16)));
static ap_context_t g_ap_context[SMP_MAX_CPUS];
static cpu_state_t g_cpu_states[SMP_MAX_CPUS];
static cpu_local_t *g_cpus[SMP_MAX_CPUS];
static uint32_t g_cpu_count = 1;
static uint64_t g_ap_token = AP_TOKEN_BASE;
static uint32_t g_trampoline_page;

/*
 * Early BSP initialization.
 * Sets up GS base and registers the BSP's per-CPU structure.
 */
void smp_init_bsp_early(void) {
    /* Initialize BSP's per-CPU structure */
    memset(&g_bsp_cpu, 0, sizeof(g_bsp_cpu));

    g_bsp_cpu.self = (uint64_t)(uintptr_t)&g_bsp_cpu;
    g_bsp_cpu.cpu_num = 0;
    g_bsp_cpu.apic_id = apic_is_enabled() ? apic_get_id() : 0;
    g_bsp_cpu.syscall_rsp0 = 0;
    g_bsp_cpu.current_process = 0;
    g_bsp_cpu.resched = 0;
    g_bsp_cpu.user_rsp = 0;
    g_bsp_cpu.user_rip = 0;    /* Will be set per-syscall */
    g_bsp_cpu.user_rflags = 0; /* Will be set per-syscall */

    /*
     * Set GS base to point at BSP's per-CPU structure.
     * Initially GS_BASE and KERNEL_GS_BASE are set to the same value.
     * This keeps swapgs harmless until user TLS/GS usage is introduced.
     */
    amd64_cpu_set_gs_base((uint64_t)(uintptr_t)&g_bsp_cpu);
    amd64_cpu_set_kernel_gs_base((uint64_t)(uintptr_t)&g_bsp_cpu);

    /* Register BSP in the CPU array */
    g_cpus[0] = &g_bsp_cpu;
    g_cpu_states[0] = CPU_STATE_RUNNING;

    /* Clear state for remaining CPUs */
    for (uint32_t i = 1; i < SMP_MAX_CPUS; i++) {
        g_cpus[i] = NULL;
        g_cpu_states[i] = CPU_STATE_OFFLINE;
    }
}

/*
 * Returns the number of online CPUs.
 */
uint32_t smp_cpu_count(void) {
    return g_cpu_count;
}

/*
 * Get the current CPU's per-CPU structure via GS base.
 */
cpu_local_t *smp_current_cpu(void) {
    return cpu_local_get();
}

/*
 * Get per-CPU structure for a specific CPU ID.
 * Returns NULL if invalid or offline.
 */
cpu_local_t *smp_get_cpu(uint32_t cpu_id) {
    if (cpu_id >= SMP_MAX_CPUS)
        return NULL;
    return g_cpus[cpu_id];
}

/*
 * Register a per-CPU data block during early initialization.
 */
void smp_register_percpu(uint32_t cpu_id, cpu_local_t *pcpu) {
    if (cpu_id >= SMP_MAX_CPUS || pcpu == NULL)
        return;

    if (cpu_id >= g_cpu_count)
        g_cpu_count = cpu_id + 1;

    g_cpus[cpu_id] = pcpu;

    /* Set the per-CPU structure's self-pointer and CPU number */
    pcpu->self = (uint64_t)(uintptr_t)pcpu;
    pcpu->cpu_num = cpu_id;
}

/*
 * Query the state of a CPU.
 */
cpu_state_t smp_get_cpu_state(uint32_t cpu_id) {
    if (cpu_id >= SMP_MAX_CPUS)
        return CPU_STATE_OFFLINE;
    return g_cpu_states[cpu_id];
}

/*
 * Set the state of a CPU.
 */
void smp_set_cpu_state(uint32_t cpu_id, cpu_state_t state) {
    if (cpu_id >= SMP_MAX_CPUS)
        return;
    g_cpu_states[cpu_id] = state;
}

/*
 * Busy-wait using the ACPI PM timer when available; the fallback is only
 * used on platforms without a usable FADT and is intentionally crude.
 */
static void smp_delay_us(uint32_t us) {
    uint16_t port = acpi_pm_timer_port();

    if (port) {
        /* The PM timer ticks at 3.579545 MHz. The low 24 bits are valid on
         * every implementation; long delays are not used here. */
        uint32_t ticks = (us * 35795u) / 10000u;
        uint32_t start = inl(port) & 0x00FFFFFFu;

        while ((((inl(port) & 0x00FFFFFFu) - start) & 0x00FFFFFFu) < ticks)
            cpu_relax();
        return;
    }

    for (volatile uint64_t i = 0; i < (uint64_t)us * 1000u; i++)
        cpu_relax();
}

/*
 * The trampoline must live below 1 MiB, page-aligned, and clear of the EBDA
 * and the Multiboot2 blob. Frames below 1 MiB are permanently reserved by
 * phys_init(), so a candidate page cannot be handed out later. The reads use
 * the physmap rather than the low identity map so this does not depend on the
 * BSP still running on the boot PML4.
 */
static uint32_t smp_pick_trampoline_page(void) {
    static const uint32_t candidates[] = { 0x8000, 0x7000, 0x6000, 0x5000,
                                           0x4000 };
    uint64_t mb2 = kernel_get_mb2_ptr();
    uint64_t mb2_end = mb2 + 8;
    uint32_t ebda =
        (uint32_t)(*(volatile uint16_t *)phys_to_virt_kernel(0x040E)) << 4;

    if (mb2 && mb2 < 0x100000) {
        uint32_t total = *(volatile uint32_t *)phys_to_virt_kernel(mb2);

        /* Ignore an implausible total size; the header still has to be
         * avoided, which the initial mb2_end covers. */
        if (total >= 8 && total <= 0x100000)
            mb2_end = mb2 + total;
    }

    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        uint32_t base = candidates[i];
        uint32_t end = base + 0x1000;

        if (ebda && end > ebda)
            continue;
        if (mb2 && mb2 < 0x100000 && mb2 < end && mb2_end > base)
            continue;
        return base;
    }
    return 0;
}

/*
 * AP C entry point. The trampoline has already installed the master CR3 and
 * switched to long mode; this runs on the AP's own stack with interrupts
 * disabled.
 */
static void ap_entry(void *arg) {
    ap_context_t *ctx = (ap_context_t *)arg;
    uint32_t cpu = ctx->cpu;
    uint64_t token = ctx->token;
    cpu_local_t *pcpu = &g_ap_cpu[cpu];

    __asm__ volatile("cli");

    /* Replace the trampoline GDT and point TR at this CPU's TSS. */
    amd64_gdt_load_for_cpu(cpu);

    memset(pcpu, 0, sizeof(*pcpu));
    pcpu->self = (uint64_t)(uintptr_t)pcpu;
    pcpu->cpu_num = cpu;
    pcpu->apic_id = ctx->apic_id;

    amd64_cpu_set_gs_base((uint64_t)(uintptr_t)pcpu);
    amd64_cpu_set_kernel_gs_base((uint64_t)(uintptr_t)pcpu);

    idt_load();
    amd64_tss_set_rsp0_for_cpu(cpu, ctx->stack_top);

    /* SYSCALL MSRs are per-core; without this, syscall on an AP jumps to RIP 0. */
    amd64_syscall_init_percpu();

    if (apic_init_ap(ctx->uid) != 0 ||
        lapic_get_id() != ctx->apic_id) {
        ctx->status = AP_STATUS_FAILED;
        for (;;)
            __asm__ volatile("cli; hlt");
    }

    g_cpus[cpu] = pcpu;

    /*
     * Give this AP an idle context before it can be scheduled.  The BSP may
     * already be enqueueing work to this CPU as soon as the CPU state flips
     * to RUNNING, so the switch target must exist first.
     */
    struct process *idle = scheduler_ap_idle_init(
        cpu, g_ap_stack[cpu], AP_STACK_SIZE, ctx->cr3);
    if (!idle) {
        ctx->status = AP_STATUS_FAILED;
        for (;;)
            __asm__ volatile("cli; hlt");
    }
    pcpu->current_process = (uint64_t)(uintptr_t)idle;

    /*
     * Give this AP its own periodic tick.  The BSP already calibrated the
     * LAPIC timer at boot, so apic_timer_start() reuses that frequency;
     * it must never recalibrate here, since calibration spins on the PIT
     * and several APs starting at once would drive it concurrently.
     */
    if (apic_timer_get_hz() != 0) {
        if (apic_timer_start(pit_hz) != 0)
            com_printf(COM1_PORT,
                       "[SMP] cpu %u: LAPIC timer start failed\n", cpu);
    } else {
        com_printf(COM1_PORT,
                   "[SMP] cpu %u: no calibrated LAPIC timer; "
                   "AP will only reschedule on IPI\n", cpu);
    }

    __asm__ volatile("" ::: "memory");
    ctx->status = token;

    /*
     * Idle loop.  APs only receive work through their own runqueue; the
     * reschedule IPI wakes this loop, which then enters schedule() and
     * either picks a ready process or falls back to its idle context.
     * Scheduling from kernel mode is safe here: hlt holds no locks.
     */
    for (;;) {
        __asm__ volatile("cli" ::: "memory");

        if (__atomic_exchange_n(&pcpu->resched, 0, __ATOMIC_ACQ_REL) ||
            should_reschedule()) {
            schedule();
            continue;
        }

        /* Check for work with interrupts disabled, then use STI;HLT as one
         * sequence. An IPI arriving after the check stays pending until STI
         * and prevents HLT from losing the wakeup. */
        __asm__ volatile("sti; hlt" ::: "memory");
    }
}

static int smp_wait_started(ap_context_t *ctx, uint32_t timeout_us) {
    uint32_t waited = 0;

    while (waited < timeout_us) {
        if (ctx->status == ctx->token)
            return 1;
        if (ctx->status == AP_STATUS_FAILED)
            return -1;

        smp_delay_us(100);
        waited += 100;
    }
    return 0;
}

static uint64_t smp_read_cr0(void) {
    uint64_t value;
    __asm__ volatile("mov %%cr0, %0" : "=r"(value));
    return value;
}

static uint64_t smp_read_cr4(void) {
    uint64_t value;
    __asm__ volatile("mov %%cr4, %0" : "=r"(value));
    return value;
}

static uint64_t smp_read_xcr0(void) {
    uint32_t lo, hi;

    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return ((uint64_t)hi << 32) | lo;
}

static int smp_start_ap(uint32_t cpu, uint32_t uid, uint32_t apic_id) {
    ap_context_t *ctx = &g_ap_context[cpu];
    uint64_t stack_top = (uint64_t)(uintptr_t)(g_ap_stack[cpu] + AP_STACK_SIZE);
    ap_trampoline_params_t *params;
    uint64_t cr3 = paging_get_master_cr3() & ~0xFFFULL;
    uint64_t cr4 = smp_read_cr4() | CR4_PAE;
    uint64_t efer = rdmsr(MSR_IA32_EFER);
    uint8_t vector = (uint8_t)(g_trampoline_page >> 12);
    uint64_t irq_flags;
    int rc;

    if (!cr3 || cr3 > 0xFFFFFFFFULL) {
        com_write_string(COM1_PORT, "[SMP] master CR3 is not AP-reachable\n");
        return -1;
    }

    stack_top &= ~0xFULL;

    memset(ctx, 0, sizeof(*ctx));
    ctx->cpu = cpu;
    ctx->apic_id = apic_id;
    ctx->uid = uid;
    ctx->stack_top = stack_top;
    ctx->cr3 = cr3;
    ctx->token = ++g_ap_token;
    ctx->status = 0;

    params = (ap_trampoline_params_t *)phys_to_virt_kernel(
        g_trampoline_page + AP_TRAMPOLINE_PARAMS);
    /* LMA is read-only; LME and NXE must be set on the AP, and SCE keeps the
     * SYSCALL entry path usable if this CPU is later given user work. */
    efer &= ~EFER_LMA;
    efer |= EFER_LME | EFER_NXE | EFER_SCE;

    params->entry = (uint64_t)(uintptr_t)ap_entry;
    params->arg = (uint64_t)(uintptr_t)ctx;
    params->stack_top = stack_top;
    params->cr3 = cr3;
    params->cr0 = smp_read_cr0() & ~CR0_TS;
    params->cr4 = cr4;
    params->efer = efer;
    params->xcr0 = (cr4 & CR4_OSXSAVE) ? smp_read_xcr0() : 0;

    __asm__ volatile("mfence" ::: "memory");

    smp_set_cpu_state(cpu, CPU_STATE_INIT);

    /* Keep the BSP on this code path for the whole INIT/SIPI window; a
     * timer-driven context switch here would make the timeout meaningless. */
    irq_flags = irq_save();

    apic_send_init_ipi(apic_id, 1);
    smp_delay_us(10000);
    apic_send_init_ipi(apic_id, 0);
    smp_delay_us(200);
    apic_send_startup_ipi(apic_id, vector);

    rc = smp_wait_started(ctx, 100000);
    if (rc == 0) {
        /* A second SIPI covers an AP that was still finishing INIT. */
        apic_send_startup_ipi(apic_id, vector);
        rc = smp_wait_started(ctx, 100000);
    }

    irq_restore(irq_flags);

    if (rc != 1) {
        smp_set_cpu_state(cpu, CPU_STATE_OFFLINE);
        if (rc < 0)
            com_printf(COM1_PORT,
                       "[SMP] cpu %u (APIC %u) reported LAPIC init failure\n",
                       cpu, apic_id);
        else
            com_printf(COM1_PORT, "[SMP] cpu %u (APIC %u) did not start\n",
                       cpu, apic_id);
        return -1;
    }

    smp_set_cpu_state(cpu, CPU_STATE_RUNNING);
    g_cpu_count++;
    com_printf(COM1_PORT, "[SMP] cpu %u online (APIC %u, uid %u)\n", cpu,
               apic_id, uid);
    return 0;
}

void smp_init_aps(void) {
    const madt_info_t *info;
    size_t size;

    if (!apic_is_enabled()) {
        com_write_string(COM1_PORT,
                         "[SMP] APIC unavailable; staying uniprocessor\n");
        return;
    }

    info = madt_get_info();
    if (!info) {
        com_write_string(COM1_PORT, "[SMP] no MADT; staying uniprocessor\n");
        return;
    }

    size = (size_t)(ap_trampoline_end - ap_trampoline_start);
    if (size > AP_TRAMPOLINE_STACK) {
        com_printf(COM1_PORT, "[SMP] trampoline too large (%u bytes)\n",
                   (uint32_t)size);
        return;
    }

    g_trampoline_page = smp_pick_trampoline_page();
    if (!g_trampoline_page) {
        com_write_string(COM1_PORT, "[SMP] no free low page for trampoline\n");
        return;
    }

    memcpy(phys_to_virt_kernel(g_trampoline_page), ap_trampoline_start, size);
    memset(phys_to_virt_kernel(g_trampoline_page + AP_TRAMPOLINE_PARAMS), 0,
           AP_TRAMPOLINE_PARAM_SIZE);

    uint32_t bsp_id = apic_get_bsp_id();
    uint32_t cpu = 1;

    for (uint32_t i = 0; i < info->cpu_count && cpu < SMP_MAX_CPUS; i++) {
        const madt_cpu_t *entry = &info->cpus[i];

        if (!entry->enabled)
            continue;
        if (entry->apic_id == bsp_id)
            continue;
        if (entry->apic_id >= 0xFF) {
            com_printf(COM1_PORT,
                       "[SMP] APIC %u outside usable xAPIC range; skipped\n",
                       entry->apic_id);
            continue;
        }

        if (smp_start_ap(cpu, entry->uid, entry->apic_id) != 0) {
            /* The parameter block is shared by every attempt; do not reuse
             * a context that a late AP could still write to. */
            com_write_string(COM1_PORT,
                             "[SMP] stopping AP bring-up after failure\n");
            break;
        }
        cpu++;
    }

    com_printf(COM1_PORT, "[SMP] %u CPU(s) online\n", g_cpu_count);
}

void smp_reschedule_ipi(uint32_t cpu_id) {
    cpu_local_t *pcpu;

    if (cpu_id >= SMP_MAX_CPUS)
        return;

    pcpu = g_cpus[cpu_id];
    if (!pcpu || g_cpu_states[cpu_id] != CPU_STATE_RUNNING)
        return;

    if (kernel_debug_is_med())
        com_printf(COM1_PORT, "[SMP] send resched IPI cpu=%u -> cpu=%u\n",
                   (uint32_t)cpu_local_get()->cpu_num, cpu_id);

    /* Publish the request before raising the vector; the target clears it in
     * the handler. Stores are ordered, but the interrupt can be delivered
     * before a buffered store is observed, so drain it explicitly. */
    __atomic_store_n(&pcpu->resched, 1, __ATOMIC_RELEASE);
    __asm__ volatile("mfence" ::: "memory");
    apic_send_ipi((uint32_t)pcpu->apic_id, APIC_VECTOR_IPI_RESCHEDULE);
}

void smp_resched_dispatch(void) {
    cpu_local_t *pcpu = cpu_local_get();
    process_t *current_process = process_get_current();
    int interrupted_idle = current_process && current_process->pid == 0;

    if (pcpu && kernel_debug_is_med())
        com_printf(COM1_PORT,
                   "[SMP] received resched IPI cpu=%u current pid=%u state=%u\n",
                   (uint32_t)pcpu->cpu_num,
                   current_process ? current_process->pid : 0,
                   current_process ? (unsigned)current_process->state : 0);

    if (pcpu)
        __atomic_store_n(&pcpu->resched, 0, __ATOMIC_RELEASE);

    /* Kernel-mode returns do not pass through the user-mode preemption
     * path, so flag the current process explicitly; the AP idle loop and
     * the syscall/IRQ return paths consume it. */
    scheduler_mark_resched();
    apic_eoi();

    /* The generic IRQ return path deliberately avoids switching out of
     * arbitrary kernel code. An idle context holds no kernel locks, so it is
     * safe to dispatch queued work here instead of returning to HLT first. */
    if (interrupted_idle)
        schedule();
}
