#include "moduos/kernel/sqrm.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/memory/string.h"
#include "include/vmsvga.h"

/* ---------------------------------------------------------------------
 * Self-contained primitives.
 *
 * A .sqrm module only gets kernel services through sqrm_kernel_api_t. The
 * old spinlock_*() calls were undefined external symbols in the object
 * (nm -u), so every call depended on the loader patching them. Keep the
 * module free of external symbols: local lock, and memset/memcpy built on
 * rep stos/movs so GCC cannot turn them back into libc calls.
 * --------------------------------------------------------------------- */
typedef struct { volatile uint32_t v; } vm_lock_t;

static inline void vm_lock_init(vm_lock_t *l) { l->v = 0; }

static inline void vm_lock_irqsave(vm_lock_t *l, uint64_t *flags)
{
    uint64_t f;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(f) :: "memory");
    while (__atomic_exchange_n(&l->v, 1u, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause");
    *flags = f;
}

static inline void vm_unlock_irqrestore(vm_lock_t *l, uint64_t f)
{
    __atomic_store_n(&l->v, 0u, __ATOMIC_RELEASE);
    if (f & 0x200u) __asm__ volatile("sti" ::: "memory");
}

static inline void *vm_memset(void *d, int c, size_t n)
{
    void *r = d;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return r;
}

static inline void *vm_memcpy(void *d, const void *src, size_t n)
{
    void *r = d;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(src), "+c"(n) :: "memory");
    return r;
}

#define memset(d, c, n) vm_memset((d), (c), (n))
#define memcpy(d, s, n) vm_memcpy((d), (s), (n))

static const sqrm_kernel_api_t *g_api;
static volatile uint32_t g_accel_pending;
static uint64_t g_phys_delta;       /* virt = phys + delta (kernel physmap) */
static uint32_t g_phys_delta_valid;

static inline void *vm_phys_to_virt(uint64_t phys)
{
    return g_phys_delta_valid ? (void *)(uintptr_t)(phys + g_phys_delta) : NULL;
}

/* Derive the physmap offset from the API instead of linking against the
 * kernel's phys_to_virt_kernel(). Uses a kmalloc probe; stays invalid (and
 * blit_from_sg32 stays disabled) if the API can't answer. */
static void vm_phys_probe(const sqrm_kernel_api_t *api)
{
    if (!api->kmalloc || !api->kfree || !api->virt_to_phys) return;
    void *p = api->kmalloc(64);
    void *q = api->kmalloc(8192);
    if (p && q) {
        uint64_t pp = api->virt_to_phys((uint64_t)(uintptr_t)p);
        uint64_t qp = api->virt_to_phys((uint64_t)(uintptr_t)q);
        uint64_t dp = (uint64_t)(uintptr_t)p - pp;
        uint64_t dq = (uint64_t)(uintptr_t)q - qp;
        if (pp && qp && (uint64_t)(uintptr_t)p >= pp && dp == dq) {
            g_phys_delta = dp;
            g_phys_delta_valid = 1u;
        }
    }
    if (p) api->kfree(p);
    if (q) api->kfree(q);
}
static pci_device_t *g_pci;

static uint16_t g_io_base = 0;
static volatile uint32_t *g_fb   = 0;
static uint8_t *g_vram;
static uint32_t g_vram_bytes;
static volatile uint32_t *g_fifo = 0;
static uint32_t g_fifo_bytes = 0;
static vm_lock_t g_fifo_lock;
static vm_lock_t g_reg_lock;
static volatile uint32_t g_fifo_busy_ok;
static uint32_t g_fifo_min;
static vm_lock_t g_fence_lock;
static vm_lock_t g_resource_lock;
static uint32_t g_fifo_caps;
static uint32_t g_next_fence;
static uint32_t g_host_3d_version;
static uint32_t g_gmr_max_ids;
static uint32_t g_next_surface_id = 1u;
static uint32_t g_next_shader_id = 1u;
static uint32_t g_context_ready;
static uint8_t g_gmr_ids[256];

typedef struct {
    uint32_t ppn;
    uint32_t num_pages;
} __attribute__((packed)) vmsvga_gmr_desc_t;

typedef struct {
    dma_buffer_t data;
    dma_buffer_t descriptors;
    uint64_t *pages;
    uint32_t gmr_id;
    uint32_t surface_id;
    uint32_t bytes_per_pixel;
    uint32_t device_dirty;
} vmsvga_bo_priv_t;

typedef struct {
    uint32_t shader_id;
    uint32_t stage;
} vmsvga_shader_priv_t;

static sqrm_gpu_device_t g_dev;

static void com(const char *s) {
    if (g_api && g_api->com_write_string) g_api->com_write_string(0x3F8, s);
}

static void com_hex(const char *tag, uint64_t v) {
    char b[96]; int n = 0;
    static const char h[] = "0123456789abcdef";
    for (const char *t = tag; *t && n < 56; t++) b[n++] = *t;
    b[n++] = '0'; b[n++] = 'x';
    for (int sh = 60; sh >= 0; sh -= 4) b[n++] = h[(v >> sh) & 0xF];
    b[n++] = '\n'; b[n] = 0;
    com(b);
}

static inline void svga_out(uint32_t index, uint32_t value) {
    uint64_t f;
    vm_lock_irqsave(&g_reg_lock, &f);
    g_api->outl((uint16_t)(g_io_base + SVGA_INDEX_PORT_OFF), index);
    g_api->outl((uint16_t)(g_io_base + SVGA_VALUE_PORT_OFF), value);
    vm_unlock_irqrestore(&g_reg_lock, f);
}

static inline uint32_t svga_in(uint32_t index) {
    uint64_t f;
    vm_lock_irqsave(&g_reg_lock, &f);
    g_api->outl((uint16_t)(g_io_base + SVGA_INDEX_PORT_OFF), index);
    uint32_t v = g_api->inl((uint16_t)(g_io_base + SVGA_VALUE_PORT_OFF));
    vm_unlock_irqrestore(&g_reg_lock, f);
    return v;
}

static int fifo_write(const void *src, uint32_t bytes);

/* VMware stops polling the FIFO when it goes idle. After publishing commands
 * the guest must set SVGA_FIFO_BUSY 0->1 and, if it won that race, write
 * SVGA_REG_SYNC to wake the host (vmwgfx: vmw_fifo_ping_host). QEMU and
 * VirtualBox poll on their own, which is why only VMware showed nothing. */
