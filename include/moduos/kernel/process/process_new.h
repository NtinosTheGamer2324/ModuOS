// process_new.h - Clean POSIX-compliant process management
// This will replace the old process.h once complete

#ifndef MODUOS_KERNEL_PROCESS_NEW_H
#define MODUOS_KERNEL_PROCESS_NEW_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "moduos/kernel/loader/dlinfo.h"
#include "moduos/kernel/process/signals.h"
#include "moduos/kernel/percpu.h"

// ---------------------------------------------------------------------------
// container_of — recover the enclosing struct from a member pointer.
// Used by scheduler.c to get process_t* from rbtree_node_t* without keeping
// a back-pointer inside the node struct.
// ---------------------------------------------------------------------------

#ifndef container_of
#define container_of(ptr, type, member) \
    ((type *)((char *)(ptr) - __builtin_offsetof(type, member)))
#endif

// ---------------------------------------------------------------------------
// Embedded scheduler node
//
// Lives inside process_t as the field 'sched_node'.  Embedding it here
// means scheduler.c never calls kzalloc/kfree in the scheduling hot path
// and there is no external sched_nodes[MAX_PROCESSES] index array that can
// go stale after a red-black tree rotation.
//
// Rules for users of this struct:
//   - Do NOT store a 'process_t *' back-pointer inside the node.
//     Use container_of(node_ptr, process_t, sched_node) instead.
//   - After removal from the tree, left/right/parent are NULLed by
//     rbtree_remove().  Do not read them outside the scheduler.
//   - Zero-init this struct (memset to 0) when a process_t is first
//     allocated so sched_node_in_tree() returns false before first enqueue.
// ---------------------------------------------------------------------------

typedef struct rbtree_node {
    struct rbtree_node *left;
    struct rbtree_node *right;
    struct rbtree_node *parent;
    bool                is_red;
    uint64_t            vruntime;
} rbtree_node_t;

// ---------------------------------------------------------------------------
// Process states (POSIX-style)
// ---------------------------------------------------------------------------

typedef enum {
    PROCESS_STATE_UNUSED = 0,
    PROCESS_STATE_EMBRYO,
    PROCESS_STATE_RUNNABLE,
    PROCESS_STATE_READY = PROCESS_STATE_RUNNABLE,
    PROCESS_STATE_RUNNING,
    PROCESS_STATE_SLEEPING,
    PROCESS_STATE_BLOCKED = PROCESS_STATE_SLEEPING,
    PROCESS_STATE_ZOMBIE,
    PROCESS_STATE_TERMINATED = PROCESS_STATE_ZOMBIE,
} process_state_t;

// ---------------------------------------------------------------------------
// CPU context (registers saved during context switch)
// ---------------------------------------------------------------------------

typedef struct {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t rbx;
    uint64_t rbp;
    uint64_t rip;
    uint64_t rsp;
    uint64_t rflags;
} cpu_context_t;

// ---------------------------------------------------------------------------
// Process descriptor
// ---------------------------------------------------------------------------

#define PROCESS_NAME_MAX 64
/* Per-process descriptor limit. The table holds pointers only; open file
 * descriptions are heap-allocated on demand, so the footprint is 8 KiB per
 * process regardless of how many descriptors are actually open. */
#define PROCESS_MAX_FDS  1024
#define PROCESS_MAX_PATH 256

struct fd_file;

