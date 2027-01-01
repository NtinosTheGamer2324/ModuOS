// SPDX-License-Identifier: GPL-2.0-only
//
// ModuOS Kernel (GPLv2)
// gpu_sched.c - gpu3d submission queue, fences and the worker thread
#include "moduos/kernel/gpu_sched.h"

#include "moduos/arch/AMD64/interrupts/timer.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/gfx.h"
#include "moduos/kernel/interrupts/irq_lock.h"
#include "moduos/kernel/process/process.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/kernel/syscall/syscall_numbers.h"

#define GPU_SCHED_PRIORITY 10

enum {
    GPU_SCHED_STOPPED = 0,
    GPU_SCHED_STARTING,
    GPU_SCHED_RUNNING
};

typedef struct {
    spinlock_t lock;
    int        state;

    gpu_sched_submit_t ring[GPU_SCHED_QUEUE_DEPTH];
    uint32_t           head;   /* next to consume */
    uint32_t           tail;   /* next free slot */
    uint32_t           count;

    uint64_t last_issued;      /* highest fence handed out */
    uint64_t completed;        /* highest fence retired; in-order */
    uint64_t errors;
    uint64_t running;          /* fence inside execute(), 0 = none */

    /* Wait channels are addresses; the bytes themselves are unused. */
    char work_chan;            /* worker sleeps here when idle */
    char space_chan;           /* submitters sleep here when the ring is full */
    char fence_chan;           /* fence waiters */
} gpu_sched_t;

static gpu_sched_t g_gpu_sched;

#define GPU_SCHED_SLICE_MS 100u    /* how often a waiter looks for a kill */

/* Sleeps until the channel is woken or timeout_ticks elapse (0 = no limit).
 * Must be entered with g_gpu_sched.lock held; returns with it held again.
 * Returns the ticks left, which is 0 only if the timeout fired.
 *
 * The sleep is published (scheduler_sleep_prepare) before the lock is
 * dropped so a wakeup between the unlock and schedule() cannot be lost. */
static uint64_t gpu_sched_sleep_locked(void *chan, uint64_t timeout_ticks,
                                       uint64_t *flags)
{
    process_t *self = process_get_current();

    self->sleep_ticks = timeout_ticks;
    scheduler_sleep_prepare(chan);
    spinlock_unlock_irqrestore(&g_gpu_sched.lock, *flags);
    schedule();
    spinlock_lock_irqsave(&g_gpu_sched.lock, flags);

    /* A timeout expiry leaves 0; an event wakeup leaves the remainder.
     * Clear it so a later untimed sleep is not cut short by stale ticks. */
    uint64_t left = self->sleep_ticks;
    self->sleep_ticks = 0;
    return left;
}

/* A signal that will kill this process once it gets back to user mode. Signals
 * are only acted on at syscall return, so a wait in here has to give up. */
static int gpu_sched_dying(void)
{
    process_t *self = process_get_current();
    if (!self)
        return 0;

    uint64_t pending = __atomic_load_n(&self->pending_signals, __ATOMIC_ACQUIRE) &
                       ~self->blocked_signals;
    if (__atomic_load_n(&self->pending_signals, __ATOMIC_ACQUIRE) & (1ULL << SIGKILL))
        return 1;
    return ((pending & (1ULL << SIGTERM)) &&
            self->signal_actions[SIGTERM].handler == SIGNAL_DEFAULT) ||
           ((pending & (1ULL << SIGINT)) &&
            self->signal_actions[SIGINT].handler == SIGNAL_DEFAULT);
}

/* Worker setup is order-sensitive and runs with interrupts off.
 *
 * A kernel thread normally bypasses lazy FPU switching, so a worker doing
 * float math would overwrite whatever user process owns the FPU on this
 * CPU. fpu_user opts the thread into the user-process path; the explicit
 * fpu_lazy_on_context_switch() arms CR0.TS now instead of waiting for the
 * next switch-in, so the first FP instruction traps and swaps state.
 * cpu_pinned stops the scheduler from migrating the thread afterwards,
 * because the live registers belong to this CPU. */
/* general-regs-only: the kernel is built with SSE enabled, and nothing in
 * here may touch XMM state before CR0.TS is armed below. */
