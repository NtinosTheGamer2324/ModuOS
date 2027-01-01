#pragma once
/*
 * lib_guitk.h - small retained-mode widget toolkit for mdw (guitk.sqrl)
 *
 * Sits on top of windows.sqrl (windows.h). Depends on: libc.sqrl, fnt.sqrl,
 * windows.sqrl.  Everything draws into the win_t pixel buffer and is shown
 * with win_present().
 *
 * Minimal example:
 *
 *   static void on_click(tk_widget_t *w, void *user) {
 *       tk_ui_quit((tk_ui_t *)user);
 *   }
 *
 *   int md_main(long argc, char **argv) {
 *       tk_ui_t *ui = tk_ui_create_window("Hello", 260, 140);
 *       if (!ui) return 1;
 *       tk_widget_t *root = tk_ui_root(ui);
 *       tk_set_layout(root, TK_LAYOUT_VBOX, 10, 8);
 *       tk_label(root, "Hello from guitk");
 *       tk_widget_t *t = tk_textbox(root, "", 64, NULL, NULL);
 *       (void)t;
 *       tk_button(root, "Quit", on_click, ui);
 *       tk_ui_run(ui);
 *       tk_ui_destroy(ui);
 *       return 0;
 *   }
 *
 * Layout:
 *   TK_LAYOUT_NONE  children are placed with tk_set_bounds() (relative to the
 *                   parent's top-left). w/h of 0 means "preferred size".
 *   TK_LAYOUT_VBOX  children stacked top->bottom, filling the width.
 *   TK_LAYOUT_HBOX  children placed left->right, filling the height.
 *   TK_LAYOUT_GRID  children fill a table row by row (tk_set_grid_columns()
 *                   = number of columns). Column width = widest child in it,
 *                   row height = tallest child in it. A child may span
 *                   several columns (tk_set_col_span()). tk_set_weight(n>0)
 *                   makes the child's column share leftover width.
 *                   padding / spacing apply as in the boxes (spacing is used
 *                   between columns and between rows). Scrollable like VBOX.
 *   In a box, tk_set_size() overrides a child's preferred size and
 *   tk_set_weight(n>0) makes it share leftover space (like "expand").
 *
 * Text scale:
 *   Text is drawn with win_text_scaled(), so every glyph pixel becomes an
 *   N x N block (integer scale 1..8). tk_ui_set_text_scale() sets the default
 *   for the whole ui; tk_set_text_scale() overrides it for one widget, and a
 *   panel's override is inherited by its children (0 = inherit). Preferred
 *   sizes, list rows, button padding, checkbox/radio glyphs and list
 *   scrollbars all follow the scale. The window is NOT resized for you: pick
 *   a window size that fits (or resize it with win_resize()).
 *
 * Images:
 *   tk_image() creates an image widget; tk_image_load() fills it from a
 *   24/32-bit (also 1/4/8/16-bit) uncompressed .bmp or from one entry of an
 *   .ilib library (the format is detected from the file contents, not the
 *   extension). Pixels are kept as 0xAARRGGBB, drawn with alpha blending,
 *   and scaled with nearest-neighbour according to tk_image_set_mode().
 *   The preferred size of an image widget is the size of the image (64x64
 *   while empty). Set a callback with tk_set_callback() to make it clickable.
 *
 *     tk_widget_t *logo = tk_image(root);
 *     tk_image_load(logo, "/ModuOS/shared/assets/logo.bmp", 0);
 *     tk_image_set_mode(logo, TK_IMAGE_FIT);
 *     tk_set_size(logo, 0, 96);
 *
 * Notes:
 *   - Widgets are owned by their parent; tk_ui_destroy() frees everything.
 *   - Callbacks run from inside tk_ui_handle_event(). Destroying the widget
 *     that is currently calling you back is not supported; hide it instead.
 *   - Text is 8-bit (ASCII / Latin-1 glyphs of the system font).
 *   - Canvas draw callbacks are NOT clipped to the widget; stay inside the
 *     rectangle you are given.
 *   - Image scaling is cached per widget; tk_image_set_smooth(w,1) = bilinear.
 *   - Not thread-safe. Use from the thread that owns the win_t.
 */
