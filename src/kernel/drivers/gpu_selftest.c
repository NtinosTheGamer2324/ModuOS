// SPDX-License-Identifier: GPL-2.0-only
//
// ModuOS Kernel (GPLv2)
// gpu_selftest.c - gpu3d queue/worker self-test
//
// Kernel code is built with -mgeneral-regs-only, so the float inputs to the
// CLEAR job are spelled as IEEE-754 bit patterns. The float math itself runs
// in the backend on the gpu3d worker, which is the point: it exercises the
// worker's lazy-FPU and CPU-pinning setup with real SSE instructions.
#include "moduos/kernel/gpu_selftest.h"

#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/gfx.h"
#include "moduos/kernel/gpu_sched.h"
#include "moduos/kernel/memory/kheap.h"
#include "moduos/kernel/memory/string.h"

#define ST_RT_W          16u
#define ST_RT_H          16u
#define ST_BURST_JOBS    (GPU_SCHED_QUEUE_DEPTH * 3u)
#define ST_TIMEOUT_MS    5000u
#define ST_ERR_BUSY      (-16)
#define ST_PIXEL_POISON  0xDEADBEEFu

/* r=1.0 g=0.2 b=0.6 a=1.0 as B8G8R8A8: each channel is round(f * 255). The
 * values are chosen so the product lands within a hair of an integer, making
 * the expected byte independent of the backend's rounding mode. */
#define F_1_0  0x3F800000u
#define F_0_2  0x3E4CCCCDu
#define F_0_6  0x3F19999Au
#define ST_EXPECT_PIXEL 0xFFFF3399u

typedef struct {
    volatile uint32_t retired;
    volatile int      status;
    volatile uint64_t fence;
    volatile uint64_t completed_at_retire;
    volatile uint32_t order;
} st_probe_t;

static volatile uint32_t g_st_running;
static volatile uint32_t g_st_retire_seq;

/* Jobs hold these until retire, so they outlive the submitting stack frame. */
static gpu3d_bo_t *g_st_bos[1];
static volatile uint32_t g_st_shader_pending;
static volatile uint32_t g_st_demo_busy;
static volatile uint32_t g_st_demo_pending;
static volatile int g_st_demo_status;

#define ST_SHADER_W 32u
#define ST_SHADER_H 32u
#define ST_SHADER_EXPECT 0xFFFF0000u
#define ST_SHADER_CLEAR  0xFF0000FFu
#define ST_DEMO_W 128u
#define ST_DEMO_H 128u

typedef struct __attribute__((packed)) {
    struct __attribute__((packed)) {
        uint32_t magic;
        uint16_t version_major, version_minor;
        uint32_t instr_count, capability_bits, reserved;
    } header;
    uint64_t code[5];
} st_umcs_module_t;

static uint64_t st_umcs_encode_r(uint8_t op, uint16_t rd, uint16_t rs)
{
    return ((uint64_t)op << 56) | ((uint64_t)(rd & 0x3FFu) << 40) |
           ((uint64_t)(rs & 0x3FFu) << 30);
}

static uint64_t st_umcs_encode_r3(uint8_t op, uint16_t rd, uint16_t rs,
                                 uint16_t rt)
{
    return ((uint64_t)op << 56) | ((uint64_t)(rd & 0x3FFu) << 40) |
           ((uint64_t)(rs & 0x3FFu) << 30) |
           ((uint64_t)(rt & 0x3FFu) << 20);
}

static uint64_t st_umcs_encode_i(uint16_t rd, uint32_t imm)
{
    return (2ull << 56) | (1ull << 54) |
           ((uint64_t)(rd & 0x3FFu) << 40) | ((uint64_t)imm << 8);
}

#define ST_UMCS_MAGIC 0x53434D55u

static st_umcs_module_t g_st_vs = {
    { ST_UMCS_MAGIC, 2, 0, 5, 0, 0 },
    { 0, 0, 0, 0, 0 }
};
static st_umcs_module_t g_st_fs = {
    { ST_UMCS_MAGIC, 2, 0, 5, 0, 0 },
    { 0, 0, 0, 0, 0 }
};
static gpu3d_bo_t g_st_shader_bos[2];
static gpu3d_bo_t *g_st_shader_bo_refs[2];
static uint64_t g_st_shader_cookies[2];
static uint32_t g_st_shader_stream[] = {
    GPU3D_CMD_HDR(GPU3D_OP_SET_RENDER_TARGETS, 7),
    1, 0, GPU3D_NO_BO, GPU3D_NO_BO, GPU3D_NO_BO, GPU3D_NO_BO,
    GPU3D_CMD_HDR(GPU3D_OP_CLEAR, 8),
    GPU3D_CLEAR_COLOR, 0, 0, 0x3F800000u, 0x3F800000u, 0x3F800000u, 0,
    GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 6),
    1, 0, 0, GPU3D_FMT_R32G32_FLOAT, 0,
    GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5),
    0, 1, 0, 8,
    GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3), GPU3D_STAGE_VERTEX, 0,
    GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3), GPU3D_STAGE_FRAGMENT, 1,
    GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4), GPU3D_TOPO_TRIANGLE_LIST, 3, 0,
};