static void __attribute__((target("general-regs-only")))
gpu_sched_worker_enter(process_t *self)
{
    uint64_t irq = irq_save();

    self->cpu_pinned = 1;
    fpu_state_init_default(self->fpu_state);
    self->fpu_user = 1;
    fpu_lazy_on_context_switch(self);

    irq_restore(irq);
}

static void gpu_sched_worker(void)
{
    gpu_sched_worker_enter(process_get_current());

    for (;;) {
        gpu_sched_submit_t sub;
        uint64_t flags;

        spinlock_lock_irqsave(&g_gpu_sched.lock, &flags);
        while (g_gpu_sched.count == 0)
            gpu_sched_sleep_locked(&g_gpu_sched.work_chan, 0, &flags);

        sub = g_gpu_sched.ring[g_gpu_sched.head];
        g_gpu_sched.head = (g_gpu_sched.head + 1) % GPU_SCHED_QUEUE_DEPTH;
        g_gpu_sched.count--;
        g_gpu_sched.running = sub.job.fence;
        spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);

        /* wakeup() takes the scheduler locks; never call it under ours. */
        wakeup(&g_gpu_sched.space_chan);

        const sqrm_gpu3d_ops_t *ops = gfx_get_gpu3d_ops();
        int status = ops ? ops->execute(&sub.job) : GPU3D_ERR_NOSYS;

        if (sub.retire)
            sub.retire(sub.cookie, sub.job.fence, status);

        spinlock_lock_irqsave(&g_gpu_sched.lock, &flags);
        g_gpu_sched.completed = sub.job.fence;
        g_gpu_sched.running = 0;
        if (status < 0)
            g_gpu_sched.errors++;
        spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);

        wakeup(&g_gpu_sched.fence_chan);
    }
}

int gpu_sched_init(void)
{
    uint64_t flags;
    int state;

    spinlock_lock_irqsave(&g_gpu_sched.lock, &flags);
    state = g_gpu_sched.state;
    if (state == GPU_SCHED_STOPPED)
        g_gpu_sched.state = GPU_SCHED_STARTING;
    spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);

    if (state == GPU_SCHED_RUNNING)
        return GPU3D_OK;

    if (state == GPU_SCHED_STARTING) {
        /* Another submitter is creating the thread; the queue accepts jobs
         * in the meantime, so there is nothing to wait for. */
        return GPU3D_OK;
    }

    if (!gfx_get_gpu3d_ops()) {
        spinlock_lock_irqsave(&g_gpu_sched.lock, &flags);
        g_gpu_sched.state = GPU_SCHED_STOPPED;
        spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);
        return GPU3D_ERR_NOSYS;
    }

    process_t *worker = process_create("gpu3d", gpu_sched_worker,
                                       GPU_SCHED_PRIORITY);

    spinlock_lock_irqsave(&g_gpu_sched.lock, &flags);
    g_gpu_sched.state = worker ? GPU_SCHED_RUNNING : GPU_SCHED_STOPPED;
    spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);

    if (!worker) {
        com_write_string(COM1_PORT, "[GPU3D] failed to create worker thread\n");
        return GPU3D_ERR_NOMEM;
    }
    return GPU3D_OK;
}

int gpu_sched_submit(const gpu_sched_submit_t *sub, uint64_t *out_fence)
{
    if (!sub || !out_fence || !sub->job.stream || sub->job.dword_count == 0)
        return GPU3D_ERR_INVAL;

    int rc = gpu_sched_init();
    if (rc != GPU3D_OK)
        return rc;

    uint64_t flags;
    spinlock_lock_irqsave(&g_gpu_sched.lock, &flags);

    while (g_gpu_sched.count == GPU_SCHED_QUEUE_DEPTH) {
        if (gpu_sched_dying()) {
            spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);
            return GPU3D_ERR_IO;
        }
        /* short slices: a kill that lands just before the sleep is not lost */
        gpu_sched_sleep_locked(&g_gpu_sched.space_chan,
                               ms_to_ticks(GPU_SCHED_SLICE_MS) + 1, &flags);
    }

    /* Fence assignment and enqueue share one critical section so fence order
     * equals queue order, which is what makes completion in-order. */
    uint64_t fence = ++g_gpu_sched.last_issued;
    gpu_sched_submit_t *slot = &g_gpu_sched.ring[g_gpu_sched.tail];

    *slot = *sub;
    slot->job.fence = fence;
    g_gpu_sched.tail = (g_gpu_sched.tail + 1) % GPU_SCHED_QUEUE_DEPTH;
    g_gpu_sched.count++;

    spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);

    wakeup(&g_gpu_sched.work_chan);
    *out_fence = fence;
    return GPU3D_OK;
}

