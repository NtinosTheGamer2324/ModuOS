/* galaxy - two colliding galaxies with a black hole you steer. */
#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"
#include "../include/moduos/kernel/events/events.h"
#include "galaxy_shaders.h"

enum { N = 4096 };
static uint32_t rng = 0x2545F491u;
static float frand(void) {
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return (float)(rng & 0xFFFFFF) / 16777216.0f;
}
static float root(float v) {
    __asm__("sqrtss %0, %0" : "+x"(v));
    return v;
}

static void reset(float *b) {
    for (int i = 0; i < N; i++) {
        int g = i & 1;
        float side = g ? 1.0f : -1.0f, x = 0, y = 0, r2 = 0;
        if (i >= 2) {
            do {
                x = frand() * 8 - 4; y = frand() * 8 - 4; r2 = x * x + y * y;
            } while (r2 > 16 || r2 < 0.25f);
        }
        /* circular orbit around the own core; the galaxies counter-rotate */
        float k = i >= 2 ? root(40.0f / root(r2)) / root(r2) : 0;
        b[i * 4] = x + side * 5;
        b[i * 4 + 1] = y + side * 1.5f;
        b[i * 4 + 2] = -y * k * side - side;
        b[i * 4 + 3] = x * k * side;
    }
}

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;
    gfx2d_t g;
    if (gfx2d_open(&g) != 0 || gfx2d_compute_supported(&g) != 1) {
        gpu3d_popup_report(&g, "Galaxy", "GPU compute is not available", 1);
        return 1;
    }
    gfx2d_info_t info;
    if (gfx2d_get_info(&g, &info) != 0) return 1;
    int W = (int)info.width, H = (int)info.height;
    float scale = H / 18.0f;
    int mx = W / 2, my = H / 2, button = 0;
    uint32_t step, draw, sc, dc, body[2], heat, pix, pitch, sp2, sf, ssz;
    void *scp, *dcp, *bp[2], *hp, *pp, *sp;
    uint64_t surf;
    if (gfx2d_compute_shader_create(&g, cs_step_umcs, sizeof(cs_step_umcs), &step) ||
        gfx2d_compute_shader_create(&g, cs_draw_umcs, sizeof(cs_draw_umcs), &draw) ||
        gfx2d_compute_constants_create(&g, 4096, &sc, &scp) ||
        gfx2d_compute_constants_create(&g, 4096, &dc, &dcp) ||
        gfx2d_compute_buffer_create(&g, N * 16, 0, &body[0], &bp[0], NULL) ||
        gfx2d_compute_buffer_create(&g, N * 16, 0, &body[1], &bp[1], NULL) ||
        gfx2d_compute_buffer_create(&g, W * H * 4, GFX2D_COMPUTE_DIRTY_TRACKED,
                                    &heat, &hp, NULL) ||
        gfx2d_compute_buffer_create(&g, W * H * 4, GFX2D_COMPUTE_DIRTY_TRACKED,
                                    &pix, &pp, NULL) ||
        gfx2d_alloc_surface(&g, W, H, &surf, &pitch) ||
        gfx2d_map_buf(&g, surf, &sp, &ssz, &sp2, &sf)) {
        printf("galaxy: setup failed\n");
        gfx2d_close(&g);
        return 1;
    }
    reset((float *)bp[0]);

    int efd = open("$/dev/input/event0", O_RDONLY | O_NONBLOCK, 0);
    float hx = 0, hy = 0;
    int cur = 0, quit = 0, on = 0, up = 0, down = 0, left = 0, right = 0;
    while (!quit) {
        Event ev;
        while (efd >= 0 && read(efd, &ev, sizeof(ev)) > 0) {
            if (ev.type == EVENT_KEY_PRESSED || ev.type == EVENT_KEY_RELEASED) {
                int d = ev.type == EVENT_KEY_PRESSED;
                char a = ev.data.keyboard.ascii;
                if (ev.data.keyboard.keycode == KEY_ESCAPE) quit = 1;
                if (a == 'w') up = d;
                if (a == 's') down = d;
                if (a == 'a') left = d;
                if (a == 'd') right = d;
                /* releases may carry no ascii: stop all movement */
                if (!d && !a) up = down = left = right = 0;
                if (d && a == ' ') on = !on;
                if (d && a == 'r') reset((float *)bp[cur]);
            } else if (ev.type == EVENT_MOUSE_MOVE) {
                mx += ev.data.mouse.delta_x;
                my += ev.data.mouse.delta_y;
            } else if (ev.type == EVENT_MOUSE_BUTTON) {
                button = ev.data.mouse.buttons & 1;
            }
        }
        mx += (right - left) * 8;
        my += (down - up) * 8;
        if (mx < 0) mx = 0;
        if (mx >= W) mx = W - 1;
        if (my < 0) my = 0;
        if (my >= H) my = H - 1;
        hx = (mx - W / 2) / scale;
        hy = (my - H / 2) / scale;

        gfx2d_compute_dispatch_t d;
        memset(&d, 0, sizeof(d));
        float *u = (float *)scp;
        ((int *)scp)[0] = N; u[1] = hx; u[2] = hy; u[3] = (on || button) ? 80.0f : 0.0f;
        d.shader = step; d.groups_x = N / 64; d.groups_y = d.groups_z = 1;
        d.storage[0].buffer = body[cur];  d.storage[0].size = N * 16;
        d.storage[1].buffer = body[!cur]; d.storage[1].size = N * 16;
        d.storage[1].writable = 1;
        d.constants = sc; d.constants_size = 16;
        if (gfx2d_compute_run(&g, &d, 5000)) break;
        cur = !cur;

        d.shader = draw; d.constants = dc; d.constants_size = 20;
        ((int *)dcp)[2] = W; ((int *)dcp)[3] = H; ((float *)dcp)[4] = scale;
        d.storage[0].buffer = body[cur];
        d.storage[1].buffer = heat; d.storage[1].size = W * H * 4;
        d.storage[2].buffer = pix;  d.storage[2].size = W * H * 4;
        ((int *)dcp)[0] = N; ((int *)dcp)[1] = 1;
        if (gfx2d_compute_run(&g, &d, 5000)) break;
        d.storage[2].writable = 1;
        d.groups_x = (W * H + 63) / 64;
        ((int *)dcp)[0] = W * H; ((int *)dcp)[1] = 0;
        if (gfx2d_compute_run(&g, &d, 5000)) break;

        for (int y = 0; y < H; y++)
            memcpy((char *)sp + (size_t)y * sp2, (uint32_t *)pp + y * W, W * 4);
        for (int k = -8; k <= 8; k++) {     /* cursor */
            if (mx + k >= 0 && mx + k < W)
                ((uint32_t *)((char *)sp + (size_t)my * sp2))[mx + k] = 0xFFFFFFFFu;
            if (my + k >= 0 && my + k < H)
                ((uint32_t *)((char *)sp + (size_t)(my + k) * sp2))[mx] = 0xFFFFFFFFu;
        }
        gfx2d_present_surface(&g, surf, 0, 0, 0, 0);
    }
    if (efd >= 0) close(efd);
    gfx2d_close(&g);
    return 0;
}