static void st_shader_modules_init(void)
{
    g_st_vs.code[0] = st_umcs_encode_r(0x01u, 32, 0);
    g_st_vs.code[1] = st_umcs_encode_r(0x01u, 33, 1);
    g_st_vs.code[2] = st_umcs_encode_i(34, 0x3F000000u);
    g_st_vs.code[3] = st_umcs_encode_i(35, 0x3F800000u);
    g_st_vs.code[4] = st_umcs_encode_r(0x5Fu, 0, 0);

    g_st_fs.code[0] = st_umcs_encode_i(64, 0x3F800000u);
    g_st_fs.code[1] = st_umcs_encode_i(65, 0);
    g_st_fs.code[2] = st_umcs_encode_i(66, 0);
    g_st_fs.code[3] = st_umcs_encode_i(67, 0x3F800000u);
    g_st_fs.code[4] = st_umcs_encode_r(0x5Fu, 0, 0);
}

static int st_shader_pixels_ok(const gpu3d_bo_t *bo)
{
    const volatile uint32_t *center = (const volatile uint32_t *)
        ((const volatile uint8_t *)bo->kva +
         (uint64_t)(ST_SHADER_H / 2u) * bo->pitch_bytes) + ST_SHADER_W / 2u;
    const volatile uint32_t *corner = (const volatile uint32_t *)bo->kva;
    return *center == ST_SHADER_EXPECT && *corner == ST_SHADER_CLEAR;
}

static void st_hex(const char *tag, uint32_t v);

static int st_shader_draw(const sqrm_gpu3d_ops_t *ops)
{
    static const uint32_t vertices[6] = {
        0xBF400000u, 0xBF400000u, 0x3F400000u,
        0xBF400000u, 0x00000000u, 0x3F400000u,
    };
    static uint32_t stream[sizeof(g_st_shader_stream) / sizeof(uint32_t) + 8];
    gpu3d_bo_desc_t desc;
    gpu3d_job_t job;
    gpu_sched_submit_t sub;
    uint64_t fence = 0;
    uint32_t n = 0;
    int rt_created = 0, vb_created = 0, vs_created = 0, fs_created = 0;
    int rc;

    if (!ops->shader_create || !ops->shader_destroy)
        return GPU3D_ERR_NOSYS;
    if (g_st_shader_pending)
        return GPU3D_ERR_IO;

    st_shader_modules_init();
    memset(&desc, 0, sizeof(desc));
    desc.usage = GPU3D_BO_RENDER_TARGET | GPU3D_BO_CPU_MAP;
    desc.placement = GPU3D_PLACE_SYSTEM;
    desc.format = GPU3D_FMT_B8G8R8A8_UNORM;
    desc.width = ST_SHADER_W;
    desc.height = ST_SHADER_H;
    desc.mip_levels = 1;
    rc = ops->bo_create(&desc, &g_st_shader_bos[0]);
    if (rc != GPU3D_OK) return rc;
    rt_created = 1;
    if (!g_st_shader_bos[0].kva || g_st_shader_bos[0].pitch_bytes < ST_SHADER_W * 4u) {
        rc = GPU3D_ERR_INVAL;
        goto cleanup;
    }

    memset(&desc, 0, sizeof(desc));
    desc.size_bytes = sizeof(vertices);
    desc.usage = GPU3D_BO_VERTEX | GPU3D_BO_CPU_MAP;
    desc.placement = GPU3D_PLACE_SYSTEM;
    rc = ops->bo_create(&desc, &g_st_shader_bos[1]);
    if (rc != GPU3D_OK) goto cleanup;
    vb_created = 1;
    if (!g_st_shader_bos[1].kva || g_st_shader_bos[1].size_bytes < sizeof(vertices)) {
        rc = GPU3D_ERR_INVAL;
        goto cleanup;
    }
    memcpy(g_st_shader_bos[1].kva, vertices, sizeof(vertices));

    rc = ops->shader_create(GPU3D_STAGE_VERTEX, (const uint8_t *)&g_st_vs,
                            sizeof(g_st_vs), &g_st_shader_cookies[0]);
    if (rc != GPU3D_OK) goto cleanup;
    vs_created = 1;
    rc = ops->shader_create(GPU3D_STAGE_FRAGMENT, (const uint8_t *)&g_st_fs,
                            sizeof(g_st_fs), &g_st_shader_cookies[1]);
    if (rc != GPU3D_OK) goto cleanup;
    fs_created = 1;

    memcpy(stream, g_st_shader_stream, 15u * sizeof(uint32_t));
    n = 15u;
    stream[n++] = GPU3D_CMD_HDR(GPU3D_OP_SET_VIEWPORT, 7);
    stream[n++] = 0; stream[n++] = 0;
    stream[n++] = 0x42000000u; stream[n++] = 0x42000000u;
    stream[n++] = 0; stream[n++] = 0x3F800000u;
    memcpy(stream + n, g_st_shader_stream + 15,
           sizeof(g_st_shader_stream) - 15u * sizeof(uint32_t));
    n += (uint32_t)(sizeof(g_st_shader_stream) / sizeof(uint32_t)) - 15u;

    g_st_shader_bo_refs[0] = &g_st_shader_bos[0];
    g_st_shader_bo_refs[1] = &g_st_shader_bos[1];
    memset(&job, 0, sizeof(job));
    job.ctx_id = 0xFFFEu;
    job.stream = stream;
    job.dword_count = n;
    job.bos = g_st_shader_bo_refs;
    job.bo_count = 2;
    job.shaders = g_st_shader_cookies;
    job.shader_count = 2;
    memset(&sub, 0, sizeof(sub));
    sub.job = job;
    rc = gpu_sched_submit(&sub, &fence);
    if (rc != GPU3D_OK) goto cleanup;
    g_st_shader_pending = 1;
    rc = gpu_sched_fence_wait(fence, ST_TIMEOUT_MS);
    if (rc != GPU3D_OK) return rc; /* Keep all job storage alive on timeout. */
    g_st_shader_pending = 0;
    if (!st_shader_pixels_ok(&g_st_shader_bos[0])) {
        const volatile uint32_t *c = (const volatile uint32_t *)
            ((const volatile uint8_t *)g_st_shader_bos[0].kva +
             (uint64_t)(ST_SHADER_H / 2u) * g_st_shader_bos[0].pitch_bytes) + ST_SHADER_W / 2u;
        com_write_string(COM1_PORT, "[GPU3D-TEST] shader pixel check failed: ");
        st_hex("center", *c);
        st_hex("corner", *(const volatile uint32_t *)g_st_shader_bos[0].kva);
        st_hex("expC", ST_SHADER_EXPECT);
        com_write_string(COM1_PORT, "\n");
        rc = GPU3D_ERR_IO;
    }

cleanup:
    if (fs_created) ops->shader_destroy(g_st_shader_cookies[1]);
    if (vs_created) ops->shader_destroy(g_st_shader_cookies[0]);
    g_st_shader_cookies[0] = g_st_shader_cookies[1] = 0;
    if (vb_created) ops->bo_destroy(&g_st_shader_bos[1]);
    if (rt_created) ops->bo_destroy(&g_st_shader_bos[0]);
    memset(g_st_shader_bos, 0, sizeof(g_st_shader_bos));
    return rc;
}

