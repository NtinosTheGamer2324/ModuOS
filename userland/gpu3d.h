/* SPDX-License-Identifier: GPL-2.0-only
 *
 * gpu3d.h - hardware-neutral 3D contract between MVC3 (the DRM layer) and
 * GPU backends (MB2GPU reference, VMSVGA translator, ...).
 *
 * Backends implement sqrm_gpu3d_ops_t and expose it through the appended
 * gpu3d member of sqrm_gpu_device_t (caps & SQRM_GPU_CAP_3D_PIPELINE).
 * MVC3 owns sessions, handle tables, refcounts and validation; a backend
 * only ever sees validated jobs and its own opaque cookies.
 *
 * This file exists twice: include/moduos/kernel/gpu3d.h (kernel) and
 * sdk/sqrm_gpu3d.h (modules). Keep them byte-identical.
 */
#ifndef MODUOS_GPU3D_H
#define MODUOS_GPU3D_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GPU3D_ABI_VERSION 1u

/* Negative errno values, spelled out so modules need no errno header. */
#define GPU3D_OK           0
#define GPU3D_ERR_NOMEM  (-12)
#define GPU3D_ERR_INVAL  (-22)
#define GPU3D_ERR_NOSYS  (-38)
#define GPU3D_ERR_IO     (-5)

/* Shader stages; values match sqrm_shader_stage_t. */
#define GPU3D_STAGE_VERTEX    1u
#define GPU3D_STAGE_FRAGMENT  2u
#define GPU3D_STAGE_COMPUTE   3u
#define GPU3D_STAGE_COUNT     4u /* array dimension, indexed by stage */

/* ------------------------------------------------------------------ */
/* Formats                                                            */
/* ------------------------------------------------------------------ */

typedef enum {
    GPU3D_FMT_INVALID = 0,
    GPU3D_FMT_B8G8R8A8_UNORM,
    GPU3D_FMT_B8G8R8X8_UNORM,
    GPU3D_FMT_R8G8B8A8_UNORM,
    GPU3D_FMT_R8_UNORM,
    GPU3D_FMT_R32_FLOAT,
    GPU3D_FMT_R32G32_FLOAT,
    GPU3D_FMT_R32G32B32_FLOAT,
    GPU3D_FMT_R32G32B32A32_FLOAT,
    GPU3D_FMT_R16_UINT,
    GPU3D_FMT_R32_UINT,
    GPU3D_FMT_D32_FLOAT,
    GPU3D_FMT_D24_UNORM_S8_UINT,
    GPU3D_FMT_COUNT
} gpu3d_format_t;

/* ------------------------------------------------------------------ */
/* Buffer objects                                                     */
/* ------------------------------------------------------------------ */

#define GPU3D_BO_VERTEX         (1u << 0)
#define GPU3D_BO_INDEX          (1u << 1)
#define GPU3D_BO_CONSTANT       (1u << 2)
#define GPU3D_BO_SAMPLED        (1u << 3)
#define GPU3D_BO_RENDER_TARGET  (1u << 4)
#define GPU3D_BO_DEPTH_STENCIL  (1u << 5)
#define GPU3D_BO_SCANOUT        (1u << 6)
#define GPU3D_BO_CPU_MAP        (1u << 7) /* userland may mmap it */
/* The owner reports every CPU write with MVC3 BO_DIRTY. The backend then only
 * re-uploads what was reported (gpu3d_dirty_t) instead of the whole object.
 * Without this flag the backend assumes any CPU write may have happened. */
#define GPU3D_BO_DIRTY_TRACKED  (1u << 8)
/* Linear buffer a compute shader may read and write (SET_STORAGE_BUFFER).
 * Only valid on backends that advertise GPU3D_CAPF_COMPUTE; MVC3 rejects it
 * everywhere else. It may be combined with the other linear usages. */
#define GPU3D_BO_STORAGE        (1u << 9)
#define GPU3D_BO_USAGE_MASK     0x3FFu
/* Usage bits that exist since ABI v1 and that every backend understands.
 * MVC3 masks with this unless the backend has GPU3D_CAPF_COMPUTE. */
