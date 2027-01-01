// SPDX-License-Identifier: GPL-2.0-only
//
// ModuOS Kernel (GPLv2)
// gfx_sqrm.c - kernel entry points for SQRM GPU modules
#include "moduos/kernel/sqrm.h"
#include "moduos/kernel/sqrm_internal.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/drivers/graphics/VGA.h"
#include "moduos/kernel/bootscreen.h"
#include "moduos/kernel/mdinit.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/gfx.h"
#include "moduos/kernel/memory/paging.h"
#include <stddef.h>

// Owned storage for the active GPU device descriptor.
// sqrm.c externs this as a pointer-to-pointer or value depending on how it
// accesses it; we expose a pointer so sqrm.c can use -> without storing
// the struct directly in module memory.
static sqrm_gpu_device_t  g_active_gpu_storage;
       sqrm_gpu_device_t *g_active_gpu = NULL;   // points at g_active_gpu_storage when valid

static int  g_have_gpu = 0;
static char g_active_gpu_driver[64];

/* Copies a module's device descriptor into kernel-owned storage.
 *
 * Modules built before the gpu3d member existed pass a shorter struct, so
 * only the legacy prefix is read unless the module sets
 * SQRM_GPU_CAP_3D_PIPELINE. caps lives inside the legacy prefix, which is
 * why it is safe to consult before deciding how much to copy. A table that
 * fails validation is dropped (and the cap cleared) rather than rejecting
 * the whole GPU: 2D keeps working. */
static void gfx_copy_gpu_device(sqrm_gpu_device_t *dst,
                                const sqrm_gpu_device_t *src) {
    const size_t legacy = offsetof(sqrm_gpu_device_t, gpu3d);

    memcpy(dst, src, legacy);
    memset((uint8_t *)dst + legacy, 0, sizeof(*dst) - legacy);

    if (!(src->caps & SQRM_GPU_CAP_3D_PIPELINE))
        return;

    const sqrm_gpu3d_ops_t *ops = &src->gpu3d;
    if (ops->abi_version != GPU3D_ABI_VERSION ||
        ops->size < sizeof(sqrm_gpu3d_ops_t) ||
        !ops->caps_query || !ops->bo_create || !ops->bo_destroy ||
        !ops->execute) {
        com_write_string(COM1_PORT,
            "[GFX] gpu3d ops rejected (ABI mismatch or missing hooks)\n");
        dst->caps &= ~SQRM_GPU_CAP_3D_PIPELINE;
        return;
    }
    memcpy(&dst->gpu3d, ops, sizeof(sqrm_gpu3d_ops_t));
}

static void com_print_dec64(uint64_t v) {
    char tmp[32];
    int pos = 0;
    if (v == 0) {
        com_write_string(COM1_PORT, "0");
        return;
    }
    while (v > 0 && pos < 31) {
        tmp[pos++] = '0' + (v % 10);
        v /= 10;
    }
    for (int i = pos - 1; i >= 0; i--) {
        char c[2] = { tmp[i], 0 };
        com_write_string(COM1_PORT, c);
    }
}

static void com_print_hex64(uint64_t v) {
    const char hex[] = "0123456789abcdef";
    char buf[19];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; ++i) {
        buf[2 + i] = hex[(v >> ((15 - i) * 4)) & 0xF];
    }
    buf[18] = 0;
    com_write_string(COM1_PORT, buf);
}

int gfx_update_framebuffer(const framebuffer_t *new_fb) {
    if (!new_fb || !new_fb->addr || new_fb->width == 0 || new_fb->height == 0) return -1;

    VGA_SetFrameBuffer(new_fb);

    /* If we were already in graphics mode, rebind the fb_console to the new geometry. */
    if (VGA_GetFrameBufferMode() == FB_MODE_GRAPHICS) {
        VGA_ReinitFrameBufferConsole();
    }

    return 0;
}

int gfx_request_set_mode(uint32_t width, uint32_t height, uint32_t bpp) {
    if (!g_have_gpu) return -1;
    if (!g_active_gpu->set_mode) return -2;
    return g_active_gpu->set_mode(width, height, bpp);
}

int gfx_enumerate_modes(gfx_mode_t *out_modes, uint32_t max_modes) {
    if (!out_modes || max_modes == 0) return -1;
    if (!g_have_gpu) return -2;
    if (!g_active_gpu->enumerate_modes) return -3;
    return g_active_gpu->enumerate_modes(out_modes, max_modes);
}

int gfx_update_framebuffer_from_sqrm(const framebuffer_t *fb) {
    if (!fb || !fb->addr || fb->width == 0 || fb->height == 0) return -1;
    if (!g_have_gpu) return -2;

    /* Update the cached copy and re-init the graphics console. */
    g_active_gpu->fb = *fb;
    return gfx_update_framebuffer(fb);
}