typedef struct process {
    // Process identification
    uint32_t pid;
    uint32_t ppid;
    uint32_t pgid;
    uint32_t sid;
    uint32_t refcount;
    char     name[PROCESS_NAME_MAX];

    // User/Group IDs
    uint32_t uid;
    uint32_t gid;

    // State
    process_state_t state;
    int             exit_code;

    // Scheduling (CFS)
    //
    // sched_node is the embedded red-black tree node.  It replaces the old
    // sched_next/sched_prev linked-list fields and the separately heap-
    // allocated rbtree_node_t that was stored in sched_nodes[MAX_PROCESSES].
    //
    // Invariant: after process_create_with_args() returns, sched_node is
    // either zeroed (not in tree) or fully linked (in tree).  It is never
    // in a partially-linked state outside of a spinlock-protected section
    // inside scheduler.c.
    rbtree_node_t sched_node;   // embedded — DO NOT access outside scheduler.c

    uint64_t vruntime;
    uint64_t exec_start;
    int      nice;
    int      priority;
    uint32_t weight;
    int      cpu;   /* owning runqueue (CPU index, SMP) */
    uint64_t total_time;
    volatile int need_resched;
    /* 1 from the moment a CPU selects this task to run until context_switch_asm
     * has saved its registers and left its kernel stack. While set, no other
     * CPU may switch to it (steal/wake) and nobody may free it. */
    volatile int on_cpu;

    // CPU context
    cpu_context_t context;
    uint8_t fpu_state[512] __attribute__((aligned(16)));

    // Memory management
    uint64_t cr3;
    uint64_t page_table;
    void    *kernel_stack;
    uint64_t user_stack_top;
    uint64_t user_stack_low;
    uint64_t user_stack_limit;

    // User mode entry
    uint64_t entry_point;
    uint64_t user_sp;
    uint64_t user_rip;
    uint64_t user_rsp;
    void    *user_stack;

    // Memory regions
    uint64_t user_image_base;
    uint64_t user_image_end;
    uint64_t user_interp_end; // PT_LOAD span end; base is dl_info.interp_base
    uint64_t user_heap_base;
    uint64_t user_heap_end;
    uint64_t user_heap_limit;
    uint64_t user_mmap_base;
    uint64_t user_mmap_end;
    uint64_t user_mmap_limit;

    /* Filled by the kernel when the image has a PT_INTERP; see SYS_DLINFO. */
    dlinfo_t dl_info;

    // Flags
    int is_user;

    // Arguments
    int    argc;
    char **argv;
    char **envp;
    int    envc;

    // Filesystem
    char cwd[PROCESS_MAX_PATH];
    int  root_slot;
    int  current_slot;

    // File descriptors (owned and interpreted by src/fs/fd.c)
    struct fd_file *fd_table[PROCESS_MAX_FDS];
    int             fd_ready;   // stdio installed; see fd_proc_table()

    // Parent-child relationships
    struct process *parent;
    uint32_t        parent_pid;
    struct process *children;
    struct process *sibling_next;
    struct process *sibling_prev;

    // Wait / sleep
    void    *wait_channel;
    uint64_t sleep_ticks;

    // Signals
    uint64_t pending_signals;
    uint64_t blocked_signals;

    // Controlling terminal
    int controlling_tty;

    // Effective/saved IDs
    uint32_t euid;
    uint32_t egid;
    uint32_t suid;
    uint32_t sgid;

    signal_action_t signal_actions[64];
    bool signal_in_handler;
    bool signal_fault_active;
    bool signal_fault_reject_repeat;
    uint64_t signal_fault_vector;
    uint64_t signal_fault_address;
    uint64_t signal_fault_error;
    ucontext_t signal_fault_context;

    // -----------------------------------------------------------------------
    // Threads (see kernel/process/thread.c)
    //
    // A thread is a process_t that shares the address space, mm bookkeeping
    // (heap/mmap fields), file descriptors and environment of its thread-group
    // leader. The leader is the original process (pid == tgid). Non-leader
    // threads are NOT on the parent's children list; they are reaped by
    // thread_join()/detach or when the group finishes.
    // -----------------------------------------------------------------------
    uint32_t         tgid;           // thread group id; 0 for non-threaded procs
    struct process  *group_leader;   // NULL for leaders and ordinary processes
    volatile int     thread_extra;   // leader only: live NON-leader threads
    volatile int     group_exit;     // leader only: whole group is exiting
    int              group_status;   // leader only: status for group exit
    volatile int     group_hold;     // leader only: leader thread gone, final
                                     //   teardown still owed; not reapable
    int              thread_retval;  // thread only: value passed to thread_exit
    volatile int     thread_detached;
    uint64_t         fs_base;        // user TLS base (IA32_FS_BASE)

    // Kernel threads that execute FP/SSE code (e.g. the gpu3d worker).
    // fpu_user makes fpu_lazy.c treat the thread like a user process so its
    // registers are saved and restored instead of clobbering another task's
    // live FPU state. cpu_pinned keeps the scheduler from stealing the thread
    // to another CPU: lazy FPU ownership is per-CPU, and a migrated thread
    // would restore a stale fpu_state. Appended last: asm and the layout
    // asserts in process_init_new.c depend on earlier offsets.
    volatile int     fpu_user;
    volatile int     cpu_pinned;

    uint64_t         caps;           // capability bits, see security/cap.h

} process_t;

/* The process that owns the shared mm / fd table / environment. */
static inline process_t *process_group_leader(process_t *p) {
    return (p && p->group_leader) ? p->group_leader : p;
}

// ---------------------------------------------------------------------------
// Global process table
// ---------------------------------------------------------------------------

#define MAX_PROCESSES 256
extern process_t *process_table[MAX_PROCESSES];
extern uint32_t   next_pid;

// ---------------------------------------------------------------------------
// Process table management (process_table.c)
// ---------------------------------------------------------------------------

void       process_table_init(void);
process_t *process_alloc(void);
void       process_free(process_t *p);
process_t *process_find(uint32_t pid);

/* Serializes direct walks of process_table[] (scheduler tick's sleep
 * timeout scan) against process_alloc()/process_free() on other CPUs. */