#define GPU3D_BO_USAGE_MASK_V1  0x1FFu

typedef enum {
    GPU3D_PLACE_ANY = 0, /* backend decides */
    GPU3D_PLACE_SYSTEM,  /* system RAM */
    GPU3D_PLACE_VRAM     /* preferred; backend may fall back to system RAM */
} gpu3d_placement_t;

/* Linear buffer: width == height == 0. Image: width/height > 0. */
typedef struct {
    uint64_t size_bytes;     /* linear buffers; ignored for images */
    uint32_t usage;          /* GPU3D_BO_* */
    uint32_t placement;      /* gpu3d_placement_t */
    uint32_t format;         /* gpu3d_format_t; images only */
    uint32_t width;
    uint32_t height;
    uint32_t mip_levels;     /* 0 is treated as 1 */
} gpu3d_bo_desc_t;

/* Filled in by the backend. The pages list is what lets MVC3 map the
 * object into a process without knowing how the backend allocated it. */
typedef struct {
    uint64_t        priv;        /* backend cookie, opaque to MVC3 */
    uint64_t        size_bytes;  /* actual, page-rounded */
    const uint64_t *pages;       /* 4 KiB physical page bases; backend-owned */
    uint32_t        page_count;
    uint32_t        pitch_bytes; /* images; row 0 of mip 0 */
    void           *kva;         /* kernel mapping if contiguous, else NULL */
    gpu3d_bo_desc_t desc;
} gpu3d_bo_t;

/* ------------------------------------------------------------------ */
/* Pipeline state (all members are uint32_t so sizes are dword-exact) */
/* ------------------------------------------------------------------ */

typedef enum { GPU3D_BLEND_ZERO = 0, GPU3D_BLEND_ONE, GPU3D_BLEND_SRC_ALPHA,
               GPU3D_BLEND_INV_SRC_ALPHA, GPU3D_BLEND_DST_ALPHA,
               GPU3D_BLEND_INV_DST_ALPHA, GPU3D_BLEND_SRC_COLOR,
               GPU3D_BLEND_INV_SRC_COLOR, GPU3D_BLEND_DST_COLOR,
               GPU3D_BLEND_INV_DST_COLOR, GPU3D_BLEND_FACTOR_COUNT
} gpu3d_blend_factor_t;

typedef enum { GPU3D_BLEND_OP_ADD = 0, GPU3D_BLEND_OP_SUB,
               GPU3D_BLEND_OP_REV_SUB, GPU3D_BLEND_OP_MIN,
               GPU3D_BLEND_OP_MAX, GPU3D_BLEND_OP_COUNT
} gpu3d_blend_op_t;

typedef enum { GPU3D_CMP_NEVER = 0, GPU3D_CMP_LESS, GPU3D_CMP_EQUAL,
               GPU3D_CMP_LEQUAL, GPU3D_CMP_GREATER, GPU3D_CMP_NOTEQUAL,
               GPU3D_CMP_GEQUAL, GPU3D_CMP_ALWAYS, GPU3D_CMP_COUNT
} gpu3d_cmp_t;

typedef enum { GPU3D_CULL_NONE = 0, GPU3D_CULL_FRONT, GPU3D_CULL_BACK,
               GPU3D_CULL_COUNT } gpu3d_cull_t;

typedef enum { GPU3D_FILTER_NEAREST = 0, GPU3D_FILTER_LINEAR,
               GPU3D_FILTER_COUNT } gpu3d_filter_t;

typedef enum { GPU3D_WRAP_REPEAT = 0, GPU3D_WRAP_CLAMP, GPU3D_WRAP_MIRROR,
               GPU3D_WRAP_COUNT } gpu3d_wrap_t;

typedef enum { GPU3D_TOPO_TRIANGLE_LIST = 0, GPU3D_TOPO_TRIANGLE_STRIP,
               GPU3D_TOPO_LINE_LIST, GPU3D_TOPO_POINT_LIST,
               GPU3D_TOPO_COUNT } gpu3d_topology_t;

