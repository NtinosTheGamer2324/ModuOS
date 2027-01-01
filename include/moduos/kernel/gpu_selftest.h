/* SPDX-License-Identifier: GPL-2.0-only
 *
 * gpu_selftest.h - gpu3d queue/worker self-test.
 */
#pragma once

#include "moduos/kernel/gpu3d.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Drives the active backend through gpu_sched: buffer lifecycle, a real CLEAR
 * job whose pixels are verified, fence semantics, a burst larger than the
 * queue, the failing-job path and recovery. Thread context only; blocks on
 * fences. One run at a time: a concurrent call returns -16.
 *
 * Returns 0 when the test ran (check out->fail_mask), or a negative
 * GPU3D_ERR_* when it could not run (out->status carries the same value). */
int gpu3d_selftest(gpu3d_selftest_result_t *out);
int gpu3d_shader_validate(uint32_t stage, const uint8_t *umcs, size_t size);
int gpu3d_render_demo(uint32_t *pixels, uint32_t width, uint32_t height,
                     uint32_t pitch_bytes, uint32_t angle_bits);

#ifdef __cplusplus
}
#endif
