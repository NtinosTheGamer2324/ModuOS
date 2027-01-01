/*
 * mdtaskbar.c — bottom-of-screen taskbar + Start menu for ModuOS.
 *
 * A chrome-less WM_FLAG_DOCK window pinned to WM_DOCK_EDGE_BOTTOM. Polls
 * wm_list_windows() every tick and draws one button per live, non-dock
 * window. Click a button:
 *   - if that window isn't focused -> wm_focus() (also un-minimizes it)
 *   - if it IS already the focused window -> wm_minimize() it (click-to-hide,
 *     same convention as most taskbars)
 * The focused window's button is drawn highlighted; a minimized window's
 * button is drawn dimmed so you can tell at a glance what's hidden.
 *
 * Start button (far left of the bar): click it to open the Start menu, click
 * it again to close it. The menu is a second window owned by THIS process, a
 * WM_FLAG_POPUP (see wm_protocol.h) that mdw places directly above the bar:
 *   - a list of programs (only the ones that actually exist on disk),
 *   - Shut down / Restart at the bottom.
 * Mouse: hover highlights, click launches. Keyboard: Up/Down to move,
 * Enter to launch, Esc to close. Clicking anywhere outside the menu closes
 * it -- mdw does that itself (popups are light-dismissed), we just notice on
 * the next poll that our popup is gone.
 *
 * Programs are launched exactly the way mdrun/mddesktop do it: fork() +
 * execve(path). To add or remove an entry, edit k_apps[] below.
 *
 * No special-cased mdw support beyond the generic WM_FLAG_POPUP -- same
 * wm_protocol.h any other client uses.
 */

#include "libc/libc.h"
#include "libc/string.h"
#include "lib_fnt.h"
#include "wm_protocol.h"
#include <stdint.h>

#define FONT_PRIMARY  "/ModuOS/shared/assets/fonts/Terminus.fnt"
#define FONT_FALLBACK "/ModuOS/shared/assets/fonts/Unicode.fnt"

#define BAR_H       32
#define PAD         6
#define BTN_GAP     4
#define BTN_MIN_W   90
#define BTN_MAX_W   180
#define POLL_MS     150   /* window list doesn't need per-frame freshness */
#define TICK_MS     16

#define START_W     78    /* the Start button on the left end of the bar */

/* Start menu geometry */
#define MENU_W        240
#define MENU_HDR_H    38
#define MENU_ITEM_H   28
#define MENU_SEP_H    9
#define MENU_STATUS_H 20
#define MENU_PAD_BOT  4
#define MENU_MAX_ITEMS 24

#define C_BG          0xFF14171Du
#define C_BTN         0xFF262C38u
#define C_BTN_HOVER   0xFF323A4Au
#define C_BTN_FOCUSED 0xFF3B5B8Cu
#define C_BTN_MIN     0xFF1B1F27u
#define C_TEXT        0xFFDCE2EEu
#define C_TEXT_DIM    0xFF7A8194u
#define C_EDGE        0xFF3A4152u
#define C_ACCENT      0xFF6FB2FFu

#define C_MENU_BG     0xFF1B1F27u
#define C_MENU_HDR    0xFF222836u
#define C_MENU_SEL    0xFF2D4670u
#define C_DANGER      0xFFE0483Fu
#define C_WARN        0xFFE0B13Fu

/* ModuOS squirrel logo colours */
#define C_SQ_TAIL     0xFFC46830u
#define C_SQ_SHINE    0xFFF0A456u
#define C_SQ_FUR      0xFFE0843Cu
#define C_SQ_CHEST    0xFFFADEB4u
#define C_SQ_EYE      0xFF14171Du
#define C_SQ_NUT      0xFFE2B45Cu
#define C_SQ_CAP      0xFF8C5C34u

/* -- Start menu program list ------------------------------------------
 * Edit this table to change what the menu offers. Entries whose file
 * doesn't exist are left out when the menu opens, so it's safe to list
 * things that only some installs have. Paths must be .sqr executables. */
