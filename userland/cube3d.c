#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"

int md_main(long argc, char **argv)
{
    (void)argc;
    (void)argv;

    gfx2d_t gfx;
    gfx2d_info_t info;
    if (gfx2d_open(&gfx) != 0) {
        printf("cube3d: gfx2d_open failed\n");
        return 1;
    }
    if (gfx2d_get_info(&gfx, &info) != 0) {
        printf("cube3d: gfx2d_get_info failed\n");
        gfx2d_close(&gfx);
        return 1;
    }
    if (!(info.caps & (1u << 7))) {
        gpu3d_popup_report(&gfx, "Cube 3D", "display has no 3D pipeline", 0);
        gfx2d_close(&gfx);
        return 1;
    }

    printf("cube3d: spinning UMCS shader cube; press Ctrl+C to exit\n");
    float angle = 0.0f;
    uint64_t next_frame = time_ms();
    for (;;) {
        int rc = gfx2d_gpu3d_render_demo(&gfx, angle);
        if (rc != 0) {
            printf("cube3d: render failed (%d)\n", rc);
            gpu3d_popup_report(&gfx, "Cube 3D", "3D rendering failed", 0);
            gfx2d_close(&gfx);
            return 1;
        }

        angle += 0.06f;
        if (angle >= 6.2831853f)
            angle -= 6.2831853f;

        next_frame += 50;
        while (time_ms() < next_frame)
            yield();
        if (time_ms() > next_frame + 200)
            next_frame = time_ms();
    }
}