static const uint32_t g_st_clear_stream[] = {
    GPU3D_CMD_HDR(GPU3D_OP_SET_RENDER_TARGETS, 7),
    1, 0, GPU3D_NO_BO, GPU3D_NO_BO, GPU3D_NO_BO, GPU3D_NO_BO,
    GPU3D_CMD_HDR(GPU3D_OP_CLEAR, 8),
    GPU3D_CLEAR_COLOR, F_1_0, F_0_2, F_0_6, F_1_0, F_1_0, 0,
};

/* Invalid state intentionally exercises the backend error path. */
static const uint32_t g_st_bad_stream[] = {
    GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4),
    GPU3D_TOPO_TRIANGLE_LIST, 3, 0,
};

static void st_retire(void *cookie, uint64_t fence, int status)
{
    st_probe_t *p = (st_probe_t *)cookie;

    p->fence = fence;
    p->status = status;
    /* The fence must not have signalled yet: the retire callback is what
     * lets a waiter assume its buffers are already released. */
    p->completed_at_retire = gpu_sched_fence_completed();
    p->order = __sync_fetch_and_add(&g_st_retire_seq, 1u);
    __sync_synchronize();
    p->retired = 1;
}

static int st_submit(const uint32_t *stream, uint32_t dwords, st_probe_t *probe,
                     uint64_t *fence)
{
    gpu_sched_submit_t sub;

    memset(&sub, 0, sizeof(sub));
    sub.job.ctx_id = 0xFFFFu;
    sub.job.stream = stream;
    sub.job.dword_count = dwords;
    sub.job.bos = (gpu3d_bo_t *const *)g_st_bos;
    sub.job.bo_count = 1;
    sub.retire = st_retire;
    sub.cookie = probe;
    return gpu_sched_submit(&sub, fence);
}

static int st_pixels_ok(const gpu3d_bo_t *bo, uint32_t expect)
{
    const volatile uint8_t *base = (const volatile uint8_t *)bo->kva;
    uint32_t pitch = bo->pitch_bytes ? bo->pitch_bytes : ST_RT_W * 4u;

    for (uint32_t y = 0; y < ST_RT_H; y++) {
        const volatile uint32_t *row = (const volatile uint32_t *)(base + (uint64_t)y * pitch);
        for (uint32_t x = 0; x < ST_RT_W; x++)
            if (row[x] != expect)
                return 0;
    }
    return 1;
}

static void st_hex(const char *tag, uint32_t v)
{
    char b[24]; int n = 0;
    while (*tag && n < 12) b[n++] = *tag++;
    b[n++] = '='; b[n++] = '0'; b[n++] = 'x';
    for (int sh = 28; sh >= 0; sh -= 4) b[n++] = "0123456789abcdef"[(v >> sh) & 15];
    b[n++] = ' '; b[n] = 0;
    com_write_string(COM1_PORT, b);
}

