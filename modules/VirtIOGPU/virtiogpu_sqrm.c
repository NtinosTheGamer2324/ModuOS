/*
 * VirtIO GPU (modern, virtio 1.x over PCI) SQRM driver.
 *
 * Status of this driver:
 *   [x] PCI vendor capability discovery (common / notify / isr / device cfg)
 *   [x] BAR mapping (full 64-bit BAR addresses read from config space)
 *   [x] Device reset + status handshake + feature negotiation (VERSION_1)
 *   [x] Split virtqueues: controlq (0) and cursorq (1)
 *   [x] Synchronous (polled) command submission on controlq
 *   [x] GET_DISPLAY_INFO
 *   [x] RESOURCE_CREATE_2D -> RESOURCE_ATTACH_BACKING -> SET_SCANOUT
 *   [x] TRANSFER_TO_HOST_2D + RESOURCE_FLUSH from the flush() hook
 *   [x] Framebuffer registered with the kernel
 *   [x] Hardware cursor over cursorq (UPDATE_CURSOR / MOVE_CURSOR)
 *   [x] VIRGL feature negotiation, capset discovery and VirGL context
 *   [x] 3D command transport (resource/transfer/SUBMIT_3D) + init probe
 *   [x] EDID negotiation, mode enumeration and runtime set_mode
 *   [x] GPU3D backend ops (virtiogpu_3d.c), UMCS shaders (umcs_tgsi.h)
 *   [ ] Later: display resize events.
 *
 * virtio-gpu 2D has no fill/copy commands: pixels are written into guest
 * RAM by the CPU, and the GPU commands move them to the host resource and
 * present it. GPU-side drawing goes through VIRGL: virtiogpu_3d.c translates
 * the GPU3D ABI and is exposed only if its init probe succeeds.
 *
 * SQRM rules (see tutorial_sqrm.c): every helper is static, and we never
 * call anything that is not reached through the kernel api table. That
 * includes memset/memcpy, which the compiler may silently emit for loops
 * and struct copies, so those loops are fenced with a compiler barrier.
 */
#include "moduos/kernel/errno.h"
#include "include/virtiogpu.h"

#define VG3D_PRESENT_SYNC 2   /* 0 = none, 1 = fenced (old), 2 = 1x1 readback (default) */

/* ------------------------------------------------------------------ */
/* Module state                                                        */
/* ------------------------------------------------------------------ */

static const sqrm_kernel_api_t *g_api = NULL;
static pci_device_t *g_dev = NULL;

/* SQRM Module Definitions */
SQRM_DEFINE_MODULE(SQRM_TYPE_GPU, "virtiogpu");

typedef struct {
    volatile uint8_t *base;          /* kernel VA of BAR start */
    uint64_t          phys;
    uint32_t          mapped_len;
} vg_bar_t;

static vg_bar_t g_bars[6];

static volatile uint8_t *g_common;   /* common cfg registers      */
static volatile uint8_t *g_notify;   /* notification region       */
static volatile uint8_t *g_isr;      /* ISR status byte           */
static volatile uint8_t *g_devcfg;   /* virtio_gpu_config or NULL */

static uint64_t g_dev_features;      /* what the device offered   */
static uint32_t g_num_scanouts;
static uint32_t g_num_capsets;
static uint8_t  g_has_virgl;         /* VIRTIO_GPU_F_VIRGL negotiated */
static uint8_t  g_has_edid;          /* VIRTIO_GPU_F_EDID negotiated */

static vq_t g_ctrlq;
static vq_t g_cursorq;

/* One request page + one response page, shared by all controlq commands. */
#define VG_REQ_MAX  4096u
#define VG_RESP_MAX 4096u
static dma_buffer_t g_cmd_buf;
static volatile int g_ctrl_lock;
static int          g_ctrl_wedged;   /* a command timed out: device may still
                                      * own g_cmd_buf, never reuse it */