typedef struct { const char *label; const char *path; } app_def_t;
static const app_def_t k_apps[] = {
    { "File Manager",      "/Apps/mdfm.sqr"        },
    { "Terminal",          "/Apps/mdterm.sqr"      },
    { "Text Editor",       "/Apps/mdedit.sqr"      },
    { "System Info",       "/Apps/mdinfo.sqr"      },
    { "Partition Manager", "/Apps/mdparted_gui.sqr"},
    { "Run...",            "/Apps/mdrun.sqr",      },
    { "Lock",              "/Apps/mdlock.sqr"      }
};
#define K_APPS_N ((int)(sizeof(k_apps) / sizeof(k_apps[0])))

/* power device actions, same values power.c uses */
#define POWER_SHUTDOWN 0
#define POWER_REBOOT   1

/* -- drawing surfaces ---------------------------------------------------
 * The bar and the menu are two separate windows with separate buffers, so
 * every drawing helper takes the surface it's drawing into. */
typedef struct {
    uint32_t *buf;
    int       w, h;   /* also the row stride: both buffers are exactly w*h*4 */
} surf_t;

static surf_t       g_bar;
static surf_t       g_menu;
static fnt_font_t  *g_font;

static wm_shm_t    *g_mb;
static int          g_bar_win_id = -1;
static int          g_bar_y = -1;       /* screen y of the bar, from wm_list_windows */

static wm_win_info_t g_wins[WM_MAX_WINDOWS];
static int            g_win_count = 0;

typedef struct { int x, y, w, h; int win_id; } tbtn_t;
static tbtn_t g_btns[WM_MAX_WINDOWS];
static int    g_btn_count = 0;

static int hover_btn   = -1;
static int hover_start = 0;
static int start_down  = 0;   /* left button went down on the Start button */
static int dirty = 1;
static int quit = 0;

/* -- Start menu state -------------------------------------------------- */
enum { IT_APP = 0, IT_SHUTDOWN, IT_RESTART };
typedef struct { int kind; const char *label; const char *path; int y, h; } mitem_t;

static mitem_t g_items[MENU_MAX_ITEMS];
static int     g_nitems = 0;
static int     g_sep_y = 0, g_status_y = 0, g_menu_h = 0;

static int     g_menu_win = -1;        /* popup win_id, -1 = menu closed */
static uint64_t g_menu_shm_size = 0, g_menu_key_size = 0, g_menu_mouse_size = 0;
static wm_key_ring_t   *g_menu_keys = NULL;
static wm_mouse_ring_t *g_menu_mice = NULL;
static int     g_sel = -1;             /* highlighted item (mouse hover or keyboard) */
static int     g_press_item = -1;      /* item the left button went down on */
static int     menu_dirty = 0;
static char    g_menu_msg[48];

static fnt_font_t *try_load_font(const char *path) {
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return NULL;
    long fsz = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    fnt_font_t *out = NULL;
    if (fsz > 0 && fsz < 4 * 1024 * 1024) {
        void *data = malloc((size_t)fsz);
        if (data) {
            size_t got = 0;
            while (got < (size_t)fsz) {
                ssize_t r = read(fd, (uint8_t *)data + got, (size_t)fsz - got);
                if (r <= 0) break;
                got += (size_t)r;
            }
            if (got == (size_t)fsz) out = fnt_load_font(data, got);
            free(data);
        }
    }
    close(fd);
    return out;
}

static void fill_rect(surf_t *s, int x, int y, int w, int h, uint32_t col) {
    int x1 = x + w, y1 = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > s->w) x1 = s->w;
    if (y1 > s->h) y1 = s->h;
    for (int yy = y; yy < y1; yy++)
        for (int xx = x; xx < x1; xx++)
            s->buf[(size_t)yy * s->w + xx] = col;
}

static void frame_rect(surf_t *s, int x, int y, int w, int h, uint32_t col) {
    fill_rect(s, x, y, w, 1, col);
    fill_rect(s, x, y + h - 1, w, 1, col);
    fill_rect(s, x, y, 1, h, col);
    fill_rect(s, x + w - 1, y, 1, h, col);
}

static int text_w(const char *s) {
    if (!g_font || !s) return 0;
    int w = 0;
    while (*s) { fnt_glyph_t *gl = fnt_get_glyph(g_font, (uint32_t)(unsigned char)*s); if (gl) w += gl->width; s++; }
    return w;
}

