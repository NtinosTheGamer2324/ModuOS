/* Included by virtiogpu_sqrm.c, after virtiogpu_2d.c. */

/* ------------------------------------------------------------------ */
/* GPU3D backend: the MVC3 command stream translated to VirGL          */
/*                                                                     */
/* Covered: buffer objects, render targets, clear, viewport, scissor,  */
/* blend, depth, raster state, vertex/index buffers, triangle draws,   */
/* UMCS vertex/fragment shaders (umcs_tgsi.c), constant buffers,       */
/* textures and samplers, image copy and present, and compute          */
/* (storage buffers + dispatch), which is only advertised once a real  */
/* dispatch has produced the right answer on this host.                */
/*                                                                     */
/* Coherency rule: the host resource is the source of truth for every   */
/* BO whose guest backing is not CPU-mapped. CPU-mapped BOs are synced   */
/* from guest memory on upload and written ones are read back before     */
/* execute() returns (that readback also orders the host GPU).            */
/*                                                                     */
/* execute() only ever runs on the single gpu_sched worker (and once   */
/* at init, before the ops are published), so its state is static.     */
/* ------------------------------------------------------------------ */

#include "include/umcs_tgsi.h"

#define VG3D_MAX_DIM           2048u
#define VG3D_MAX_BO_BYTES      (16u * 1024u * 1024u)
#define VG3D_MAX_STREAM        4096u          /* GPU3D dwords per job */
#define VG3D_CMD_BYTES         16384u
#define VG3D_CMD_DWORDS        (VG3D_CMD_BYTES / 4u)

/* VirGL wire values (virgl_protocol.h / virgl_hw.h / gallium p_defines.h) */
#define VG3D_CCMD_CREATE_OBJECT       1u
#define VG3D_CCMD_BIND_OBJECT         2u
#define VG3D_CCMD_DESTROY_OBJECT      3u
#define VG3D_CCMD_SET_VIEWPORT        4u
#define VG3D_CCMD_SET_FRAMEBUFFER     5u
#define VG3D_CCMD_SET_VERTEX_BUFFERS  6u
#define VG3D_CCMD_CLEAR               7u
#define VG3D_CCMD_DRAW_VBO            8u
#define VG3D_CCMD_SET_INDEX_BUFFER   11u
#define VG3D_CCMD_SET_SCISSOR        15u
#define VG3D_CCMD_BLIT               16u
#define VG3D_CCMD_RESOURCE_INLINE_WRITE  9u
#define VG3D_CCMD_SET_SAMPLER_VIEWS  10u
#define VG3D_CCMD_BIND_SAMPLER_STATES    18u
#define VG3D_CCMD_SET_UNIFORM_BUFFER 27u
#define VG3D_CCMD_COPY_REGION        17u
#define VG3D_CCMD_BIND_SHADER        31u
#define VG3D_CCMD_SET_SHADER_BUFFERS 34u
#define VG3D_CCMD_MEMORY_BARRIER     36u
#define VG3D_CCMD_LAUNCH_GRID        37u

#define VG3D_OBJ_BLEND            1u
#define VG3D_OBJ_RASTERIZER       2u
#define VG3D_OBJ_DSA              3u
#define VG3D_OBJ_SHADER           4u
#define VG3D_OBJ_VERTEX_ELEMENTS  5u
#define VG3D_OBJ_SAMPLER_VIEW     6u
#define VG3D_OBJ_SAMPLER_STATE    7u
#define VG3D_OBJ_SURFACE          8u

/* Object handles are fixed: at most one object of each role is alive. */
#define VG3D_H_VS        1u
#define VG3D_H_FS        2u
#define VG3D_H_BLEND     3u
#define VG3D_H_DSA       4u
#define VG3D_H_RASTER    5u
#define VG3D_H_VE        6u
#define VG3D_H_CBUF      7u
#define VG3D_H_ZSURF     8u
#define VG3D_H_SHADER0   32u                    /* + shader table slot */
#define VG3D_H_SVIEW0    128u                   /* + stage * 8 + unit  */
#define VG3D_H_SSTATE0   144u                   /* + stage * 8 + unit  */

#define VG3D_MAX_SHADERS    64u
#define VG3D_TGSI_SMALL     (64u * 1024u)
#define VG3D_TGSI_LARGE     (256u * 1024u)
#define VG3D_CONST_BYTES    65536u              /* one uniform block   */
#define VG3D_INLINE_CHUNK   8192u

/* How present() makes sure the host GPU finished the blit (and every draw
 * before it) before the next frame rewrites buffers:
 *   0  nothing; rely on GL ordering only
 *   1  fenced SUBMIT_3D: completes only when the host's fence poll retires
 *      it, which is timer driven on QEMU and costs milliseconds per frame
 *   2  1x1 TRANSFER_FROM_HOST of the source: same guarantee (the driver
 *      already uses it in vg3d_wait_draws), but answered inline by the
 *      controlq handler with no fence poll in the way                      */
#ifndef VG3D_PRESENT_SYNC
#define VG3D_PRESENT_SYNC   2
#endif

/* shader table slot states */
#define VG3D_SH_FREE     0u
#define VG3D_SH_BUSY     1u                     /* being filled or freed */
#define VG3D_SH_LIVE     2u
#define VG3D_SH_DEAD     3u                     /* destroyed, not reaped */

#define VG3D_SHADER_VERTEX     0u
#define VG3D_SHADER_FRAGMENT   1u
#define VG3D_SHADER_COMPUTE    5u               /* PIPE_SHADER_COMPUTE */
/* PIPE_BARRIER_*: every bit the host knows, applied after each dispatch */
#define VG3D_BARRIER_ALL       0x3FFFu
#define VG3D_TARGET_BUFFER     0u

#define VG3D_FMT_B8G8R8A8      1u
#define VG3D_FMT_B8G8R8X8      2u
#define VG3D_FMT_Z32_FLOAT    18u
#define VG3D_FMT_Z24S8        19u
#define VG3D_FMT_R32_FLOAT    28u
#define VG3D_FMT_R32G32_FLOAT 29u
#define VG3D_FMT_R32G32B32_FLOAT    30u
#define VG3D_FMT_R32G32B32A32_FLOAT 31u
#define VG3D_FMT_R8_UNORM     64u
#define VG3D_FMT_R8G8B8A8     67u

#define VG3D_BIND_DEPTH_STENCIL   (1u << 0)
#define VG3D_BIND_RENDER_TARGET   (1u << 1)
#define VG3D_BIND_SAMPLER_VIEW    (1u << 3)
#define VG3D_BIND_VERTEX_BUFFER   (1u << 4)
#define VG3D_BIND_INDEX_BUFFER    (1u << 5)
#define VG3D_BIND_CONSTANT_BUFFER (1u << 6)
#define VG3D_BIND_SHADER_BUFFER   (1u << 14)

typedef struct {
    uint32_t     res_id;
    uint32_t     bpp;            /* 0 for linear buffers */
    uint8_t      written;        /* GPU wrote it, guest copy is stale */
    uint8_t      uploaded;       /* host resource has valid contents */
    uint8_t      gpu_owned;      /* the GPU has rendered into it: the host
                                  * copy is authoritative, never re-upload */
    uint32_t     busy_epoch;     /* last submission epoch using it */
    dma_buffer_t mem;            /* guest backing, physically contiguous */
    uint64_t    *pages;
} vg3d_bo_t;

typedef struct {
    const gpu3d_bo_t *bo;
    uint32_t offset, stride;
} vg3d_vb_t;

/* shader_create runs on the caller's thread, so it only translates. The
 * host object is made by the worker at first use and lives as long as the
 * shader; a destroyed one is reaped by the worker before its next job. */
typedef struct {
    uint32_t state;              /* VG3D_SH_*, accessed atomically */
    uint32_t stage;              /* GPU3D_STAGE_* */
    uint32_t bytes;              /* TGSI length including the NUL */
    uint32_t samp_mask, cb_mask;
    uint32_t ssbo_mask;          /* compute: storage slots the shader uses */
    uint32_t shared_bytes;       /* compute: shared memory to reserve      */
    uint32_t local[3];           /* compute: work-group shape              */
    int      hosted;             /* worker only */
    char    *text;
} vg3d_shader_t;

typedef struct {
    const gpu3d_bo_t *bo;
    uint32_t offset, size;
} vg3d_cb_t;

typedef struct {
    const gpu3d_bo_t *bo;
    uint32_t offset, size, flags;
} vg3d_ssbo_t;

typedef struct {
    const gpu3d_job_t    *job;
    const gpu3d_bo_t     *rt, *depth;
    uint32_t              vp[6];                 /* float bits */
    int                   have_vp;
    uint32_t              scissor[4];
    gpu3d_blend_t         blend;
    gpu3d_depth_stencil_t ds;
    gpu3d_raster_t        rs;
    uint32_t              nattr;
    gpu3d_vertex_attr_t   attr[GPU3D_MAX_VERTEX_ATTRS];
    vg3d_vb_t             vb[GPU3D_MAX_VERTEX_SLOTS];
    const gpu3d_bo_t     *ib;
    uint32_t              ib_off, ib_bits;
    const vg3d_shader_t  *sh[3];                 /* NULL: fixed; 0 VS, 1 FS, 2 CS */
    vg3d_cb_t             cb[3][GPU3D_MAX_CONST_SLOTS];
    uint8_t               cb_dirty[3];
    uint8_t               cb_inflight[3];        /* read by a queued draw */
    vg3d_ssbo_t           ssbo[GPU3D_MAX_STORAGE_SLOTS];
    uint8_t               ssbo_live;             /* bound on the host      */
    const gpu3d_bo_t     *drawn_rt;              /* target of the last draw */
    const gpu3d_bo_t     *tex[2][GPU3D_MAX_TEXTURE_SLOTS];
    gpu3d_sampler_t       smp[GPU3D_MAX_TEXTURE_SLOTS];
    uint16_t              sv_live, ss_live;      /* bit per stage * 8 + unit */
    uint32_t              live;                  /* bit per object handle */
    int                   dirty;                 /* draw state needs re-emit */
} vg3d_state_t;

static vg3d_state_t g_3d_st;
static dma_buffer_t g_3d_cmd;
static uint32_t     g_3d_used;          /* dwords queued in g_3d_cmd */
static int          g_3d_rc;            /* sticky submit error */
static uint8_t      g_3d_bound;         /* pipeline state was touched */
static uint32_t     g_3d_submit_epoch;  /* bumped after each executed job */
static uint32_t     g_3d_sync_epoch;    /* epoch known complete on the host */
static dma_buffer_t g_3d_sync;          /* NOP stream for BO destroy fences */
static dma_buffer_t g_3d_const_mem;     /* default attribute values */
static uint32_t     g_3d_const_res;
static vg3d_shader_t g_3d_shaders[VG3D_MAX_SHADERS];
static int           g_3d_programmable;
static int           g_3d_compute;       /* proven by vg3d_probe_compute() */
static uint32_t      g_3d_ssbo_bind = VG3D_BIND_SHADER_BUFFER;

/* uniform blocks, one per stage (VS, FS, CS) and slot, and the texture for
 * empty units */
static uint32_t     g_3d_cb_res[3][GPU3D_MAX_CONST_SLOTS];
static uint32_t     g_3d_cb_len[3][GPU3D_MAX_CONST_SLOTS];  /* nonzero bytes */
static dma_buffer_t g_3d_cb_mem[3][GPU3D_MAX_CONST_SLOTS];

/* GPU3D stage index (0 VS, 1 FS, 2 CS) to VirGL shader type */
static inline uint32_t vg3d_vtype(uint32_t idx)
{
    return idx == 2u ? VG3D_SHADER_COMPUTE : idx;
}
static uint32_t     g_3d_dummy_res;
static dma_buffer_t g_3d_dummy_mem;

/* The fixed pipeline, in VirGL's shader text (TGSI). Matches the software
 * backend: location 0 is the position, location 1 becomes the colour. */