/* Serial diagnostics for a failed pixel check: status plus what the CPU sees. */
static void st_diag(const char *what, int status, const gpu3d_bo_t *bo)
{
    const volatile uint8_t *base = (const volatile uint8_t *)bo->kva;
    uint32_t pitch = bo->pitch_bytes ? bo->pitch_bytes : ST_RT_W * 4u;
    com_write_string(COM1_PORT, "[GPU3D-TEST] pixel check failed: ");
    com_write_string(COM1_PORT, what);
    com_write_string(COM1_PORT, " ");
    st_hex("status", (uint32_t)status);
    st_hex("px00", *(const volatile uint32_t *)base);
    st_hex("pxLast", *(const volatile uint32_t *)(base + (uint64_t)(ST_RT_H - 1u) * pitch + (ST_RT_W - 1u) * 4u));
    st_hex("pitch", pitch);
    st_hex("expect", ST_EXPECT_PIXEL);
    com_write_string(COM1_PORT, "\n");
}

static void st_poison(const gpu3d_bo_t *bo)
{
    volatile uint8_t *base = (volatile uint8_t *)bo->kva;
    uint32_t pitch = bo->pitch_bytes ? bo->pitch_bytes : ST_RT_W * 4u;

    for (uint32_t y = 0; y < ST_RT_H; y++) {
        volatile uint32_t *row = (volatile uint32_t *)(base + (uint64_t)y * pitch);
        for (uint32_t x = 0; x < ST_RT_W; x++)
            row[x] = ST_PIXEL_POISON;
    }
}

#define ST_BEGIN(bit)   (res->ran_mask |= (bit))
#define ST_FAIL(bit)    (res->fail_mask |= (bit))