static void vmsvga_ping_host(void)
{
    uint32_t expected = 0u;
    if (!g_fifo || !g_fifo_busy_ok) return;
    if (__atomic_compare_exchange_n(&g_fifo[SVGA_FIFO_BUSY], &expected, 1u, 0,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        svga_out(SVGA_REG_SYNC, 1);
}

static int svga_wait_for_fifo(void) {
    if (g_fifo && (g_fifo_caps & SVGA_FIFO_CAP_FENCE)) {
        uint32_t command[2] = { SVGA_CMD_FENCE, 0u };
        uint64_t irq_flags;
        vm_lock_irqsave(&g_fence_lock, &irq_flags);
        command[1] = ++g_next_fence;
        if (!command[1]) command[1] = ++g_next_fence;
        uint32_t fence = command[1];
        int rc = fifo_write(command, sizeof(command));
        vm_unlock_irqrestore(&g_fence_lock, irq_flags);
        if (rc != 0) return -1;

        for (uint32_t spin = 0; spin < 10000000u; spin++) {
            uint32_t completed = g_fifo[SVGA_FIFO_FENCE];
            if ((int32_t)(completed - fence) >= 0) return 0;
            if ((spin & 0xFFFFu) == 0xFFFFu) svga_out(SVGA_REG_SYNC, 1);
            __asm__ volatile("pause");
        }
        return -1;
    }

    svga_out(SVGA_REG_SYNC, 1);
    for (uint32_t spin = 0; spin < 10000000u; spin++)
        if (!svga_in(SVGA_REG_BUSY)) return 0;
    return -1;
}

/* -----------------------------------------------------------------------
 * FIFO write — dword-granular, no byte loops.
 *
 * The FIFO is a write-combining MMIO region. Writing it as 32-bit dwords
 * lets the CPU coalesce writes into cache-line-sized bursts. The old byte
 * loop defeated write combining entirely, serializing every byte through
 * the PCIe bus.
 *
 * We read NEXT_CMD/STOP once per call and only stall if truly full.
 * ----------------------------------------------------------------------- */
static int fifo_write(const void *src, uint32_t bytes)
{
    if (!g_fifo || !src || !bytes || (bytes & 3u)) return -1;

    uint64_t irq_flags;
    vm_lock_irqsave(&g_fifo_lock, &irq_flags);

    uint32_t min = g_fifo[SVGA_FIFO_MIN];
    uint32_t max = g_fifo[SVGA_FIFO_MAX];
    uint32_t next = g_fifo[SVGA_FIFO_NEXT_CMD];
    uint32_t stop = g_fifo[SVGA_FIFO_STOP];
    if (min < 16u || max > g_fifo_bytes || max <= min ||
        ((min | max | next | stop) & 3u) || next < min || next >= max ||
        stop < min || stop >= max || bytes > max - min - 4u) {
        vm_unlock_irqrestore(&g_fifo_lock, irq_flags);
        return -1;
    }

    const uint32_t *words = (const uint32_t *)src;
    uint32_t count = bytes / 4u;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t after = next + 4u;
        if (after >= max) after = min;
        uint32_t spins = 0;
        while (after == stop) {
            if (++spins == 10000000u) {
                vm_unlock_irqrestore(&g_fifo_lock, irq_flags);
                return -1;
            }
            stop = g_fifo[SVGA_FIFO_STOP];
            __asm__ volatile("pause");
        }
        g_fifo[next >> 2] = words[i];
        next = after;
    }
    __sync_synchronize();
    g_fifo[SVGA_FIFO_NEXT_CMD] = next;
    __sync_synchronize();
    vmsvga_ping_host();
    vm_unlock_irqrestore(&g_fifo_lock, irq_flags);
    return 0;
}

static int fifo_init(int extended) {
    if (!g_fifo || g_fifo_bytes < 4096u) return -1;

    g_fifo_caps = extended ? g_fifo[SVGA_FIFO_CAPABILITIES] : 0u;
    g_next_fence = (g_fifo_caps & SVGA_FIFO_CAP_FENCE)
                 ? g_fifo[SVGA_FIFO_FENCE] : 0u;
    uint32_t min = 16u;
    if (extended) {
        uint32_t regs = svga_in(SVGA_REG_MEM_REGS);
        if (regs < SVGA_FIFO_NUM_REGS || regs > 4096u) regs = SVGA_FIFO_NUM_REGS;
        min = regs * 4u;
    }
    uint32_t max = g_fifo_bytes;
    uint32_t mem_size = svga_in(SVGA_REG_MEM_SIZE);
    if (mem_size >= 4096u && mem_size < max) max = mem_size;
    max &= ~3u;
    if (max <= min + 4u) return -1;

    g_fifo[SVGA_FIFO_MIN] = min;
    g_fifo[SVGA_FIFO_MAX] = max;
    g_fifo[SVGA_FIFO_NEXT_CMD] = min;
    g_fifo[SVGA_FIFO_STOP] = min;
    g_fifo_min = min;
    g_fifo_busy_ok = 0;
    if (extended && min > SVGA_FIFO_BUSY * 4u) {
        g_fifo[SVGA_FIFO_BUSY] = 0;
        g_fifo_busy_ok = 1;
    }
    __sync_synchronize();
    return 0;
}

static uint32_t vmsvga_host_3d_version(const sqrm_kernel_api_t *api)
{
    uint64_t t0 = api->get_system_ticks ? api->get_system_ticks() : 0u;
    for (uint32_t spin = 0; spin < 20000000u; spin++) {
        uint32_t v = g_fifo[SVGA_FIFO_3D_HWVERSION];
        if ((g_fifo_caps & SVGA_FIFO_CAP_3D_HWVERSION_REVISED) &&
            g_fifo_min > SVGA_FIFO_3D_HWVERSION_REVISED * 4u &&
            g_fifo[SVGA_FIFO_3D_HWVERSION_REVISED])
            v = g_fifo[SVGA_FIFO_3D_HWVERSION_REVISED];
        if (v) return v;
        if (api->get_system_ticks && api->get_system_ticks() - t0 >= 10u)
            break;                               /* ~100 ms at 100 Hz */
        __asm__ volatile("pause");
    }
    return 0u;
}

/* RECT_FILL / RECT_COPY run on the host asynchronously. Before the CPU writes
 * the framebuffer directly (blit_buffer / blit_from_sg32) those commands must
 * have finished, otherwise the host paints over the new pixels afterwards. */
static void vmsvga_sync_if_pending(void)
{
    if (__atomic_exchange_n(&g_accel_pending, 0u, __ATOMIC_ACQ_REL))
        (void)svga_wait_for_fifo();
}

static inline void vm_copy32(void *d, const void *src, size_t dwords)
{
    __asm__ volatile("rep movsl" : "+D"(d), "+S"(src), "+c"(dwords) :: "memory");
}

static int svga3d_context_define(uint32_t cid)
{
    uint32_t command[] = {
        SVGA3D_CMD_CONTEXT_DEFINE,
        sizeof(uint32_t),
        cid,
    };

    if (g_host_3d_version < SVGA3D_HWVERSION_WS65)
        return -1;
    int rc = fifo_write(command, sizeof(command));
    if (rc == 0) rc = svga_wait_for_fifo();
    if (rc == 0) g_context_ready = 1u;
    return rc;
}

static uint32_t vmsvga_format_bytes(uint32_t format)
{
    switch (format) {
    case GPU3D_FMT_R8_UNORM:
        return 1u;
    case GPU3D_FMT_R16_UINT:
        return 2u;
    case GPU3D_FMT_R32_FLOAT:
    case GPU3D_FMT_R32_UINT:
        return 4u;
    case GPU3D_FMT_R32G32_FLOAT:
        return 8u;
    case GPU3D_FMT_R32G32B32_FLOAT:
        return 12u;
    case GPU3D_FMT_R32G32B32A32_FLOAT:
        return 16u;
    case GPU3D_FMT_B8G8R8A8_UNORM:
    case GPU3D_FMT_B8G8R8X8_UNORM:
    case GPU3D_FMT_R8G8B8A8_UNORM:
    case GPU3D_FMT_D32_FLOAT:
    case GPU3D_FMT_D24_UNORM_S8_UINT:
        return 4u;
    default:
        return 0u;
    }
}

static uint32_t vmsvga_surface_format(uint32_t format)
{
    switch (format) {
    case GPU3D_FMT_R8_UNORM:
        return SVGA3D_SURFACE_FORMAT_R8_UNORM;
    case GPU3D_FMT_R16_UINT:
        return SVGA3D_SURFACE_FORMAT_R16_UINT;
    case GPU3D_FMT_R32_UINT:
        return SVGA3D_SURFACE_FORMAT_R32_UINT;
    case GPU3D_FMT_R32_FLOAT:
        return SVGA3D_SURFACE_FORMAT_R_FLOAT;
    case GPU3D_FMT_R32G32_FLOAT:
        return SVGA3D_SURFACE_FORMAT_RG_FLOAT;
    case GPU3D_FMT_R32G32B32_FLOAT:
        return SVGA3D_SURFACE_FORMAT_RGB_FLOAT;
    case GPU3D_FMT_R32G32B32A32_FLOAT:
        return SVGA3D_SURFACE_FORMAT_RGBA_FLOAT;
    case GPU3D_FMT_B8G8R8A8_UNORM:
        return SVGA3D_SURFACE_FORMAT_A8R8G8B8;
    case GPU3D_FMT_B8G8R8X8_UNORM:
        return SVGA3D_SURFACE_FORMAT_X8R8G8B8;
    case GPU3D_FMT_R8G8B8A8_UNORM:
        return SVGA3D_SURFACE_FORMAT_R8G8B8A8;
    case GPU3D_FMT_D32_FLOAT:
        return SVGA3D_SURFACE_FORMAT_Z_D32;
    case GPU3D_FMT_D24_UNORM_S8_UINT:
        return SVGA3D_SURFACE_FORMAT_Z_D24S8;
    default:
        return 0u;
    }
}

static int vmsvga_scanout_format(uint32_t format)
{
    return format == GPU3D_FMT_B8G8R8A8_UNORM ||
           format == GPU3D_FMT_B8G8R8X8_UNORM ||
           format == GPU3D_FMT_R8G8B8A8_UNORM;
}

static int vmsvga_gmr_alloc(uint32_t *out_id)
{
    uint64_t flags;
    if (!out_id || g_gmr_max_ids < 2u) return -1;
    vm_lock_irqsave(&g_resource_lock, &flags);
    uint32_t limit = g_gmr_max_ids < sizeof(g_gmr_ids) ?
                     g_gmr_max_ids : (uint32_t)sizeof(g_gmr_ids);
    for (uint32_t id = 1; id < limit; id++) {
        if (!g_gmr_ids[id]) {
            g_gmr_ids[id] = 1u;
            *out_id = id;
            vm_unlock_irqrestore(&g_resource_lock, flags);
            return 0;
        }
    }
    vm_unlock_irqrestore(&g_resource_lock, flags);
    return -1;
}

static void vmsvga_gmr_release(uint32_t id)
{
    uint64_t flags;
    if (!id || id >= sizeof(g_gmr_ids)) return;
    vm_lock_irqsave(&g_resource_lock, &flags);
    svga_out(SVGA_REG_GMR_ID, id);
    svga_out(SVGA_REG_GMR_DESCRIPTOR, 0u);
    (void)svga_in(SVGA_REG_GMR_DESCRIPTOR);
    g_gmr_ids[id] = 0u;
    vm_unlock_irqrestore(&g_resource_lock, flags);
}

static int vmsvga_surface_define(uint32_t sid, uint32_t flags, uint32_t format,
                                 uint32_t width, uint32_t height,
                                 uint32_t mip_levels)
{
    uint32_t command[2u + 9u + 3u * 13u] = { 0 };
    if (!mip_levels || mip_levels > 13u) return -1;
    command[0] = SVGA3D_CMD_SURFACE_DEFINE;
    command[1] = 36u + mip_levels * 12u;
    command[2] = sid;
    command[3] = flags;
    command[4] = format;
    command[5] = mip_levels;
    for (uint32_t level = 0u; level < mip_levels; level++) {
        uint32_t size_index = 11u + level * 3u;
        command[size_index] = width;
        command[size_index + 1u] = height;
        command[size_index + 2u] = 1u;
        if (width > 1u) width >>= 1u;
        if (height > 1u) height >>= 1u;
    }
    return fifo_write(command, 8u + command[1]);
}

static int __attribute__((unused))
vmsvga_bo_create(const gpu3d_bo_desc_t *desc, gpu3d_bo_t *out)
{
    vmsvga_bo_priv_t *priv;
    vmsvga_gmr_desc_t *gmr_desc;
    uint32_t pixel_bytes, width, height, mip_levels;
    uint32_t surface_format, surface_flags = 0;
    uint64_t rounded_size;
    int error = GPU3D_ERR_NOMEM;
    int image;

    if (!desc || !out || !g_api->dma_alloc || !g_api->dma_free ||
        !g_api->kfree || !g_context_ready)
        return GPU3D_ERR_NOSYS;
    if ((desc->usage & ~GPU3D_BO_USAGE_MASK_V1) ||
        desc->placement > GPU3D_PLACE_VRAM)
        return GPU3D_ERR_INVAL;
    image = desc->width != 0u || desc->height != 0u;
    if (!image && desc->mip_levels > 1u) return GPU3D_ERR_INVAL;
    if (!image && (!desc->size_bytes ||
                   desc->size_bytes > 64u * 1024u * 1024u))
        return GPU3D_ERR_INVAL;
    pixel_bytes = image ? vmsvga_format_bytes(desc->format) : 1u;
    if (image && (!desc->width || !desc->height || !pixel_bytes ||
                  desc->width > 4096u || desc->height > 4096u))
        return GPU3D_ERR_INVAL;
    mip_levels = image && desc->mip_levels ? desc->mip_levels : 1u;
    if (image) {
        uint32_t max_levels = 1u;
        for (uint32_t dim = desc->width > desc->height ? desc->width :
                            desc->height; dim > 1u; dim >>= 1u)
            max_levels++;
        if (mip_levels > max_levels) return GPU3D_ERR_INVAL;
        rounded_size = 0u;
        width = desc->width;
        height = desc->height;
        for (uint32_t level = 0u; level < mip_levels; level++) {
            rounded_size += (uint64_t)width * height * pixel_bytes;
            if (width > 1u) width >>= 1u;
            if (height > 1u) height >>= 1u;
        }
    } else {
        mip_levels = 1u;
        rounded_size = desc->size_bytes;
    }
    rounded_size = (rounded_size + 4095u) & ~4095ull;
    if (!rounded_size || rounded_size > 64u * 1024u * 1024u)
        return GPU3D_ERR_INVAL;

    priv = (vmsvga_bo_priv_t *)g_api->kmalloc(sizeof(*priv));
    if (!priv) return GPU3D_ERR_NOMEM;
    memset(priv, 0, sizeof(*priv));
    priv->pages = (uint64_t *)g_api->kmalloc(
        (size_t)(rounded_size >> 12) * sizeof(uint64_t));
    if (!priv->pages || g_api->dma_alloc(&priv->data, (size_t)rounded_size, 4096u) ||
        g_api->dma_alloc(&priv->descriptors, 4096u, 4096u))
        goto fail;
    if (!priv->data.virt || !priv->descriptors.virt ||
        (priv->data.phys & 4095u) || (priv->descriptors.phys & 4095u) ||
        priv->data.phys > UINT64_MAX - (rounded_size - 1u) ||
        ((priv->data.phys + rounded_size - 1u) >> 12) > 0xFFFFFFFFu ||
        (priv->descriptors.phys >> 12) > 0xFFFFFFFFu)
        goto fail;
    memset(priv->data.virt, 0, (size_t)rounded_size);
    for (uint32_t page = 0; page < (uint32_t)(rounded_size >> 12); page++)
        priv->pages[page] = priv->data.phys + ((uint64_t)page << 12);

    if (vmsvga_gmr_alloc(&priv->gmr_id) != 0) goto fail;
    gmr_desc = (vmsvga_gmr_desc_t *)priv->descriptors.virt;
    gmr_desc[0].ppn = (uint32_t)(priv->data.phys >> 12);
    gmr_desc[0].num_pages = (uint32_t)(rounded_size >> 12);
    gmr_desc[1].ppn = 0;
    gmr_desc[1].num_pages = 0;
    uint64_t irq_flags;
    vm_lock_irqsave(&g_resource_lock, &irq_flags);
    svga_out(SVGA_REG_GMR_ID, priv->gmr_id);
    svga_out(SVGA_REG_GMR_DESCRIPTOR,
             (uint32_t)(priv->descriptors.phys >> 12));
    (void)svga_in(SVGA_REG_GMR_DESCRIPTOR);
    vm_unlock_irqrestore(&g_resource_lock, irq_flags);

    priv->surface_id = __sync_fetch_and_add(&g_next_surface_id, 1u);
    if (!priv->surface_id) goto fail_gmr;
    if (image) {
        surface_format = vmsvga_surface_format(desc->format);
        if (desc->usage & GPU3D_BO_RENDER_TARGET)
            surface_flags |= SVGA3D_SURFACE_HINT_RENDERTARGET;
        if (desc->usage & GPU3D_BO_SAMPLED)
            surface_flags |= SVGA3D_SURFACE_HINT_TEXTURE;
        if (desc->usage & GPU3D_BO_DEPTH_STENCIL)
            surface_flags |= SVGA3D_SURFACE_HINT_DEPTHSTENCIL;
        width = desc->width;
        height = desc->height;
    } else {
        surface_format = SVGA3D_SURFACE_FORMAT_BUFFER;
        if (desc->usage & GPU3D_BO_VERTEX)
            surface_flags |= SVGA3D_SURFACE_HINT_VERTEXBUFFER;
        if (desc->usage & GPU3D_BO_INDEX)
            surface_flags |= SVGA3D_SURFACE_HINT_INDEXBUFFER;
        width = (uint32_t)rounded_size;
        height = 1u;
    }
    if (vmsvga_surface_define(priv->surface_id, surface_flags, surface_format,
                              width, height, mip_levels) != 0) {
        error = GPU3D_ERR_IO;
        goto fail_gmr;
    }

    memset(out, 0, sizeof(*out));
    out->priv = (uint64_t)(uintptr_t)priv;
    out->size_bytes = rounded_size;
    out->pages = priv->pages;
    out->page_count = (uint32_t)(rounded_size >> 12);
    out->pitch_bytes = image ? desc->width * pixel_bytes : 0u;
    out->kva = priv->data.virt;
    out->desc = *desc;
    return GPU3D_OK;

fail_gmr:
    vmsvga_gmr_release(priv->gmr_id);
fail:
    if (priv->data.virt) g_api->dma_free(&priv->data);
    if (priv->descriptors.virt) g_api->dma_free(&priv->descriptors);
    if (priv->pages) g_api->kfree(priv->pages);
    g_api->kfree(priv);
    return error;
}

static void __attribute__((unused)) vmsvga_bo_destroy(gpu3d_bo_t *bo)
{
    vmsvga_bo_priv_t *priv;
    uint32_t command[3];
    if (!bo || !bo->priv) return;
    priv = (vmsvga_bo_priv_t *)(uintptr_t)bo->priv;
    command[0] = SVGA3D_CMD_SURFACE_DESTROY;
    command[1] = sizeof(uint32_t);
    command[2] = priv->surface_id;
    if (fifo_write(command, sizeof(command)) != 0 ||
        svga_wait_for_fifo() != 0)
        return;
    vmsvga_gmr_release(priv->gmr_id);
    g_api->dma_free(&priv->data);
    g_api->dma_free(&priv->descriptors);
    g_api->kfree(priv->pages);
    g_api->kfree(priv);
    memset(bo, 0, sizeof(*bo));
}

enum {
    D3D_OP_MOV = 1u,
    D3D_OP_ADD = 2u,
    D3D_OP_SUB = 3u,
    D3D_OP_MAD = 4u,
    D3D_OP_MUL = 5u,
    D3D_OP_RCP = 6u,
    D3D_OP_RSQ = 7u,
    D3D_OP_MIN = 10u,
    D3D_OP_MAX = 11u,
    D3D_OP_FRC = 19u,
    D3D_OP_EXP = 14u,
    D3D_OP_LOG = 15u,
    D3D_OP_DCL = 31u,
    D3D_OP_SINCOS = 37u,
    D3D_OP_TEXKILL = 65u,
    D3D_OP_TEXLD = 66u,
    D3D_OP_SETP = 94u,
    D3D_OP_DEF = 81u,
    D3D_REG_TEMP = 0u,
    D3D_REG_INPUT = 1u,
    D3D_REG_CONST = 2u,
    D3D_REG_RASTOUT = 4u,
    D3D_REG_TEXCRDOUT = 6u,
    D3D_REG_COLOROUT = 8u,
    D3D_REG_MISCTYPE = 17u,
    D3D_REG_PREDICATE = 19u,
    D3D_REG_SAMPLER = 10u,
    D3D_USAGE_POSITION = 0u,
    D3D_USAGE_COLOR = 10u,
    D3D_USAGE_TEXCOORD = 5u,
    D3D_DECL_D3DCOLOR = 4u,
    D3D_DECL_UBYTE4N = 8u,
    D3D_END = 0x0000FFFFu,
    VMSVGA_UMCS_MAGIC = 0x53434D55u,
    VMSVGA_UMCS_MAX_INSTRUCTIONS = 256u,
    VMSVGA_D3D_MAX_TOKENS = 4096u
};

static uint32_t d3d_reg(uint32_t type, uint32_t index)
{
    return 0x80000000u | (index & 0x7FFu) |
           ((type & 7u) << 28) | ((type & 0x18u) << 8);
}

static int vmsvga_umcs_temp_index(uint32_t stage, uint32_t vector,
                                 uint32_t *index)
{
    uint32_t ordinal;
    if (!index) return -1;
    if (stage == GPU3D_STAGE_VERTEX) {
        if (vector < 17u) return -1;
        ordinal = vector - 17u;
    } else {
        if (vector >= 9u && vector < 16u)
            ordinal = vector - 9u;
        else if (vector > 16u)
            ordinal = vector - 10u;
        else
            return -1;
    }
    for (uint32_t candidate = 0u; candidate < 32u; candidate++) {
        if ((stage == GPU3D_STAGE_VERTEX &&
             candidate >= 8u && candidate <= 11u) ||
            (stage == GPU3D_STAGE_FRAGMENT &&
             (candidate == 11u || candidate == 27u)) ||
            (candidate >= 12u && candidate <= 26u))
            continue;
        if (!ordinal) {
            *index = candidate;
            return 0;
        }
        ordinal--;
    }
    return -1;
}

static int vmsvga_umcs_reg(uint32_t stage, uint32_t model3, uint32_t reg,
                           uint32_t *type,
                           uint32_t *index, uint32_t *lane)
{
    if (reg == 1023u) {
        *type = D3D_REG_CONST;
        *index = stage == GPU3D_STAGE_VERTEX ? 253u : 31u;
        *lane = 0u;
        return 0;
    }
    uint32_t vector = reg / 4u;
    if (stage == GPU3D_STAGE_VERTEX) {
        if (vector < GPU3D_MAX_VERTEX_ATTRS) {
            *type = D3D_REG_INPUT;
            *index = vector;
        } else if (vector == 8u) {
            *type = model3 ? D3D_REG_TEXCRDOUT : D3D_REG_RASTOUT;
            *index = 0;
        } else if (vector >= 9u && vector < 17u) {
            *type = D3D_REG_TEXCRDOUT;
            *index = model3 ? vector - 8u : vector - 9u;
        } else {
            uint32_t temp;
            if (vmsvga_umcs_temp_index(stage, vector, &temp)) return -1;
            *type = D3D_REG_TEMP;
            *index = temp;
        }
    } else {
        if (vector < 8u) {
            *type = D3D_REG_INPUT;
            *index = vector;
        } else if (vector == 8u) {
            if ((reg & 3u) >= 2u) return -1;
            *type = D3D_REG_MISCTYPE;
            *index = 0u;
        } else if (vector == 16u) {
            *type = model3 ? D3D_REG_TEMP : D3D_REG_COLOROUT;
            *index = model3 ? 27u : 0u;
        } else {
            uint32_t temp;
            if (vmsvga_umcs_temp_index(stage, vector, &temp)) return -1;
            *type = D3D_REG_TEMP;
            *index = temp;
        }
    }
    *lane = reg & 3u;
    return 0;
}

static uint32_t d3d_dst(uint32_t type, uint32_t index, uint32_t lane)
{
    return d3d_reg(type, index) | (1u << (16u + lane));
}

static uint32_t d3d_dst_sat(uint32_t type, uint32_t index, uint32_t lane,
                           uint32_t modifier)
{
    return d3d_dst(type, index, lane) |
           ((modifier & (1u << 6)) ? (1u << 20) : 0u);
}

static uint32_t d3d_src(uint32_t type, uint32_t index, uint32_t lane)
{
    uint32_t swizzle = lane * 0x55u;
    return d3d_reg(type, index) | (swizzle << 16);
}

static uint32_t d3d_src_mod(uint32_t type, uint32_t index, uint32_t lane,
                           uint32_t modifier, uint32_t neg_bit,
                           uint32_t abs_bit)
{
    uint32_t source = d3d_src(type, index, lane);
    uint32_t neg = (modifier >> neg_bit) & 1u;
    uint32_t absolute = (modifier >> abs_bit) & 1u;
    uint32_t d3d_modifier = absolute ? (neg ? 12u : 11u) :
                                      (neg ? 1u : 0u);
    return source | (d3d_modifier << 24);
}

static int d3d_emit(uint32_t *tokens, uint32_t *count, uint32_t value)
{
    if (*count >= VMSVGA_D3D_MAX_TOKENS) return -1;
    tokens[(*count)++] = value;
    return 0;
}

static int d3d_ins(uint32_t *tokens, uint32_t *count, uint32_t op,
                   uint32_t dst, uint32_t s0, uint32_t s1, uint32_t s2,
                   uint32_t nsrc)
{
    if (d3d_emit(tokens, count, op | ((nsrc + 1u) << 24)) ||
        d3d_emit(tokens, count, dst) || d3d_emit(tokens, count, s0))
        return -1;
    if (nsrc > 1u && d3d_emit(tokens, count, s1)) return -1;
    if (nsrc > 2u && d3d_emit(tokens, count, s2)) return -1;
    return 0;
}

static int vmsvga_umcs_translate(uint32_t stage, const uint8_t *module,
                                 size_t size, uint32_t *tokens,
                                 uint32_t *token_count)
{
    uint32_t magic, count, constants = 0, out = 0, has_trig = 0;
    uint32_t texture_mask = 0, has_constant_buffer = 0;
    uint32_t has_fragment_position = 0, has_kill = 0;
    uint32_t has_compare = 0;
    uint32_t has_movp = 0;
    uint32_t input_mask = 1u;
    uint16_t version_major, version_minor;
    uint32_t capabilities, reserved;
    uint16_t constant_for_pc[VMSVGA_UMCS_MAX_INSTRUCTIONS];
    if (size < 20u) return -1;
    memcpy(&magic, module, sizeof(magic));
    memcpy(&version_major, module + 4, sizeof(version_major));
    memcpy(&version_minor, module + 6, sizeof(version_minor));
    memcpy(&count, module + 8, sizeof(count));
    memcpy(&capabilities, module + 12, sizeof(capabilities));
    memcpy(&reserved, module + 16, sizeof(reserved));
    if (magic != VMSVGA_UMCS_MAGIC || count == 0u ||
        version_major != 2u || version_minor != 0u || capabilities != 0u ||
        reserved != 0u ||
        count > VMSVGA_UMCS_MAX_INSTRUCTIONS ||
        size != 20u + (size_t)count * sizeof(uint64_t))
        return -1;
    for (uint32_t pc = 0; pc < count; pc++) {
        uint64_t instruction;
        memcpy(&instruction, module + 20u + (size_t)pc * sizeof(instruction),
               sizeof(instruction));
        uint32_t op = (uint32_t)(instruction >> 56);
        uint32_t format = (uint32_t)((instruction >> 54) & 3u);
        uint32_t predicate = (uint32_t)((instruction >> 50) & 15u);
        uint32_t expected_format =
            op == 0x02u ? 1u :
            ((op >= 0x66u && op <= 0x6Au) ||
             op == 0x6Du || op == 0x6Eu) ? 3u : 0u;
        if (predicate || format != expected_format ||
            (format == 0u && (instruction & 0x380u)))
            return -1;
        if (op == 0x5Fu && (instruction & 0x3FFu)) return -1;
        if (stage == GPU3D_STAGE_FRAGMENT && format == 0u) {
            uint32_t rd = (uint32_t)((instruction >> 40) & 0x3FFu);
            uint32_t rs = (uint32_t)((instruction >> 30) & 0x3FFu);
            uint32_t rt = (uint32_t)((instruction >> 20) & 0x3FFu);
            uint32_t ra = (uint32_t)((instruction >> 10) & 0x3FFu);
            if ((rd >= 32u && rd < 36u) ||
                (rs >= 32u && rs < 36u) ||
                (rt >= 32u && rt < 36u) ||
                (op == 0x33u && ra >= 32u && ra < 36u))
                has_fragment_position = 1u;
        }
        if (format == 3u && op >= 0x68u && op <= 0x6Au) {
            uint32_t coord = (uint32_t)((instruction >> 30) & 0x3FFu);
            if (stage == GPU3D_STAGE_FRAGMENT &&
                ((coord >= 32u && coord < 36u) ||
                 (coord + 1u >= 32u && coord + 1u < 36u)))
                has_fragment_position = 1u;
        }
        if (stage == GPU3D_STAGE_VERTEX && format == 0u && op != 0x5Fu &&
            op != 0x59u && op != 0x66u && op != 0x6Du && op != 0x6Eu) {
            uint32_t src[3] = {
                (uint32_t)((instruction >> 30) & 0x3FFu),
                (uint32_t)((instruction >> 20) & 0x3FFu),
                (uint32_t)((instruction >> 10) & 0x3FFu)
            };
            for (uint32_t k = 0; k < (op == 0x33u ? 3u : 2u); k++)
                if (src[k] != 1023u && src[k] / 4u < GPU3D_MAX_VERTEX_ATTRS)
                    input_mask |= 1u << (src[k] / 4u);
        }
        constant_for_pc[pc] = 0xFFFFu;
        if (op == 0x02u) {
            if (constants >= 256u) return -1;
            constant_for_pc[pc] = (uint16_t)constants++;
        } else if (op == 0x41u || op == 0x42u) {
            has_trig = 1u;
        } else if (op == 0x59u) {
            if (stage != GPU3D_STAGE_FRAGMENT) return -1;
            has_kill = 1u;
        } else if (op == 0x3Bu) {
            uint32_t predicate_reg =
                (uint32_t)((instruction >> 40) & 0x3FFu) & 15u;
            if (predicate_reg) has_compare = 1u;
        } else if (op == 0x04u) {
            has_movp = 1u;
            has_compare = 1u;
        } else if (op == 0x68u || op == 0x69u || op == 0x6Au) {
            uint32_t tex = (uint32_t)((instruction >> 22) & 0xFFu);
            if (stage != GPU3D_STAGE_FRAGMENT || tex >= GPU3D_MAX_TEXTURE_SLOTS)
                return -1;
            texture_mask |= 1u << tex;
        } else if (op == 0x66u) {
            uint32_t rs = (uint32_t)((instruction >> 30) & 0x3FFu);
            uint32_t slot = (uint32_t)((instruction >> 22) & 0xFFu);
            uint32_t size_class = (uint32_t)((instruction >> 19) & 7u);
            uint32_t raw_offset = (uint32_t)(instruction & 0x7FFFFu);
            int32_t offset = (raw_offset & 0x40000u) ?
                             (int32_t)(raw_offset | 0xFFF80000u) :
                             (int32_t)raw_offset;
            if (rs != 1023u || slot >= GPU3D_MAX_CONST_SLOTS ||
                size_class != 2u || offset < 0 || offset >= 128 ||
                (offset & 3))
                return -1;
            has_constant_buffer = 1u;
        } else if (op != 0x01u && op != 0x30u && op != 0x31u &&
                   op != 0x32u && op != 0x33u && op != 0x34u && op != 0x35u &&
                   op != 0x36u && op != 0x37u && op != 0x38u && op != 0x39u &&
                   op != 0x3Au && op != 0x3Bu && op != 0x3Cu &&
                   op != 0x04u && op != 0x1Fu && op != 0x43u && op != 0x44u &&
                   op != 0x59u && op != 0x5Fu &&
                   op != 0x6Du && op != 0x6Eu) {
            return -1;
        }
    }
    if (has_trig && stage != GPU3D_STAGE_VERTEX)
        return -1;
    if (has_constant_buffer && stage == GPU3D_STAGE_FRAGMENT && constants)
        return -1;
    uint32_t fragment_model3 = stage == GPU3D_STAGE_FRAGMENT;
    uint32_t shader_model3 = 1u;
    uint32_t constant_base = has_constant_buffer ? 32u : 0u;
    uint32_t constant_limit = stage == GPU3D_STAGE_VERTEX ?
        (has_movp ? 251u : has_compare ? 252u : 253u) :
        fragment_model3 ? (has_movp ? 220u : has_compare ? 221u : 222u) : 31u;
    if (has_trig && constant_limit > 246u) constant_limit = 246u;
    if (constants + constant_base > constant_limit)
        return -1;
    for (uint32_t pc = 0; pc < count; pc++)
        if (constant_for_pc[pc] != 0xFFFFu)
            constant_for_pc[pc] = (uint16_t)(constant_for_pc[pc] + constant_base);

    if (d3d_emit(tokens, &out, stage == GPU3D_STAGE_VERTEX
                 ? 0xFFFE0300u :
                 fragment_model3 ? 0xFFFF0300u : 0xFFFF0200u))
        return -1;
    if (stage == GPU3D_STAGE_VERTEX) {
        for (uint32_t input = 0u; input < 8u; input++) {
            uint32_t semantic = input == 0u ? 0x80000000u | D3D_USAGE_POSITION :
                                input == 1u ? 0x80000000u | D3D_USAGE_COLOR :
                                0x80000000u | D3D_USAGE_TEXCOORD |
                                ((input - 2u) << 16);
            if (!(input_mask & (1u << input))) continue;
            if (d3d_emit(tokens, &out, D3D_OP_DCL | (2u << 24)) ||
                d3d_emit(tokens, &out, semantic) ||
                d3d_emit(tokens, &out,
                         d3d_reg(D3D_REG_INPUT, input) | (0xFu << 16)))
                return -1;
        }
        if (shader_model3) {
            for (uint32_t output = 0u; output < 9u; output++) {
                uint32_t usage = output == 0u ? D3D_USAGE_POSITION :
                                 D3D_USAGE_TEXCOORD;
                uint32_t usage_index = output == 0u ? 0u : output - 1u;
                if (d3d_emit(tokens, &out, D3D_OP_DCL | (2u << 24)) ||
                    d3d_emit(tokens, &out, 0x80000000u | usage |
                             (usage_index << 16)) ||
                    d3d_emit(tokens, &out,
                             d3d_reg(D3D_REG_TEXCRDOUT, output) |
                             (0xFu << 16)))
                    return -1;
            }
        }
    } else {
        for (uint32_t input = 0; input < 8u; input++) {
            uint32_t semantic = 0x80000000u | D3D_USAGE_TEXCOORD |
                                (input << 16);
            if (d3d_emit(tokens, &out, D3D_OP_DCL | (2u << 24)) ||
                d3d_emit(tokens, &out, semantic) ||
                d3d_emit(tokens, &out,
                         d3d_reg(D3D_REG_INPUT, input) | (0xFu << 16)))
                return -1;
        }
        if (has_fragment_position &&
            (d3d_emit(tokens, &out, D3D_OP_DCL | (2u << 24)) ||
             d3d_emit(tokens, &out, 0x80000000u) ||
             d3d_emit(tokens, &out, 0x90031000u)))
            return -1;
    }

    for (uint32_t slot = 0; slot < GPU3D_MAX_TEXTURE_SLOTS; slot++) {
        if (!(texture_mask & (1u << slot))) continue;
        if (d3d_emit(tokens, &out, D3D_OP_DCL | (2u << 24)) ||
            d3d_emit(tokens, &out, 0x90000000u) ||
            d3d_emit(tokens, &out, d3d_reg(D3D_REG_SAMPLER, slot) |
                     (0xFu << 16)))
            return -1;
    }

    for (uint32_t pc = 0; pc < count; pc++) {
        if (constant_for_pc[pc] == 0xFFFFu) continue;
        uint64_t instruction;
        memcpy(&instruction, module + 20u + (size_t)pc * sizeof(instruction),
               sizeof(instruction));
        uint32_t immediate = (uint32_t)(instruction >> 8);
        if (d3d_emit(tokens, &out, D3D_OP_DEF | (5u << 24)) ||
            d3d_emit(tokens, &out,
                     d3d_reg(D3D_REG_CONST, constant_for_pc[pc]) |
                     (0xFu << 16)) ||
            d3d_emit(tokens, &out, immediate) ||
            d3d_emit(tokens, &out, immediate) ||
            d3d_emit(tokens, &out, immediate) ||
            d3d_emit(tokens, &out, immediate))
            return -1;
    }

    if (has_trig) {
        static const uint32_t trig_constants[3][4] = {
            { 0x3E22F983u, 0x3F000000u, 0x40C90FDBu, 0xC0490FDBu },
            { 0xBE2AAAABu, 0x3C088889u, 0xB9500D01u, 0x3638EF1Du },
            { 0xB2D7322Bu, 0x2F309231u, 0x3E800000u, 0x3F800000u },
        };
        for (uint32_t c = 0; c < 3u; c++) {
            if (d3d_emit(tokens, &out, D3D_OP_DEF | (5u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_reg(D3D_REG_CONST, 246u + c) | (0xFu << 16)) ||
                d3d_emit(tokens, &out, trig_constants[c][0]) ||
                d3d_emit(tokens, &out, trig_constants[c][1]) ||
                d3d_emit(tokens, &out, trig_constants[c][2]) ||
                d3d_emit(tokens, &out, trig_constants[c][3]))
                return -1;
        }
    }

    uint32_t zero_register = stage == GPU3D_STAGE_VERTEX ? 253u :
                             fragment_model3 ? 222u : 31u;
    if (d3d_emit(tokens, &out, D3D_OP_DEF | (5u << 24)) ||
        d3d_emit(tokens, &out,
                 d3d_reg(D3D_REG_CONST, zero_register) | (0xFu << 16)) ||
        d3d_emit(tokens, &out, 0u) || d3d_emit(tokens, &out, 0u) ||
        d3d_emit(tokens, &out, 0u) || d3d_emit(tokens, &out, 0u))
        return -1;
    uint32_t one_register = stage == GPU3D_STAGE_VERTEX ? 252u : 221u;
    if (has_compare &&
        (d3d_emit(tokens, &out, D3D_OP_DEF | (5u << 24)) ||
         d3d_emit(tokens, &out,
                  d3d_reg(D3D_REG_CONST, one_register) | (0xFu << 16)) ||
         d3d_emit(tokens, &out, 0x3F800000u) ||
         d3d_emit(tokens, &out, 0x3F800000u) ||
         d3d_emit(tokens, &out, 0x3F800000u) ||
         d3d_emit(tokens, &out, 0x3F800000u)))
        return -1;
    uint32_t all_bits_register = stage == GPU3D_STAGE_VERTEX ? 251u : 220u;
    if (has_movp &&
        (d3d_emit(tokens, &out, D3D_OP_DEF | (5u << 24)) ||
         d3d_emit(tokens, &out,
                  d3d_reg(D3D_REG_CONST, all_bits_register) | (0xFu << 16)) ||
         d3d_emit(tokens, &out, 0xFFFFFFFFu) ||
         d3d_emit(tokens, &out, 0xFFFFFFFFu) ||
         d3d_emit(tokens, &out, 0xFFFFFFFFu) ||
         d3d_emit(tokens, &out, 0xFFFFFFFFu)))
        return -1;
    if (has_kill &&
        (d3d_emit(tokens, &out, D3D_OP_DEF | (5u << 24)) ||
         d3d_emit(tokens, &out,
                  d3d_reg(D3D_REG_CONST, 223u) | (0xFu << 16)) ||
         d3d_emit(tokens, &out, 0xBF800000u) ||
         d3d_emit(tokens, &out, 0xBF800000u) ||
         d3d_emit(tokens, &out, 0xBF800000u) ||
         d3d_emit(tokens, &out, 0xBF800000u)))
        return -1;

    uint32_t zero_temp_count =
        stage == GPU3D_STAGE_VERTEX ? 8u : 11u;
    for (uint32_t temp = 0; temp < zero_temp_count; temp++) {
        if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
            d3d_emit(tokens, &out,
                     d3d_reg(D3D_REG_TEMP, temp) | (0xFu << 16)) ||
            d3d_emit(tokens, &out,
                     d3d_src(D3D_REG_CONST, zero_register, 0u)))
            return -1;
    }
    if (has_compare) {
        for (uint32_t predicate_reg = 1u; predicate_reg < 16u;
             predicate_reg++) {
            uint32_t predicate_temp = 11u + predicate_reg;
            if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_dst(D3D_REG_TEMP, predicate_temp, 0u)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_CONST, zero_register, 0u)))
                return -1;
        }
    }
    if (stage == GPU3D_STAGE_FRAGMENT &&
        (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
         d3d_emit(tokens, &out,
                  d3d_reg(D3D_REG_TEMP, 27u) | (0xFu << 16)) ||
         d3d_emit(tokens, &out,
                  d3d_src(D3D_REG_CONST, zero_register, 0u))))
        return -1;
    if (stage == GPU3D_STAGE_VERTEX) {
        if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
            d3d_emit(tokens, &out,
                     d3d_reg(D3D_REG_TEXCRDOUT, 0u) | (0xFu << 16)) ||
            d3d_emit(tokens, &out,
                     d3d_src(D3D_REG_CONST, zero_register, 0u)))
            return -1;
        for (uint32_t output = 0; output < 8u; output++) {
            if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_reg(D3D_REG_TEXCRDOUT, output + 1u) |
                         (0xFu << 16)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_CONST, zero_register, 0u)))
                return -1;
        }
    } else if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
               d3d_emit(tokens, &out,
                        d3d_reg(D3D_REG_COLOROUT, 0u) | (0xFu << 16)) ||
               d3d_emit(tokens, &out,
                        d3d_src(D3D_REG_CONST, zero_register, 0u))) {
        return -1;
    }

    for (uint32_t pc = 0; pc < count; pc++) {
        uint64_t ins;
        memcpy(&ins, module + 20u + (size_t)pc * sizeof(ins), sizeof(ins));
        uint32_t op = (uint32_t)(ins >> 56);
        uint32_t rd = (uint32_t)((ins >> 40) & 0x3FFu);
        uint32_t rs = (uint32_t)((ins >> 30) & 0x3FFu);
        uint32_t rt = (uint32_t)((ins >> 20) & 0x3FFu);
        uint32_t ra = (uint32_t)((ins >> 10) & 0x3FFu);
        uint32_t modifier = (uint32_t)(ins & 0x3FFu);
        uint32_t dt, di, dl, st, si, sl, tt, ti, tl;
        if (op == 0x04u) {
            uint32_t predicate_reg = modifier & 1u ? rd & 15u : rs & 15u;
            if (modifier & 1u) {
                if (!predicate_reg) continue;
                uint32_t predicate_temp = 11u + predicate_reg;
                if (vmsvga_umcs_reg(stage, shader_model3, rs,
                                    &st, &si, &sl) ||
                    d3d_emit(tokens, &out, D3D_OP_SETP | (3u << 24) |
                             (5u << 16)) ||
                    d3d_emit(tokens, &out,
                             d3d_dst(D3D_REG_PREDICATE, 0u, 0u)) ||
                    d3d_emit(tokens, &out, d3d_src(st, si, sl)) ||
                    d3d_emit(tokens, &out,
                             d3d_src(D3D_REG_CONST, zero_register, 0u)) ||
                    d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                    d3d_emit(tokens, &out,
                             d3d_dst(D3D_REG_TEMP, predicate_temp, 0u)) ||
                    d3d_emit(tokens, &out,
                             d3d_src(D3D_REG_CONST, zero_register, 0u)) ||
                    d3d_emit(tokens, &out, D3D_OP_MOV | (3u << 24) |
                             (1u << 28)) ||
                    d3d_emit(tokens, &out,
                             d3d_dst(D3D_REG_TEMP, predicate_temp, 0u)) ||
                    d3d_emit(tokens, &out,
                             d3d_reg(D3D_REG_PREDICATE, 0u)) ||
                    d3d_emit(tokens, &out,
                             d3d_src(D3D_REG_CONST, one_register, 0u)))
                    return -1;
                continue;
            }
            if (vmsvga_umcs_reg(stage, shader_model3, rd, &dt, &di, &dl) ||
                dt == D3D_REG_INPUT || dt == D3D_REG_MISCTYPE)
                return -1;
            if (!predicate_reg) {
                if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                    d3d_emit(tokens, &out, d3d_dst(dt, di, dl)) ||
                    d3d_emit(tokens, &out,
                             d3d_src(D3D_REG_CONST, all_bits_register, 0u)))
                    return -1;
                continue;
            }
            uint32_t predicate_temp = 11u + predicate_reg;
            if (d3d_emit(tokens, &out, D3D_OP_SETP | (3u << 24) |
                         (1u << 16)) ||
                d3d_emit(tokens, &out,
                         d3d_dst(D3D_REG_PREDICATE, 0u, 0u)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_TEMP, predicate_temp, 0u)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_CONST, zero_register, 0u)) ||
                d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                d3d_emit(tokens, &out, d3d_dst(dt, di, dl)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_CONST, zero_register, 0u)) ||
                d3d_emit(tokens, &out, D3D_OP_MOV | (3u << 24) |
                         (1u << 28)) ||
                d3d_emit(tokens, &out, d3d_dst(dt, di, dl)) ||
                d3d_emit(tokens, &out,
                         d3d_reg(D3D_REG_PREDICATE, 0u)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_CONST, all_bits_register, 0u)))
                return -1;
            continue;
        }
        if (op == 0x6Du || op == 0x6Eu) continue;
        if (op == 0x59u) {
            if (d3d_emit(tokens, &out, D3D_OP_TEXKILL | (1u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_reg(D3D_REG_CONST, 223u) | 0x00E40000u))
                return -1;
            continue;
        }
        if (op == 0x5Fu) {
            if (pc + 1u != count) return -1;
            break;
        }
        if (op == 0x3Bu) {
            uint32_t predicate_reg = rd & 15u;
            if (!predicate_reg) continue;
            uint32_t predicate_temp = 11u + predicate_reg;
            uint32_t compare = modifier & 7u;
            if (compare >= 6u) {
                if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                    d3d_emit(tokens, &out,
                             d3d_dst(D3D_REG_TEMP, predicate_temp, 0u)) ||
                    d3d_emit(tokens, &out,
                             d3d_src(D3D_REG_CONST, zero_register, 0u)))
                    return -1;
                continue;
            }
            static const uint8_t d3d_compare[6] = {
                2u, 5u, 4u, 6u, 1u, 3u
            };
            if (vmsvga_umcs_reg(stage, shader_model3, rs, &st, &si, &sl) ||
                vmsvga_umcs_reg(stage, shader_model3, rt, &tt, &ti, &tl) ||
                d3d_emit(tokens, &out,
                         D3D_OP_SETP | (3u << 24) |
                         ((uint32_t)d3d_compare[compare] << 16)) ||
                d3d_emit(tokens, &out,
                         d3d_dst(D3D_REG_PREDICATE, 0u, 0u)) ||
                d3d_emit(tokens, &out,
                         d3d_src_mod(st, si, sl, modifier, 0u, 3u)) ||
                d3d_emit(tokens, &out,
                         d3d_src_mod(tt, ti, tl, modifier, 1u, 4u)) ||
                d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_dst(D3D_REG_TEMP, predicate_temp, 0u)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_CONST, zero_register, 0u)) ||
                d3d_emit(tokens, &out, D3D_OP_MOV | (3u << 24) |
                         (1u << 28)) ||
                d3d_emit(tokens, &out,
                         d3d_dst(D3D_REG_TEMP, predicate_temp, 0u)) ||
                d3d_emit(tokens, &out,
                         d3d_reg(D3D_REG_PREDICATE, 0u)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_CONST, one_register, 0u)))
                return -1;
            continue;
        }
        if (rd == 1023u) continue;
        if (op == 0x68u || op == 0x69u || op == 0x6Au) {
            uint32_t tex = (uint32_t)((ins >> 22) & 0xFFu);
            uint32_t coord = (uint32_t)((ins >> 30) & 0x3FFu);
            uint32_t coord_type, coord_index, coord_lane;
            if ((rd & 3u) ||
                vmsvga_umcs_reg(stage, shader_model3, rd, &dt, &di, &dl) ||
                dl || dt != D3D_REG_TEMP ||
                vmsvga_umcs_reg(stage, shader_model3, coord, &coord_type, &coord_index,
                                &coord_lane) ||
                vmsvga_umcs_reg(stage, shader_model3, coord + 1u, &tt, &ti, &tl) ||
                coord_type != tt || coord_index != ti)
                return -1;
            uint32_t swizzle = coord_lane | (tl << 2) |
                               (coord_lane << 4) | (tl << 6);
            if (d3d_emit(tokens, &out, D3D_OP_TEXLD | (3u << 24)) ||
                d3d_emit(tokens, &out, d3d_reg(D3D_REG_TEMP, di) |
                         (0xFu << 16)) ||
                d3d_emit(tokens, &out, d3d_reg(coord_type, coord_index) |
                         (swizzle << 16)) ||
                d3d_emit(tokens, &out, d3d_reg(D3D_REG_SAMPLER, tex)))
                return -1;
            continue;
        }
        if (op == 0x66u) {
            uint32_t slot = (uint32_t)((ins >> 22) & 0xFFu);
            uint32_t raw_offset = (uint32_t)(ins & 0x7FFFFu);
            int32_t offset = (raw_offset & 0x40000u) ?
                             (int32_t)(raw_offset | 0xFFF80000u) :
                             (int32_t)raw_offset;
            if (vmsvga_umcs_reg(stage, shader_model3, rd, &dt, &di, &dl)) return -1;
            if (dt == D3D_REG_INPUT || dt == D3D_REG_MISCTYPE)
                return -1;
            uint32_t const_index = slot * 8u + (uint32_t)offset / 16u;
            uint32_t lane = ((uint32_t)offset & 15u) / 4u;
            if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                d3d_emit(tokens, &out, d3d_dst(dt, di, dl)) ||
                d3d_emit(tokens, &out, d3d_src(D3D_REG_CONST, const_index,
                                               lane)))
                return -1;
            continue;
        }
        if (vmsvga_umcs_reg(stage, shader_model3, rd, &dt, &di, &dl)) return -1;
        if (dt == D3D_REG_INPUT || dt == D3D_REG_MISCTYPE)
            return -1;
        if (op == 0x02u) {
            uint32_t ci = constant_for_pc[pc];
            if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                d3d_emit(tokens, &out, d3d_dst_sat(dt, di, dl, 0u)) ||
                d3d_emit(tokens, &out, d3d_src(D3D_REG_CONST, ci, 0)))
                return -1;
            continue;
        }
        if (op == 0x3Cu || op == 0x1Fu) {
            uint32_t predicate_reg = ra & 15u;
            if (vmsvga_umcs_reg(stage, shader_model3, rd, &dt, &di, &dl) ||
                vmsvga_umcs_reg(stage, shader_model3, rs, &st, &si, &sl) ||
                vmsvga_umcs_reg(stage, shader_model3, rt, &tt, &ti, &tl) ||
                dt == D3D_REG_INPUT || dt == D3D_REG_MISCTYPE)
                return -1;
            if (!predicate_reg || !has_compare) {
                uint32_t selected_type = predicate_reg ? tt : st;
                uint32_t selected_index = predicate_reg ? ti : si;
                uint32_t selected_lane = predicate_reg ? tl : sl;
                if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                    d3d_emit(tokens, &out, d3d_dst(dt, di, dl)) ||
                    d3d_emit(tokens, &out,
                             d3d_src(selected_type, selected_index,
                                     selected_lane)))
                    return -1;
                continue;
            }
            uint32_t predicate_temp = 11u + predicate_reg;
            if (d3d_emit(tokens, &out, D3D_OP_SETP | (3u << 24) |
                         (1u << 16)) ||
                d3d_emit(tokens, &out,
                         d3d_dst(D3D_REG_PREDICATE, 0u, 0u)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_TEMP, predicate_temp, 0u)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_CONST, zero_register, 0u)) ||
                d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                d3d_emit(tokens, &out, d3d_dst(dt, di, dl)) ||
                d3d_emit(tokens, &out, d3d_src(tt, ti, tl)) ||
                d3d_emit(tokens, &out, D3D_OP_MOV | (3u << 24) |
                         (1u << 28)) ||
                d3d_emit(tokens, &out, d3d_dst(dt, di, dl)) ||
                d3d_emit(tokens, &out,
                         d3d_reg(D3D_REG_PREDICATE, 0u)) ||
                d3d_emit(tokens, &out, d3d_src(st, si, sl)))
                return -1;
            continue;
        }
        if (vmsvga_umcs_reg(stage, shader_model3, rs, &st, &si, &sl)) return -1;
        if (op == 0x01u) {
            if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_dst_sat(dt, di, dl, modifier)) ||
                d3d_emit(tokens, &out,
                         d3d_src_mod(st, si, sl, modifier, 0u, 3u)))
                return -1;
            continue;
        }
        if (op == 0x41u || op == 0x42u) {
            uint32_t t8 = d3d_dst(D3D_REG_TEMP, 8u, 0u);
            uint32_t t9 = d3d_dst(D3D_REG_TEMP, 9u, 0u);
            uint32_t t10 = d3d_dst(D3D_REG_TEMP, 10u, 0u);
            uint32_t t11 = d3d_dst(D3D_REG_TEMP, 11u, 0u);
            uint32_t r8 = d3d_src(D3D_REG_TEMP, 8u, 0u);
            uint32_t r9 = d3d_src(D3D_REG_TEMP, 9u, 0u);
            uint32_t r10 = d3d_src(D3D_REG_TEMP, 10u, 0u);
            uint32_t r11 = d3d_src(D3D_REG_TEMP, 11u, 0u);
            uint32_t k0 = 246u, k1 = 247u, k2 = 248u;
            if (d3d_ins(tokens, &out, D3D_OP_MOV, t10,
                        d3d_src_mod(st, si, sl, modifier, 0u, 3u), 0u, 0u, 1u) ||
                d3d_ins(tokens, &out, D3D_OP_MAD, t10, r10,
                        d3d_src(D3D_REG_CONST, k0, 0u),
                        d3d_src(D3D_REG_CONST, k0, 1u), 3u) ||
                (op == 0x42u &&
                 d3d_ins(tokens, &out, D3D_OP_ADD, t10, r10,
                         d3d_src(D3D_REG_CONST, k2, 2u), 0u, 2u)) ||
                d3d_ins(tokens, &out, D3D_OP_FRC, t10, r10, 0u, 0u, 1u) ||
                d3d_ins(tokens, &out, D3D_OP_MAD, t10, r10,
                        d3d_src(D3D_REG_CONST, k0, 2u),
                        d3d_src(D3D_REG_CONST, k0, 3u), 3u) ||
                d3d_ins(tokens, &out, D3D_OP_MUL, t9, r10, r10, 0u, 2u) ||
                d3d_ins(tokens, &out, D3D_OP_MAD, t8, r9,
                        d3d_src(D3D_REG_CONST, k2, 1u),
                        d3d_src(D3D_REG_CONST, k2, 0u), 3u) ||
                d3d_ins(tokens, &out, D3D_OP_MAD, t8, r8, r9,
                        d3d_src(D3D_REG_CONST, k1, 3u), 3u) ||
                d3d_ins(tokens, &out, D3D_OP_MAD, t8, r8, r9,
                        d3d_src(D3D_REG_CONST, k1, 2u), 3u) ||
                d3d_ins(tokens, &out, D3D_OP_MAD, t8, r8, r9,
                        d3d_src(D3D_REG_CONST, k1, 1u), 3u) ||
                d3d_ins(tokens, &out, D3D_OP_MAD, t8, r8, r9,
                        d3d_src(D3D_REG_CONST, k1, 0u), 3u) ||
                d3d_ins(tokens, &out, D3D_OP_MAD, t8, r8, r9,
                        d3d_src(D3D_REG_CONST, k2, 3u), 3u) ||
                d3d_ins(tokens, &out, D3D_OP_MUL, t11, r8, r10, 0u, 2u) ||
                d3d_ins(tokens, &out, D3D_OP_MOV,
                        d3d_dst_sat(dt, di, dl, modifier), r11, 0u, 0u, 1u))
                return -1;
            continue;
        }
        if (op == 0x37u) {
            uint32_t scratch_index = stage == GPU3D_STAGE_VERTEX ? 10u : 11u;
            if (d3d_emit(tokens, &out, D3D_OP_RSQ | (2u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_dst(D3D_REG_TEMP, scratch_index, 0u)) ||
                d3d_emit(tokens, &out,
                         d3d_src_mod(st, si, sl, modifier, 0u, 3u)) ||
                d3d_emit(tokens, &out, D3D_OP_RCP | (2u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_dst_sat(dt, di, dl, modifier)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_TEMP, scratch_index, 0u)))
                return -1;
            continue;
        }
        if (op == 0x34u) {
            uint32_t scratch_index = stage == GPU3D_STAGE_VERTEX ? 10u : 11u;
            if (vmsvga_umcs_reg(stage, shader_model3, rt, &tt, &ti, &tl) ||
                d3d_emit(tokens, &out, D3D_OP_RCP | (2u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_dst(D3D_REG_TEMP, scratch_index, 0u)) ||
                d3d_emit(tokens, &out,
                         d3d_src_mod(tt, ti, tl, modifier, 1u, 4u)) ||
                d3d_emit(tokens, &out, D3D_OP_MUL | (3u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_dst_sat(dt, di, dl, modifier)) ||
                d3d_emit(tokens, &out,
                         d3d_src_mod(st, si, sl, modifier, 0u, 3u)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_TEMP, scratch_index, 0u)))
                return -1;
            continue;
        }
        if (op == 0x3Au) {
            if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_dst_sat(dt, di, dl, modifier | (1u << 6))) ||
                d3d_emit(tokens, &out,
                         d3d_src_mod(st, si, sl, modifier, 0u, 3u)))
                return -1;
            continue;
        }
        if (op == 0x43u || op == 0x44u) {
            uint32_t scratch_index = stage == GPU3D_STAGE_VERTEX ? 10u : 11u;
            uint32_t scratch = d3d_reg(D3D_REG_TEMP, scratch_index);
            uint32_t d3d_op = op == 0x43u ? D3D_OP_LOG : D3D_OP_EXP;
            if (d3d_emit(tokens, &out, d3d_op | (2u << 24)) ||
                d3d_emit(tokens, &out, scratch | (7u << 16)) ||
                d3d_emit(tokens, &out,
                         d3d_src_mod(st, si, sl, modifier, 0u, 3u)) ||
                d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_dst_sat(dt, di, dl, modifier)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_TEMP, scratch_index, 0u)))
                return -1;
            continue;
        }
        if (op == 0x35u || op == 0x36u) {
            uint32_t d3d_op = op == 0x35u ? D3D_OP_RCP :
                              D3D_OP_RSQ;
            if (d3d_emit(tokens, &out, d3d_op | (2u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_dst_sat(dt, di, dl, modifier)) ||
                d3d_emit(tokens, &out,
                         d3d_src_mod(st, si, sl, modifier, 0u, 3u)))
                return -1;
            continue;
        }
        if (vmsvga_umcs_reg(stage, shader_model3, rt, &tt, &ti, &tl)) return -1;
        uint32_t d3d_op = op == 0x30u ? D3D_OP_ADD :
                          op == 0x31u ? D3D_OP_SUB :
                          op == 0x32u ? D3D_OP_MUL :
                          op == 0x33u ? D3D_OP_MAD :
                          op == 0x38u ? D3D_OP_MIN : D3D_OP_MAX;
        uint32_t operand_count = op == 0x33u ? 4u : 3u;
        if (d3d_emit(tokens, &out, d3d_op | (operand_count << 24)) ||
            d3d_emit(tokens, &out,
                     d3d_dst_sat(dt, di, dl, modifier)) ||
            d3d_emit(tokens, &out,
                     d3d_src_mod(st, si, sl, modifier, 0u, 3u)) ||
            d3d_emit(tokens, &out,
                     d3d_src_mod(tt, ti, tl, modifier, 1u, 4u)) ||
            (op == 0x33u &&
             (vmsvga_umcs_reg(stage, shader_model3, ra, &tt, &ti, &tl) ||
              d3d_emit(tokens, &out,
                       d3d_src_mod(tt, ti, tl, modifier, 2u, 5u)))))
            return -1;
    }
    if (stage == GPU3D_STAGE_FRAGMENT) {
        for (uint32_t target = 0u; target < GPU3D_MAX_RENDER_TARGETS;
             target++) {
            if (d3d_emit(tokens, &out, D3D_OP_MOV | (2u << 24)) ||
                d3d_emit(tokens, &out,
                         d3d_reg(D3D_REG_COLOROUT, target) | (0xFu << 16)) ||
                d3d_emit(tokens, &out,
                         d3d_src(D3D_REG_TEMP, 27u, 0u)))
                return -1;
        }
    }
    if (d3d_emit(tokens, &out, D3D_END)) return -1;
    *token_count = out;
    return 0;
}

