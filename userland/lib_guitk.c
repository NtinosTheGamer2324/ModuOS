/* lib_guitk.c -> guitk.sqrl  (depends on libc.sqrl, fnt.sqrl, windows.sqrl) */
#include "libc/libc.h"
#include "libc/string.h"
#include "wm_protocol.h"
#include "windows.h"
#include "lib_guitk.h"
#include "ilib.h"   /* header-only ILIB loader (+ inflate) used by tk_image */

#define DBLCLICK_MS   400
#define BLINK_MS      500
#define SB_W          12      /* list scrollbar width */
#define BOX_SZ        12      /* checkbox / radio glyph size */
#define SLIDER_THUMB  8

#ifndef IMG_MAX_PIXELS
#define IMG_MAX_PIXELS (4096u * 4096u)
#endif

enum {
    K_PANEL = 1, K_LABEL, K_BUTTON, K_CHECK, K_RADIO,
    K_TEXT, K_SLIDER, K_PROGRESS, K_LIST, K_SEP, K_CANVAS, K_IMAGE,
    K_KNOB, K_DROPDOWN
};

struct tk_widget {
    int           kind;
    tk_ui_t      *ui;
    tk_widget_t  *parent, *first, *last, *next, *prev;

    int x, y, w, h;           /* requested bounds (relative; NONE layout) */
    int pref_w, pref_h;       /* explicit preferred size, 0 = auto */
    int ax, ay, aw, ah;       /* computed absolute rect */
    int weight;

    int visible, enabled, focusable;
    int align;
    int tscale;               /* text scale override, 0 = inherit */
    int has_fg, has_bg;
    uint32_t fg, bg;

    char *text;
    void *user;
    tk_cb_t cb, cb_activate;
    tk_context_cb_t ctx_cb;       /* right click, see tk_set_context() */
    void *ctx_user;

    /* panel */
    int layout, padding, spacing, bordered;
    int cols, cspan, gcol, grow;   /* grid: columns; child: span + computed cell */
    /* check / radio */
    int checked, group;
    /* slider / progress */
    int min, max, value;
    int vertical;             /* slider orientation */
    /* scrollable panel */
    int scrollable, sy, content_h;
    /* textbox */
    char *buf, *hint;
    int len, cap, cursor, scroll, password;
    /* list */
    char **items;
    int count, icap, sel, top;
    /* canvas */
    tk_draw_cb_t  draw_cb;
    tk_event_cb_t event_cb;
    /* image */
    uint32_t     *img;            /* 0xAARRGGBB, top-down, iw*ih (NULL = empty) */
    int           iw, ih, imode, has_key;
    uint32_t      key;            /* 0x00RRGGBB color key */
    int           smooth;         /* bilinear scaling */
    uint32_t     *scache;         /* cached scaled copy (scw x sch) */
    int           scw, sch, scsmooth;
    /* cached preferred size (valid while pgen == ui->layout_gen) */
    int           pgen, cpw, cph;
    /* button / toolbar */
    int           flat, toggle, toolbar;
    /* image button (K_BUTTON + ibtn): img = normal, p*[0] = hover, p*[1] = pressed */
    int           ibtn, iframe, iscale;   /* iscale: integer picture scale (0/1 = natural) */
    uint32_t     *pimg[2], *psc[2];
    int           pw[2], ph[2], pscw[2], psch[2], pscs[2];
};

#define POP_SEP 1
#define POP_DIS 2

struct tk_ui {
    win_t       *win;
    int          own_win;
    tk_widget_t *root;
    tk_theme_t   th;

    tk_widget_t *hover, *focus, *pressed;
    int          dirty, layout_dirty, quit;
    int          dirty_full;
    int          dx0, dy0, dx1, dy1;   /* pending damaged rect */
    int          clip_x0, clip_y0, clip_x1, clip_y1;
    int          cursor;

    int          cw[128];     /* glyph width cache, -1 = unknown */
    int          text_h;      /* glyph height at scale 1 */
    int          text_scale;  /* default text scale for the whole ui (>= 1) */

    uint64_t     blink_base;
    int          caret_on;

    int          list_drag, drag_off;
    int          knob_y0, knob_x0, knob_v0;   /* knob drag start */
    int          sb_drag;                     /* dragging a scrollable panel's thumb */
    uint64_t     last_click_ms;
    tk_widget_t *last_click_w;
    int          last_click_row;

    tk_idle_cb_t idle;
    void        *idle_user;

    tk_widget_t *rcap;        /* canvas that captured a non-left button */
    int          layout_gen;  /* bumped by mark_layout (pref-size cache) */

    /* popup menu layer (drawn last, hit-tested first) */
    struct {
        int            active;
        int            x, y, w, h;
        char         **items;
        unsigned char *flags;
        int            count, hot;
        tk_menu_cb_t   cb;
        void          *user;
    } pop;
};

/* ------------------------------------------------------------------ */
/* themes                                                              */
/* ------------------------------------------------------------------ */

void tk_theme_dark(tk_theme_t *t) {
    if (!t) return;
    t->bg           = WIN_RGB(30, 32, 44);
    t->panel        = WIN_RGB(38, 41, 56);
    t->fg           = WIN_RGB(225, 228, 240);
    t->fg_dim       = WIN_RGB(120, 124, 140);
    t->border       = WIN_RGB(70, 74, 96);
    t->border_hi    = WIN_RGB(110, 150, 240);
    t->accent       = WIN_RGB(60, 110, 230);
    t->accent_fg    = WIN_RGB(255, 255, 255);
    t->button       = WIN_RGB(52, 56, 80);
    t->button_hover = WIN_RGB(66, 72, 104);
    t->button_down  = WIN_RGB(40, 44, 66);
    t->field        = WIN_RGB(20, 22, 32);
}