/* VirGL state. Only valid while g_virgl_ctx_id is non-zero. */
#define VG_VIRGL_CTX_ID        1u
#define VG_VIRGL_PROBE_RES_ID  3u
#define VG_VIRGL_PROBE_DIM     16u
#define VG_VIRGL_PROBE_BYTES   (VG_VIRGL_PROBE_DIM * VG_VIRGL_PROBE_DIM * 4u)
#define VG_VIRGL_PROBE_BUF     4096u
#define VG_VIRGL_STREAM_OFF    2048u
#define VG_CAPSET_MAX          (VG_RESP_MAX - sizeof(vg_ctrl_hdr_t))

static uint32_t g_virgl_ctx_id;
static uint32_t g_virgl_capset_id;
static uint32_t g_virgl_capset_max_version;
static uint32_t g_virgl_capset_max_size;
static uint32_t g_virgl_capset_data_len;
static uint8_t  g_virgl_capset[VG_CAPSET_MAX] __attribute__((aligned(4)));

/* First enabled scanout reported by the host (input to the next step). */
static uint32_t g_scanout_id;
static uint32_t g_scanout_w;
static uint32_t g_scanout_h;

/* The 2D resource we scan out, its guest backing, and what the kernel sees.
 * The backing must stay allocated for as long as the device is live. */
#define VG_FB_RESOURCE_ID     1u      /* initial mode resource */
#define VG_FIRST_DYNAMIC_ID   4u      /* 1=fb, 2=cursor, 3=VirGL probe */
/* Fallback mode when the host offers no usable EDID. The size reported by
 * GET_DISPLAY_INFO is only a hint; SET_SCANOUT takes the resource's size. */
#define VG_FB_WIDTH       1024u
#define VG_FB_HEIGHT      768u
static dma_buffer_t      g_fb_mem;
static uint32_t          g_fb_resource_id;
static uint8_t           g_fb_ctx_attached;
static uint32_t          g_next_resource_id = VG_FIRST_DYNAMIC_ID;
static volatile int      g_display_lock;    /* guards framebuffer resource state */
static sqrm_gpu_device_t g_gpu;

/* Hardware cursor. virtio-gpu cursors are always 64x64. */
#define VG_CURSOR_RESOURCE_ID 2u
#define VG_CURSOR_DIM         64u
#define VG_CURSOR_BYTES       (VG_CURSOR_DIM * VG_CURSOR_DIM * 4u)
static dma_buffer_t g_cursor_mem;     /* image backing */
static dma_buffer_t g_cursor_cmd;     /* cursorq request */
static volatile int g_cursor_lock;    /* guards cursorq and the state below */
static int          g_cursor_wedged;
static int32_t      g_cursor_x, g_cursor_y, g_cursor_hot_x, g_cursor_hot_y;
static int          g_cursor_visible;
static int          g_cursor_loaded;

/* ------------------------------------------------------------------ */
/* Small helpers (no libc available)                                   */
/* ------------------------------------------------------------------ */

static void vg_zero(void *dst, size_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n--) *p++ = 0;
}

static void vg_copy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) {
        *d++ = *s++;
        /* keeps GCC from turning this loop into a call to memcpy */
        __asm__ volatile("" ::: "memory");
    }
}

/* Pixel (32-bit) helpers for the scanout backing. Inline asm so GCC cannot
 * turn them into libc calls. */
static inline void vg_fill32(void *dst, uint32_t px, size_t n)
{
    __asm__ volatile("rep stosl"
                     : "+D"(dst), "+c"(n) : "a"(px) : "memory");
}

/* Non-overlapping (or dst < src) forward copy of n pixels. */
static inline void vg_copy32(void *dst, const void *src, size_t n)
{
    __asm__ volatile("rep movsl"
                     : "+D"(dst), "+S"(src), "+c"(n) :: "memory");
}

