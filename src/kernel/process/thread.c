// SPDX-License-Identifier: GPL-2.0-only
//
// ModuOS Kernel (GPLv2)
// thread.c - kernel-side threads for ModuOS (clone / exit / join / futex / TLS)
//
// Model
// -----
// A thread is a process_t that shares the address space, mm bookkeeping
// (heap / mmap fields), file-descriptor table and environment of its
// thread-group leader (the original process, pid == tgid).  Every thread has
// its own pid-table slot (its tid), kernel stack, saved context, FPU image and
// TLS base (FS), and is scheduled independently, so threads of one process run
// in parallel on different CPUs through the per-CPU runqueues.
//
// Threads are NOT on the parent's children list.  They are reclaimed by
// SYS_THREAD_JOIN, lazily after SYS_THREAD_DETACH, or when the group is reaped
// by waitpid() on the leader.
//
// Process exit
// ------------
//  * exit() from any thread, or a fatal fault in any thread, is a group exit:
//    the caller records the status in the leader, sends SIGKILL to every other
//    thread, and the last thread out performs the normal process teardown.
//    Siblings notice SIGKILL at their next syscall (signals are only checked
//    on syscall entry in this kernel), so a thread spinning in pure user code
//    without ever entering the kernel delays the group exit until it does.
//  * SYS_THREAD_EXIT ends only the calling thread.  When the leader thread
//    does that while siblings live, it parks as a zombie with group_hold set;
//    the last sibling out then runs the teardown and wakes the parent.
//
// Locking
// -------
//  thread_lock : leader->thread_extra / group_hold transitions
//  futex_lock  : check-and-sleep vs. wake atomicity for futexes
//  Lock order  : futex_lock -> sched_lock (inside scheduler_*)

#include "moduos/kernel/errno.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/kernel/memory/memory.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/memory/usercopy.h"
#include "moduos/kernel/syscall/syscall_numbers.h"
#include "moduos/kernel/smp.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/arch/AMD64/msr.h"
#include "moduos/arch/AMD64/interrupts/timer.h"

#ifndef KERNEL_STACK_SIZE
#define KERNEL_STACK_SIZE 16384
#endif

#define USER_TOP 0x0000800000000000ULL

#ifndef ETIMEDOUT
#define ETIMEDOUT 110
#endif
#ifndef EDEADLK
#define EDEADLK 35
#endif

/* thread_detached states */
#define THR_JOINABLE 0
#define THR_DETACHED 1
#define THR_CLAIMED  2   /* a joiner / reaper owns it and will free it */

extern uint64_t syscall_get_entry_rbp(void);
extern void     syscall64_entry_return(void);
extern uint64_t scheduler_get_min_vruntime(void);
extern void     scheduler_add_process(process_t *p);
extern void     scheduler_remove_process(process_t *p);
extern void     scheduler_sleep_prepare(void *channel);
extern void     fpu_lazy_on_process_exit(process_t *p);
extern void     thread_group_finish(process_t *leader, process_t *self);

static spinlock_t thread_lock;
static spinlock_t futex_lock;

/* ------------------------------------------------------------------------ */
/* helpers                                                                   */
/* ------------------------------------------------------------------------ */

/* Spin until no CPU still has 't' as its current process.  A zombie thread
 * flips its state before its final schedule(), so freeing its kernel stack
 * needs this extra wait (the same hazard waitpid() has for ordinary children,
 * just made explicit here because joins are far more frequent). */
static void thread_wait_off_cpu(process_t *t) {
    uint32_t n = smp_cpu_count();
    if (n == 0) n = 1;
    for (uint32_t i = 0; i < n; i++) {
        cpu_local_t *c = smp_get_cpu(i);
        if (!c) continue;
        while (__atomic_load_n(&c->current_process, __ATOMIC_ACQUIRE) ==
               (uint64_t)(uintptr_t)t)
            cpu_relax();
    }
}

static void thread_reap(process_t *t) {
    while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != PROCESS_STATE_ZOMBIE)
        cpu_relax();
    thread_wait_off_cpu(t);
    process_free(t);
}