int gpu3d_selftest(gpu3d_selftest_result_t *res)
{
    if (!res)
        return GPU3D_ERR_INVAL;
    memset(res, 0, sizeof(*res));
    res->abi_version = GPU3D_ABI_VERSION;

    if (__sync_lock_test_and_set(&g_st_running, 1u)) {
        res->status = ST_ERR_BUSY;
        return ST_ERR_BUSY;
    }

    const sqrm_gpu3d_ops_t *ops = gfx_get_gpu3d_ops();
    if (!ops) {
        res->status = GPU3D_ERR_NOSYS;
        g_st_running = 0;
        return GPU3D_ERR_NOSYS;
    }

    com_write_string(COM1_PORT, "[GPU3D-TEST] start\n");

    /* --- caps ------------------------------------------------------- */
    gpu3d_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    ST_BEGIN(GPU3D_ST_CAPS);
    if (ops->abi_version != GPU3D_ABI_VERSION ||
        ops->caps_query(&caps) != 0 ||
        caps.abi_version != GPU3D_ABI_VERSION ||
        caps.max_render_targets < 1u ||
        caps.max_stream_dwords < (uint32_t)(sizeof(g_st_clear_stream) / 4u))
        ST_FAIL(GPU3D_ST_CAPS);

    /* --- buffer object ----------------------------------------------- */
    gpu3d_bo_desc_t desc;
    static gpu3d_bo_t bo;   /* static: a timed-out job may outlive this call */
    memset(&desc, 0, sizeof(desc));
    memset(&bo, 0, sizeof(bo));
    desc.usage = GPU3D_BO_RENDER_TARGET | GPU3D_BO_CPU_MAP;
    desc.placement = GPU3D_PLACE_SYSTEM;
    desc.format = GPU3D_FMT_B8G8R8A8_UNORM;
    desc.width = ST_RT_W;
    desc.height = ST_RT_H;
    desc.mip_levels = 1;

    ST_BEGIN(GPU3D_ST_BO);
    if (ops->bo_create(&desc, &bo) != 0) {
        ST_FAIL(GPU3D_ST_BO);
        goto out;   /* nothing below can run without a render target */
    }
    if (!bo.kva || !bo.pages || bo.page_count == 0 ||
        bo.size_bytes < (uint64_t)ST_RT_W * ST_RT_H * 4u ||
        bo.pitch_bytes < ST_RT_W * 4u)
        ST_FAIL(GPU3D_ST_BO);
    if (!bo.kva) {
        ops->bo_destroy(&bo);
        goto out;
    }
    g_st_bos[0] = &bo;

    /* --- CLEAR on the worker, plus fence/retire semantics ------------- */
    static st_probe_t probe;
    uint64_t fence = 0;
    int idle_ok = 1;

    memset(&probe, 0, sizeof(probe));
    st_poison(&bo);

    ST_BEGIN(GPU3D_ST_CLEAR);
    ST_BEGIN(GPU3D_ST_FENCE_WAIT);
    ST_BEGIN(GPU3D_ST_RETIRE);
    res->jobs_submitted++;
    if (st_submit(g_st_clear_stream, sizeof(g_st_clear_stream) / 4u, &probe, &fence) != 0) {
        ST_FAIL(GPU3D_ST_CLEAR);
        ST_FAIL(GPU3D_ST_FENCE_WAIT);
        ST_FAIL(GPU3D_ST_RETIRE);
    } else {
        res->last_fence = fence;
        if (gpu_sched_fence_wait(fence, ST_TIMEOUT_MS) != 0) {
            ST_FAIL(GPU3D_ST_FENCE_WAIT);
            ST_FAIL(GPU3D_ST_CLEAR);
            idle_ok = 0;
        } else {
            if (!gpu_sched_fence_signaled(fence) ||
                gpu_sched_fence_wait(fence, 1) != 0 ||
                gpu_sched_fence_completed() < fence)
                ST_FAIL(GPU3D_ST_FENCE_WAIT);
            if (!probe.retired || probe.fence != fence ||
                probe.completed_at_retire >= fence)
                ST_FAIL(GPU3D_ST_RETIRE);
            if (probe.status != 0 || !st_pixels_ok(&bo, ST_EXPECT_PIXEL)) {
                st_diag("CLEAR", probe.status, &bo);
                ST_FAIL(GPU3D_ST_CLEAR);
            }
        }
    }

    /* --- never-issued fence ------------------------------------------- */
    ST_BEGIN(GPU3D_ST_BAD_FENCE);
    if (gpu_sched_fence_wait(res->last_fence + 1000000ull, 10) != GPU3D_ERR_INVAL)
        ST_FAIL(GPU3D_ST_BAD_FENCE);

    /* --- burst: more jobs than the queue holds ------------------------- */
    ST_BEGIN(GPU3D_ST_BURST);
    st_probe_t *seq = idle_ok ? (st_probe_t *)kmalloc(sizeof(st_probe_t) * ST_BURST_JOBS) : 0;
    if (!seq) {
        ST_FAIL(GPU3D_ST_BURST);
    } else {
        uint64_t prev = res->last_fence;
        uint32_t submitted = 0;
        int ok = 1;

        memset(seq, 0, sizeof(st_probe_t) * ST_BURST_JOBS);
        __sync_lock_test_and_set(&g_st_retire_seq, 0u);
        for (uint32_t i = 0; i < ST_BURST_JOBS; i++) {
            uint64_t f = 0;
            if (st_submit(g_st_clear_stream, sizeof(g_st_clear_stream) / 4u,
                          &seq[i], &f) != 0 || f <= prev) {
                ok = 0;
                break;
            }
            prev = f;
            submitted++;
        }
        res->jobs_submitted += submitted;
        res->last_fence = prev;

        if (gpu_sched_wait_idle(ST_TIMEOUT_MS) != 0) {
            ok = 0;
            idle_ok = 0;          /* jobs may still reference seq and bo */
        } else {
            for (uint32_t i = 0; i < submitted; i++) {
                if (!seq[i].retired || seq[i].order != i || seq[i].status != 0 ||
                    seq[i].completed_at_retire >= seq[i].fence ||
                    (i && seq[i].fence <= seq[i - 1].fence))
                    ok = 0;
            }
            if (submitted != ST_BURST_JOBS)
                ok = 0;
        }
        if (!ok)
            ST_FAIL(GPU3D_ST_BURST);
        if (idle_ok)
            kfree(seq);           /* on timeout, leak rather than risk a UAF */
    }

    /* --- failing job still retires and signals -------------------------- */
    ST_BEGIN(GPU3D_ST_ERROR_PATH);
    if (!idle_ok) {
        ST_FAIL(GPU3D_ST_ERROR_PATH);
    } else {
        static st_probe_t bad;
        uint64_t errs = gpu_sched_error_count();

        memset(&bad, 0, sizeof(bad));
        res->jobs_submitted++;
        if (st_submit(g_st_bad_stream, sizeof(g_st_bad_stream) / 4u, &bad, &fence) != 0) {
            ST_FAIL(GPU3D_ST_ERROR_PATH);
        } else {
            res->last_fence = fence;
            if (gpu_sched_fence_wait(fence, ST_TIMEOUT_MS) != 0) {
                ST_FAIL(GPU3D_ST_ERROR_PATH);
                idle_ok = 0;
            } else if (!bad.retired || bad.status >= 0 ||
                       gpu_sched_error_count() != errs + 1u) {
                ST_FAIL(GPU3D_ST_ERROR_PATH);
            }
        }
    }

    /* --- worker is still healthy ---------------------------------------- */
    ST_BEGIN(GPU3D_ST_RECOVER);
    if (!idle_ok) {
        ST_FAIL(GPU3D_ST_RECOVER);
    } else {
        static st_probe_t again;

        memset(&again, 0, sizeof(again));
        st_poison(&bo);
        res->jobs_submitted++;
        if (st_submit(g_st_clear_stream, sizeof(g_st_clear_stream) / 4u, &again, &fence) != 0 ||
            gpu_sched_fence_wait(fence, ST_TIMEOUT_MS) != 0) {
            ST_FAIL(GPU3D_ST_RECOVER);
            idle_ok = 0;
        } else {
            res->last_fence = fence;
            if (!again.retired || again.status != 0 || !st_pixels_ok(&bo, ST_EXPECT_PIXEL)) {
                st_diag("RECOVER", again.status, &bo);
                ST_FAIL(GPU3D_ST_RECOVER);
            }
        }
    }

    /* A real programmable draw: vertex position is transformed by UMCS,
     * the fragment stage writes solid red, and the worker's target is checked. */
    if ((caps.flags & GPU3D_CAPF_PROGRAMMABLE) && idle_ok) {
        ST_BEGIN(GPU3D_ST_SHADER);
        if (st_shader_draw(ops) != GPU3D_OK)
            ST_FAIL(GPU3D_ST_SHADER);
    }

    /* A buffer a pending job may still touch is leaked, never freed. */
    if (idle_ok) {
        ops->bo_destroy(&bo);
        g_st_bos[0] = 0;
    }

out:
    res->errors_total = gpu_sched_error_count();
    res->status = 0;
    com_write_string(COM1_PORT, res->fail_mask ? "[GPU3D-TEST] done: FAILURES\n"
                                               : "[GPU3D-TEST] done: all passed\n");
    g_st_running = 0;
    return 0;
}