#include <stdint.h>
#include <stddef.h>
#include "windows.h"

typedef struct tk_ui     tk_ui_t;
typedef struct tk_widget tk_widget_t;

/* generic "something happened" callback: click, toggle, changed, activate */
typedef void (*tk_cb_t)(tk_widget_t *w, void *user);

/* canvas drawing: (x,y,cw,ch) is the widget rect in window coordinates */
typedef void (*tk_draw_cb_t)(tk_widget_t *w, win_t *win, int x, int y, int cw, int ch, void *user);

/* canvas input: mouse x/y in the event are relative to the canvas.
 * Return non-zero if you handled the event. Mouse move/up keep arriving
 * while a button pressed on the canvas is held, even outside it. */
typedef int (*tk_event_cb_t)(tk_widget_t *w, const win_event_t *ev, void *user);

/* called once per frame from tk_ui_run() */
typedef void (*tk_idle_cb_t)(tk_ui_t *ui, void *user);

/* right click on a widget: x,y are WINDOW coordinates, ready for tk_popup_menu() */
typedef void (*tk_context_cb_t)(tk_widget_t *w, int x, int y, void *user);

/* popup menu: id = index of the chosen item. Called after the popup closed. */
typedef void (*tk_menu_cb_t)(tk_ui_t *ui, int id, void *user);

/* tk_msgbox() button sets and results */
#define TK_MB_OK            0
#define TK_MB_OK_CANCEL     1
#define TK_MB_YES_NO        2
#define TK_MB_YES_NO_CANCEL 3
/* OR one of these into the button set to show an icons.ilib icon */
#define TK_MB_ICONERROR    0x10
#define TK_MB_ICONWARNING  0x20
#define TK_MB_ICONINFO     0x30
#define TK_MB_ICONQUESTION 0x40
#define TK_MB_ICONSUCCESS  0x50
#define TK_ID_OK      1
#define TK_ID_CANCEL  2
#define TK_ID_YES     3
#define TK_ID_NO      4

typedef enum {
    TK_LAYOUT_NONE = 0,
    TK_LAYOUT_VBOX,
    TK_LAYOUT_HBOX,
    TK_LAYOUT_GRID
} tk_layout_t;

typedef enum {
    TK_ALIGN_LEFT = 0,
    TK_ALIGN_CENTER,
    TK_ALIGN_RIGHT
} tk_align_t;

/* how an image widget places its picture inside its rectangle */
typedef enum {
    TK_IMAGE_CENTER = 0,   /* natural size, centered (cropped if larger)   */
    TK_IMAGE_TOPLEFT,      /* natural size, anchored at the top-left       */
    TK_IMAGE_STRETCH,      /* scaled to fill the whole rectangle           */
    TK_IMAGE_FIT           /* scaled to fit, keeping the aspect ratio      */
} tk_image_mode_t;

/* image loading results (0 = ok) */
#define TK_IMAGE_OK              0
#define TK_IMAGE_ERR_IO         -1   /* cannot open / read the file        */
#define TK_IMAGE_ERR_FORMAT     -2   /* not a (valid) BMP / ILIB           */
#define TK_IMAGE_ERR_UNSUPPORTED -3  /* RLE BMP, too large, ...            */
#define TK_IMAGE_ERR_NOMEM      -4
#define TK_IMAGE_ERR_NOTFOUND   -5   /* ILIB has no image with that id     */

typedef struct {
    uint32_t bg;          /* window background */
    uint32_t panel;       /* bordered panel / group box fill */
    uint32_t fg;          /* text */
    uint32_t fg_dim;      /* disabled text, hints */
    uint32_t border;
    uint32_t border_hi;   /* focus / hover border */
    uint32_t accent;      /* selection, check marks, slider fill */
    uint32_t accent_fg;   /* text on accent */
    uint32_t button;
    uint32_t button_hover;
    uint32_t button_down;
    uint32_t field;       /* textbox / list / checkbox interior */
} tk_theme_t;

void tk_theme_dark(tk_theme_t *t);
void tk_theme_light(tk_theme_t *t);