static const char g_3d_vs_text[] =
    "VERT\n"
    "DCL IN[0]\n"
    "DCL IN[1]\n"
    "DCL OUT[0], POSITION\n"
    "DCL OUT[1], GENERIC[0]\n"
    "DCL OUT[2], GENERIC[1]\n"
    "DCL OUT[3], GENERIC[2]\n"
    "DCL OUT[4], GENERIC[3]\n"
    "DCL OUT[5], GENERIC[4]\n"
    "DCL OUT[6], GENERIC[5]\n"
    "DCL OUT[7], GENERIC[6]\n"
    "DCL OUT[8], GENERIC[7]\n"
    "IMM[0] FLT32 {0.0, 0.0, 0.0, 0.0}\n"
    "  0: MOV OUT[0], IN[0]\n"
    "  1: MOV OUT[1], IN[1]\n"
    "  2: MOV OUT[2], IMM[0]\n"
    "  3: MOV OUT[3], IMM[0]\n"
    "  4: MOV OUT[4], IMM[0]\n"
    "  5: MOV OUT[5], IMM[0]\n"
    "  6: MOV OUT[6], IMM[0]\n"
    "  7: MOV OUT[7], IMM[0]\n"
    "  8: MOV OUT[8], IMM[0]\n"
    "  9: END\n";

static const char g_3d_fs_text[] =
    "FRAG\n"
    "DCL IN[0], GENERIC[0], PERSPECTIVE\n"
    "DCL OUT[0], COLOR\n"
    "  0: MOV OUT[0], IN[0]\n"
    "  1: END\n";

/* --------------------------- float bits ----------------------------- */

static inline float vg3d_f(uint32_t u)
{
    union { uint32_t u; float f; } c;
    c.u = u;
    return c.f;
}

static inline uint32_t vg3d_u(float f)
{
    union { uint32_t u; float f; } c;
    c.f = f;
    return c.u;
}

/* --------------------------- resources ------------------------------ */

static uint32_t vg3d_new_res_id(void)
{
    uint64_t irqf;
    if (vg_display_lock(&irqf) != 0) return 0;
    uint32_t id = vg_alloc_resource_id();
    vg_display_unlock(irqf);
    return id;
}

/* Host resource + guest backing + attach to our context. On failure nothing
 * is left behind (the backing is leaked only if the host keeps a reference). */
static int vg3d_res_create(vg_res3d_desc_t *d, size_t bytes, uint32_t *out_id,
                           dma_buffer_t *mem)
{
    vg_zero(mem, sizeof(*mem));
    if (g_api->dma_alloc(mem, bytes, 4096) != 0 || !mem->virt) {
        vg_zero(mem, sizeof(*mem));
        return GPU3D_ERR_NOMEM;
    }
    vg_zero(mem->virt, mem->size);

    d->resource_id = vg3d_new_res_id();
    if (!d->resource_id || vg_virgl_resource_create_3d(d) != 0) {
        g_api->dma_free(mem);
        return GPU3D_ERR_IO;
    }
    if (vg_resource_attach(d->resource_id, mem->phys, (uint32_t)mem->size) != 0) {
        (void)vg_resource_unref(d->resource_id);
        g_api->dma_free(mem);
        return GPU3D_ERR_IO;
    }
    if (vg_virgl_ctx_resource(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
                              g_virgl_ctx_id, d->resource_id) != 0) {
        vg_release_backing(d->resource_id, mem);
        return GPU3D_ERR_IO;
    }
    *out_id = d->resource_id;
    return GPU3D_OK;
}

static void vg3d_res_destroy(uint32_t res_id, dma_buffer_t *mem)
{
    (void)vg_virgl_ctx_resource(VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE,
                                g_virgl_ctx_id, res_id);
    vg_release_backing(res_id, mem);
}

static uint32_t vg3d_format(uint32_t fmt, uint32_t *bpp)
{
    *bpp = 4;
    switch (fmt) {
    case GPU3D_FMT_B8G8R8A8_UNORM:    return VG3D_FMT_B8G8R8A8;
    case GPU3D_FMT_B8G8R8X8_UNORM:    return VG3D_FMT_B8G8R8X8;
    case GPU3D_FMT_R8G8B8A8_UNORM:    return VG3D_FMT_R8G8B8A8;
    case GPU3D_FMT_R8_UNORM:          *bpp = 1; return VG3D_FMT_R8_UNORM;
    case GPU3D_FMT_D32_FLOAT:         return VG3D_FMT_Z32_FLOAT;
    case GPU3D_FMT_D24_UNORM_S8_UINT: return VG3D_FMT_Z24S8;
    default:                          *bpp = 0; return 0;
    }
}

static int vg3d_caps_query(gpu3d_caps_t *out)
{
    if (!out) return GPU3D_ERR_INVAL;
    vg_zero(out, sizeof(*out));
    out->abi_version        = GPU3D_ABI_VERSION;
    out->flags              = GPU3D_CAPF_DEPTH |
                              (g_3d_programmable ? GPU3D_CAPF_PROGRAMMABLE : 0u) |
                              (g_3d_compute ? GPU3D_CAPF_COMPUTE : 0u);
    out->max_texture_dim    = VG3D_MAX_DIM;
    out->max_render_targets = 1;
    out->max_vertex_attrs   = GPU3D_MAX_VERTEX_ATTRS;
    out->max_stream_dwords  = VG3D_MAX_STREAM;
    out->max_bo_bytes       = VG3D_MAX_BO_BYTES;
    return GPU3D_OK;
}

static int vg3d_bo_create(const gpu3d_bo_desc_t *desc, gpu3d_bo_t *out)
{
    if (!desc || !out) return GPU3D_ERR_INVAL;

    vg_res3d_desc_t d;
    vg_zero(&d, sizeof(d));
    d.depth = 1;
    d.array_size = 1;

    uint64_t size;
    uint32_t bpp = 0, pitch = 0;

    if (!desc->width && !desc->height) {
        size = desc->size_bytes;
        d.target = VG3D_TARGET_BUFFER;
        d.format = VG3D_FMT_R8_UNORM;
        /* VirGL takes exactly one buffer bind bit; GL buffers are untyped,
         * so a BO with several usages still works for all of them. */
        d.bind = (desc->usage & GPU3D_BO_STORAGE) ? g_3d_ssbo_bind :
                 (desc->usage & GPU3D_BO_VERTEX) ? VG3D_BIND_VERTEX_BUFFER :
                 (desc->usage & GPU3D_BO_INDEX) ? VG3D_BIND_INDEX_BUFFER :
                 (desc->usage & GPU3D_BO_CONSTANT) ? VG3D_BIND_CONSTANT_BUFFER :
                 VG3D_BIND_VERTEX_BUFFER;
        /* page-rounded: MVC3 lets the app use all of bo->size_bytes */
        d.width = (uint32_t)((size + 4095u) & ~4095ull);
        d.height = 1;
    } else {
        d.format = vg3d_format(desc->format, &bpp);
        if (!desc->width || !desc->height || !d.format ||
            desc->width > VG3D_MAX_DIM || desc->height > VG3D_MAX_DIM ||
            desc->mip_levels > 1)
            return GPU3D_ERR_INVAL;
        d.target = VIRGL_TARGET_TEXTURE_2D;
        if (desc->format == GPU3D_FMT_D32_FLOAT ||
            desc->format == GPU3D_FMT_D24_UNORM_S8_UINT)
            d.bind = VG3D_BIND_DEPTH_STENCIL;
        else
            d.bind = VG3D_BIND_RENDER_TARGET | VG3D_BIND_SAMPLER_VIEW;
        d.width = desc->width;
        d.height = desc->height;
        pitch = desc->width * bpp;
        size  = (uint64_t)pitch * desc->height;
    }
    if (!size || size > VG3D_MAX_BO_BYTES) return GPU3D_ERR_INVAL;
    size = (size + 4095u) & ~4095ull;

    vg3d_bo_t *p = (vg3d_bo_t *)g_api->kmalloc(sizeof(*p));
    if (!p) return GPU3D_ERR_NOMEM;
    vg_zero(p, sizeof(*p));
    p->bpp = bpp;
    uint32_t page_count = (uint32_t)(size >> 12);
    p->pages = (uint64_t *)g_api->kmalloc(sizeof(uint64_t) * page_count);
    if (!p->pages) {
        g_api->kfree(p);
        return GPU3D_ERR_NOMEM;
    }

    int rc = vg3d_res_create(&d, (size_t)size, &p->res_id, &p->mem);
    if (rc != GPU3D_OK) {
        g_api->kfree(p->pages);
        g_api->kfree(p);
        return rc;
    }
    for (uint32_t i = 0; i < page_count; i++)
        p->pages[i] = p->mem.phys + ((uint64_t)i << 12);

    vg_zero(out, sizeof(*out));
    out->priv        = (uint64_t)(uintptr_t)p;
    out->size_bytes  = size;
    out->pages       = p->pages;
    out->page_count  = page_count;
    out->pitch_bytes = pitch;
    out->kva         = p->mem.virt;
    vg_copy(&out->desc, desc, sizeof(*desc));
    return GPU3D_OK;
}

static void vg3d_sync_gpu(void)
{
    if (!g_virgl_ctx_id || !g_3d_sync.virt) return;
    uint32_t epoch = __atomic_load_n(&g_3d_submit_epoch, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&g_3d_sync_epoch, __ATOMIC_ACQUIRE) == epoch)
        return;
    vg_mb();
    if (vg_virgl_submit_3d_fenced(g_virgl_ctx_id, g_3d_sync.phys, 4u) == 0)
        __atomic_store_n(&g_3d_sync_epoch, epoch, __ATOMIC_RELEASE);
}

static void vg3d_bo_destroy(gpu3d_bo_t *bo)
{
    if (!bo || !bo->priv) return;
    vg3d_bo_t *p = (vg3d_bo_t *)(uintptr_t)bo->priv;
    uint32_t synced = __atomic_load_n(&g_3d_sync_epoch, __ATOMIC_ACQUIRE);
    uint32_t busy = __atomic_load_n(&p->busy_epoch, __ATOMIC_ACQUIRE);
    if (busy && (int32_t)(busy - synced) > 0)
        vg3d_sync_gpu();
    vg3d_res_destroy(p->res_id, &p->mem);
    g_api->kfree(p->pages);
    g_api->kfree(p);
    bo->priv = 0;
    bo->pages = NULL;
    bo->kva = NULL;
}

/* --------------------------- shaders -------------------------------- */