typedef struct {
    uint32_t enable;
    uint32_t src_color, dst_color, color_op;  /* gpu3d_blend_*_t */
    uint32_t src_alpha, dst_alpha, alpha_op;
    uint32_t write_mask;                      /* bit0 R .. bit3 A */
} gpu3d_blend_t;

/* Stencil is reserved: v1 backends must ignore stencil_enable == 0 only. */
typedef struct {
    uint32_t depth_test;
    uint32_t depth_write;
    uint32_t depth_func;                      /* gpu3d_cmp_t */
    uint32_t stencil_enable;                  /* must be 0 in v1 */
} gpu3d_depth_stencil_t;

typedef struct {
    uint32_t cull_mode;                       /* gpu3d_cull_t */
    uint32_t front_ccw;
    uint32_t scissor_enable;
    uint32_t reserved;
} gpu3d_raster_t;

typedef struct {
    uint32_t min_filter, mag_filter;          /* gpu3d_filter_t */
    uint32_t wrap_u, wrap_v;                  /* gpu3d_wrap_t */
} gpu3d_sampler_t;

#define GPU3D_MAX_RENDER_TARGETS  4u
#define GPU3D_MAX_VERTEX_SLOTS    8u
#define GPU3D_MAX_VERTEX_ATTRS    8u
#define GPU3D_MAX_CONST_SLOTS     4u
#define GPU3D_MAX_TEXTURE_SLOTS   8u
#define GPU3D_NO_BO               0xFFFFFFFFu

/* Compute (only with GPU3D_CAPF_COMPUTE). The limits are the OpenGL ES 3.1
 * minimums so every compute-capable host can honour them. Dispatches inside
 * one job run in order with an implicit full memory barrier between them, and
 * the last one is complete before the job's fence signals. */
#define GPU3D_MAX_STORAGE_SLOTS        4u
#define GPU3D_STORAGE_ALIGN            256u     /* offset granularity, bytes */
#define GPU3D_COMPUTE_MAX_INVOCATIONS  128u     /* x * y * z per work group  */
#define GPU3D_COMPUTE_MAX_LOCAL_X      128u
#define GPU3D_COMPUTE_MAX_LOCAL_Y      128u
#define GPU3D_COMPUTE_MAX_LOCAL_Z      64u
#define GPU3D_COMPUTE_MAX_SHARED       16384u   /* bytes of shared memory    */
#define GPU3D_COMPUTE_MAX_GROUPS       65535u   /* per dimension             */
/* SET_STORAGE_BUFFER flags */
#define GPU3D_STORAGE_WRITE            (1u << 0) /* shader may write it; the  */
                                                 /* result is read back to the */
                                                 /* CPU copy after the job     */

/* ------------------------------------------------------------------ */
/* Command stream                                                     */
/*                                                                    */
/* A stream is an array of 32-bit words. Each command starts with a   */
/* header word GPU3D_CMD_HDR(op, total_dwords) followed by its        */
/* payload. "bo" and "shader" payload words are indices into the job's*/
/* lists, never handles or pointers; MVC3 resolves handles and holds  */
/* references before the job is queued. Floats travel as IEEE-754 bits*/
/* Payload length is fixed per opcode except SET_VERTEX_LAYOUT.       */
/* ------------------------------------------------------------------ */

#define GPU3D_CMD_HDR(op, n)  ((((uint32_t)(op)) << 16) | ((uint32_t)(n) & 0xFFFFu))
#define GPU3D_CMD_OP(h)       ((uint32_t)(h) >> 16)
#define GPU3D_CMD_LEN(h)      ((uint32_t)(h) & 0xFFFFu)