void tk_theme_light(tk_theme_t *t) {
    if (!t) return;
    t->bg           = WIN_RGB(236, 236, 240);
    t->panel        = WIN_RGB(246, 246, 250);
    t->fg           = WIN_RGB(24, 26, 34);
    t->fg_dim       = WIN_RGB(140, 142, 150);
    t->border       = WIN_RGB(170, 172, 184);
    t->border_hi    = WIN_RGB(60, 110, 230);
    t->accent       = WIN_RGB(60, 110, 230);
    t->accent_fg    = WIN_RGB(255, 255, 255);
    t->button       = WIN_RGB(222, 224, 232);
    t->button_hover = WIN_RGB(208, 214, 230);
    t->button_down  = WIN_RGB(186, 192, 212);
    t->field        = WIN_RGB(255, 255, 255);
}

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static int iclamp(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void pop_free(tk_ui_t *ui);
static void pop_close(tk_ui_t *ui);
static void pop_draw(tk_ui_t *ui);
static int  pop_event(tk_ui_t *ui, const win_event_t *e);
static int  is_enter(const win_event_t *e);
static int  eff_visible(tk_widget_t *w);

static void mark_dirty(tk_ui_t *ui) {
    if (!ui) return;
    ui->dirty = 1;
    ui->dirty_full = 1;
}

static void mark_rect_dirty(tk_ui_t *ui, int x, int y, int w, int h) {
    if (!ui || w <= 0 || h <= 0) return;
    ui->dirty = 1;
    if (ui->dirty_full) return;
    if (ui->dx1 <= ui->dx0 || ui->dy1 <= ui->dy0) {
        ui->dx0 = x; ui->dy0 = y; ui->dx1 = x + w; ui->dy1 = y + h;
        return;
    }
    if (x < ui->dx0) ui->dx0 = x;
    if (y < ui->dy0) ui->dy0 = y;
    if (x + w > ui->dx1) ui->dx1 = x + w;
    if (y + h > ui->dy1) ui->dy1 = y + h;
}

static void mark_widget_dirty(tk_widget_t *w) {
    if (!w || !w->ui || !eff_visible(w)) return;
    if (w->ui->layout_dirty || w->aw <= 0 || w->ah <= 0) {
        mark_dirty(w->ui);
        return;
    }
    mark_rect_dirty(w->ui, w->ax, w->ay, w->aw, w->ah);
}

static void mark_layout(tk_ui_t *ui) {
    if (!ui) return;
    ui->layout_dirty = 1;
    ui->layout_gen++;
    mark_dirty(ui);
}

static void reset_blink(tk_ui_t *ui) {
    ui->blink_base = win_time_ms();
    ui->caret_on = 1;
    mark_dirty(ui);
}

#define TK_MAX_SCALE 8

static int iscale(int s) { return s < 1 ? 1 : (s > TK_MAX_SCALE ? TK_MAX_SCALE : s); }

/* effective text scale of a widget: the nearest widget (itself or an
 * ancestor) with an explicit scale wins, otherwise the ui default */
static int wscale(tk_widget_t *w) {
    tk_widget_t *t;
    for (t = w; t; t = t->parent)
        if (t->tscale > 0) return t->tscale;
    return w->ui->text_scale > 0 ? w->ui->text_scale : 1;
}

/* glyph height at scale 1 */
static int text_h1(tk_ui_t *ui) {
    if (ui->text_h <= 0) {
        int h = win_text_height(ui->win);
        ui->text_h = h > 0 ? h : 8;
    }
    return ui->text_h;
}

static int text_h(tk_ui_t *ui, int sc) { return text_h1(ui) * sc; }

/* advance of one glyph at scale 1 (cached) */
static int char_w1(tk_ui_t *ui, int c) {
    char b[2];
    int w;
    c &= 0xFF;
    if (c < 128) {
        if (ui->cw[c] >= 0) return ui->cw[c];
        b[0] = (char)c; b[1] = 0;
        w = win_text_width(ui->win, b);
        if (w <= 0) w = 8;
        ui->cw[c] = w;
        return w;
    }
    b[0] = (char)c; b[1] = 0;
    w = win_text_width(ui->win, b);
    return w > 0 ? w : 8;
}

static int char_w(tk_ui_t *ui, int c, int sc) { return char_w1(ui, c) * sc; }

/* size of a (possibly multi-line) string at text scale sc */
static void text_size(tk_ui_t *ui, const char *s, int sc, int *ow, int *oh) {
    int maxw = 0, cur = 0, lines = 1;
    if (s) {
        for (; *s; s++) {
            if (*s == '\n') { if (cur > maxw) maxw = cur; cur = 0; lines++; continue; }
            cur += char_w(ui, (unsigned char)*s, sc);
        }
    }
    if (cur > maxw) maxw = cur;
    if (ow) *ow = maxw;
    if (oh) *oh = lines * text_h(ui, sc);
}

static int str_w(tk_ui_t *ui, const char *s, int sc) {
    int w = 0;
    text_size(ui, s, sc, &w, NULL);
    return w;
}

/* draw text at scale sc, cutting it at maxw (whole glyphs only) */
static void draw_text_fit(tk_ui_t *ui, int x, int y, const char *s, int maxw, uint32_t c, int sc) {
    char b[2] = {0, 0};
    int acc = 0;
    if (!s || !*s || maxw <= 0) return;
    if (!strchr(s, '\n') && win_text_width(ui->win, s) * sc <= maxw) {
        win_text_scaled(ui->win, x, y, s, c, sc);
        return;
    }
    for (; *s; s++) {
        int cw;
        if (*s == '\n') break;
        cw = char_w(ui, (unsigned char)*s, sc);
        if (acc + cw > maxw) break;
        b[0] = *s;
        win_text_scaled(ui->win, x + acc, y, b, c, sc);
        acc += cw;
    }
}

static char *dup_str(const char *s) {
    return strdup(s ? s : "");
}

static uint32_t wfg(tk_widget_t *w) { return w->has_fg ? w->fg : w->ui->th.fg; }

static int eff_enabled(tk_widget_t *w) {
    for (; w; w = w->parent) if (!w->enabled) return 0;
    return 1;
}

static int eff_visible(tk_widget_t *w) {
    for (; w; w = w->parent) if (!w->visible) return 0;
    return 1;
}

static int is_within(tk_widget_t *w, tk_widget_t *anc) {
    for (; w; w = w->parent) if (w == anc) return 1;
    return 0;
}

static int in_rect(tk_widget_t *w, int x, int y) {
    return x >= w->ax && y >= w->ay && x < w->ax + w->aw && y < w->ay + w->ah;
}

static tk_widget_t *preorder_next(tk_widget_t *w) {
    if (w->first) return w->first;
    while (w) {
        if (w->next) return w->next;
        w = w->parent;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* widget allocation                                                   */
/* ------------------------------------------------------------------ */

static tk_widget_t *wnew(tk_widget_t *parent, int kind) {
    tk_widget_t *w;
    if (!parent) return NULL;
    w = (tk_widget_t *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->kind = kind;
    w->ui = parent->ui;
    w->parent = parent;
    w->visible = 1;
    w->enabled = 1;
    w->sel = -1;
    if (parent->last) { parent->last->next = w; w->prev = parent->last; parent->last = w; }
    else { parent->first = parent->last = w; }
    switch (kind) {
        case K_BUTTON: case K_CHECK: case K_RADIO:
        case K_TEXT: case K_SLIDER: case K_LIST: case K_KNOB: case K_DROPDOWN:
            w->focusable = 1; break;
        default: break;
    }
    mark_layout(w->ui);
    return w;
}

static void wfree(tk_widget_t *w) {
    tk_widget_t *c = w->first;
    while (c) {
        tk_widget_t *n = c->next;
        wfree(c);
        c = n;
    }
    if (w->items) {
        for (int i = 0; i < w->count; i++) free(w->items[i]);
        free(w->items);
    }
    free(w->text);
    free(w->buf);
    free(w->hint);
    free(w->img);
    free(w->scache);
    for (int i = 0; i < 2; i++) { free(w->pimg[i]); free(w->psc[i]); }
    free(w);
}

void tk_destroy(tk_widget_t *w) {
    tk_ui_t *ui;
    if (!w || !w->parent) return;           /* root is owned by the ui */
    ui = w->ui;
    if (ui->hover   && is_within(ui->hover, w))   ui->hover = NULL;
    if (ui->focus   && is_within(ui->focus, w))   ui->focus = NULL;
    if (ui->pressed && is_within(ui->pressed, w)) { ui->pressed = NULL; ui->list_drag = 0; }
    if (ui->last_click_w && is_within(ui->last_click_w, w)) ui->last_click_w = NULL;
    if (ui->rcap && is_within(ui->rcap, w)) ui->rcap = NULL;
    if (w->prev) w->prev->next = w->next; else w->parent->first = w->next;
    if (w->next) w->next->prev = w->prev; else w->parent->last = w->prev;
    wfree(w);
    mark_layout(ui);
}

/* ------------------------------------------------------------------ */
/* ui lifecycle                                                        */
/* ------------------------------------------------------------------ */

tk_ui_t *tk_ui_create(win_t *win) {
    tk_ui_t *ui;
    tk_widget_t *r;
    if (!win) return NULL;
    ui = (tk_ui_t *)calloc(1, sizeof(*ui));
    if (!ui) return NULL;
    r = (tk_widget_t *)calloc(1, sizeof(*r));
    if (!r) { free(ui); return NULL; }
    ui->win = win;
    ui->root = r;
    ui->cursor = -1;
    ui->text_scale = 1;
    ui->caret_on = 1;
    ui->dirty = 1;
    ui->dirty_full = 1;
    ui->layout_dirty = 1;
    ui->layout_gen = 1;
    for (int i = 0; i < 128; i++) ui->cw[i] = -1;
    tk_theme_dark(&ui->th);
    r->kind = K_PANEL;
    r->ui = ui;
    r->visible = 1;
    r->enabled = 1;
    r->sel = -1;
    r->layout = TK_LAYOUT_NONE;
    ui->blink_base = win_time_ms();
    return ui;
}

tk_ui_t *tk_ui_create_window(const char *title, int w, int h) {
    return tk_ui_create_window_flags(title, w, h, 0);
}

tk_ui_t *tk_ui_create_window_flags(const char *title, int w, int h, unsigned win_flags) {
    win_t *win = win_open_flags(title, w, h, win_flags);
    tk_ui_t *ui;
    if (!win) return NULL;
    ui = tk_ui_create(win);
    if (!ui) { win_close(win); return NULL; }
    ui->own_win = 1;
    return ui;
}

void tk_ui_destroy(tk_ui_t *ui) {
    if (!ui) return;
    pop_free(ui);
    wfree(ui->root);
    if (ui->own_win) win_close(ui->win);
    free(ui);
}

win_t       *tk_ui_window(tk_ui_t *ui) { return ui ? ui->win : NULL; }
tk_widget_t *tk_ui_root(tk_ui_t *ui)   { return ui ? ui->root : NULL; }
tk_widget_t *tk_ui_focus(tk_ui_t *ui)  { return ui ? ui->focus : NULL; }

void tk_ui_set_theme(tk_ui_t *ui, const tk_theme_t *t) {
    if (!ui || !t) return;
    ui->th = *t;
    mark_dirty(ui);
}

void tk_ui_quit(tk_ui_t *ui) { if (ui) ui->quit = 1; }
void tk_ui_invalidate(tk_ui_t *ui) { mark_dirty(ui); }
void tk_ui_set_text_scale(tk_ui_t *ui, int scale) {
    if (!ui) return;
    scale = iscale(scale);
    if (scale == ui->text_scale) return;
    ui->text_scale = scale;
    mark_layout(ui);
}

int tk_ui_get_text_scale(tk_ui_t *ui) { return ui ? ui->text_scale : 1; }

void tk_ui_set_idle(tk_ui_t *ui, tk_idle_cb_t cb, void *user) {
    if (!ui) return;
    ui->idle = cb;
    ui->idle_user = user;
}

/* ------------------------------------------------------------------ */
/* preferred size + layout                                             */
/* ------------------------------------------------------------------ */

static void get_pref(tk_widget_t *w, int *pw, int *ph);
static void grid_pref(tk_widget_t *p, int *pw, int *ph);

/* a titled group box needs room for its caption above the children */
static int panel_top_inset(tk_widget_t *w) {
    if (w->kind == K_PANEL && w->bordered && w->text && *w->text)
        return text_h(w->ui, wscale(w));
    return 0;
}

static void auto_pref(tk_widget_t *w, int *pw, int *ph) {
    tk_ui_t *ui = w->ui;
    int sc = wscale(w);
    int tw = 0, th = text_h(ui, sc), fw = 0, fh = 0;
    if (w->text) text_size(ui, w->text, sc, &tw, &th);

    switch (w->kind) {
    case K_LABEL:
        fw = tw; fh = th;
        break;
    case K_BUTTON:
        if (w->flat) {                          /* toolbar button */
            int hasi = w->img != NULL, hast = w->text && *w->text;
            fw = (hasi ? w->iw : 0) + (hasi && hast ? 6 : 0) + (hast ? tw : 0) + 12 * sc;
            fh = imax(hast ? th : 0, hasi ? w->ih : 0) + 8 * sc;
            break;
        }
        if (w->ibtn) {                          /* image button */
            int is = w->iscale > 1 ? w->iscale : 1;
            fw = (w->img ? w->iw : 32) * is + (w->iframe ? 8 : 0);
            fh = (w->img ? w->ih : 32) * is + (w->iframe ? 8 : 0);
            break;
        }
        fw = tw + 20 * sc; fh = th + 12 * sc;
        if (fw < 60) fw = 60;
        break;
    case K_CHECK: case K_RADIO:
        fw = BOX_SZ * sc + 6 + tw; fh = imax(th, BOX_SZ * sc) + 4;
        break;
    case K_TEXT:
        fw = 140; fh = text_h(ui, sc) + 8;
        break;
    case K_SLIDER:
        if (w->vertical) { fw = 18; fh = 120; } else { fw = 120; fh = 18; }
        break;
    case K_KNOB:
        fw = 44; fh = 44;
        break;
    case K_DROPDOWN:
        fw = 140; fh = text_h(ui, sc) + 8;
        break;
    case K_PROGRESS:
        fw = 120; fh = 16;
        break;
    case K_LIST:
        fw = 120; fh = 100;
        break;
    case K_SEP:
        fw = 1; fh = 1;
        break;
    case K_CANVAS:
        fw = 64; fh = 64;
        break;
    case K_IMAGE:
        fw = w->img ? w->iw : 64;
        fh = w->img ? w->ih : 64;
        break;
    case K_PANEL: {
        tk_widget_t *c;
        if (w->layout == TK_LAYOUT_NONE) {
            fw = w->w; fh = w->h;
        } else if (w->layout == TK_LAYOUT_GRID) {
            grid_pref(w, &fw, &fh);
        } else {
            int n = 0, sum = 0, cross = 0;
            int vert = (w->layout == TK_LAYOUT_VBOX);
            for (c = w->first; c; c = c->next) {
                int cw, ch;
                if (!c->visible) continue;
                get_pref(c, &cw, &ch);
                sum += vert ? ch : cw;
                cross = imax(cross, vert ? cw : ch);
                n++;
            }
            if (n > 1) sum += w->spacing * (n - 1);
            fw = (vert ? cross : sum) + 2 * w->padding;
            fh = (vert ? sum : cross) + 2 * w->padding + panel_top_inset(w);
        }
        break;
    }
    default: break;
    }
    *pw = fw; *ph = fh;
}

static void get_pref(tk_widget_t *w, int *pw, int *ph) {
    if (w->pgen == w->ui->layout_gen) { *pw = w->cpw; *ph = w->cph; return; }
    auto_pref(w, pw, ph);
    if (w->pref_w > 0) *pw = w->pref_w;
    if (w->pref_h > 0) *ph = w->pref_h;
    w->cpw = *pw; w->cph = *ph;
    w->pgen = w->ui->layout_gen;
}

static void layout_children(tk_widget_t *p);

/* ---- grid ---- */
#define GRID_MAX_COLS 16
#define GRID_MAX_ROWS 64

/* assigns every visible child a cell (gcol/grow) and measures column widths /
 * row heights (natural sizes). Returns used column count; *pnr = row count. */
static int grid_measure(tk_widget_t *p, int *colw, int *rowh, int *colwt, int *pnr, int width) {
    int nc = p->cols > 0 ? p->cols : 2, r = 0, col = 0, i, ncu = 0;
    tk_widget_t *c;
    if (p->cols < 0) {                      /* auto: as many columns as fit */
        int mw = 0;
        nc = 1;
        for (c = p->first; c; c = c->next) {
            int pw, ph;
            if (!c->visible) continue;
            get_pref(c, &pw, &ph);
            mw = imax(mw, pw);
        }
        if (width > 0 && mw > 0) nc = (width + p->spacing) / (mw + p->spacing);
        if (nc < 1) nc = 1;
    }
    if (nc > GRID_MAX_COLS) nc = GRID_MAX_COLS;
    for (i = 0; i < GRID_MAX_COLS; i++) colw[i] = colwt[i] = 0;
    for (i = 0; i < GRID_MAX_ROWS; i++) rowh[i] = 0;
    for (c = p->first; c; c = c->next) {
        int pw, ph, sp = c->cspan > 1 ? c->cspan : 1;
        if (!c->visible) continue;
        if (sp > nc) sp = nc;
        if (col + sp > nc) { col = 0; r++; }
        if (r >= GRID_MAX_ROWS) r = GRID_MAX_ROWS - 1;
        c->gcol = col; c->grow = r;
        get_pref(c, &pw, &ph);
        if (sp == 1) {
            colw[col] = imax(colw[col], pw);
            if (c->weight > 0) colwt[col] = imax(colwt[col], c->weight);
        }
        rowh[r] = imax(rowh[r], ph);
        col += sp;
        if (col > ncu) ncu = col;
        if (col >= nc) { col = 0; r++; }
    }
    *pnr = (col == 0) ? r : r + 1;
    if (*pnr > GRID_MAX_ROWS) *pnr = GRID_MAX_ROWS;
    /* spanning children: widen their last column if the span is too narrow */
    for (c = p->first; c; c = c->next) {
        int pw, ph, sp = c->cspan > 1 ? c->cspan : 1, sum = 0;
        if (!c->visible || sp <= 1) continue;
        if (sp > nc) sp = nc;
        get_pref(c, &pw, &ph);
        for (i = c->gcol; i < c->gcol + sp; i++) sum += colw[i];
        sum += p->spacing * (sp - 1);
        if (sum < pw) colw[c->gcol + sp - 1] += pw - sum;
    }
    return ncu;
}

static void grid_pref(tk_widget_t *p, int *pw, int *ph) {
    int colw[GRID_MAX_COLS], colwt[GRID_MAX_COLS], rowh[GRID_MAX_ROWS], nr, nc, i, sw = 0, sh = 0;
    nc = grid_measure(p, colw, rowh, colwt, &nr, 0);
    for (i = 0; i < nc; i++) sw += colw[i];
    for (i = 0; i < nr; i++) sh += rowh[i];
    if (nc > 1) sw += p->spacing * (nc - 1);
    if (nr > 1) sh += p->spacing * (nr - 1);
    *pw = sw + 2 * p->padding;
    *ph = sh + 2 * p->padding + panel_top_inset(p);
}

static void layout_grid(tk_widget_t *p) {
    int colw[GRID_MAX_COLS], colwt[GRID_MAX_COLS], colx[GRID_MAX_COLS], rowh[GRID_MAX_ROWS], rowy[GRID_MAX_ROWS];
    int nr, nc, i, pad = p->padding, sp = p->spacing, top = panel_top_inset(p);
    int ix = p->ax + pad, iy = p->ay + pad + top;
    int iw = imax(0, p->aw - 2 * pad), sumw = 0, totw = 0, sumh = 0, freesp, dist = 0, seen = 0, pos;
    tk_widget_t *c;

    nc = grid_measure(p, colw, rowh, colwt, &nr, imax(0, p->aw - 2 * pad - (p->scrollable ? SB_W : 0)));
    if (nc == 0) return;
    for (i = 0; i < nr; i++) sumh += rowh[i];
    if (p->scrollable) {
        int chh = sumh + sp * imax(0, nr - 1) + 2 * pad + top;
        p->content_h = chh;
        p->sy = iclamp(p->sy, 0, imax(0, chh - p->ah));
        if (chh > p->ah) iw = imax(0, iw - SB_W);
        iy -= p->sy;
    }
    for (i = 0; i < nc; i++) { sumw += colw[i]; totw += colwt[i]; }
    freesp = iw - sp * (nc - 1) - sumw;
    pos = ix;
    for (i = 0; i < nc; i++) {
        int main = colw[i];
        if (colwt[i] > 0 && totw > 0 && freesp > 0) {
            int share;
            seen += colwt[i];
            share = (seen == totw) ? freesp - dist : freesp * colwt[i] / totw;
            dist += share;
            main += share;
        }
        colw[i] = main; colx[i] = pos;
        pos += main + sp;
    }
    pos = iy;
    for (i = 0; i < nr; i++) { rowy[i] = pos; pos += rowh[i] + sp; }

    for (c = p->first; c; c = c->next) {
        int sp_ = c->cspan > 1 ? c->cspan : 1, w = 0, k, cw;
        if (!c->visible) continue;
        if (sp_ > nc) sp_ = nc;
        if (c->gcol + sp_ > nc) sp_ = nc - c->gcol;
        for (k = c->gcol; k < c->gcol + sp_; k++) w += colw[k];
        w += sp * (sp_ - 1);
        cw = (c->pref_w > 0 && c->pref_w < w) ? c->pref_w : w;
        c->ax = colx[c->gcol]; c->ay = rowy[c->grow];
        c->aw = imax(1, cw);   c->ah = imax(1, rowh[c->grow]);
        layout_children(c);
    }
}

static void layout_children(tk_widget_t *p) {
    tk_widget_t *c;
    int vert, pad, ix, iy, iw, ih, n = 0, fixed = 0, totw = 0;
    int avail, freesp, pos, dist = 0, seen_w = 0;

    if (p->kind != K_PANEL) return;
    if (!(p->scrollable && p->layout != TK_LAYOUT_HBOX)) { p->sy = 0; p->content_h = 0; }

    if (p->layout == TK_LAYOUT_NONE) {
        int off = 0, bottom = 0;
        if (p->scrollable) {
            for (c = p->first; c; c = c->next) {
                int pw, ph;
                if (!c->visible) continue;
                get_pref(c, &pw, &ph);
                bottom = imax(bottom, c->y + (c->h > 0 ? c->h : ph));
            }
            p->content_h = panel_top_inset(p) + bottom + p->padding;
            p->sy = iclamp(p->sy, 0, imax(0, p->content_h - p->ah));
            off = p->sy;
        }
        for (c = p->first; c; c = c->next) {
            int pw, ph;
            if (!c->visible) continue;
            get_pref(c, &pw, &ph);
            c->aw = c->w > 0 ? c->w : pw;
            c->ah = c->h > 0 ? c->h : ph;
            c->ax = p->ax + c->x;
            c->ay = p->ay + c->y + panel_top_inset(p) - off;
            layout_children(c);
        }
        return;
    }

    if (p->layout == TK_LAYOUT_GRID) { layout_grid(p); return; }

    vert = (p->layout == TK_LAYOUT_VBOX);
    pad = p->padding;
    {
        int top = panel_top_inset(p);
        ix = p->ax + pad; iy = p->ay + pad + top;
        iw = imax(0, p->aw - 2 * pad);
        ih = imax(0, p->ah - 2 * pad - top);
    }

    for (c = p->first; c; c = c->next) {
        int pw, ph;
        if (!c->visible) continue;
        get_pref(c, &pw, &ph);
        fixed += vert ? ph : pw;
        if (c->weight > 0) totw += c->weight;
        n++;
    }
    if (n == 0) return;

    if (p->scrollable && vert) {
        int ch_ = fixed + p->spacing * (n - 1) + 2 * pad + panel_top_inset(p);
        p->content_h = ch_;
        p->sy = iclamp(p->sy, 0, imax(0, ch_ - p->ah));
        if (ch_ > p->ah) iw = imax(0, iw - SB_W);
        iy -= p->sy;
    }

    avail = (vert ? ih : iw) - p->spacing * (n - 1);
    freesp = avail - fixed;
    if (p->scrollable && vert && freesp < 0) freesp = 0;
    pos = vert ? iy : ix;

    for (c = p->first; c; c = c->next) {
        int pw, ph, main, cross_avail, cross_pref, cross;
        if (!c->visible) continue;
        get_pref(c, &pw, &ph);
        main = vert ? ph : pw;

        if (c->weight > 0 && totw > 0) {
            int share;
            seen_w += c->weight;
            if (seen_w == totw) share = freesp - dist;      /* last one takes the remainder */
            else share = freesp * c->weight / totw;
            dist += share;
            main += share;
        }
        if (main < 1) main = 1;

        cross_avail = vert ? iw : ih;
        cross_pref  = vert ? c->pref_w : c->pref_h;
        if (cross_pref <= 0 && vert && c->kind == K_SLIDER && c->vertical) cross_pref = pw;   /* vertical slider: don't stretch across the whole VBOX */
        cross = (cross_pref > 0 && cross_pref < cross_avail) ? cross_pref : cross_avail;

        if (vert) { c->ax = ix;  c->ay = pos; c->aw = cross; c->ah = main; }
        else      { c->ax = pos; c->ay = iy;  c->aw = main;  c->ah = cross; }
        pos += main + p->spacing;
        layout_children(c);
    }
}

static void ensure_layout(tk_ui_t *ui) {
    tk_widget_t *r = ui->root;
    int ww = win_width(ui->win), wh = win_height(ui->win);
    if (r->aw != ww || r->ah != wh) { r->aw = ww; r->ah = wh; ui->layout_dirty = 1; }
    r->ax = 0; r->ay = 0;
    if (ui->layout_dirty) {
        layout_children(r);
        ui->layout_dirty = 0;
        mark_dirty(ui);
    }
}

/* ------------------------------------------------------------------ */
/* drawing                                                             */
/* ------------------------------------------------------------------ */

static void draw_box(tk_ui_t *ui, int x, int y, int w, int h, uint32_t fill, uint32_t border) {
    win_fill_rect(ui->win, x, y, w, h, fill);
    win_rect(ui->win, x, y, w, h, border);
}

static void draw_children(tk_ui_t *ui, tk_widget_t *w);

static void draw_panel(tk_ui_t *ui, tk_widget_t *w) {
    win_t *win = ui->win;
    int sc = wscale(w);
    int th = text_h(ui, sc);
    if (w->has_bg) {
        win_fill_rect(win, w->ax, w->ay, w->aw, w->ah, w->bg);
    } else if (!w->parent) {
        win_fill_rect(win, w->ax, w->ay, w->aw, w->ah, ui->th.bg);
    }
    if (w->toolbar) {
        win_fill_rect(win, w->ax, w->ay, w->aw, w->ah, w->has_bg ? w->bg : ui->th.panel);
        win_fill_rect(win, w->ax, w->ay + w->ah - 1, w->aw, 1, ui->th.border);
    }
    if (w->bordered) {
        int fy = w->text ? w->ay + th / 2 : w->ay;
        int fh = w->text ? w->ah - th / 2 : w->ah;
        uint32_t fill = w->has_bg ? w->bg : ui->th.panel;
        win_fill_rect(win, w->ax, fy, w->aw, fh, fill);
        win_rect(win, w->ax, fy, w->aw, fh, ui->th.border);
        if (w->text && *w->text) {
            int tw = str_w(ui, w->text, sc);
            win_fill_rect(win, w->ax + 6, w->ay, tw + 6, th, fill);
            draw_text_fit(ui, w->ax + 9, w->ay, w->text, w->aw - 18, wfg(w), sc);
        }
    }
}

static void draw_label(tk_ui_t *ui, tk_widget_t *w) {
    int tw, thh, x, y, sc = wscale(w);
    uint32_t c = eff_enabled(w) ? wfg(w) : ui->th.fg_dim;
    if (w->has_bg) win_fill_rect(ui->win, w->ax, w->ay, w->aw, w->ah, w->bg);
    if (!w->text || !*w->text) return;
    text_size(ui, w->text, sc, &tw, &thh);
    y = w->ay + (w->ah - thh) / 2;
    if (w->align == TK_ALIGN_CENTER)      x = w->ax + (w->aw - tw) / 2;
    else if (w->align == TK_ALIGN_RIGHT)  x = w->ax + w->aw - tw;
    else                                  x = w->ax;
    if (x < w->ax) x = w->ax;
    if (strchr(w->text, '\n')) win_text_scaled(ui->win, x, y, w->text, c, sc);
    else draw_text_fit(ui, x, y, w->text, w->ax + w->aw - x, c, sc);
}

/* unscaled alpha blit of a 0xAARRGGBB icon, clipped to the window */
static void blit_icon(tk_ui_t *ui, const uint32_t *img, int iw, int ih, int dx, int dy, int amul) {
    int ww = win_width(ui->win);
    uint32_t *fb = win_pixels(ui->win);
    if (!img || !fb) return;
    for (int y = 0; y < ih; y++) {
        int py = dy + y;
        if (py < ui->clip_y0 || py >= ui->clip_y1) continue;
        for (int x = 0; x < iw; x++) {
            int px = dx + x;
            uint32_t s = img[(size_t)y * (size_t)iw + (size_t)x], a, d, ia;
            if (px < ui->clip_x0 || px >= ui->clip_x1) continue;
            a = ((s >> 24) * (uint32_t)amul) >> 8;
            if (!a) continue;
            d = fb[(size_t)py * (size_t)ww + (size_t)px];
            ia = 255u - a;
            fb[(size_t)py * (size_t)ww + (size_t)px] = 0xFF000000u |
                (((((s >> 16) & 255u) * a + ((d >> 16) & 255u) * ia + 127u) / 255u) << 16) |
                (((((s >>  8) & 255u) * a + ((d >>  8) & 255u) * ia + 127u) / 255u) <<  8) |
                 ((( (s       & 255u) * a + ( d        & 255u) * ia + 127u) / 255u));
        }
    }
}

static void draw_image(tk_ui_t *ui, tk_widget_t *w);

static void draw_image_button(tk_ui_t *ui, tk_widget_t *w) {
    int en = eff_enabled(w);
    int down = (ui->pressed == w && ui->hover == w && en);
    int hov = (ui->hover == w && en);
    int use = -1, nostate = !w->pimg[0] && !w->pimg[1];
    int ox = w->ax, oy = w->ay, oaw = w->aw, oah = w->ah, omode = w->imode;
    uint32_t *s_img = w->img, *s_sc = w->scache;
    int s_iw = w->iw, s_ih = w->ih, s_scw = w->scw, s_sch = w->sch, s_scs = w->scsmooth;

    if (down && w->pimg[1]) use = 1;
    else if ((down || hov) && w->pimg[0]) use = 0;

    if (w->iframe || (nostate && (hov || down))) {
        uint32_t fill = w->has_bg ? w->bg : ui->th.button;
        if (en && !w->has_bg) { if (down) fill = ui->th.button_down; else if (hov) fill = ui->th.button_hover; }
        draw_box(ui, w->ax, w->ay, w->aw, w->ah, fill, (ui->focus == w || hov) ? ui->th.border_hi : ui->th.border);
    }
    if (use >= 0) {
        w->img = w->pimg[use]; w->iw = w->pw[use]; w->ih = w->ph[use];
        w->scache = w->psc[use]; w->scw = w->pscw[use]; w->sch = w->psch[use]; w->scsmooth = w->pscs[use];
    } else if (down && !w->pimg[1]) {
        w->ax++; w->ay++;                       /* no pressed image: nudge */
    }
    if (w->iscale > 1 && s_img) {               /* integer-scaled picture, centered */
        int dw = s_iw * w->iscale, dh = s_ih * w->iscale;
        w->ax += (w->aw - dw) / 2; w->ay += (w->ah - dh) / 2;
        w->aw = dw; w->ah = dh;
        w->imode = TK_IMAGE_STRETCH;
    }
    draw_image(ui, w);
    w->aw = oaw; w->ah = oah; w->imode = omode;
    if (use >= 0) {
        w->psc[use] = w->scache; w->pscw[use] = w->scw; w->psch[use] = w->sch; w->pscs[use] = w->scsmooth;
        w->img = s_img; w->iw = s_iw; w->ih = s_ih;
        w->scache = s_sc; w->scw = s_scw; w->sch = s_sch; w->scsmooth = s_scs;
    }
    w->ax = ox; w->ay = oy;
    if (ui->focus == w && w->aw > 6 && w->ah > 6)
        win_rect(ui->win, w->ax + 2, w->ay + 2, w->aw - 4, w->ah - 4, ui->th.border);
}

static void draw_button(tk_ui_t *ui, tk_widget_t *w) {
    if (w->ibtn) { draw_image_button(ui, w); return; }
    int en = eff_enabled(w);
    int down = (ui->pressed == w && ui->hover == w && en);
    int hov = (ui->hover == w && en);
    int on = (w->toggle && w->checked);
    uint32_t fill = w->has_bg ? w->bg : ui->th.button;
    uint32_t border = ui->th.border;
    int tw = 0, thh = 0, x, y, sc = wscale(w);
    int hasi = w->img != NULL, hast = w->text && *w->text;
    int cw, cx;

    if (en && !w->has_bg) {
        if (down) fill = ui->th.button_down;
        else if (on) fill = ui->th.button_down;
        else if (hov) fill = ui->th.button_hover;
    }
    if (ui->focus == w) border = ui->th.border_hi;
    if (on) border = ui->th.accent;

    if (w->flat) {
        /* flat: no frame until hovered / pressed / toggled on */
        if (down || on || hov) draw_box(ui, w->ax, w->ay, w->aw, w->ah, fill, on ? ui->th.accent : ui->th.border_hi);
        else if (w->has_bg) win_fill_rect(ui->win, w->ax, w->ay, w->aw, w->ah, w->bg);
    } else {
        draw_box(ui, w->ax, w->ay, w->aw, w->ah, fill, border);
        if (ui->focus == w && w->aw > 6 && w->ah > 6)
            win_rect(ui->win, w->ax + 2, w->ay + 2, w->aw - 4, w->ah - 4, ui->th.border);
    }

    if (hast) text_size(ui, w->text, sc, &tw, &thh);
    cw = (hasi ? w->iw : 0) + (hasi && hast ? 6 : 0) + (hast ? tw : 0);
    cx = w->ax + (w->aw - cw) / 2 + (down ? 1 : 0);
    if (cx < w->ax + 2) cx = w->ax + 2;
    if (hasi) {
        blit_icon(ui, w->img, w->iw, w->ih, cx, w->ay + (w->ah - w->ih) / 2 + (down ? 1 : 0), en ? 256 : 110);
        cx += w->iw + (hast ? 6 : 0);
    }
    if (hast) {
        x = cx;
        y = w->ay + (w->ah - thh) / 2 + (down ? 1 : 0);
        draw_text_fit(ui, x, y, w->text, w->ax + w->aw - 2 - x,
                      en ? wfg(w) : ui->th.fg_dim, sc);
    }
}

static void draw_check(tk_ui_t *ui, tk_widget_t *w) {
    int en = eff_enabled(w);
    int sc = wscale(w);
    int bs = BOX_SZ * sc;                       /* glyph grows with the text */
    int bx = w->ax, by = w->ay + (w->ah - bs) / 2;
    uint32_t border = (ui->focus == w || ui->hover == w) && en ? ui->th.border_hi : ui->th.border;
    int th = text_h(ui, sc);
    if (w->has_bg) win_fill_rect(ui->win, w->ax, w->ay, w->aw, w->ah, w->bg);

    if (w->kind == K_CHECK) {
        draw_box(ui, bx, by, bs, bs, ui->th.field, border);
        if (w->checked) {
            uint32_t c = en ? ui->th.accent : ui->th.fg_dim;
            for (int k = 0; k < 2 * sc; k++) {
                win_line(ui->win, bx + 2 * sc, by + 6 * sc - k, bx + 4 * sc, by + 8 * sc - k, c);
                win_line(ui->win, bx + 4 * sc, by + 8 * sc - k, bx + 9 * sc, by + 3 * sc - k, c);
            }
        }
    } else {
        int cx = bx + bs / 2, cy = by + bs / 2;
        win_fill_circle(ui->win, cx, cy, bs / 2, ui->th.field);
        win_circle(ui->win, cx, cy, bs / 2, border);
        if (w->checked)
            win_fill_circle(ui->win, cx, cy, 3 * sc, en ? ui->th.accent : ui->th.fg_dim);
    }
    if (w->text && *w->text) {
        int tx = w->ax + bs + 6;
        draw_text_fit(ui, tx, w->ay + (w->ah - th) / 2, w->text,
                      w->ax + w->aw - tx, en ? wfg(w) : ui->th.fg_dim, sc);
    }
}

/* caret / scroll helpers for textbox */
static int text_char(tk_widget_t *w, int i) {
    return w->password ? '*' : (unsigned char)w->buf[i];
}

static int text_span_w(tk_ui_t *ui, tk_widget_t *w, int from, int to) {
    int acc = 0, sc = wscale(w);
    for (int i = from; i < to; i++) acc += char_w(ui, text_char(w, i), sc);
    return acc;
}

static void text_fix_scroll(tk_ui_t *ui, tk_widget_t *w) {
    int avail = imax(1, w->aw - 8);
    if (w->cursor < w->scroll) w->scroll = w->cursor;
    while (w->scroll < w->cursor && text_span_w(ui, w, w->scroll, w->cursor) > avail - 2)
        w->scroll++;
    if (w->scroll < 0) w->scroll = 0;
}

static void draw_text(tk_ui_t *ui, tk_widget_t *w) {
    int en = eff_enabled(w);
    int focused = (ui->focus == w);
    int sc = wscale(w);
    int th = text_h(ui, sc);
    int x = w->ax + 4, ty = w->ay + (w->ah - th) / 2;
    int avail = imax(0, w->aw - 8);
    uint32_t fg = en ? wfg(w) : ui->th.fg_dim;
    uint32_t fill = w->has_bg ? w->bg : ui->th.field;

    draw_box(ui, w->ax, w->ay, w->aw, w->ah, fill, focused ? ui->th.border_hi : ui->th.border);

    if (w->len == 0 && w->hint && *w->hint && !focused) {
        draw_text_fit(ui, x, ty, w->hint, avail, ui->th.fg_dim, sc);
        return;
    }
    text_fix_scroll(ui, w);
    {
        char b[2] = {0, 0};
        int acc = 0;
        for (int i = w->scroll; i < w->len; i++) {
            int ch = text_char(w, i);
            int cw = char_w(ui, ch, sc);
            if (acc + cw > avail) break;
            b[0] = (char)ch;
            win_text_scaled(ui->win, x + acc, ty, b, fg, sc);
            acc += cw;
        }
    }
    if (focused && ui->caret_on && en) {
        int cx = x + text_span_w(ui, w, w->scroll, w->cursor);
        if (cx <= x + avail)
            win_fill_rect(ui->win, cx, w->ay + 3, 1, imax(1, w->ah - 6), fg);
    }
}

static int slider_thumb_x(tk_widget_t *w) {
    int usable = imax(1, w->aw - SLIDER_THUMB);
    int range = w->max - w->min;
    if (range <= 0) return w->ax;
    return w->ax + (int)(((long)(w->value - w->min) * usable) / range);
}

static void draw_slider_v(tk_ui_t *ui, tk_widget_t *w) {
    int en = eff_enabled(w);
    int cx = w->ax + w->aw / 2;
    int usable = imax(1, w->ah - SLIDER_THUMB);
    int range = w->max - w->min;
    int ty = w->ay + (range > 0 ? (int)(((long)(w->max - w->value) * usable) / range) : 0);
    int tw = imin(imax(4, w->aw - 4), 16);
    uint32_t tfill = ui->th.button;
    if (w->has_bg) win_fill_rect(ui->win, w->ax, w->ay, w->aw, w->ah, w->bg);
    draw_box(ui, cx - 2, w->ay, 5, w->ah, ui->th.field, ui->th.border);
    if (ty + SLIDER_THUMB / 2 < w->ay + w->ah - 1)
        win_fill_rect(ui->win, cx - 1, ty + SLIDER_THUMB / 2, 3,
                      w->ay + w->ah - 1 - (ty + SLIDER_THUMB / 2), en ? ui->th.accent : ui->th.fg_dim);
    if (en && ui->pressed == w) tfill = ui->th.button_down;
    else if (en && ui->hover == w) tfill = ui->th.button_hover;
    draw_box(ui, cx - tw / 2, ty, tw, SLIDER_THUMB, tfill,
             ui->focus == w ? ui->th.border_hi : ui->th.border);
}

static void draw_slider(tk_ui_t *ui, tk_widget_t *w) {
    int en = eff_enabled(w);
    if (w->vertical) { draw_slider_v(ui, w); return; }
    int cy = w->ay + w->ah / 2;
    int tx = slider_thumb_x(w);
    int th = imax(4, w->ah - 4);
    uint32_t tfill = ui->th.button;
    if (w->has_bg) win_fill_rect(ui->win, w->ax, w->ay, w->aw, w->ah, w->bg);
    draw_box(ui, w->ax, cy - 2, w->aw, 5, ui->th.field, ui->th.border);
    if (tx + SLIDER_THUMB / 2 > w->ax + 1)
        win_fill_rect(ui->win, w->ax + 1, cy - 1, tx + SLIDER_THUMB / 2 - w->ax - 1, 3,
                      en ? ui->th.accent : ui->th.fg_dim);
    if (en && ui->pressed == w) tfill = ui->th.button_down;
    else if (en && ui->hover == w) tfill = ui->th.button_hover;
    draw_box(ui, tx, cy - th / 2, SLIDER_THUMB, th, tfill,
             ui->focus == w ? ui->th.border_hi : ui->th.border);
}

/* sin(a) * 1000 for a = 0..90 step 5 degrees */
static const short knob_sin[19] = {0, 87, 174, 259, 342, 423, 500, 574, 643, 707,
                                   766, 819, 866, 906, 940, 966, 985, 996, 1000};

static int knob_sin_deg(int deg) {            /* any integer degrees, result *1000 */
    int neg = 0, i, f;
    deg %= 360; if (deg < 0) deg += 360;
    if (deg >= 180) { neg = 1; deg -= 180; }
    if (deg > 90) deg = 180 - deg;
    i = deg / 5; f = deg % 5;
    {
        int a = knob_sin[i], b = knob_sin[i < 18 ? i + 1 : 18];
        int v = a + (b - a) * f / 5;
        return neg ? -v : v;
    }
}

static void knob_pt(int cx, int cy, int r, int deg, int *px, int *py) {
    *px = cx + (r * knob_sin_deg(deg + 90)) / 1000;     /* cos */
    *py = cy + (r * knob_sin_deg(deg)) / 1000;
}

static void knob_dot(tk_ui_t *ui, int x, int y, int s, uint32_t c) {
    win_fill_rect(ui->win, x - s / 2, y - s / 2, s, s, c);
}

static void draw_knob(tk_ui_t *ui, tk_widget_t *w) {
    int en = eff_enabled(w);
    int d = imin(w->aw, w->ah) - 2;
    int r = d / 2, cx = w->ax + w->aw / 2, cy = w->ay + w->ah / 2;
    int range = w->max - w->min;
    int sweep = 0, i;
    uint32_t body = ui->th.button;
    if (d < 10) return;
    if (w->has_bg) win_fill_rect(ui->win, w->ax, w->ay, w->aw, w->ah, w->bg);
    if (range > 0) sweep = (int)(((long)iclamp(w->value - w->min, 0, range) * 270) / range);
    /* value arc just outside the body: dots every 6 degrees */
    for (i = 0; i <= 270; i += 6) {
        int px, py;
        uint32_t col = (i <= sweep && en) ? ui->th.accent : ui->th.border;
        knob_pt(cx, cy, r, 135 + i, &px, &py);
        knob_dot(ui, px, py, d >= 30 ? 2 : 1, col);
    }
    /* body: filled disc via scanlines */
    {
        int br = imax(3, r - 5);
        if (en && ui->pressed == w) body = ui->th.button_down;
        else if (en && ui->hover == w) body = ui->th.button_hover;
        for (int yy = -br; yy <= br; yy++) {
            int hw = 0;
            while ((hw + 1) * (hw + 1) + yy * yy <= br * br) hw++;
            win_fill_rect(ui->win, cx - hw, cy + yy, hw * 2 + 1, 1, body);
            if (yy == -br || yy == br || hw * hw + yy * yy >= (br - 1) * (br - 1))
                win_fill_rect(ui->win, cx - hw, cy + yy, 1, 1, ui->focus == w ? ui->th.border_hi : ui->th.border),
                win_fill_rect(ui->win, cx + hw, cy + yy, 1, 1, ui->focus == w ? ui->th.border_hi : ui->th.border);
        }
        /* pointer line from near the center to the rim */
        for (int rr = br / 3; rr <= br - 2; rr++) {
            int px, py;
            knob_pt(cx, cy, rr, 135 + sweep, &px, &py);
            win_fill_rect(ui->win, px, py, 2, 2, en ? ui->th.fg : ui->th.fg_dim);
        }
    }
}

static void draw_dropdown(tk_ui_t *ui, tk_widget_t *w) {
    int en = eff_enabled(w);
    int sc = wscale(w);
    int th = text_h(ui, sc);
    int ty = w->ay + (w->ah - th) / 2;
    int aw_btn = imax(12, th + 4);
    uint32_t fill = w->has_bg ? w->bg : ui->th.field;
    uint32_t fg = en ? wfg(w) : ui->th.fg_dim;
    uint32_t bfill = ui->th.button;
    if (en && ui->hover == w) bfill = ui->th.button_hover;
    draw_box(ui, w->ax, w->ay, w->aw, w->ah, fill, ui->focus == w ? ui->th.border_hi : ui->th.border);
    win_fill_rect(ui->win, w->ax + w->aw - aw_btn - 1, w->ay + 1, aw_btn, w->ah - 2, bfill);
    /* down arrow */
    {
        int ax_ = w->ax + w->aw - aw_btn / 2 - 1, ay_ = w->ay + w->ah / 2 - 1;
        for (int i = 0; i < 4; i++)
            win_fill_rect(ui->win, ax_ - 3 + i, ay_ + i, 7 - 2 * i, 1, fg);
    }
    if (w->sel >= 0 && w->sel < w->count)
        draw_text_fit(ui, w->ax + 4, ty, w->items[w->sel], w->aw - aw_btn - 10, fg, sc);
}

static void draw_progress(tk_ui_t *ui, tk_widget_t *w) {
    int range = w->max - w->min;
    int inner = imax(0, w->aw - 2);
    int fillw = 0;
    draw_box(ui, w->ax, w->ay, w->aw, w->ah, ui->th.field, ui->th.border);
    if (range > 0) fillw = (int)(((long)iclamp(w->value - w->min, 0, range) * inner) / range);
    if (fillw > 0)
        win_fill_rect(ui->win, w->ax + 1, w->ay + 1, fillw, imax(0, w->ah - 2),
                      w->has_fg ? w->fg : ui->th.accent);
}

/* ---- list geometry ---- */
static int list_row_h(tk_ui_t *ui, tk_widget_t *w) { return text_h(ui, wscale(w)) + 4; }
static int sb_w(tk_widget_t *w) { return SB_W * wscale(w); }

static int list_rows(tk_ui_t *ui, tk_widget_t *w) {
    int r = (w->ah - 2) / list_row_h(ui, w);
    return r < 1 ? 1 : r;
}

static int list_has_sb(tk_ui_t *ui, tk_widget_t *w) {
    return w->count > list_rows(ui, w);
}

static void list_clamp(tk_ui_t *ui, tk_widget_t *w) {
    int rows = list_rows(ui, w);
    int maxtop = imax(0, w->count - rows);
    w->top = iclamp(w->top, 0, maxtop);
}

static void list_show_sel(tk_ui_t *ui, tk_widget_t *w) {
    int rows = list_rows(ui, w);
    if (w->sel < 0) return;
    if (w->sel < w->top) w->top = w->sel;
    if (w->sel >= w->top + rows) w->top = w->sel - rows + 1;
    list_clamp(ui, w);
}

/* thumb geometry: track at y0, height th; thumb at ty, height tl */
static void list_thumb(tk_ui_t *ui, tk_widget_t *w, int *y0, int *th, int *ty, int *tl) {
    int rows = list_rows(ui, w);
    int track = imax(1, w->ah - 2);
    int len = imax(12, track * rows / imax(1, w->count));
    int span = imax(0, w->count - rows);
    int off;
    if (len > track) len = track;
    off = span > 0 ? (track - len) * w->top / span : 0;
    *y0 = w->ay + 1; *th = track; *tl = len; *ty = w->ay + 1 + imax(0, off);
}

static void draw_list(tk_ui_t *ui, tk_widget_t *w) {
    int en = eff_enabled(w);
    int sc = wscale(w), sbw = sb_w(w);
    int rh = list_row_h(ui, w), th = text_h(ui, sc);
    int rows = list_rows(ui, w);
    int sb = list_has_sb(ui, w);
    int textw = w->aw - 2 - (sb ? sbw : 0) - 6;
    draw_box(ui, w->ax, w->ay, w->aw, w->ah, w->has_bg ? w->bg : ui->th.field,
             ui->focus == w ? ui->th.border_hi : ui->th.border);
    list_clamp(ui, w);
    for (int r = 0; r < rows; r++) {
        int idx = w->top + r;
        int ry = w->ay + 1 + r * rh;
        uint32_t c = en ? wfg(w) : ui->th.fg_dim;
        if (idx >= w->count) break;
        if (ry + rh > w->ay + w->ah - 1) break;
        if (idx == w->sel) {
            win_fill_rect(ui->win, w->ax + 1, ry, w->aw - 2 - (sb ? sbw : 0), rh,
                          en ? ui->th.accent : ui->th.fg_dim);
            c = ui->th.accent_fg;
        }
        draw_text_fit(ui, w->ax + 4, ry + (rh - th) / 2, w->items[idx], textw, c, sc);
    }
    if (sb) {
        int y0, tlen, ty, tl;
        int sx = w->ax + w->aw - 1 - sbw;
        list_thumb(ui, w, &y0, &tlen, &ty, &tl);
        win_fill_rect(ui->win, sx, w->ay + 1, sbw, w->ah - 2, ui->th.panel);
        win_fill_rect(ui->win, sx, w->ay + 1, 1, w->ah - 2, ui->th.border);
        draw_box(ui, sx + 1, ty, sbw - 1, tl,
                 ui->list_drag && ui->pressed == w ? ui->th.button_down : ui->th.button,
                 ui->th.border);
    }
}

static void draw_sep(tk_ui_t *ui, tk_widget_t *w) {
    if (w->aw >= w->ah)
        win_fill_rect(ui->win, w->ax, w->ay + w->ah / 2, w->aw, 1, ui->th.border);
    else
        win_fill_rect(ui->win, w->ax + w->aw / 2, w->ay, 1, w->ah, ui->th.border);
}

/* ---- image ----
 * The destination rectangle is chosen by mode. When the picture has to be
 * scaled, a scaled copy (nearest or bilinear) is rendered once and cached in
 * the widget; it is only rebuilt when the destination size, the smoothing
 * flag or the picture changes. The copy is then blitted with per-pixel alpha
 * (straight, non-premultiplied), clipped to the widget and the window.
 * A color key forces nearest-neighbour (blending would smear the key). */
static void scale_nearest(const uint32_t *src, int iw, int ih, uint32_t *dst, int dw, int dh)
{
    int x, y;
    int64_t step = ((int64_t)iw << 16) / dw;
    for (y = 0; y < dh; y++) {
        int sy = (int)(((int64_t)y * ih) / dh);
        const uint32_t *srow;
        int64_t sx16 = step / 2;                 /* sample at pixel centres */
        if (sy >= ih) sy = ih - 1;
        srow = src + (size_t)sy * (size_t)iw;
        for (x = 0; x < dw; x++) {
            int sx = (int)(sx16 >> 16);
            sx16 += step;
            if (sx >= iw) sx = iw - 1;
            dst[(size_t)y * (size_t)dw + (size_t)x] = srow[sx];
        }
    }
}

static uint32_t lerp4(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, uint32_t fx, uint32_t fy)
{
    uint32_t w00 = (256u - fx) * (256u - fy), w10 = fx * (256u - fy);
    uint32_t w01 = (256u - fx) * fy,          w11 = fx * fy;
    uint32_t out = 0;
    int sh;
    for (sh = 0; sh < 32; sh += 8) {
        uint32_t v = (((c00 >> sh) & 255u) * w00 + ((c10 >> sh) & 255u) * w10 +
                      ((c01 >> sh) & 255u) * w01 + ((c11 >> sh) & 255u) * w11 + 32768u) >> 16;
        if (v > 255u) v = 255u;
        out |= v << sh;
    }
    return out;
}

static void scale_bilinear(const uint32_t *src, int iw, int ih, uint32_t *dst, int dw, int dh)
{
    int x, y;
    for (y = 0; y < dh; y++) {
        int64_t fy = ((((int64_t)(2 * y + 1) * ih) << 7) / dh) - 128;   /* 1/256 px */
        int y0, y1;
        uint32_t wy;
        const uint32_t *r0, *r1;
        if (fy < 0) fy = 0;
        y0 = (int)(fy >> 8);
        wy = (uint32_t)(fy & 255);
        if (y0 >= ih - 1) { y0 = ih - 1; y1 = y0; wy = 0; } else y1 = y0 + 1;
        r0 = src + (size_t)y0 * (size_t)iw;
        r1 = src + (size_t)y1 * (size_t)iw;
        for (x = 0; x < dw; x++) {
            int64_t fx = ((((int64_t)(2 * x + 1) * iw) << 7) / dw) - 128;
            int x0, x1;
            uint32_t wx;
            if (fx < 0) fx = 0;
            x0 = (int)(fx >> 8);
            wx = (uint32_t)(fx & 255);
            if (x0 >= iw - 1) { x0 = iw - 1; x1 = x0; wx = 0; } else x1 = x0 + 1;
            dst[(size_t)y * (size_t)dw + (size_t)x] = lerp4(r0[x0], r0[x1], r1[x0], r1[x1], wx, wy);
        }
    }
}

/* returns the pixels to blit for a dw x dh destination (the original when no
 * scaling is needed, the cache otherwise) or NULL on failure */
static const uint32_t *image_pixels_for(tk_widget_t *w, int dw, int dh)
{
    int smooth = (w->smooth && !w->has_key) ? 1 : 0;
    uint32_t *nb;
    if (dw == w->iw && dh == w->ih) return w->img;
    if (w->scache && w->scw == dw && w->sch == dh && w->scsmooth == smooth)
        return w->scache;
    if (dw <= 0 || dh <= 0 || (uint64_t)dw * (uint64_t)dh > IMG_MAX_PIXELS) return NULL;
    nb = (uint32_t *)malloc((size_t)dw * (size_t)dh * 4u);
    if (!nb) return NULL;
    if (smooth) scale_bilinear(w->img, w->iw, w->ih, nb, dw, dh);
    else        scale_nearest(w->img, w->iw, w->ih, nb, dw, dh);
    free(w->scache);
    w->scache = nb;
    w->scw = dw; w->sch = dh; w->scsmooth = smooth;
    return nb;
}

static void draw_image(tk_ui_t *ui, tk_widget_t *w)
{
    win_t *win = ui->win;
    int ww = win_width(win), wh = win_height(win);
    uint32_t *fb = win_pixels(win);
    int iw = w->iw, ih = w->ih;
    int dx, dy, dw, dh, x0, y0, x1, y1, x, y, amul;
    const uint32_t *src;

    if (w->has_bg) win_fill_rect(win, w->ax, w->ay, w->aw, w->ah, w->bg);
    if (!w->img || !fb || iw <= 0 || ih <= 0 || w->aw <= 0 || w->ah <= 0) return;

    switch (w->imode) {
    case TK_IMAGE_STRETCH:
        dx = w->ax; dy = w->ay; dw = w->aw; dh = w->ah;
        break;
    case TK_IMAGE_FIT:
        if ((int64_t)w->aw * ih <= (int64_t)w->ah * iw) {
            dw = w->aw;
            dh = (int)((int64_t)ih * w->aw / iw);
        } else {
            dh = w->ah;
            dw = (int)((int64_t)iw * w->ah / ih);
        }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        dx = w->ax + (w->aw - dw) / 2;
        dy = w->ay + (w->ah - dh) / 2;
        break;
    case TK_IMAGE_TOPLEFT:
        dx = w->ax; dy = w->ay; dw = iw; dh = ih;
        break;
    default: /* TK_IMAGE_CENTER */
        dx = w->ax + (w->aw - iw) / 2;
        dy = w->ay + (w->ah - ih) / 2;
        dw = iw; dh = ih;
        break;
    }
    if (dw <= 0 || dh <= 0) return;

    /* clip to the widget, window buffer and current damaged rect */
    x0 = imax(dx, imax(w->ax, imax(0, ui->clip_x0)));
    y0 = imax(dy, imax(w->ay, imax(0, ui->clip_y0)));
    x1 = imin(dx + dw, imin(w->ax + w->aw, imin(ww, ui->clip_x1)));
    y1 = imin(dy + dh, imin(w->ay + w->ah, imin(wh, ui->clip_y1)));
    if (x0 >= x1 || y0 >= y1) return;

    src = image_pixels_for(w, dw, dh);
    if (!src) return;
    amul = eff_enabled(w) ? 256 : 128;          /* disabled = half transparent */

    for (y = y0; y < y1; y++) {
        const uint32_t *srow = src + (size_t)(y - dy) * (size_t)dw;
        uint32_t *drow = fb + (size_t)y * (size_t)ww;
        for (x = x0; x < x1; x++) {
            uint32_t s = srow[x - dx], a;
            if (w->has_key && (s & 0x00FFFFFFu) == w->key) continue;
            a = ((s >> 24) * (uint32_t)amul) >> 8;
            if (a == 0) continue;
            if (a >= 255) {
                drow[x] = s | 0xFF000000u;
            } else {
                uint32_t d = drow[x], ia = 255u - a;
                uint32_t r = (((s >> 16) & 255u) * a + ((d >> 16) & 255u) * ia + 127u) / 255u;
                uint32_t g = (((s >>  8) & 255u) * a + ((d >>  8) & 255u) * ia + 127u) / 255u;
                uint32_t b = (( s        & 255u) * a + ( d        & 255u) * ia + 127u) / 255u;
                drow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* popup layer: context menus                                          */
/* A popup is drawn after everything else and sees events first. While  */
/* it is open it is modal: a click outside closes it (and is swallowed),*/
/* Esc closes it, Up/Down/Enter drive it.                               */
/* ------------------------------------------------------------------ */

#define POP_SEP_H 5

static int pop_row_h(tk_ui_t *ui)  { return text_h(ui, ui->text_scale) + 6; }
static int pop_item_h(tk_ui_t *ui, int i) { return (ui->pop.flags[i] & POP_SEP) ? POP_SEP_H : pop_row_h(ui); }

static void pop_free(tk_ui_t *ui) {
    for (int i = 0; i < ui->pop.count; i++) free(ui->pop.items[i]);
    free(ui->pop.items);
    free(ui->pop.flags);
    memset(&ui->pop, 0, sizeof(ui->pop));
}

static void pop_close(tk_ui_t *ui) {
    if (!ui->pop.active) return;
    pop_free(ui);
    mark_dirty(ui);
}

/* item index under window y, or -1 (separators / outside count as -1) */
static int pop_index_at(tk_ui_t *ui, int x, int y) {
    int cy = ui->pop.y + 2;
    if (x < ui->pop.x || x >= ui->pop.x + ui->pop.w || y < ui->pop.y || y >= ui->pop.y + ui->pop.h)
        return -1;
    for (int i = 0; i < ui->pop.count; i++) {
        int h = pop_item_h(ui, i);
        if (y >= cy && y < cy + h) return (ui->pop.flags[i] & (POP_SEP | POP_DIS)) ? -1 : i;
        cy += h;
    }
    return -1;
}

static void pop_move(tk_ui_t *ui, int dir) {
    int n = ui->pop.count, i = ui->pop.hot;
    if (n <= 0) return;
    for (int k = 0; k < n; k++) {
        i = i < 0 ? (dir > 0 ? 0 : n - 1) : (i + dir + n) % n;
        if (!(ui->pop.flags[i] & (POP_SEP | POP_DIS))) { ui->pop.hot = i; mark_dirty(ui); return; }
    }
}

static void pop_activate(tk_ui_t *ui, int idx) {
    tk_menu_cb_t cb = ui->pop.cb;
    void *user = ui->pop.user;
    pop_close(ui);                       /* close first: the callback may open another popup */
    if (idx >= 0 && cb) cb(ui, idx, user);
}

static int pop_event(tk_ui_t *ui, const win_event_t *e) {
    switch (e->type) {
    case WIN_EV_MOUSE_MOVE: {
        int h = pop_index_at(ui, e->x, e->y);
        if (h != ui->pop.hot) { ui->pop.hot = h; mark_dirty(ui); }
        return 1;
    }
    case WIN_EV_MOUSE_DOWN: {
        int h = pop_index_at(ui, e->x, e->y);
        int inside = e->x >= ui->pop.x && e->x < ui->pop.x + ui->pop.w &&
                     e->y >= ui->pop.y && e->y < ui->pop.y + ui->pop.h;
        /* activate on press (a menu opened by a right-press would otherwise
         * trigger itself on the matching release) */
        if (h >= 0) pop_activate(ui, h);
        else if (!inside) pop_close(ui);
        return 1;
    }
    case WIN_EV_MOUSE_UP:
        return 1;
    case WIN_EV_MOUSE_LEAVE:
        ui->pop.hot = -1; mark_dirty(ui);
        return 1;
    case WIN_EV_MOUSE_WHEEL:
        return 1;
    case WIN_EV_KEY: {
        int k = e->keycode, a = e->ascii;
        if (a == 27) { pop_close(ui); return 1; }
        if (k == KEY_ARROW_DOWN) { pop_move(ui, +1); return 1; }
        if (k == KEY_ARROW_UP)   { pop_move(ui, -1); return 1; }
        if (is_enter(e) || a == ' ') { if (ui->pop.hot >= 0) pop_activate(ui, ui->pop.hot); return 1; }
        return 1;
    }
    default:
        return 0;
    }
}

static void pop_draw(tk_ui_t *ui) {
    int cy, sc, th;
    if (!ui->pop.active) return;
    sc = ui->text_scale;
    th = text_h(ui, sc);
    draw_box(ui, ui->pop.x, ui->pop.y, ui->pop.w, ui->pop.h, ui->th.panel, ui->th.border_hi);
    cy = ui->pop.y + 2;
    for (int i = 0; i < ui->pop.count; i++) {
        int h = pop_item_h(ui, i);
        if (ui->pop.flags[i] & POP_SEP) {
            win_fill_rect(ui->win, ui->pop.x + 4, cy + h / 2, ui->pop.w - 8, 1, ui->th.border);
        } else {
            int dis = (ui->pop.flags[i] & POP_DIS) != 0;
            uint32_t c = dis ? ui->th.fg_dim : ui->th.fg;
            if (i == ui->pop.hot) {
                win_fill_rect(ui->win, ui->pop.x + 2, cy, ui->pop.w - 4, h, ui->th.accent);
                c = ui->th.accent_fg;
            }
            draw_text_fit(ui, ui->pop.x + 10, cy + (h - th) / 2, ui->pop.items[i],
                          ui->pop.w - 20, c, sc);
        }
        cy += h;
    }
}

void tk_popup_menu(tk_ui_t *ui, int x, int y, const char *const *items, int count,
                   tk_menu_cb_t cb, void *user) {
    int maxw = 0, total = 0, ww, wh;
    if (!ui || !items || count <= 0) return;
    pop_close(ui);
    ui->pop.items = (char **)calloc((size_t)count, sizeof(char *));
    ui->pop.flags = (unsigned char *)calloc((size_t)count, 1);
    if (!ui->pop.items || !ui->pop.flags) { free(ui->pop.items); free(ui->pop.flags); memset(&ui->pop, 0, sizeof(ui->pop)); return; }
    ui->pop.count = count;                  /* items[] entries are filled below; pop_free copes with NULLs */
    for (int i = 0; i < count; i++) {
        const char *t = items[i] ? items[i] : "";
        if (t[0] == '-' && t[1] == 0) ui->pop.flags[i] = POP_SEP;
        else if (t[0] == '!') { ui->pop.flags[i] = POP_DIS; t++; }
        ui->pop.items[i] = dup_str(ui->pop.flags[i] & POP_SEP ? "" : t);
        if (!(ui->pop.flags[i] & POP_SEP)) maxw = imax(maxw, str_w(ui, ui->pop.items[i], ui->text_scale));
        total += pop_item_h(ui, i);
    }
    ui->pop.w = maxw + 20 + 4;
    ui->pop.h = total + 4;
    ww = win_width(ui->win); wh = win_height(ui->win);
    if (x + ui->pop.w > ww) x = ww - ui->pop.w;
    if (y + ui->pop.h > wh) y = (y - ui->pop.h >= 0) ? y - ui->pop.h : wh - ui->pop.h;
    ui->pop.x = imax(0, x);
    ui->pop.y = imax(0, y);
    ui->pop.hot = -1;
    ui->pop.cb = cb;
    ui->pop.user = user;
    ui->pop.active = 1;
    mark_dirty(ui);
}

void tk_popup_close(tk_ui_t *ui)  { if (ui) pop_close(ui); }
int  tk_popup_active(tk_ui_t *ui) { return ui ? ui->pop.active : 0; }

static int panel_has_sb(tk_widget_t *p) {
    return p->scrollable && p->layout != TK_LAYOUT_HBOX && p->content_h > p->ah;
}

static void panel_thumb(tk_widget_t *p, int *ty, int *tl) {
    int track = imax(1, p->ah - 2);
    int maxs = imax(1, p->content_h - p->ah);
    int len = imax(12, (int)((long)track * p->ah / imax(1, p->content_h)));
    if (len > track) len = track;
    *tl = len;
    *ty = p->ay + 1 + (int)((long)(track - len) * p->sy / maxs);
}

static void draw_scroll_children(tk_ui_t *ui, tk_widget_t *w) {
    int ww = win_width(ui->win), wh = win_height(ui->win);
    uint32_t *fb = win_pixels(ui->win);
    int x0 = imax(0, w->ax), x1 = imin(ww, w->ax + w->aw);
    int a0 = imax(0, w->ay - w->sy), a1 = imax(0, imin(wh, w->ay));            /* rows above */
    int b0 = imax(0, imin(wh, w->ay + w->ah));
    int b1 = imax(b0, imin(wh, w->ay - w->sy + w->content_h));                 /* rows below */
    uint32_t *sa = NULL, *sb_ = NULL;
    int cw = x1 - x0;
    if (fb && cw > 0) {
        if (a1 > a0) {
            sa = (uint32_t *)malloc((size_t)cw * (size_t)(a1 - a0) * 4);
            if (sa) for (int y = a0; y < a1; y++)
                memcpy(sa + (size_t)(y - a0) * cw, fb + (size_t)y * ww + x0, (size_t)cw * 4);
        }
        if (b1 > b0) {
            sb_ = (uint32_t *)malloc((size_t)cw * (size_t)(b1 - b0) * 4);
            if (sb_) for (int y = b0; y < b1; y++)
                memcpy(sb_ + (size_t)(y - b0) * cw, fb + (size_t)y * ww + x0, (size_t)cw * 4);
        }
    }
    draw_children(ui, w);
    if (sa) for (int y = a0; y < a1; y++)
        memcpy(fb + (size_t)y * ww + x0, sa + (size_t)(y - a0) * cw, (size_t)cw * 4);
    if (sb_) for (int y = b0; y < b1; y++)
        memcpy(fb + (size_t)y * ww + x0, sb_ + (size_t)(y - b0) * cw, (size_t)cw * 4);
    free(sa); free(sb_);
    if (panel_has_sb(w)) {
        int ty, tl;
        int sx = w->ax + w->aw - SB_W - 1;
        panel_thumb(w, &ty, &tl);
        win_fill_rect(ui->win, sx, w->ay + 1, SB_W, w->ah - 2, ui->th.panel);
        win_fill_rect(ui->win, sx, w->ay + 1, 1, w->ah - 2, ui->th.border);
        draw_box(ui, sx + 1, ty, SB_W - 1, tl,
                 ui->sb_drag && ui->pressed == w ? ui->th.button_down : ui->th.button, ui->th.border);
    }
}

static void panel_scroll_set(tk_widget_t *p, int y) {
    y = iclamp(y, 0, imax(0, p->content_h - p->ah));
    if (y == p->sy) return;
    p->sy = y;
    p->ui->layout_dirty = 1;
    mark_dirty(p->ui);
}

static int widget_hits_clip(tk_ui_t *ui, tk_widget_t *w) {
    return w->ax < ui->clip_x1 && w->ax + w->aw > ui->clip_x0 &&
           w->ay < ui->clip_y1 && w->ay + w->ah > ui->clip_y0;
}

static void draw_widget(tk_ui_t *ui, tk_widget_t *w) {
    if (!w->visible) return;
    if (w->kind != K_PANEL && !widget_hits_clip(ui, w)) return;
    switch (w->kind) {
        case K_PANEL:    draw_panel(ui, w); break;
        case K_LABEL:    draw_label(ui, w); break;
        case K_BUTTON:   draw_button(ui, w); break;
        case K_CHECK:
        case K_RADIO:    draw_check(ui, w); break;
        case K_TEXT:     draw_text(ui, w); break;
        case K_SLIDER:   draw_slider(ui, w); break;
        case K_KNOB:     draw_knob(ui, w); break;
        case K_DROPDOWN: draw_dropdown(ui, w); break;
        case K_PROGRESS: draw_progress(ui, w); break;
        case K_LIST:     draw_list(ui, w); break;
        case K_SEP:      draw_sep(ui, w); break;
        case K_IMAGE:    draw_image(ui, w); break;
        case K_CANVAS:
            if (w->draw_cb) w->draw_cb(w, ui->win, w->ax, w->ay, w->aw, w->ah, w->user);
            else win_fill_rect(ui->win, w->ax, w->ay, w->aw, w->ah, ui->th.field);
            break;
        default: break;
    }
    if (w->kind == K_PANEL && w->scrollable) draw_scroll_children(ui, w);
    else draw_children(ui, w);
}

static void draw_children(tk_ui_t *ui, tk_widget_t *w) {
    for (tk_widget_t *c = w->first; c; c = c->next) draw_widget(ui, c);
}

static void update_blink(tk_ui_t *ui) {
    if (ui->focus && ui->focus->kind == K_TEXT) {
        int on = (((win_time_ms() - ui->blink_base) / BLINK_MS) & 1) == 0;
        if (on != ui->caret_on) { ui->caret_on = on; mark_widget_dirty(ui->focus); }
    }
}

void tk_ui_draw(tk_ui_t *ui) {
    int full, x0, y0, x1, y1, ww, wh;
    if (!ui || !win_alive(ui->win)) return;
    ensure_layout(ui);
    update_blink(ui);
    if (!ui->dirty) return;

    full = ui->dirty_full || ui->pop.active;
    x0 = ui->dx0; y0 = ui->dy0; x1 = ui->dx1; y1 = ui->dy1;
    ui->dirty = 0;
    ui->dirty_full = 0;
    ui->dx0 = ui->dy0 = ui->dx1 = ui->dy1 = 0;

    ww = win_width(ui->win);
    wh = win_height(ui->win);
    if (full) {
        x0 = 0; y0 = 0; x1 = ww; y1 = wh;
    } else {
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > ww) x1 = ww;
        if (y1 > wh) y1 = wh;
        if (x0 >= x1 || y0 >= y1) return;
    }

    ui->clip_x0 = x0; ui->clip_y0 = y0;
    ui->clip_x1 = x1; ui->clip_y1 = y1;
    win_set_clip(ui->win, x0, y0, x1 - x0, y1 - y0);
    draw_widget(ui, ui->root);
    pop_draw(ui);
    win_reset_clip(ui->win);

    if (full) win_present(ui->win);
    else win_present_rect(ui->win, x0, y0, x1 - x0, y1 - y0);
}

/* ------------------------------------------------------------------ */
/* behaviour helpers                                                   */
/* ------------------------------------------------------------------ */

static void fire(tk_widget_t *w) { if (w->cb) w->cb(w, w->user); }
static void fire_activate(tk_widget_t *w) { if (w->cb_activate) w->cb_activate(w, w->user); }

static void set_focus(tk_ui_t *ui, tk_widget_t *w) {
    if (ui->focus == w) return;
    ui->focus = w;
    reset_blink(ui);
    for (tk_widget_t *p = w ? w->parent : NULL; p; p = p->parent) {
        if (!p->scrollable) continue;
        if (w->ay < p->ay) panel_scroll_set(p, p->sy - (p->ay - w->ay) - p->padding);
        else if (w->ay + w->ah > p->ay + p->ah) panel_scroll_set(p, p->sy + (w->ay + w->ah - (p->ay + p->ah)) + p->padding);
    }
}

static tk_widget_t *widget_at(tk_widget_t *w, int x, int y) {
    if (!w || !w->visible || !in_rect(w, x, y)) return NULL;
    for (tk_widget_t *c = w->last; c; c = c->prev) {
        tk_widget_t *r = widget_at(c, x, y);
        if (r) return r;
    }
    return w;
}

static void focus_step(tk_ui_t *ui) {
    tk_widget_t *start = ui->focus ? ui->focus : ui->root;
    tk_widget_t *w = start;
    do {
        w = preorder_next(w);
        if (!w) w = ui->root;
        if (w != ui->root && w->focusable && eff_visible(w) && eff_enabled(w)) {
            set_focus(ui, w);
            return;
        }
    } while (w != start);
}

static void radio_select(tk_widget_t *w, int notify) {
    int changed = !w->checked;
    if (w->parent) {
        for (tk_widget_t *s = w->parent->first; s; s = s->next)
            if (s->kind == K_RADIO && s->group == w->group) s->checked = (s == w);
    } else {
        w->checked = 1;
    }
    mark_dirty(w->ui);
    if (changed && notify) fire(w);
}

static void radio_move(tk_widget_t *w, int dir) {
    tk_widget_t *s = w;
    for (;;) {
        s = dir > 0 ? s->next : s->prev;
        if (!s) s = dir > 0 ? w->parent->first : w->parent->last;
        if (s == w) return;
        if (s->kind == K_RADIO && s->group == w->group && s->visible && s->enabled) break;
    }
    radio_select(s, 1);
    set_focus(w->ui, s);
}

static void slider_set(tk_widget_t *w, int v, int notify) {
    int lo = w->min, hi = w->max;
    if (hi < lo) hi = lo;
    v = iclamp(v, lo, hi);
    if (v == w->value) return;
    w->value = v;
    mark_dirty(w->ui);
    if (notify) fire(w);
}

static void slider_from_x(tk_widget_t *w, int px, int py) {
    if (w->vertical) {
        int usable = imax(1, w->ah - SLIDER_THUMB);
        int range = w->max - w->min;
        int pos = iclamp(py - w->ay - SLIDER_THUMB / 2, 0, usable);
        if (range <= 0) return;
        slider_set(w, w->max - (int)(((long)pos * range + usable / 2) / usable), 1);
        return;
    }
    {
    int usable = imax(1, w->aw - SLIDER_THUMB);
    int range = w->max - w->min;
    int pos = iclamp(px - w->ax - SLIDER_THUMB / 2, 0, usable);
    if (range <= 0) return;
    slider_set(w, w->min + (int)(((long)pos * range + usable / 2) / usable), 1);
    }
}

static void knob_from_drag(tk_ui_t *ui, tk_widget_t *w, int x, int y) {
    int range = w->max - w->min;
    int delta = (ui->knob_y0 - y) + (x - ui->knob_x0);   /* up or right = increase */
    if (range <= 0) return;
    slider_set(w, ui->knob_v0 + (int)(((long)delta * range) / 150), 1);
}

static void dd_pick(tk_ui_t *ui, int id, void *user) {
    tk_widget_t *w = (tk_widget_t *)user;
    (void)ui;
    if (!w || id < 0 || id >= w->count) return;
    if (w->sel != id) { w->sel = id; mark_dirty(w->ui); fire(w); }
}

static void dd_open(tk_widget_t *w) {
    const char **it;
    if (!w || w->count <= 0) return;
    it = (const char **)calloc((size_t)w->count, sizeof(char *));
    if (!it) return;
    for (int i = 0; i < w->count; i++) it[i] = w->items[i];
    tk_popup_menu(w->ui, w->ax, w->ay + w->ah, it, w->count, dd_pick, w);
    if (w->ui->pop.active && w->sel >= 0 && w->sel < w->count) w->ui->pop.hot = w->sel;
    free(it);                               /* tk_popup_menu copies the items */
}

static void dd_set_sel(tk_widget_t *w, int idx, int notify) {
    if (w->count == 0) idx = -1;
    else idx = iclamp(idx, 0, w->count - 1);
    if (idx != w->sel) { w->sel = idx; mark_dirty(w->ui); if (notify) fire(w); }
}

static void list_set_sel(tk_widget_t *w, int idx, int notify) {
    if (w->count == 0) idx = -1;
    else idx = iclamp(idx, 0, w->count - 1);
    if (idx != w->sel) {
        w->sel = idx;
        list_show_sel(w->ui, w);
        mark_dirty(w->ui);
        if (notify) fire(w);
    }
}

static void text_changed(tk_widget_t *w) {
    text_fix_scroll(w->ui, w);
    reset_blink(w->ui);
    fire(w);
}

static void text_insert(tk_widget_t *w, int ch) {
    if (w->len >= w->cap - 1) return;
    memmove(w->buf + w->cursor + 1, w->buf + w->cursor, (size_t)(w->len - w->cursor + 1));
    w->buf[w->cursor] = (char)ch;
    w->len++; w->cursor++;
    text_changed(w);
}

static void text_backspace(tk_widget_t *w) {
    if (w->cursor <= 0) return;
    memmove(w->buf + w->cursor - 1, w->buf + w->cursor, (size_t)(w->len - w->cursor + 1));
    w->len--; w->cursor--;
    text_changed(w);
}

static void text_delete(tk_widget_t *w) {
    if (w->cursor >= w->len) return;
    memmove(w->buf + w->cursor, w->buf + w->cursor + 1, (size_t)(w->len - w->cursor));
    w->len--;
    text_changed(w);
}

static void set_cursor_for(tk_ui_t *ui, tk_widget_t *h) {
    int id = WM_CURSOR_POINTER;
    if (h && eff_enabled(h)) {
        switch (h->kind) {
            case K_TEXT: id = WM_CURSOR_TEXT; break;
            case K_BUTTON: case K_CHECK: case K_RADIO: case K_SLIDER:
            case K_KNOB: case K_DROPDOWN:
                id = WM_CURSOR_HAND; break;
            case K_IMAGE:
                if (h->cb) id = WM_CURSOR_HAND;
                break;
            default: break;
        }
    }
    if (ui->cursor != id) {
        ui->cursor = id;
        win_set_title_cursor(ui->win, id);
    }
}

static int canvas_forward(tk_widget_t *c, const win_event_t *e) {
    win_event_t l;
    if (!c || c->kind != K_CANVAS || !c->event_cb) return 0;
    l = *e;
    l.x = e->x - c->ax;
    l.y = e->y - c->ay;
    return c->event_cb(c, &l, c->user);
}

/* ------------------------------------------------------------------ */
/* event handling                                                      */
/* ------------------------------------------------------------------ */

static int text_index_at(tk_ui_t *ui, tk_widget_t *w, int px) {
    int acc = 0, sc = wscale(w);
    for (int i = w->scroll; i < w->len; i++) {
        int cw = char_w(ui, text_char(w, i), sc);
        if (px < acc + cw / 2) return i;
        acc += cw;
    }
    return w->len;
}

static int on_move(tk_ui_t *ui, const win_event_t *e) {
    tk_widget_t *nw = widget_at(ui->root, e->x, e->y);
    tk_widget_t *t;
    if (nw != ui->hover) {
        mark_dirty(ui);
        set_cursor_for(ui, nw);
        ui->hover = nw;
    }
    t = ui->pressed ? ui->pressed : (ui->rcap ? ui->rcap : ui->hover);
    if (!t || !eff_enabled(t)) return 0;

    if (ui->pressed) {
        if (t->kind == K_SLIDER) { slider_from_x(t, e->x, e->y); return 1; }
        if (t->kind == K_KNOB)   { knob_from_drag(ui, t, e->x, e->y); return 1; }
        if (t->kind == K_PANEL && ui->sb_drag) {
            int ty, tl, span = imax(1, t->ah - 2 - 0);
            panel_thumb(t, &ty, &tl);
            span = imax(1, (t->ah - 2) - tl);
            panel_scroll_set(t, (int)((long)(e->y - ui->drag_off - (t->ay + 1)) * imax(0, t->content_h - t->ah) / span));
            return 1;
        }
        if (t->kind == K_LIST && ui->list_drag) {
            int y0, th, ty, tl, span;
            list_thumb(ui, t, &y0, &th, &ty, &tl);
            span = imax(0, t->count - list_rows(ui, t));
            if (th - tl > 0 && span > 0) {
                int off = iclamp(e->y - ui->drag_off - y0, 0, th - tl);
                t->top = off * span / (th - tl);
                list_clamp(ui, t);
                mark_dirty(ui);
            }
            return 1;
        }
        if (t->kind == K_TEXT) {
            int rel = e->x - (t->ax + 4), avail = imax(0, t->aw - 8);
            if (rel < 0)           t->cursor = imax(0, t->cursor - 1);          /* dragged past the left edge */
            else if (rel > avail)  t->cursor = imin(t->len, t->cursor + 1);     /* ... or the right edge */
            else                   t->cursor = text_index_at(ui, t, rel);
            text_fix_scroll(ui, t);
            reset_blink(ui);
            return 1;
        }
    }
    if (t->kind == K_CANVAS) return canvas_forward(t, e);
    return 0;
}

static int on_down(tk_ui_t *ui, const win_event_t *e) {
    tk_widget_t *t = widget_at(ui->root, e->x, e->y);

    if (!(e->button & WIN_BTN_LEFT)) {
        if (t && t->kind == K_CANVAS && eff_enabled(t)) {
            ui->rcap = t;                       /* keep getting move/up for this button */
            return canvas_forward(t, e);
        }
        if (e->button & WIN_BTN_RIGHT) {
            /* the nearest widget with a context handler takes it */
            for (tk_widget_t *p = t; p; p = p->parent) {
                if (!p->ctx_cb || !eff_enabled(p)) continue;
                p->ctx_cb(p, e->x, e->y, p->ctx_user);
                return 1;
            }
        }
        return 0;
    }
    ui->hover = t;
    if (!t || !eff_enabled(t)) return 0;
    if (t->focusable) set_focus(ui, t);
    ui->pressed = t;
    mark_dirty(ui);

    switch (t->kind) {
    case K_SLIDER:
        slider_from_x(t, e->x, e->y);
        break;
    case K_KNOB:
        ui->knob_x0 = e->x; ui->knob_y0 = e->y; ui->knob_v0 = t->value;
        break;
    case K_TEXT:
        t->cursor = text_index_at(ui, t, e->x - (t->ax + 4));
        reset_blink(ui);
        break;
    case K_LIST: {
        int rows = list_rows(ui, t);
        if (list_has_sb(ui, t) && e->x >= t->ax + t->aw - 1 - sb_w(t)) {
            int y0, th, ty, tl;
            list_thumb(ui, t, &y0, &th, &ty, &tl);
            if (e->y >= ty && e->y < ty + tl) {
                ui->list_drag = 1;
                ui->drag_off = e->y - ty;
            } else {
                t->top += (e->y < ty) ? -rows : rows;
                list_clamp(ui, t);
            }
        } else if (e->y >= t->ay + 1) {
            int row = t->top + (e->y - t->ay - 1) / list_row_h(ui, t);
            if (row >= 0 && row < t->count) {
                uint64_t now = win_time_ms();
                int dbl = (ui->last_click_w == t && ui->last_click_row == row &&
                           (now - ui->last_click_ms) <= DBLCLICK_MS);
                list_set_sel(t, row, 1);
                ui->last_click_w = t;
                ui->last_click_row = row;
                ui->last_click_ms = now;
                if (dbl) { ui->last_click_w = NULL; fire_activate(t); }
            }
        }
        break;
    }
    case K_PANEL:
        if (panel_has_sb(t) && e->x >= t->ax + t->aw - SB_W - 1) {
            int ty, tl;
            panel_thumb(t, &ty, &tl);
            if (e->y >= ty && e->y < ty + tl) { ui->sb_drag = 1; ui->drag_off = e->y - ty; }
            else panel_scroll_set(t, t->sy + (e->y < ty ? -t->ah : t->ah) * 9 / 10);
        }
        break;
    case K_CANVAS:
        canvas_forward(t, e);
        break;
    default:
        break;
    }
    return 1;
}

static int on_wheel(tk_ui_t *ui, const win_event_t *e) {
    if (e->wheel == 0) return 0;
    tk_widget_t *t = widget_at(ui->root, e->x, e->y);
    if (!t) return 0;

    if (t->kind == K_CANVAS && eff_enabled(t)) return canvas_forward(t, e);
    if (t->kind == K_LIST && eff_enabled(t) && list_has_sb(ui, t)) {
        int step = imax(1, imin(3, list_rows(ui, t)));
        int before = t->top;
        t->top -= e->wheel * step;
        list_clamp(ui, t);
        if (t->top != before) mark_dirty(ui);
        return 1;
    }

    /* No scrollable target under the pointer: bubble up to the nearest
     * scrollable panel so wheeling over a child scrolls its container. */
    for (tk_widget_t *p = t; p; p = p->parent) {
        if (p->kind != K_PANEL || !p->scrollable || !eff_enabled(p)) continue;
        int step = imax(16, text_h(ui, ui->text_scale) * 3);
        panel_scroll_set(p, p->sy - e->wheel * step);
        return 1;
    }
    return 0;
}

static int on_up(tk_ui_t *ui, const win_event_t *e) {
    tk_widget_t *t;
    int inside;

    if (!(e->button & WIN_BTN_LEFT)) {
        t = ui->rcap ? ui->rcap : ui->hover;
        if (!(e->buttons & ~WIN_BTN_LEFT)) ui->rcap = NULL;   /* last non-left button released */
        if (t && t->kind == K_CANVAS && eff_enabled(t)) return canvas_forward(t, e);
        return 0;
    }
    t = ui->pressed;
    ui->pressed = NULL;
    ui->list_drag = 0;
    ui->sb_drag = 0;
    mark_dirty(ui);
    ui->hover = widget_at(ui->root, e->x, e->y);
    if (!t) return 0;
    inside = in_rect(t, e->x, e->y) && eff_enabled(t);

    switch (t->kind) {
    case K_BUTTON:
        if (inside) { if (t->toggle) t->checked = !t->checked; fire(t); }
        break;
    case K_CHECK:
        if (inside) { t->checked = !t->checked; fire(t); }
        break;
    case K_RADIO:
        if (inside) radio_select(t, 1);
        break;
    case K_IMAGE:
        if (inside) fire(t);
        break;
    case K_DROPDOWN:
        if (inside) dd_open(t);
        break;
    case K_CANVAS:
        canvas_forward(t, e);
        break;
    default:
        break;
    }
    return 1;
}

static int is_enter(const win_event_t *e) {
    return e->ascii == '\r' || e->ascii == '\n' || e->keycode == KEY_ENTER;
}

static int is_backspace(const win_event_t *e) {
    if (e->keycode == KEY_DELETE) return 0;
    return e->keycode == KEY_BACKSPACE || e->ascii == 8 || e->ascii == 127;
}

static int on_key(tk_ui_t *ui, const win_event_t *e) {
    tk_widget_t *f = ui->focus;
    int k = e->keycode, a = e->ascii;

    if (f && f->kind == K_CANVAS && f->event_cb && eff_visible(f) && eff_enabled(f)) {
        if (f->event_cb(f, e, f->user)) return 1;
    }
    if (a == '\t' || k == KEY_TAB) { focus_step(ui); return 1; }
    if (!f || !eff_visible(f) || !eff_enabled(f)) return 0;

    switch (f->kind) {
    case K_BUTTON:
        if (is_enter(e) || a == ' ') { if (f->toggle) f->checked = !f->checked; mark_dirty(ui); fire(f); return 1; }
        break;

    case K_CHECK:
        if (is_enter(e) || a == ' ') { f->checked = !f->checked; mark_dirty(ui); fire(f); return 1; }
        break;

    case K_RADIO:
        if (is_enter(e) || a == ' ') { radio_select(f, 1); return 1; }
        if (k == KEY_ARROW_UP || k == KEY_ARROW_LEFT)    { radio_move(f, -1); return 1; }
        if (k == KEY_ARROW_DOWN || k == KEY_ARROW_RIGHT) { radio_move(f, +1); return 1; }
        break;

    case K_SLIDER: {
        int step = imax(1, (f->max - f->min) / 20);
        if (k == KEY_ARROW_LEFT || k == KEY_ARROW_DOWN)  { slider_set(f, f->value - step, 1); return 1; }
        if (k == KEY_ARROW_RIGHT || k == KEY_ARROW_UP)   { slider_set(f, f->value + step, 1); return 1; }
        if (k == KEY_PAGE_DOWN) { slider_set(f, f->value - step * 4, 1); return 1; }
        if (k == KEY_PAGE_UP)   { slider_set(f, f->value + step * 4, 1); return 1; }
        if (k == KEY_HOME)      { slider_set(f, f->min, 1); return 1; }
        if (k == KEY_END)       { slider_set(f, f->max, 1); return 1; }
        break;
    }

    case K_KNOB: {
        int step = imax(1, (f->max - f->min) / 20);
        if (k == KEY_ARROW_LEFT || k == KEY_ARROW_DOWN)  { slider_set(f, f->value - step, 1); return 1; }
        if (k == KEY_ARROW_RIGHT || k == KEY_ARROW_UP)   { slider_set(f, f->value + step, 1); return 1; }
        if (k == KEY_PAGE_DOWN) { slider_set(f, f->value - step * 4, 1); return 1; }
        if (k == KEY_PAGE_UP)   { slider_set(f, f->value + step * 4, 1); return 1; }
        if (k == KEY_HOME)      { slider_set(f, f->min, 1); return 1; }
        if (k == KEY_END)       { slider_set(f, f->max, 1); return 1; }
        break;
    }

    case K_DROPDOWN:
        if (is_enter(e) || a == ' ') { ensure_layout(ui); dd_open(f); return 1; }
        if (k == KEY_ARROW_UP)   { dd_set_sel(f, f->sel < 0 ? 0 : f->sel - 1, 1); return 1; }
        if (k == KEY_ARROW_DOWN) { dd_set_sel(f, f->sel < 0 ? 0 : f->sel + 1, 1); return 1; }
        if (k == KEY_HOME)       { dd_set_sel(f, 0, 1); return 1; }
        if (k == KEY_END)        { dd_set_sel(f, f->count - 1, 1); return 1; }
        break;

    case K_TEXT:
        if (k == KEY_ARROW_LEFT)  { if (f->cursor > 0) f->cursor--; text_fix_scroll(ui, f); reset_blink(ui); return 1; }
        if (k == KEY_ARROW_RIGHT) { if (f->cursor < f->len) f->cursor++; text_fix_scroll(ui, f); reset_blink(ui); return 1; }
        if (k == KEY_HOME)        { f->cursor = 0; text_fix_scroll(ui, f); reset_blink(ui); return 1; }
        if (k == KEY_END)         { f->cursor = f->len; text_fix_scroll(ui, f); reset_blink(ui); return 1; }
        if (k == KEY_DELETE)      { text_delete(f); return 1; }
        if (is_backspace(e))      { text_backspace(f); return 1; }
        if (is_enter(e))          { fire_activate(f); return 1; }
        if ((a >= 32 && a < 127) || (a >= 160 && a <= 255)) { text_insert(f, a); return 1; }
        break;

    case K_LIST: {
        int rows = list_rows(ui, f);
        if (f->count == 0) break;
        if (k == KEY_ARROW_UP)   { list_set_sel(f, f->sel < 0 ? 0 : f->sel - 1, 1); return 1; }
        if (k == KEY_ARROW_DOWN) { list_set_sel(f, f->sel < 0 ? 0 : f->sel + 1, 1); return 1; }
        if (k == KEY_PAGE_UP)    { list_set_sel(f, f->sel < 0 ? 0 : f->sel - rows, 1); return 1; }
        if (k == KEY_PAGE_DOWN)  { list_set_sel(f, f->sel < 0 ? 0 : f->sel + rows, 1); return 1; }
        if (k == KEY_HOME)       { list_set_sel(f, 0, 1); return 1; }
        if (k == KEY_END)        { list_set_sel(f, f->count - 1, 1); return 1; }
        if (is_enter(e) && f->sel >= 0) { fire_activate(f); return 1; }
        break;
    }

    default:
        break;
    }
    return 0;
}

int tk_ui_handle_event(tk_ui_t *ui, const win_event_t *e) {
    if (!ui || !e) return 0;
    ensure_layout(ui);
    if (ui->pop.active) {
        if (e->type == WIN_EV_RESIZE) pop_close(ui);
        else if (pop_event(ui, e)) return 1;
    }
    switch (e->type) {
    case WIN_EV_RESIZE:
        ui->layout_dirty = 1;
        mark_dirty(ui);         /* buffer was remapped: repaint everything */
        ensure_layout(ui);
        return 1;
    case WIN_EV_MOUSE_MOVE: return on_move(ui, e);
    case WIN_EV_MOUSE_DOWN: return on_down(ui, e);
    case WIN_EV_MOUSE_UP:   return on_up(ui, e);
    case WIN_EV_MOUSE_WHEEL: return on_wheel(ui, e);
    case WIN_EV_MOUSE_LEAVE:
        if (ui->hover) { ui->hover = NULL; mark_dirty(ui); }
        set_cursor_for(ui, NULL);
        return 1;
    case WIN_EV_KEY:        return on_key(ui, e);
    default:                return 0;
    }
}

int tk_ui_run(tk_ui_t *ui) {
    if (!ui) return -1;
    ui->quit = 0;
    mark_dirty(ui);
    while (win_alive(ui->win) && !ui->quit) {
        win_event_t e;
        while (win_alive(ui->win) && !ui->quit && win_poll(ui->win, &e))
            tk_ui_handle_event(ui, &e);
        if (!win_alive(ui->win) || ui->quit) break;
        if (ui->idle) ui->idle(ui, ui->idle_user);
        tk_ui_draw(ui);
        win_sleep_frame();
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* constructors                                                        */
/* ------------------------------------------------------------------ */

tk_widget_t *tk_panel(tk_widget_t *parent, tk_layout_t layout) {
    tk_widget_t *w = wnew(parent, K_PANEL);
    if (w) w->layout = (int)layout;
    return w;
}

tk_widget_t *tk_label(tk_widget_t *parent, const char *text) {
    tk_widget_t *w = wnew(parent, K_LABEL);
    if (!w) return NULL;
    w->text = dup_str(text);
    return w;
}

tk_widget_t *tk_button(tk_widget_t *parent, const char *text, tk_cb_t cb, void *user) {
    tk_widget_t *w = wnew(parent, K_BUTTON);
    if (!w) return NULL;
    w->text = dup_str(text);
    w->cb = cb;
    w->user = user;
    return w;
}

tk_widget_t *tk_checkbox(tk_widget_t *parent, const char *text, int checked, tk_cb_t cb, void *user) {
    tk_widget_t *w = wnew(parent, K_CHECK);
    if (!w) return NULL;
    w->text = dup_str(text);
    w->checked = checked ? 1 : 0;
    w->cb = cb;
    w->user = user;
    return w;
}

tk_widget_t *tk_radio(tk_widget_t *parent, const char *text, int group, int checked, tk_cb_t cb, void *user) {
    tk_widget_t *w = wnew(parent, K_RADIO);
    if (!w) return NULL;
    w->text = dup_str(text);
    w->group = group;
    w->cb = cb;
    w->user = user;
    if (checked) radio_select(w, 0);
    return w;
}

tk_widget_t *tk_textbox(tk_widget_t *parent, const char *text, int max_len, tk_cb_t cb, void *user) {
    tk_widget_t *w = wnew(parent, K_TEXT);
    if (!w) return NULL;
    w->cap = (max_len > 0 ? max_len : 255) + 1;
    w->buf = (char *)calloc((size_t)w->cap, 1);
    if (!w->buf) { tk_destroy(w); return NULL; }
    if (text) {
        strlcpy(w->buf, text, (size_t)w->cap);
        w->len = (int)strlen(w->buf);
    }
    w->cursor = w->len;
    w->cb = cb;
    w->user = user;
    return w;
}

tk_widget_t *tk_slider(tk_widget_t *parent, int min, int max, int value, tk_cb_t cb, void *user) {
    tk_widget_t *w = wnew(parent, K_SLIDER);
    if (!w) return NULL;
    if (max < min) max = min;
    w->min = min;
    w->max = max;
    w->value = iclamp(value, min, max);
    w->cb = cb;
    w->user = user;
    return w;
}

tk_widget_t *tk_knob(tk_widget_t *parent, int min, int max, int value, tk_cb_t cb, void *user) {
    tk_widget_t *w = wnew(parent, K_KNOB);
    if (!w) return NULL;
    if (max < min) max = min;
    w->min = min;
    w->max = max;
    w->value = iclamp(value, min, max);
    w->cb = cb;
    w->user = user;
    return w;
}

tk_widget_t *tk_dropdown(tk_widget_t *parent, tk_cb_t cb, void *user) {
    tk_widget_t *w = wnew(parent, K_DROPDOWN);
    if (!w) return NULL;
    w->cb = cb;
    w->user = user;
    return w;
}

/* ---- dropdown ---- */

int tk_dropdown_insert(tk_widget_t *w, int index, const char *text) {
    char *s;
    if (!w || w->kind != K_DROPDOWN) return -1;
    if (index < 0 || index > w->count) index = w->count;
    if (w->count >= w->icap) {
        int ncap = w->icap ? w->icap * 2 : 8;
        char **ni = (char **)realloc(w->items, (size_t)ncap * sizeof(char *));
        if (!ni) return -1;
        w->items = ni;
        w->icap = ncap;
    }
    s = dup_str(text);
    if (!s) return -1;
    memmove(&w->items[index + 1], &w->items[index], (size_t)(w->count - index) * sizeof(char *));
    w->items[index] = s;
    w->count++;
    if (w->sel >= index && w->sel >= 0) w->sel++;
    if (w->sel < 0) w->sel = 0;              /* first item becomes the selection */
    mark_dirty(w->ui);
    return index;
}

int tk_dropdown_add(tk_widget_t *w, const char *text) {
    return (w && w->kind == K_DROPDOWN) ? tk_dropdown_insert(w, w->count, text) : -1;
}

void tk_dropdown_remove(tk_widget_t *w, int index) {
    if (!w || w->kind != K_DROPDOWN || index < 0 || index >= w->count) return;
    free(w->items[index]);
    memmove(&w->items[index], &w->items[index + 1], (size_t)(w->count - index - 1) * sizeof(char *));
    w->count--;
    if (w->count == 0) w->sel = -1;
    else if (w->sel == index) w->sel = imin(index, w->count - 1);
    else if (w->sel > index) w->sel--;
    mark_dirty(w->ui);
}

void tk_dropdown_clear(tk_widget_t *w) {
    if (!w || w->kind != K_DROPDOWN) return;
    for (int i = 0; i < w->count; i++) free(w->items[i]);
    w->count = 0;
    w->sel = -1;
    mark_dirty(w->ui);
}

int tk_dropdown_count(tk_widget_t *w)    { return (w && w->kind == K_DROPDOWN) ? w->count : 0; }
int tk_dropdown_selected(tk_widget_t *w) { return (w && w->kind == K_DROPDOWN) ? w->sel : -1; }

void tk_dropdown_select(tk_widget_t *w, int index) {
    if (!w || w->kind != K_DROPDOWN) return;
    if (index < 0) { w->sel = -1; mark_dirty(w->ui); return; }
    dd_set_sel(w, index, 0);
}

const char *tk_dropdown_item(tk_widget_t *w, int index) {
    if (!w || w->kind != K_DROPDOWN || index < 0 || index >= w->count) return NULL;
    return w->items[index];
}

void tk_dropdown_set_item(tk_widget_t *w, int index, const char *text) {
    char *s;
    if (!w || w->kind != K_DROPDOWN || index < 0 || index >= w->count) return;
    s = dup_str(text);
    if (!s) return;
    free(w->items[index]);
    w->items[index] = s;
    mark_dirty(w->ui);
}

tk_widget_t *tk_progress(tk_widget_t *parent, int min, int max, int value) {
    tk_widget_t *w = wnew(parent, K_PROGRESS);
    if (!w) return NULL;
    if (max < min) max = min;
    w->min = min;
    w->max = max;
    w->value = iclamp(value, min, max);
    return w;
}

tk_widget_t *tk_list(tk_widget_t *parent, tk_cb_t cb, void *user) {
    tk_widget_t *w = wnew(parent, K_LIST);
    if (!w) return NULL;
    w->cb = cb;
    w->user = user;
    return w;
}

tk_widget_t *tk_separator(tk_widget_t *parent) {
    return wnew(parent, K_SEP);
}

tk_widget_t *tk_canvas(tk_widget_t *parent, tk_draw_cb_t draw, tk_event_cb_t events, void *user) {
    tk_widget_t *w = wnew(parent, K_CANVAS);
    if (!w) return NULL;
    w->draw_cb = draw;
    w->event_cb = events;
    w->user = user;
    return w;
}

/* ------------------------------------------------------------------ */
/* common setters / getters                                            */
/* ------------------------------------------------------------------ */

tk_ui_t     *tk_widget_ui(tk_widget_t *w) { return w ? w->ui : NULL; }
tk_widget_t *tk_parent(tk_widget_t *w)    { return w ? w->parent : NULL; }

void tk_set_bounds(tk_widget_t *w, int x, int y, int width, int height) {
    if (!w) return;
    w->x = x; w->y = y; w->w = width; w->h = height;
    mark_layout(w->ui);
}

void tk_set_size(tk_widget_t *w, int pref_w, int pref_h) {
    if (!w) return;
    w->pref_w = pref_w > 0 ? pref_w : 0;
    w->pref_h = pref_h > 0 ? pref_h : 0;
    mark_layout(w->ui);
}

void tk_set_weight(tk_widget_t *w, int weight) {
    if (!w) return;
    w->weight = weight > 0 ? weight : 0;
    mark_layout(w->ui);
}

void tk_set_visible(tk_widget_t *w, int visible) {
    tk_ui_t *ui;
    if (!w) return;
    ui = w->ui;
    w->visible = visible ? 1 : 0;
    if (!w->visible) {
        if (ui->focus && is_within(ui->focus, w)) ui->focus = NULL;
        if (ui->hover && is_within(ui->hover, w)) ui->hover = NULL;
        if (ui->pressed && is_within(ui->pressed, w)) { ui->pressed = NULL; ui->list_drag = 0; }
        if (ui->rcap && is_within(ui->rcap, w)) ui->rcap = NULL;
        if (ui->last_click_w && is_within(ui->last_click_w, w)) ui->last_click_w = NULL;
    }
    mark_layout(ui);
}

void tk_set_enabled(tk_widget_t *w, int enabled) {
    if (!w) return;
    w->enabled = enabled ? 1 : 0;
    if (!w->enabled) {
        tk_ui_t *ui = w->ui;
        if (ui->focus && is_within(ui->focus, w)) ui->focus = NULL;
        if (ui->hover && is_within(ui->hover, w)) ui->hover = NULL;
        if (ui->pressed && is_within(ui->pressed, w)) { ui->pressed = NULL; ui->list_drag = 0; }
        if (ui->rcap && is_within(ui->rcap, w)) ui->rcap = NULL;
        if (ui->last_click_w && is_within(ui->last_click_w, w)) ui->last_click_w = NULL;
    }
    mark_dirty(w->ui);
}

void tk_set_focusable(tk_widget_t *w, int focusable) {
    if (!w) return;
    w->focusable = focusable ? 1 : 0;
    if (!w->focusable && w->ui->focus == w) w->ui->focus = NULL;
}

void tk_set_align(tk_widget_t *w, tk_align_t align) {
    if (!w) return;
    w->align = (int)align;
    mark_dirty(w->ui);
}

void tk_set_text_scale(tk_widget_t *w, int scale) {
    if (!w) return;
    w->tscale = scale > 0 ? iscale(scale) : 0;
    mark_layout(w->ui);
}

int tk_get_text_scale(tk_widget_t *w) { return w ? wscale(w) : 1; }

void tk_set_fg(tk_widget_t *w, uint32_t color) {
    if (!w) return;
    if (w->has_fg && w->fg == color) return;
    w->fg = color; w->has_fg = 1;
    mark_widget_dirty(w);
}

void tk_set_bg(tk_widget_t *w, uint32_t color) {
    if (!w) return;
    if (w->has_bg && w->bg == color) return;
    w->bg = color; w->has_bg = 1;
    mark_widget_dirty(w);
}

void tk_clear_colors(tk_widget_t *w) {
    if (!w) return;
    if (!w->has_fg && !w->has_bg) return;
    w->has_fg = 0; w->has_bg = 0;
    mark_widget_dirty(w);
}

void tk_set_text(tk_widget_t *w, const char *text) {
    const char *ns = text ? text : "";
    if (!w) return;
    if (w->kind == K_TEXT) {
        if (!w->buf) return;
        if (strcmp(w->buf, ns) == 0) return;
        strlcpy(w->buf, ns, (size_t)w->cap);
        w->len = (int)strlen(w->buf);
        w->cursor = w->len;
        w->scroll = 0;
        mark_widget_dirty(w);
        return;
    }
    if ((!w->text && !*ns) || (w->text && strcmp(w->text, ns) == 0)) return;
    {
        int keep_layout = 0;
        if (w->kind == K_LABEL && w->parent &&
            w->parent->layout == TK_LAYOUT_VBOX &&
            w->pref_w == 0 && w->pref_h == 0) {
            int ow = 0, oh = 0, nh = 0;
            if (w->text) text_size(w->ui, w->text, wscale(w), &ow, &oh);
            text_size(w->ui, ns, wscale(w), &ow, &nh);
            if (oh > 0 && oh == nh) keep_layout = 1;
        }
        char *n = dup_str(ns);
        if (!n) return;
        free(w->text);
        w->text = n;
        if (keep_layout) {
            for (tk_widget_t *p = w; p; p = p->parent) p->pgen = 0;
            mark_widget_dirty(w);
        } else {
            mark_layout(w->ui);
        }
    }
}

const char *tk_get_text(tk_widget_t *w) {
    if (!w) return "";
    if (w->kind == K_TEXT) return w->buf ? w->buf : "";
    return w->text ? w->text : "";
}

void  tk_set_userdata(tk_widget_t *w, void *user) { if (w) w->user = user; }
void *tk_get_userdata(tk_widget_t *w)             { return w ? w->user : NULL; }
void  tk_set_callback(tk_widget_t *w, tk_cb_t cb) { if (w) w->cb = cb; }
void  tk_set_activate(tk_widget_t *w, tk_cb_t cb) { if (w) w->cb_activate = cb; }

void tk_focus(tk_widget_t *w) {
    if (!w) return;
    if (w->focusable && eff_visible(w) && eff_enabled(w)) set_focus(w->ui, w);
}

void tk_invalidate(tk_widget_t *w) { if (w) mark_dirty(w->ui); }

void tk_widget_rect(tk_widget_t *w, int *x, int *y, int *width, int *height) {
    if (!w) return;
    ensure_layout(w->ui);
    if (x) *x = w->ax;
    if (y) *y = w->ay;
    if (width) *width = w->aw;
    if (height) *height = w->ah;
}

/* ---- panel ---- */

void tk_set_layout(tk_widget_t *panel, tk_layout_t layout, int padding, int spacing) {
    if (!panel || panel->kind != K_PANEL) return;
    panel->layout = (int)layout;
    panel->padding = padding > 0 ? padding : 0;
    panel->spacing = spacing > 0 ? spacing : 0;
    mark_layout(panel->ui);
}

void tk_set_grid_columns(tk_widget_t *panel, int cols) {
    if (!panel || panel->kind != K_PANEL) return;
    panel->cols = cols < 1 ? -1 : (cols > 16 ? 16 : cols);   /* 0 = auto */
    mark_layout(panel->ui);
}

void tk_set_col_span(tk_widget_t *w, int span) {
    if (!w) return;
    w->cspan = span < 1 ? 1 : span;
    mark_layout(w->ui);
}

void tk_panel_set_border(tk_widget_t *panel, int bordered) {
    if (!panel || panel->kind != K_PANEL) return;
    panel->bordered = bordered ? 1 : 0;
    mark_layout(panel->ui);
}

/* ---- checkbox / radio ---- */

int tk_get_checked(tk_widget_t *w) {
    return (w && (w->kind == K_CHECK || w->kind == K_RADIO || (w->kind == K_BUTTON && w->toggle))) ? w->checked : 0;
}

void tk_set_checked(tk_widget_t *w, int checked) {
    if (!w) return;
    if (w->kind == K_CHECK || (w->kind == K_BUTTON && w->toggle)) { w->checked = checked ? 1 : 0; mark_dirty(w->ui); }
    else if (w->kind == K_RADIO) {
        if (checked) radio_select(w, 0);
        else { w->checked = 0; mark_dirty(w->ui); }
    }
}

void tk_slider_set_vertical(tk_widget_t *w, int vertical) {
    if (!w || w->kind != K_SLIDER) return;
    w->vertical = vertical ? 1 : 0;
    mark_layout(w->ui);
}

void tk_panel_set_scrollable(tk_widget_t *panel, int scrollable) {
    if (!panel || panel->kind != K_PANEL) return;
    panel->scrollable = scrollable ? 1 : 0;
    if (!scrollable) panel->sy = 0;
    mark_layout(panel->ui);
}

void tk_panel_scroll_to(tk_widget_t *panel, int y) {
    if (!panel || panel->kind != K_PANEL || !panel->scrollable) return;
    ensure_layout(panel->ui);
    panel_scroll_set(panel, y);
}

int tk_panel_get_scroll(tk_widget_t *panel) {
    return (panel && panel->kind == K_PANEL) ? panel->sy : 0;
}

int tk_panel_content_height(tk_widget_t *panel) {
    if (!panel || panel->kind != K_PANEL) return 0;
    ensure_layout(panel->ui);
    return panel->content_h;
}

/* ---- slider / progress ---- */

void tk_set_range(tk_widget_t *w, int min, int max) {
    if (!w || (w->kind != K_SLIDER && w->kind != K_PROGRESS && w->kind != K_KNOB)) return;
    if (max < min) max = min;
    w->min = min;
    w->max = max;
    w->value = iclamp(w->value, min, max);
    mark_dirty(w->ui);
}

void tk_set_value(tk_widget_t *w, int value) {
    if (!w) return;
    if (w->kind == K_SLIDER || w->kind == K_KNOB) slider_set(w, value, 0);
    else if (w->kind == K_PROGRESS) {
        int v = iclamp(value, w->min, w->max);
        if (v == w->value) return;
        w->value = v;
        mark_widget_dirty(w);
    }
}

int tk_get_value(tk_widget_t *w) {
    return (w && (w->kind == K_SLIDER || w->kind == K_PROGRESS || w->kind == K_KNOB)) ? w->value : 0;
}

/* ---- textbox ---- */

void tk_textbox_set_password(tk_widget_t *w, int password) {
    if (!w || w->kind != K_TEXT) return;
    w->password = password ? 1 : 0;
    mark_dirty(w->ui);
}

void tk_textbox_set_hint(tk_widget_t *w, const char *hint) {
    char *n;
    if (!w || w->kind != K_TEXT) return;
    n = dup_str(hint);
    if (!n) return;
    free(w->hint);
    w->hint = n;
    mark_dirty(w->ui);
}

/* ---- list ---- */

int tk_list_add(tk_widget_t *w, const char *text) {
    char *s;
    if (!w || w->kind != K_LIST) return -1;
    if (w->count >= w->icap) {
        int ncap = w->icap ? w->icap * 2 : 8;
        char **ni = (char **)realloc(w->items, (size_t)ncap * sizeof(char *));
        if (!ni) return -1;
        w->items = ni;
        w->icap = ncap;
    }
    s = dup_str(text);
    if (!s) return -1;
    w->items[w->count] = s;
    mark_dirty(w->ui);
    return w->count++;
}

void tk_list_remove(tk_widget_t *w, int index) {
    if (!w || w->kind != K_LIST || index < 0 || index >= w->count) return;
    free(w->items[index]);
    memmove(&w->items[index], &w->items[index + 1],
            (size_t)(w->count - index - 1) * sizeof(char *));
    w->count--;
    if (w->sel == index) w->sel = -1;
    else if (w->sel > index) w->sel--;
    list_clamp(w->ui, w);
    mark_dirty(w->ui);
}

void tk_list_clear(tk_widget_t *w) {
    if (!w || w->kind != K_LIST) return;
    for (int i = 0; i < w->count; i++) free(w->items[i]);
    w->count = 0;
    w->sel = -1;
    w->top = 0;
    mark_dirty(w->ui);
}

int tk_list_count(tk_widget_t *w) {
    return (w && w->kind == K_LIST) ? w->count : 0;
}

int tk_list_selected(tk_widget_t *w) {
    return (w && w->kind == K_LIST) ? w->sel : -1;
}

void tk_list_select(tk_widget_t *w, int index) {
    if (!w || w->kind != K_LIST) return;
    if (index < 0) {
        w->sel = -1;
        mark_dirty(w->ui);
        return;
    }
    ensure_layout(w->ui);
    list_set_sel(w, index, 0);
}

const char *tk_list_item(tk_widget_t *w, int index) {
    if (!w || w->kind != K_LIST || index < 0 || index >= w->count) return NULL;
    return w->items[index];
}

/* ------------------------------------------------------------------ */
/* images: BMP + ILIB decoding                                         */
/* ------------------------------------------------------------------ */

#define IMG_MAX_DIM     8192
#define IMG_MAX_PIXELS  (4096u * 4096u)
#define IMG_MAX_FILE    (64u * 1024u * 1024u)

static uint32_t img_u16(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t img_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* extract the bit-field selected by `mask` from v and scale it to 0..255 */
static uint32_t img_mask_scale(uint32_t v, uint32_t mask)
{
    uint32_t sh = 0, bits = 0, t, r;
    uint64_t val, max;
    if (!mask) return 0;
    while (!((mask >> sh) & 1u)) sh++;
    for (t = mask >> sh; t; t >>= 1) bits++;
    val = (uint64_t)((v & mask) >> sh);
    max = bits >= 32 ? 0xFFFFFFFFull : ((1ull << bits) - 1ull);
    r = (uint32_t)((val * 255ull) / (max ? max : 1ull));
    return r > 255u ? 255u : r;
}

/* Read a whole file into a malloc'd buffer (no lseek needed). */
static uint8_t *img_read_file(const char *path, size_t *out_len, int *err)
{
    int fd = open(path, O_RDONLY, 0);
    uint8_t *buf, *nb;
    size_t cap = 16384, len = 0;
    if (fd < 0) { *err = TK_IMAGE_ERR_IO; return NULL; }
    buf = (uint8_t *)malloc(cap);
    if (!buf) { close(fd); *err = TK_IMAGE_ERR_NOMEM; return NULL; }
    for (;;) {
        ssize_t r;
        if (len == cap) {
            if (cap >= IMG_MAX_FILE) { free(buf); close(fd); *err = TK_IMAGE_ERR_UNSUPPORTED; return NULL; }
            nb = (uint8_t *)realloc(buf, cap * 2);
            if (!nb) { free(buf); close(fd); *err = TK_IMAGE_ERR_NOMEM; return NULL; }
            buf = nb;
            cap *= 2;
        }
        r = read(fd, buf + len, cap - len);
        if (r < 0) { free(buf); close(fd); *err = TK_IMAGE_ERR_IO; return NULL; }
        if (r == 0) break;
        len += (size_t)r;
    }
    close(fd);
    *out_len = len;
    return buf;
}

/*
 * BMP -> 0xAARRGGBB, top-down.
 * Supports BITMAPINFOHEADER and newer (V4/V5) headers; 1/4/8-bit palette,
 * 16-bit (555 or BITFIELDS), 24-bit and 32-bit (BI_RGB, BITFIELDS,
 * ALPHABITFIELDS); bottom-up and top-down. No RLE.
 * 32-bit BI_RGB files usually carry an unused 4th byte: if it is zero for
 * every pixel the image is treated as opaque.
 */
static int img_decode_bmp(const uint8_t *b, size_t len, uint32_t **out, int *ow, int *oh)
{
    uint32_t off, dib, comp, bpp, planes, ncol, stride;
    uint32_t w, h, x, y, rm = 0, gm = 0, bm = 0, am = 0, aor = 0;
    uint32_t pal[256];
    int32_t sw, sh;
    int top_down, alpha_opt = 0;
    uint64_t need;
    uint32_t *px;

    if (len < 54 || b[0] != 'B' || b[1] != 'M') return TK_IMAGE_ERR_FORMAT;
    off  = img_u32(b + 10);
    dib  = img_u32(b + 14);
    if (dib < 40 || 14u + dib > len) return TK_IMAGE_ERR_FORMAT;
    sw     = (int32_t)img_u32(b + 18);
    sh     = (int32_t)img_u32(b + 22);
    planes = img_u16(b + 26);
    bpp    = img_u16(b + 28);
    comp   = img_u32(b + 30);
    if (planes != 1 || sw <= 0 || sh == 0) return TK_IMAGE_ERR_FORMAT;

    top_down = sh < 0;
    w = (uint32_t)sw;
    h = top_down ? (uint32_t)(-(int64_t)sh) : (uint32_t)sh;
    if (w > IMG_MAX_DIM || h > IMG_MAX_DIM || (uint64_t)w * h > IMG_MAX_PIXELS)
        return TK_IMAGE_ERR_UNSUPPORTED;

    if (bpp == 1 || bpp == 4 || bpp == 8) {
        uint32_t i;
        if (comp != 0) return TK_IMAGE_ERR_UNSUPPORTED;           /* RLE4 / RLE8 */
        ncol = img_u32(b + 46);
        if (ncol == 0 || ncol > (1u << bpp)) ncol = 1u << bpp;
        if ((uint64_t)14u + dib + (uint64_t)ncol * 4u > len) return TK_IMAGE_ERR_FORMAT;
        for (i = 0; i < 256; i++) pal[i] = 0xFF000000u;
        for (i = 0; i < ncol; i++) {
            const uint8_t *e = b + 14 + dib + i * 4;
            pal[i] = 0xFF000000u | ((uint32_t)e[2] << 16) | ((uint32_t)e[1] << 8) | (uint32_t)e[0];
        }
    } else if (bpp == 16 || bpp == 32) {
        if (comp == 0) {
            if (bpp == 16) { rm = 0x7C00u; gm = 0x03E0u; bm = 0x001Fu; am = 0; }
            else           { rm = 0x00FF0000u; gm = 0x0000FF00u; bm = 0x000000FFu; am = 0xFF000000u; alpha_opt = 1; }
        } else if (comp == 3 || comp == 6) {
            if (len < 66) return TK_IMAGE_ERR_FORMAT;
            rm = img_u32(b + 54);
            gm = img_u32(b + 58);
            bm = img_u32(b + 62);
            if ((dib >= 56 || comp == 6) && len >= 70) am = img_u32(b + 66);
        } else {
            return TK_IMAGE_ERR_UNSUPPORTED;
        }
    } else if (bpp == 24) {
        if (comp != 0) return TK_IMAGE_ERR_UNSUPPORTED;
    } else {
        return TK_IMAGE_ERR_UNSUPPORTED;
    }

    stride = (uint32_t)((((uint64_t)w * bpp + 31u) / 32u) * 4u);
    need = (uint64_t)off + (uint64_t)stride * h;
    if (need > len) return TK_IMAGE_ERR_FORMAT;

    px = (uint32_t *)malloc((size_t)w * h * 4u);
    if (!px) return TK_IMAGE_ERR_NOMEM;

    for (y = 0; y < h; y++) {
        uint32_t sy = top_down ? y : h - 1u - y;
        const uint8_t *row = b + off + (size_t)sy * stride;
        uint32_t *dst = px + (size_t)y * w;

        if (bpp == 24) {
            for (x = 0; x < w; x++) {
                const uint8_t *p = row + x * 3u;
                dst[x] = 0xFF000000u | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[0];
            }
        } else if (bpp == 8) {
            for (x = 0; x < w; x++) dst[x] = pal[row[x]];
        } else if (bpp == 4) {
            for (x = 0; x < w; x++)
                dst[x] = pal[(row[x >> 1] >> ((x & 1u) ? 0 : 4)) & 15u];
        } else if (bpp == 1) {
            for (x = 0; x < w; x++)
                dst[x] = pal[(row[x >> 3] >> (7u - (x & 7u))) & 1u];
        } else {
            for (x = 0; x < w; x++) {
                uint32_t v = (bpp == 16) ? img_u16(row + x * 2u) : img_u32(row + x * 4u);
                uint32_t r = img_mask_scale(v, rm);
                uint32_t g = img_mask_scale(v, gm);
                uint32_t bl = img_mask_scale(v, bm);
                uint32_t a = am ? img_mask_scale(v, am) : 255u;
                aor |= a;
                dst[x] = (a << 24) | (r << 16) | (g << 8) | bl;
            }
        }
    }

    if (alpha_opt && aor == 0) {                  /* X8R8G8B8: alpha byte unused */
        size_t i, n = (size_t)w * h;
        for (i = 0; i < n; i++) px[i] |= 0xFF000000u;
    }

    *out = px;
    *ow = (int)w;
    *oh = (int)h;
    return TK_IMAGE_OK;
}

/* one image of an .ilib -> 0xAARRGGBB */
static int img_decode_ilib(const char *path, int id, uint32_t **out, int *ow, int *oh)
{
    ilib_t *lib;
    ilib_image_t im;
    uint32_t *px;
    size_t i, n;
    int r;

    if (id < 0 || id > 65535) return TK_IMAGE_ERR_NOTFOUND;
    lib = ilib_open(path);
    if (!lib) return TK_IMAGE_ERR_FORMAT;          /* unreadable or bad magic */
    r = ilib_load_image(lib, (uint16_t)id, &im);
    ilib_close(lib);
    if (r == ILIB_ERR_NOTFOUND) return TK_IMAGE_ERR_NOTFOUND;
    if (r == ILIB_ERR_NOMEM)    return TK_IMAGE_ERR_NOMEM;
    if (r == ILIB_ERR_IO)       return TK_IMAGE_ERR_IO;
    if (r != ILIB_OK)           return TK_IMAGE_ERR_FORMAT;
    if (im.width == 0 || im.height == 0) { ilib_free_image(&im); return TK_IMAGE_ERR_FORMAT; }

    n = (size_t)im.width * im.height;
    px = (uint32_t *)malloc(n * 4u);
    if (!px) { ilib_free_image(&im); return TK_IMAGE_ERR_NOMEM; }
    for (i = 0; i < n; i++) {
        const uint8_t *p = im.pixels + i * 4u;     /* R,G,B,A */
        px[i] = ((uint32_t)p[3] << 24) | ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
    }
    *ow = im.width;
    *oh = im.height;
    ilib_free_image(&im);
    *out = px;
    return TK_IMAGE_OK;
}

/* take ownership of px (or NULL) */
static void image_assign(tk_widget_t *w, uint32_t *px, int iw, int ih)
{
    free(w->img);
    free(w->scache);
    w->scache = NULL;
    w->img = px;
    w->iw = px ? iw : 0;
    w->ih = px ? ih : 0;
    mark_layout(w->ui);
}

static int is_imgw(const tk_widget_t *w) { return w && (w->kind == K_IMAGE || (w->kind == K_BUTTON && w->ibtn)); }

/* ---- image API ---- */

/* ---- image button ----
 * A K_BUTTON that shows a picture instead of text. Normal image via
 * tk_image_load()/tk_image_set_pixels(); hover / pressed via the state loader. */
tk_widget_t *tk_image_button(tk_widget_t *parent, tk_cb_t cb, void *user) {
    tk_widget_t *w = wnew(parent, K_BUTTON);
    if (!w) return NULL;
    w->ibtn = 1;
    w->cb = cb;
    w->user = user;
    return w;
}

tk_widget_t *tk_image_button_file(tk_widget_t *parent, const char *path, int ilib_id, tk_cb_t cb, void *user) {
    tk_widget_t *w = tk_image_button(parent, cb, user);
    if (w && path) tk_image_load(w, path, ilib_id);
    return w;
}

void tk_image_button_set_scale(tk_widget_t *w, int scale) {
    if (!w || !w->ibtn) return;
    w->iscale = scale < 1 ? 1 : (scale > 8 ? 8 : scale);
    mark_layout(w->ui);
}

void tk_set_context(tk_widget_t *w, tk_context_cb_t cb, void *user) {
    if (!w) return;
    w->ctx_cb = cb;
    w->ctx_user = user;
}

void tk_move_first(tk_widget_t *w) {
    if (!w || !w->parent || !w->prev) return;       /* root, or already first */
    w->prev->next = w->next;
    if (w->next) w->next->prev = w->prev; else w->parent->last = w->prev;
    w->prev = NULL;
    w->next = w->parent->first;
    w->next->prev = w;
    w->parent->first = w;
    mark_layout(w->ui);
}

void tk_image_button_set_frame(tk_widget_t *w, int framed) {
    if (!w || !w->ibtn) return;
    w->iframe = framed ? 1 : 0;
    mark_layout(w->ui);
}

/* state: TK_IBTN_NORMAL / TK_IBTN_HOVER / TK_IBTN_DOWN; path NULL clears hover/down */
int tk_image_button_load(tk_widget_t *w, int state, const char *path, int ilib_id) {
    uint32_t *px = NULL;
    uint8_t m[4] = {0, 0, 0, 0};
    int iw = 0, ih = 0, r, fd, k = state - 1;
    if (!w || !w->ibtn) return TK_IMAGE_ERR_IO;
    if (state == TK_IBTN_NORMAL) return path ? tk_image_load(w, path, ilib_id) : (tk_image_clear(w), TK_IMAGE_OK);
    if (k < 0 || k > 1) return TK_IMAGE_ERR_UNSUPPORTED;
    if (!path) {
        free(w->pimg[k]); free(w->psc[k]);
        w->pimg[k] = w->psc[k] = NULL; w->pw[k] = w->ph[k] = w->pscw[k] = w->psch[k] = 0;
        mark_dirty(w->ui);
        return TK_IMAGE_OK;
    }
    fd = open(path, O_RDONLY, 0);
    if (fd < 0) return TK_IMAGE_ERR_IO;
    r = (int)read(fd, m, 4);
    close(fd);
    if (r == 4 && m[0] == 'I' && m[1] == 'L' && m[2] == 'I' && m[3] == 'B') {
        r = img_decode_ilib(path, ilib_id, &px, &iw, &ih);
    } else {
        uint8_t *buf; size_t len = 0; int err = 0;
        buf = img_read_file(path, &len, &err);
        if (!buf) return err;
        r = img_decode_bmp(buf, len, &px, &iw, &ih);
        free(buf);
    }
    if (r != TK_IMAGE_OK) return r;
    free(w->pimg[k]); free(w->psc[k]);
    w->pimg[k] = px; w->pw[k] = iw; w->ph[k] = ih;
    w->psc[k] = NULL; w->pscw[k] = w->psch[k] = 0;
    mark_dirty(w->ui);
    return TK_IMAGE_OK;
}

tk_widget_t *tk_image(tk_widget_t *parent) {
    return wnew(parent, K_IMAGE);
}

tk_widget_t *tk_image_file(tk_widget_t *parent, const char *path, int ilib_id) {
    tk_widget_t *w = wnew(parent, K_IMAGE);
    if (w && path) tk_image_load(w, path, ilib_id);
    return w;
}

int tk_image_load_bmp(tk_widget_t *w, const char *path)
{
    uint8_t *buf;
    uint32_t *px = NULL;
    size_t len = 0;
    int iw = 0, ih = 0, err = 0, r;
    if (!is_imgw(w) || !path) return TK_IMAGE_ERR_IO;
    buf = img_read_file(path, &len, &err);
    if (!buf) return err;
    r = img_decode_bmp(buf, len, &px, &iw, &ih);
    free(buf);
    if (r != TK_IMAGE_OK) return r;
    image_assign(w, px, iw, ih);
    return TK_IMAGE_OK;
}

int tk_image_load_ilib(tk_widget_t *w, const char *path, int image_id)
{
    uint32_t *px = NULL;
    int iw = 0, ih = 0, r;
    if (!is_imgw(w) || !path) return TK_IMAGE_ERR_IO;
    r = img_decode_ilib(path, image_id, &px, &iw, &ih);
    if (r != TK_IMAGE_OK) return r;
    image_assign(w, px, iw, ih);
    return TK_IMAGE_OK;
}

int tk_image_load(tk_widget_t *w, const char *path, int ilib_id)
{
    uint8_t m[4] = {0, 0, 0, 0};
    ssize_t n;
    int fd;
    if (!is_imgw(w) || !path) return TK_IMAGE_ERR_IO;
    fd = open(path, O_RDONLY, 0);
    if (fd < 0) return TK_IMAGE_ERR_IO;
    n = read(fd, m, 4);
    close(fd);
    if (n == 4 && m[0] == 'I' && m[1] == 'L' && m[2] == 'I' && m[3] == 'B')
        return tk_image_load_ilib(w, path, ilib_id);
    return tk_image_load_bmp(w, path);
}

int tk_image_set_pixels(tk_widget_t *w, const uint32_t *argb, int width, int height)
{
    uint32_t *px;
    size_t n;
    if (!is_imgw(w)) return TK_IMAGE_ERR_IO;
    if (!argb || width <= 0 || height <= 0) return TK_IMAGE_ERR_FORMAT;
    if (width > IMG_MAX_DIM || height > IMG_MAX_DIM ||
        (uint64_t)width * (uint64_t)height > IMG_MAX_PIXELS)
        return TK_IMAGE_ERR_UNSUPPORTED;
    n = (size_t)width * (size_t)height;
    px = (uint32_t *)malloc(n * 4u);
    if (!px) return TK_IMAGE_ERR_NOMEM;
    memcpy(px, argb, n * 4u);
    image_assign(w, px, width, height);
    return TK_IMAGE_OK;
}

void tk_image_clear(tk_widget_t *w) {
    if (!is_imgw(w)) return;
    image_assign(w, NULL, 0, 0);
}

void tk_image_set_mode(tk_widget_t *w, tk_image_mode_t mode) {
    if (!is_imgw(w)) return;
    if ((int)mode < TK_IMAGE_CENTER || (int)mode > TK_IMAGE_FIT) mode = TK_IMAGE_CENTER;
    w->imode = (int)mode;
    mark_dirty(w->ui);
}

void tk_image_set_colorkey(tk_widget_t *w, uint32_t color) {
    if (!is_imgw(w)) return;
    w->key = color & 0x00FFFFFFu;
    w->has_key = 1;
    mark_dirty(w->ui);
}

void tk_image_clear_colorkey(tk_widget_t *w) {
    if (!is_imgw(w)) return;
    w->has_key = 0;
    mark_dirty(w->ui);
}

int tk_image_width(tk_widget_t *w)  { return is_imgw(w) ? w->iw : 0; }
int tk_image_height(tk_widget_t *w) { return is_imgw(w) ? w->ih : 0; }
void tk_image_set_smooth(tk_widget_t *w, int smooth) {
    if (!is_imgw(w)) return;
    w->smooth = smooth ? 1 : 0;
    mark_dirty(w->ui);
}

/* ------------------------------------------------------------------ */
/* dialog helpers: modal message / confirm / input boxes               */
/* Each opens its own small dialog window, runs a nested loop until a   */
/* button is pressed, Esc is hit or the window is closed, then returns. */
/* The parent ui (optional) keeps repainting/resizing but gets no input.*/
/* ------------------------------------------------------------------ */

typedef struct {
    int done, result, cancel_id;
    tk_widget_t *edit;
} dlg_t;

static void dlg_button_cb(tk_widget_t *w, void *user) {
    dlg_t *d = (dlg_t *)user;
    d->result = w->group;               /* button id (group is unused by buttons) */
    d->done = 1;
}

static void dlg_edit_ok(tk_widget_t *w, void *user) {
    dlg_t *d = (dlg_t *)user;
    (void)w;
    d->result = TK_ID_OK;
    d->done = 1;
}

/* greedy word wrap into a malloc'd copy; maxw in pixels */
static char *dlg_wrap(tk_ui_t *ui, const char *s, int maxw) {
    size_t n = strlen(s);
    char *o = (char *)malloc(n + 1);
    int sc = ui->text_scale, line = 0, last_sp = -1, lastw = 0;
    size_t i;
    if (!o) return NULL;
    memcpy(o, s, n + 1);
    for (i = 0; i < n; i++) {
        int cw;
        if (o[i] == '\n') { line = 0; last_sp = -1; continue; }
        cw = char_w(ui, (unsigned char)o[i], sc);
        if (o[i] == ' ') { last_sp = (int)i; lastw = line; }
        if (line + cw > maxw && last_sp >= 0) {
            o[last_sp] = '\n';
            line -= lastw + char_w(ui, ' ', sc);
            last_sp = -1;
            if (line < 0) line = 0;
        }
        line += cw;
    }
    return o;
}

static void dlg_run(dlg_t *d, tk_ui_t *ui, tk_ui_t *parent) {
    while (win_alive(ui->win) && !d->done) {
        win_event_t e;
        while (win_alive(ui->win) && !d->done && win_poll(ui->win, &e)) {
            if (e.type == WIN_EV_KEY && e.ascii == 27) { d->result = d->cancel_id; d->done = 1; break; }
            tk_ui_handle_event(ui, &e);
        }
        if (parent && win_alive(parent->win)) {
            win_event_t pe;
            while (win_poll(parent->win, &pe))
                if (pe.type == WIN_EV_RESIZE) tk_ui_handle_event(parent, &pe);   /* everything else is dropped */
            tk_ui_draw(parent);
        }
        if (d->done) break;
        tk_ui_draw(ui);
        win_sleep_frame();
    }
}

/* open a dialog window sized to its content once the widgets exist */
static tk_ui_t *dlg_open(tk_ui_t *parent, const char *title) {
    tk_ui_t *ui = tk_ui_create_window_flags(title ? title : "", 320, 140, WIN_FLAG_DIALOG);
    if (!ui) return NULL;
    if (parent) { ui->th = parent->th; ui->text_scale = parent->text_scale; }
    tk_set_layout(ui->root, TK_LAYOUT_VBOX, 12, 10);
    return ui;
}

static void dlg_fit(tk_ui_t *ui, int minw) {
    int pw, ph;
    get_pref(ui->root, &pw, &ph);
    win_resize(ui->win, imax(pw, minw), ph);
    mark_layout(ui);
}

static tk_widget_t *dlg_buttons(tk_ui_t *ui, dlg_t *d, int flags, int *first_id) {
    static const char *names[5] = {"", "OK", "Cancel", "Yes", "No"};
    int ids[3], n = 0;
    tk_widget_t *row = tk_panel(ui->root, TK_LAYOUT_HBOX), *first = NULL;
    if (!row) return NULL;
    tk_set_layout(row, TK_LAYOUT_HBOX, 0, 8);
    tk_set_weight(tk_label(row, ""), 1);                     /* pushes the buttons right */
    switch (flags & 0x0F) {
        case TK_MB_OK_CANCEL:     ids[0] = TK_ID_OK;  ids[1] = TK_ID_CANCEL; n = 2; d->cancel_id = TK_ID_CANCEL; break;
        case TK_MB_YES_NO:        ids[0] = TK_ID_YES; ids[1] = TK_ID_NO;     n = 2; d->cancel_id = TK_ID_NO;     break;
        case TK_MB_YES_NO_CANCEL: ids[0] = TK_ID_YES; ids[1] = TK_ID_NO; ids[2] = TK_ID_CANCEL; n = 3; d->cancel_id = TK_ID_CANCEL; break;
        default:                  ids[0] = TK_ID_OK;                         n = 1; d->cancel_id = TK_ID_OK;     break;
    }
    for (int i = 0; i < n; i++) {
        tk_widget_t *b = tk_button(row, names[ids[i]], dlg_button_cb, d);
        if (!b) continue;
        b->group = ids[i];
        if (!first) first = b;
    }
    if (first_id) *first_id = n ? ids[0] : 0;
    return first;
}

int tk_msgbox(tk_ui_t *parent, const char *title, const char *text, int flags) {
    dlg_t d;
    tk_ui_t *ui;
    tk_widget_t *first;
    char *wrapped;
    int result;
    memset(&d, 0, sizeof(d));
    ui = dlg_open(parent, title);
    if (!ui) return TK_ID_CANCEL;
    wrapped = dlg_wrap(ui, text ? text : "", 320 * ui->text_scale);
    {
        /* icons.ilib: error X 31, warning 35, info 33, help 34, success 32 */
        static const int icon_ids[] = { -1, 31, 35, 33, 34, 32 };
        int kind = (flags >> 4) & 0x0F;
        tk_widget_t *row = (kind >= 1 && kind <= 5) ? tk_panel(ui->root, TK_LAYOUT_HBOX) : NULL;
        if (row) {
            tk_set_layout(row, TK_LAYOUT_HBOX, 0, 12);
            tk_image_file(row, "/ModuOS/shared/assets/icons.ilib", icon_ids[kind]);
        }
        tk_label(row ? row : ui->root, wrapped ? wrapped : "");
    }
    free(wrapped);
    first = dlg_buttons(ui, &d, flags, NULL);
    dlg_fit(ui, 220 * ui->text_scale);
    if (first) tk_focus(first);
    dlg_run(&d, ui, parent);
    result = d.done ? d.result : d.cancel_id;      /* window closed with X */
    tk_ui_destroy(ui);
    return result;
}

int tk_confirm(tk_ui_t *parent, const char *title, const char *text) {
    return tk_msgbox(parent, title, text, TK_MB_YES_NO | TK_MB_ICONQUESTION) == TK_ID_YES;
}

int tk_input_box(tk_ui_t *parent, const char *title, const char *prompt,
                 char *buf, int bufsize, int password) {
    dlg_t d;
    tk_ui_t *ui;
    char *wrapped;
    int ok;
    if (!buf || bufsize < 2) return 0;
    memset(&d, 0, sizeof(d));
    ui = dlg_open(parent, title);
    if (!ui) return 0;
    wrapped = dlg_wrap(ui, prompt ? prompt : "", 320 * ui->text_scale);
    tk_label(ui->root, wrapped ? wrapped : "");
    free(wrapped);
    d.edit = tk_textbox(ui->root, buf, bufsize - 1, NULL, NULL);
    if (d.edit) {
        tk_textbox_set_password(d.edit, password);
        tk_set_activate(d.edit, dlg_edit_ok);
        d.edit->user = &d;
    }
    dlg_buttons(ui, &d, TK_MB_OK_CANCEL, NULL);
    dlg_fit(ui, 280 * ui->text_scale);
    if (d.edit) tk_focus(d.edit);
    dlg_run(&d, ui, parent);
    ok = d.done && d.result == TK_ID_OK;
    if (ok && d.edit) strlcpy(buf, tk_get_text(d.edit), (size_t)bufsize);
    tk_ui_destroy(ui);
    return ok;
}

/* ------------------------------------------------------------------ */
/* toolbar                                                             */
/* A toolbar is an HBOX panel with a panel-colored background and a     */
/* bottom rule. Its items are flat buttons (optional icon, optional     */
/* text, optional toggle state) that do not take keyboard focus.        */
/* ------------------------------------------------------------------ */

tk_widget_t *tk_toolbar(tk_widget_t *parent) {
    tk_widget_t *w = tk_panel(parent, TK_LAYOUT_HBOX);
    if (!w) return NULL;
    w->toolbar = 1;
    w->padding = 3;
    w->spacing = 2;
    return w;
}

static tk_widget_t *toolbar_item(tk_widget_t *tb, const char *text, const uint32_t *argb,
                                 int iw, int ih, int toggle, tk_cb_t cb, void *user) {
    tk_widget_t *b;
    if (!tb || tb->kind != K_PANEL) return NULL;
    b = tk_button(tb, text, cb, user);
    if (!b) return NULL;
    b->flat = 1;
    b->toggle = toggle ? 1 : 0;
    b->focusable = 0;
    if (argb && iw > 0 && ih > 0 && iw <= 256 && ih <= 256) {
        size_t n = (size_t)iw * (size_t)ih;
        b->img = (uint32_t *)malloc(n * 4u);
        if (b->img) { memcpy(b->img, argb, n * 4u); b->iw = iw; b->ih = ih; }
    }
    mark_layout(b->ui);
    return b;
}

tk_widget_t *tk_toolbar_button(tk_widget_t *tb, const char *text, tk_cb_t cb, void *user) {
    return toolbar_item(tb, text, NULL, 0, 0, 0, cb, user);
}

tk_widget_t *tk_toolbar_icon(tk_widget_t *tb, const uint32_t *argb, int w, int h,
                             const char *text, tk_cb_t cb, void *user) {
    return toolbar_item(tb, text, argb, w, h, 0, cb, user);
}

tk_widget_t *tk_toolbar_toggle(tk_widget_t *tb, const char *text, const uint32_t *argb, int w, int h,
                               int checked, tk_cb_t cb, void *user) {
    tk_widget_t *b = toolbar_item(tb, text, argb, w, h, 1, cb, user);
    if (b) b->checked = checked ? 1 : 0;
    return b;
}

tk_widget_t *tk_toolbar_separator(tk_widget_t *tb) {
    tk_widget_t *s;
    if (!tb || tb->kind != K_PANEL) return NULL;
    s = tk_separator(tb);
    if (s) tk_set_size(s, 5, 0);            /* thin vertical rule with a little air */
    return s;
}

tk_widget_t *tk_toolbar_label(tk_widget_t *tb, const char *text) {
    if (!tb || tb->kind != K_PANEL) return NULL;
    return tk_label(tb, text ? text : "");
}

tk_widget_t *tk_toolbar_spacer(tk_widget_t *tb) {
    tk_widget_t *l;
    if (!tb || tb->kind != K_PANEL) return NULL;
    l = tk_label(tb, "");
    if (l) tk_set_weight(l, 1);             /* pushes following items to the right */
    return l;
}