/* ---- ui context ---- */
tk_ui_t     *tk_ui_create(win_t *win);                       /* you keep owning win */
tk_ui_t     *tk_ui_create_window(const char *title, int w, int h); /* opens + owns window */
/* Same, but with WIN_FLAG_* titlebar options ORed in (windows.h), e.g.
 * WIN_FLAG_NO_MAXIMIZE | WIN_FLAG_NO_MINIMIZE for a fixed-size dialog. */
tk_ui_t     *tk_ui_create_window_flags(const char *title, int w, int h, unsigned win_flags);
void         tk_ui_destroy(tk_ui_t *ui);                     /* frees widgets (closes window if owned) */
win_t       *tk_ui_window(tk_ui_t *ui);
tk_widget_t *tk_ui_root(tk_ui_t *ui);                        /* panel filling the window */
tk_widget_t *tk_ui_focus(tk_ui_t *ui);                       /* focused widget or NULL */
void         tk_ui_set_theme(tk_ui_t *ui, const tk_theme_t *t);
void         tk_ui_set_text_scale(tk_ui_t *ui, int scale);   /* 1..8, default 1 */
int          tk_ui_get_text_scale(tk_ui_t *ui);

/* Main loop helpers. Either call tk_ui_run(), or drive it yourself:
 *   while (win_alive(w)) { while (win_poll(w,&e)) tk_ui_handle_event(ui,&e);
 *                          tk_ui_draw(ui); win_sleep_frame(); }            */
int          tk_ui_run(tk_ui_t *ui);                         /* returns when window dies or tk_ui_quit() */
void         tk_ui_quit(tk_ui_t *ui);
void         tk_ui_set_idle(tk_ui_t *ui, tk_idle_cb_t cb, void *user);
int          tk_ui_handle_event(tk_ui_t *ui, const win_event_t *ev);  /* 1 if consumed */
void         tk_ui_draw(tk_ui_t *ui);                        /* redraws + presents only if something changed */
void         tk_ui_invalidate(tk_ui_t *ui);                  /* force a redraw on next tk_ui_draw() */

/* ---- popup layer (context menus) ----
 * Drawn above everything and hit-tested first; modal while open (click
 * outside / Esc closes, Up/Down/Enter navigate, a press activates).
 * x,y are WINDOW coordinates (canvas events are canvas-relative: add the
 * canvas origin from tk_widget_rect()). Items are copied. An item "-" is a
 * separator, an item starting with '!' is shown disabled (without the '!').
 * The menu is kept inside the window. */
void         tk_popup_menu(tk_ui_t *ui, int x, int y, const char *const *items, int count,
                           tk_menu_cb_t cb, void *user);
void         tk_popup_close(tk_ui_t *ui);
int          tk_popup_active(tk_ui_t *ui);

/* ---- dialog helpers (modal, blocking) ----
 * Each opens a small dialog window, runs its own loop and returns when it is
 * dismissed. `parent` may be NULL; if given, its theme and text scale are
 * used and it keeps repainting (but receives no input) meanwhile.
 * Enter activates the focused button / accepts the input, Esc cancels.
 * Closing the window with X counts as Cancel (No for YES_NO, OK for OK). */
int          tk_msgbox(tk_ui_t *parent, const char *title, const char *text, int flags);   /* TK_ID_* */
int          tk_confirm(tk_ui_t *parent, const char *title, const char *text);              /* 1 = Yes */
/* buf holds the initial text and receives the result; 1 = OK, 0 = cancelled (buf untouched) */
int          tk_input_box(tk_ui_t *parent, const char *title, const char *prompt,
                          char *buf, int bufsize, int password);

