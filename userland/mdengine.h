/* mdengine - tiny 3D engine for ModuOS/MDW */
#pragma once

#define ME_RGB(r, g, b) (((unsigned)(r) << 16) | ((unsigned)(g) << 8) | (unsigned)(b))

/* special keys; letters and digits are just 'w', '1', ... and space is ' ' */
enum { ME_UP = 128, ME_DOWN, ME_LEFT, ME_RIGHT, ME_ESC, ME_ENTER, ME_SHIFT, ME_TAB };

/* a player or enemy with gravity; x,z = centre, y = feet */
typedef struct {
    float x, y, z;
    float width, height;
    float speed_y;                        /* set to about 7 to jump */
    int   on_ground;
} me_body;

/* a 3D model loaded from a .obj file */
typedef struct { float *data; int count; } me_model;

/* surface patterns for me_material */
enum { ME_PLAIN, ME_BRICK, ME_GRASS, ME_WOOD, ME_CHECKER, ME_GLOW };

int   me_init(const char *title);         /* 1 = ok */
int   me_running(void);                   /* call as the loop condition */
void  me_end_frame(void);                 /* shows what you drew */
void  me_quit(void);

int   me_fps(void);                       /* frames drawn last second */
void  me_limit_fps(int max);              /* 0 = no limit (default) */
float me_dt(void);                        /* seconds since last frame */
int   me_key(int key);                    /* 1 while held down */

void  me_background(unsigned color);
/* turn = left/right, tilt = up/down, both in radians */
void  me_camera(float x, float y, float z, float turn, float tilt);
/* box centred at x,y,z with size sx,sy,sz */
void  me_cube(float x, float y, float z, float sx, float sy, float sz, unsigned color);

/* 1 if two boxes overlap: centre and size of each */
int   me_hit(float ax, float ay, float az, float asx, float asy, float asz,
             float bx, float by, float bz, float bsx, float bsy, float bsz);
/* a cube you can't walk through */
void  me_wall(float x, float y, float z, float sx, float sy, float sz, unsigned color);
/* move on the floor by dx,dz, sliding along walls; size = player width */
void  me_move(float *x, float *z, float dx, float dz, float size);

/* text on screen with the system .fnt font; x,y in pixels from the top left
 * (window is 640x480), scale 1 = the font's own size */
void  me_text(int x, int y, int scale, unsigned color, const char *s);
void  me_number(int x, int y, int scale, unsigned color, int value);

/* mouse: click the window to capture it, Tab frees it */
float me_mouse_x(void);                   /* movement since last frame, pixels */
float me_mouse_y(void);
int   me_click(void);                     /* 1 while left button is down */

float me_sin(float a);
float me_cos(float a);

int   me_pressed(int key);                /* 1 only on the frame it goes down */
float me_random(float lo, float hi);

void  me_box_turned(float x, float y, float z, float sx, float sy, float sz,
                    float turn, unsigned color);
void  me_sphere(float x, float y, float z, float size, unsigned color);
void  me_rect(int x, int y, int w, int h, unsigned color);      /* HUD box */

/* walk by dx,dz with gravity; stands on and bumps into anything made with
 * me_wall, so make your floor a me_wall too */
void  me_body_move(me_body *b, float dx, float dz);

void  me_material(int material);          /* pattern for shapes drawn after this */
void  me_fog(float distance);             /* fade into background; 0 = off */

int   me_load_obj(me_model *m, const char *path);      /* 1 = loaded */
void  me_draw_model(const me_model *m, float x, float y, float z, float scale,
                    float turn, unsigned color);

/* square-wave sound; volume 0..100. Needs audiod running. */
void  me_beep(int hz, int ms, int volume);