static int vmsvga_shader_create(uint32_t stage, const uint8_t *module,
                                size_t size, uint64_t *out_priv)
{
    uint32_t *tokens, token_count = 0;
    vmsvga_shader_priv_t *priv;
    uint32_t shader_type, command_bytes;
    uint32_t *command;
    if (!module || !out_priv || !g_context_ready ||
        (stage != GPU3D_STAGE_VERTEX && stage != GPU3D_STAGE_FRAGMENT))
        return GPU3D_ERR_INVAL;
    tokens = (uint32_t *)g_api->kmalloc(VMSVGA_D3D_MAX_TOKENS * sizeof(uint32_t));
    if (!tokens) return GPU3D_ERR_NOMEM;
    if (vmsvga_umcs_translate(stage, module, size, tokens, &token_count) != 0) {
        g_api->kfree(tokens);
        return GPU3D_ERR_NOSYS;
    }
    shader_type = stage == GPU3D_STAGE_VERTEX ?
                  SVGA3D_SHADER_TYPE_VS : SVGA3D_SHADER_TYPE_PS;
    command_bytes = 12u + token_count * 4u;
    command = (uint32_t *)g_api->kmalloc(command_bytes + 8u);
    priv = (vmsvga_shader_priv_t *)g_api->kmalloc(sizeof(*priv));
    if (!command || !priv) {
        if (command) g_api->kfree(command);
        if (priv) g_api->kfree(priv);
        g_api->kfree(tokens);
        return GPU3D_ERR_NOMEM;
    }
    priv->shader_id = __sync_fetch_and_add(&g_next_shader_id, 1u);
    priv->stage = stage;
    command[0] = SVGA3D_CMD_SHADER_DEFINE;
    command[1] = command_bytes;
    command[2] = 1u;
    command[3] = priv->shader_id;
    command[4] = shader_type;
    memcpy(command + 5, tokens, token_count * sizeof(uint32_t));
    int rc = fifo_write(command, command_bytes + 8u);
    g_api->kfree(command);
    g_api->kfree(tokens);
    if (rc != 0) {
        g_api->kfree(priv);
        return GPU3D_ERR_IO;
    }
    *out_priv = (uint64_t)(uintptr_t)priv;
    return GPU3D_OK;
}

