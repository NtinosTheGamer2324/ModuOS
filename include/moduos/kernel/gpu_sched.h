/* SPDX-License-Identifier: GPL-2.0-only
 *
 * gpu_sched.h - gpu3d submission queue, fences and the worker thread.
 *
 * MVC3 submits validated jobs; one in-order kernel worker hands them to the
 * active backend's execute(). Fences are a single monotonic timeline: fence
 * N is signalled once every job up to and including N has retired.
 *
 * All entry points that can block must be called from thread context.
 */
#pragma once

#include <stdint.h>

#include "moduos/kernel/gpu3d.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GPU_SCHED_QUEUE_DEPTH 64u

#define GPU_SCHED_ERR_TIMEDOUT (-110)

/* Called on the worker thread after execute() returns, before the fence is
 * signalled. This is where the submitter drops BO/shader references and
 * frees the stream: nothing in the job may be touched after it returns.
 * status is execute()'s return value. */
typedef void (*gpu_sched_retire_fn_t)(void *cookie, uint64_t fence, int status);

typedef struct {
    gpu3d_job_t           job;     /* copied by value; job.fence is ignored */
    gpu_sched_retire_fn_t retire;  /* may be NULL */
    void                 *cookie;
} gpu_sched_submit_t;

/* Creates the worker thread if it is not running. Call once from kernel
 * context after the scheduler is up and a gpu3d backend has registered, so
 * the thread is owned by the kernel and not by whichever user process
 * happens to submit first. gpu_sched_submit() calls it as a fallback.
 * Returns 0, GPU3D_ERR_NOSYS when no backend is registered, or
 * GPU3D_ERR_NOMEM. */
int gpu_sched_init(void);

/* Queues a job and returns its fence in *out_fence. Starts the worker on
 * first use if gpu_sched_init() has not run. Blocks while the queue is full. Returns 0 or a negative
 * GPU3D_ERR_*. */
int gpu_sched_submit(const gpu_sched_submit_t *sub, uint64_t *out_fence);

/* Waits until fence has signalled. timeout_ms == 0 waits forever. Returns 0,
 * GPU_SCHED_ERR_TIMEDOUT, or GPU3D_ERR_INVAL for a fence never issued. */
int gpu_sched_fence_wait(uint64_t fence, uint64_t timeout_ms);

/* Non-blocking: 1 if signalled, 0 if pending. */
int gpu_sched_fence_signaled(uint64_t fence);

/* Last fence value that has signalled (0 before any job retired). */
uint64_t gpu_sched_fence_completed(void);

/* Waits for every job submitted so far. Same return values as fence_wait. */
int gpu_sched_wait_idle(uint64_t timeout_ms);

/* Number of jobs whose execute() returned an error since boot. */
uint64_t gpu_sched_error_count(void);

#ifdef __cplusplus
}
#endif