/* Height of the pixels text actually occupies, for vertical centering. */
static int text_h(void) {
    if (!g_font) return 8;
    fnt_glyph_t *gl = fnt_get_glyph(g_font, (uint32_t)'H');
    return (gl && gl->bitmap_height > 0) ? (int)gl->bitmap_height : 8;
}

static void draw_text(surf_t *sf, int x, int y, const char *s, uint32_t col) {
    if (!g_font || !s) return;
    int cx = x;
    while (*s) {
        fnt_glyph_t *gl = fnt_get_glyph(g_font, (uint32_t)(unsigned char)*s);
        if (gl) {
            for (int dy = 0; dy < gl->bitmap_height; dy++)
                for (int dx = 0; dx < gl->bitmap_width; dx++)
                    if (fnt_get_pixel(gl, dx, dy)) {
                        int px = cx + dx, py = y + dy;
                        if (px >= 0 && px < sf->w && py >= 0 && py < sf->h)
                            sf->buf[(size_t)py * sf->w + px] = col;
                    }
            cx += gl->width;
        }
        s++;
    }
}

/* Truncate s in-place-ish into out (cap incl NUL) so it fits max_w px,
 * appending ".." if it had to cut. */
static void fit_label(const char *s, char *out, int cap, int max_w) {
    int n = 0;
    while (s[n] && n < cap - 1) n++;
    int i;
    for (i = 0; i <= n; i++) { out[i] = i < n ? s[i] : '\0'; }
    out[n] = '\0';
    if (text_w(out) <= max_w) return;

    /* binary-ish shrink: chop from the end until "label.." fits */
    int len = n;
    while (len > 0) {
        out[len] = '\0';
        char tmp[64];
        int tn = 0;
        while (out[tn] && tn < (int)sizeof(tmp) - 3) { tmp[tn] = out[tn]; tn++; }
        tmp[tn] = '.'; tmp[tn+1] = '.'; tmp[tn+2] = '\0';
        if (text_w(tmp) <= max_w || len == 1) {
            int i2 = 0;
            while (tmp[i2] && i2 < cap - 1) { out[i2] = tmp[i2]; i2++; }
            out[i2] = '\0';
            return;
        }
        len--;
    }
}

static void sset(char *d, int cap, const char *s) {
    int n = 0;
    while (s && *s && n < cap - 1) d[n++] = *s++;
    d[n] = 0;
}

/* The ModuOS squirrel (with acorn), 16x16 pixel art. Each character is one
 * pixel, '.' is transparent. Edit the picture right here. */
#define LOGO_SZ 16
static const char k_logo[LOGO_SZ][LOGO_SZ + 1] = {
    "..TTTT..........",
    ".TTHHTT.........",
    "TTHHHHTT..B.....",
    "TTHHTTTT..BB....",
    "TTHHTTTT.BBBB...",
    "TTHHTT...BBEBB..",
    "TTHHTT...BBBBBB.",
    "TTHHTT...BBBBB..",
    "TTHHTTT..BBB....",
    ".TTHHTT.BBCCB...",
    ".TTHHTTBBCCCKKK.",
    "..TTHTTBBCCBNNN.",
    "..TTTTBBBBCCNNN.",
    "...TTTBBBBCC.N..",
    "....TTBBBBB.....",
    "......BBBBBBB...",
};

static void draw_logo(surf_t *s, int x, int y) {
    for (int row = 0; row < LOGO_SZ; row++) {
        for (int col = 0; col < LOGO_SZ; col++) {
            uint32_t c;
            switch (k_logo[row][col]) {
            case 'T': c = C_SQ_TAIL;  break;
            case 'H': c = C_SQ_SHINE; break;
            case 'B': c = C_SQ_FUR;   break;
            case 'C': c = C_SQ_CHEST; break;
            case 'E': c = C_SQ_EYE;   break;
            case 'N': c = C_SQ_NUT;   break;
            case 'K': c = C_SQ_CAP;   break;
            default:  continue;
            }
            fill_rect(s, x + col, y + row, 1, 1, c);
        }
    }
}

/* ======================================================================
 * Taskbar (the dock window)
 * ==================================================================== */

static int g_btn_x0 = 0; /* first x a window button may start at (right of Start) */

