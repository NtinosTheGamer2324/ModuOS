// scheduler.c - HTDS (Hybrid-Tree Decay Scheduler)
//
// vruntime-keyed red-black tree scheduler. Pick/insert/remove are all
// O(log N). The leftmost node (minimum vruntime) is found by walking left
// from the root on each pick rather than maintaining a stale cache pointer;
// this costs nothing extra because pick already pays O(log N) for removal.
//
// REFACTOR — embedded scheduler node
// -----------------------------------
// rbtree_node_t is now defined in process_new.h and embedded inside
// process_t as the field 'sched_node'.  This removes two classes of bug
// that were corrupting PID 2's page_table field:
//
//   1. kzalloc() inside rbtree_insert() could return a recycled heap block
//      that overlapped a live process_t, letting tree-pointer writes corrupt
//      arbitrary kernel data structures.
//
//   2. The sched_nodes[MAX_PROCESSES] index array could hold a stale pointer
//      after a rotation called sched_node_set() for only one of the affected
//      PIDs, making subsequent remove/insert see the wrong node address.
//
// With embedded nodes:
//   - No allocation or free ever touches the scheduling hot path.
//   - container_of() recovers the process_t* from a node pointer in O(1)
//     without any external array.
//   - Rotations never change a node's address, so the container_of result
//     is always correct regardless of how many times the tree rebalances.

#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/sqrm_internal.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/kernel/percpu.h"
#include "moduos/kernel/smp.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/memory/memory.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/memory/kheap.h"
#include "moduos/kernel/debug.h"
#include "moduos/arch/AMD64/interrupts/timer.h"
#include <stdint.h>
#include <stdbool.h>

extern process_t *process_table[MAX_PROCESSES];
extern process_t *process_find(uint32_t pid);
extern volatile process_t *current;
extern void set_curproc(process_t *p);
extern void switch_to(process_t *prev, process_t *next);
static void scheduler_timeout_wakeup(process_t *target);

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

#define NICE_0_WEIGHT         1024
#define MIN_GRANULARITY_NS    750000ULL
#define SCHED_WAKEUP_BONUS_NS 1000000ULL
#define TICK_NS               (1000000000ULL / (pit_hz ? pit_hz : 100u))

// Linux prio_to_weight[], indexed by (nice + 20).
static const uint32_t sched_weight_table[40] = {
    /* -20 */ 88761, 71755, 56483, 46273, 36291,
    /* -15 */ 29154, 23254, 18705, 14949, 11916,
    /* -10 */  9548,  7620,  6100,  4904,  3906,
    /*  -5 */  3121,  2501,  1991,  1586,  1277,
    /*   0 */  1024,   820,   655,   526,   423,
    /*   5 */   335,   272,   215,   172,   137,
    /*  10 */   110,    87,    70,    56,    45,
    /*  15 */    36,    29,    23,    18,    15,
};

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

// rbtree_node_t is declared in process_new.h (embedded in process_t).
// We only need the run-queue state here.  Each CPU owns its own subtree:
//   - root[cpu]      : red-black tree root for CPU 'cpu'
//   - min_vruntime[cpu] : floor vruntime for CPU 'cpu'
//   - nr_running[cpu]   : count of runnable processes on CPU 'cpu'
//
// clock_ticks stays global (shared wall-clock across all CPUs).
typedef struct {
    rbtree_node_t *root[SMP_MAX_CPUS];
    uint64_t       min_vruntime[SMP_MAX_CPUS];
    uint64_t       clock_ticks;
    uint32_t       nr_running[SMP_MAX_CPUS];
} sched_state_t;

// ---------------------------------------------------------------------------
// Globals
// ---------------------------------------------------------------------------

static spinlock_t    sched_lock __attribute__((aligned(64)));
static sched_state_t sched_state;
static int           sched_enabled = 0;

/* Tick at which each PID was last queued or picked (0 = never queued).
 * Used to catch READY tasks that are not getting any CPU time. */
static uint64_t      sched_last_run[MAX_PROCESSES];
#define SCHED_STARVE_TICKS 1000ULL
#define SCHED_REMOTE_SLICE_MS 10u

static inline void sched_mark_run(const process_t *p) {
    if (p->pid > 0 && p->pid < MAX_PROCESSES)
        sched_last_run[p->pid] = sched_state.clock_ticks + 1;
}

int scheduler_is_enabled(void) {
    return sched_enabled;
}

/* Per-AP idle context; index 0 is unused (the BSP has PID 0 in the table). */
static process_t    *g_ap_idle[SMP_MAX_CPUS];

static inline process_t *sched_ap_idle_process(int cpu) {
    if (cpu <= 0 || cpu >= SMP_MAX_CPUS)
        return NULL;
    return g_ap_idle[cpu];
}

/*
 * Target CPU selection for enqueue.
 *
 * Fresh processes stay on the CPU that created them. Their initial kernel
 * context can still be partway through a syscall or fork path, so publishing
 * that context to another CPU requires a cross-CPU handoff before its first
 * instruction is safe to run. Idle CPUs can take queued work through the
 * scheduler's locked steal path. A woken process keeps its last CPU.
 */
static uint32_t sched_pick_cpu(process_t *p, bool is_wakeup) {
    uint32_t ncpu = smp_cpu_count();
    if (ncpu == 0)
        ncpu = 1;
    if (ncpu > SMP_MAX_CPUS)
        ncpu = SMP_MAX_CPUS;

    if (is_wakeup && p->cpu >= 0 && (uint32_t)p->cpu < ncpu)
        return (uint32_t)p->cpu;

    cpu_local_t *pcpu = cpu_local_get();
    uint32_t cpu = pcpu ? (uint32_t)pcpu->cpu_num : 0;
    return cpu < ncpu ? cpu : 0;
}

// ---------------------------------------------------------------------------
// Node <-> process helpers
// ---------------------------------------------------------------------------

// Get the embedded scheduler node from a process pointer.
static inline rbtree_node_t *sched_node_of(process_t *p) {
    return &p->sched_node;
}

// Get the owning process from a node pointer using container_of.
// This replaces every old use of n->process.
static inline process_t *sched_proc_of(rbtree_node_t *n) {
    return container_of(n, process_t, sched_node);
}

