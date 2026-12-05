// exit_new.c - Process exit/termination

#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/fs/fd.h"
#include "moduos/kernel/tty/tty.h"
#include "moduos/fs/userfs.h"
#include "moduos/kernel/ipc/shm.h"

extern char *itoa(int value, char *str, int base);
extern void fpu_lazy_on_process_exit(process_t *p);

// Coarse lock protecting all parent-child list manipulations.
// Both do_exit() and do_waitpid() must hold this before touching
// any sibling_next/sibling_prev/children/parent pointer.
// Declared non-static so wait_new.c can reference it via extern.
// Initialised once from process_management_init() — never lazily.
spinlock_t children_lock;

// Called once from process_management_init() before any process is created.
void exit_subsystem_init(void) {
    spinlock_init(&children_lock);
}

/* ---------------------------------------------------------------------------
 * process_teardown_resources
 *
 * Releases everything a dying process owns except the process_t struct
 * itself, which is kept around as a zombie until the parent reaps it with
 * waitpid(). This is the single place all termination paths funnel
 * through: do_exit() (exit() syscall, signal delivery) calls this
 * directly, and process_exit() (fault-induced kills) calls do_exit(). No
 * route out of a process skips it, so nothing leaves its files, address
 * space, or page tables behind.
 *
 * Precondition: called with 'current' == p. All callers (do_exit() via
 * sys_exit()/check_signals(), and process_exit() via the fault handlers)
 * run on the dying process's own kernel stack while its own CR3 is still
 * loaded, so freeing user memory here needs no CR3 switch.
 * --------------------------------------------------------------------- */
static void process_teardown_resources(process_t *p) {
    /* Drop FPU ownership before anything else can observe stale fpu_state
     * (fxsave/fxrstor target fpu_state, which stays live in the struct
     * until process_destroy() frees it at reap time). */
    fpu_lazy_on_process_exit(p);

    /* Drops this process's reference on every open file description; the
     * last reference flushes write buffers, releases pipe ends and drops
     * VFS/devfs/userfs cache references. */
    fd_close_all((int)p->pid);
    tty_proc_exit(p);          /* session leader gone: hang up its ctty */
    userfs_pid_exited(p->pid);
    shm_process_exit(p->pid);  /* unlink segments it created, drop stray handles */

    /* User address space. Leaf pages (heap/stack/mmap/image) first, while
     * still on p's own CR3, then the page-table structure. We move to the
     * kernel master mapping before freeing the PML4 itself, since
     * paging_free_process_pml4() refuses to run on a live CR3. schedule()
     * installs the next process's CR3 shortly after anyway, so this is
     * just a safe resting point in between. */
    if (p->is_user) {
        process_free_user_memory(p);

        uint64_t pml4_phys  = p->page_table & ~0xFFFULL;
        uint64_t kernel_cr3 = paging_get_master_cr3() & ~0xFFFULL;

        if (pml4_phys && pml4_phys != kernel_cr3) {
            paging_switch_cr3(kernel_cr3);
            paging_free_process_pml4(pml4_phys);
        }
    }

    p->page_table = 0;
    p->cr3        = 0;
}

// ---------------------------------------------------------------------------
// Threads (see thread.c)
// ---------------------------------------------------------------------------
extern void thread_exit_nonleader(process_t *p, int retval) __attribute__((noreturn));
extern void thread_begin_group_exit(process_t *self, int status);
extern void thread_wait_siblings_gone(process_t *leader, process_t *self);

/* Reparent children, record the exit status, publish ZOMBIE and wake the
 * parent.  Shared by the ordinary exit path and by the thread that finishes
 * a group whose leader thread already left. */
static void process_become_zombie(process_t *p, int status) {
    // Reparent children to init (PID 1) under the children lock
    spinlock_lock(&children_lock);
    if (p->children) {
        process_t *init = process_find(1);
        if (init) {
            process_t *child = p->children;
            while (child) {
                process_t *next = child->sibling_next;

                child->parent = init;
                child->ppid = init->pid;

                child->sibling_next = init->children;
                child->sibling_prev = NULL;
                if (init->children) {
                    init->children->sibling_prev = child;
                }
                init->children = child;

                child = next;
            }
        }
        p->children = NULL;
    }
    spinlock_unlock(&children_lock);

    /* Encode exit status in POSIX wait-status format:
     *   Normal exit  (status >= 0): wstatus = (status & 0xFF) << 8
     *   Signal death (status < 0) : wstatus = (-status) & 0x7F  */
    if (status < 0)
        p->exit_code = (-status) & 0x7F;
    else
        p->exit_code = (status & 0xFF) << 8;

    // Mark zombie BEFORE removing from scheduler.
    p->state = PROCESS_STATE_ZOMBIE;
    __atomic_store_n(&p->group_hold, 0, __ATOMIC_RELEASE);  /* now reapable */

    // Remove from the run queue now that state is visibly ZOMBIE.
    scheduler_remove(p);

    // Wake up parent if it is sleeping in waitpid
    if (p->parent) {
        wakeup(p->parent);
    }
}

/* Final teardown of a threaded process whose leader thread already exited.
 * Runs on the last sibling thread ('self'), which shares the address space. */
void thread_group_finish(process_t *leader, process_t *self) {
    thread_wait_siblings_gone(leader, self);
    process_teardown_resources(leader);
    process_become_zombie(leader, leader->group_exit ? leader->group_status : 0);
}

// Terminate the current process (or, for a non-leader thread, just that thread)
void do_exit(int status) {
    process_t *p = process_get_current();
    if (!p) return;

    /* A non-leader thread dying (SIGKILL from a group exit, or after its
     * caller already started one) ends only itself. */
    if (p->group_leader)
        thread_exit_nonleader(p, status);

    /* Leader with live siblings, or a group exit already underway: stop every
     * sibling first.  The shared address space must outlive them all. */
    if (p->thread_extra > 0 || p->group_exit) {
        thread_begin_group_exit(p, status);
        while (__atomic_load_n(&p->thread_extra, __ATOMIC_ACQUIRE) > 0) {
            p->sleep_ticks = 5;               /* bounded: lost-wakeup safety net */
            sleep_on((void *)&p->thread_extra);
        }
        p->sleep_ticks = 0;
        thread_wait_siblings_gone(p, NULL);
        status = p->group_status;
    }

    com_write_string(COM1_PORT, "[EXIT] PID ");
    char buf[16];
    itoa(p->pid, buf, 10);
    com_write_string(COM1_PORT, buf);
    com_write_string(COM1_PORT, " exiting with status ");
    itoa(status, buf, 10);
    com_write_string(COM1_PORT, buf);
    com_write_string(COM1_PORT, "\n");

    process_teardown_resources(p);
    process_become_zombie(p, status);

    // Yield the CPU - we will never run again
    schedule();

    for (;;) {
        __asm__ volatile("hlt");
    }
}