static void layout_buttons(void) {
    g_btn_count = 0;
    int x = g_btn_x0;
    for (int i = 0; i < g_win_count; i++) {
        if (g_wins[i].is_dock) continue; /* never show dock/taskbar windows themselves */
        if (g_wins[i].is_desktop) continue; /* the desktop background isn't a taskbar entry either */
        if (g_wins[i].is_popup) continue; /* the Start menu isn't a taskbar entry */
        if (g_btn_count >= WM_MAX_WINDOWS) break;

        int w = text_w(g_wins[i].title) + 20;
        if (w < BTN_MIN_W) w = BTN_MIN_W;
        if (w > BTN_MAX_W) w = BTN_MAX_W;
        if (x + w > g_bar.w - PAD) w = g_bar.w - PAD - x;
        if (w <= 0) break;

        tbtn_t *b = &g_btns[g_btn_count++];
        b->x = x; b->y = PAD / 2; b->w = w; b->h = BAR_H - PAD;
        b->win_id = g_wins[i].win_id;

        x += w + BTN_GAP;
    }
}

static wm_win_info_t *find_win(int win_id) {
    for (int i = 0; i < g_win_count; i++)
        if (g_wins[i].win_id == win_id) return &g_wins[i];
    return NULL;
}

static void render_bar(void) {
    surf_t *s = &g_bar;
    fill_rect(s, 0, 0, s->w, s->h, C_BG);
    fill_rect(s, 0, 0, s->w, 1, C_EDGE);

    /* Start button */
    {
        int bx = PAD, by = PAD / 2, bw = START_W, bh = BAR_H - PAD;
        int open = (g_menu_win >= 0);
        uint32_t bg = open ? C_BTN_FOCUSED : (hover_start ? C_BTN_HOVER : C_BTN);
        fill_rect(s, bx, by, bw, bh, bg);
        frame_rect(s, bx, by, bw, bh, (open || hover_start) ? C_ACCENT : C_EDGE);
        draw_logo(s, bx + 7, by + (bh - LOGO_SZ) / 2);
        draw_text(s, bx + 7 + LOGO_SZ + 7, by + (bh - text_h()) / 2, "Start", C_TEXT);
    }
    /* thin divider between Start and the window buttons */
    fill_rect(s, g_btn_x0 - BTN_GAP - 1, PAD, 1, BAR_H - 2 * PAD + 1, C_EDGE);

    for (int i = 0; i < g_btn_count; i++) {
        tbtn_t *b = &g_btns[i];
        wm_win_info_t *w = find_win(b->win_id);
        if (!w) continue;

        int is_min = (w->state == WM_STATE_MINIMIZED);
        int is_hot = (hover_btn == i);

        uint32_t bg = is_min ? C_BTN_MIN : (w->focused ? C_BTN_FOCUSED : (is_hot ? C_BTN_HOVER : C_BTN));
        fill_rect(s, b->x, b->y, b->w, b->h, bg);
        frame_rect(s, b->x, b->y, b->w, b->h, is_hot ? C_ACCENT : C_EDGE);

        char label[64];
        fit_label(w->title[0] ? w->title : "(untitled)", label, sizeof(label), b->w - 12);
        uint32_t tcol = is_min ? C_TEXT_DIM : C_TEXT;
        draw_text(s, b->x + 6, b->y + (b->h - text_h()) / 2, label, tcol);
    }
}

static int hit_button(int x, int y) {
    for (int i = 0; i < g_btn_count; i++) {
        tbtn_t *b = &g_btns[i];
        if (x >= b->x && x < b->x + b->w && y >= b->y && y < b->y + b->h) return i;
    }
    return -1;
}

static int hit_start(int x, int y) {
    return x >= PAD && x < PAD + START_W && y >= PAD / 2 && y < PAD / 2 + (BAR_H - PAD);
}

/* ======================================================================
 * Start menu (the popup window)
 * ==================================================================== */