static void vmsvga_shader_destroy(uint64_t cookie)
{
    vmsvga_shader_priv_t *priv = (vmsvga_shader_priv_t *)(uintptr_t)cookie;
    uint32_t command[5];
    if (!priv) return;
    command[0] = SVGA3D_CMD_SHADER_DESTROY;
    command[1] = 12u;
    command[2] = 1u;
    command[3] = priv->shader_id;
    command[4] = priv->stage == GPU3D_STAGE_VERTEX ?
                 SVGA3D_SHADER_TYPE_VS : SVGA3D_SHADER_TYPE_PS;
    if (fifo_write(command, sizeof(command)) == 0 &&
        svga_wait_for_fifo() == 0)
        g_api->kfree(priv);
}

static int vmsvga_job_bo(const gpu3d_job_t *job, uint32_t index,
                         gpu3d_bo_t **out)
{
    if (index >= job->bo_count || !job->bos || !job->bos[index] ||
        !job->bos[index]->priv)
        return GPU3D_ERR_INVAL;
    *out = job->bos[index];
    return GPU3D_OK;
}

static int vmsvga_emit_words(const uint32_t *words, uint32_t count)
{
    return fifo_write(words, count * sizeof(uint32_t)) == 0 ?
           GPU3D_OK : GPU3D_ERR_IO;
}

static int vmsvga_set_render_states(const uint32_t *states, uint32_t pairs)
{
    uint32_t command[2u + 1u + 2u * 8u];
    if (!states || !pairs || pairs > 8u) return GPU3D_ERR_INVAL;
    command[0] = SVGA3D_CMD_SET_RENDER_STATE;
    command[1] = (1u + 2u * pairs) * 4u;
    command[2] = 1u;
    memcpy(&command[3], states, pairs * 2u * sizeof(uint32_t));
    return vmsvga_emit_words(command, 3u + pairs * 2u);
}

static int vmsvga_set_texture_states(const uint32_t *states, uint32_t count)
{
    uint32_t command[3u + 3u * 8u];
    if (!states || !count || count > 8u) return GPU3D_ERR_INVAL;
    command[0] = SVGA3D_CMD_SET_TEXTURE_STATE;
    command[1] = (1u + 3u * count) * 4u;
    command[2] = 1u;
    memcpy(&command[3], states, count * 3u * sizeof(uint32_t));
    return vmsvga_emit_words(command, 3u + count * 3u);
}

static int vmsvga_set_shader_const(uint32_t stage, uint32_t reg,
                                  const uint32_t value[4])
{
    uint32_t command[10] = {
        SVGA3D_CMD_SET_SHADER_CONST, 32u, 1u, reg,
        stage == GPU3D_STAGE_VERTEX ? SVGA3D_SHADER_TYPE_VS :
                                     SVGA3D_SHADER_TYPE_PS,
        0u, value[0], value[1], value[2], value[3],
    };
    return vmsvga_emit_words(command, 10u);
}

static int vmsvga_blend_factor(uint32_t factor, uint32_t *out)
{
    static const uint8_t map[GPU3D_BLEND_FACTOR_COUNT] = {
        1u, 2u, 5u, 6u, 7u, 8u, 3u, 4u, 9u, 10u
    };
    if (!out || factor >= GPU3D_BLEND_FACTOR_COUNT) return -1;
    *out = map[factor];
    return 0;
}

static int vmsvga_blend_op(uint32_t op, uint32_t *out)
{
    static const uint8_t map[GPU3D_BLEND_OP_COUNT] = { 1u, 2u, 3u, 4u, 5u };
    if (!out || op >= GPU3D_BLEND_OP_COUNT) return -1;
    *out = map[op];
    return 0;
}

static uint32_t vmsvga_unorm8(uint32_t bits)
{
    union { uint32_t u; float f; } value;
    value.u = bits;
    if (value.f != value.f) return 0u;
    if (value.f <= 0.0f) return 0;
    if (value.f >= 1.0f) return 255;
    return (uint32_t)(value.f * 255.0f + 0.5f);
}

static int vmsvga_float_rect_value(uint32_t bits, uint32_t limit,
                                   uint32_t allow_zero, uint32_t *out)
{
    union { uint32_t u; float f; } value;
    value.u = bits;
    if (!out || (bits & 0x7F800000u) == 0x7F800000u ||
        value.f < 0.0f || value.f > (float)limit ||
        (!allow_zero && value.f == 0.0f))
        return -1;
    *out = (uint32_t)value.f;
    return 0;
}