typedef enum {
    GPU3D_OP_NOP = 0,
    GPU3D_OP_SET_RENDER_TARGETS,  /* count, color_bo[4], depth_bo        */
    GPU3D_OP_SET_VIEWPORT,        /* x, y, w, h, zmin, zmax (floats)     */
    GPU3D_OP_SET_SCISSOR,         /* x, y, w, h                          */
    GPU3D_OP_SET_BLEND,           /* gpu3d_blend_t                       */
    GPU3D_OP_SET_DEPTH_STENCIL,   /* gpu3d_depth_stencil_t               */
    GPU3D_OP_SET_RASTER,          /* gpu3d_raster_t                      */
    GPU3D_OP_SET_SAMPLER,         /* slot, gpu3d_sampler_t               */
    GPU3D_OP_SET_VERTEX_LAYOUT,   /* attr_count, {slot,offset,fmt,loc}[] */
    GPU3D_OP_SET_VERTEX_BUFFER,   /* slot, bo, offset, stride            */
    GPU3D_OP_SET_INDEX_BUFFER,    /* bo, offset, index_bits (16 or 32)   */
    GPU3D_OP_SET_CONSTANT_BUFFER, /* stage, slot, bo, offset, size       */
    GPU3D_OP_SET_TEXTURE,         /* stage, slot, bo                     */
    GPU3D_OP_BIND_SHADER,         /* stage, shader (or GPU3D_NO_BO)      */
    GPU3D_OP_CLEAR,               /* flags, r, g, b, a, depth, stencil   */
    GPU3D_OP_DRAW,                /* topology, vertex_count, first       */
    GPU3D_OP_DRAW_INDEXED,        /* topology, index_count, first, base  */
    GPU3D_OP_COPY_IMAGE,          /* dst, src, dx, dy, sx, sy, w, h      */
    GPU3D_OP_PRESENT,             /* bo, x, y, w, h -> active scanout     */
                                  /* or bo, sx, sy, w, h, dx, dy          */
    /* Compute. Appended so no existing opcode number moves. */
    GPU3D_OP_SET_STORAGE_BUFFER,  /* slot, bo (or GPU3D_NO_BO), offset,   */
                                  /* size, flags (GPU3D_STORAGE_*)        */
    GPU3D_OP_DISPATCH,            /* groups_x, groups_y, groups_z         */
    GPU3D_OP_COUNT
} gpu3d_op_t;

#define GPU3D_CLEAR_COLOR    (1u << 0)
#define GPU3D_CLEAR_DEPTH    (1u << 1)
#define GPU3D_CLEAR_STENCIL  (1u << 2)

typedef struct {
    uint32_t slot;
    uint32_t offset;
    uint32_t format;   /* gpu3d_format_t, float or normalized formats */
    uint32_t location; /* shader input register */
} gpu3d_vertex_attr_t;

/* Per-BO CPU-write report that travels with a job (parallel to bos[]).
 * flags == 0: no tracking, treat the BO as fully dirty (legacy behaviour).
 * VALID without ANY: nothing changed since the last job, the device copy is
 * current. VALID|ANY: only the rect changed. Images: texels, x1/y1 exclusive.
 * Linear buffers: x0..x1 is a byte range, y is unused. */
#define GPU3D_DIRTY_VALID  (1u << 0)
#define GPU3D_DIRTY_ANY    (1u << 1)
typedef struct {
    uint32_t flags;
    uint32_t x0, y0, x1, y1;
} gpu3d_dirty_t;

/* One validated unit of work. All pointers stay valid until the retire
 * callback of the submission that carries it has run. */
typedef struct {
    uint64_t               fence;        /* assigned by gpu_sched */
    uint32_t               ctx_id;       /* MVC3 context, for accounting */
    const uint32_t        *stream;
    uint32_t               dword_count;
    gpu3d_bo_t *const     *bos;
    uint32_t               bo_count;
    const uint64_t        *shaders;      /* backend cookies from shader_create */
    uint32_t               shader_count;
    const gpu3d_dirty_t   *dirty;        /* NULL, or bo_count entries */
} gpu3d_job_t;

/* ------------------------------------------------------------------ */
/* Capabilities and the backend ops table                             */
/* ------------------------------------------------------------------ */