static int vg3d_slot_take(vg3d_shader_t *s, uint32_t from)
{
    return __atomic_compare_exchange_n(&s->state, &from, VG3D_SH_BUSY, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void vg3d_slot_release(vg3d_shader_t *s)
{
    if (s->text) g_api->kfree(s->text);
    s->text = NULL;
    s->hosted = 0;
    __atomic_store_n(&s->state, VG3D_SH_FREE, __ATOMIC_RELEASE);
}

static vg3d_shader_t *vg3d_slot_alloc(void)
{
    for (uint32_t i = 0; i < VG3D_MAX_SHADERS; i++)
        if (vg3d_slot_take(&g_3d_shaders[i], VG3D_SH_FREE))
            return &g_3d_shaders[i];
    /* dead shaders the host never saw can be recycled right here */
    for (uint32_t i = 0; i < VG3D_MAX_SHADERS; i++) {
        vg3d_shader_t *s = &g_3d_shaders[i];
        if (!vg3d_slot_take(s, VG3D_SH_DEAD)) continue;
        if (!s->hosted) {
            if (s->text) g_api->kfree(s->text);
            s->text = NULL;
            return s;
        }
        __atomic_store_n(&s->state, VG3D_SH_DEAD, __ATOMIC_RELEASE);
    }
    return NULL;
}

static int vg3d_shader_create(uint32_t stage, const uint8_t *umcs, size_t size,
                              uint64_t *out_priv)
{
    if (!umcs || !out_priv) return GPU3D_ERR_INVAL;
    if (stage != GPU3D_STAGE_VERTEX && stage != GPU3D_STAGE_FRAGMENT &&
        !(stage == GPU3D_STAGE_COMPUTE && g_3d_compute))
        return GPU3D_ERR_NOSYS;

    UMCS_TgsiWork *work = (UMCS_TgsiWork *)g_api->kmalloc(sizeof(*work));
    if (!work) return GPU3D_ERR_NOMEM;

    UMCS_TgsiResult r;
    char *text = NULL;
    int rc = GPU3D_ERR_NOMEM;

    for (uint32_t cap = VG3D_TGSI_SMALL; cap <= VG3D_TGSI_LARGE; cap *= 4u) {
        char *buf = (char *)g_api->kmalloc(cap);
        if (!buf) break;
        UMCS_TgsiStatus st = umcs_to_tgsi(umcs, size,
                                          stage == GPU3D_STAGE_VERTEX ? UMCS_TGSI_VERTEX :
                                          stage == GPU3D_STAGE_COMPUTE ? UMCS_TGSI_COMPUTE
                                                                       : UMCS_TGSI_FRAGMENT,
                                          work, buf, cap, &r);
        if (st == UMCS_TGSI_OK) {
            text = (char *)g_api->kmalloc(r.length + 1u);
            if (text) vg_copy(text, buf, r.length + 1u);
            g_api->kfree(buf);
            break;
        }
        g_api->kfree(buf);
        if (st != UMCS_TGSI_ERR_OVERFLOW || cap == VG3D_TGSI_LARGE) {
            vlog(" {WARN} shader rejected: ");
            vputs(umcs_tgsi_status_str(st));
            vputs(", instruction "); vput_dec(r.instr_index); vputs("\n");
            rc = st == UMCS_TGSI_ERR_UNSUPPORTED ? GPU3D_ERR_NOSYS : GPU3D_ERR_INVAL;
            break;
        }
    }
    g_api->kfree(work);
    if (!text) return rc;

    vg3d_shader_t *s = vg3d_slot_alloc();
    if (!s) {
        g_api->kfree(text);
        return GPU3D_ERR_NOMEM;
    }
    s->stage     = stage;
    s->bytes     = (uint32_t)r.length + 1u;
    s->samp_mask = r.samp_used;
    s->cb_mask   = r.cb_used;
    s->ssbo_mask = r.ssbo_used;
    s->shared_bytes = r.shared_bytes;
    s->local[0] = r.local_size[0]; s->local[1] = r.local_size[1]; s->local[2] = r.local_size[2];
    s->hosted    = 0;
    s->text      = text;
    __atomic_store_n(&s->state, VG3D_SH_LIVE, __ATOMIC_RELEASE);
    *out_priv = (uint64_t)(s - g_3d_shaders) + 1u;
    return GPU3D_OK;
}

static void vg3d_shader_destroy(uint64_t priv)
{
    if (!priv || priv > VG3D_MAX_SHADERS) return;
    uint32_t live = VG3D_SH_LIVE;
    (void)__atomic_compare_exchange_n(&g_3d_shaders[priv - 1u].state, &live,
                                      VG3D_SH_DEAD, 0, __ATOMIC_ACQ_REL,
                                      __ATOMIC_ACQUIRE);
}

/* --------------------------- transfers ------------------------------ */

static int vg3d_upload(const gpu3d_bo_t *bo, const gpu3d_dirty_t *dirty)
{
    vg3d_bo_t *p = (vg3d_bo_t *)(uintptr_t)bo->priv;
    uint32_t x0 = 0, y0 = 0, x1, y1;

    /* A constant-only buffer never reaches the host through a transfer:
     * vg3d_emit_constants() copies the bound range into the uniform block
     * with RESOURCE_INLINE_WRITE on every job, straight from bo->kva. A
     * TRANSFER_TO_HOST here would be a second, fully synchronous controlq
     * round trip per frame that nothing ever reads. */
    if (!p->bpp && (bo->desc.usage & GPU3D_BO_CONSTANT) &&
        !(bo->desc.usage & ~(GPU3D_BO_CONSTANT | GPU3D_BO_CPU_MAP |
                             GPU3D_BO_DIRTY_TRACKED)))
        return GPU3D_OK;

    if (p->bpp) { x1 = bo->desc.width; y1 = bo->desc.height; }
    else        { x1 = (uint32_t)bo->size_bytes; y1 = 1; }

    if (p->uploaded) {
        if (p->written) return GPU3D_OK;
        if (!(bo->desc.usage & GPU3D_BO_CPU_MAP)) return GPU3D_OK;
        /* A render/depth target the GPU has already drawn into is read back
         * after every job, so guest memory only ever mirrors the host copy.
         * Re-uploading it (the whole 1 MB colour target, every frame) just
         * sends the pixels back to where they came from. CPU writes to such
         * a target must be reported through DIRTY_TRACKED to reach the host. */
        if (p->gpu_owned &&
            (bo->desc.usage & (GPU3D_BO_RENDER_TARGET | GPU3D_BO_DEPTH_STENCIL)) &&
            !(bo->desc.usage & GPU3D_BO_DIRTY_TRACKED))
            return GPU3D_OK;
        if ((bo->desc.usage & GPU3D_BO_DIRTY_TRACKED) && dirty &&
            (dirty->flags & GPU3D_DIRTY_VALID)) {
            if (!(dirty->flags & GPU3D_DIRTY_ANY)) return GPU3D_OK;
            if (dirty->x0 > x0) x0 = dirty->x0;
            if (dirty->x1 < x1) x1 = dirty->x1;
            if (p->bpp) {
                if (dirty->y0 > y0) y0 = dirty->y0;
                if (dirty->y1 < y1) y1 = dirty->y1;
            }
            if (x0 >= x1 || y0 >= y1) return GPU3D_OK;
        }
    }

    vg_box_t box;
    box.x = x0; box.y = y0; box.z = 0;
    box.w = x1 - x0; box.h = y1 - y0; box.d = 1;
    uint32_t stride = p->bpp ? bo->pitch_bytes : 0;
    uint64_t offset = p->bpp ? (uint64_t)y0 * stride + (uint64_t)x0 * p->bpp : x0;
    if (vg_virgl_transfer_3d(VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D,
                             g_virgl_ctx_id, p->res_id, &box, offset, 0,
                             stride, 0) != 0)
        return GPU3D_ERR_IO;
    p->uploaded = 1;
    return GPU3D_OK;
}

static int vg3d_readback(const gpu3d_bo_t *bo)
{
    vg3d_bo_t *p = (vg3d_bo_t *)(uintptr_t)bo->priv;
    vg_box_t box;
    box.x = 0; box.y = 0; box.z = 0;
    if (p->bpp) { box.w = bo->desc.width; box.h = bo->desc.height; }
    else        { box.w = (uint32_t)bo->size_bytes; box.h = 1; }   /* linear: R8 bytes */
    box.d = 1;
    if (vg_virgl_transfer_3d(VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D,
                             g_virgl_ctx_id, p->res_id, &box, 0, 0,
                             bo->pitch_bytes, 0) != 0)
        return GPU3D_ERR_IO;
    vg_mb();
    p->written = 0;
    return GPU3D_OK;
}

/* ------------------------- command encoding ------------------------- */

static void vg3d_submit_mode(int fence)
{
    if (g_3d_used && !g_3d_rc) {
        vg_mb();
        int rc = fence
               ? vg_virgl_submit_3d_fenced(g_virgl_ctx_id, g_3d_cmd.phys,
                                           g_3d_used * 4u)
               : vg_virgl_submit_3d(g_virgl_ctx_id, g_3d_cmd.phys,
                                    g_3d_used * 4u);
        if (rc != 0) g_3d_rc = GPU3D_ERR_IO;
    }
    g_3d_used = 0;
}

static void vg3d_submit(void)
{
    vg3d_submit_mode(0);
}

static void vg3d_submit_fenced(void)
{
    vg3d_submit_mode(1);
}

/* Reserve a whole command; returns the payload (len dwords). */
static uint32_t *vg3d_cmd(uint32_t cmd, uint32_t obj, uint32_t len)
{
    if (g_3d_used + len + 1u > VG3D_CMD_DWORDS) vg3d_submit();
    uint32_t *p = (uint32_t *)g_3d_cmd.virt + g_3d_used;
    g_3d_used += len + 1u;
    p[0] = VIRGL_CMD0(cmd, obj, len);
    return p + 1;
}

/* (Re)create the single object of one role. */
static uint32_t *vg3d_object(uint32_t obj, uint32_t handle, uint32_t len)
{
    if (g_3d_st.live & (1u << handle)) {
        uint32_t *d = vg3d_cmd(VG3D_CCMD_DESTROY_OBJECT, obj, 1);
        d[0] = handle;
    }
    g_3d_st.live |= 1u << handle;
    uint32_t *p = vg3d_cmd(VG3D_CCMD_CREATE_OBJECT, obj, len);
    p[0] = handle;
    return p;
}

static void vg3d_bind(uint32_t obj, uint32_t handle)
{
    uint32_t *p = vg3d_cmd(VG3D_CCMD_BIND_OBJECT, obj, 1);
    p[0] = handle;
    g_3d_bound = 1;
}

/* Text longer than the command buffer goes over in several commands. */
static void vg3d_create_shader(uint32_t handle, uint32_t type,
                               const char *text, uint32_t bytes,
                               uint32_t so_or_local_mem)
{
    const uint32_t max_chunk = (VG3D_CMD_DWORDS - 6u) * 4u;
    uint32_t off = 0;

    while (off < bytes) {
        uint32_t n = bytes - off > max_chunk ? max_chunk : bytes - off;
        uint32_t words = (n + 3u) / 4u;
        uint32_t *p = vg3d_cmd(VG3D_CCMD_CREATE_OBJECT, VG3D_OBJ_SHADER, 5u + words);
        p[0] = handle;
        p[1] = type;
        p[2] = off ? (off | 0x80000000u) : bytes;  /* total first, then offset */
        p[3] = bytes;            /* token budget: never more than one per byte */
        p[4] = so_or_local_mem;  /* graphics: stream-output count (0);
                                  * compute: bytes of shared memory */
        p[5 + words - 1] = 0;
        vg_copy(&p[5], text + off, n);
        off += n;
    }
}

static void vg3d_bind_shader(uint32_t handle, uint32_t type)
{
    uint32_t *p = vg3d_cmd(VG3D_CCMD_BIND_SHADER, 0, 2);
    p[0] = handle;
    p[1] = type;
}

static uint32_t vg3d_res_of(const gpu3d_bo_t *bo)
{
    return ((const vg3d_bo_t *)(uintptr_t)bo->priv)->res_id;
}

static void vg3d_mark_written(const gpu3d_bo_t *bo)
{
    vg3d_bo_t *p = (vg3d_bo_t *)(uintptr_t)bo->priv;
    p->written = 1;
    p->gpu_owned = 1;
}

static void vg3d_surface(uint32_t handle, const gpu3d_bo_t *bo)
{
    uint32_t bpp;
    uint32_t *p = vg3d_object(VG3D_OBJ_SURFACE, handle, 5);
    p[1] = vg3d_res_of(bo);
    p[2] = vg3d_format(bo->desc.format, &bpp);
    p[3] = 0;                    /* level */
    p[4] = 0;                    /* layers */
}

static void vg3d_set_framebuffer(void)
{
    vg3d_state_t *st = &g_3d_st;
    if (st->rt)    vg3d_surface(VG3D_H_CBUF, st->rt);
    if (st->depth) vg3d_surface(VG3D_H_ZSURF, st->depth);

    uint32_t n = st->rt ? 1u : 0u;
    uint32_t *p = vg3d_cmd(VG3D_CCMD_SET_FRAMEBUFFER, 0, 2u + n);
    p[0] = n;
    p[1] = st->depth ? VG3D_H_ZSURF : 0;
    if (n) p[2] = VG3D_H_CBUF;
    g_3d_bound = 1;
}

static uint32_t vg3d_blend_factor(uint32_t f)
{
    static const uint8_t map[GPU3D_BLEND_FACTOR_COUNT] = {
        0x11, 0x01, 0x03, 0x13, 0x04, 0x14, 0x02, 0x12, 0x05, 0x15
    };
    return f < GPU3D_BLEND_FACTOR_COUNT ? map[f] : 0x01;
}

static void vg3d_emit_state(void)
{
    vg3d_state_t *st = &g_3d_st;
    uint32_t *p;

    /* blend (GPU3D blend ops and write mask bits equal Gallium's) */
    p = vg3d_object(VG3D_OBJ_BLEND, VG3D_H_BLEND, 11);
    p[1] = 0;
    p[2] = 0;
    uint32_t rt0 = (st->blend.write_mask & 0xFu) << 27;
    if (st->blend.enable) {
        rt0 |= 1u |
               (st->blend.color_op & 7u) << 1 |
               vg3d_blend_factor(st->blend.src_color) << 4 |
               vg3d_blend_factor(st->blend.dst_color) << 9 |
               (st->blend.alpha_op & 7u) << 14 |
               vg3d_blend_factor(st->blend.src_alpha) << 17 |
               vg3d_blend_factor(st->blend.dst_alpha) << 22;
    }
    p[3] = rt0;
    for (int i = 4; i < 11; i++) p[i] = 0;
    vg3d_bind(VG3D_OBJ_BLEND, VG3D_H_BLEND);

    /* depth. The software backend writes depth even with the test off,
     * GL does not, so that case becomes "test ALWAYS". */
    p = vg3d_object(VG3D_OBJ_DSA, VG3D_H_DSA, 5);
    uint32_t s0 = 0;
    if (st->depth && (st->ds.depth_test || st->ds.depth_write)) {
        uint32_t func = st->ds.depth_test ? (st->ds.depth_func & 7u)
                                          : (uint32_t)GPU3D_CMP_ALWAYS;
        s0 = 1u | (st->ds.depth_write ? 2u : 0u) | func << 2;
    }
    p[1] = s0;
    p[2] = 0;
    p[3] = 0;
    p[4] = 0;
    vg3d_bind(VG3D_OBJ_DSA, VG3D_H_DSA);

    /* rasterizer: depth clip, 0..w clip volume, pixel centres at .5 */
    p = vg3d_object(VG3D_OBJ_RASTERIZER, VG3D_H_RASTER, 9);
    uint32_t cull = st->rs.cull_mode == GPU3D_CULL_FRONT ? 1u :
                    st->rs.cull_mode == GPU3D_CULL_BACK  ? 2u : 0u;
    p[1] = (1u << 1) | (1u << 2) | (1u << 29) |
           cull << 8 |
           (st->rs.scissor_enable ? 1u << 14 : 0u) |
           (st->rs.front_ccw ? 1u << 15 : 0u);
    p[2] = vg3d_u(1.0f);         /* point size */
    p[3] = 0;                    /* sprite coord enable */
    p[4] = 0;
    p[5] = vg3d_u(1.0f);         /* line width */
    p[6] = 0; p[7] = 0; p[8] = 0;
    vg3d_bind(VG3D_OBJ_RASTERIZER, VG3D_H_RASTER);

    /* viewport: NDC y up, row 0 at the top */
    float x = 0, y = 0, w = (float)st->rt->desc.width;
    float h = (float)st->rt->desc.height, zn = 0.0f, zf = 1.0f;
    if (st->have_vp) {
        x = vg3d_f(st->vp[0]); y = vg3d_f(st->vp[1]);
        w = vg3d_f(st->vp[2]); h = vg3d_f(st->vp[3]);
        zn = vg3d_f(st->vp[4]); zf = vg3d_f(st->vp[5]);
    }
    p = vg3d_cmd(VG3D_CCMD_SET_VIEWPORT, 0, 7);
    p[0] = 0;
    p[1] = vg3d_u(w * 0.5f);
    p[2] = vg3d_u(h * -0.5f);
    p[3] = vg3d_u(zf - zn);
    p[4] = vg3d_u(x + w * 0.5f);
    p[5] = vg3d_u(y + h * 0.5f);
    p[6] = vg3d_u(zn);

    if (st->rs.scissor_enable) {
        uint32_t x0 = st->scissor[0], y0 = st->scissor[1];
        uint32_t x1 = x0 + st->scissor[2], y1 = y0 + st->scissor[3];
        if (x0 > VG3D_MAX_DIM) x0 = VG3D_MAX_DIM;
        if (y0 > VG3D_MAX_DIM) y0 = VG3D_MAX_DIM;
        if (x1 > VG3D_MAX_DIM) x1 = VG3D_MAX_DIM;
        if (y1 > VG3D_MAX_DIM) y1 = VG3D_MAX_DIM;
        p = vg3d_cmd(VG3D_CCMD_SET_SCISSOR, 0, 3);
        p[0] = 0;
        p[1] = x0 | y0 << 16;
        p[2] = x1 | y1 << 16;
    }
}

/* Write bytes into a host buffer through the command stream, so the update
 * stays ordered with the draws around it. src == NULL writes zeros. */
static void vg3d_inline_write(uint32_t res, const uint8_t *src, uint32_t off,
                              uint32_t len)
{
    while (len) {
        uint32_t n = len > VG3D_INLINE_CHUNK ? VG3D_INLINE_CHUNK : len;
        uint32_t words = (n + 3u) / 4u;
        uint32_t *p = vg3d_cmd(VG3D_CCMD_RESOURCE_INLINE_WRITE, 0, 11u + words);
        p[0] = res;
        p[1] = 0; p[2] = 0; p[3] = 0; p[4] = 0;    /* level, usage, strides */
        p[5] = off; p[6] = 0; p[7] = 0;            /* box origin */
        p[8] = n;   p[9] = 1; p[10] = 1;           /* box size */
        p[11 + words - 1] = 0;
        if (src) {
            vg_copy(&p[11], src, n);
            src += n;
        } else {
            for (uint32_t i = 0; i < words; i++) {
                p[11 + i] = 0;
                __asm__ volatile("" ::: "memory");
            }
        }
        off += n;
        len -= n;
    }
}

/* virglrenderer updates buffers without waiting for draws that still read
 * them. Reading one pixel back from the last target waits for those. */
static void vg3d_wait_draws(void)
{
    vg3d_state_t *st = &g_3d_st;
    st->cb_inflight[0] = st->cb_inflight[1] = 0;
    vg3d_submit();
    if (g_3d_rc || !st->drawn_rt) return;

    const vg3d_bo_t *p = (const vg3d_bo_t *)(uintptr_t)st->drawn_rt->priv;
    vg_box_t box;
    box.x = 0; box.y = 0; box.z = 0; box.w = 1; box.h = 1; box.d = 1;
    if (vg_virgl_transfer_3d(VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D,
                             g_virgl_ctx_id, p->res_id, &box, 0, 0,
                             st->drawn_rt->pitch_bytes, 0) != 0)
        g_3d_rc = GPU3D_ERR_IO;
}

/* Copy a bound constant range to its uniform block; the rest reads 0. */
static void vg3d_emit_constants(uint32_t stage, uint32_t mask)
{
    vg3d_state_t *st = &g_3d_st;

    for (uint32_t i = 0; i < GPU3D_MAX_CONST_SLOTS; i++) {
        if (!(mask & (1u << i))) continue;
        uint32_t res = g_3d_cb_res[stage][i];

        if (st->cb_dirty[stage] & (1u << i)) {
            const vg3d_cb_t *cb = &st->cb[stage][i];
            const uint8_t *src = NULL;
            uint32_t len = 0;
            if (cb->bo && cb->bo->kva &&
                (uint64_t)cb->offset + cb->size <= cb->bo->size_bytes) {
                src = (const uint8_t *)cb->bo->kva + cb->offset;
                /* only whole words are readable */
                len = (cb->size > VG3D_CONST_BYTES ? VG3D_CONST_BYTES : cb->size) & ~3u;
            }
            if (st->cb_inflight[stage] & (1u << i)) vg3d_wait_draws();
            if (len) vg3d_inline_write(res, src, 0, len);
            if (g_3d_cb_len[stage][i] > len)
                vg3d_inline_write(res, NULL, len, g_3d_cb_len[stage][i] - len);
            g_3d_cb_len[stage][i] = len;
            st->cb_dirty[stage] &= (uint8_t)~(1u << i);
        }

        uint32_t *p = vg3d_cmd(VG3D_CCMD_SET_UNIFORM_BUFFER, 0, 5);
        p[0] = vg3d_vtype(stage);        /* VG3D_SHADER_* */
        p[1] = i + 1u;           /* block 0 is virgl's inline constants */
        p[2] = 0;
        p[3] = VG3D_CONST_BYTES;
        p[4] = res;
    }
}

/* One compute dispatch. Every storage buffer the shader declared must be
 * bound; the ones marked writable are read back after the job. */
static int vg3d_dispatch(uint32_t gx, uint32_t gy, uint32_t gz)
{
    vg3d_state_t *st = &g_3d_st;
    const vg3d_shader_t *s = st->sh[2];

    if (!s || !g_3d_compute) return GPU3D_ERR_INVAL;
    if (!gx || !gy || !gz || gx > GPU3D_COMPUTE_MAX_GROUPS ||
        gy > GPU3D_COMPUTE_MAX_GROUPS || gz > GPU3D_COMPUTE_MAX_GROUPS)
        return GPU3D_ERR_INVAL;

    uint32_t slot = (uint32_t)(s - g_3d_shaders);
    uint32_t handle = VG3D_H_SHADER0 + slot;
    if (!g_3d_shaders[slot].hosted) {
        vg3d_create_shader(handle, VG3D_SHADER_COMPUTE, s->text, s->bytes,
                           s->shared_bytes);
        g_3d_shaders[slot].hosted = 1;
    }
    vg3d_bind_shader(handle, VG3D_SHADER_COMPUTE);
    vg3d_emit_constants(2u, s->cb_mask);

    for (uint32_t i = 0; i < GPU3D_MAX_STORAGE_SLOTS; i++) {
        if (!(s->ssbo_mask & (1u << i))) continue;
        const vg3d_ssbo_t *b = &st->ssbo[i];
        if (!b->bo || !b->size || (b->size & 3u) || (b->offset % GPU3D_STORAGE_ALIGN) ||
            (uint64_t)b->offset + b->size > b->bo->size_bytes)
            return GPU3D_ERR_INVAL;
        uint32_t *p = vg3d_cmd(VG3D_CCMD_SET_SHADER_BUFFERS, 0, 5);
        p[0] = VG3D_SHADER_COMPUTE;
        p[1] = i;                        /* start slot */
        p[2] = b->offset;
        p[3] = b->size;
        p[4] = vg3d_res_of(b->bo);
        st->ssbo_live |= (uint8_t)(1u << i);
        if (b->flags & GPU3D_STORAGE_WRITE) vg3d_mark_written(b->bo);
    }

    uint32_t *p = vg3d_cmd(VG3D_CCMD_LAUNCH_GRID, 0, 8);
    p[0] = s->local[0]; p[1] = s->local[1]; p[2] = s->local[2];
    p[3] = gx; p[4] = gy; p[5] = gz;
    p[6] = 0; p[7] = 0;                  /* not indirect */
    p = vg3d_cmd(VG3D_CCMD_MEMORY_BARRIER, 0, 1);
    p[0] = VG3D_BARRIER_ALL;             /* next dispatch, and the readback */
    return GPU3D_OK;
}

static int vg3d_emit_textures(uint32_t stage, uint32_t mask)
{
    vg3d_state_t *st = &g_3d_st;
    if (mask) g_3d_bound = 1;

    for (uint32_t i = 0; i < GPU3D_MAX_TEXTURE_SLOTS; i++) {
        if (!(mask & (1u << i))) continue;
        uint32_t unit = stage * 8u + i;
        const gpu3d_bo_t *bo = st->tex[stage][i];
        uint32_t res = g_3d_dummy_res, fmt = VG3D_FMT_B8G8R8A8;
        uint32_t swz = 0u | 1u << 3 | 2u << 6 | 3u << 9;      /* RGBA */

        if (bo) {
            uint32_t bpp;
            if (bo->desc.format == GPU3D_FMT_D32_FLOAT ||
                bo->desc.format == GPU3D_FMT_D24_UNORM_S8_UINT)
                return GPU3D_ERR_NOSYS;
            res = vg3d_res_of(bo);
            fmt = vg3d_format(bo->desc.format, &bpp);
            if (bo->desc.format == GPU3D_FMT_B8G8R8X8_UNORM)
                swz = 0u | 1u << 3 | 2u << 6 | 5u << 9;       /* alpha = 1 */
        }

        uint32_t h = VG3D_H_SVIEW0 + unit, *p;
        if (st->sv_live & (1u << unit)) {
            p = vg3d_cmd(VG3D_CCMD_DESTROY_OBJECT, VG3D_OBJ_SAMPLER_VIEW, 1);
            p[0] = h;
        }
        st->sv_live |= (uint16_t)(1u << unit);
        p = vg3d_cmd(VG3D_CCMD_CREATE_OBJECT, VG3D_OBJ_SAMPLER_VIEW, 6);
        p[0] = h; p[1] = res; p[2] = fmt; p[3] = 0; p[4] = 0; p[5] = swz;
        p = vg3d_cmd(VG3D_CCMD_SET_SAMPLER_VIEWS, 0, 3);
        p[0] = stage; p[1] = i; p[2] = h;

        /* one filter for both directions (mag_filter), no mip chain */
        const gpu3d_sampler_t *s = &st->smp[i];
        static const uint8_t wrap[GPU3D_WRAP_COUNT] = { 0, 2, 4 };
        uint32_t wu = s->wrap_u < GPU3D_WRAP_COUNT ? wrap[s->wrap_u] : 0;
        uint32_t wv = s->wrap_v < GPU3D_WRAP_COUNT ? wrap[s->wrap_v] : 0;
        uint32_t lin = s->mag_filter == GPU3D_FILTER_LINEAR ? 1u : 0u;

        h = VG3D_H_SSTATE0 + unit;
        if (st->ss_live & (1u << unit)) {
            p = vg3d_cmd(VG3D_CCMD_DESTROY_OBJECT, VG3D_OBJ_SAMPLER_STATE, 1);
            p[0] = h;
        }
        st->ss_live |= (uint16_t)(1u << unit);
        p = vg3d_cmd(VG3D_CCMD_CREATE_OBJECT, VG3D_OBJ_SAMPLER_STATE, 9);
        p[0] = h;
        p[1] = wu | wv << 3 | 2u << 6 | lin << 9 | 2u << 11 | lin << 13;
        p[2] = 0; p[3] = 0; p[4] = 0;              /* lod bias, min, max */
        p[5] = 0; p[6] = 0; p[7] = 0; p[8] = 0;    /* border colour */
        p = vg3d_cmd(VG3D_CCMD_BIND_SAMPLER_STATES, 0, 3);
        p[0] = stage; p[1] = i; p[2] = h;
    }
    return GPU3D_OK;
}

/* Bind both stages (translated or fixed) and what they read. */
static int vg3d_emit_shaders(void)
{
    vg3d_state_t *st = &g_3d_st;

    for (uint32_t stage = 0; stage < 2; stage++) {
        const vg3d_shader_t *s = st->sh[stage];
        uint32_t handle = stage ? VG3D_H_FS : VG3D_H_VS;

        if (s) {
            uint32_t slot = (uint32_t)(s - g_3d_shaders);
            handle = VG3D_H_SHADER0 + slot;
            if (!g_3d_shaders[slot].hosted) {
                vg3d_create_shader(handle, stage, s->text, s->bytes, 0);
                g_3d_shaders[slot].hosted = 1;
            }
        }
        vg3d_bind_shader(handle, stage);
        if (!s) continue;
        vg3d_emit_constants(stage, s->cb_mask);
        int rc = vg3d_emit_textures(stage, s->samp_mask);
        if (rc != GPU3D_OK) return rc;
    }
    return GPU3D_OK;
}

/* One buffer binding per vertex input: locations 0..7 for a shader, else 0
 * (position) and 1 (colour). An input with no data reads a constant through
 * a stride of 0. */
static int vg3d_emit_vertex_input(void)
{
    vg3d_state_t *st = &g_3d_st;
    uint32_t n = st->sh[0] ? GPU3D_MAX_VERTEX_ATTRS : 2u;
    uint32_t fmt[GPU3D_MAX_VERTEX_ATTRS], stride[GPU3D_MAX_VERTEX_ATTRS];
    uint32_t offset[GPU3D_MAX_VERTEX_ATTRS], res[GPU3D_MAX_VERTEX_ATTRS];

    for (uint32_t loc = 0; loc < n; loc++) {
        const gpu3d_vertex_attr_t *a = NULL;
        for (uint32_t i = 0; i < st->nattr; i++)
            if (st->attr[i].location == loc) a = &st->attr[i];   /* last wins */

        const gpu3d_bo_t *bo = NULL;
        if (a && a->slot < GPU3D_MAX_VERTEX_SLOTS) bo = st->vb[a->slot].bo;

        if (!bo) {
            fmt[loc]    = VG3D_FMT_R32G32B32A32_FLOAT;
            stride[loc] = 0;
            /* (0,0,0,1), except the fixed pipeline's white colour */
            offset[loc] = (!st->sh[0] && !a && loc == 1) ? 16 : 0;
            res[loc]    = g_3d_const_res;
            continue;
        }
        switch (a->format) {
        case GPU3D_FMT_R32_UINT:           /* raw bits, like the reference */
        case GPU3D_FMT_R32_FLOAT:          fmt[loc] = VG3D_FMT_R32_FLOAT; break;
        case GPU3D_FMT_R32G32_FLOAT:       fmt[loc] = VG3D_FMT_R32G32_FLOAT; break;
        case GPU3D_FMT_R32G32B32_FLOAT:    fmt[loc] = VG3D_FMT_R32G32B32_FLOAT; break;
        case GPU3D_FMT_R32G32B32A32_FLOAT: fmt[loc] = VG3D_FMT_R32G32B32A32_FLOAT; break;
        case GPU3D_FMT_R8_UNORM:           fmt[loc] = VG3D_FMT_R8_UNORM; break;
        case GPU3D_FMT_R8G8B8A8_UNORM:     fmt[loc] = VG3D_FMT_R8G8B8A8; break;
        case GPU3D_FMT_B8G8R8A8_UNORM:     fmt[loc] = VG3D_FMT_B8G8R8A8; break;
        default: return GPU3D_ERR_NOSYS;
        }
        stride[loc] = st->vb[a->slot].stride;
        offset[loc] = st->vb[a->slot].offset + a->offset;
        res[loc]    = vg3d_res_of(bo);
    }

    uint32_t *p = vg3d_object(VG3D_OBJ_VERTEX_ELEMENTS, VG3D_H_VE, 1u + 4u * n);
    for (uint32_t i = 0; i < n; i++) {
        p[1 + 4 * i] = 0;        /* src offset (folded into the binding) */
        p[2 + 4 * i] = 0;        /* instance divisor */
        p[3 + 4 * i] = i;        /* buffer binding */
        p[4 + 4 * i] = fmt[i];
    }
    vg3d_bind(VG3D_OBJ_VERTEX_ELEMENTS, VG3D_H_VE);

    p = vg3d_cmd(VG3D_CCMD_SET_VERTEX_BUFFERS, 0, 3u * n);
    for (uint32_t i = 0; i < n; i++) {
        p[3 * i + 0] = stride[i];
        p[3 * i + 1] = offset[i];
        p[3 * i + 2] = res[i];
    }
    g_3d_bound = 1;
    return GPU3D_OK;
}

static int vg3d_draw(uint32_t topo, uint32_t count, uint32_t first,
                     int indexed, int32_t base)
{
    vg3d_state_t *st = &g_3d_st;

    if (!st->rt) return GPU3D_ERR_INVAL;
    if (topo != GPU3D_TOPO_TRIANGLE_LIST && topo != GPU3D_TOPO_TRIANGLE_STRIP)
        return GPU3D_ERR_NOSYS;
    if (indexed && !st->ib) return GPU3D_ERR_INVAL;
    if (count < 3) return GPU3D_OK;

    if (st->dirty) {
        vg3d_emit_state();
        int rc = vg3d_emit_vertex_input();
        if (rc != GPU3D_OK) return rc;
        rc = vg3d_emit_shaders();
        if (rc != GPU3D_OK) return rc;
        st->dirty = 0;
    }

    uint32_t *p;
    if (indexed) {
        p = vg3d_cmd(VG3D_CCMD_SET_INDEX_BUFFER, 0, 3);
        p[0] = vg3d_res_of(st->ib);
        p[1] = st->ib_bits / 8u;
        /* the host ignores DRAW_VBO's start for indexed draws */
        p[2] = st->ib_off + first * (st->ib_bits / 8u);
        g_3d_bound = 1;
    }
    for (uint32_t s = 0; s < 2; s++)
        if (st->sh[s]) st->cb_inflight[s] |= (uint8_t)st->sh[s]->cb_mask;
    st->drawn_rt = st->rt;

    p = vg3d_cmd(VG3D_CCMD_DRAW_VBO, 0, 12);
    p[0] = indexed ? 0 : first;
    p[1] = count;
    p[2] = topo == GPU3D_TOPO_TRIANGLE_LIST ? 4u : 5u;
    p[3] = indexed ? 1u : 0u;
    p[4] = 1;                    /* instance count */
    p[5] = (uint32_t)base;
    p[6] = 0;                    /* start instance */
    p[7] = 0; p[8] = 0;          /* primitive restart */
    p[9] = 0;                    /* min index */
    p[10] = 0xFFFFFFFFu;         /* max index: unknown */
    p[11] = 0;                   /* count from stream output */

    vg3d_mark_written(st->rt);
    if (st->depth) vg3d_mark_written(st->depth);
    return GPU3D_OK;
}

static int vg3d_clear(const uint32_t *a)
{
    vg3d_state_t *st = &g_3d_st;
    uint32_t buffers = 0;

    if (a[0] & GPU3D_CLEAR_COLOR) {
        if (!st->rt) return GPU3D_ERR_INVAL;
        buffers |= 1u << 2;                    /* PIPE_CLEAR_COLOR0 */
        vg3d_mark_written(st->rt);
    }
    if ((a[0] & GPU3D_CLEAR_DEPTH) && st->depth) {
        buffers |= 1u << 0;                    /* PIPE_CLEAR_DEPTH */
        vg3d_mark_written(st->depth);
    }
    if (!buffers) return GPU3D_OK;

    union { double d; uint32_t u[2]; } depth;
    depth.d = (a[0] & GPU3D_CLEAR_DEPTH) ? (double)vg3d_f(a[5]) : 1.0;

    uint32_t *p = vg3d_cmd(VG3D_CCMD_CLEAR, 0, 8);
    p[0] = buffers;
    p[1] = a[1]; p[2] = a[2]; p[3] = a[3]; p[4] = a[4];
    p[5] = depth.u[0]; p[6] = depth.u[1];
    p[7] = 0;                                  /* stencil */
    return GPU3D_OK;
}

static int vg3d_copy_image(const gpu3d_bo_t *dst, const gpu3d_bo_t *src,
                           const uint32_t *a)
{
    uint32_t dx = a[2], dy = a[3], sx = a[4], sy = a[5], w = a[6], h = a[7];

    if (!dst || !src) return GPU3D_ERR_INVAL;
    if ((uint64_t)dx + w > dst->desc.width || (uint64_t)dy + h > dst->desc.height ||
        (uint64_t)sx + w > src->desc.width || (uint64_t)sy + h > src->desc.height)
        return GPU3D_ERR_INVAL;
    if (!w || !h) return GPU3D_OK;

    /* A raw region copy keeps the bytes; swapping red and blue between an
     * RGBA and a BGRA image needs a blit, which converts formats. */
    int swap = (dst->desc.format == GPU3D_FMT_R8G8B8A8_UNORM) !=
               (src->desc.format == GPU3D_FMT_R8G8B8A8_UNORM);
    uint32_t *p;
    if (!swap) {
        p = vg3d_cmd(VG3D_CCMD_COPY_REGION, 0, 13);
        p[0] = vg3d_res_of(dst); p[1] = 0;
        p[2] = dx; p[3] = dy; p[4] = 0;
        p[5] = vg3d_res_of(src); p[6] = 0;
        p[7] = sx; p[8] = sy; p[9] = 0;
        p[10] = w; p[11] = h; p[12] = 1;
    } else {
        uint32_t bpp;
        p = vg3d_cmd(VG3D_CCMD_BLIT, 0, 21);
        p[0] = 0xFu;                           /* RGBA, nearest, no scissor */
        p[1] = 0; p[2] = 0;
        p[3] = vg3d_res_of(dst); p[4] = 0;
        p[5] = vg3d_format(dst->desc.format, &bpp);
        p[6] = dx; p[7] = dy; p[8] = 0;
        p[9] = w; p[10] = h; p[11] = 1;
        p[12] = vg3d_res_of(src); p[13] = 0;
        p[14] = vg3d_format(src->desc.format, &bpp);
        p[15] = sx; p[16] = sy; p[17] = 0;
        p[18] = w; p[19] = h; p[20] = 1;
    }
    vg3d_mark_written(dst);
    return GPU3D_OK;
}

/* Copy a rectangle of an image to the active scanout. A GPU blit keeps the
 * pixels on the host; the CPU path remains only for CPU-mapped BOs. */
static int vg3d_present(const gpu3d_bo_t *src, uint32_t sx, uint32_t sy,
                        uint32_t w, uint32_t h, uint32_t dx, uint32_t dy)
{
    if (!src || !src->priv) return GPU3D_ERR_INVAL;
    if (src->desc.format != GPU3D_FMT_B8G8R8A8_UNORM &&
        src->desc.format != GPU3D_FMT_B8G8R8X8_UNORM)
        return GPU3D_ERR_NOSYS;
    if (!w || !h || (uint64_t)sx + w > src->desc.width ||
        (uint64_t)sy + h > src->desc.height)
        return GPU3D_ERR_INVAL;

    const vg3d_bo_t *sp = (const vg3d_bo_t *)(uintptr_t)src->priv;

    uint64_t irqf;
    if (vg_display_lock(&irqf) != 0) return GPU3D_ERR_IO;

    uint32_t fb_w = g_gpu.fb.width, fb_h = g_gpu.fb.height;
    if (!fb_w || !fb_h || dx >= fb_w || dy >= fb_h) {
        vg_display_unlock(irqf);
        return GPU3D_ERR_INVAL;
    }
    if (w > fb_w - dx) w = fb_w - dx;
    if (h > fb_h - dy) h = fb_h - dy;

    int rc = GPU3D_OK;
    if (g_virgl_ctx_id && g_fb_resource_id && g_fb_ctx_attached) {
        /* The full-screen scissor forces the general blit path, which handles
         * the opposite Y orientation of the 3D source and 2D scanout. */
        uint32_t *p = vg3d_cmd(VG3D_CCMD_BLIT, 0, 21);
        p[0] = 0x40Fu;              /* RGBA, nearest, scissor enabled */
        p[1] = 0;
        p[2] = fb_w | fb_h << 16;
        p[3] = g_fb_resource_id;
        p[4] = 0;
        p[5] = VG3D_FMT_B8G8R8X8;
        p[6] = dx; p[7] = dy; p[8] = 0;
        p[9] = w; p[10] = h; p[11] = 1;
        p[12] = sp->res_id;
        p[13] = 0;
        /* Same format id on both sides avoids the swizzle fallback. */
        p[14] = VG3D_FMT_B8G8R8X8;
        p[15] = sx; p[16] = sy; p[17] = 0;
        p[18] = w; p[19] = h; p[20] = 1;

#if VG3D_PRESENT_SYNC == 1
        vg3d_submit_fenced();
#else
        vg3d_submit();
#if VG3D_PRESENT_SYNC == 2
        if (!g_3d_rc) {
            vg_box_t one;
            one.x = 0; one.y = 0; one.z = 0; one.w = 1; one.h = 1; one.d = 1;
            if (vg_virgl_transfer_3d(VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D,
                                     g_virgl_ctx_id, sp->res_id, &one,
                                     0, 0, src->pitch_bytes, 0) != 0)
                g_3d_rc = GPU3D_ERR_IO;
        }
#endif
#endif
        if (g_3d_rc) {
            rc = g_3d_rc;
        } else if (vg_resource_flush_rect(g_fb_resource_id,
                                          dx, dy, w, h) != 0) {
            rc = GPU3D_ERR_IO;
        }
    } else if (!(src->desc.usage & GPU3D_BO_CPU_MAP) || !src->kva) {
        rc = GPU3D_ERR_NOSYS;
    } else {
        if (sp->written) {
            vg3d_submit();
            if (g_3d_rc) rc = g_3d_rc;
            else rc = vg3d_readback(src);
        }
        if (rc == GPU3D_OK) {
            const uint8_t *pix = (const uint8_t *)src->kva +
                                 (uint64_t)sy * src->pitch_bytes +
                                 (uint64_t)sx * 4u;
            rc = vg_blit_buffer(&g_gpu.fb, dx, dy, pix,
                                src->pitch_bytes, w, h) == 0 &&
                 vg_present_resource(g_fb_resource_id, g_gpu.fb.pitch,
                                     dx, dy, w, h) == 0
                 ? GPU3D_OK : GPU3D_ERR_IO;
        }
    }
    vg_display_unlock(irqf);
    return rc;
}

/* --------------------------- the job -------------------------------- */

static int vg3d_lookup(const gpu3d_job_t *job, uint32_t idx, const gpu3d_bo_t **out)
{
    *out = NULL;
    if (idx == GPU3D_NO_BO) return GPU3D_OK;
    if (idx >= job->bo_count || !job->bos || !job->bos[idx] || !job->bos[idx]->priv)
        return GPU3D_ERR_INVAL;
    *out = job->bos[idx];
    return GPU3D_OK;
}

static int vg3d_run_stream(const gpu3d_job_t *job)
{
    vg3d_state_t *st = &g_3d_st;
    uint32_t i = 0;
    int rc = GPU3D_OK;

    while (i < job->dword_count && rc == GPU3D_OK && !g_3d_rc) {
        uint32_t hdr = job->stream[i], op = GPU3D_CMD_OP(hdr), len = GPU3D_CMD_LEN(hdr);
        const uint32_t *p = &job->stream[i + 1];
        const gpu3d_bo_t *bo = NULL;

        if (len == 0 || len > job->dword_count - i) return GPU3D_ERR_INVAL;

        switch (op) {
        case GPU3D_OP_NOP:
            break;
        case GPU3D_OP_SET_RENDER_TARGETS:
            if (len != 7 || p[0] > 1) return GPU3D_ERR_INVAL;
            st->rt = NULL;
            if (p[0]) rc = vg3d_lookup(job, p[1], &st->rt);
            if (rc == GPU3D_OK) rc = vg3d_lookup(job, p[5], &st->depth);
            if (rc == GPU3D_OK) vg3d_set_framebuffer();
            st->dirty = 1;
            break;
        case GPU3D_OP_SET_VIEWPORT:
            if (len != 7) return GPU3D_ERR_INVAL;
            vg_copy(st->vp, p, sizeof(st->vp));
            st->have_vp = 1;
            st->dirty = 1;
            break;
        case GPU3D_OP_SET_SCISSOR:
            if (len != 5) return GPU3D_ERR_INVAL;
            vg_copy(st->scissor, p, sizeof(st->scissor));
            st->dirty = 1;
            break;
        case GPU3D_OP_SET_BLEND:
            if (len != 9) return GPU3D_ERR_INVAL;
            vg_copy(&st->blend, p, sizeof(st->blend));
            st->dirty = 1;
            break;
        case GPU3D_OP_SET_DEPTH_STENCIL:
            if (len != 5) return GPU3D_ERR_INVAL;
            vg_copy(&st->ds, p, sizeof(st->ds));
            st->dirty = 1;
            break;
        case GPU3D_OP_SET_RASTER:
            if (len != 5) return GPU3D_ERR_INVAL;
            vg_copy(&st->rs, p, sizeof(st->rs));
            st->dirty = 1;
            break;
        case GPU3D_OP_SET_VERTEX_LAYOUT:
            if (len < 2 || p[0] > GPU3D_MAX_VERTEX_ATTRS || len != 2u + 4u * p[0])
                return GPU3D_ERR_INVAL;
            st->nattr = p[0];
            vg_copy(st->attr, &p[1], (size_t)p[0] * sizeof(st->attr[0]));
            st->dirty = 1;
            break;
        case GPU3D_OP_SET_VERTEX_BUFFER:
            if (len != 5 || p[0] >= GPU3D_MAX_VERTEX_SLOTS) return GPU3D_ERR_INVAL;
            rc = vg3d_lookup(job, p[1], &bo);
            st->vb[p[0]].bo = bo;
            st->vb[p[0]].offset = p[2];
            st->vb[p[0]].stride = p[3];
            st->dirty = 1;
            break;
        case GPU3D_OP_SET_INDEX_BUFFER:
            if (len != 4 || (p[2] != 16 && p[2] != 32)) return GPU3D_ERR_INVAL;
            rc = vg3d_lookup(job, p[0], &st->ib);
            st->ib_off = p[1];
            st->ib_bits = p[2];
            break;
        case GPU3D_OP_SET_SAMPLER:
            if (len != 6 || p[0] >= GPU3D_MAX_TEXTURE_SLOTS) return GPU3D_ERR_INVAL;
            vg_copy(&st->smp[p[0]], &p[1], sizeof(st->smp[0]));
            st->dirty = 1;
            break;
        /* Without compute its bindings are accepted and unused. */
        case GPU3D_OP_SET_CONSTANT_BUFFER: {
            if (len != 6 || p[0] >= GPU3D_STAGE_COUNT || p[1] >= GPU3D_MAX_CONST_SLOTS)
                return GPU3D_ERR_INVAL;
            uint32_t s = p[0] - GPU3D_STAGE_VERTEX;
            if (s > (g_3d_compute ? 2u : 1u)) break;
            vg3d_cb_t *cb = &st->cb[s][p[1]];
            rc = vg3d_lookup(job, p[2], &bo);
            if (cb->bo != bo || cb->offset != p[3] || cb->size != p[4])
                st->cb_dirty[s] |= (uint8_t)(1u << p[1]);
            cb->bo = bo;
            cb->offset = p[3];
            cb->size = p[4];
            st->dirty = 1;
            break;
        }
        case GPU3D_OP_SET_TEXTURE: {
            if (len != 4 || p[0] >= GPU3D_STAGE_COUNT || p[1] >= GPU3D_MAX_TEXTURE_SLOTS)
                return GPU3D_ERR_INVAL;
            uint32_t s = p[0] - GPU3D_STAGE_VERTEX;
            if (s > 1u) break;
            rc = vg3d_lookup(job, p[2], &bo);
            if (rc == GPU3D_OK && bo && (!bo->desc.width || !bo->desc.height))
                return GPU3D_ERR_INVAL;
            st->tex[s][p[1]] = bo;
            st->dirty = 1;
            break;
        }
        case GPU3D_OP_BIND_SHADER: {
            if (len != 3 || p[0] >= GPU3D_STAGE_COUNT) return GPU3D_ERR_INVAL;
            uint32_t s = p[0] - GPU3D_STAGE_VERTEX;
            if (s > 1u && !(s == 2u && g_3d_compute)) {
                if (p[1] != GPU3D_NO_BO) return GPU3D_ERR_NOSYS;
                break;
            }
            st->sh[s] = NULL;
            if (p[1] != GPU3D_NO_BO) {
                if (p[1] >= job->shader_count || !job->shaders) return GPU3D_ERR_INVAL;
                uint64_t priv = job->shaders[p[1]];
                if (!priv || priv > VG3D_MAX_SHADERS ||
                    g_3d_shaders[priv - 1u].stage != p[0])
                    return GPU3D_ERR_INVAL;
                st->sh[s] = &g_3d_shaders[priv - 1u];
            }
            st->dirty = 1;
            break;
        }
        case GPU3D_OP_SET_STORAGE_BUFFER: {
            if (!g_3d_compute) return GPU3D_ERR_NOSYS;
            if (len != 6 || p[0] >= GPU3D_MAX_STORAGE_SLOTS) return GPU3D_ERR_INVAL;
            rc = vg3d_lookup(job, p[1], &bo);
            if (rc == GPU3D_OK && bo &&
                (bo->desc.width || bo->desc.height || !(bo->desc.usage & GPU3D_BO_STORAGE)))
                return GPU3D_ERR_INVAL;
            st->ssbo[p[0]].bo = bo;
            st->ssbo[p[0]].offset = p[2];
            st->ssbo[p[0]].size = p[3];
            st->ssbo[p[0]].flags = p[4];
            break;
        }
        case GPU3D_OP_DISPATCH:
            if (!g_3d_compute) return GPU3D_ERR_NOSYS;
            if (len != 4) return GPU3D_ERR_INVAL;
            rc = vg3d_dispatch(p[0], p[1], p[2]);
            break;
        case GPU3D_OP_CLEAR:
            if (len != 8) return GPU3D_ERR_INVAL;
            rc = vg3d_clear(p);
            break;
        case GPU3D_OP_DRAW:
            if (len != 4) return GPU3D_ERR_INVAL;
            rc = vg3d_draw(p[0], p[1], p[2], 0, 0);
            break;
        case GPU3D_OP_DRAW_INDEXED:
            if (len != 5) return GPU3D_ERR_INVAL;
            rc = vg3d_draw(p[0], p[1], p[2], 1, (int32_t)p[3]);
            break;
        case GPU3D_OP_COPY_IMAGE: {
            const gpu3d_bo_t *d = NULL, *s = NULL;
            if (len != 9) return GPU3D_ERR_INVAL;
            rc = vg3d_lookup(job, p[0], &d);
            if (rc == GPU3D_OK) rc = vg3d_lookup(job, p[1], &s);
            if (rc == GPU3D_OK) rc = vg3d_copy_image(d, s, p);
            break;
        }
        case GPU3D_OP_PRESENT:
            if (len != 6 && len != 8) return GPU3D_ERR_INVAL;
            rc = vg3d_lookup(job, p[0], &bo);
            if (rc == GPU3D_OK) {
                if (len == 8)
                    rc = vg3d_present(bo, p[1], p[2], p[3], p[4], p[5], p[6]);
                else
                    rc = vg3d_present(bo, p[1], p[2], p[3], p[4], p[1], p[2]);
            }
            break;
        default:
            return GPU3D_ERR_NOSYS;
        }
        i += len;
    }
    return rc;
}

/* Leave no object behind: the next job may see these BOs destroyed. */
static void vg3d_end_job(void)
{
    vg3d_state_t *st = &g_3d_st;
    static const uint8_t obj_of_handle[] = {
        0, 0, 0, VG3D_OBJ_BLEND, VG3D_OBJ_DSA, VG3D_OBJ_RASTERIZER,
        VG3D_OBJ_VERTEX_ELEMENTS, VG3D_OBJ_SURFACE, VG3D_OBJ_SURFACE
    };

    for (uint32_t i = 0; i < GPU3D_MAX_STORAGE_SLOTS; i++) {
        if (!(st->ssbo_live & (1u << i))) continue;
        uint32_t *q = vg3d_cmd(VG3D_CCMD_SET_SHADER_BUFFERS, 0, 5);
        q[0] = VG3D_SHADER_COMPUTE; q[1] = i; q[2] = 0; q[3] = 0; q[4] = 0;
    }
    st->ssbo_live = 0;

    if (g_3d_bound) {
        uint32_t *p = vg3d_cmd(VG3D_CCMD_SET_FRAMEBUFFER, 0, 2);
        p[0] = 0; p[1] = 0;
        (void)vg3d_cmd(VG3D_CCMD_SET_VERTEX_BUFFERS, 0, 0);
        p = vg3d_cmd(VG3D_CCMD_SET_INDEX_BUFFER, 0, 1);
        p[0] = 0;
        for (uint32_t unit = 0; unit < 16u; unit++) {
            if (st->sv_live & (1u << unit)) {
                p = vg3d_cmd(VG3D_CCMD_SET_SAMPLER_VIEWS, 0, 3);
                p[0] = unit / 8u; p[1] = unit % 8u; p[2] = 0;
                p = vg3d_cmd(VG3D_CCMD_DESTROY_OBJECT,
                             VG3D_OBJ_SAMPLER_VIEW, 1);
                p[0] = VG3D_H_SVIEW0 + unit;
            }
            if (st->ss_live & (1u << unit)) {
                p = vg3d_cmd(VG3D_CCMD_BIND_SAMPLER_STATES, 0, 3);
                p[0] = unit / 8u; p[1] = unit % 8u; p[2] = 0;
                p = vg3d_cmd(VG3D_CCMD_DESTROY_OBJECT,
                             VG3D_OBJ_SAMPLER_STATE, 1);
                p[0] = VG3D_H_SSTATE0 + unit;
            }
        }
        for (uint32_t h = VG3D_H_BLEND; h <= VG3D_H_ZSURF; h++) {
            if (!(st->live & (1u << h))) continue;
            p = vg3d_cmd(VG3D_CCMD_DESTROY_OBJECT, obj_of_handle[h], 1);
            p[0] = h;
        }
    }
    st->sv_live = 0;
    st->ss_live = 0;
    st->live = 0;
    g_3d_bound = 0;
    vg3d_submit();
}

/* Free the host objects of shaders destroyed since the last job. */
static void vg3d_reap_shaders(void)
{
    for (uint32_t i = 0; i < VG3D_MAX_SHADERS; i++) {
        vg3d_shader_t *s = &g_3d_shaders[i];
        if (!vg3d_slot_take(s, VG3D_SH_DEAD)) continue;
        if (s->hosted) {
            uint32_t *p = vg3d_cmd(VG3D_CCMD_DESTROY_OBJECT, VG3D_OBJ_SHADER, 1);
            p[0] = VG3D_H_SHADER0 + i;
        }
        vg3d_slot_release(s);
    }
}

static int vg3d_execute(const gpu3d_job_t *job)
{
    if (!job || !job->stream || !g_virgl_ctx_id) return GPU3D_ERR_INVAL;

    vg3d_state_t *st = &g_3d_st;
    vg_zero(st, sizeof(*st));
    st->job = job;
    st->blend.write_mask = 0xFu;
    st->ds.depth_write = 1;
    st->ds.depth_func = GPU3D_CMP_LESS;
    st->dirty = 1;
    st->cb_dirty[0] = st->cb_dirty[1] = st->cb_dirty[2] = 0xFu;
    g_3d_used = 0;
    g_3d_rc = GPU3D_OK;

    /* Upload every BO of the job, used or not: MVC3 has already cleared the
     * dirty state it reported here, so this is the only chance. */
    for (uint32_t i = 0; i < job->bo_count; i++) {
        gpu3d_bo_t *bo = job->bos[i];
        if (!bo || !bo->priv) continue;
        int rc = vg3d_upload(bo, job->dirty ? &job->dirty[i] : NULL);
        if (rc != GPU3D_OK) return rc;
    }

    /* Reap only once the job is known to reach submission. */
    vg3d_reap_shaders();
    int rc = vg3d_run_stream(job);
    vg3d_end_job();                  /* also submits what is still queued */
    if (rc == GPU3D_OK) rc = g_3d_rc;

    /* The host may still be using every BO this job touched. */
    uint32_t epoch = __sync_add_and_fetch(&g_3d_submit_epoch, 1u);
    if (!epoch) epoch = __sync_add_and_fetch(&g_3d_submit_epoch, 1u);
    for (uint32_t i = 0; i < job->bo_count; i++) {
        gpu3d_bo_t *bo = job->bos[i];
        if (!bo || !bo->priv) continue;
        __atomic_store_n(&((vg3d_bo_t *)(uintptr_t)bo->priv)->busy_epoch,
                         epoch, __ATOMIC_RELEASE);
    }

    /* Even after a failed command, show what did get drawn: the next job
     * uploads guest memory again and must not lose it. */
    for (uint32_t i = 0; i < job->bo_count; i++) {
        gpu3d_bo_t *bo = job->bos[i];
        if (!bo || !bo->priv) continue;
        if (!(bo->desc.usage & GPU3D_BO_CPU_MAP) ||
            !((vg3d_bo_t *)(uintptr_t)bo->priv)->written)
            continue;
        int r2 = vg3d_readback(bo);
        if (rc == GPU3D_OK) rc = r2;
    }
    return rc;
}

/* --------------------------- bring-up ------------------------------- */

/* Run one real clear through the whole path before advertising 3D. */
static int vg3d_probe(void)
{
    gpu3d_bo_desc_t d;
    static gpu3d_bo_t bo;
    static gpu3d_bo_t *bos[1];
    static const uint32_t stream[] = {
        GPU3D_CMD_HDR(GPU3D_OP_SET_RENDER_TARGETS, 7),
        1, 0, GPU3D_NO_BO, GPU3D_NO_BO, GPU3D_NO_BO, GPU3D_NO_BO,
        /* r=1.0 g=0.2 b=0.6 a=1.0 -> 0xFFFF3399 */
        GPU3D_CMD_HDR(GPU3D_OP_CLEAR, 8),
        GPU3D_CLEAR_COLOR, 0x3F800000u, 0x3E4CCCCDu, 0x3F19999Au, 0x3F800000u,
        0x3F800000u, 0,
    };
    gpu3d_job_t job;

    vg_zero(&d, sizeof(d));
    d.usage = GPU3D_BO_RENDER_TARGET | GPU3D_BO_CPU_MAP;
    d.format = GPU3D_FMT_B8G8R8A8_UNORM;
    d.width = 16;
    d.height = 16;
    d.mip_levels = 1;
    if (vg3d_bo_create(&d, &bo) != GPU3D_OK) return -EIO;

    bos[0] = &bo;
    vg_zero(&job, sizeof(job));
    job.stream = stream;
    job.dword_count = sizeof(stream) / sizeof(stream[0]);
    job.bos = bos;
    job.bo_count = 1;

    int rc = vg3d_execute(&job) == GPU3D_OK ? 0 : -EIO;
    const volatile uint32_t *px = (const volatile uint32_t *)bo.kva;
    if (rc == 0 && (px[0] != 0xFFFF3399u || px[255] != 0xFFFF3399u)) {
        vlog(" {WARN} 3D probe pixel is "); vput_hex(px[0]); vputs("\n");
        rc = -EIO;
    }
    vg3d_bo_destroy(&bo);
    return rc;
}

static int vg3d_init(void)
{
    if (!g_virgl_ctx_id || !g_api->kmalloc || !g_api->kfree) return -ENODEV;

    if (g_api->dma_alloc(&g_3d_cmd, VG3D_CMD_BYTES, 4096) != 0 || !g_3d_cmd.virt)
        return -ENOMEM;
    if (g_api->dma_alloc(&g_3d_sync, 4096, 4096) != 0 || !g_3d_sync.virt)
        return -ENOMEM;
    vg_zero(g_3d_sync.virt, g_3d_sync.size);
    *(uint32_t *)g_3d_sync.virt = VIRGL_CMD0(VIRGL_CCMD_NOP, 0, 0);
    vg_mb();

    vg_res3d_desc_t d;
    vg_zero(&d, sizeof(d));
    d.target = VG3D_TARGET_BUFFER;
    d.format = VG3D_FMT_R8_UNORM;
    d.bind = VG3D_BIND_VERTEX_BUFFER;
    d.width = 32; d.height = 1; d.depth = 1; d.array_size = 1;
    if (vg3d_res_create(&d, 4096, &g_3d_const_res, &g_3d_const_mem) != GPU3D_OK)
        return -EIO;

    uint32_t *c = (uint32_t *)g_3d_const_mem.virt;
    for (int i = 0; i < 8; i++) c[i] = 0x3F800000u;      /* [4..7]: white */
    c[0] = 0; c[1] = 0; c[2] = 0;                        /* (0,0,0,1) */
    vg_box_t box;
    box.x = 0; box.y = 0; box.z = 0; box.w = 32; box.h = 1; box.d = 1;
    vg_mb();
    if (vg_virgl_transfer_3d(VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D, g_virgl_ctx_id,
                             g_3d_const_res, &box, 0, 0, 0, 0) != 0)
        return -EIO;

    g_3d_used = 0;
    g_3d_rc = GPU3D_OK;
    vg3d_create_shader(VG3D_H_VS, VG3D_SHADER_VERTEX,
                       g_3d_vs_text, (uint32_t)sizeof(g_3d_vs_text), 0);
    vg3d_create_shader(VG3D_H_FS, VG3D_SHADER_FRAGMENT,
                       g_3d_fs_text, (uint32_t)sizeof(g_3d_fs_text), 0);
    vg3d_submit();
    if (g_3d_rc) return -EIO;

    return vg3d_probe();
}

/* Draw a full-screen triangle with a translated fragment shader before
 * advertising programmable shaders. It reads a constant and an empty
 * texture unit, so both of those paths are covered too. */
static int vg3d_probe_shaders(void)
{
    static uint8_t module[20 + 8 * 4];
    static gpu3d_bo_t rt, vb, cb;
    static gpu3d_bo_t *bos[3];
    static uint64_t shader;
    static uint64_t shaders[1];
    static const uint32_t stream[] = {
        GPU3D_CMD_HDR(GPU3D_OP_SET_RENDER_TARGETS, 7),
        1, 0, GPU3D_NO_BO, GPU3D_NO_BO, GPU3D_NO_BO, GPU3D_NO_BO,
        GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 6), 1,
        0, 0, GPU3D_FMT_R32G32_FLOAT, 0,
        GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5), 0, 1, 0, 8,
        GPU3D_CMD_HDR(GPU3D_OP_SET_CONSTANT_BUFFER, 6),
        GPU3D_STAGE_FRAGMENT, 0, 2, 0, 16,
        GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3), GPU3D_STAGE_FRAGMENT, 0,
        GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4), GPU3D_TOPO_TRIANGLE_LIST, 3, 0,
    };
    /* r64 = cb0[0], r65 = 0, r66 = cb0[4]; r67 = empty texture's alpha */
    const uint64_t code[4] = {
        umcs_encode_m(UMCS_OP_LDU, 0, 64, UMCS_REG_RZ, 0, UMCS_SZ_32, 0),
        umcs_encode_m(UMCS_OP_LDU, 0, 66, UMCS_REG_RZ, 0, UMCS_SZ_32, 4),
        umcs_encode_m(UMCS_OP_TEX, 0, 72, 0, 0, UMCS_SZ_32, 0),
        umcs_encode_r(UMCS_OP_MOV, 0, 67, 75, 0, 0, 0),
    };
    const UMCS_ModuleHeader hdr = { UMCS_MAGIC, UMCS_VERSION_MAJOR,
                                    UMCS_VERSION_MINOR, 4, 0, 0 };
    gpu3d_bo_desc_t d;
    gpu3d_job_t job;
    int rc = -EIO;

    vg_copy(module, &hdr, sizeof(hdr));
    vg_copy(module + sizeof(hdr), code, sizeof(code));

    vg_zero(&d, sizeof(d));
    d.usage = GPU3D_BO_RENDER_TARGET | GPU3D_BO_CPU_MAP;
    d.format = GPU3D_FMT_B8G8R8A8_UNORM;
    d.width = 16;
    d.height = 16;
    d.mip_levels = 1;
    if (vg3d_bo_create(&d, &rt) != GPU3D_OK) return -EIO;
    vg_zero(&d, sizeof(d));
    d.usage = GPU3D_BO_VERTEX;
    d.size_bytes = 4096;
    if (vg3d_bo_create(&d, &vb) != GPU3D_OK) goto out_rt;
    d.usage = GPU3D_BO_CONSTANT;
    if (vg3d_bo_create(&d, &cb) != GPU3D_OK) goto out_vb;
    if (vg3d_shader_create(GPU3D_STAGE_FRAGMENT, module, sizeof(module),
                           &shader) != GPU3D_OK)
        goto out_cb;

    /* (-1,-1) (3,-1) (-1,3) */
    uint32_t *v = (uint32_t *)vb.kva;
    v[0] = 0xBF800000u; v[1] = 0xBF800000u;
    v[2] = 0x40400000u; v[3] = 0xBF800000u;
    v[4] = 0xBF800000u; v[5] = 0x40400000u;
    uint32_t *k = (uint32_t *)cb.kva;
    k[0] = 0x3F800000u; k[1] = 0x3F800000u;              /* red 1, blue 1 */

    bos[0] = &rt; bos[1] = &vb; bos[2] = &cb;
    shaders[0] = shader;
    vg_zero(&job, sizeof(job));
    job.stream = stream;
    job.dword_count = sizeof(stream) / sizeof(stream[0]);
    job.bos = bos;
    job.bo_count = 3;
    job.shaders = shaders;
    job.shader_count = 1;

    if (vg3d_execute(&job) == GPU3D_OK) {
        const volatile uint32_t *px = (const volatile uint32_t *)rt.kva;
        if (px[0] == 0xFFFF00FFu && px[255] == 0xFFFF00FFu) rc = 0;
        else { vlog(" {WARN} shader probe pixel is "); vput_hex(px[0]); vputs("\n"); }
    }
    vg3d_shader_destroy(shader);