/* Overlap-safe copy of n pixels. */
static inline void vg_move32(void *dst, const void *src, size_t n)
{
    if (!n || dst == src) return;
    if ((uintptr_t)dst < (uintptr_t)src ||
        (uintptr_t)dst >= (uintptr_t)src + n * 4u) {
        vg_copy32(dst, src, n);
        return;
    }
    uint32_t *d = (uint32_t *)dst + n - 1;
    const uint32_t *s = (const uint32_t *)src + n - 1;
    __asm__ volatile("std; rep movsl; cld"
                     : "+D"(d), "+S"(s), "+c"(n) :: "memory");
}

static inline void vg_mb(void)  { __asm__ volatile("mfence" ::: "memory"); }
static inline void vg_cpu_relax(void) { __asm__ volatile("pause" ::: "memory"); }

static void vputs(const char *str)
{
    g_api->com_write_string(COM1_PORT, str ? str : "(null)");
}

static void vlog(const char *str)
{
    vputs("[VIRTIO-GPU] ");
    vputs(str);
}

static void vput_hex(uint64_t v)
{
    char buf[19];
    static const char digits[] = "0123456789abcdef";
    buf[0] = '0'; buf[1] = 'x';
    for (int i = 0; i < 16; i++)
        buf[2 + i] = digits[(v >> ((15 - i) * 4)) & 0xF];
    buf[18] = 0;
    vputs(buf);
}

static void vput_dec(uint32_t v)
{
    char buf[11];
    int i = 10;
    buf[i] = 0;
    if (v == 0) buf[--i] = '0';
    while (v) {
        buf[--i] = (char)('0' + (v % 10));
        v /= 10;
    }
    vputs(&buf[i]);
}

static uint32_t align_up_u32(uint32_t v, uint32_t a)
{
    return (v + a - 1) & ~(a - 1);
}

/*
 * Bounded wait helper.
 *
 * The limit is wall time from the kernel tick counter. GPU modules load
 * early and sleep_ms() would hang forever if ticks were not advancing yet,
 * so as a fallback we also give up if the tick counter is *frozen* (observed
 * unchanged for a very long run of polls). The fallback deliberately does
 * NOT run as a second timer: how long a fixed spin count takes depends on
 * the CPU's PAUSE latency (~10 cycles on old cores, ~140 on new ones), which
 * would silently shorten the real timeout on some machines.
 */
typedef struct {
    uint64_t start_ms;
    uint64_t last_ms;
    uint32_t spins;
    uint32_t stale;        /* consecutive checks where the clock did not move */
} vg_wait_t;

#define VG_STALE_CHECKS 100000u   /* x1024 polls with a frozen clock */

static void vg_wait_begin(vg_wait_t *w)
{
    w->start_ms = g_api->ticks_to_ms(g_api->get_system_ticks());
    w->last_ms  = w->start_ms;
    w->spins    = 0;
    w->stale    = 0;
}