static int vmsvga_float_unit(uint32_t bits, float *out)
{
    union { uint32_t u; float f; } value;
    value.u = bits;
    if (!out || (bits & 0x7F800000u) == 0x7F800000u ||
        value.f < 0.0f || value.f > 1.0f)
        return -1;
    *out = value.f;
    return 0;
}

/* SVGA3D SURFACE_DMA: SVGA3dCmdSurfaceDMA (7 dwords), one or more 9-dword
 * SVGA3dCopyBox, then SVGA3dCmdSurfaceDMASuffix {suffixSize, maximumOffset,
 * flags}. vmwgfx and Mesa always append the suffix. A host that expects it
 * computes the box count as (size - 28 - 12) / 36, so without the suffix our
 * single box rounds down to ZERO boxes: the command is accepted, nothing is
 * copied, and the fence still signals. g_dma_suffix is auto-detected by the
 * boot probe (default on, matching vmwgfx). */
static uint32_t g_dma_suffix = 1u;

static int vmsvga_dma_emit(const gpu3d_bo_t *bo, uint32_t offset,
                           uint32_t pitch, uint32_t level, uint32_t transfer,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           uint32_t src_x, uint32_t src_y)
{
    const vmsvga_bo_priv_t *priv = (const vmsvga_bo_priv_t *)(uintptr_t)bo->priv;
    uint32_t command[21];
    uint32_t words = 18u;
    memset(command, 0, sizeof(command));
    command[0] = SVGA3D_CMD_SURFACE_DMA;
    command[2] = priv->gmr_id;
    command[3] = offset;
    command[4] = pitch;
    command[5] = priv->surface_id;
    command[6] = 0u;                    /* face */
    command[7] = level;
    command[8] = transfer;
    /* CopyBox: x, y, z, w, h, d, srcx, srcy, srcz */
    command[9]  = x;     command[10] = y;     command[11] = 0u;
    command[12] = w;     command[13] = h;     command[14] = 1u;
    command[15] = src_x; command[16] = src_y; command[17] = 0u;
    if (g_dma_suffix) {
        command[18] = 12u;                              /* suffixSize */
        command[19] = (uint32_t)bo->size_bytes;         /* maximumOffset */
        command[20] = 0u;                               /* flags */
        words = 21u;
    }
    command[1] = (words - 2u) * 4u;
    return vmsvga_emit_words(command, words) == GPU3D_OK ? GPU3D_OK
                                                         : GPU3D_ERR_IO;
}

static int vmsvga_surface_dma(gpu3d_bo_t *bo, uint32_t transfer)
{
    uint32_t width = bo->desc.width ? bo->desc.width :
                     (uint32_t)bo->size_bytes;
    uint32_t height = bo->desc.height ? bo->desc.height : 1u;
    uint32_t mip_levels = bo->desc.width && bo->desc.mip_levels ?
                          bo->desc.mip_levels : 1u;
    uint32_t pixel_bytes = bo->desc.width ?
                           vmsvga_format_bytes(bo->desc.format) : 1u;
    uint64_t level_offset = 0u;
    if (!width || !height || !pixel_bytes || !mip_levels || mip_levels > 13u)
        return GPU3D_ERR_INVAL;
    for (uint32_t level = 0u; level < mip_levels; level++) {
        uint32_t pitch = width * pixel_bytes;
        if (vmsvga_dma_emit(bo, (uint32_t)level_offset, pitch, level,
                            transfer, 0u, 0u, width, height, 0u, 0u) != GPU3D_OK)
            return GPU3D_ERR_IO;
        level_offset += (uint64_t)pitch * height;
        if (width > 1u) width >>= 1u;
        if (height > 1u) height >>= 1u;
    }
    return GPU3D_OK;
}

/* Job being executed (execute() calls are serialised by gpu_sched). Used to
 * look up the per-BO CPU-write report so only changed texels are uploaded. */
static const gpu3d_job_t *g_cur_job;

/* Upload one sub-rectangle of mip 0 (images: texels; linear: bytes x0..x1). */
static int vmsvga_surface_dma_rect(gpu3d_bo_t *bo, uint32_t x0, uint32_t y0,
                                   uint32_t x1, uint32_t y1)
{
    uint32_t width = bo->desc.width ? bo->desc.width : (uint32_t)bo->size_bytes;
    uint32_t height = bo->desc.height ? bo->desc.height : 1u;
    uint32_t pixel_bytes = bo->desc.width ? vmsvga_format_bytes(bo->desc.format) : 1u;
    if (!width || !pixel_bytes || x0 >= x1 || y0 >= y1 || x1 > width || y1 > height)
        return GPU3D_ERR_INVAL;
    return vmsvga_dma_emit(bo, 0u, width * pixel_bytes, 0u, 1u,
                           x0, y0, x1 - x0, y1 - y0, x0, y0);
}

static const gpu3d_dirty_t *vmsvga_job_dirty(const gpu3d_bo_t *bo)
{
    if (!g_cur_job || !g_cur_job->dirty) return NULL;
    for (uint32_t i = 0; i < g_cur_job->bo_count; i++)
        if (g_cur_job->bos[i] == bo) return &g_cur_job->dirty[i];
    return NULL;
}

static void vmsvga_upload_cache_record(gpu3d_bo_t *bo,
                                      gpu3d_bo_t **uploaded,
                                      uint32_t *uploaded_count,
                                      uint32_t uploaded_capacity)
{
    for (uint32_t index = 0; index < *uploaded_count; index++)
        if (uploaded[index] == bo) return;
    if (*uploaded_count < uploaded_capacity)
        uploaded[(*uploaded_count)++] = bo;
}

static int vmsvga_surface_dma_once(
    gpu3d_bo_t *bo, gpu3d_bo_t **uploaded, uint32_t *uploaded_count,
    uint32_t uploaded_capacity)
{
    vmsvga_bo_priv_t *priv = (vmsvga_bo_priv_t *)(uintptr_t)bo->priv;
    for (uint32_t index = 0; index < *uploaded_count; index++)
        if (uploaded[index] == bo) return GPU3D_OK;

    if (priv->device_dirty != 1u) {
        const gpu3d_dirty_t *d = vmsvga_job_dirty(bo);
        int rc;
        if (!d || !(d->flags & GPU3D_DIRTY_VALID))
            rc = vmsvga_surface_dma(bo, 1u);                 /* untracked: everything */
        else if (!(d->flags & GPU3D_DIRTY_ANY))
            rc = GPU3D_OK;                                   /* device copy is current */
        else if (bo->desc.width && bo->desc.mip_levels > 1u)
            rc = vmsvga_surface_dma(bo, 1u);
        else
            rc = vmsvga_surface_dma_rect(bo, d->x0, d->y0, d->x1, d->y1);
        if (rc != GPU3D_OK) return GPU3D_ERR_IO;
    }
    vmsvga_upload_cache_record(bo, uploaded, uploaded_count,
                               uploaded_capacity);
    return GPU3D_OK;
}

static uint32_t vmsvga_vertex_format(uint32_t format, uint32_t *bytes)
{
    switch (format) {
    case GPU3D_FMT_R32_FLOAT: *bytes = 4u; return 0u;
    case GPU3D_FMT_R32G32_FLOAT: *bytes = 8u; return 1u;
    case GPU3D_FMT_R32G32B32_FLOAT: *bytes = 12u; return 2u;
    case GPU3D_FMT_R32G32B32A32_FLOAT: *bytes = 16u; return 3u;
    case GPU3D_FMT_B8G8R8A8_UNORM:
        *bytes = 4u; return D3D_DECL_D3DCOLOR;
    case GPU3D_FMT_R8G8B8A8_UNORM:
        *bytes = 4u; return D3D_DECL_UBYTE4N;
    default: *bytes = 0u; return 0xFFFFFFFFu;
    }
}

#ifndef VMSVGA_RT_UPLOAD_PROBE
#define VMSVGA_RT_UPLOAD_PROBE 0
#endif

