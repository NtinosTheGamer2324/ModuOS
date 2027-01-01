/* Your game. WASD walk, click then mouse to look (Tab frees it), Esc quits. Touch the yellow cube. */
#include "libc/libc.h"
#include "mdengine.h"

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;
    if (!me_init("My Game")) return 1;

    float x = 0, z = -6, turn = 0, tilt = 0;
    float coin_x = 2, coin_z = 3;
    int score = 0;

    while (me_running()) {
        float step = 4.0f * me_dt();

        /* look: mouse, or left/right arrows */
        turn += me_mouse_x() * 0.004f;
        tilt -= me_mouse_y() * 0.004f;
        if (tilt > 1.2f) tilt = 1.2f;
        if (tilt < -1.2f) tilt = -1.2f;
        if (me_key(ME_LEFT))  turn -= 2.0f * me_dt();
        if (me_key(ME_RIGHT)) turn += 2.0f * me_dt();

        /* walk */
        float fx = me_sin(turn) * step, fz = me_cos(turn) * step, dx = 0, dz = 0;
        if (me_key('w')) { dx += fx; dz += fz; }
        if (me_key('s')) { dx -= fx; dz -= fz; }
        if (me_key('d')) { dx += fz; dz -= fx; }
        if (me_key('a')) { dx -= fz; dz += fx; }
        me_move(&x, &z, dx, dz, 0.8f);
        if (me_key(ME_ESC)) me_quit();

        if (me_hit(x, 1, z, 1, 2, 1,  coin_x, 1, coin_z, 1, 1, 1)) {
            score++;
            coin_x = -coin_x;
            coin_z = (float)(score % 5) * 2 - 3;
        }

        me_camera(x, 1.5f, z, turn, tilt);
        me_cube(0, -0.5f, 0, 20, 1, 20, ME_RGB(70, 160, 70));      /* floor */
        me_wall(-4, 1, 3, 2, 2, 6, ME_RGB(200, 60, 60));
        me_wall(0, 1, 9, 12, 2, 1, ME_RGB(120, 120, 130));
        me_cube(coin_x, 1, coin_z, 0.6f, 0.6f, 0.6f, ME_RGB(255, 220, 0));

        me_text(10, 10, 2, ME_RGB(255, 255, 255), "SCORE:");
        me_text(10, 450, 1, ME_RGB(255, 255, 255), "FPS:");
        me_number(50, 450, 1, ME_RGB(255, 255, 255), me_fps());
        me_number(120, 10, 2, ME_RGB(255, 220, 0), score);
        me_end_frame();
    }
    return 0;
}