int gpu3d_shader_validate(uint32_t stage, const uint8_t *umcs, size_t size)
{
    const sqrm_gpu3d_ops_t *ops = gfx_get_gpu3d_ops();
    uint64_t priv = 0;
    int rc;

    if (!ops || !ops->shader_create || !ops->shader_destroy)
        return GPU3D_ERR_NOSYS;
    if (!umcs || !size || size > 1024u * 1024u)
        return GPU3D_ERR_INVAL;
    rc = ops->shader_create(stage, umcs, size, &priv);
    if (rc == GPU3D_OK)
        ops->shader_destroy(priv);
    return rc;
}

typedef struct __attribute__((packed)) {
    struct __attribute__((packed)) {
        uint32_t magic;
        uint16_t major, minor;
        uint32_t count, caps, reserved;
    } header;
    uint64_t code[35];
} st_demo_vs_t;

typedef struct __attribute__((packed)) {
    struct __attribute__((packed)) {
        uint32_t magic;
        uint16_t major, minor;
        uint32_t count, caps, reserved;
    } header;
    uint64_t code[5];
} st_demo_fs_t;

static void st_demo_retire(void *cookie, uint64_t fence, int status)
{
    (void)cookie;
    (void)fence;
    g_st_demo_status = status;
    __sync_synchronize();
}