// Is this process currently linked into the tree?
// A freshly removed node has all link fields NULLed, so this is O(1).
static inline bool sched_node_in_tree(process_t *p) {
    rbtree_node_t *n = sched_node_of(p);
    int cpu = p->cpu;
    if (cpu < 0 || cpu >= SMP_MAX_CPUS)
        cpu = 0;
    return (n->parent != NULL) || (sched_state.root[cpu] == n);
}

// ---------------------------------------------------------------------------
// Weight
// ---------------------------------------------------------------------------

static inline uint32_t sched_process_weight(process_t *p) {
    if (p->weight == 0) {
        int nice = p->nice;
        if (nice < -20) nice = -20;
        if (nice >  19) nice =  19;
        p->weight = sched_weight_table[nice + 20];
    }
    return p->weight;
}

uint32_t scheduler_nice_to_weight(int nice) {
    if (nice < -20) nice = -20;
    if (nice >  19) nice =  19;
    return sched_weight_table[nice + 20];
}

// ---------------------------------------------------------------------------
// Red-black tree — rotations
// (Identical to the original; rotations only touch node pointers so they
//  are correct with both heap-allocated and embedded nodes.)
// ---------------------------------------------------------------------------

static void rbtree_rotate_left(rbtree_node_t *n, int cpu) {
    rbtree_node_t *r = n->right;

    n->right = r->left;
    if (r->left)
        r->left->parent = n;

    r->parent = n->parent;
    if      (!n->parent)            sched_state.root[cpu]  = r;
    else if (n->parent->left == n)  n->parent->left   = r;
    else                            n->parent->right  = r;

    r->left   = n;
    n->parent = r;
}

static void rbtree_rotate_right(rbtree_node_t *n, int cpu) {
    rbtree_node_t *l = n->left;

    n->left = l->right;
    if (l->right)
        l->right->parent = n;

    l->parent = n->parent;
    if      (!n->parent)            sched_state.root[cpu]  = l;
    else if (n->parent->left == n)  n->parent->left   = l;
    else                            n->parent->right  = l;

    l->right  = n;
    n->parent = l;
}

// ---------------------------------------------------------------------------
// Red-black tree — insert fixup (CLRS)
// ---------------------------------------------------------------------------

static void rbtree_insert_fixup(rbtree_node_t *n, int cpu) {
    while (n->parent && n->parent->is_red) {
        rbtree_node_t *p  = n->parent;
        rbtree_node_t *gp = p->parent;

        if (p == gp->left) {
            rbtree_node_t *uncle = gp->right;
            if (uncle && uncle->is_red) {
                p->is_red     = false;
                uncle->is_red = false;
                gp->is_red    = true;
                n = gp;
            } else {
                if (n == p->right) {
                    n = p;
                    rbtree_rotate_left(n, cpu);
                    p  = n->parent;
                    gp = p->parent;
                }
                p->is_red  = false;
                gp->is_red = true;
                rbtree_rotate_right(gp, cpu);
            }
        } else {
            rbtree_node_t *uncle = gp->left;
            if (uncle && uncle->is_red) {
                p->is_red     = false;
                uncle->is_red = false;
                gp->is_red    = true;
                n = gp;
            } else {
                if (n == p->left) {
                    n = p;
                    rbtree_rotate_right(n, cpu);
                    p  = n->parent;
                    gp = p->parent;
                }
                p->is_red  = false;
                gp->is_red = true;
                rbtree_rotate_left(gp, cpu);
            }
        }
    }
    if (sched_state.root[cpu])
        sched_state.root[cpu]->is_red = false;
}

// ---------------------------------------------------------------------------
// Red-black tree — delete fixup (CLRS)
//
// x_parent is passed separately because x may be NULL (removed black leaf).
// ---------------------------------------------------------------------------

static void rbtree_remove_fixup(rbtree_node_t *x, rbtree_node_t *x_parent, int cpu) {
    while (x != sched_state.root[cpu] && (!x || !x->is_red)) {
        if (!x_parent)
            break;

        if (x == x_parent->left) {
            rbtree_node_t *w = x_parent->right;

            if (w && w->is_red) {
                w->is_red        = false;
                x_parent->is_red = true;
                rbtree_rotate_left(x_parent, cpu);
                w = x_parent->right;
            }

            if (!w) {
                x        = x_parent;
                x_parent = x->parent;
            } else if ((!w->left  || !w->left->is_red) &&
                       (!w->right || !w->right->is_red)) {
                w->is_red = true;
                x         = x_parent;
                x_parent  = x->parent;
            } else {
                if (!w->right || !w->right->is_red) {
                    if (w->left) w->left->is_red = false;
                    w->is_red = true;
                    rbtree_rotate_right(w, cpu);
                    w = x_parent->right;
                }
                w->is_red        = x_parent->is_red;
                x_parent->is_red = false;
                if (w->right) w->right->is_red = false;
                rbtree_rotate_left(x_parent, cpu);
                x = sched_state.root[cpu];
                break;
            }
        } else {
            rbtree_node_t *w = x_parent->left;

            if (w && w->is_red) {
                w->is_red        = false;
                x_parent->is_red = true;
                rbtree_rotate_right(x_parent, cpu);
                w = x_parent->left;
            }

            if (!w) {
                x        = x_parent;
                x_parent = x->parent;
            } else if ((!w->right || !w->right->is_red) &&
                       (!w->left  || !w->left->is_red)) {
                w->is_red = true;
                x         = x_parent;
                x_parent  = x->parent;
            } else {
                if (!w->left || !w->left->is_red) {
                    if (w->right) w->right->is_red = false;
                    w->is_red = true;
                    rbtree_rotate_left(w, cpu);
                    w = x_parent->left;
                }
                w->is_red        = x_parent->is_red;
                x_parent->is_red = false;
                if (w->left) w->left->is_red = false;
                rbtree_rotate_right(x_parent, cpu);
                x = sched_state.root[cpu];
                break;
            }
        }
    }
    if (x) x->is_red = false;
}

// ---------------------------------------------------------------------------
// Red-black tree — transplant
// ---------------------------------------------------------------------------

static void rbtree_transplant(rbtree_node_t *u, rbtree_node_t *v, int cpu) {
    if      (!u->parent)            sched_state.root[cpu]  = v;
    else if (u == u->parent->left)  u->parent->left   = v;
    else                            u->parent->right  = v;
    if (v) v->parent = u->parent;
}