/* ---- widget constructors (parent must be non-NULL; NULL return = out of memory) ---- */
tk_widget_t *tk_panel(tk_widget_t *parent, tk_layout_t layout);
tk_widget_t *tk_label(tk_widget_t *parent, const char *text);
tk_widget_t *tk_button(tk_widget_t *parent, const char *text, tk_cb_t cb, void *user);
tk_widget_t *tk_checkbox(tk_widget_t *parent, const char *text, int checked, tk_cb_t cb, void *user);
/* radios with the same group id under the same parent are mutually exclusive */
tk_widget_t *tk_radio(tk_widget_t *parent, const char *text, int group, int checked, tk_cb_t cb, void *user);
/* cb = text changed, tk_set_activate() = Enter pressed. max_len <= 0 -> 255 */
tk_widget_t *tk_textbox(tk_widget_t *parent, const char *text, int max_len, tk_cb_t cb, void *user);
tk_widget_t *tk_slider(tk_widget_t *parent, int min, int max, int value, tk_cb_t cb, void *user);
tk_widget_t *tk_progress(tk_widget_t *parent, int min, int max, int value);
/* cb = selection changed, tk_set_activate() = double-click / Enter */
tk_widget_t *tk_list(tk_widget_t *parent, tk_cb_t cb, void *user);
tk_widget_t *tk_separator(tk_widget_t *parent);
tk_widget_t *tk_canvas(tk_widget_t *parent, tk_draw_cb_t draw, tk_event_cb_t events, void *user);
tk_widget_t *tk_image(tk_widget_t *parent);                                       /* empty image widget */
/* tk_image() + tk_image_load(); the widget is returned even if loading failed */
tk_widget_t *tk_image_file(tk_widget_t *parent, const char *path, int ilib_id);

/* ---- image button ----
 * A clickable picture (no text). tk_image_load()/tk_image_set_pixels()/
 * tk_image_set_mode()/colorkey/smooth work on it for the normal image;
 * tk_image_button_load() sets the hover / pressed pictures (optional).
 * Without a hover/pressed picture a frame is drawn on hover and the picture
 * is nudged 1px when pressed. Keyboard focusable like a normal button. */
#define TK_IBTN_NORMAL 0
#define TK_IBTN_HOVER  1
#define TK_IBTN_DOWN   2
tk_widget_t *tk_image_button(tk_widget_t *parent, tk_cb_t cb, void *user);
tk_widget_t *tk_image_button_file(tk_widget_t *parent, const char *path, int ilib_id, tk_cb_t cb, void *user);
int          tk_image_button_load(tk_widget_t *w, int state, const char *path, int ilib_id); /* path NULL clears hover/down */
void         tk_image_button_set_scale(tk_widget_t *w, int scale);   /* 1..8: picture size = image size * scale (preferred size follows) */
void         tk_image_button_set_frame(tk_widget_t *w, int framed);   /* 1 = always draw the button frame */

/* ---- knob (rotary, like a volume knob) ----
 * Drag up/down (or left/right) to turn, arrow keys / PgUp / PgDn / Home / End
 * when focused. 270 degree sweep. Callback = value changed (during drag too).
 * Range / value use tk_set_range() / tk_set_value() / tk_get_value().
 * Preferred size 44x44; it draws as a circle fitted into its rectangle. */
tk_widget_t *tk_knob(tk_widget_t *parent, int min, int max, int value, tk_cb_t cb, void *user);

/* ---- dropdown (combo box) ----
 * Shows the selected item; clicking opens a popup list. cb = selection
 * changed by the user. Items can be added / removed / renamed at any time. */
tk_widget_t *tk_dropdown(tk_widget_t *parent, tk_cb_t cb, void *user);
int          tk_dropdown_add(tk_widget_t *w, const char *text);                   /* returns index */
int          tk_dropdown_insert(tk_widget_t *w, int index, const char *text);     /* returns index */
void         tk_dropdown_remove(tk_widget_t *w, int index);
void         tk_dropdown_clear(tk_widget_t *w);
int          tk_dropdown_count(tk_widget_t *w);
int          tk_dropdown_selected(tk_widget_t *w);                                /* -1 = none */
void         tk_dropdown_select(tk_widget_t *w, int index);                       /* no callback */
const char  *tk_dropdown_item(tk_widget_t *w, int index);                         /* NULL if out of range */
void         tk_dropdown_set_item(tk_widget_t *w, int index, const char *text);   /* rename an item */