static int file_exists(const char *path) {
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

/* Rebuild the item list and menu height. Called every time the menu opens,
 * so programs installed since the last open show up. */
static void menu_build(void) {
    g_nitems = 0;
    int y = MENU_HDR_H;

    for (int i = 0; i < K_APPS_N && g_nitems < MENU_MAX_ITEMS - 2; i++) {
        if (!file_exists(k_apps[i].path)) continue;
        mitem_t *it = &g_items[g_nitems++];
        it->kind = IT_APP; it->label = k_apps[i].label; it->path = k_apps[i].path;
        it->y = y; it->h = MENU_ITEM_H;
        y += MENU_ITEM_H;
    }

    g_sep_y = y;
    y += MENU_SEP_H;

    mitem_t *sd = &g_items[g_nitems++];
    sd->kind = IT_SHUTDOWN; sd->label = "Shut down"; sd->path = NULL; sd->y = y; sd->h = MENU_ITEM_H;
    y += MENU_ITEM_H;
    mitem_t *rb = &g_items[g_nitems++];
    rb->kind = IT_RESTART; rb->label = "Restart"; rb->path = NULL; rb->y = y; rb->h = MENU_ITEM_H;
    y += MENU_ITEM_H;

    g_status_y = y;
    y += MENU_STATUS_H + MENU_PAD_BOT;
    g_menu_h = y;
}

static void render_menu(void) {
    surf_t *s = &g_menu;
    if (!s->buf) return;

    fill_rect(s, 0, 0, s->w, s->h, C_MENU_BG);

    /* header */
    fill_rect(s, 1, 1, s->w - 2, MENU_HDR_H - 1, C_MENU_HDR);
    fill_rect(s, 1, MENU_HDR_H - 1, s->w - 2, 1, C_EDGE);
    draw_logo(s, 12, (MENU_HDR_H - LOGO_SZ) / 2);
    draw_text(s, 12 + LOGO_SZ + 9, (MENU_HDR_H - text_h()) / 2 + 1, "ModuOS", C_ACCENT);

    for (int i = 0; i < g_nitems; i++) {
        mitem_t *it = &g_items[i];
        int sel = (i == g_sel);
        int danger = (it->kind == IT_SHUTDOWN || it->kind == IT_RESTART);
        if (sel) {
            fill_rect(s, 1, it->y, s->w - 2, it->h, C_MENU_SEL);
            fill_rect(s, 1, it->y, 3, it->h, danger ? C_DANGER : C_ACCENT);
        }
        draw_text(s, 18, it->y + (it->h - text_h()) / 2, it->label, C_TEXT);
    }

    /* separator above the power section */
    fill_rect(s, 10, g_sep_y + MENU_SEP_H / 2, s->w - 20, 1, C_EDGE);

    /* status line (errors from Shut down / Restart) */
    if (g_menu_msg[0]) {
        char line[48];
        fit_label(g_menu_msg, line, sizeof(line), s->w - 20);
        draw_text(s, 10, g_status_y + (MENU_STATUS_H - text_h()) / 2, line, C_WARN);
    }

    frame_rect(s, 0, 0, s->w, s->h, C_EDGE);
}

static int menu_hit_item(int x, int y) {
    if (x < 1 || x >= g_menu.w - 1) return -1;
    for (int i = 0; i < g_nitems; i++)
        if (y >= g_items[i].y && y < g_items[i].y + g_items[i].h) return i;
    return -1;
}

/* Tear down our side of the menu. notify_mdw=1 asks mdw to close the popup
 * (we're closing it); 0 means mdw already did (click-away) or we only need
 * to drop our local state. */
static void menu_close(int notify_mdw) {
    if (g_menu_win < 0) return;

    if (notify_mdw && g_mb) {
        wm_request_t req; memset(&req, 0, sizeof(req));
        req.cmd = WM_CMD_CLOSE; req.win_id = g_menu_win;
        wm_response_t resp;
        wm_ipc_call(g_mb, &req, &resp, 3000);
    }

    if (g_menu.buf)   munmap(g_menu.buf, (size_t)g_menu_shm_size);
    if (g_menu_keys)  munmap(g_menu_keys, (size_t)g_menu_key_size);
    if (g_menu_mice)  munmap(g_menu_mice, (size_t)g_menu_mouse_size);
    g_menu.buf = NULL; g_menu_keys = NULL; g_menu_mice = NULL;

    g_menu_win = -1;
    g_sel = -1; g_press_item = -1;
    menu_dirty = 0;
    dirty = 1; /* Start button un-highlights */
}

static void menu_open(void) {
    if (g_menu_win >= 0) return;

    /* Need to know where the bar sits on screen to put the menu right above
     * it; refresh from mdw rather than trusting a possibly-stale poll. */
    int n = wm_list_windows(g_mb, g_wins);
    if (n >= 0) {
        g_win_count = n;
        wm_win_info_t *me = find_win(g_bar_win_id);
        if (me) g_bar_y = me->y;
    }
    if (g_bar_y < 0) return;

    menu_build();
    g_menu_msg[0] = '\0';

    wm_response_t r;
    if (wm_popup_create(g_mb, "Start", 0, g_bar_y - g_menu_h, MENU_W, g_menu_h,
                        g_bar_win_id, (uint32_t)getpid(), &r) != 0 || !r.success)
        return;

    int shmfd = shm_open(r.shm_name, O_RDWR, 0, 0);
    void *pix = MAP_FAILED;
    if (shmfd >= 0) pix = mmap(NULL, (size_t)r.shm_size, PROT_R | PROT_W, MAP_SHARED, shmfd);

    void *keys = MAP_FAILED, *mice = MAP_FAILED;
    int keyfd = shm_open(r.key_shm_name, O_RDWR, 0, 0);
    if (keyfd >= 0) keys = mmap(NULL, (size_t)r.key_shm_size, PROT_R | PROT_W, MAP_SHARED, keyfd);
    int msfd = shm_open(r.mouse_shm_name, O_RDWR, 0, 0);
    if (msfd >= 0) mice = mmap(NULL, (size_t)r.mouse_shm_size, PROT_R | PROT_W, MAP_SHARED, msfd);

    if (pix == MAP_FAILED || keys == MAP_FAILED || mice == MAP_FAILED) {
        /* A menu we can't click or type into is worse than none. */
        if (pix  != MAP_FAILED) munmap(pix,  (size_t)r.shm_size);
        if (keys != MAP_FAILED) munmap(keys, (size_t)r.key_shm_size);
        if (mice != MAP_FAILED) munmap(mice, (size_t)r.mouse_shm_size);
        wm_request_t req; memset(&req, 0, sizeof(req));
        req.cmd = WM_CMD_CLOSE; req.win_id = r.win_id;
        wm_response_t resp;
        wm_ipc_call(g_mb, &req, &resp, 3000);
        return;
    }

    g_menu.buf = (uint32_t *)pix; g_menu.w = MENU_W; g_menu.h = g_menu_h;
    g_menu_keys = (wm_key_ring_t *)keys;
    g_menu_mice = (wm_mouse_ring_t *)mice;
    g_menu_shm_size = r.shm_size;
    g_menu_key_size = r.key_shm_size;
    g_menu_mouse_size = r.mouse_shm_size;
    g_menu_win = r.win_id;
    g_sel = -1; g_press_item = -1;

    render_menu();
    wm_damage(g_mb, g_menu_win, 0, 0, MENU_W, g_menu_h);
    menu_dirty = 0;
    dirty = 1; /* Start button highlights */
}

static void menu_toggle(void) {
    if (g_menu_win >= 0) menu_close(1);
    else menu_open();
}

/* -- launching / power ----------------------------------------------- */

static void launch(const char *path) {
    int pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        char *argv[2]; argv[0] = (char *)path; argv[1] = NULL;
        execve(path, argv, NULL);
        exit(1); /* only reached if execve failed */
    }
}