out_cb:
    vg3d_bo_destroy(&cb);
out_vb:
    vg3d_bo_destroy(&vb);
out_rt:
    vg3d_bo_destroy(&rt);
    return rc;
}

/* One real dispatch before GPU3D_CAPF_COMPUTE is advertised: a 16-wide group
 * writes its global id into shared memory, waits at a barrier, reads its
 * neighbour's value and adds a constant-buffer word, then stores it to a
 * storage buffer. It exercises the ids, shared memory, BAR, LDU, STG, the
 * storage binding, the grid launch and the readback together. */
static int vg3d_probe_compute_once(void)
{
    enum { LOCAL = 16, GROUPS = 2, N = LOCAL * GROUPS };
    static uint8_t module[20 + 8 * 16];
    static gpu3d_bo_t out, cb;
    static gpu3d_bo_t *bos[2];
    static uint64_t shader;
    static uint64_t shaders[1];
    static const uint32_t stream[] = {
        GPU3D_CMD_HDR(GPU3D_OP_SET_CONSTANT_BUFFER, 6),
        GPU3D_STAGE_COMPUTE, 0, 1, 0, 16,
        GPU3D_CMD_HDR(GPU3D_OP_SET_STORAGE_BUFFER, 6),
        0, 0, 0, N * 4, GPU3D_STORAGE_WRITE,
        GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3), GPU3D_STAGE_COMPUTE, 0,
        GPU3D_CMD_HDR(GPU3D_OP_DISPATCH, 4), GROUPS, 1, 1,
    };
    const uint64_t code[16] = {
        umcs_encode_i(UMCS_OP_MOVI, 0, 30, 2, 0),                       /* r30 = 2         */
        umcs_encode_r(UMCS_OP_SHL,  0, 20, 0, 30, 0, 0),                /* r20 = lid * 4   */
        umcs_encode_m(UMCS_OP_STS,  0, 8, 20, 0, UMCS_SZ_32, 0),        /* sh[lid] = gid   */
        umcs_encode_m(UMCS_OP_BAR,  0, 0, 0, 0, 0, 0),
        umcs_encode_i(UMCS_OP_MOVI, 0, 31, 1, 0),
        umcs_encode_r(UMCS_OP_IADD, 0, 21, 0, 31, 0, 0),                /* lid + 1         */
        umcs_encode_i(UMCS_OP_MOVI, 0, 32, LOCAL - 1, 0),
        umcs_encode_r(UMCS_OP_AND,  0, 21, 21, 32, 0, 0),               /* & 15            */
        umcs_encode_r(UMCS_OP_SHL,  0, 21, 21, 30, 0, 0),
        umcs_encode_m(UMCS_OP_LDS,  0, 22, 21, 0, UMCS_SZ_32, 0),       /* neighbour's gid */
        umcs_encode_m(UMCS_OP_LDU,  0, 23, UMCS_REG_RZ, 0, UMCS_SZ_32, 0),
        umcs_encode_r(UMCS_OP_IADD, 0, 22, 22, 23, 0, 0),
        umcs_encode_r(UMCS_OP_SHL,  0, 24, 8, 30, 0, 0),                /* gid * 4         */
        umcs_encode_m(UMCS_OP_STG,  0, 22, 24, 0, UMCS_SZ_32, 0),
        umcs_encode_b(UMCS_OP_EXIT, 0, 0),
        umcs_encode_b(UMCS_OP_EXIT, 0, 0),
    };
    const UMCS_ModuleHeader hdr = { UMCS_MAGIC, UMCS_VERSION_MAJOR,
                                    UMCS_VERSION_MINOR_COMPUTE, 15, 0,
                                    UMCS_CS_PACK(LOCAL, 1, 1, LOCAL * 4) };
    gpu3d_bo_desc_t d;
    gpu3d_job_t job;
    int rc = -EIO;

    vg_copy(module, &hdr, sizeof(hdr));
    vg_copy(module + sizeof(hdr), code, sizeof(code));

    vg_zero(&d, sizeof(d));
    d.usage = GPU3D_BO_STORAGE | GPU3D_BO_CPU_MAP;
    d.size_bytes = 4096;
    if (vg3d_bo_create(&d, &out) != GPU3D_OK) return -EIO;
    vg_zero(&d, sizeof(d));
    d.usage = GPU3D_BO_CONSTANT;
    d.size_bytes = 4096;
    if (vg3d_bo_create(&d, &cb) != GPU3D_OK) goto out_out;
    if (vg3d_shader_create(GPU3D_STAGE_COMPUTE, module,
                           sizeof(hdr) + sizeof(code) - 8u, &shader) != GPU3D_OK)
        goto out_cb;

    uint32_t *o = (uint32_t *)out.kva;
    for (uint32_t i = 0; i < N; i++) o[i] = 0xDEADBEEFu;
    ((uint32_t *)cb.kva)[0] = 1000u;

    bos[0] = &out; bos[1] = &cb;
    shaders[0] = shader;
    vg_zero(&job, sizeof(job));
    job.stream = stream;
    job.dword_count = sizeof(stream) / sizeof(stream[0]);
    job.bos = bos;
    job.bo_count = 2;
    job.shaders = shaders;
    job.shader_count = 1;

    if (vg3d_execute(&job) == GPU3D_OK) {
        const volatile uint32_t *v = (const volatile uint32_t *)out.kva;
        uint32_t bad = 0, first = 0;
        for (uint32_t g = 0; g < GROUPS; g++)
            for (uint32_t l = 0; l < LOCAL; l++) {
                uint32_t want = g * LOCAL + ((l + 1u) & (LOCAL - 1u)) + 1000u;
                if (v[g * LOCAL + l] != want) { if (!bad) first = g * LOCAL + l; bad++; }
            }
        if (!bad) rc = 0;
        else {
            vlog(" {WARN} compute probe: "); vput_dec(bad); vputs(" of ");
            vput_dec(N); vputs(" values wrong, first at "); vput_dec(first);
            vputs(" = "); vput_hex(v[first]); vputs("\n");
        }
    }
    vg3d_shader_destroy(shader);
