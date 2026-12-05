// process_table.c - Process table, PID allocation, and per-PID lookup

#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/memory/kheap.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/rwlock.h"
#include "moduos/kernel/spinlock.h"
#include <stdint.h>

// ---------------------------------------------------------------------------
// Global state
// ---------------------------------------------------------------------------

process_t *process_table[MAX_PROCESSES];
volatile process_t *current = NULL;

static spinlock_t ptable_lock __attribute__((aligned(64)));
static uint8_t pid_reserved[MAX_PROCESSES];
uint32_t next_pid = 1;   // PID 0 reserved for idle; extern-declared in process_new.h

/* A zeroed FXSAVE area has MXCSR = 0, which unmasks every SSE FP
 * exception (mask bits are active-low). Ordinary FP results that are
 * merely inexact then raise #XM instead of just setting a status
 * flag. Real hardware enforces this; QEMU TCG's FPU emulation does
 * not, which is why this only surfaced under VMWare. Every new
 * process's saved state must start at the hardware POST default
 * (FCW = 0x037F, MXCSR = 0x1F80, all exceptions masked) rather than
 * all zero. */
/* Exported so execve() can reset FPU state to the same hardware
 * default when it reuses a process_t for a new image — see
 * process_new.h. */
void fpu_state_init_default(uint8_t *state) {
    *(uint16_t *)(state + 0)  = 0x037F; /* FCW */
    *(uint32_t *)(state + 24) = 0x1F80; /* MXCSR */
}

// ---------------------------------------------------------------------------
// Initialisation
// ---------------------------------------------------------------------------

void process_table_init(void) {
    spinlock_init(&ptable_lock);
    for (int i = 0; i < MAX_PROCESSES; i++)
        process_table[i] = NULL;
    memset(pid_reserved, 0, sizeof(pid_reserved));
    next_pid = 1;
    current  = NULL;
}

// process_table_compat_init() was a separate call in process_init_new.c;
// keep as a no-op so the call site compiles unchanged.
void process_table_compat_init(void) { /* merged into process_table_init() */ }

// ---------------------------------------------------------------------------
// PID allocation
// ---------------------------------------------------------------------------

// Scan for a free slot starting at next_pid, wrapping once.
// (legacy code disabled)

uint32_t process_alloc_pid(void) {
    uint64_t flags;
    spinlock_lock_irqsave(&ptable_lock, &flags);
    for (uint32_t count = 0; count < MAX_PROCESSES - 1; count++) {
        uint32_t pid = next_pid;
        next_pid = (next_pid + 1 < MAX_PROCESSES) ? next_pid + 1 : 1;
        if (pid == 0) continue;
        if (process_table[pid] == NULL && !pid_reserved[pid]) {
            pid_reserved[pid] = 1;
            spinlock_unlock_irqrestore(&ptable_lock, flags);
            return pid;
        }
    }
    spinlock_unlock_irqrestore(&ptable_lock, flags);
    return 0;   // table full
}

void process_release_pid(uint32_t pid) {
    if (pid == 0 || pid >= MAX_PROCESSES)
        return;
    uint64_t flags;
    spinlock_lock_irqsave(&ptable_lock, &flags);
    if (!process_table[pid])
        pid_reserved[pid] = 0;
    spinlock_unlock_irqrestore(&ptable_lock, flags);
}

// ---------------------------------------------------------------------------
// process_alloc / process_free / process_find
// ---------------------------------------------------------------------------

process_t *process_alloc(void) {
    uint64_t flags;
    spinlock_lock_irqsave(&ptable_lock, &flags);

    uint32_t pid = 0;
    for (uint32_t i = next_pid; i < MAX_PROCESSES; i++) {
        if (process_table[i] == NULL && !pid_reserved[i]) { pid = i; break; }
    }
    if (pid == 0) {
        for (uint32_t i = 1; i < next_pid; i++) {
            if (process_table[i] == NULL && !pid_reserved[i]) { pid = i; break; }
        }
    }
    if (pid == 0) {
        spinlock_unlock_irqrestore(&ptable_lock, flags);
        return NULL;
    }

    pid_reserved[pid] = 1;
    process_t *p = (process_t *)kmalloc(sizeof(process_t));
    if (!p) {
        pid_reserved[pid] = 0;
        spinlock_unlock_irqrestore(&ptable_lock, flags);
        return NULL;
    }
    
    extern int com_write_string(uint16_t, const char*);
    extern int com_write_hex64(uint16_t, uint64_t);
    com_write_string(0x3F8, "[PROC_ALLOC] Allocated process struct at 0x");
    com_write_hex64(0x3F8, (uint64_t)p);
    com_write_string(0x3F8, "\n");
    
    memset(p, 0, sizeof(process_t));

    memset(p->fpu_state, 0, 512);
    fpu_state_init_default(p->fpu_state);

    p->pid      = pid;
    p->refcount = 1;
    p->state    = PROCESS_STATE_EMBRYO;

    process_table[pid] = p;
    pid_reserved[pid] = 0;
    next_pid = (pid + 1 < MAX_PROCESSES) ? pid + 1 : 1;

    spinlock_unlock_irqrestore(&ptable_lock, flags);
    return p;
}