int gfx_register_framebuffer_from_sqrm(const sqrm_gpu_device_t *dev) {
    if (!dev) return -1;
    if (!dev->fb.addr || dev->fb.width == 0 || dev->fb.height == 0) return -2;

    /* blit_buffer is mandatory for MVC3 and the compositor. GPU LKMs must
     * provide it — a simple software row-copy is sufficient. Reject early
     * with a clear error so missing implementations are caught at load time. */
    if (!dev->blit_buffer) {
        com_write_string(COM1_PORT,
            "[GFX] SQRM GPU rejected: blit_buffer is NULL "
            "(GPU LKMs must implement blit_buffer)\n");
        return -3;
    }

    /* Debug: print framebuffer descriptor. */
    com_write_string(COM1_PORT, "[GFX] fb addr=");
    com_print_hex64((uint64_t)(uintptr_t)dev->fb.addr);
    com_write_string(COM1_PORT, " w=");
    com_print_dec64(dev->fb.width);
    com_write_string(COM1_PORT, " h=");
    com_print_dec64(dev->fb.height);
    com_write_string(COM1_PORT, " pitch=");
    com_print_dec64(dev->fb.pitch);
    com_write_string(COM1_PORT, " bpp=");
    com_print_dec64(dev->fb.bpp);
    com_write_string(COM1_PORT, "\n");

    /* Copy the module's descriptor into our owned storage so we are not
     * dependent on the module's memory remaining valid. */
    gfx_copy_gpu_device(&g_active_gpu_storage, dev);
    g_active_gpu = &g_active_gpu_storage;

    /* Ensure SQRM_GPU_CAP_BLIT_BUF is set — we already verified blit_buffer
     * is non-NULL above, so the cap must reflect reality. */
    g_active_gpu->caps |= SQRM_GPU_CAP_BLIT_BUF;

    /* Some SQRM GPU modules only supply a kernel virtual address.
     * VGA_SetFrameBuffer() requires phys_addr and size_bytes; derive them if missing. */
    if (g_active_gpu->fb.phys_addr == 0) {
        g_active_gpu->fb.phys_addr =
            paging_virt_to_phys((uint64_t)(uintptr_t)g_active_gpu->fb.addr);
    }
    if (g_active_gpu->fb.size_bytes == 0 &&
        g_active_gpu->fb.pitch && g_active_gpu->fb.height) {
        uint64_t fb_size = (uint64_t)g_active_gpu->fb.pitch *
                           (uint64_t)g_active_gpu->fb.height;
        g_active_gpu->fb.size_bytes = (fb_size + 4095ULL) & ~4095ULL;
    }

    /* Passive linear framebuffers (no mode-set, nothing else programming the
     * device) are remapped write-combining. The default uncached mapping makes
     * every store its own bus transaction; WC lets the CPU burst whole cache
     * lines. Devices that do their own mode-setting keep the module's mapping
     * because they may touch the same memory through it. */
    if (!g_active_gpu->set_mode && !g_active_gpu->enumerate_modes &&
        g_active_gpu->fb.phys_addr && g_active_gpu->fb.size_bytes) {
        void *wc = ioremap_wc(g_active_gpu->fb.phys_addr, g_active_gpu->fb.size_bytes);
        if (wc) {
            g_active_gpu->fb.addr = wc;
            com_write_string(COM1_PORT, "[GFX] framebuffer remapped write-combining\n");
        }
    }

    /* Install flush hook BEFORE switching into graphics mode. */
    VGA_SetFlushHook(g_active_gpu->flush);
    VGA_SetFrameBuffer(&g_active_gpu->fb);

    g_have_gpu = 1;

    /* Capture which SQRM module registered this GPU (for MD64API/neofetch). */
    {
        const char *m = sqrm_get_current_module_name();
        if (!m) m = "";
        size_t i = 0;
        for (; i + 1 < sizeof(g_active_gpu_driver) && m[i]; i++)
            g_active_gpu_driver[i] = m[i];
        g_active_gpu_driver[i] = 0;
    }

    /* Debug: confirm whether this GPU driver supports mode enumeration. */
    com_write_string(COM1_PORT, "[GFX] enumerate_modes=");
    com_write_string(COM1_PORT, g_active_gpu->enumerate_modes ? "yes" : "no");
    com_write_string(COM1_PORT, "\n");

    /* Ensure the current console is visible at least once after registration. */
    VGA_ForceRedrawConsole();

    /* Draw bootscreen after the console redraw so it remains visible. */
    uint64_t mb2_ptr = mdinit_get_mb2_ptr();
    if (mb2_ptr) {
        (void)bootscreen_show((void*)(uintptr_t)mb2_ptr);
    }

    /* Force a full-screen flush for paravirtual GPUs like QXL. */
    VGA_FlushRect(0, 0, g_active_gpu->fb.width, g_active_gpu->fb.height);

    com_write_string(COM1_PORT, "[GFX] SQRM GPU registered framebuffer\n");
    return 0;
}

int gfx_have_sqrm_gpu(void) {
    return g_have_gpu;
}

const char *gfx_get_sqrm_gpu_driver_name(void) {
    if (!g_have_gpu) return "";
    return g_active_gpu_driver;
}

const sqrm_gpu_device_t *gfx_get_sqrm_gpu_device(void) {
    return g_have_gpu ? g_active_gpu : NULL;
}

const sqrm_gpu3d_ops_t *gfx_get_gpu3d_ops(void) {
    if (!g_have_gpu || !(g_active_gpu->caps & SQRM_GPU_CAP_3D_PIPELINE))
        return NULL;
    return &g_active_gpu->gpu3d;
}

uint32_t gfx_get_gpu_caps(void) {
    return g_have_gpu ? g_active_gpu->caps : 0;
}

const char *gfx_get_active_driver_name(void) {
    return gfx_get_sqrm_gpu_driver_name();
}

const char *gfx_get_active_gpu_name(void) {
    return gfx_get_sqrm_gpu_driver_name();
}