void       process_table_lock(void);
void       process_table_unlock(void);
void       process_table_lock_irqsave(uint64_t *flags);
void       process_table_unlock_irqrestore(uint64_t flags);

/* Resets a 512-byte FXSAVE-format buffer to the hardware POST default
 * (FCW = 0x037F, MXCSR = 0x1F80, all FP exceptions masked). A zeroed
 * buffer instead unmasks every SSE exception and will #XM on the
 * first ordinary inexact result. Call whenever a process_t's
 * fpu_state must be reset without a fresh process_alloc() — notably
 * in execve(), which reuses the existing process_t. */
void fpu_state_init_default(uint8_t *state);

// ---------------------------------------------------------------------------
// Fork and exec
// ---------------------------------------------------------------------------

int do_fork(void);
int do_exec(const char *path, char **argv, char **envp);

// ---------------------------------------------------------------------------
// Exit and wait
// ---------------------------------------------------------------------------

typedef int pid_t;

void do_exit(int status);
int  do_wait(int *status);
int  do_waitpid(int32_t pid, int *status, int options);

// ---------------------------------------------------------------------------
// Scheduler (scheduler.c)
// ---------------------------------------------------------------------------

void     scheduler_init(void);
int      scheduler_is_enabled(void);
void     scheduler_add(process_t *p);
void     scheduler_remove(process_t *p);
void     schedule(void);
void     scheduler_tick(void);
int      should_reschedule(void);

// ---------------------------------------------------------------------------
// Context switching
// ---------------------------------------------------------------------------

void switch_to(process_t *prev, process_t *next);

// ---------------------------------------------------------------------------
// Current process
// ---------------------------------------------------------------------------

extern volatile process_t *current;

/* Defined in arch/AMD64/cpu.c.  Declared here so the per-CPU accessor can
 * live in this header without pulling in the full arch header. */
cpu_local_t *cpu_local_get(void);

/*
 * Every CPU has its own current process.  cpu_local->current_process is
 * authoritative wherever GS is set up; the global 'current' remains the
 * BSP's copy for early-boot code that runs before per-CPU state exists.
 */
static inline process_t *get_current(void) {
    cpu_local_t *pcpu = cpu_local_get();
    if (pcpu != NULL && pcpu->current_process != 0)
        return (process_t *)(uintptr_t)pcpu->current_process;
    return (process_t *)current;
}

uint64_t process_get_current_cr3(void);

static inline process_t *process_get_current(void) {
    return get_current();
}

// ---------------------------------------------------------------------------
// Sleep / wakeup / signals
// ---------------------------------------------------------------------------

void sleep_on(void *channel);
/* Caller may hold a condition lock; publishes sleep before releasing it. */
void scheduler_sleep_prepare(void *channel);
void wakeup(void *channel);
/* Caller holds the process table lock. */
void scheduler_wake_process_locked(process_t *target);
int  send_signal(uint32_t pid, int sig);

process_t *process_get_by_pid(uint32_t pid);

static inline void process_sleep(uint64_t ticks) {
    process_t *p = process_get_current();
    if (p) {
        /* The tick handler ignores sleepers with 0 ticks left, so a
         * zero-length sleep would block forever. */
        if (ticks == 0) { schedule(); return; }
        p->sleep_ticks = ticks;
        sleep_on((void *)(uintptr_t)p->pid);
    }
}

static inline void process_yield(void) {
    schedule();
}

static inline void process_kill(uint32_t pid) {
    send_signal(pid, 9);  // SIGKILL
}

void process_exit(int status);

// ---------------------------------------------------------------------------
// Process table management (process_table_compat.c)
// ---------------------------------------------------------------------------

uint32_t process_alloc_pid(void);
void     process_release_pid(uint32_t pid);
int      process_register(process_t *proc);
int      process_unregister(uint32_t pid);

// ---------------------------------------------------------------------------
// Process lifecycle (process.c)
// ---------------------------------------------------------------------------

void       process_destroy(process_t *proc);
void       process_free_user_memory(process_t *p);
process_t *process_create(const char *name, void (*entry_point)(void), int priority);
process_t *process_create_with_args(const char *name, void (*entry_point)(void),
                                    int priority, int argc, char **argv);
void       process_set_build_pml4(uint64_t *pml4_virt, uint64_t pml4_phys);
uint64_t  *process_get_build_pml4(void);

// ---------------------------------------------------------------------------
// Signals / init
// ---------------------------------------------------------------------------

void check_signals(void);
void process_management_init(void);
process_t *create_init_process(const char *path);
void process_wake(uint32_t pid);
void set_curproc(process_t *p);

#endif // MODUOS_KERNEL_PROCESS_NEW_H