static int vmsvga_gpu_execute_inner(const gpu3d_job_t *job)
{
    gpu3d_bo_t *render_targets[GPU3D_MAX_RENDER_TARGETS] = { 0 };
    gpu3d_bo_t *render_target = NULL, *depth = NULL;
    gpu3d_bo_t *uploaded_bos[GPU3D_MAX_VERTEX_SLOTS +
                              GPU3D_MAX_TEXTURE_SLOTS + 1u];
    uint32_t render_target_count = 0;
    uint32_t uploaded_count = 0;
    gpu3d_bo_t *vertices[GPU3D_MAX_VERTEX_SLOTS] = { 0 };
    gpu3d_bo_t *index_buffer = NULL;
    gpu3d_vertex_attr_t attrs[GPU3D_MAX_VERTEX_ATTRS];
    uint32_t vertex_offsets[GPU3D_MAX_VERTEX_SLOTS] = { 0 };
    uint32_t vertex_strides[GPU3D_MAX_VERTEX_SLOTS] = { 0 };
    uint32_t attr_count = 0;
    uint32_t index_offset = 0, index_width = 0;
    uint32_t i = 0, have_viewport = 0;
    int rc = GPU3D_OK;
    if (!job || !job->stream || !g_context_ready ||
        job->dword_count > 65536u)
        return GPU3D_ERR_INVAL;

    {
        uint32_t states[] = {
            1u, 0u, 2u, 1u, 36u, 2u, 5u, 0u,
            32u, 2u, 33u, 1u, 34u, 1u, 35u, 1u,
            43u, 2u, 47u, 15u, 55u, 0u,
            93u, 0u, 94u, 2u, 95u, 1u, 96u, 1u,
        };
        uint32_t bindings[GPU3D_MAX_TEXTURE_SLOTS * 3u];
        uint32_t unbind_targets[7] = {
            SVGA3D_CMD_SET_RENDER_TARGET, 20u, 1u, SVGA3D_RT_DEPTH,
            0xFFFFFFFFu, 0u, 0u
        };
        uint32_t unbind_shader[5] = {
            SVGA3D_CMD_SET_SHADER, 12u, 1u, SVGA3D_SHADER_TYPE_VS, 0xFFFFFFFFu
        };
        if (vmsvga_set_render_states(states, 8u) != GPU3D_OK ||
            vmsvga_set_render_states(states + 16u, 3u) != GPU3D_OK ||
            vmsvga_set_render_states(states + 22u, 4u) != GPU3D_OK ||
            vmsvga_emit_words(unbind_targets, 7u) != GPU3D_OK)
            return GPU3D_ERR_IO;
        for (uint32_t target = 0; target < GPU3D_MAX_RENDER_TARGETS; target++) {
            unbind_targets[3] = SVGA3D_RT_COLOR0 + target;
            if (vmsvga_emit_words(unbind_targets, 7u) != GPU3D_OK)
                return GPU3D_ERR_IO;
        }
        if (vmsvga_emit_words(unbind_shader, 5u) != GPU3D_OK)
            return GPU3D_ERR_IO;
        unbind_shader[3] = SVGA3D_SHADER_TYPE_PS;
        if (vmsvga_emit_words(unbind_shader, 5u) != GPU3D_OK)
            return GPU3D_ERR_IO;
        uint32_t zero_constant[4] = { 0u, 0u, 0u, 0u };
        for (uint32_t stage = GPU3D_STAGE_VERTEX;
             stage <= GPU3D_STAGE_FRAGMENT; stage++) {
            for (uint32_t reg = 0;
                 reg < GPU3D_MAX_CONST_SLOTS * 8u; reg++) {
                if (vmsvga_set_shader_const(stage, reg, zero_constant) !=
                    GPU3D_OK)
                    return GPU3D_ERR_IO;
            }
        }
        for (uint32_t slot = 0; slot < GPU3D_MAX_TEXTURE_SLOTS; slot++) {
            bindings[slot * 3u] = slot;
            bindings[slot * 3u + 1u] = 1u;
            bindings[slot * 3u + 2u] = 0xFFFFFFFFu;
        }
        if (vmsvga_set_texture_states(bindings, GPU3D_MAX_TEXTURE_SLOTS) != GPU3D_OK)
            return GPU3D_ERR_IO;
        for (uint32_t slot = 0; slot < GPU3D_MAX_TEXTURE_SLOTS; slot++) {
            uint32_t sampler[15] = {
                slot, 12u, 1u, slot, 11u, 1u,
                slot, 8u, 1u, slot, 9u, 1u, slot, 10u, 0u,
            };
            if (vmsvga_set_texture_states(sampler, 5u) != GPU3D_OK)
                return GPU3D_ERR_IO;
        }
        uint32_t zrange[5] = { SVGA3D_CMD_SET_ZRANGE, 12u, 1u,
                               0u, 0x3F800000u };
        if (vmsvga_emit_words(zrange, 5u) != GPU3D_OK)
            return GPU3D_ERR_IO;
    }

    while (i < job->dword_count && rc == GPU3D_OK) {
        uint32_t header = job->stream[i];
        uint32_t op = GPU3D_CMD_OP(header), len = GPU3D_CMD_LEN(header);
        const uint32_t *p = &job->stream[i + 1u];
        uint32_t command[5u + GPU3D_MAX_VERTEX_ATTRS * 9u + 7u] = { 0 };
        if (!len || len > job->dword_count - i) return GPU3D_ERR_INVAL;
        switch (op) {
        case GPU3D_OP_NOP:
            break;
        case GPU3D_OP_SET_RENDER_TARGETS: {
            if (len != 7u || p[0] == 0u ||
                p[0] > GPU3D_MAX_RENDER_TARGETS)
                return GPU3D_ERR_INVAL;
            memset(render_targets, 0, sizeof(render_targets));
            render_target_count = p[0];
            render_target = NULL;
            for (uint32_t target = 0; target < render_target_count; target++) {
                if (p[1u + target] == GPU3D_NO_BO ||
                    vmsvga_job_bo(job, p[1u + target],
                                  &render_targets[target]) != GPU3D_OK)
                    return GPU3D_ERR_INVAL;
            }
            render_target = render_targets[0];
#if VMSVGA_RT_UPLOAD_PROBE
            /* DIAGNOSTIC: push the CPU copy of small CPU-mapped targets to the
             * host first. If a later readback returns this data, the readback
             * path works and the CLEAR/draw never reached the surface. If it
             * returns zeros, the readback itself is broken. */
            for (uint32_t target = 0; target < render_target_count; target++) {
                gpu3d_bo_t *t = render_targets[target];
                if (t && (t->desc.usage & GPU3D_BO_CPU_MAP) &&
                    t->size_bytes <= 4096u &&
                    ((vmsvga_bo_priv_t *)(uintptr_t)t->priv)->device_dirty != 1u)
                    (void)vmsvga_surface_dma(t, 1u);
            }
#endif
            if (!render_target->desc.width || !render_target->desc.height ||
                !(render_target->desc.usage & GPU3D_BO_RENDER_TARGET) ||
                render_target->desc.format == GPU3D_FMT_D32_FLOAT ||
                render_target->desc.format == GPU3D_FMT_D24_UNORM_S8_UINT)
                return GPU3D_ERR_INVAL;
            for (uint32_t target = 1; target < render_target_count; target++) {
                gpu3d_bo_t *color = render_targets[target];
                if (color->desc.width != render_target->desc.width ||
                    color->desc.height != render_target->desc.height ||
                    !(color->desc.usage & GPU3D_BO_RENDER_TARGET) ||
                    color->desc.format == GPU3D_FMT_D32_FLOAT ||
                    color->desc.format == GPU3D_FMT_D24_UNORM_S8_UINT)
                    return GPU3D_ERR_INVAL;
            }
            depth = NULL;
            if (p[5] != GPU3D_NO_BO &&
                vmsvga_job_bo(job, p[5], &depth) != GPU3D_OK)
                return GPU3D_ERR_INVAL;
            if (depth && (depth->desc.width != render_target->desc.width ||
                          depth->desc.height != render_target->desc.height ||
                          !(depth->desc.usage & GPU3D_BO_DEPTH_STENCIL) ||
                          (depth->desc.format != GPU3D_FMT_D32_FLOAT &&
                           depth->desc.format !=
                               GPU3D_FMT_D24_UNORM_S8_UINT)))
                return GPU3D_ERR_INVAL;
            if (!have_viewport) {
                uint32_t default_viewport[7] = {
                    SVGA3D_CMD_SET_VIEWPORT, 20u, 1u, 0u, 0u,
                    render_target->desc.width, render_target->desc.height
                };
                rc = vmsvga_emit_words(default_viewport, 7u);
                if (rc != GPU3D_OK) break;
                have_viewport = 1u;
            }
            for (uint32_t target = 0; target < GPU3D_MAX_RENDER_TARGETS + 1u;
                 target++) {
                command[0] = SVGA3D_CMD_SET_RENDER_TARGET;
                command[1] = 20u;
                command[2] = 1u;
                command[3] = target == GPU3D_MAX_RENDER_TARGETS ?
                    SVGA3D_RT_DEPTH : SVGA3D_RT_COLOR0 + target;
                gpu3d_bo_t *bound = target == GPU3D_MAX_RENDER_TARGETS ? depth :
                    (target < render_target_count ? render_targets[target] : NULL);
                command[4] = bound ?
                    ((vmsvga_bo_priv_t *)(uintptr_t)bound->priv)->surface_id :
                    0xFFFFFFFFu;
                command[5] = command[6] = 0u;
                rc = vmsvga_emit_words(command, 7u);
                if (rc != GPU3D_OK) break;
            }
            break;
        }
        case GPU3D_OP_SET_VIEWPORT:
            if (len != 7u) return GPU3D_ERR_INVAL;
            if (vmsvga_float_rect_value(p[0], 4096u, 1u, &command[3]) ||
                vmsvga_float_rect_value(p[1], 4096u, 1u, &command[4]) ||
                vmsvga_float_rect_value(p[2], 4096u, 0u, &command[5]) ||
                vmsvga_float_rect_value(p[3], 4096u, 0u, &command[6]))
                return GPU3D_ERR_INVAL;
            if (command[3] > 4096u - command[5] ||
                command[4] > 4096u - command[6])
                return GPU3D_ERR_INVAL;
            float z_min, z_max;
            if (vmsvga_float_unit(p[4], &z_min) ||
                vmsvga_float_unit(p[5], &z_max) || z_min > z_max)
                return GPU3D_ERR_INVAL;
            command[0] = SVGA3D_CMD_SET_VIEWPORT;
            command[1] = 20u; command[2] = 1u;
            rc = vmsvga_emit_words(command, 7u);
            if (rc == GPU3D_OK) {
                uint32_t zrange[5] = { SVGA3D_CMD_SET_ZRANGE, 12u, 1u,
                                       p[4], p[5] };
                rc = vmsvga_emit_words(zrange, 5u);
            }
            if (rc == GPU3D_OK) have_viewport = 1u;
            break;
        case GPU3D_OP_SET_VERTEX_LAYOUT:
            if (len < 2u || p[0] > GPU3D_MAX_VERTEX_ATTRS || len != 2u + 4u * p[0])
                return GPU3D_ERR_INVAL;
            attr_count = p[0];
            memcpy(attrs, &p[1], attr_count * sizeof(attrs[0]));
            for (uint32_t a = 0; a < attr_count; a++) {
                uint32_t attr_bytes;
                if (vmsvga_vertex_format(attrs[a].format, &attr_bytes) ==
                        0xFFFFFFFFu || attrs[a].location > 7u ||
                    attrs[a].slot >= GPU3D_MAX_VERTEX_SLOTS)
                    return GPU3D_ERR_NOSYS;
                for (uint32_t previous = 0; previous < a; previous++)
                    if (attrs[previous].location == attrs[a].location)
                        return GPU3D_ERR_INVAL;
            }
            break;
        case GPU3D_OP_SET_VERTEX_BUFFER:
            if (len != 5u || p[0] >= GPU3D_MAX_VERTEX_SLOTS ||
                vmsvga_job_bo(job, p[1], &vertices[p[0]]) != GPU3D_OK)
                return GPU3D_ERR_INVAL;
            if (!(vertices[p[0]]->desc.usage & GPU3D_BO_VERTEX))
                return GPU3D_ERR_INVAL;
            vertex_offsets[p[0]] = p[2];
            vertex_strides[p[0]] = p[3];
            break;
        case GPU3D_OP_SET_INDEX_BUFFER:
            if (len != 4u || (p[2] != 16u && p[2] != 32u) ||
                vmsvga_job_bo(job, p[0], &index_buffer) != GPU3D_OK)
                return GPU3D_ERR_INVAL;
            if (!(index_buffer->desc.usage & GPU3D_BO_INDEX))
                return GPU3D_ERR_INVAL;
            index_offset = p[1];
            index_width = p[2] / 8u;
            break;
        case GPU3D_OP_SET_DEPTH_STENCIL: {
            if (len != 5u) return GPU3D_ERR_INVAL;
            if (p[3]) return GPU3D_ERR_NOSYS;
            if (p[0] > 1u || p[1] > 1u || p[2] >= GPU3D_CMP_COUNT)
                return GPU3D_ERR_INVAL;
            uint32_t state[6] = { 1u, p[0], 2u, p[1], 36u, p[2] + 1u };
            rc = vmsvga_set_render_states(state, 3u);
            break;
        }
        case GPU3D_OP_SET_BLEND: {
            if (len != 9u || p[0] > 1u || p[7] > 15u)
                return GPU3D_ERR_INVAL;
            uint32_t src_color, dst_color, color_equation;
            uint32_t src_alpha, dst_alpha, alpha_equation;
            if (vmsvga_blend_factor(p[1], &src_color) ||
                vmsvga_blend_factor(p[2], &dst_color) ||
                vmsvga_blend_op(p[3], &color_equation) ||
                vmsvga_blend_factor(p[4], &src_alpha) ||
                vmsvga_blend_factor(p[5], &dst_alpha) ||
                vmsvga_blend_op(p[6], &alpha_equation))
                return GPU3D_ERR_NOSYS;
            uint32_t state[18] = {
                5u, p[0] ? 1u : 0u,
                32u, src_color,
                33u, dst_color,
                34u, color_equation,
                47u, p[7],
                93u, (p[1] != p[4] || p[2] != p[5] || p[3] != p[6]),
                94u, src_alpha,
                95u, dst_alpha,
                96u, alpha_equation,
            };
            rc = vmsvga_set_render_states(state, 8u);
            if (rc == GPU3D_OK)
                rc = vmsvga_set_render_states(state + 16u, 1u);
            break;
        }
        case GPU3D_OP_SET_RASTER: {
            if (len != 5u || p[0] >= GPU3D_CULL_COUNT ||
                p[1] > 1u || p[2] > 1u || p[3] != 0u)
                return GPU3D_ERR_INVAL;
            uint32_t cull = p[0] == GPU3D_CULL_NONE ? 1u :
                            p[0] == GPU3D_CULL_FRONT ? 2u : 3u;
            uint32_t winding = p[1] ? 2u : 1u;
            uint32_t state[6] = { 35u, cull, 43u, winding,
                                  55u, p[2] ? 1u : 0u };
            rc = vmsvga_set_render_states(state, 3u);
            break;
        }
        case GPU3D_OP_SET_SCISSOR:
            if (len != 5u || p[0] > 4096u || p[1] > 4096u ||
                p[2] > 4096u - p[0] || p[3] > 4096u - p[1])
                return GPU3D_ERR_INVAL;
            command[0] = SVGA3D_CMD_SET_SCISSOR;
            command[1] = 20u; command[2] = 1u;
            memcpy(&command[3], p, 4u * sizeof(uint32_t));
            rc = vmsvga_emit_words(command, 7u);
            break;
        case GPU3D_OP_SET_SAMPLER: {
            if (len != 6u || p[0] >= GPU3D_MAX_TEXTURE_SLOTS ||
                p[1] >= GPU3D_FILTER_COUNT || p[2] >= GPU3D_FILTER_COUNT ||
                p[3] >= GPU3D_WRAP_COUNT || p[4] >= GPU3D_WRAP_COUNT)
                return GPU3D_ERR_INVAL;
            uint32_t min_filter = p[1] == GPU3D_FILTER_LINEAR ? 2u : 1u;
            uint32_t mag_filter = p[2] == GPU3D_FILTER_LINEAR ? 2u : 1u;
            uint32_t wrap_u = p[3] == GPU3D_WRAP_CLAMP ? 3u :
                              p[3] == GPU3D_WRAP_MIRROR ? 2u : 1u;
            uint32_t wrap_v = p[4] == GPU3D_WRAP_CLAMP ? 3u :
                              p[4] == GPU3D_WRAP_MIRROR ? 2u : 1u;
            uint32_t states[15] = {
                p[0], 12u, min_filter, p[0], 11u, mag_filter,
                p[0], 8u, wrap_u, p[0], 9u, wrap_v, p[0], 10u, 0u,
            };
            rc = vmsvga_set_texture_states(states, 5u);
            break;
        }
        case GPU3D_OP_SET_TEXTURE: {
            gpu3d_bo_t *texture = NULL;
            if (len != 4u || p[0] != GPU3D_STAGE_FRAGMENT ||
                p[1] >= GPU3D_MAX_TEXTURE_SLOTS)
                return GPU3D_ERR_NOSYS;
            uint32_t sid = 0xFFFFFFFFu;
            if (p[2] != GPU3D_NO_BO) {
                if (vmsvga_job_bo(job, p[2], &texture) != GPU3D_OK ||
                    !texture->desc.width || !texture->desc.height ||
                    !(texture->desc.usage & GPU3D_BO_SAMPLED) ||
                    !vmsvga_surface_format(texture->desc.format))
                    return GPU3D_ERR_INVAL;
                vmsvga_bo_priv_t *priv =
                    (vmsvga_bo_priv_t *)(uintptr_t)texture->priv;
                if (vmsvga_surface_dma_once(
                        texture, uploaded_bos, &uploaded_count,
                        sizeof(uploaded_bos) / sizeof(uploaded_bos[0])) !=
                    GPU3D_OK)
                    return GPU3D_ERR_IO;
                sid = priv->surface_id;
            }
            uint32_t state[3] = { p[1], 1u, sid };
            rc = vmsvga_set_texture_states(state, 1u);
            break;
        }
        case GPU3D_OP_SET_CONSTANT_BUFFER: {
            gpu3d_bo_t *constant_bo = NULL;
            if (len != 6u ||
                (p[0] != GPU3D_STAGE_VERTEX &&
                 p[0] != GPU3D_STAGE_FRAGMENT) ||
                p[1] >= GPU3D_MAX_CONST_SLOTS)
                return GPU3D_ERR_INVAL;
            if (p[2] != GPU3D_NO_BO &&
                vmsvga_job_bo(job, p[2], &constant_bo) != GPU3D_OK)
                return GPU3D_ERR_INVAL;
            if (constant_bo &&
                ((uint64_t)p[3] + p[4] > constant_bo->size_bytes ||
                 constant_bo->desc.width || !constant_bo->kva ||
                 !(constant_bo->desc.usage & GPU3D_BO_CONSTANT)))
                return GPU3D_ERR_INVAL;
            for (uint32_t vector = 0; vector < 8u; vector++) {
                uint32_t values[4] = { 0, 0, 0, 0 };
                uint64_t relative = (uint64_t)vector * 16u;
                if (constant_bo && relative < p[4]) {
                    uint32_t bytes = p[4] - (uint32_t)relative;
                    if (bytes > sizeof(values)) bytes = sizeof(values);
                    memcpy(values, (const uint8_t *)constant_bo->kva + p[3] +
                           relative, bytes);
                }
                rc = vmsvga_set_shader_const(p[0], p[1] * 8u + vector,
                                             values);
                if (rc != GPU3D_OK) break;
            }
            break;
        }
        case GPU3D_OP_BIND_SHADER: {
            if (len != 3u ||
                (p[0] != GPU3D_STAGE_VERTEX &&
                 p[0] != GPU3D_STAGE_FRAGMENT))
                return GPU3D_ERR_INVAL;
            uint32_t type = p[0] == GPU3D_STAGE_VERTEX ?
                            SVGA3D_SHADER_TYPE_VS : SVGA3D_SHADER_TYPE_PS;
            uint32_t sid = 0xFFFFFFFFu;
            if (p[1] != GPU3D_NO_BO) {
                if (p[1] >= job->shader_count || !job->shaders)
                    return GPU3D_ERR_INVAL;
                vmsvga_shader_priv_t *shader = (vmsvga_shader_priv_t *)
                    (uintptr_t)job->shaders[p[1]];
                if (!shader || shader->stage != p[0]) return GPU3D_ERR_INVAL;
                sid = shader->shader_id;
            }
            uint32_t bind[5] = { SVGA3D_CMD_SET_SHADER, 12u, 1u, type, sid };
            rc = vmsvga_emit_words(bind, 5u);
            break;
        }
        case GPU3D_OP_CLEAR: {
            if (len != 8u) return GPU3D_ERR_INVAL;
            float clear_depth;
            if (p[0] & ~(GPU3D_CLEAR_COLOR | GPU3D_CLEAR_DEPTH |
                         GPU3D_CLEAR_STENCIL))
                return GPU3D_ERR_NOSYS;
            if ((p[0] & (GPU3D_CLEAR_DEPTH | GPU3D_CLEAR_STENCIL)) && !depth)
                return GPU3D_ERR_INVAL;
            if ((p[0] & GPU3D_CLEAR_STENCIL) &&
                depth->desc.format != GPU3D_FMT_D24_UNORM_S8_UINT)
                return GPU3D_ERR_NOSYS;
            if ((p[0] & GPU3D_CLEAR_DEPTH) &&
                vmsvga_float_unit(p[5], &clear_depth))
                return GPU3D_ERR_INVAL;
            if ((p[0] & GPU3D_CLEAR_STENCIL) && p[6] > 255u)
                return GPU3D_ERR_INVAL;
            uint32_t rgba = vmsvga_unorm8(p[1]) << 16 |
                            vmsvga_unorm8(p[2]) << 8 |
                            vmsvga_unorm8(p[3]) |
                            vmsvga_unorm8(p[4]) << 24;
            uint32_t flags = ((p[0] & GPU3D_CLEAR_COLOR) ? 1u : 0u) |
                             ((p[0] & GPU3D_CLEAR_DEPTH) ? 2u : 0u) |
                             ((p[0] & GPU3D_CLEAR_STENCIL) ? 4u : 0u);
            if (!render_target) return GPU3D_ERR_INVAL;
            /* The fixed fields are followed by the rectangles to clear
             * (x, y, w, h). With none, the host clears nothing. */
            uint32_t clear[11] = { SVGA3D_CMD_CLEAR, 36u, 1u, flags,
                                   rgba, p[5], p[6], 0u, 0u,
                                   render_target->desc.width,
                                   render_target->desc.height };
            rc = vmsvga_emit_words(clear, 11u);
            if (rc == GPU3D_OK && (p[0] & GPU3D_CLEAR_COLOR))
                for (uint32_t target = 0; target < render_target_count; target++)
                    ((vmsvga_bo_priv_t *)(uintptr_t)
                     render_targets[target]->priv)->device_dirty = 1u;
            if (rc == GPU3D_OK &&
                (p[0] & (GPU3D_CLEAR_DEPTH | GPU3D_CLEAR_STENCIL)) && depth)
                ((vmsvga_bo_priv_t *)(uintptr_t)
                 depth->priv)->device_dirty = 1u;
            break;
        }
        case GPU3D_OP_DRAW: {
            uint32_t prim_type, prim_count;
            if (len != 4u || !render_target || !attr_count)
                return GPU3D_ERR_NOSYS;
            switch (p[0]) {
            case GPU3D_TOPO_TRIANGLE_LIST:
                if (p[1] % 3u) return GPU3D_ERR_INVAL;
                prim_type = 1u; prim_count = p[1] / 3u; break;
            case GPU3D_TOPO_TRIANGLE_STRIP:
                if (p[1] < 3u) return GPU3D_ERR_INVAL;
                prim_type = 5u; prim_count = p[1] - 2u; break;
            case GPU3D_TOPO_LINE_LIST:
                if (p[1] % 2u) return GPU3D_ERR_INVAL;
                prim_type = 3u; prim_count = p[1] / 2u; break;
            case GPU3D_TOPO_POINT_LIST:
                prim_type = 2u; prim_count = p[1]; break;
            default: return GPU3D_ERR_NOSYS;
            }
            if (!p[1] || p[2] > UINT32_MAX - p[1] + 1u)
                return GPU3D_ERR_INVAL;
            uint64_t last_vertex = (uint64_t)p[2] + p[1] - 1u;
            for (uint32_t a = 0; a < attr_count; a++) {
                gpu3d_bo_t *vertex = vertices[attrs[a].slot];
                uint32_t stride = vertex_strides[attrs[a].slot];
                uint32_t attr_bytes;
                if (!vertex || !stride ||
                    vmsvga_vertex_format(attrs[a].format, &attr_bytes) ==
                        0xFFFFFFFFu ||
                    (uint64_t)attrs[a].offset + attr_bytes > stride)
                    return GPU3D_ERR_INVAL;
                uint64_t end = (uint64_t)vertex_offsets[attrs[a].slot] +
                               attrs[a].offset + last_vertex * stride + attr_bytes;
                if (end > vertex->size_bytes) return GPU3D_ERR_INVAL;
            }
            uint32_t body_words = 3u + attr_count * 9u + 7u;
            command[0] = SVGA3D_CMD_DRAW_PRIMITIVES;
            command[1] = body_words * 4u;
            command[2] = 1u; command[3] = attr_count; command[4] = 1u;
            uint32_t d = 5u;
            for (uint32_t a = 0; a < attr_count; a++) {
                gpu3d_bo_t *vertex = vertices[attrs[a].slot];
                uint32_t attr_bytes;
                uint32_t decl_type = vmsvga_vertex_format(attrs[a].format,
                                                         &attr_bytes);
                rc = vmsvga_surface_dma_once(
                    vertex, uploaded_bos, &uploaded_count,
                    sizeof(uploaded_bos) / sizeof(uploaded_bos[0]));
                if (rc != GPU3D_OK) break;
                command[d++] = decl_type;
                command[d++] = 0u;
                command[d++] = attrs[a].location == 0u ? 0u :
                               attrs[a].location == 1u ? 10u : 5u;
                command[d++] = attrs[a].location < 2u ? 0u :
                               attrs[a].location - 2u;
                command[d++] = ((vmsvga_bo_priv_t *)(uintptr_t)
                                vertex->priv)->surface_id;
                command[d++] = vertex_offsets[attrs[a].slot] + attrs[a].offset;
                command[d++] = vertex_strides[attrs[a].slot];
                command[d++] = 0u;
                command[d++] = p[1] - 1u;
            }
            if (rc != GPU3D_OK) break;
            command[d++] = prim_type;
            command[d++] = prim_count;
            command[d++] = 0xFFFFFFFFu;
            command[d++] = 0u; command[d++] = 0u;
            command[d++] = 0u;
            command[d++] = p[2];
            rc = vmsvga_emit_words(command, d);
            if (rc == GPU3D_OK)
                for (uint32_t target = 0; target < render_target_count; target++)
                    ((vmsvga_bo_priv_t *)(uintptr_t)
                     render_targets[target]->priv)->device_dirty = 1u;
            if (rc == GPU3D_OK && depth)
                ((vmsvga_bo_priv_t *)(uintptr_t)
                 depth->priv)->device_dirty = 1u;
            break;
        }
        case GPU3D_OP_DRAW_INDEXED: {
            uint32_t prim_type, prim_count;
            if (len != 5u || !render_target || !index_buffer ||
                !index_width || !attr_count)
                return GPU3D_ERR_NOSYS;
            switch (p[0]) {
            case GPU3D_TOPO_TRIANGLE_LIST:
                if (p[1] % 3u) return GPU3D_ERR_INVAL;
                prim_type = 1u; prim_count = p[1] / 3u; break;
            case GPU3D_TOPO_TRIANGLE_STRIP:
                if (p[1] < 3u) return GPU3D_ERR_INVAL;
                prim_type = 5u; prim_count = p[1] - 2u; break;
            case GPU3D_TOPO_LINE_LIST:
                if (p[1] % 2u) return GPU3D_ERR_INVAL;
                prim_type = 3u; prim_count = p[1] / 2u; break;
            case GPU3D_TOPO_POINT_LIST:
                prim_type = 2u; prim_count = p[1]; break;
            default: return GPU3D_ERR_NOSYS;
            }
            if (!p[1] ||
                !(index_buffer->desc.usage & GPU3D_BO_INDEX) ||
                !index_buffer->kva ||
                (uint64_t)index_offset + ((uint64_t)p[2] + p[1]) * index_width >
                    index_buffer->size_bytes)
                return GPU3D_ERR_INVAL;
            for (uint32_t a = 0; a < attr_count; a++) {
                gpu3d_bo_t *vertex = vertices[attrs[a].slot];
                uint32_t stride = vertex_strides[attrs[a].slot];
                uint32_t attr_bytes;
                if (!vertex || !stride ||
                    !(vertex->desc.usage & GPU3D_BO_VERTEX) ||
                    vmsvga_vertex_format(attrs[a].format, &attr_bytes) ==
                        0xFFFFFFFFu ||
                    (uint64_t)attrs[a].offset + attr_bytes > stride)
                    return GPU3D_ERR_INVAL;
            }
            uint32_t first_vertex = UINT32_MAX, last_vertex = 0u;
            for (uint32_t n = 0; n < p[1]; n++) {
                uint64_t index_at = (uint64_t)index_offset +
                                    ((uint64_t)p[2] + n) * index_width;
                uint32_t raw_index = 0u;
                memcpy(&raw_index, (const uint8_t *)index_buffer->kva +
                       index_at, index_width);
                int64_t effective = (int64_t)raw_index + (int32_t)p[3];
                if (effective < 0 || effective > UINT32_MAX)
                    return GPU3D_ERR_INVAL;
                uint32_t vertex_index = (uint32_t)effective;
                if (vertex_index < first_vertex) first_vertex = vertex_index;
                if (vertex_index > last_vertex) last_vertex = vertex_index;
                for (uint32_t a = 0; a < attr_count; a++) {
                    gpu3d_bo_t *vertex = vertices[attrs[a].slot];
                    uint32_t stride = vertex_strides[attrs[a].slot];
                    uint32_t attr_bytes;
                    (void)vmsvga_vertex_format(attrs[a].format, &attr_bytes);
                    uint64_t end = (uint64_t)vertex_offsets[attrs[a].slot] +
                                   attrs[a].offset +
                                   (uint64_t)vertex_index * stride + attr_bytes;
                    if (end > vertex->size_bytes) return GPU3D_ERR_INVAL;
                }
            }
            uint32_t body_words = 3u + attr_count * 9u + 7u;
            command[0] = SVGA3D_CMD_DRAW_PRIMITIVES;
            command[1] = body_words * 4u;
            command[2] = 1u; command[3] = attr_count; command[4] = 1u;
            uint32_t d = 5u;
            uint32_t isid = ((vmsvga_bo_priv_t *)(uintptr_t)index_buffer->priv)->surface_id;
            for (uint32_t a = 0; a < attr_count && rc == GPU3D_OK; a++)
                rc = vmsvga_surface_dma_once(
                    vertices[attrs[a].slot], uploaded_bos, &uploaded_count,
                    sizeof(uploaded_bos) / sizeof(uploaded_bos[0]));
            if (rc == GPU3D_OK)
                rc = vmsvga_surface_dma_once(
                    index_buffer, uploaded_bos, &uploaded_count,
                    sizeof(uploaded_bos) / sizeof(uploaded_bos[0]));
            if (rc != GPU3D_OK) break;
            for (uint32_t a = 0; a < attr_count; a++) {
                gpu3d_bo_t *vertex = vertices[attrs[a].slot];
                uint32_t attr_bytes;
                uint32_t decl_type = vmsvga_vertex_format(attrs[a].format,
                                                         &attr_bytes);
                command[d++] = decl_type;
                command[d++] = 0u;
                command[d++] = attrs[a].location == 0u ? 0u :
                               attrs[a].location == 1u ? 10u : 5u;
                command[d++] = attrs[a].location < 2u ? 0u :
                               attrs[a].location - 2u;
                command[d++] = ((vmsvga_bo_priv_t *)(uintptr_t)
                                vertex->priv)->surface_id;
                command[d++] = vertex_offsets[attrs[a].slot] + attrs[a].offset;
                command[d++] = vertex_strides[attrs[a].slot];
                command[d++] = first_vertex;
                command[d++] = last_vertex;
            }
            command[d++] = prim_type;
            command[d++] = prim_count;
            command[d++] = isid;
            command[d++] = index_offset + p[2] * index_width;
            command[d++] = index_width;
            command[d++] = index_width;
            command[d++] = p[3];
            rc = vmsvga_emit_words(command, d);
            if (rc == GPU3D_OK)
                for (uint32_t target = 0; target < render_target_count; target++)
                    ((vmsvga_bo_priv_t *)(uintptr_t)
                     render_targets[target]->priv)->device_dirty = 1u;
            if (rc == GPU3D_OK && depth)
                ((vmsvga_bo_priv_t *)(uintptr_t)
                 depth->priv)->device_dirty = 1u;
            break;
        }
        case GPU3D_OP_COPY_IMAGE: {
            gpu3d_bo_t *dst, *src;
            if (len != 9u || vmsvga_job_bo(job, p[0], &dst) != GPU3D_OK ||
                vmsvga_job_bo(job, p[1], &src) != GPU3D_OK)
                return GPU3D_ERR_INVAL;
            vmsvga_bo_priv_t *dp = (vmsvga_bo_priv_t *)(uintptr_t)dst->priv;
            vmsvga_bo_priv_t *sp = (vmsvga_bo_priv_t *)(uintptr_t)src->priv;
            if (!dst->desc.width || !dst->desc.height ||
                !src->desc.width || !src->desc.height ||
                dst->desc.format != src->desc.format ||
                p[2] > dst->desc.width || p[3] > dst->desc.height ||
                p[6] > dst->desc.width - p[2] ||
                p[7] > dst->desc.height - p[3] ||
                p[4] > src->desc.width || p[5] > src->desc.height ||
                p[6] > src->desc.width - p[4] ||
                p[7] > src->desc.height - p[5])
                return GPU3D_ERR_INVAL;
            if (vmsvga_surface_dma_once(
                    src, uploaded_bos, &uploaded_count,
                    sizeof(uploaded_bos) / sizeof(uploaded_bos[0])) != GPU3D_OK)
                return GPU3D_ERR_IO;
            uint32_t copy[17] = {
                SVGA3D_CMD_SURFACE_COPY, 60u,
                sp->surface_id, 0u, 0u, dp->surface_id, 0u, 0u,
                p[2], p[3], 0u, p[6], p[7], 1u, p[4], p[5], 0u
            };
            rc = vmsvga_emit_words(copy, 17u);
            if (rc == GPU3D_OK) dp->device_dirty = 1u;
            break;
        }
        case GPU3D_OP_PRESENT: {
            gpu3d_bo_t *src;
            uint32_t sx, sy, w, h, dx, dy;
            if (!(g_fifo_caps & SVGA_FIFO_CAP_SCREEN_OBJECT))
                return GPU3D_ERR_NOSYS;
            if ((len != 6u && len != 8u) ||
                vmsvga_job_bo(job, p[0], &src) != GPU3D_OK ||
                !p[3] || !p[4] || !src->desc.width || !src->desc.height ||
                !vmsvga_scanout_format(src->desc.format))
                return GPU3D_ERR_INVAL;
            sx = p[1]; sy = p[2]; w = p[3]; h = p[4];
            dx = len == 8u ? p[5] : sx;
            dy = len == 8u ? p[6] : sy;
            if (sx > src->desc.width || sy > src->desc.height ||
                w > src->desc.width - sx || h > src->desc.height - sy ||
                dx > g_dev.fb.width || dy > g_dev.fb.height ||
                w > g_dev.fb.width - dx || h > g_dev.fb.height - dy)
                return GPU3D_ERR_INVAL;
            vmsvga_bo_priv_t *sp = (vmsvga_bo_priv_t *)(uintptr_t)src->priv;
            if (vmsvga_surface_dma_once(
                    src, uploaded_bos, &uploaded_count,
                    sizeof(uploaded_bos) / sizeof(uploaded_bos[0])) != GPU3D_OK)
                return GPU3D_ERR_IO;
            uint32_t blit[14] = {
                SVGA3D_CMD_BLIT_SURFACE_TO_SCREEN, 48u,
                sp->surface_id, 0u, 0u,
                sx, sy, sx + w, sy + h,
                SVGA_ID_INVALID,
                dx, dy, dx + w, dy + h
            };
            rc = vmsvga_emit_words(blit, 14u);
            break;
        }
        default:
            return GPU3D_ERR_NOSYS;
        }
        i += len;
    }
    if (rc != GPU3D_OK || svga_wait_for_fifo() != 0) return GPU3D_ERR_IO;
    uint32_t readback_queued = 0u;
    for (uint32_t bo_index = 0; bo_index < job->bo_count; bo_index++) {
        gpu3d_bo_t *bo = job->bos[bo_index];
        if (!bo || !bo->priv ||
            !(bo->desc.usage & GPU3D_BO_CPU_MAP))
            continue;
        vmsvga_bo_priv_t *priv = (vmsvga_bo_priv_t *)(uintptr_t)
            bo->priv;
        if (priv->device_dirty == 1u) {
            if (vmsvga_surface_dma(bo, 2u) != GPU3D_OK)
                return GPU3D_ERR_IO;
            priv->device_dirty = 2u;
            readback_queued = 1u;
        }
    }
    if (readback_queued && svga_wait_for_fifo() != 0)
        return GPU3D_ERR_IO;
    for (uint32_t bo_index = 0; bo_index < job->bo_count; bo_index++) {
        if (job->bos[bo_index] && job->bos[bo_index]->priv) {
            vmsvga_bo_priv_t *priv = (vmsvga_bo_priv_t *)(uintptr_t)
                job->bos[bo_index]->priv;
            if (priv->device_dirty == 2u) priv->device_dirty = 0u;
        }
    }
    return GPU3D_OK;
}