/* ---- common ---- */
void         tk_destroy(tk_widget_t *w);                     /* removes + frees w and its children */
tk_ui_t     *tk_widget_ui(tk_widget_t *w);
tk_widget_t *tk_parent(tk_widget_t *w);
void         tk_set_bounds(tk_widget_t *w, int x, int y, int width, int height);  /* TK_LAYOUT_NONE parents */
void         tk_set_size(tk_widget_t *w, int pref_w, int pref_h);                 /* 0 = automatic */
void         tk_set_weight(tk_widget_t *w, int weight);                           /* box layouts */
void         tk_set_visible(tk_widget_t *w, int visible);
void         tk_set_enabled(tk_widget_t *w, int enabled);
void         tk_set_focusable(tk_widget_t *w, int focusable);
void         tk_set_align(tk_widget_t *w, tk_align_t align);                      /* labels */
void         tk_set_text_scale(tk_widget_t *w, int scale);                        /* 0 = inherit */
int          tk_get_text_scale(tk_widget_t *w);                                   /* effective scale */
void         tk_set_fg(tk_widget_t *w, uint32_t color);
void         tk_set_bg(tk_widget_t *w, uint32_t color);
void         tk_clear_colors(tk_widget_t *w);                                     /* back to theme */
void         tk_set_text(tk_widget_t *w, const char *text);
const char  *tk_get_text(tk_widget_t *w);                                         /* never NULL */
void         tk_set_userdata(tk_widget_t *w, void *user);
void        *tk_get_userdata(tk_widget_t *w);
void         tk_set_callback(tk_widget_t *w, tk_cb_t cb);
void         tk_set_activate(tk_widget_t *w, tk_cb_t cb);
void         tk_focus(tk_widget_t *w);
void         tk_invalidate(tk_widget_t *w);                                       /* repaint (canvas) */
void         tk_widget_rect(tk_widget_t *w, int *x, int *y, int *width, int *height); /* window coords */

/* ---- right click ----
 * Called on a right press over the widget or any child without a handler of
 * its own. Do not destroy widgets from it; open a menu and act in the menu
 * callback. Canvases are not affected: they get the event themselves. */
void         tk_set_context(tk_widget_t *w, tk_context_cb_t cb, void *user);
/* Makes w the first child of its parent, e.g. to put a toolbar added later
 * above the existing widgets. */
void         tk_move_first(tk_widget_t *w);

/* ---- toolbar ----
 * tk_toolbar() is a horizontal strip: put it first in a VBOX root (it fills
 * the width, height = tallest item). Items are flat buttons without keyboard
 * focus; icons are 0xAARRGGBB top-down pixels (copied, max 256x256, drawn
 * unscaled next to the optional text). Toggles use tk_get_checked() /
 * tk_set_checked(); the callback fires after the state flipped.
 * Use tk_set_enabled() / tk_set_text() on the returned widgets as usual.
 *
 *   tk_widget_t *tb = tk_toolbar(root);
 *   tk_toolbar_button(tb, "New", on_new, ui);
 *   tk_toolbar_icon(tb, open_px, 16, 16, "Open", on_open, ui);
 *   tk_toolbar_separator(tb);
 *   tk_toolbar_label(tb, "Zoom:");
 *   tk_toolbar_toggle(tb, "Bold", NULL, 0, 0, 0, on_bold, ui);
 *   tk_toolbar_spacer(tb);
 *   tk_toolbar_button(tb, "Help", on_help, ui);
 */
tk_widget_t *tk_toolbar(tk_widget_t *parent);
tk_widget_t *tk_toolbar_button(tk_widget_t *tb, const char *text, tk_cb_t cb, void *user);
tk_widget_t *tk_toolbar_icon(tk_widget_t *tb, const uint32_t *argb, int w, int h,
                             const char *text, tk_cb_t cb, void *user);   /* text may be NULL */
tk_widget_t *tk_toolbar_toggle(tk_widget_t *tb, const char *text, const uint32_t *argb, int w, int h,
                               int checked, tk_cb_t cb, void *user);       /* icon/text optional */
tk_widget_t *tk_toolbar_separator(tk_widget_t *tb);
tk_widget_t *tk_toolbar_label(tk_widget_t *tb, const char *text);          /* plain text item */
tk_widget_t *tk_toolbar_spacer(tk_widget_t *tb);                           /* flexible gap */