/* Same device + rule as power.c: root only. Returns NULL on success (the
 * machine is going down), or a short message for the menu's status line. */
static const char *do_power(int action) {
    if (!(capget() & CAP_POWER)) return "You are not allowed to power off.";
    int fd = open("$/dev/power", O_RDWR, 0);
    if (fd < 0) return "Power device unavailable.";
    int r = invoke(fd, &action, sizeof(action), NULL, 0);
    close(fd);
    if (r < 0) return "Power operation failed.";
    return NULL;
}

static void menu_activate(int idx) {
    if (idx < 0 || idx >= g_nitems) return;
    mitem_t *it = &g_items[idx];

    if (it->kind == IT_APP) {
        launch(it->path);
        menu_close(1);
        return;
    }

    const char *err = do_power(it->kind == IT_SHUTDOWN ? POWER_SHUTDOWN : POWER_REBOOT);
    if (err) {
        sset(g_menu_msg, sizeof(g_menu_msg), err);
        menu_dirty = 1;
    } else {
        menu_close(1);
    }
}

/* -- menu input -------------------------------------------------------- */

static void menu_handle_mouse(const wm_mouse_event_t *m) {
    if (m->type == WM_MOUSE_LEAVE) {
        if (g_sel != -1) menu_dirty = 1;
        g_sel = -1;
        return;
    }

    int idx = menu_hit_item(m->x, m->y);
    if (idx != g_sel) { g_sel = idx; menu_dirty = 1; }

    if (m->type == WM_MOUSE_DOWN && (m->changed & WM_MBTN_LEFT)) {
        g_press_item = idx;
        return;
    }
    if (m->type == WM_MOUSE_UP && (m->changed & WM_MBTN_LEFT)) {
        int pressed = g_press_item;
        g_press_item = -1;
        if (idx >= 0 && idx == pressed) menu_activate(idx);
    }
}