static int vmsvga_gpu_execute(const gpu3d_job_t *job)
{
    int rc;
    g_cur_job = job;
    rc = vmsvga_gpu_execute_inner(job);
    g_cur_job = NULL;
    return rc;
}

static int vmsvga_gpu_caps_query(gpu3d_caps_t *out)
{
    if (!out || !g_context_ready || g_gmr_max_ids < 2u)
        return GPU3D_ERR_NOSYS;
    memset(out, 0, sizeof(*out));
    out->abi_version = GPU3D_ABI_VERSION;
    out->flags = GPU3D_CAPF_PROGRAMMABLE | GPU3D_CAPF_DEPTH |
                 GPU3D_CAPF_VRAM;
    out->max_texture_dim = 4096u;
    out->max_render_targets = GPU3D_MAX_RENDER_TARGETS;
    out->max_vertex_attrs = GPU3D_MAX_VERTEX_ATTRS;
    out->max_stream_dwords = 65536u;
    out->max_bo_bytes = 64u * 1024u * 1024u;
    out->vram_bytes = g_vram_bytes;
    return GPU3D_OK;
}

static int vmsvga_fill_rect32_native(const framebuffer_t *fb,
                                     uint32_t x, uint32_t y,
                                     uint32_t w, uint32_t h,
                                     uint32_t native_pixel) {
    (void)fb;
    if (!g_fifo) return -1;

    svga_fifo_rect_fill_t c;
    c.cmd   = SVGA_CMD_RECT_FILL;
    c.color = native_pixel;
    c.x = x; c.y = y; c.w = w; c.h = h;
    int rc = fifo_write(&c, sizeof(c));
    if (rc == 0) __atomic_store_n(&g_accel_pending, 1u, __ATOMIC_RELEASE);
    return rc;
}

static int vmsvga_blit_rect32(const framebuffer_t *fb,
                              uint32_t src_x, uint32_t src_y,
                              uint32_t dst_x, uint32_t dst_y,
                              uint32_t w, uint32_t h) {
    (void)fb;
    if (!g_fifo) return -1;

    svga_fifo_rect_copy_t c;
    c.cmd   = SVGA_CMD_RECT_COPY;
    c.src_x = src_x; c.src_y = src_y;
    c.dst_x = dst_x; c.dst_y = dst_y;
    c.w = w; c.h = h;
    int rc = fifo_write(&c, sizeof(c));
    if (rc == 0) __atomic_store_n(&g_accel_pending, 1u, __ATOMIC_RELEASE);
    return rc;
}

static int vmsvga_blit_from_sg32(const framebuffer_t *fb, const gfx_src_sg_t *src,
                                 uint32_t src_x, uint32_t src_y,
                                 uint32_t dst_x, uint32_t dst_y,
                                 uint32_t w, uint32_t h) {
    if (!fb || !fb->addr || fb->bpp != 32) return -1;
    if (!src || !src->phys_pages || src->page_count == 0) return -1;
    if (w == 0 || h == 0) return 0;

    if (dst_x >= fb->width || dst_y >= fb->height) return 0;
    if (w > fb->width - dst_x)  w = fb->width - dst_x;
    if (h > fb->height - dst_y) h = fb->height - dst_y;

    uint32_t src_bpp = (src->fmt == GFX_SRC_FMT_XRGB8888) ? 4u :
                       (src->fmt == GFX_SRC_FMT_RGB565)    ? 2u : 0u;
    if (src_bpp == 0 || src->pitch_bytes == 0) return -1;

    vmsvga_sync_if_pending();
    uint8_t *dst_base = (uint8_t *)fb->addr;

    for (uint32_t yy = 0; yy < h; yy++) {
        uint64_t src_off = src->base_offset
                         + (uint64_t)(src_y + yy) * src->pitch_bytes
                         + (uint64_t)src_x * src_bpp;
        uint32_t *dst_row = (uint32_t *)(dst_base + (uint64_t)(dst_y + yy) * fb->pitch) + dst_x;

        for (uint32_t xx = 0; xx < w; ) {
            uint64_t so      = src_off + (uint64_t)xx * src_bpp;
            uint64_t page64  = so >> 12;
            uint32_t in_page = (uint32_t)(so & 0xFFF);
            if (page64 >= src->page_count) return -1;
            uint8_t *pg = (uint8_t *)vm_phys_to_virt(src->phys_pages[page64]);
            if (!pg) return -1;
            uint32_t span = (4096u - in_page) / src_bpp;
            if (span > w - xx) span = w - xx;
            if (!span) return -1;           /* pixel straddles a page: unsupported */

            if (src_bpp == 4) {
                vm_copy32(dst_row + xx, pg + in_page, span);
            } else {
                const uint16_t *sp = (const uint16_t *)(pg + in_page);
                for (uint32_t k = 0; k < span; k++) {
                    uint16_t px = sp[k];
                    uint32_t r = ((px >> 11) & 0x1F) * 255u / 31u;
                    uint32_t g = ((px >>  5) & 0x3F) * 255u / 63u;
                    uint32_t b = ( px        & 0x1F) * 255u / 31u;
                    dst_row[xx + k] = (r << 16) | (g << 8) | b;
                }
            }
            xx += span;
        }
    }

    if (g_dev.flush) g_dev.flush(fb, dst_x, dst_y, w, h);
    return 0;
}

/* No per-flush FIFO sync — host drains asynchronously. */
static void vmsvga_flush(const framebuffer_t *fb,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    (void)fb;
    if (!g_fifo) return;

    svga_fifo_update_t u;
    u.cmd = SVGA_CMD_UPDATE;
    u.x = x; u.y = y; u.w = w; u.h = h;
    fifo_write(&u, sizeof(u));
}

/* Software blit_buffer: copies an external pixel buffer into the framebuffer
 * and issues an SVGA UPDATE so the host shows it. src_pixels points at the
 * first pixel to copy; src_pitch is the source row stride in bytes. */
static int vmsvga_blit_buffer(const framebuffer_t *fb,
                               uint32_t dst_x, uint32_t dst_y,
                               const void *src_pixels, uint32_t src_pitch,
                               uint32_t w, uint32_t h)
{
    if (!fb || !fb->addr || !src_pixels || fb->bpp != 32) return -1;
    if (w == 0 || h == 0)               return 0;

    if (dst_x >= fb->width  || dst_y >= fb->height) return 0;
    if (w > fb->width - dst_x)  w = fb->width - dst_x;
    if (h > fb->height - dst_y) h = fb->height - dst_y;
    if (src_pitch < w * 4u) return -1;

    vmsvga_sync_if_pending();

    const uint8_t *src_row = (const uint8_t *)src_pixels;
    uint8_t *dst_row = (uint8_t *)fb->addr
                     + (uint64_t)dst_y * fb->pitch
                     + (uint64_t)dst_x * 4u;

    for (uint32_t y = 0; y < h; y++) {
        vm_copy32(dst_row, src_row, w);
        src_row += src_pitch;
        dst_row += fb->pitch;
    }

    vmsvga_flush(fb, dst_x, dst_y, w, h);
    return 0;
}

static int svga_negotiate_id(void) {
    uint32_t ids[] = { SVGA_ID_2, SVGA_ID_1, SVGA_ID_0 };
    for (int i = 0; i < 3; i++) {
        svga_out(SVGA_REG_ID, ids[i]);
        uint32_t id = svga_in(SVGA_REG_ID);
        if (id == ids[i] || (id >= SVGA_ID_0 && id <= SVGA_ID_2)) return 0;
    }
    return -1;
}

static int set_mode_1024_768_32(void) {
    uint32_t width = svga_in(SVGA_REG_MAX_WIDTH);
    uint32_t height = svga_in(SVGA_REG_MAX_HEIGHT);
    if (width > 1024u) width = 1024u;
    if (height > 768u) height = 768u;
    if (width < 640u || height < 480u) return -1;

    svga_out(SVGA_REG_ENABLE, 0);
    svga_out(SVGA_REG_WIDTH, width);
    svga_out(SVGA_REG_HEIGHT, height);
    svga_out(SVGA_REG_BITS_PER_PIXEL, 32);
    svga_out(SVGA_REG_DEPTH,  32);
    svga_out(SVGA_REG_ENABLE, 1);

    uint32_t bpl = svga_in(SVGA_REG_BYTES_PER_LINE);
    uint32_t fb_off = svga_in(SVGA_REG_FB_OFFSET);
    if (bpl < width * 4u || fb_off >= g_vram_bytes ||
        (uint64_t)fb_off + (uint64_t)bpl * height > g_vram_bytes)
        return -1;

    g_fb = (volatile uint32_t *)(g_vram + fb_off);
    g_dev.fb.addr   = (void *)g_fb;
    g_dev.fb.width  = width;
    g_dev.fb.height = height;
    g_dev.fb.pitch  = bpl;
    g_dev.fb.bpp    = 32;
    g_dev.fb.fmt    = FB_FMT_UNKNOWN;
    g_dev.fb.red_pos   = 16; g_dev.fb.red_mask_size   = 8;
    g_dev.fb.green_pos =  8; g_dev.fb.green_mask_size = 8;
    g_dev.fb.blue_pos  =  0; g_dev.fb.blue_mask_size  = 8;
    return 0;
}

/* ---------------------------------------------------------------------
 * Boot-time probe. The FIFO never reports errors, so a rejected or ignored
 * command still signals its fence. Exercise the three layers separately and
 * log what the CPU sees, so the serial log says which one is broken:
 *   dma  : upload DEADBEEF, overwrite with CAFEBABE, read back.
 *          DEADBEEF = DMA works both ways; CAFEBABE = readback never ran;
 *          anything else = upload never landed.
 *   clear: bind the surface, CLEAR to opaque green, read back.
 *          FF00FF00 = rendering works.
 * If the first DMA round trip fails with the suffix, it is retried without
 * it and the working variant is kept.
 * --------------------------------------------------------------------- */
static void vmsvga_probe_fill(const gpu3d_bo_t *bo, uint32_t v)
{
    volatile uint32_t *px = (volatile uint32_t *)bo->kva;
    for (uint32_t i = 0; i < 16u * 16u; i++) px[i] = v;
    __sync_synchronize();
}