void process_free(process_t *p) {
    if (!p) return;

    uint64_t flags;
    spinlock_lock_irqsave(&ptable_lock, &flags);
    if (p->pid < MAX_PROCESSES && process_table[p->pid] == p) {
        process_table[p->pid] = NULL;
        pid_reserved[p->pid] = 0;
    }
    spinlock_unlock_irqrestore(&ptable_lock, flags);

    /* fpu_state is an embedded array inside process_t, not a separate
     * heap allocation — it's reclaimed by the kfree(p) below. Freeing
     * it here would hand the allocator an interior pointer instead of
     * a real block start. */
    if (p->kernel_stack) kfree(p->kernel_stack);

    if (p->argv) {
        for (int i = 0; i < p->argc; i++)
            if (p->argv[i]) kfree(p->argv[i]);
        kfree(p->argv);
    }
    if (p->envp) {
        for (int i = 0; p->envp[i]; i++)
            kfree(p->envp[i]);
        kfree(p->envp);
    }

    kfree(p);
}

void process_table_lock(void) {
    spinlock_lock(&ptable_lock);
}

void process_table_unlock(void) {
    spinlock_unlock(&ptable_lock);
}

void process_table_lock_irqsave(uint64_t *flags) {
    spinlock_lock_irqsave(&ptable_lock, flags);
}

void process_table_unlock_irqrestore(uint64_t flags) {
    spinlock_unlock_irqrestore(&ptable_lock, flags);
}

// O(1) PID lookup.
process_t *process_find(uint32_t pid) {
    if (pid >= MAX_PROCESSES) return NULL;
    uint64_t flags;
    spinlock_lock_irqsave(&ptable_lock, &flags);
    process_t *p = process_table[pid];
    spinlock_unlock_irqrestore(&ptable_lock, flags);
    return p;
}

// ---------------------------------------------------------------------------
// Registration (used by the old process_create_with_args path in process.c)
// ---------------------------------------------------------------------------

int process_register(process_t *proc) {
    if (!proc || proc->pid == 0 || proc->pid >= MAX_PROCESSES) return -1;
    uint64_t flags;
    spinlock_lock_irqsave(&ptable_lock, &flags);
    if (process_table[proc->pid] != NULL) {
        spinlock_unlock_irqrestore(&ptable_lock, flags);
        return -1;
    }
    process_table[proc->pid] = proc;
    pid_reserved[proc->pid] = 0;
    spinlock_unlock_irqrestore(&ptable_lock, flags);
    return 0;
}

int process_unregister(uint32_t pid) {
    if (pid >= MAX_PROCESSES) return -1;
    uint64_t flags;
    spinlock_lock_irqsave(&ptable_lock, &flags);
    if (!process_table[pid]) {
        spinlock_unlock_irqrestore(&ptable_lock, flags);
        return -1;
    }
    process_table[pid] = NULL;
    pid_reserved[pid] = 0;
    spinlock_unlock_irqrestore(&ptable_lock, flags);
    return 0;
}

// process_get_by_pid is a consistent alias for process_find used by legacy callers.
process_t *process_get_by_pid(uint32_t pid) {
    return process_find(pid);
}

process_t **get_process_table(void) {
    return (process_t **)process_table;
}

/* Initialize process subsystem: table and scheduler */
void process_subsystem_init(void) {
    process_table_init();
    /* scheduler_init is defined in scheduler.c */
    extern void scheduler_init(void);
    scheduler_init();
}
