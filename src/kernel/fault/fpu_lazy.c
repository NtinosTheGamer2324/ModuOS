// #include "moduos/kernel/process/process.h"  // OLD
#include "moduos/kernel/process/process.h"
#include "moduos/kernel/percpu.h"
#include <stdint.h>

/* Lazy FPU switching support.
 * The live FPU state is per-CPU: each CPU owns at most one process's
 * registers at a time, and CR0.TS is a per-CPU control bit.
 */
static process_t *g_fpu_owner[SMP_MAX_CPUS];

static inline int fpu_cpu(void) {
    cpu_local_t *pcpu = cpu_local_get();
    if (!pcpu || pcpu->cpu_num >= SMP_MAX_CPUS)
        return 0;
    return (int)pcpu->cpu_num;
}

static inline void set_ts(void) {
    uint64_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 |= (1ULL << 3); /* TS */
    __asm__ volatile("mov %0, %%cr0" :: "r"(cr0) : "memory");
}

static inline void clear_ts(void) {
    __asm__ volatile("clts" ::: "memory");
}

void fpu_lazy_on_context_switch(process_t *next) {
    /* Only use lazy FPU switching for user processes and for kernel threads
     * that opted in with fpu_user (see process_t).
     * During kernel boot and in kernel threads, trapping (#NM) is dangerous because
     * many kernel routines (memcpy/printf) may use SSE, and the #NM handler itself
     * uses fxsave/fxrstor.
     */
    if (!next || !(next->is_user || next->fpu_user)) {
        clear_ts();
        return;
    }

    /* If next is the current owner, allow FPU instructions without trapping. */
    if (next == g_fpu_owner[fpu_cpu()]) {
        clear_ts();
    } else {
        set_ts();
    }
}

void fpu_lazy_on_process_exit(process_t *p) {
    if (!p)
        return;

    /* The process may have migrated since it last owned a live FPU
     * context, so clear every CPU's stale owner slot.  Only this CPU's
     * CR0.TS needs updating: the others will simply reload on their next
     * #NM instead of saving into a freed process_t. */
    int cpu = fpu_cpu();
    int owned_here = (g_fpu_owner[cpu] == p);

    for (int i = 0; i < SMP_MAX_CPUS; i++) {
        if (g_fpu_owner[i] == p)
            g_fpu_owner[i] = NULL;
    }

    if (owned_here)
        set_ts();
}

void fpu_lazy_handle_nm(void) {
    int cpu = fpu_cpu();
    process_t *cur = process_get_current();
    if (!cur || !(cur->is_user || cur->fpu_user)) {
        /* Kernel should not be running with TS set; just clear it and continue. */
        clear_ts();
        return;
    }

    /* Enable FPU for this task. */
    clear_ts();

    if (cur == g_fpu_owner[cpu]) {
        return;
    }

    /* Save old owner state (if any). */
    if (g_fpu_owner[cpu]) {
        __asm__ volatile("fxsave64 %0" : "=m"(g_fpu_owner[cpu]->fpu_state));
    }

    /* Restore current. */
    __asm__ volatile("fxrstor64 %0" :: "m"(cur->fpu_state));
    g_fpu_owner[cpu] = cur;
}
