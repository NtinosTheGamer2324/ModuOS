// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c, after rx6600_framebuffer.c.
 *
 * Hardware cursor on pipe 0. Register use follows Linux hubp2_cursor_set_*,
 * dpp3_set_cursor_attributes and dpp1_set_cursor_position.
 *
 * The cursor is blended before the scaler, so positions are framebuffer
 * coordinates at every resolution and the cursor scales with the picture.
 */

// DMU segment 2. HUBP side fetches the image, DPP (CNVC) side blends it.
#define RX6600_CUR_CONTROL          0x0678u
#define RX6600_CUR_ADDR             0x0679u
#define RX6600_CUR_ADDR_HIGH        0x067Au
#define RX6600_CUR_SIZE             0x067Bu
#define RX6600_CUR_POSITION         0x067Cu
#define RX6600_CUR_HOT_SPOT         0x067Du
#define RX6600_CUR_DST_OFFSET       0x067Fu
#define RX6600_CUR_SETTINGS         0x065Cu
#define RX6600_DPP_CUR_CONTROL      0x0CF1u
#define RX6600_DPP_CUR_SCALE_BIAS   0x0CF4u

#define RX6600_CUR_DIM              64u
#define RX6600_CUR_BYTES            (RX6600_CUR_DIM * RX6600_CUR_DIM * 4u)
// Free VRAM between the GART test (69 MiB) and the power table (96 MiB).
// RX6600_CUR_VRAM_OFFSET: see rx6600_vram.c
// Straight (not premultiplied) alpha, 64 pixel pitch, 8 lines per chunk.
#define RX6600_CUR_MODE             3u
#define RX6600_CUR_CONTROL_VALUE    ((RX6600_CUR_MODE << 8) | (3u << 24))
// Used to place the cursor fetch within a line.
#define RX6600_CUR_REF_KHZ          100000u     // DCHUB reference clock
#define RX6600_CUR_PIXEL_KHZ        148500u     // 1080p60, if EDID has no match

static struct {
    volatile uint32_t *pixels;  // two images, NULL if there is no cursor
    uint64_t mc;                // GPU address of the first one
    uint32_t active;
    uint32_t pixel_khz;
    int32_t x, y, hot_x, hot_y;
    int visible, loaded;
    volatile int lock;
} rx6600_cursor;

static int rx6600_cursor_lock(void) {
    for (uint32_t i = 0; i < 1000000u; i++) {
        if (!__sync_lock_test_and_set(&rx6600_cursor.lock, 1)) {
            return 0;
        }
        __asm__ volatile("pause" ::: "memory");
    }
    return -1;
}

static void rx6600_cursor_unlock(void) {
    __sync_lock_release(&rx6600_cursor.lock);
}

// Writes position and enable bits. The caller holds the cursor lock.
static void rx6600_cursor_apply(void) {
    int32_t x = rx6600_cursor.x, y = rx6600_cursor.y;
    int32_t hot_x = rx6600_cursor.hot_x, hot_y = rx6600_cursor.hot_y;
    int32_t left = x - hot_x, top = y - hot_y;
    int enable = rx6600_cursor.visible && rx6600_cursor.loaded &&
                 left < (int32_t)rx6600_gpu.fb.width &&
                 top < (int32_t)rx6600_gpu.fb.height &&
                 left > -(int32_t)RX6600_CUR_DIM &&
                 top > -(int32_t)RX6600_CUR_DIM;

    // The position registers are unsigned: as amdgpu does, move a negative
    // position into the hot spot.
    if (x < 0) { hot_x -= x; x = 0; }
    if (y < 0) { hot_y -= y; y = 0; }
    if (hot_x >= (int32_t)RX6600_CUR_DIM || hot_y >= (int32_t)RX6600_CUR_DIM) {
        enable = 0;
    }

    uint64_t offset = left > 0 ? (uint32_t)left : 0u;
    offset = offset * RX6600_CUR_REF_KHZ / rx6600_cursor.pixel_khz;
    offset = (offset << 19) / (rx6600_mode.hratio ? rx6600_mode.hratio
                                                  : 1u << 19);

    rx6600_mode_wr(RX6600_OTG0_UPDATE_LOCK, 1u);
    for (uint32_t i = 0; i < 1000u &&
         !((rx6600_mode_rd(RX6600_OTG0_UPDATE_LOCK) >> 8) & 1u); i++) {
    }
    if (enable) {
        rx6600_mode_wr(RX6600_CUR_POSITION,
                       ((uint32_t)x << 16) | (uint32_t)y);
        rx6600_mode_wr(RX6600_CUR_HOT_SPOT,
                       ((uint32_t)hot_x << 16) | (uint32_t)hot_y);
        rx6600_mode_wr(RX6600_CUR_DST_OFFSET, (uint32_t)offset & 0x1FFFu);
    }
    rx6600_mode_wr(RX6600_CUR_CONTROL,
                   RX6600_CUR_CONTROL_VALUE | (enable ? 1u : 0u));
    rx6600_mode_wr(RX6600_DPP_CUR_CONTROL,
                   (RX6600_CUR_MODE << 4) | (enable ? 1u : 0u));
    rx6600_mode_wr(RX6600_OTG0_UPDATE_LOCK, 0u);
}