/* One line on COM1 for a wait that is taking far too long. running != 0: the
 * driver is stuck in execute(). running == 0 with jobs queued: the worker is
 * not being scheduled or missed its wakeup. */
static void gpu_sched_log_stall(uint64_t fence, uint64_t completed,
                                uint64_t running, uint64_t queued)
{
    com_write_string(COM1_PORT, "[GPU3D] STALL fence=");
    com_write_hex64(COM1_PORT, fence);
    com_write_string(COM1_PORT, " completed=");
    com_write_hex64(COM1_PORT, completed);
    com_write_string(COM1_PORT, " running=");
    com_write_hex64(COM1_PORT, running);
    com_write_string(COM1_PORT, " queued=");
    com_write_hex64(COM1_PORT, queued);
    com_write_string(COM1_PORT, "\n");
}

int gpu_sched_fence_wait(uint64_t fence, uint64_t timeout_ms)
{
    int logged = 0;
    uint64_t flags;
    uint64_t start = get_system_ticks();
    uint64_t limit = 0;                     /* 0 = no time limit */

    if (timeout_ms) {
        limit = ms_to_ticks(timeout_ms);
        if (limit == 0)
            limit = 1;
    }

    spinlock_lock_irqsave(&g_gpu_sched.lock, &flags);

    if (fence > g_gpu_sched.last_issued) {
        spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);
        return GPU3D_ERR_INVAL;
    }

    while (g_gpu_sched.completed < fence) {
        uint64_t elapsed = get_system_ticks() - start;
        if (gpu_sched_dying() || (limit && elapsed >= limit)) {
            int rc = gpu_sched_dying() ? GPU3D_ERR_IO : GPU_SCHED_ERR_TIMEDOUT;
            spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);
            return rc;
        }

        uint64_t slice = ms_to_ticks(GPU_SCHED_SLICE_MS) + 1;
        if (limit && limit - elapsed < slice)
            slice = limit - elapsed;
        gpu_sched_sleep_locked(&g_gpu_sched.fence_chan, slice, &flags);

        if (!logged && g_gpu_sched.completed < fence &&
            get_system_ticks() - start >= ms_to_ticks(3000)) {
            logged = 1;
            uint64_t done = g_gpu_sched.completed, run = g_gpu_sched.running;
            uint64_t queued = g_gpu_sched.count;
            /* serial output is slow: not under the lock */
            spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);
            gpu_sched_log_stall(fence, done, run, queued);
            spinlock_lock_irqsave(&g_gpu_sched.lock, &flags);
        }
    }

    spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);
    return GPU3D_OK;
}

int gpu_sched_fence_signaled(uint64_t fence)
{
    uint64_t flags;
    spinlock_lock_irqsave(&g_gpu_sched.lock, &flags);
    int done = (g_gpu_sched.completed >= fence);
    spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);
    return done;
}

uint64_t gpu_sched_fence_completed(void)
{
    uint64_t flags;
    spinlock_lock_irqsave(&g_gpu_sched.lock, &flags);
    uint64_t v = g_gpu_sched.completed;
    spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);
    return v;
}

int gpu_sched_wait_idle(uint64_t timeout_ms)
{
    uint64_t flags;
    spinlock_lock_irqsave(&g_gpu_sched.lock, &flags);
    uint64_t last = g_gpu_sched.last_issued;
    spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);

    if (last == 0)
        return GPU3D_OK;
    return gpu_sched_fence_wait(last, timeout_ms);
}

uint64_t gpu_sched_error_count(void)
{
    uint64_t flags;
    spinlock_lock_irqsave(&g_gpu_sched.lock, &flags);
    uint64_t v = g_gpu_sched.errors;
    spinlock_unlock_irqrestore(&g_gpu_sched.lock, flags);
    return v;
}