// ---------------------------------------------------------------------------
// Red-black tree — insert
//
// Caller must hold sched_lock.
//
// No kzalloc: we use the node embedded in the process_t directly.
// All link fields are reset so a re-enqueued process starts clean.
// ---------------------------------------------------------------------------

static void rbtree_insert(process_t *p) {
    if (sched_node_in_tree(p))
        return;

    rbtree_node_t *n = sched_node_of(p);
    int cpu = p->cpu;
    if (cpu < 0 || cpu >= SMP_MAX_CPUS)
        cpu = 0;

    // Reset every link field — the process may have been in the tree before.
    n->left     = NULL;
    n->right    = NULL;
    n->parent   = NULL;
    n->is_red   = true;
    n->vruntime = p->vruntime;

    rbtree_node_t *parent = NULL;
    rbtree_node_t *cur    = sched_state.root[cpu];
    while (cur) {
        parent = cur;
        cur = (n->vruntime < cur->vruntime) ? cur->left : cur->right;
    }

    n->parent = parent;
    if (!parent) {
        sched_state.root[cpu] = n;
        n->is_red = false;
    } else if (n->vruntime < parent->vruntime) {
        parent->left = n;
        rbtree_insert_fixup(n, cpu);
    } else {
        parent->right = n;
        rbtree_insert_fixup(n, cpu);
    }

    sched_state.nr_running[cpu]++;
}

// ---------------------------------------------------------------------------
// Red-black tree — remove (CLRS)
//
// Caller must hold sched_lock.
//
// Key change from the old implementation:
//   The old two-child case called sched_node_set(y->process, y) because the
//   node was a separately allocated struct and "moving" the successor meant
//   copying it to the deleted node's address, changing its heap address.
//   The external sched_nodes[pid] array then had to be updated to point at
//   the new address — and that update was the source of the corruption: if
//   the index was wrong, the next insert/remove wrote tree pointers over an
//   unrelated process_t field (PID 2's page_table in the observed crash).
//
//   With embedded nodes the node's address is always &process->sched_node.
//   The CLRS two-child deletion copies only the *key* (vruntime) and the
//   color bit into the successor slot; it does NOT move the struct itself.
//   container_of() therefore always recovers the correct process_t* and
//   sched_node_set() is simply gone.
//
// After the CLRS deletion we NULL all link fields on z so that
// sched_node_in_tree() correctly returns false for this process until the
// next enqueue.
// ---------------------------------------------------------------------------

static void rbtree_remove(process_t *p) {
    if (!sched_node_in_tree(p))
        return;

    rbtree_node_t *z = sched_node_of(p);
    int cpu = p->cpu;
    if (cpu < 0 || cpu >= SMP_MAX_CPUS)
        cpu = 0;
    sched_state.nr_running[cpu]--;

    rbtree_node_t *y              = z;
    rbtree_node_t *x              = NULL;
    rbtree_node_t *x_parent       = NULL;
    bool           y_original_red = z->is_red;

    if (!z->left) {
        x        = z->right;
        x_parent = z->parent;
        rbtree_transplant(z, z->right, cpu);
    } else if (!z->right) {
        x        = z->left;
        x_parent = z->parent;
        rbtree_transplant(z, z->left, cpu);
    } else {
        // Find in-order successor (leftmost node in right subtree).
        y = z->right;
        while (y->left) y = y->left;

        y_original_red = y->is_red;
        x              = y->right;

        if (y->parent == z) {
            x_parent = y;
        } else {
            x_parent         = y->parent;
            rbtree_transplant(y, y->right, cpu);
            y->right         = z->right;
            y->right->parent = y;
        }

        rbtree_transplant(z, y, cpu);
        y->left         = z->left;
        y->left->parent = y;
        y->is_red       = z->is_red;

        // No sched_node_set() here — see block comment above.
        // container_of() always resolves to the correct process_t*
        // because the node is embedded at a fixed offset inside it.
    }

    if (!y_original_red)
        rbtree_remove_fixup(x, x_parent, cpu);

    // Mark node as "not in tree" by clearing all link fields.
    // sched_node_in_tree() tests these and will return false until
    // the process is re-inserted.
    z->left = z->right = z->parent = NULL;
    z->is_red = false;
    // No kfree — the node is part of the process_t heap allocation.
}

// ---------------------------------------------------------------------------
// min_vruntime — kept monotonically non-decreasing
// ---------------------------------------------------------------------------

static void sched_update_min_vruntime(int cpu) {
    rbtree_node_t *n = sched_state.root[cpu];
    if (!n)
        return;
    while (n->left) n = n->left;
    if (n->vruntime > sched_state.min_vruntime[cpu])
        sched_state.min_vruntime[cpu] = n->vruntime;
}

// ---------------------------------------------------------------------------
// vruntime accounting
// ---------------------------------------------------------------------------

static void sched_update_curr(process_t *p, uint64_t delta_ns, int cpu) {
    p->vruntime += (delta_ns * NICE_0_WEIGHT) / sched_process_weight(p);
    sched_update_min_vruntime(cpu);
}

// ---------------------------------------------------------------------------
// Enqueue / dequeue
//
// Per-CPU runqueues: each CPU owns its own subtree of the HTDS tree.
// The target CPU is derived from the caller's per-CPU struct on enqueue
// (the CPU that will run the process), and from p->cpu on dequeue.
// ---------------------------------------------------------------------------