#define GPU3D_CAPF_PROGRAMMABLE  (1u << 0) /* executes UMCS shaders */
#define GPU3D_CAPF_VRAM          (1u << 1) /* has dedicated video memory */
#define GPU3D_CAPF_DEPTH         (1u << 2)
#define GPU3D_CAPF_COMPUTE       (1u << 3) /* GPU3D_STAGE_COMPUTE, STORAGE   */
                                           /* buffers and GPU3D_OP_DISPATCH  */

typedef struct {
    uint32_t abi_version;
    uint32_t flags;               /* GPU3D_CAPF_* */
    uint32_t max_texture_dim;
    uint32_t max_render_targets;
    uint32_t max_vertex_attrs;
    uint32_t max_stream_dwords;   /* largest job the backend accepts */
    uint64_t max_bo_bytes;
    uint64_t vram_bytes;          /* 0 when GPU3D_CAPF_VRAM is not set */
} gpu3d_caps_t;

/* execute() runs on the gpu_sched worker thread, may block, and completes
 * the job before returning: 0 on success, negative GPU3D_ERR_* otherwise.
 * It trusts the stream; MVC3 has already bounds-checked every index,
 * length and enum. A backend that fences asynchronously waits on its own
 * hardware fence inside execute(). */
typedef struct sqrm_gpu3d_ops {
    uint32_t abi_version;         /* GPU3D_ABI_VERSION */
    uint32_t size;                /* sizeof(sqrm_gpu3d_ops_t) of the module */

    int  (*caps_query)(gpu3d_caps_t *out);
    int  (*bo_create)(const gpu3d_bo_desc_t *desc, gpu3d_bo_t *out);
    void (*bo_destroy)(gpu3d_bo_t *bo);
    int  (*shader_create)(uint32_t stage, const uint8_t *umcs, size_t size,
                          uint64_t *out_priv);
    void (*shader_destroy)(uint64_t priv);
    int  (*execute)(const gpu3d_job_t *job);
} sqrm_gpu3d_ops_t;

/* ------------------------------------------------------------------ */
/* Queue/worker self-test                                             */
/*                                                                    */
/* Implemented by the kernel (gpu_selftest.c) against whichever       */
/* backend is active; the result travels to userland through          */
/* MVC3_CMD_GPU3D_SELFTEST. fail_mask bits are GPU3D_ST_*.            */
/* ------------------------------------------------------------------ */

#define GPU3D_ST_CAPS        (1u << 0) /* ops table sane, caps_query works   */
#define GPU3D_ST_BO          (1u << 1) /* bo create/destroy, pages, kva      */
#define GPU3D_ST_CLEAR       (1u << 2) /* worker runs a float CLEAR; pixels  */
#define GPU3D_ST_FENCE_WAIT  (1u << 3) /* fence_wait / signaled agree        */
#define GPU3D_ST_RETIRE      (1u << 4) /* retire runs before fence signals   */
#define GPU3D_ST_BURST       (1u << 5) /* 3x queue depth, in-order fences    */
#define GPU3D_ST_BAD_FENCE   (1u << 6) /* never-issued fence -> INVAL        */
#define GPU3D_ST_ERROR_PATH  (1u << 7) /* failing job still retires/signals  */
#define GPU3D_ST_RECOVER     (1u << 8) /* worker still healthy afterwards    */
#define GPU3D_ST_SHADER      (1u << 9) /* UMCS draw writes expected pixels    */
#define GPU3D_ST_COUNT       10u

typedef struct {
    uint32_t abi_version;     /* GPU3D_ABI_VERSION */
    int32_t  status;          /* 0 = ran; GPU3D_ERR_NOSYS = no backend */
    uint32_t ran_mask;        /* GPU3D_ST_* attempted */
    uint32_t fail_mask;       /* GPU3D_ST_* failed */
    uint64_t last_fence;      /* highest fence issued by the test */
    uint64_t errors_total;    /* gpu_sched_error_count() afterwards */
    uint32_t jobs_submitted;
    uint32_t reserved;
} gpu3d_selftest_result_t;

#ifdef __cplusplus
}
#endif

#endif /* MODUOS_GPU3D_H */