static int vg_wait_expired(vg_wait_t *w, uint32_t timeout_ms)
{
    vg_cpu_relax();
    if ((++w->spins & 0x3FFu) != 0) return 0;

    uint64_t now = g_api->ticks_to_ms(g_api->get_system_ticks());
    if (now - w->start_ms >= timeout_ms) return 1;

    if (now != w->last_ms) {
        w->last_ms = now;
        w->stale = 0;
    } else if (++w->stale > VG_STALE_CHECKS) {
        return 1;          /* clock is not running; do not hang the loader */
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Subsystem implementation fragments                                  */
/*                                                                     */
/* The generic SQRM rule compiles one *_sqrm.c entry file. The separate */
/* .c files are included here as a single translation unit so helpers  */
/* stay static and the module still builds like VMSVGA does.            */
/* ------------------------------------------------------------------ */

static void vg3d_attach(sqrm_gpu_device_t *gpu);   /* virtiogpu_3d.c */

#include "virtiogpu_pci.c"
#include "virtiogpu_ctrl.c"
#include "virtiogpu_edid.c"
#include "virtiogpu_virgl.c"
#include "virtiogpu_2d.c"
#include "virtiogpu_3d.c"

/* ------------------------------------------------------------------ */
/* Bring-up / failure handling                                         */
/* ------------------------------------------------------------------ */

static void vg_fail(void)
{
    /* Best effort: destroy the VirGL context before resetting the device.
     * If the queue is wedged, the reset below drops the context instead. */
    if (g_virgl_ctx_id && g_ctrlq.ready && !g_ctrl_wedged && g_common)
        (void)vg_virgl_ctx_destroy(g_virgl_ctx_id);
    g_virgl_ctx_id = 0;

    /*
     * Reset so the device drops every reference to our memory (and a
     * virtio-vga falls back to VGA). If the reset does not complete, the
     * device may still own the buffers, so they are leaked.
     */
    int reset_ok = !g_common || vg_reset_device() == 0;
    g_ctrlq.ready = 0;
    g_cursorq.ready = 0;
    if (!reset_ok) return;

    if (g_fb_mem.virt)     g_api->dma_free(&g_fb_mem);
    if (g_cursor_mem.virt) g_api->dma_free(&g_cursor_mem);
    if (g_cursor_cmd.virt) g_api->dma_free(&g_cursor_cmd);
    if (g_cmd_buf.virt)    g_api->dma_free(&g_cmd_buf);
    if (g_ctrlq.mem.virt)  g_api->dma_free(&g_ctrlq.mem);
    if (g_cursorq.mem.virt) g_api->dma_free(&g_cursorq.mem);
}

int sqrm_module_init(const sqrm_kernel_api_t *api)
{
    if (!api) return -1;
    g_api = api;

    if (!api->pci_find_device || !api->pci_cfg_read32 ||
        !api->ioremap || !api->dma_alloc || !api->dma_free ||
        !api->get_system_ticks || !api->ticks_to_ms ||
        !api->gfx_register_framebuffer || !api->gfx_update_framebuffer) {
        vlog(" {ERR} Kernel API is missing required functions\n");
        return -ENOSYS;
    }

    g_dev = api->pci_find_device(PCI_VENDOR_VIRTIO, PCI_DEVICE_GPU);
    if (!g_dev) {
        vlog(" {ERR} Could Not find VirtioGPU device \n");
        return -ENODEV;
    }
    vlog(" {INFO} Found VirtioGPU device \n");

    if (virtio_pci_find_capabilities() != 0) {
        vlog(" {ERR} Virtio PCI capability discovery failed\n");
        return -ENODEV;
    }
    vlog(" {INFO} Virtio PCI capabilities discovered\n");

    /* Needed before touching any BAR-mapped registers / doing DMA */
    if (api->pci_enable_memory_space) api->pci_enable_memory_space(g_dev);
    if (api->pci_enable_bus_mastering) api->pci_enable_bus_mastering(g_dev);

    if (vg_map_regions() != 0) {
        vlog(" {ERR} Could not map Virtio regions\n");
        return -ENODEV;
    }

    int rc = vg_device_init();
    if (rc != 0) {
        vlog(" {ERR} Device initialisation failed\n");
        vg_fail();
        return rc < 0 ? rc : -EIO;
    }

    /* First real command: proves reset, features, queues, DMA and doorbell. */
    rc = vg_get_display_info();
    if (rc != 0) {
        vlog(" {ERR} GET_DISPLAY_INFO failed\n");
        vg_fail();
        return rc < 0 ? rc : -EIO;
    }

    vlog(" {INFO} Display info OK; using scanout ");
    vput_dec(g_scanout_id); vputs(" at ");
    vput_dec(g_scanout_w); vputs("x"); vput_dec(g_scanout_h); vputs("\n");

    vg_edid_init();

    vg_virgl_init();

    rc = vg_setup_scanout();
    if (rc == 0) rc = vg_register_display();
    if (rc != 0) {
        vlog(" {ERR} Display setup failed\n");
        vg_fail();
        return rc;
    }

    vlog(" {INFO} Framebuffer registered at ");
    vput_dec(g_gpu.fb.width); vputs("x"); vput_dec(g_gpu.fb.height); vputs("\n");
    return 0;
}