static int vmsvga_probe_roundtrip(gpu3d_bo_t *bo, uint32_t *out)
{
    vmsvga_probe_fill(bo, 0xDEADBEEFu);
    if (vmsvga_surface_dma(bo, 1u) != GPU3D_OK || svga_wait_for_fifo() != 0)
        return -1;
    vmsvga_probe_fill(bo, 0xCAFEBABEu);
    if (vmsvga_surface_dma(bo, 2u) != GPU3D_OK || svga_wait_for_fifo() != 0)
        return -1;
    *out = ((volatile uint32_t *)bo->kva)[0];
    return 0;
}

/* Fixed-function draw probe (no shaders): one pre-transformed red triangle
 * over a blue-cleared 16x16 target, then read back the centre pixel. If this
 * works but the shader self-test does not, the fault is in shader translation
 * or binding; if it fails too, it is the DRAW/vertex-declaration setup. */
static void vmsvga_probe_draw(gpu3d_bo_t *rt)
{
    gpu3d_bo_desc_t d;
    gpu3d_bo_t vb;
    uint32_t v = 0u;
    memset(&d, 0, sizeof(d));
    memset(&vb, 0, sizeof(vb));
    d.size_bytes = 4096u;
    d.usage = GPU3D_BO_VERTEX | GPU3D_BO_CPU_MAP;
    d.placement = GPU3D_PLACE_SYSTEM;
    if (vmsvga_bo_create(&d, &vb) != GPU3D_OK) {
        com("[VMSVGA] probe: draw: vertex bo_create failed\n");
        return;
    }
    {
        volatile uint32_t *w = (volatile uint32_t *)vb.kva;
        /* x, y, z, rhw (float bits), diffuse. Screen-space pixels. */
        static const uint32_t tri[15] = {
            0x40000000u, 0x40000000u, 0x3F000000u, 0x3F800000u, 0xFFFF0000u,
            0x41600000u, 0x40000000u, 0x3F000000u, 0x3F800000u, 0xFFFF0000u,
            0x41000000u, 0x41600000u, 0x3F000000u, 0x3F800000u, 0xFFFF0000u,
        };
        for (uint32_t i = 0; i < 15u; i++) w[i] = tri[i];
        __sync_synchronize();
    }
    {
        uint32_t blue[11] = { SVGA3D_CMD_CLEAR, 36u, 1u, 1u, 0xFF0000FFu,
                              0u, 0u, 0u, 0u, 16u, 16u };
        uint32_t vp[7] = { SVGA3D_CMD_SET_VIEWPORT, 20u, 1u, 0u, 0u, 16u, 16u };
        uint32_t no_vs[5] = { SVGA3D_CMD_SET_SHADER, 12u, 1u,
                              SVGA3D_SHADER_TYPE_VS, 0xFFFFFFFFu };
        uint32_t no_ps[5] = { SVGA3D_CMD_SET_SHADER, 12u, 1u,
                              SVGA3D_SHADER_TYPE_PS, 0xFFFFFFFFu };
        /* LIGHTINGENABLE=0, ZENABLE=0, CULLMODE=none, BLENDENABLE=0 */
        uint32_t rs[8] = { 9u, 0u, 1u, 0u, 35u, 1u, 5u, 0u };
        uint32_t sid = ((vmsvga_bo_priv_t *)(uintptr_t)vb.priv)->surface_id;
        uint32_t draw[2u + 3u + 2u * 9u + 7u] = {
            SVGA3D_CMD_DRAW_PRIMITIVES, (3u + 2u * 9u + 7u) * 4u, 1u, 2u, 1u,
            /* POSITIONT, FLOAT4 */
            3u, 0u, 9u, 0u, sid, 0u, 20u, 0u, 2u,
            /* COLOR0, D3DCOLOR */
            4u, 0u, 10u, 0u, sid, 16u, 20u, 0u, 2u,
            /* triangle list, 1 prim, no index buffer */
            1u, 1u, 0xFFFFFFFFu, 0u, 0u, 0u, 0u,
        };
        if (vmsvga_surface_dma(&vb, 1u) == GPU3D_OK &&
            vmsvga_emit_words(blue, 11u) == GPU3D_OK &&
            vmsvga_emit_words(vp, 7u) == GPU3D_OK &&
            vmsvga_emit_words(no_vs, 5u) == GPU3D_OK &&
            vmsvga_emit_words(no_ps, 5u) == GPU3D_OK &&
            vmsvga_set_render_states(rs, 4u) == GPU3D_OK &&
            vmsvga_emit_words(draw, 2u + 3u + 2u * 9u + 7u) == GPU3D_OK &&
            svga_wait_for_fifo() == 0) {
            vmsvga_probe_fill(rt, 0xCAFEBABEu);
            if (vmsvga_surface_dma(rt, 2u) == GPU3D_OK &&
                svga_wait_for_fifo() == 0)
                v = ((volatile uint32_t *)rt->kva)[8u * 16u + 8u];
        }
        com_hex("[VMSVGA] probe: draw centre px=", v);
        com(v == 0xFFFF0000u ? "[VMSVGA] probe: fixed-function DRAW works\n"
            : v == 0xFF0000FFu ? "[VMSVGA] probe: DRAW had no effect (clear colour only)\n"
                               : "[VMSVGA] probe: DRAW gave unexpected pixel\n");
    }
    vmsvga_bo_destroy(&vb);
}

/* Returns 1 when the host really renders SVGA3D (CLEAR visible on readback). */
static int vmsvga_boot_probe(void)
{
    int render_ok = 0;
    gpu3d_bo_desc_t d;
    gpu3d_bo_t bo;
    uint32_t v = 0u;
    if (!g_context_ready || g_gmr_max_ids < 2u) return 0;
    memset(&d, 0, sizeof(d));
    memset(&bo, 0, sizeof(bo));
    d.usage = GPU3D_BO_RENDER_TARGET | GPU3D_BO_CPU_MAP;
    d.placement = GPU3D_PLACE_SYSTEM;
    d.format = GPU3D_FMT_B8G8R8A8_UNORM;
    d.width = 16u; d.height = 16u; d.mip_levels = 1u;
    if (vmsvga_bo_create(&d, &bo) != GPU3D_OK) {
        com("[VMSVGA] probe: bo_create failed\n");
        return 0;
    }

    g_dma_suffix = 1u;
    if (vmsvga_probe_roundtrip(&bo, &v) != 0 || v != 0xDEADBEEFu) {
        com_hex("[VMSVGA] probe: dma roundtrip WITH suffix px0=", v);
        g_dma_suffix = 0u;
        if (vmsvga_probe_roundtrip(&bo, &v) != 0 || v != 0xDEADBEEFu) {
            com_hex("[VMSVGA] probe: dma roundtrip no suffix px0=", v);
            com("[VMSVGA] probe: SURFACE_DMA does not work either way "
                "(suspect GMR registration or the host)\n");
            g_dma_suffix = 1u;
        } else {
            com("[VMSVGA] probe: DMA works WITHOUT suffix; keeping that\n");
        }
    } else {
        com("[VMSVGA] probe: DMA roundtrip ok (suffix on)\n");
    }

    {
        uint32_t rt[7] = { SVGA3D_CMD_SET_RENDER_TARGET, 20u, 1u,
                           SVGA3D_RT_COLOR0,
                           ((vmsvga_bo_priv_t *)(uintptr_t)bo.priv)->surface_id,
                           0u, 0u };
        uint32_t clear[11] = { SVGA3D_CMD_CLEAR, 36u, 1u, 1u, 0xFF00FF00u,
                               0u, 0u, 0u, 0u, 16u, 16u };
        v = 0u;
        if (vmsvga_emit_words(rt, 7u) == GPU3D_OK &&
            vmsvga_emit_words(clear, 11u) == GPU3D_OK &&
            svga_wait_for_fifo() == 0) {
            vmsvga_probe_fill(&bo, 0xCAFEBABEu);
            if (vmsvga_surface_dma(&bo, 2u) == GPU3D_OK &&
                svga_wait_for_fifo() == 0)
                v = ((volatile uint32_t *)bo.kva)[0];
        }
        com_hex("[VMSVGA] probe: clear readback px0=", v);
        render_ok = (v == 0xFF00FF00u);
        com(render_ok ? "[VMSVGA] probe: CLEAR works\n"
                      : "[VMSVGA] probe: CLEAR NOT visible\n");
        if (render_ok) vmsvga_probe_draw(&bo);
        rt[4] = 0xFFFFFFFFu;
        (void)vmsvga_emit_words(rt, 7u);
        (void)svga_wait_for_fifo();
    }
    vmsvga_bo_destroy(&bo);
    return render_ok;
}

SQRM_DEFINE_MODULE(SQRM_TYPE_GPU, "vmsvga");

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || api->abi_version != 1) return -1;
    g_api = api;
    vm_lock_init(&g_fifo_lock);
    vm_lock_init(&g_reg_lock);
    vm_lock_init(&g_fence_lock);
    vm_lock_init(&g_resource_lock);
    vm_phys_probe(api);
    com("[VMSVGA] T0 init enter\n");
    if (!api->pci_find_device || !api->pci_enable_io_space ||
        !api->pci_enable_memory_space || !api->pci_enable_bus_mastering ||
        !api->outl || !api->inl || !api->ioremap ||
        !api->gfx_register_framebuffer)
        return -1;

    g_pci = api->pci_find_device(VMSVGA_VENDOR_VMWARE, VMSVGA_DEVICE_SVGA2);
    if (!g_pci) { com("[VMSVGA] 15ad:0405 not found\n"); return -1; }

    api->pci_enable_io_space(g_pci);
    api->pci_enable_memory_space(g_pci);
    api->pci_enable_bus_mastering(g_pci);

    if (g_pci->bar_type[0] != PCI_BAR_IO) {
        com("[VMSVGA] BAR0 not IO\n"); return -1;
    }
    g_io_base = (uint16_t)(g_pci->bar[0] & ~0x3);
    com_hex("[VMSVGA] T1 io_base=", g_io_base);

    if (svga_negotiate_id() != 0) {
        com("[VMSVGA] ID negotiation failed\n"); return -1;
    }
    uint32_t device_caps = svga_in(SVGA_REG_CAPABILITIES);
    com_hex("[VMSVGA] T2 caps=", device_caps);

    if (g_pci->bar_type[1] == PCI_BAR_IO) {
        com("[VMSVGA] BAR1 not MEM\n"); return -1;
    }

    uint64_t bar1_phys = (uint64_t)(g_pci->bar[1] & ~0xFULL);
    uint64_t bar1_size = (uint64_t)g_pci->bar_size[1];
    if (!bar1_size || bar1_size > 0xFFFFFFFFu) {
        com("[VMSVGA] Invalid VRAM BAR1 size\n");
        return -1;
    }

    void *bar1 = api->ioremap_guarded
               ? api->ioremap_guarded(bar1_phys, bar1_size)
               : api->ioremap(bar1_phys, bar1_size);
    if (!bar1) { com("[VMSVGA] BAR1 map failed\n"); return -1; }

    com_hex("[VMSVGA] T3 vram=", (uint64_t)(uintptr_t)bar1);
    g_vram = (uint8_t *)bar1;
    g_vram_bytes = (uint32_t)bar1_size;

    if (set_mode_1024_768_32() != 0) {
        com("[VMSVGA] Mode set failed\n");
        return -1;
    }

    com("[VMSVGA] T4 mode set ok\n");
    /* SVGA II exposes the command FIFO through BAR2, independently of VRAM. */
    if (g_pci->bar_type[2] == PCI_BAR_IO || !g_pci->bar[2] ||
        g_pci->bar_size[2] < 4096u) {
        com("[VMSVGA] Invalid FIFO BAR2\n");
        return -1;
    }
    uint64_t fifo_phys = (uint64_t)(g_pci->bar[2] & ~0xFULL);
    g_fifo_bytes = g_pci->bar_size[2];
    void *fifo_map = api->ioremap_guarded
                   ? api->ioremap_guarded(fifo_phys, g_fifo_bytes)
                   : api->ioremap(fifo_phys, g_fifo_bytes);
    if (!fifo_map) {
        com("[VMSVGA] FIFO BAR2 map failed\n");
        return -1;
    }
    com_hex("[VMSVGA] T5 fifo=", (uint64_t)(uintptr_t)fifo_map);
    svga_out(SVGA_REG_CONFIG_DONE, 0);
    g_fifo = (volatile uint32_t *)fifo_map;
    int extended_fifo = (device_caps & SVGA_CAP_EXTENDED_FIFO) != 0;
    if (fifo_init(extended_fifo) != 0) {
        g_fifo = NULL;
        com("[VMSVGA] FIFO initialization failed\n");
        return -1;
    }
    svga_out(SVGA_REG_CONFIG_DONE, 1);
    com("[VMSVGA] T6 fifo init ok\n");
    if (extended_fifo) {
        /* the host publishes its FIFO capabilities once CONFIG_DONE is set */
        g_fifo_caps = g_fifo[SVGA_FIFO_CAPABILITIES];
        g_next_fence = (g_fifo_caps & SVGA_FIFO_CAP_FENCE)
                     ? g_fifo[SVGA_FIFO_FENCE] : 0u;
    }
    com_hex("[VMSVGA] fifo_caps=", g_fifo_caps);
    com_hex("[VMSVGA] fifo_min=", g_fifo_min);
    com_hex("[VMSVGA] doorbell=", g_fifo_busy_ok);

    if ((device_caps & (SVGA_CAP_3D | SVGA_CAP_EXTENDED_FIFO)) ==
        (SVGA_CAP_3D | SVGA_CAP_EXTENDED_FIFO)) {
        g_host_3d_version = vmsvga_host_3d_version(api);
        com_hex("[VMSVGA] host SVGA3D hwversion=", g_host_3d_version);
        if (g_host_3d_version >= SVGA3D_HWVERSION_WS65) {
            if (g_fifo_min > SVGA_FIFO_GUEST_3D_HWVERSION * 4u)
                g_fifo[SVGA_FIFO_GUEST_3D_HWVERSION] = SVGA3D_HWVERSION_WS65;
            __sync_synchronize();
            if (svga3d_context_define(1u) == 0)
                com("[VMSVGA] SVGA3D context define queued\n");
            else
                com("[VMSVGA] SVGA3D context command failed\n");
        } else {
            com("[VMSVGA] SVGA3D host protocol unsupported\n");
        }
    }
    else
        com("[VMSVGA] host exposes no SVGA3D (QEMU vmware-svga never does); 2D only\n");
    if (device_caps & SVGA_CAP_GMR)
        g_gmr_max_ids = svga_in(SVGA_REG_GMR_MAX_IDS);

    com_hex("[VMSVGA] gmr_max_ids=", g_gmr_max_ids);
    com_hex("[VMSVGA] ctx_ready=", g_context_ready);
    int render_ok = vmsvga_boot_probe();
    if (!render_ok && g_context_ready) {
        if (device_caps & (SVGA_CAP_GBOBJECTS | SVGA_CAP_DX))
            com("[VMSVGA] host is in VGPU10 mode (GBOBJECTS/DX caps): its legacy SVGA3D\n"
                "[VMSVGA]   commands are stubs (VirtualBox DX backend). Use VMware, or on\n"
                "[VMSVGA]   VirtualBox set VMSVGA10=0 so the legacy backend is used.\n");
        else
            com("[VMSVGA] host accepts SVGA3D but does not render it\n");
#if !VMSVGA_FORCE_3D
        com("[VMSVGA] 3D pipeline NOT advertised (set VMSVGA_FORCE_3D=1 to override)\n");
#endif
    }
    uint32_t caps = device_caps;

    g_dev.flush              = g_fifo ? vmsvga_flush : NULL;
    g_dev.fill_rect32_native = (g_fifo && (caps & SVGA_CAP_RECT_FILL))
                             ? vmsvga_fill_rect32_native : NULL;
    g_dev.blit_rect32        = (g_fifo && (caps & SVGA_CAP_RECT_COPY))
                             ? vmsvga_blit_rect32 : NULL;
    g_dev.blit_from_sg32     = g_phys_delta_valid ? vmsvga_blit_from_sg32 : NULL;
    g_dev.blit_buffer        = vmsvga_blit_buffer;
    g_dev.enumerate_modes    = NULL;
    g_dev.set_mode           = NULL;
    g_dev.shutdown           = NULL;
    g_dev.caps               = SQRM_GPU_CAP_BLIT_BUF;
    if (g_dev.fill_rect32_native || g_dev.blit_rect32)
        g_dev.caps |= SQRM_GPU_CAP_2D_ACCEL;

    g_dev.draw_triangle = NULL;
    g_dev.draw_textured_triangle = NULL;
    memset(&g_dev.gpu3d, 0, sizeof(g_dev.gpu3d));
    if ((render_ok || VMSVGA_FORCE_3D) &&
        g_context_ready && g_gmr_max_ids >= 2u && api->dma_alloc &&
        api->dma_free && api->kmalloc && api->kfree) {
        g_dev.gpu3d.abi_version = GPU3D_ABI_VERSION;
        g_dev.gpu3d.size = sizeof(g_dev.gpu3d);
        g_dev.gpu3d.caps_query = vmsvga_gpu_caps_query;
        g_dev.gpu3d.bo_create = vmsvga_bo_create;
        g_dev.gpu3d.bo_destroy = vmsvga_bo_destroy;
        g_dev.gpu3d.shader_create = vmsvga_shader_create;
        g_dev.gpu3d.shader_destroy = vmsvga_shader_destroy;
        g_dev.gpu3d.execute = vmsvga_gpu_execute;
        g_dev.caps |= SQRM_GPU_CAP_3D_PIPELINE;
    }

    com("[VMSVGA] T7 registering\n");
    int rc = api->gfx_register_framebuffer(&g_dev);
    com_hex("[VMSVGA] T8 registered rc=", (uint64_t)(int64_t)rc);
    if (rc == 0) {
        /* Clear via a single hardware RECT_FILL — one FIFO command instead of
         * 786432 volatile dword writes through MMIO. */
        if (g_dev.fill_rect32_native) {
            vmsvga_fill_rect32_native(&g_dev.fb, 0, 0,
                                      g_dev.fb.width, g_dev.fb.height, 0);
        }
        if (g_dev.flush)
            g_dev.flush(&g_dev.fb, 0, 0, g_dev.fb.width, g_dev.fb.height);
        svga_wait_for_fifo();
        com((g_dev.caps & SQRM_GPU_CAP_3D_PIPELINE)
            ? "[VMSVGA] Ready (hardware 2D + SVGA3D FIFO)\n"
            : "[VMSVGA] Ready (hardware 2D FIFO)\n");
    } else {
        com("[VMSVGA] gfx_register_framebuffer failed\n");
    }

    return rc;
}