static int rx6600_cursor_set_argb32(uint32_t w, uint32_t h,
                                    int32_t hot_x, int32_t hot_y,
                                    const uint32_t *argb) {
    if (!rx6600_cursor.pixels || !argb || !w || !h ||
        w > RX6600_CUR_DIM || h > RX6600_CUR_DIM || hot_x < 0 || hot_y < 0 ||
        (uint32_t)hot_x >= w || (uint32_t)hot_y >= h ||
        rx6600_cursor_lock() != 0) {
        return -1;
    }

    // Fill the image that is not on screen, then switch to it.
    uint32_t next = rx6600_cursor.active ^ 1u;
    volatile uint32_t *dst = rx6600_cursor.pixels +
                             next * (RX6600_CUR_BYTES / 4u);
    for (uint32_t y = 0; y < RX6600_CUR_DIM; y++) {
        for (uint32_t x = 0; x < RX6600_CUR_DIM; x++) {
            dst[y * RX6600_CUR_DIM + x] =
                (x < w && y < h) ? argb[y * w + x] : 0u;
        }
    }
    __asm__ volatile("sfence" ::: "memory");

    uint64_t mc = rx6600_cursor.mc + (uint64_t)next * RX6600_CUR_BYTES;
    rx6600_mode_wr(RX6600_CUR_ADDR_HIGH, (uint32_t)(mc >> 32));
    rx6600_mode_wr(RX6600_CUR_ADDR, (uint32_t)mc);
    rx6600_mode_wr(RX6600_CUR_SIZE, (RX6600_CUR_DIM << 16) | RX6600_CUR_DIM);
    rx6600_mode_wr(RX6600_CUR_SETTINGS, 3u << 8);
    rx6600_mode_wr(RX6600_DPP_CUR_SCALE_BIAS, 0x3C00u);     // scale 1.0

    rx6600_cursor.active = next;
    rx6600_cursor.hot_x = hot_x;
    rx6600_cursor.hot_y = hot_y;
    rx6600_cursor.loaded = 1;
    rx6600_cursor_apply();
    rx6600_cursor_unlock();

    rx6600_log_value("cursor set: hubp cntl: ",
                     rx6600_mode_rd(RX6600_HUBP_CNTL));
    return 0;
}

static int rx6600_cursor_move(int32_t x, int32_t y) {
    if (!rx6600_cursor.pixels || x < -16384 || x > 16383 ||
        y < -16384 || y > 16383 || rx6600_cursor_lock() != 0) {
        return -1;
    }
    rx6600_cursor.x = x;
    rx6600_cursor.y = y;
    rx6600_cursor_apply();
    rx6600_cursor_unlock();
    return 0;
}

static int rx6600_cursor_show(int visible) {
    if (!rx6600_cursor.pixels || rx6600_cursor_lock() != 0) {
        return -1;
    }
    rx6600_cursor.visible = visible != 0;
    rx6600_cursor_apply();
    rx6600_cursor_unlock();
    return 0;
}

// After a mode change: the visible area and the scale ratio are different.
static void rx6600_cursor_refresh(void) {
    if (rx6600_cursor.pixels && rx6600_cursor_lock() == 0) {
        rx6600_cursor_apply();
        rx6600_cursor_unlock();
    }
}

// Runs during module init (ioremap needs the boot CPU), before the GPU is
// registered, because the kernel copies the hooks at registration.
static void rx6600_cursor_init(uint64_t vram_bar, uint64_t bar_size) {
    uint64_t fb_offset = rx6600_mode.phys - vram_bar;
    uint64_t surface =
        ((uint64_t)(rx6600_mode_rd(RX6600_HUBP_ADDR_HIGH) & 0xFFFFu) << 32) |
        rx6600_mode_rd(RX6600_HUBP_ADDR);
    if (bar_size < RX6600_CUR_VRAM_OFFSET + 2u * RX6600_CUR_BYTES ||
        surface < fb_offset) {
        rx6600_log_string("[RX6600] no room for a hardware cursor\n");
        return;
    }
    rx6600_cursor.pixels = rx6600_map_fb(vram_bar + RX6600_CUR_VRAM_OFFSET,
                                         2u * RX6600_CUR_BYTES);
    if (!rx6600_cursor.pixels) {
        return;
    }
    rx6600_cursor.mc = surface - fb_offset + RX6600_CUR_VRAM_OFFSET;
    // The screen stays on the firmware's timing. Assume it is the monitor's
    // preferred mode when the size matches.
    rx6600_cursor.pixel_khz = RX6600_CUR_PIXEL_KHZ;
    for (uint32_t i = 0; i < rx6600_edid_mode_count; i++) {
        if (rx6600_edid_modes[i].preferred && rx6600_edid_modes[i].pixel_khz &&
            rx6600_edid_modes[i].width == rx6600_mode.native_w &&
            rx6600_edid_modes[i].height == rx6600_mode.native_h) {
            rx6600_cursor.pixel_khz = rx6600_edid_modes[i].pixel_khz;
            break;
        }
    }
    rx6600_log_value("cursor pixel kHz: ", rx6600_cursor.pixel_khz);
    rx6600_gpu.cursor_set_argb32 = rx6600_cursor_set_argb32;
    rx6600_gpu.cursor_move = rx6600_cursor_move;
    rx6600_gpu.cursor_show = rx6600_cursor_show;
    rx6600_gpu.caps |= SQRM_GPU_CAP_HW_CURSOR;
    rx6600_log_value("hardware cursor at: ", rx6600_cursor.mc);
    // Cursor fetch deadlines the firmware left behind, for troubleshooting.
    rx6600_log_value("cursor ttu cntl0: ", rx6600_mode_rd(0x0630u));
    rx6600_log_value("cursor ttu cntl1: ", rx6600_mode_rd(0x0631u));
}