static void enqueue_process(process_t *p, bool is_wakeup) {
    uint64_t flags;
    cpu_local_t *pcpu = cpu_local_get();
    int self_cpu = pcpu ? (int)pcpu->cpu_num : 0;
    if (self_cpu < 0 || self_cpu >= SMP_MAX_CPUS)
        self_cpu = 0;

    int target = (int)sched_pick_cpu(p, is_wakeup);
    if (target < 0 || target >= SMP_MAX_CPUS)
        target = 0;

    spinlock_lock_irqsave(&sched_lock, &flags);

    if (p->state == PROCESS_STATE_ZOMBIE ||
        p->state == PROCESS_STATE_TERMINATED) {
        spinlock_unlock_irqrestore(&sched_lock, flags);
        return;
    }

    /* Two CPUs can wake the same sleeper at once (futex wake + timeout tick,
     * two wakers, ...). The loser must not touch the node: rewriting p->cpu
     * or vruntime of a process that is already queued makes the later
     * rbtree_remove() operate on the wrong CPU's tree and corrupts it. A
     * READY process is accepted here only for recovery when it has no node. */
    if (sched_node_in_tree(p) ||
        (is_wakeup && p->state != PROCESS_STATE_SLEEPING &&
         p->state != PROCESS_STATE_READY)) {
        spinlock_unlock_irqrestore(&sched_lock, flags);
        return;
    }

    sched_process_weight(p);

    p->cpu = target;

    // Floor from the target CPU's subtree; the wakeup bonus is per-CPU
    // because each CPU runs its own tick stream.
    uint64_t floor = sched_state.min_vruntime[target];
    if (is_wakeup && floor >= SCHED_WAKEUP_BONUS_NS)
        floor -= SCHED_WAKEUP_BONUS_NS;

    if (p->vruntime < floor)
        p->vruntime = floor;

    rbtree_insert(p);
    p->state = PROCESS_STATE_READY;
    sched_mark_run(p);

    spinlock_unlock_irqrestore(&sched_lock, flags);

    /* If the process landed on another CPU, kick it out of hlt so it picks
     * the new work up immediately instead of waiting for its next tick.
     * For local enqueues the caller's own context may be the process that
     * should yield; flag it here so the idle loop and the IRQ/syscall
     * return paths notice even when the enqueue happened in kernel mode. */
    if (target != self_cpu) {
        if (p->pid >= 12 && kernel_debug_is_med())
            com_printf(COM1_PORT,
                       "[SCHED] enqueue pid=%u cpu=%d target=%d\n",
                       p->pid, self_cpu, target);
        smp_reschedule_ipi((uint32_t)target);
    } else {
        scheduler_mark_resched();
    }
}