/* Free detached zombies of 'leader'. */
static void thread_reap_detached(process_t *leader) {
    process_t *dead[8];
    int n = 0;

    uint64_t table_flags;
    process_table_lock_irqsave(&table_flags);
    for (int i = 1; i < MAX_PROCESSES && n < 8; i++) {
        process_t *t = process_table[i];
        if (!t || t->group_leader != leader) continue;
        if (t->state != PROCESS_STATE_ZOMBIE) continue;
        int expect = THR_DETACHED;
        if (__atomic_compare_exchange_n(&t->thread_detached, &expect, THR_CLAIMED,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            dead[n++] = t;
    }
    process_table_unlock_irqrestore(table_flags);

    for (int i = 0; i < n; i++)
        thread_reap(dead[i]);
}

/* Called by waitpid() when the leader is reaped: free every remaining thread
 * struct of the group (all are zombies by then). */
void thread_reap_all(process_t *leader) {
    for (;;) {
        process_t *victim = NULL;
        uint64_t table_flags;
        process_table_lock_irqsave(&table_flags);
        for (int i = 1; i < MAX_PROCESSES; i++) {
            process_t *t = process_table[i];
            if (!t || t->group_leader != leader) continue;
            if (t->thread_detached == THR_CLAIMED) continue;  /* joiner owns it */
            t->thread_detached = THR_CLAIMED;
            victim = t;
            break;
        }
        process_table_unlock_irqrestore(table_flags);
        if (!victim) return;
        thread_reap(victim);
    }
}

/* Wait until every sibling of 'leader' other than 'self' is a zombie and off
 * every CPU.  Required before the shared page tables are freed: a sibling
 * still finishing its exit may be executing on that CR3. */
void thread_wait_siblings_gone(process_t *leader, process_t *self) {
    for (int i = 1; i < MAX_PROCESSES; i++) {
        for (;;) {
            int done = 1;
            uint64_t flags;
            process_table_lock_irqsave(&flags);
            process_t *t = process_table[i];
            if (t && t != self && t->group_leader == leader) {
                done = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) ==
                       PROCESS_STATE_ZOMBIE;
                if (done) {
                    uint32_t n = smp_cpu_count();
                    if (n == 0) n = 1;
                    for (uint32_t cpu = 0; cpu < n; cpu++) {
                        cpu_local_t *c = smp_get_cpu(cpu);
                        if (c && __atomic_load_n(&c->current_process,
                                __ATOMIC_ACQUIRE) == (uint64_t)(uintptr_t)t) {
                            done = 0;
                            break;
                        }
                    }
                }
            }
            process_table_unlock_irqrestore(flags);
            if (done) break;
            cpu_relax();
        }
    }
}

/* Start a whole-group exit on behalf of 'self' (any member). Idempotent: the
 * first caller's status wins. */
void thread_begin_group_exit(process_t *self, int status) {
    process_t *leader = process_group_leader(self);
    uint64_t flags;
    spinlock_lock_irqsave(&thread_lock, &flags);
    if (!leader->group_exit) {
        leader->group_status = status;
        __atomic_store_n(&leader->group_exit, 1, __ATOMIC_RELEASE);
    }
    spinlock_unlock_irqrestore(&thread_lock, flags);

    uint64_t table_flags;
    process_table_lock_irqsave(&table_flags);
    for (int i = 1; i < MAX_PROCESSES; i++) {
        process_t *t = process_table[i];
        if (!t || t == self) continue;
        if (t != leader && t->group_leader != leader) continue;
        if (t->state == PROCESS_STATE_ZOMBIE) continue;
        __atomic_fetch_or(&t->pending_signals, 1ULL << SIGKILL,
                          __ATOMIC_RELEASE);
        scheduler_wake_process_locked(t);
    }
    process_table_unlock_irqrestore(table_flags);
}

/* ------------------------------------------------------------------------ */
/* thread exit (called from exit_new.c:do_exit and SYS_THREAD_EXIT)          */
/* ------------------------------------------------------------------------ */

__attribute__((noreturn))
void thread_exit_nonleader(process_t *p, int retval) {
    process_t *leader = p->group_leader;

    p->thread_retval = retval;
    fpu_lazy_on_process_exit(p);

    uint64_t fl;
    spinlock_lock_irqsave(&thread_lock, &fl);
    int remaining = __atomic_sub_fetch(&leader->thread_extra, 1, __ATOMIC_ACQ_REL);
    int last      = (remaining == 0) && leader->group_hold;
    spinlock_unlock_irqrestore(&thread_lock, fl);

    /* The last thread out owes the process its teardown; do it while we are
     * still a normal running thread (teardown may block on I/O). */
    if (last)
        thread_group_finish(leader, p);

    __atomic_store_n(&p->state, PROCESS_STATE_ZOMBIE, __ATOMIC_RELEASE);
    scheduler_remove_process(p);

    wakeup(p);                          /* joiners */
    wakeup((void *)&leader->thread_extra); /* leader waiting in do_exit */

    schedule();
    for (;;) __asm__ volatile("hlt");
}

/* Leader thread ends via SYS_THREAD_EXIT. */
static void leader_thread_exit(process_t *p) {
    uint64_t fl;
    spinlock_lock_irqsave(&thread_lock, &fl);
    if (p->thread_extra == 0) {
        p->group_status = 0;
        __atomic_store_n(&p->group_exit, 1, __ATOMIC_RELEASE);
        spinlock_unlock_irqrestore(&thread_lock, fl);
        do_exit(0);                     /* last thread: EXIT_SUCCESS */
        for (;;) __asm__ volatile("hlt");
    }
    p->group_hold = 1;                  /* siblings finish the teardown */
    spinlock_unlock_irqrestore(&thread_lock, fl);

    fpu_lazy_on_process_exit(p);
    __atomic_store_n(&p->state, PROCESS_STATE_ZOMBIE, __ATOMIC_RELEASE);
    scheduler_remove_process(p);
    schedule();
    for (;;) __asm__ volatile("hlt");
}

int sys_thread_exit(int retval) {
    process_t *p = process_get_current();
    if (!p) return -ESRCH;
    if (p->group_leader)
        thread_exit_nonleader(p, retval);
    leader_thread_exit(p);
    return 0; /* not reached */
}

/* ------------------------------------------------------------------------ */
/* create                                                                    */
/* ------------------------------------------------------------------------ */

long sys_thread_create(uint64_t entry, uint64_t user_sp, uint64_t arg,
                       uint64_t tls_base) {
    process_t *parent = process_get_current();
    if (!parent || !parent->is_user) return -EPERM;
    process_t *leader = process_group_leader(parent);

    if (!entry || entry >= USER_TOP || !user_sp || user_sp >= USER_TOP)
        return -EINVAL;
    if (tls_base >= USER_TOP) return -EINVAL;
    if (leader->group_exit) return -EAGAIN;

    thread_reap_detached(leader);

    process_t *child = process_alloc();
    if (!child) return -EAGAIN;

    child->kernel_stack = kmalloc(KERNEL_STACK_SIZE);
    if (!child->kernel_stack) { process_free(child); return -ENOMEM; }
    memcpy(child->kernel_stack, parent->kernel_stack, KERNEL_STACK_SIZE);

    uint64_t pbase = (uint64_t)(uintptr_t)parent->kernel_stack;
    uint64_t cbase = (uint64_t)(uintptr_t)child->kernel_stack;
    uint64_t prbp  = syscall_get_entry_rbp();
    if (!prbp || prbp < pbase || prbp >= pbase + KERNEL_STACK_SIZE) {
        process_free(child);            /* frees kernel_stack too */
        return -EFAULT;
    }
    uint64_t *fr = (uint64_t *)(uintptr_t)(cbase + (prbp - pbase));

    /* Rewrite the copied syscall frame so the thread "returns" into
     * entry(arg) on its own stack.  Layout (see syscall64_entry.asm):
     * [0]=rax [1]=rbx [2]=rcx [3]=rdx [4]=rsi [5]=rdi [6]=rbp [7..14]=r8..r15
     * [15]=RIP [16]=CS [17]=RFLAGS [18]=RSP [19]=SS */
    for (int i = 0; i < 15; i++) fr[i] = 0;
    fr[5]  = arg;                                    /* rdi = arg */
    fr[15] = entry;
    fr[17] = (fr[17] | 0x202ULL) & ~0x100ULL;        /* IF=1, TF=0 */
    fr[18] = user_sp;

    memset(&child->context, 0, sizeof(child->context));
    child->context.rip    = (uint64_t)(uintptr_t)syscall64_entry_return;
    child->context.rsp    = (uint64_t)(uintptr_t)fr;
    child->context.rbp    = (uint64_t)(uintptr_t)fr;
    child->context.rflags = 0x202;

    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    child->cr3        = cr3;
    child->page_table = cr3;

    child->is_user    = 1;
    child->tgid       = leader->pid;
    child->group_leader = leader;
    child->ppid       = leader->ppid;
    child->parent_pid = leader->parent_pid;
    child->parent     = NULL;
    child->pgid       = leader->pgid;
    child->sid        = leader->sid;
    child->controlling_tty = leader->controlling_tty;
    child->uid  = leader->uid;   child->gid  = leader->gid;
    child->euid = leader->euid;  child->egid = leader->egid;
    child->suid = leader->suid;  child->sgid = leader->sgid;
    child->priority = parent->priority;
    child->nice     = parent->nice;
    child->weight   = parent->weight;
    child->current_slot = parent->current_slot;
    child->root_slot    = parent->root_slot;
    strncpy(child->cwd, parent->cwd, sizeof(child->cwd) - 1);
    strncpy(child->name, leader->name, PROCESS_NAME_MAX - 1);
    memcpy(child->signal_actions, leader->signal_actions,
           sizeof(child->signal_actions));
    child->fs_base  = tls_base;
    child->vruntime = scheduler_get_min_vruntime();
    child->fd_ready = 1;      /* never use this slot's own table */

    uint64_t fl;
    spinlock_lock_irqsave(&thread_lock, &fl);
    if (leader->group_exit) {
        spinlock_unlock_irqrestore(&thread_lock, fl);
        process_free(child);
        return -EAGAIN;
    }
    leader->thread_extra++;
    spinlock_unlock_irqrestore(&thread_lock, fl);

    child->state = PROCESS_STATE_RUNNABLE;
    scheduler_add_process(child);
    return (long)child->pid;
}

/* ------------------------------------------------------------------------ */
/* join / detach                                                             */
/* ------------------------------------------------------------------------ */

long sys_thread_join(uint32_t tid, int *retval_out) {
    process_t *self   = process_get_current();
    if (!self) return -ESRCH;
    process_t *leader = process_group_leader(self);

    for (;;) {
        process_t *t;
        int rv = 0;
        int ready = 0;
        uint64_t flags;
        process_table_lock_irqsave(&flags);
        t = (tid < MAX_PROCESSES) ? process_table[tid] : NULL;
        if (!t || t->group_leader != leader) {
            process_table_unlock_irqrestore(flags);
            return -ESRCH;
        }
        if (t == self) {
            process_table_unlock_irqrestore(flags);
            return -EDEADLK;
        }
        if (t->thread_detached != THR_JOINABLE) {
            process_table_unlock_irqrestore(flags);
            return -EINVAL;
        }
        if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) ==
            PROCESS_STATE_ZOMBIE) {
            int expect = THR_JOINABLE;
            if (!__atomic_compare_exchange_n(&t->thread_detached, &expect,
                    THR_CLAIMED, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                process_table_unlock_irqrestore(flags);
                return -EINVAL;
            }
            rv = t->thread_retval;
            ready = 1;
        } else if (__atomic_load_n(&leader->group_exit,
                                   __ATOMIC_ACQUIRE)) {
            process_table_unlock_irqrestore(flags);
            return -EINTR;
        } else {
            self->sleep_ticks = 5;
            scheduler_sleep_prepare(t);
        }
        process_table_unlock_irqrestore(flags);
        if (ready) {
            thread_reap(t);
            if (retval_out && usercopy_to_user(retval_out, &rv, sizeof(rv)) != 0)
                return -EFAULT;
            return 0;
        }
        schedule();
        self->sleep_ticks = 0;
    }
}