static void menu_handle_key(const KeyboardEventData *k) {
    char c = (char)k->ascii;

    if (k->keycode == KEY_ESCAPE || c == 27) { menu_close(1); return; }

    if (k->keycode == KEY_ARROW_DOWN) {
        g_sel = (g_sel < 0 || g_sel + 1 >= g_nitems) ? 0 : g_sel + 1;
        menu_dirty = 1;
        return;
    }
    if (k->keycode == KEY_ARROW_UP) {
        g_sel = (g_sel <= 0) ? g_nitems - 1 : g_sel - 1;
        menu_dirty = 1;
        return;
    }
    if (k->keycode == KEY_ENTER || c == '\n' || c == '\r') {
        if (g_sel >= 0) menu_activate(g_sel);
        return;
    }
}

/* -- bar input --------------------------------------------------------- */

static void handle_bar_mouse(wm_shm_t *mb, const wm_mouse_event_t *m) {
    if (m->type == WM_MOUSE_LEAVE) {
        if (hover_btn != -1 || hover_start) dirty = 1;
        hover_btn = -1;
        hover_start = 0;
        return;
    }

    int hs = hit_start(m->x, m->y);
    int hb = hs ? -1 : hit_button(m->x, m->y);
    if (hb != hover_btn || hs != hover_start) { hover_btn = hb; hover_start = hs; dirty = 1; }

    if (m->type == WM_MOUSE_DOWN && (m->changed & WM_MBTN_LEFT)) {
        start_down = hs;
        return;
    }

    if (m->type == WM_MOUSE_UP && (m->changed & WM_MBTN_LEFT)) {
        int was_start_down = start_down;
        start_down = 0;

        if (hs && was_start_down) { menu_toggle(); return; }

        /* A click anywhere else on the bar closes an open menu (mdw only
         * light-dismisses presses OUTSIDE the bar, since the bar owns the
         * popup and gets to decide), then does whatever the click means. */
        if (g_menu_win >= 0) menu_close(1);

        if (hb < 0) return;
        wm_win_info_t *w = find_win(g_btns[hb].win_id);
        if (!w) return;

        if (w->focused && w->state != WM_STATE_MINIMIZED) {
            /* WM_FLAG_NO_MINIMIZE windows stay put (mdw would refuse anyway) */
            if (!(w->chrome_flags & WM_FLAG_NO_MINIMIZE)) wm_minimize(mb, w->win_id);
        } else {
            wm_focus(mb, w->win_id);
        }
        dirty = 1;
    }
}

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    wm_shm_t *mb = wm_ipc_connect(3000);
    if (!mb) { puts("mdtaskbar: mdw never came up (waited 3s)\n"); return 1; }
    g_mb = mb;

    /* Thickness only; width/span is computed by mdw for a dock window. */
    wm_response_t resp;
    if (wm_dock_create(mb, "Taskbar", WM_DOCK_EDGE_BOTTOM, BAR_H, &resp) != 0 || !resp.success) {
        printf("mdtaskbar: dock create failed: %s\n", resp.message);
        return 1;
    }
    g_bar_win_id = resp.win_id;

    int shmfd = shm_open(resp.shm_name, O_RDWR, 0, 0);
    if (shmfd < 0) { puts("mdtaskbar: shm_open failed\n"); return 1; }
    g_bar.buf = (uint32_t *)mmap(NULL, (size_t)resp.shm_size, PROT_R | PROT_W, MAP_SHARED, shmfd);
    if (g_bar.buf == MAP_FAILED) { puts("mdtaskbar: mmap failed\n"); return 1; }

    /* Full window content width = shm_size / (BAR_H * 4 bytes/px). */
    g_bar.w = (int)(resp.shm_size / (uint64_t)(BAR_H * 4));
    g_bar.h = BAR_H;
    if (g_bar.w <= 0) { puts("mdtaskbar: bad dock geometry\n"); return 1; }

    g_btn_x0 = PAD + START_W + BTN_GAP * 2;

    wm_mouse_ring_t *mice = NULL;
    int mousefd = shm_open(resp.mouse_shm_name, O_RDWR, 0, 0);
    if (mousefd >= 0) {
        void *p = mmap(NULL, (size_t)resp.mouse_shm_size, PROT_R | PROT_W, MAP_SHARED, mousefd);
        if (p != MAP_FAILED) mice = (wm_mouse_ring_t *)p;
    }
    if (!mice) puts("mdtaskbar: no mouse ring — clicking disabled\n");

    g_font = try_load_font(FONT_PRIMARY);
    if (!g_font) g_font = try_load_font(FONT_FALLBACK);

    g_win_count = wm_list_windows(mb, g_wins);
    if (g_win_count < 0) g_win_count = 0;
    {
        wm_win_info_t *me = find_win(g_bar_win_id);
        if (me) g_bar_y = me->y;
    }
    layout_buttons();

    render_bar();
    wm_damage(mb, resp.win_id, 0, 0, g_bar.w, BAR_H);

    uint64_t next_tick = time_ms();
    uint64_t next_poll = time_ms();

    while (!quit) {
        if (mice) {
            wm_mouse_event_t m;
            while (wm_mouse_ring_pop(mice, &m)) handle_bar_mouse(mb, &m);
        }

        /* Menu input. Re-check g_menu_win every iteration: activating an
         * item closes the menu (and unmaps these rings) mid-drain. */
        if (g_menu_win >= 0 && g_menu_mice) {
            wm_mouse_event_t m;
            while (g_menu_win >= 0 && g_menu_mice && wm_mouse_ring_pop(g_menu_mice, &m))
                menu_handle_mouse(&m);
        }
        if (g_menu_win >= 0 && g_menu_keys) {
            KeyboardEventData k;
            while (g_menu_win >= 0 && g_menu_keys && wm_key_ring_pop(g_menu_keys, &k))
                menu_handle_key(&k);
        }

        if (time_ms() >= next_poll) {
            int n = wm_list_windows(mb, g_wins);
            if (n >= 0) {
                /* Cheap change check: redraw whenever count or any
                 * focus/state/title differs from last snapshot. Simplest
                 * correct approach is just "always mark dirty" here since
                 * polling is already throttled to POLL_MS. */
                g_win_count = n;
                wm_win_info_t *me = find_win(g_bar_win_id);
                if (me) g_bar_y = me->y;

                /* mdw closes the popup itself on a click-away; the only way
                 * we find out is that it's no longer listed. */
                if (g_menu_win >= 0) {
                    wm_win_info_t *mw = find_win(g_menu_win);
                    if (!mw || !mw->is_popup) menu_close(0);
                }

                layout_buttons();
                dirty = 1;
            }
            next_poll = time_ms() + POLL_MS;
        }

        if (dirty) {
            render_bar();
            wm_damage(mb, resp.win_id, 0, 0, g_bar.w, BAR_H);
            dirty = 0;
        }

        if (menu_dirty && g_menu_win >= 0) {
            render_menu();
            wm_damage(mb, g_menu_win, 0, 0, MENU_W, g_menu_h);
            menu_dirty = 0;
        }

        next_tick += TICK_MS;
        while (time_ms() < next_tick) yield();
        if (time_ms() > next_tick + 200) next_tick = time_ms();
    }

    menu_close(1);
    if (g_font) fnt_free_font(g_font);
    return 0;
}