static void dequeue_process(process_t *p) {
    uint64_t flags;

    spinlock_lock_irqsave(&sched_lock, &flags);
    rbtree_remove(p);
    spinlock_unlock_irqrestore(&sched_lock, flags);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void scheduler_init(void) {
    spinlock_init(&sched_lock);
    for (int i = 0; i < SMP_MAX_CPUS; i++) {
        sched_state.root[i]        = NULL;
        sched_state.min_vruntime[i] = 0;
        sched_state.nr_running[i]   = 0;
    }
    sched_state.clock_ticks  = 0;
    sched_enabled            = 1;
    com_write_string(COM1_PORT,
        "[SCHED] HTDS (Red-Black Tree Decay Scheduler) initialized [on_cpu handoff v3 + stall detector]\n");
}

void scheduler_add_process(process_t *p) {
    if (p) enqueue_process(p, false);
}

void scheduler_remove_process(process_t *p) {
    if (!p)
        return;
    dequeue_process(p);
    if (p->pid > 0 && p->pid < MAX_PROCESSES)
        sched_last_run[p->pid] = 0;
}

/*
 * Create the idle context an AP switches back to when its runqueue drains.
 * The process is not registered in process_table[] (PID 0 belongs to the
 * BSP idle); it exists only as a switch target and as the per-CPU current.
 */
process_t *scheduler_ap_idle_init(uint32_t cpu_id, void *kernel_stack,
                                  uint64_t stack_size, uint64_t cr3) {
    if (cpu_id == 0 || cpu_id >= SMP_MAX_CPUS)
        return NULL;
    if (g_ap_idle[cpu_id])
        return g_ap_idle[cpu_id];

    process_t *p = (process_t *)kzalloc(sizeof(process_t));
    if (!p)
        return NULL;

    p->pid             = 0;
    p->cpu             = (int)cpu_id;
    p->state           = PROCESS_STATE_RUNNING;
    p->kernel_stack    = kernel_stack;
    p->cr3             = cr3;
    p->page_table      = cr3;
    p->nice            = 0;
    p->weight          = NICE_0_WEIGHT;
    p->context.rsp     = (uint64_t)(uintptr_t)kernel_stack + stack_size;
    p->context.rflags  = 0x202;
    strncpy(p->name, "ap-idle", PROCESS_NAME_MAX - 1);
    fpu_state_init_default(p->fpu_state);

    g_ap_idle[cpu_id] = p;
    return p;
}

/*
 * Mark the calling CPU's current process for preemption.  Used by the
 * reschedule IPI handler; the actual switch happens either on the IRQ
 * return path (user mode) or in the AP idle loop (kernel mode).
 */
void scheduler_mark_resched(void) {
    process_t *p = get_current();
    if (p)
        p->need_resched = 1;
}

static void sched_kick_cpu(int cpu) {
    cpu_local_t *pcpu = cpu_local_get();
    int self_cpu = pcpu ? (int)pcpu->cpu_num : 0;
    if (cpu < 0 || cpu >= SMP_MAX_CPUS)
        return;
    if (cpu == self_cpu)
        scheduler_mark_resched();
    else
        smp_reschedule_ipi((uint32_t)cpu);
}

// Legacy names referenced by exit_new.c and signals_new.c.
void scheduler_add(process_t *p)    { scheduler_add_process(p); }
void scheduler_remove(process_t *p) { scheduler_remove_process(p); }

uint64_t scheduler_get_min_vruntime(void) {
    int cpu = (int)cpu_local_get()->cpu_num;
    if (cpu < 0 || cpu >= SMP_MAX_CPUS) cpu = 0;
    return sched_state.min_vruntime[cpu];
}
uint64_t scheduler_get_clock_ticks(void)  { return sched_state.clock_ticks;  }
uint32_t scheduler_get_nr_running(void) {
    int cpu = (int)cpu_local_get()->cpu_num;
    if (cpu < 0 || cpu >= SMP_MAX_CPUS) cpu = 0;
    return sched_state.nr_running[cpu];
}

// ---------------------------------------------------------------------------
// Debug
// ---------------------------------------------------------------------------

// Minimal decimal formatter — avoids a printf dependency in the kernel COM path.
static void com_write_u64(uint64_t v) {
    char buf[21];
    int  i = 20;
    buf[i] = '\0';
    if (v == 0) {
        buf[--i] = '0';
    } else {
        while (v) {
            buf[--i] = '0' + (v % 10);
            v /= 10;
        }
    }
    com_write_string(COM1_PORT, buf + i);
}

static void rbtree_print_inorder(const rbtree_node_t *n) {
    if (!n) return;
    rbtree_print_inorder(n->left);
    process_t *p = sched_proc_of((rbtree_node_t *)n);
    com_write_string(COM1_PORT, "  pid=");
    com_write_u64(p->pid);
    com_write_string(COM1_PORT, " vrt=");
    com_write_u64(n->vruntime);
    com_write_string(COM1_PORT, " state=");
    com_write_u64(p->state);
    com_write_string(COM1_PORT, " name=");
    com_write_string(COM1_PORT, p->name ? p->name : "?");
    com_write_string(COM1_PORT, n->is_red ? " RED\n" : " BLK\n");
    rbtree_print_inorder(n->right);
}

void debug_print_ready_queue(void) {
    uint64_t flags;
    int cpu = (int)cpu_local_get()->cpu_num;
    if (cpu < 0 || cpu >= SMP_MAX_CPUS) cpu = 0;
    com_write_string(COM1_PORT, "[SCHED] Queue (vruntime order):\n");
    spinlock_lock_irqsave(&sched_lock, &flags);
    rbtree_print_inorder(sched_state.root[cpu]);
    spinlock_unlock_irqrestore(&sched_lock, flags);
    com_write_string(COM1_PORT, "[SCHED] ---\n");
}

// ---------------------------------------------------------------------------
// schedule()
//
// The re-enqueue of prev and the pick of next happen under one lock
// acquisition so there is never a window where prev is both in the tree
// and selected as next.
// ---------------------------------------------------------------------------

static rbtree_node_t *sched_rb_next(rbtree_node_t *n);
/* ---- stall detector -------------------------------------------------------
 * sched_last_pick[cpu] is the global tick of the last schedule() on that CPU;
 * sched_tick_seen[cpu] counts that CPU's own timer ticks.  Any CPU's tick
 * checks all CPUs: if one has queued work but has not run schedule() for
 * ~6 s, dump what it is running and what is in its queue.  tick_seen
 * advancing tells "CPU alive but never schedules"; not advancing tells
 * "CPU stuck with interrupts off".  Output is rate limited.
 */
static volatile uint64_t sched_last_pick[SMP_MAX_CPUS];
static volatile uint64_t sched_tick_seen[SMP_MAX_CPUS];
static uint64_t          sched_stall_last_report[SMP_MAX_CPUS];
static uint64_t          sched_stall_prev_seen[SMP_MAX_CPUS];

static void sched_dump_queue_locked(int cpu) {
    int shown = 0;
    rbtree_node_t *n = sched_state.root[cpu];
    if (n)
        while (n->left)
            n = n->left;
    for (; n && shown < 12; n = sched_rb_next(n), shown++) {
        process_t *c = sched_proc_of(n);
        com_printf(COM1_PORT,
                   "    rq%d: pid=%u state=%u on_cpu=%d vrt=%llu cpu=%d\n",
                   cpu, c->pid, (unsigned)c->state, c->on_cpu,
                   (unsigned long long)n->vruntime, c->cpu);
    }
}

static void sched_stall_check(int self_cpu) {
    uint32_t ncpu = smp_cpu_count();
    if (ncpu > SMP_MAX_CPUS) ncpu = SMP_MAX_CPUS;
    uint64_t now = sched_state.clock_ticks;
    for (uint32_t i = 0; i < ncpu; i++) {
        if (now - sched_last_pick[i] < 600) continue;
        if (now - sched_stall_last_report[i] < 600) continue;
        if (sched_state.nr_running[i] == 0) continue;
        sched_stall_last_report[i] = now;

        cpu_local_t *pc = smp_get_cpu(i);
        process_t *cur = pc ? (process_t *)(uintptr_t)pc->current_process : NULL;
        uint64_t seen = sched_tick_seen[i];
        com_printf(COM1_PORT,
            "\n[STALL] cpu=%u (seen by cpu %d) no schedule() for %llu ticks; "
            "cur pid=%u state=%u on_cpu=%d need_resched=%d nr_running=%u "
            "own_ticks=%llu (+%llu since last report)\n",
            i, self_cpu, (unsigned long long)(now - sched_last_pick[i]),
            cur ? cur->pid : 0, cur ? (unsigned)cur->state : 0,
            cur ? cur->on_cpu : -1, cur ? cur->need_resched : -1,
            sched_state.nr_running[i],
            (unsigned long long)seen,
            (unsigned long long)(seen - sched_stall_prev_seen[i]));
        sched_stall_prev_seen[i] = seen;
        uint64_t fl;
        spinlock_lock_irqsave(&sched_lock, &fl);
        sched_dump_queue_locked((int)i);
        spinlock_unlock_irqrestore(&sched_lock, fl);
    }
}

/* In-order successor of a node in a CPU's runqueue tree. */
static rbtree_node_t *sched_rb_next(rbtree_node_t *n) {
    if (n->right) {
        n = n->right;
        while (n->left)
            n = n->left;
        return n;
    }
    while (n->parent && n == n->parent->right)
        n = n->parent;
    return n->parent;
}

/*
 * Leftmost task of 'cpu's queue that is safe to switch to.  A queued task
 * with on_cpu set is still finishing its switch-out on another CPU (its
 * context is not saved yet), so it must be skipped, not run.  'self' is the
 * caller's own prev: it is on_cpu by definition but picking it just means
 * "keep running", which needs no switch.  *busy is set when something was
 * skipped so the caller can retry soon.  Caller holds sched_lock.
 */
static process_t *sched_pick_runnable(int cpu, process_t *self, int *busy,
                                      int stealing) {
    rbtree_node_t *n = sched_state.root[cpu];
    if (!n)
        return NULL;
    while (n->left)
        n = n->left;
    for (; n; n = sched_rb_next(n)) {
        process_t *c = sched_proc_of(n);
        /* Pinned tasks (live per-CPU FPU state) never leave their CPU. */
        if (stealing && c->cpu_pinned)
            continue;
        if (c == self || !__atomic_load_n(&c->on_cpu, __ATOMIC_ACQUIRE))
            return c;
        *busy = 1;
    }
    return NULL;
}

/* Safety net: a queued task that has not run for SCHED_STARVE_TICKS goes
 * next, whatever its vruntime says.  Caller holds sched_lock. */
static process_t *sched_pick_starved(int cpu, process_t *self) {
    rbtree_node_t *n = sched_state.root[cpu];
    if (!n)
        return NULL;
    while (n->left)
        n = n->left;
    for (; n; n = sched_rb_next(n)) {
        process_t *c = sched_proc_of(n);
        if (c != self && __atomic_load_n(&c->on_cpu, __ATOMIC_ACQUIRE))
            continue;
        if (c->pid == 0 || c->pid >= MAX_PROCESSES || !sched_last_run[c->pid])
            continue;
        if (sched_state.clock_ticks + 1 - sched_last_run[c->pid] >
            SCHED_STARVE_TICKS)
            return c;
    }
    return NULL;
}

static uint64_t last_sched_dump_ms = 0;
static uint64_t last_sched_dump_tick = 0;  /* add with other globals */

void schedule(void) {
    if (!sched_enabled)
        return;

    /* Run the whole pick + switch with IRQs off regardless of the caller's
     * IF.  Syscalls now run with IF=1, so a timer tick must not land between
     * 'pcpu->current_process = next' and switch_to().  The saved flags are
     * restored when this context is resumed (or on the no-switch path). */
    uint64_t sched_irq_flags = irq_save();

    // Per-CPU runqueue: pick from this CPU's own subtree.
    cpu_local_t *pcpu = cpu_local_get();
    int cpu = pcpu ? (int)pcpu->cpu_num : 0;
    if (cpu < 0 || cpu >= SMP_MAX_CPUS)
        cpu = 0;

    process_t *prev = get_current();
    process_t *next = NULL;

    sched_last_pick[cpu] = sched_state.clock_ticks;

    if (prev)
        prev->need_resched = 0;

    uint64_t sched_flags;
    spinlock_lock_irqsave(&sched_lock, &sched_flags);

    if (prev && prev->pid != 0 && prev->state == PROCESS_STATE_RUNNING) {
        /* A running process is not in any tree; if it is executing here it
         * belongs to this CPU's runqueue from now on. */
        prev->cpu = cpu;

        if (prev->vruntime < sched_state.min_vruntime[cpu])
            prev->vruntime = sched_state.min_vruntime[cpu];

        /*
         * A voluntary yield (as opposed to a tick-driven preemption) has
         * earned no measurable vruntime since prev was last selected --
         * sched_update_curr() only runs on the 1 kHz tick, so two
         * processes that both yield faster than that tick sit at exactly
         * equal vruntime forever. rbtree_insert()'s tie-break sends an
         * equal-key newcomer to the right of whatever's already resident,
         * so prev would never win leftmost again: every yield() from
         * either side becomes a guaranteed switch_to(), even though
         * neither side did any real work. Charge a minimum granularity's
         * worth of vruntime on voluntary yield so prev can't be
         * immediately re-preempted by the process it just gave way to --
         * it still cooperates (moves behind anyone with real waiting
         * time), it just can't thrash at unbounded frequency against a
         * peer at the same vruntime.
         */
        prev->vruntime += (MIN_GRANULARITY_NS * NICE_0_WEIGHT) /
                           sched_process_weight(prev);

        rbtree_insert(prev);
        prev->state = PROCESS_STATE_READY;
        sched_mark_run(prev);
    }

    /* ── QUEUE DUMP every 2 seconds (2000 ticks at 1kHz) ─────────────── */
    /* Only spam COM when debug is at max (KDBG_ON) — med/off stay quiet. */
    if (kernel_debug_is_on() &&
        sched_state.clock_ticks - last_sched_dump_tick >= 2000) {
        last_sched_dump_tick = sched_state.clock_ticks;
        com_write_string(COM1_PORT, "[SCHED] queue (cpu=");
        char cbuf[12]; itoa(cpu, cbuf, 10);
        com_write_string(COM1_PORT, cbuf);
        com_write_string(COM1_PORT, " nr=");
        char nbuf[16]; itoa((int)sched_state.nr_running[cpu], nbuf, 10);
        com_write_string(COM1_PORT, nbuf);
        com_write_string(COM1_PORT, ") min_vrt=");
        com_write_u64(sched_state.min_vruntime[cpu]);
        com_write_string(COM1_PORT, ":\n");
        rbtree_print_inorder(sched_state.root[cpu]);
        com_write_string(COM1_PORT, "[SCHED] ---\n");
    }
    /* ───────────────────────────────────────────────────────────────────── */

    int busy_skipped = 0;
    int starved = 0;
    uint64_t starved_vrt = 0;
    uint64_t local_min = sched_state.min_vruntime[cpu];
    next = sched_pick_starved(cpu, prev);
    if (next) {
        starved = 1;
        starved_vrt = next->vruntime;
        rbtree_remove(next);
        next->vruntime = local_min;   /* bring it back in line with its peers */
    } else {
        next = sched_pick_runnable(cpu, prev, &busy_skipped, 0);
        if (next)
            rbtree_remove(next);
    }

    /* A CPU with no local work steals the least-run task from the busiest
     * online queue. The global scheduler lock makes the migration atomic. */
    if (!next) {
        uint32_t ncpu = smp_cpu_count();
        if (ncpu > SMP_MAX_CPUS)
            ncpu = SMP_MAX_CPUS;
        int donor = -1;
        for (uint32_t i = 0; i < ncpu; i++) {
            if ((int)i == cpu)
                continue;
            if (donor < 0 || sched_state.nr_running[i] >
                              sched_state.nr_running[donor])
                donor = (int)i;
        }
        if (donor >= 0 && sched_state.nr_running[donor] > 0) {
            next = sched_pick_runnable(donor, NULL, &busy_skipped, 1);
            if (next) {
                rbtree_remove(next);
                next->cpu = cpu;
                /* vruntime only means something relative to its own queue.
                 * Carry over the task's lead on the donor queue, not the
                 * absolute value: a CPU full of yielding tasks runs far
                 * ahead, and a task keeping that number here would sit
                 * READY behind every local task more or less forever. */
                uint64_t lead = 0;
                if (next->vruntime > sched_state.min_vruntime[donor])
                    lead = next->vruntime - sched_state.min_vruntime[donor];
                if (lead > 4 * MIN_GRANULARITY_NS)
                    lead = 4 * MIN_GRANULARITY_NS;
                next->vruntime = sched_state.min_vruntime[cpu] + lead;
            }
        }
    }

    /* Claim the pick before dropping the lock, so it is never visible as
     * "READY, off CPU and in no queue". */
    if (next) {
        next->state = PROCESS_STATE_RUNNING;
        __atomic_store_n(&next->on_cpu, 1, __ATOMIC_RELEASE);
        sched_mark_run(next);
    }

    spinlock_unlock_irqrestore(&sched_lock, sched_flags);

    if (starved)
        com_printf(COM1_PORT,
                   "[SCHED] STARVED pid=%u cpu=%d vrt=%llu min=%llu\n",
                   next->pid, cpu, (unsigned long long)starved_vrt,
                   (unsigned long long)local_min);

    if (!next) {
        if (cpu == 0)
            next = process_find(0);           /* BSP idle */
        else
            next = sched_ap_idle_process(cpu);  /* AP idle */
    }

    if (cpu == 0 && next && next->pid >= 12 && kernel_debug_is_on())
        com_printf(COM1_PORT, "[SCHED] cpu=0 selected pid=%u from prev=%u\n",
                   next->pid, prev ? prev->pid : 0);

    if (next) {
        next->state        = PROCESS_STATE_RUNNING;
        next->need_resched = 0;
        /* Claimed by this CPU; released by context_switch_asm of the switch
         * that eventually takes it off the CPU again. */
        __atomic_store_n(&next->on_cpu, 1, __ATOMIC_RELEASE);
        /* Something was runnable but still mid-switch on another CPU.  Idle
         * loops only re-enter schedule() when need_resched is set, so ask
         * for another pass instead of sleeping until the next IPI. */
        if (busy_skipped && next->pid == 0)
            next->need_resched = 1;
    }

    if (prev != next && next) {
        if (pcpu)
            pcpu->current_process = (uint64_t)(uintptr_t)next;
        /* Keep the legacy global pointing at the BSP's process. */
        if (cpu == 0)
            current = next;
        switch_to(prev, next);
    }
    irq_restore(sched_irq_flags);
}

// ---------------------------------------------------------------------------
// scheduler_tick() — timer IRQ, ~1 kHz
// ---------------------------------------------------------------------------

void scheduler_tick(void) {
    if (!sched_enabled)
        return;

    cpu_local_t *pcpu = cpu_local_get();
    int cpu = pcpu ? (int)pcpu->cpu_num : 0;
    if (cpu < 0 || cpu >= SMP_MAX_CPUS)
        cpu = 0;

    if (cpu == 0)
        sqrm_irq_completion_drain();

    process_t *p = get_current();
    __atomic_fetch_add(&sched_state.clock_ticks, 1, __ATOMIC_RELAXED);
    sched_tick_seen[cpu]++;
    sched_stall_check(cpu);

    if (!p)
        return;

    uint64_t flags;
    spinlock_lock_irqsave(&sched_lock, &flags);
    sched_update_curr(p, TICK_NS, cpu);
    int overran = (p->pid != 0) &&
                  (p->vruntime >
                   sched_state.min_vruntime[cpu] + MIN_GRANULARITY_NS);
    spinlock_unlock_irqrestore(&sched_lock, flags);

    /* Idle contexts (PID 0) carry vruntime like any other process but only
     * run when the runqueue is empty; flagging them would make them enter
     * schedule() on every tick for no reason.  enqueue_process() marks idle
     * explicitly when real work arrives. */
    if (overran)
        p->need_resched = 1;

    /*
     * Sleep timeouts are driven from one CPU only.  sleep_ticks is a global
     * field per process, so letting every CPU decrement it would make sleeps
     * expire N times too fast.  CPU 0 owns the wall clock, as it did before
     * APs started scheduling.  Holding the process table lock keeps a
     * concurrent exit on another CPU from freeing an entry mid-scan.
     */
    if (cpu != 0)
        return;

    /* Only CPU 0 gets here, inside the timer IRQ (IF=0): one static buffer
     * is enough and keeps 2 KB off the IRQ stack. */
    static process_t *expired_processes[MAX_PROCESSES];
    size_t expired_count = 0;
    uint64_t table_flags, sleep_flags;
    static uint64_t last_remote_resched[SMP_MAX_CPUS];
    uint32_t remote_resched_mask = 0;
    /* Once a second, also look for READY tasks that fell out of every queue. */
    static uint64_t next_lost_check;
    static uint8_t  lost_seen[MAX_PROCESSES];
    int check_lost = sched_state.clock_ticks >= next_lost_check;
    if (check_lost)
        next_lost_check = sched_state.clock_ticks + SCHED_STARVE_TICKS;
    uint32_t rescued = 0;
    uint64_t rescued_cpus = 0;
    uint32_t ncpu = smp_cpu_count();
    if (ncpu == 0)
        ncpu = 1;
    if (ncpu > SMP_MAX_CPUS)
        ncpu = SMP_MAX_CPUS;
    uint64_t remote_interval = ((uint64_t)pit_hz *
                                SCHED_REMOTE_SLICE_MS + 999u) / 1000u;
    if (remote_interval == 0)
        remote_interval = 1;
    uint64_t bsp_tick = sched_tick_seen[0];

    process_table_lock_irqsave(&table_flags);
    spinlock_lock_irqsave(&sched_lock, &sleep_flags);
    /* APs without a calibrated LAPIC timer otherwise never preempt a CPU-
     * bound task. Use the BSP tick to give every busy remote run queue a
     * bounded scheduling interval. */
    for (uint32_t i = 1; i < ncpu; i++) {
        if (sched_state.nr_running[i] &&
            bsp_tick - last_remote_resched[i] >= remote_interval) {
            last_remote_resched[i] = bsp_tick;
            remote_resched_mask |= 1u << i;
        }
    }
    for (int i = 1; i < MAX_PROCESSES; i++) {   /* skip PID 0 (idle) */
        process_t *sp = process_table[i];
        if (!sp)
            continue;
        if (check_lost) {
            if (sp->state == PROCESS_STATE_READY && sched_last_run[i] &&
                !__atomic_load_n(&sp->on_cpu, __ATOMIC_ACQUIRE) &&
                !sched_node_in_tree(sp)) {
                if (++lost_seen[i] >= 2) {   /* two checks in a row */
                    lost_seen[i] = 0;
                    if (sp->cpu < 0 || (uint32_t)sp->cpu >= ncpu)
                        sp->cpu = 0;
                    rbtree_insert(sp);
                    rescued = (uint32_t)i;
                    rescued_cpus |= 1ULL << sp->cpu;
                }
            } else {
                lost_seen[i] = 0;
            }
        }
        if (sp->state != PROCESS_STATE_SLEEPING)
            continue;
        if (sp->sleep_ticks == 0)
            continue;

        sp->sleep_ticks--;
        if (sp->sleep_ticks == 0) {
            /*
             * Timer expired.  process_sleep() always uses the process's
             * own PID cast to a pointer as the wait channel.  Use
             * wait_channel directly to cover any future variants.
             */
            expired_processes[expired_count++] = sp;
        }
    }
    spinlock_unlock_irqrestore(&sched_lock, sleep_flags);
    process_table_unlock_irqrestore(table_flags);
    if (rescued) {
        com_printf(COM1_PORT, "[SCHED] LOST pid=%u requeued\n", rescued);
        for (int i = 0; i < SMP_MAX_CPUS; i++)
            if (rescued_cpus & (1ULL << i))
                sched_kick_cpu(i);
    }
    for (uint32_t i = 1; i < ncpu; i++)
        if (remote_resched_mask & (1u << i))
            smp_reschedule_ipi(i);
    for (size_t i = 0; i < expired_count; i++)
        scheduler_timeout_wakeup(expired_processes[i]);
}


// ---------------------------------------------------------------------------
// sleep / wakeup
// ---------------------------------------------------------------------------

/* Publish the current process as sleeping on 'channel' and take it off the
 * runqueue as ONE step under sched_lock. Doing it in two steps (state, then
 * dequeue) let a wakeup on another CPU slip in between: it queued the process
 * (READY), the dequeue then pulled it back out, and schedule() never put it
 * back because its state was no longer RUNNING - a lost wakeup that left the
 * process asleep forever. The caller must call schedule() afterwards. */
void scheduler_sleep_prepare(void *channel) {
    process_t *p = get_current();
    if (!p)
        return;

    uint64_t flags;
    spinlock_lock_irqsave(&sched_lock, &flags);
    p->wait_channel = channel;
    p->state        = PROCESS_STATE_SLEEPING;
    rbtree_remove(p);
    spinlock_unlock_irqrestore(&sched_lock, flags);
}

void sleep_on(void *channel) {
    if (!get_current())
        return;

    scheduler_sleep_prepare(channel);
    schedule();
}

static void scheduler_timeout_wakeup(process_t *target) {
    uint64_t table_flags, sched_flags;
    int found = 0;

    process_table_lock_irqsave(&table_flags);
    for (int i = 0; i < MAX_PROCESSES; i++) {
        if (process_table[i] == target) {
            found = 1;
            break;
        }
    }
    if (!found) {
        process_table_unlock_irqrestore(table_flags);
        return;
    }

    spinlock_lock_irqsave(&sched_lock, &sched_flags);
    int should_wake = target->state == PROCESS_STATE_SLEEPING &&
                      target->sleep_ticks == 0 && target->wait_channel;
    if (should_wake)
        target->wait_channel = NULL;
    spinlock_unlock_irqrestore(&sched_lock, sched_flags);

    if (should_wake)
        enqueue_process(target, true);
    process_table_unlock_irqrestore(table_flags);
}

void wakeup(void *channel) {
    /* Per-CPU scratch: only touched while the process-table lock is held
     * (irqsave), so it cannot be re-entered on the same CPU.  Keeps 2 KB off the
     * (guard-less) kernel stack, where wakeup() is often called deep. */
    static process_t *wake_list_pcpu[SMP_MAX_CPUS][MAX_PROCESSES];
    size_t wake_count = 0;
    uint64_t table_flags, sched_flags;

    cpu_local_t *wl = cpu_local_get();
    int wcpu = wl ? (int)wl->cpu_num : 0;
    if (wcpu < 0 || wcpu >= SMP_MAX_CPUS)
        wcpu = 0;
    process_t **wake_list = wake_list_pcpu[wcpu];

    process_table_lock_irqsave(&table_flags);
    spinlock_lock_irqsave(&sched_lock, &sched_flags);
    for (int i = 0; i < MAX_PROCESSES; i++) {
        process_t *p = process_table[i];
        if (p && p->state == PROCESS_STATE_SLEEPING &&
            p->wait_channel == channel) {
            p->wait_channel = NULL;
            wake_list[wake_count++] = p;
        }
    }
    spinlock_unlock_irqrestore(&sched_lock, sched_flags);

    for (size_t i = 0; i < wake_count; i++)
        enqueue_process(wake_list[i], true);
    process_table_unlock_irqrestore(table_flags);
}

void scheduler_wake_process_locked(process_t *target) {
    uint64_t sched_flags;
    spinlock_lock_irqsave(&sched_lock, &sched_flags);
    int should_wake = target->state == PROCESS_STATE_SLEEPING;
    int repair_ready = target->state == PROCESS_STATE_READY &&
                       !sched_node_in_tree(target);
    int kick = target->state == PROCESS_STATE_READY ||
               target->state == PROCESS_STATE_RUNNING;
    int cpu = target->cpu;
    if (should_wake)
        target->wait_channel = NULL;
    spinlock_unlock_irqrestore(&sched_lock, sched_flags);

    if (should_wake)
        enqueue_process(target, true);
    else if (repair_ready)
        enqueue_process(target, true);
    else if (kick)
        sched_kick_cpu(cpu);
}

// ---------------------------------------------------------------------------
// Preemption
// ---------------------------------------------------------------------------

int should_reschedule(void) {
    process_t *p = get_current();
    if (!sched_enabled || !p)
        return 0;
    return p->need_resched != 0;
}

void clear_need_resched(void) {
    process_t *p = get_current();
    if (p)
        p->need_resched = 0;
}