/* ---- panel ---- */
void         tk_set_layout(tk_widget_t *panel, tk_layout_t layout, int padding, int spacing);
void         tk_set_grid_columns(tk_widget_t *panel, int cols);                   /* TK_LAYOUT_GRID: columns (default 2, max 16; 0 = auto, as many as fit the width) */
void         tk_set_col_span(tk_widget_t *w, int span);                           /* child of a grid: columns spanned (default 1) */
void         tk_panel_set_border(tk_widget_t *panel, int bordered);               /* text = group box title */

/* ---- checkbox / radio ---- */
int          tk_get_checked(tk_widget_t *w);
void         tk_set_checked(tk_widget_t *w, int checked);                         /* no callback */

/* ---- slider orientation ---- */
void         tk_slider_set_vertical(tk_widget_t *w, int vertical);                /* 1 = vertical (max at the top; preferred size 18x120) */

/* ---- scrollable panel ----
 * With tk_panel_set_scrollable(p, 1) a VBOX or TK_LAYOUT_NONE panel keeps its
 * own size and scrolls its content vertically: a scrollbar appears when the
 * content is taller than the panel (drag the thumb, click the track; Tab to a
 * hidden child scrolls it into view). Give the panel a size (tk_set_size() or
 * tk_set_weight()), otherwise it just grows to fit its content. Children are
 * clipped to the panel. (HBOX panels do not scroll.) */
void         tk_panel_set_scrollable(tk_widget_t *panel, int scrollable);
void         tk_panel_scroll_to(tk_widget_t *panel, int y);                        /* pixels from the top, clamped */
int          tk_panel_get_scroll(tk_widget_t *panel);
int          tk_panel_content_height(tk_widget_t *panel);                          /* as of the last layout */

/* ---- slider / progress / knob ---- */
void         tk_set_range(tk_widget_t *w, int min, int max);
void         tk_set_value(tk_widget_t *w, int value);                             /* no callback */
int          tk_get_value(tk_widget_t *w);

/* ---- textbox ---- */
void         tk_textbox_set_password(tk_widget_t *w, int password);
void         tk_textbox_set_hint(tk_widget_t *w, const char *hint);

/* ---- list ---- */
int          tk_list_add(tk_widget_t *w, const char *text);                       /* returns index */
void         tk_list_remove(tk_widget_t *w, int index);
void         tk_list_clear(tk_widget_t *w);
int          tk_list_count(tk_widget_t *w);
int          tk_list_selected(tk_widget_t *w);                                    /* -1 = none */
void         tk_list_select(tk_widget_t *w, int index);                           /* no callback */
const char  *tk_list_item(tk_widget_t *w, int index);                             /* NULL if out of range */

/* ---- image ----
 * All loaders return TK_IMAGE_OK or a negative TK_IMAGE_ERR_*. On failure the
 * widget keeps whatever image it had before. */
int          tk_image_load(tk_widget_t *w, const char *path, int ilib_id);        /* BMP or ILIB, auto-detected; ilib_id only used for ILIB */
int          tk_image_load_bmp(tk_widget_t *w, const char *path);
int          tk_image_load_ilib(tk_widget_t *w, const char *path, int image_id);
int          tk_image_set_pixels(tk_widget_t *w, const uint32_t *argb, int width, int height); /* copies; 0xAARRGGBB, top-down */
void         tk_image_clear(tk_widget_t *w);                                      /* remove the picture */
void         tk_image_set_mode(tk_widget_t *w, tk_image_mode_t mode);
void         tk_image_set_colorkey(tk_widget_t *w, uint32_t color);               /* WIN_RGB(): pixels of this color are transparent */
void         tk_image_clear_colorkey(tk_widget_t *w);
void         tk_image_set_smooth(tk_widget_t *w, int smooth);                     /* 1 = bilinear scaling (default nearest); ignored with a color key */
int          tk_image_width(tk_widget_t *w);                                      /* 0 if empty */
int          tk_image_height(tk_widget_t *w);