int gpu3d_render_demo(uint32_t *pixels, uint32_t width, uint32_t height,
                      uint32_t pitch_bytes, uint32_t angle_bits)
{
    static const uint32_t corners[8][4] = {
        { 0xBF333333u, 0xBF333333u, 0xBF333333u, 0x3F800000u },
        { 0x3F333333u, 0xBF333333u, 0xBF333333u, 0x3F800000u },
        { 0x3F333333u, 0x3F333333u, 0xBF333333u, 0x3F800000u },
        { 0xBF333333u, 0x3F333333u, 0xBF333333u, 0x3F800000u },
        { 0xBF333333u, 0xBF333333u, 0x3F333333u, 0x3F800000u },
        { 0x3F333333u, 0xBF333333u, 0x3F333333u, 0x3F800000u },
        { 0x3F333333u, 0x3F333333u, 0x3F333333u, 0x3F800000u },
        { 0xBF333333u, 0x3F333333u, 0x3F333333u, 0x3F800000u },
    };
    static const uint8_t faces[6][6] = {
        { 0, 1, 2, 0, 2, 3 }, { 4, 6, 5, 4, 7, 6 },
        { 0, 3, 7, 0, 7, 4 }, { 1, 5, 6, 1, 6, 2 },
        { 3, 2, 6, 3, 6, 7 }, { 0, 4, 5, 0, 5, 1 },
    };
    static const uint32_t colors[6][4] = {
        { 0x3DCCCCCDu, 0x3E4CCCCDu, 0x3F800000u, 0x3F800000u },
        { 0x3F800000u, 0, 0, 0x3F800000u },
        { 0x3E4CCCCDu, 0x3F666666u, 0x3E4CCCCDu, 0x3F800000u },
        { 0x3F666666u, 0x3F333333u, 0x3DCCCCCDu, 0x3F800000u },
        { 0x3DCCCCCDu, 0x3F666666u, 0x3F666666u, 0x3F800000u },
        { 0x3F666666u, 0x3DCCCCCDu, 0x3F666666u, 0x3F800000u },
    };
    static st_demo_vs_t vs = { { ST_UMCS_MAGIC, 2, 0, 35, 0, 0 }, { 0 } };
    static st_demo_fs_t fs = { { ST_UMCS_MAGIC, 2, 0, 5, 0, 0 }, { 0 } };
    static gpu3d_bo_t bos[3];
    static gpu3d_bo_t *bo_refs[3];
    static uint64_t shader_cookies[2];
    static uint32_t vertices[36u * 8u];
    static const uint32_t stream[] = {
        GPU3D_CMD_HDR(GPU3D_OP_SET_RENDER_TARGETS, 7),
        1, 0, GPU3D_NO_BO, GPU3D_NO_BO, GPU3D_NO_BO, 2,
        GPU3D_CMD_HDR(GPU3D_OP_CLEAR, 8),
        GPU3D_CLEAR_COLOR | GPU3D_CLEAR_DEPTH,
        0x3DCCCCCDu, 0x3DCCCCCDu, 0x3D4CCCCDu, 0x3F800000u,
        0x3F800000u, 0,
        GPU3D_CMD_HDR(GPU3D_OP_SET_VIEWPORT, 7),
        0, 0, 0x43000000u, 0x43000000u, 0, 0x3F800000u,
        GPU3D_CMD_HDR(GPU3D_OP_SET_DEPTH_STENCIL, 5),
        1, 1, GPU3D_CMP_LESS, 0,
        GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 10),
        2, 0, 0, GPU3D_FMT_R32G32B32A32_FLOAT, 0,
        0, 16, GPU3D_FMT_R32G32B32A32_FLOAT, 1,
        GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5), 0, 1, 0, 32,
        GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3), GPU3D_STAGE_VERTEX, 0,
        GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3), GPU3D_STAGE_FRAGMENT, 1,
        GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4), GPU3D_TOPO_TRIANGLE_LIST, 36, 0,
    };
    const sqrm_gpu3d_ops_t *ops = gfx_get_gpu3d_ops();
    gpu3d_bo_desc_t desc;
    gpu_sched_submit_t submit;
    uint64_t fence = 0;
    uint32_t vi = 0;
    int made[3] = { 0, 0, 0 }, made_vs = 0, made_fs = 0;
    int rc = GPU3D_ERR_INVAL;

    if (!pixels || width != ST_DEMO_W || height != ST_DEMO_H ||
        pitch_bytes < width * 4u)
        return GPU3D_ERR_INVAL;
    if (!ops || !ops->shader_create || !ops->shader_destroy)
        return GPU3D_ERR_NOSYS;
    if (__sync_lock_test_and_set(&g_st_demo_busy, 1u))
        return GPU3D_ERR_IO;
    if (g_st_demo_pending) {
        rc = GPU3D_ERR_IO;
        goto out;
    }

    vs.code[0] = st_umcs_encode_i(68, angle_bits);
    vs.code[1] = st_umcs_encode_i(69, 0x3F333333u);
    vs.code[2] = st_umcs_encode_i(70, 0x3FC00000u);
    vs.code[3] = st_umcs_encode_i(71, 0x404CCCCDu);
    vs.code[4] = st_umcs_encode_i(72, 0x3F000000u);
    vs.code[5] = st_umcs_encode_i(73, 0x3E4CCCCDu);
    vs.code[6] = st_umcs_encode_r(0x41u, 75, 68);
    vs.code[7] = st_umcs_encode_r(0x42u, 76, 68);
    vs.code[8] = st_umcs_encode_r3(0x32u, 80, 2, 75);
    vs.code[9] = st_umcs_encode_r3(0x32u, 81, 0, 76);
    vs.code[10] = st_umcs_encode_r3(0x31u, 82, 81, 80);
    vs.code[11] = st_umcs_encode_r3(0x32u, 83, 2, 76);
    vs.code[12] = st_umcs_encode_r3(0x32u, 84, 0, 75);
    vs.code[13] = st_umcs_encode_r3(0x30u, 87, 83, 84);
    vs.code[14] = st_umcs_encode_r3(0x32u, 77, 68, 69);
    vs.code[15] = st_umcs_encode_r(0x41u, 78, 77);
    vs.code[16] = st_umcs_encode_r(0x42u, 79, 77);
    vs.code[17] = st_umcs_encode_r3(0x32u, 80, 87, 78);
    vs.code[18] = st_umcs_encode_r3(0x32u, 81, 1, 79);
    vs.code[19] = st_umcs_encode_r3(0x31u, 85, 81, 80);
    vs.code[20] = st_umcs_encode_r3(0x32u, 86, 87, 79);
    vs.code[21] = st_umcs_encode_r3(0x32u, 88, 1, 78);
    vs.code[22] = st_umcs_encode_r3(0x30u, 87, 86, 88);
    vs.code[23] = st_umcs_encode_r3(0x32u, 32, 82, 70);
    vs.code[24] = st_umcs_encode_r3(0x32u, 33, 85, 70);
    /* Outputs r32..r39 are written once and never read back. */
    vs.code[25] = st_umcs_encode_r3(0x31u, 90, 71, 87);
    vs.code[26] = st_umcs_encode_r3(0x32u, 91, 90, 72);
    vs.code[27] = st_umcs_encode_r3(0x32u, 89, 87, 73);
    vs.code[28] = st_umcs_encode_r3(0x30u, 34, 91, 89);
    vs.code[29] = st_umcs_encode_r(0x01u, 35, 90);
    vs.code[30] = st_umcs_encode_r(0x01u, 36, 4);
    vs.code[31] = st_umcs_encode_r(0x01u, 37, 5);
    vs.code[32] = st_umcs_encode_r(0x01u, 38, 6);
    vs.code[33] = st_umcs_encode_r(0x01u, 39, 7);
    vs.code[34] = st_umcs_encode_r(0x5Fu, 0, 0);
    fs.code[0] = st_umcs_encode_r(0x01u, 64, 0);
    fs.code[1] = st_umcs_encode_r(0x01u, 65, 1);
    fs.code[2] = st_umcs_encode_r(0x01u, 66, 2);
    fs.code[3] = st_umcs_encode_r(0x01u, 67, 3);
    fs.code[4] = st_umcs_encode_r(0x5Fu, 0, 0);

    for (uint32_t face = 0; face < 6; face++) {
        for (uint32_t v = 0; v < 6; v++) {
            const uint32_t *position = corners[faces[face][v]];
            for (uint32_t c = 0; c < 4; c++) vertices[vi++] = position[c];
            for (uint32_t c = 0; c < 4; c++) vertices[vi++] = colors[face][c];
        }
    }

    memset(&desc, 0, sizeof(desc));
    desc.usage = GPU3D_BO_RENDER_TARGET | GPU3D_BO_CPU_MAP;
    desc.placement = GPU3D_PLACE_SYSTEM;
    desc.format = GPU3D_FMT_B8G8R8A8_UNORM;
    desc.width = ST_DEMO_W; desc.height = ST_DEMO_H; desc.mip_levels = 1;
    rc = ops->bo_create(&desc, &bos[0]);
    if (rc != GPU3D_OK) goto out;
    made[0] = 1;

    memset(&desc, 0, sizeof(desc));
    desc.usage = GPU3D_BO_DEPTH_STENCIL | GPU3D_BO_CPU_MAP;
    desc.placement = GPU3D_PLACE_SYSTEM;
    desc.format = GPU3D_FMT_D32_FLOAT;
    desc.width = ST_DEMO_W; desc.height = ST_DEMO_H; desc.mip_levels = 1;
    rc = ops->bo_create(&desc, &bos[2]);
    if (rc != GPU3D_OK) goto out;
    made[2] = 1;

    memset(&desc, 0, sizeof(desc));
    desc.size_bytes = sizeof(vertices);
    desc.usage = GPU3D_BO_VERTEX | GPU3D_BO_CPU_MAP;
    desc.placement = GPU3D_PLACE_SYSTEM;
    rc = ops->bo_create(&desc, &bos[1]);
    if (rc != GPU3D_OK) goto out;
    made[1] = 1;
    if (!bos[0].kva || !bos[1].kva || !bos[2].kva ||
        bos[1].size_bytes < sizeof(vertices) ||
        bos[0].pitch_bytes < ST_DEMO_W * 4u ||
        bos[2].pitch_bytes < ST_DEMO_W * 4u) {
        rc = GPU3D_ERR_INVAL;
        goto out;
    }
    memcpy(bos[1].kva, vertices, sizeof(vertices));

    rc = ops->shader_create(GPU3D_STAGE_VERTEX, (const uint8_t *)&vs,
                            sizeof(vs), &shader_cookies[0]);
    if (rc != GPU3D_OK) goto out;
    made_vs = 1;
    rc = ops->shader_create(GPU3D_STAGE_FRAGMENT, (const uint8_t *)&fs,
                            sizeof(fs), &shader_cookies[1]);
    if (rc != GPU3D_OK) goto out;
    made_fs = 1;

    bo_refs[0] = &bos[0]; bo_refs[1] = &bos[1]; bo_refs[2] = &bos[2];
    memset(&submit, 0, sizeof(submit));
    submit.job.ctx_id = 0xFFFDu;
    submit.job.stream = stream;
    submit.job.dword_count = sizeof(stream) / sizeof(stream[0]);
    submit.job.bos = bo_refs;
    submit.job.bo_count = 3;
    submit.job.shaders = shader_cookies;
    submit.job.shader_count = 2;
    g_st_demo_status = GPU3D_ERR_IO;
    submit.retire = st_demo_retire;
    rc = gpu_sched_submit(&submit, &fence);
    if (rc != GPU3D_OK) goto out;
    g_st_demo_pending = 1;
    rc = gpu_sched_fence_wait(fence, ST_TIMEOUT_MS);
    if (rc != GPU3D_OK) goto out;
    g_st_demo_pending = 0;
    if (g_st_demo_status != GPU3D_OK) {
        rc = g_st_demo_status;
        goto out;
    }
    uint32_t colored_pixels = 0;
    for (uint32_t y = 0; y < ST_DEMO_H; y++) {
        const uint32_t *row = (const uint32_t *)((const uint8_t *)bos[0].kva +
                                                 (uint64_t)y * bos[0].pitch_bytes);
        for (uint32_t x = 0; x < ST_DEMO_W; x++)
            if (row[x] != 0xFF1A1A0Du) colored_pixels++;
    }
    if (*(const uint32_t *)((const uint8_t *)bos[0].kva +
            (uint64_t)(ST_DEMO_H / 2u) * bos[0].pitch_bytes +
            (ST_DEMO_W / 2u) * 4u) == 0xFF1A1A0Du ||
        colored_pixels < 1000u) {
        rc = GPU3D_ERR_IO;
        goto out;
    }
    for (uint32_t y = 0; y < height; y++)
        memcpy((uint8_t *)pixels + (uint64_t)y * pitch_bytes,
               (const uint8_t *)bos[0].kva + (uint64_t)y * bos[0].pitch_bytes,
               width * 4u);
    rc = GPU3D_OK;

out:
    if (!g_st_demo_pending) {
        if (made_fs) ops->shader_destroy(shader_cookies[1]);
        if (made_vs) ops->shader_destroy(shader_cookies[0]);
        shader_cookies[0] = shader_cookies[1] = 0;
        if (made[1]) ops->bo_destroy(&bos[1]);
        if (made[2]) ops->bo_destroy(&bos[2]);
        if (made[0]) ops->bo_destroy(&bos[0]);
        memset(bos, 0, sizeof(bos));
    }
    __sync_lock_release(&g_st_demo_busy);
    return rc;
}