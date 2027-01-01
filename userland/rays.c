/* rays - fly around a ray-traced scene: mouse looks, WASD move, R/F up/down. */
#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"
#include "../include/moduos/kernel/events/events.h"
#include "rays_shaders.h"

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;
    gfx2d_t g;
    if (gfx2d_open(&g) != 0 || gfx2d_compute_supported(&g) != 1) {
        gpu3d_popup_report(&g, "Rays", "GPU compute is not available", 1);
        return 1;
    }
    gfx2d_info_t info;
    if (gfx2d_get_info(&g, &info) != 0) return 1;
    /* traced at half size, doubled on the way to the screen */
    int W = (int)info.width / 2, H = (int)info.height / 2;
    uint64_t gpu_ms = 0, copy_ms = 0, frames = 0;
    uint32_t sh, cb, pix, pitch, sp2, sf, ssz;
    void *cp, *pp, *sp;
    uint64_t surf;
    if (gfx2d_compute_shader_create(&g, cs_rays_umcs, sizeof(cs_rays_umcs), &sh) ||
        gfx2d_compute_constants_create(&g, 4096, &cb, &cp) ||
        gfx2d_compute_buffer_create(&g, W * H * 4, GFX2D_COMPUTE_DIRTY_TRACKED,
                                    &pix, &pp, NULL) ||
        gfx2d_alloc_surface(&g, W * 2, H * 2, &surf, &pitch) ||
        gfx2d_map_buf(&g, surf, &sp, &ssz, &sp2, &sf)) {
        printf("rays: setup failed\n");
        gfx2d_close(&g);
        return 1;
    }
    gfx2d_compute_dispatch_t d;
    memset(&d, 0, sizeof(d));
    d.shader = sh;
    d.groups_x = (W + 7) / 8; d.groups_y = (H + 7) / 8; d.groups_z = 1;
    d.storage[0].buffer = pix; d.storage[0].size = W * H * 4;
    d.storage[0].writable = 1;
    d.constants = cb; d.constants_size = 36;

    int efd = open("$/dev/input/event0", O_RDONLY | O_NONBLOCK, 0);
    char held[256] = { 0 };     /* by scancode: releases carry no ascii */
    float x = 0, y = 2, z = -7, sn = 0, co = 1, tilt = 0, tilt_c = 1;
    int quit = 0;
    while (!quit) {
        Event ev;
        int mdx = 0, mdy = 0;
        while (efd >= 0 && read(efd, &ev, sizeof(ev)) > 0) {
            if (ev.type == EVENT_MOUSE_MOVE) {
                mdx += ev.data.mouse.delta_x;
                mdy += ev.data.mouse.delta_y;
                continue;
            }
            uint8_t sc = ev.data.keyboard.scancode & 0xFF;
            if (ev.type == EVENT_KEY_PRESSED) {
                held[sc] = ev.data.keyboard.ascii;
                if (ev.data.keyboard.keycode == KEY_ESCAPE) quit = 1;
            } else if (ev.type == EVENT_KEY_RELEASED) {
                held[sc] = 0;
            }
        }
        int fwd = 0, side = 0, turn = 0, rise = 0;
        for (int i = 0; i < 256; i++) {
            char a = held[i];
            fwd  += (a == 'w') - (a == 's');
            side += (a == 'd') - (a == 'a');
            turn += (a == 'e') - (a == 'q');
            rise += (a == 'r') - (a == 'f');
        }
        float s = turn * 0.05f + mdx * 0.004f;
        if (s > 0.5f) s = 0.5f;
        if (s < -0.5f) s = -0.5f;
        {   /* rotate by about s radians without libm */
            float c = 1.0f - 0.5f * s * s;
            float ns = sn * c + co * s, nc = co * c - sn * s;
            float fix = 1.5f - 0.5f * (ns * ns + nc * nc);
            /* pitch from the mouse, clamped short of straight up/down */
            tilt -= mdy * 0.004f;
            if (tilt > 0.9f) tilt = 0.9f;
            if (tilt < -0.9f) tilt = -0.9f;
            __asm__("sqrtss %1, %0" : "=x"(tilt_c) : "x"(1.0f - tilt * tilt));
            sn = ns * fix; co = nc * fix;
        }
        x += (sn * (fwd > 0 ? 1 : fwd < 0 ? -1 : 0) + co * (side > 0 ? 1 : side < 0 ? -1 : 0)) * 0.15f;
        z += (co * (fwd > 0 ? 1 : fwd < 0 ? -1 : 0) - sn * (side > 0 ? 1 : side < 0 ? -1 : 0)) * 0.15f;
        y += (rise > 0 ? 0.1f : rise < 0 ? -0.1f : 0);
        if (y < 0.2f) y = 0.2f;

        float *u = (float *)cp;
        u[0] = x; u[1] = y; u[2] = z; u[3] = sn; u[4] = co;
        u[5] = tilt; u[6] = tilt_c; ((int *)cp)[7] = W; ((int *)cp)[8] = H;
        uint64_t t0 = time_ms();
        if (gfx2d_compute_run(&g, &d, 5000)) break;
        uint64_t t1 = time_ms();
        /* 8-byte stores: the libc memcpy goes a byte at a time when emulated */
        for (int row = 0; row < H * 2; row++) {
            const uint32_t *src = (const uint32_t *)pp + (row / 2) * W;
            uint64_t *dst = (uint64_t *)((char *)sp + (size_t)row * sp2);
            for (int i = 0; i < W; i++)
                dst[i] = src[i] * 0x100000001ull;
        }
        gfx2d_present_surface(&g, surf, 0, 0, 0, 0);
        gpu_ms += t1 - t0;
        copy_ms += time_ms() - t1;
        frames++;
    }
    if (efd >= 0) close(efd);
    gfx2d_close(&g);
    if (frames)
        printf("rays: per frame, GPU %llu ms, copy+present %llu ms (%llu frames)\n",
               (unsigned long long)(gpu_ms / frames),
               (unsigned long long)(copy_ms / frames), (unsigned long long)frames);
    return 0;
}