out_cb:
    vg3d_bo_destroy(&cb);
out_out:
    vg3d_bo_destroy(&out);
    return rc;
}

/* Tries the storage bind flag, then (GL buffers are untyped) a vertex-buffer
 * bind, and keeps compute only if one of them gives the right answer. */
static int vg3d_probe_compute(void)
{
    static const uint32_t binds[] = { VG3D_BIND_SHADER_BUFFER, VG3D_BIND_VERTEX_BUFFER };

    g_3d_compute = 1;                    /* lets the probe create its shader */
    for (uint32_t i = 0; i < sizeof(binds) / sizeof(binds[0]); i++) {
        g_3d_ssbo_bind = binds[i];
        if (vg3d_probe_compute_once() == 0) return 0;
    }
    g_3d_compute = 0;
    g_3d_ssbo_bind = VG3D_BIND_SHADER_BUFFER;
    return -EIO;
}

/* Uniform blocks and the (0,0,0,1) texture that shaders may read. */
static int vg3d_init_shader_resources(void)
{
    vg_res3d_desc_t d;

    for (uint32_t s = 0; s < 3; s++) {
        for (uint32_t i = 0; i < GPU3D_MAX_CONST_SLOTS; i++) {
            vg_zero(&d, sizeof(d));
            d.target = VG3D_TARGET_BUFFER;
            d.format = VG3D_FMT_R8_UNORM;
            d.bind = VG3D_BIND_CONSTANT_BUFFER;
            d.width = VG3D_CONST_BYTES; d.height = 1; d.depth = 1; d.array_size = 1;
            if (vg3d_res_create(&d, 4096, &g_3d_cb_res[s][i],
                                &g_3d_cb_mem[s][i]) != GPU3D_OK)
                return -EIO;
            vg3d_inline_write(g_3d_cb_res[s][i], NULL, 0, VG3D_CONST_BYTES);
        }
    }

    vg_zero(&d, sizeof(d));
    d.target = VIRGL_TARGET_TEXTURE_2D;
    d.format = VG3D_FMT_B8G8R8A8;
    d.bind = VG3D_BIND_SAMPLER_VIEW;
    d.width = 1; d.height = 1; d.depth = 1; d.array_size = 1;
    if (vg3d_res_create(&d, 4096, &g_3d_dummy_res, &g_3d_dummy_mem) != GPU3D_OK)
        return -EIO;
    *(uint32_t *)g_3d_dummy_mem.virt = 0xFF000000u;
    vg_box_t box;
    box.x = 0; box.y = 0; box.z = 0; box.w = 1; box.h = 1; box.d = 1;
    vg_mb();
    if (vg_virgl_transfer_3d(VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D, g_virgl_ctx_id,
                             g_3d_dummy_res, &box, 0, 0, 4, 0) != 0)
        return -EIO;
    vg3d_submit();
    return g_3d_rc ? -EIO : 0;
}
/* Publish the ops table if 3D works; otherwise the driver stays 2D. */
static void vg3d_attach(sqrm_gpu_device_t *gpu)
{
    if (!g_virgl_ctx_id) return;
    if (vg3d_init() != 0) {
        vlog(" {WARN} GPU3D backend unavailable; 2D only\n");
        return;
    }
    gpu->gpu3d.abi_version    = GPU3D_ABI_VERSION;
    gpu->gpu3d.size           = sizeof(sqrm_gpu3d_ops_t);
    gpu->gpu3d.caps_query     = vg3d_caps_query;
    gpu->gpu3d.bo_create      = vg3d_bo_create;
    gpu->gpu3d.bo_destroy     = vg3d_bo_destroy;
    gpu->gpu3d.shader_create  = vg3d_shader_create;
    gpu->gpu3d.shader_destroy = vg3d_shader_destroy;
    gpu->gpu3d.execute        = vg3d_execute;
    gpu->caps |= SQRM_GPU_CAP_3D_PIPELINE;

    g_3d_programmable = vg3d_init_shader_resources() == 0 &&
                        vg3d_probe_shaders() == 0;
    if (g_3d_programmable) {
        if (vg3d_probe_compute() == 0)
            vlog(" {INFO} GPU3D backend ready (UMCS shaders, compute)\n");
        else
            vlog(" {INFO} GPU3D backend ready (UMCS shaders; no host compute)\n");
    }
    else
        vlog(" {WARN} GPU3D backend ready, but shaders failed: fixed pipeline only\n");
}