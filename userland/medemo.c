/* mdengine demo: WASD walk, mouse or arrows look, Space jump, Esc quit.
 * Collect the gold balls. Copy any part of this into mygame.c. */
#include "libc/libc.h"
#include "mdengine.h"

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;
    if (!me_init("mdengine demo")) return 1;

    me_body p = { 0, 0, -6, 0.8f, 1.8f, 0, 0 };
    float turn = 0, tilt = 0, spin = 0;
    float bx = 3, bz = 2, by = 0.8f;
    int score = 0;

    me_fog(30);
    me_model model;      /* put your own .obj here to see it in the game */
    me_load_obj(&model, "/ModuOS/shared/assets/model.obj");

    while (me_running()) {
        float dt = me_dt();
        turn += me_mouse_x() * 0.004f;
        tilt -= me_mouse_y() * 0.004f;
        if (tilt > 1.2f) tilt = 1.2f;
        if (tilt < -1.2f) tilt = -1.2f;
        if (me_key(ME_LEFT))  turn -= 2.0f * dt;
        if (me_key(ME_RIGHT)) turn += 2.0f * dt;

        float fx = me_sin(turn) * 5 * dt, fz = me_cos(turn) * 5 * dt, dx = 0, dz = 0;
        if (me_key('w')) { dx += fx; dz += fz; }
        if (me_key('s')) { dx -= fx; dz -= fz; }
        if (me_key('d')) { dx += fz; dz -= fx; }
        if (me_key('a')) { dx -= fz; dz += fx; }
        if (me_pressed(' ') && p.on_ground) { p.speed_y = 7; me_beep(330, 90, 30); }
        if (me_key(ME_ESC)) me_quit();
        me_body_move(&p, dx, dz);
        if (p.y < -20) { p.x = 0; p.y = 2; p.z = -6; p.speed_y = 0; }   /* fell off */

        if (me_hit(p.x, p.y + 0.9f, p.z, 0.8f, 1.8f, 0.8f,  bx, by, bz, 0.8f, 0.8f, 0.8f)) {
            score++;
            me_beep(880, 80, 40);
            me_beep(1320, 140, 25);
            bx = me_random(-8, 8);
            bz = me_random(-8, 8);
        }

        spin += dt;
        me_camera(p.x, p.y + 1.6f, p.z, turn, tilt);
        me_material(ME_GRASS);
        me_wall(0, -0.5f, 0, 20, 1, 20, ME_RGB(70, 160, 70));        /* floor */
        me_material(ME_BRICK);
        me_wall(-4, 0.5f, 2, 3, 1, 3, ME_RGB(180, 120, 70));         /* steps */
        me_wall(-4, 1.0f, 5, 3, 2, 3, ME_RGB(160, 100, 60));
        me_material(ME_WOOD);
        me_box_turned(5, 1.5f, 6, 2, 2, 2, spin, ME_RGB(200, 60, 60));
        me_material(ME_GLOW);
        me_sphere(bx, by, bz, 0.8f, ME_RGB(255, 210, 0));
        me_material(ME_PLAIN);
        me_draw_model(&model, 6, 0, -2, 1, spin, ME_RGB(200, 200, 220));

        me_text(10, 10, 2, ME_RGB(255, 255, 255), "SCORE:");
        me_number(120, 10, 2, ME_RGB(255, 210, 0), score);
        me_rect(318, 239, 4, 2, ME_RGB(255, 255, 255));              /* crosshair */
        me_rect(10, 450, 100, 10, ME_RGB(60, 60, 60));               /* bar */
        me_rect(10, 450, score * 10 > 100 ? 100 : score * 10, 10, ME_RGB(90, 220, 90));
        me_number(580, 450, 1, ME_RGB(255, 255, 255), me_fps());
        me_end_frame();
    }
    return 0;
}