long sys_thread_detach(uint32_t tid) {
    process_t *self = process_get_current();
    if (!self) return -ESRCH;
    process_t *leader = process_group_leader(self);

    uint64_t flags;
    process_table_lock_irqsave(&flags);
    process_t *t = (tid < MAX_PROCESSES) ? process_table[tid] : NULL;
    if (!t || t->group_leader != leader) {
        process_table_unlock_irqrestore(flags);
        return -ESRCH;
    }
    int expect = THR_JOINABLE;
    if (!__atomic_compare_exchange_n(&t->thread_detached, &expect,
                THR_DETACHED, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        process_table_unlock_irqrestore(flags);
        return -EINVAL;
    }
    process_table_unlock_irqrestore(flags);

    thread_reap_detached(leader);   /* frees it now if it already finished */
    return 0;
}

/* ------------------------------------------------------------------------ */
/* futex                                                                     */
/* ------------------------------------------------------------------------ */

/* Private futexes only: the wait channel is the user virtual address, so
 * threads of one process rendezvous, unrelated processes never collide
 * (user addresses cannot equal a pid channel or a kernel pointer).
 * FUTEX_WAKE wakes every waiter on the address; callers re-check their
 * condition, so spurious wake-ups are harmless by contract. */
long sys_futex(uint64_t uaddr, int op, uint32_t val, uint64_t timeout_ms) {
    if (!uaddr || (uaddr & 3) || uaddr >= USER_TOP) return -EINVAL;
    void *ch = (void *)(uintptr_t)uaddr;

    if (op == FUTEX_WAKE) {
        uint64_t fl;
        spinlock_lock_irqsave(&futex_lock, &fl);
        wakeup(ch);
        spinlock_unlock_irqrestore(&futex_lock, fl);
        return 0;
    }
    if (op != FUTEX_WAIT) return -EINVAL;

    process_t *p = process_get_current();
    if (!p) return -ESRCH;

    uint64_t fl;
    uint32_t cur;
    spinlock_lock_irqsave(&futex_lock, &fl);
    if (usercopy_from_user(&cur, (const void *)(uintptr_t)uaddr, sizeof(cur)) != 0) {
        spinlock_unlock_irqrestore(&futex_lock, fl);
        return -EFAULT;
    }
    if (cur != val) {
        spinlock_unlock_irqrestore(&futex_lock, fl);
        return -EAGAIN;
    }
    /* From here a concurrent WAKE must see us as a sleeper: state and channel
     * are published before the lock is dropped, and the dequeue happens under
     * the lock so a wake can never slip in between and be erased. */
    /* sleep_ticks counts scheduler ticks (pit_hz per second), not ms. */
    uint64_t ticks = 0;
    if (timeout_ms) {
        ticks = ms_to_ticks(timeout_ms);
        if (ticks == 0) ticks = 1;
    }
    p->sleep_ticks = ticks;
    scheduler_sleep_prepare(ch);
    spinlock_unlock_irqrestore(&futex_lock, fl);

    schedule();

    long rc = 0;
    if (ticks && p->sleep_ticks == 0) rc = -ETIMEDOUT;
    p->sleep_ticks = 0;
    return rc;
}

/* ------------------------------------------------------------------------ */
/* TLS / identity / cpu                                                      */
/* ------------------------------------------------------------------------ */

long sys_set_tls(uint64_t base) {
    process_t *p = process_get_current();
    if (!p || !p->is_user) return -EPERM;
    if (base >= USER_TOP) return -EINVAL;
    p->fs_base = base;
    wrmsr(MSR_IA32_FS_BASE, base);
    return 0;
}

long sys_gettid(void) {
    process_t *p = process_get_current();
    return p ? (long)p->pid : -ESRCH;
}

long sys_getcpu(unsigned *ucpu, unsigned *uncpu) {
    cpu_local_t *c = smp_current_cpu();
    unsigned cpu  = c ? (unsigned)c->cpu_num : 0;
    unsigned ncpu = smp_cpu_count();
    if (ncpu == 0) ncpu = 1;
    if (ucpu  && usercopy_to_user(ucpu,  &cpu,  sizeof(cpu))  != 0) return -EFAULT;
    if (uncpu && usercopy_to_user(uncpu, &ncpu, sizeof(ncpu)) != 0) return -EFAULT;
    return 0;
}
