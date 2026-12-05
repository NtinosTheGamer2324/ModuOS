#include "libc/libc.h"
#include "libc/string.h"
#include "windows.h"
#include "lib_guitk.h"
#include "lib_qrcode.h"

static tk_ui_t *ui;
static tk_widget_t *qrcodedraw;
static tk_widget_t *txtbox;

static uint8_t qr_buffer[QR_BUFFER_SIZE];
static int qr_size = 0;
static int qr_generated = 0;

static void qr_draw_cb(tk_widget_t *w, win_t *win, int x, int y, int cw, int ch, void *user)
{
    (void)w; (void)user;
    
    // Fill background with white
    win_fill_rect(win, x, y, cw, ch, WIN_RGB(255, 255, 255));

    if (!qr_generated || qr_size <= 0) return;

    int min_dim = (cw < ch) ? cw : ch;
    int margin = 16;
    int usable_dim = min_dim - (margin * 2);
    if (usable_dim < qr_size) usable_dim = qr_size;

    int scale = usable_dim / qr_size;
    if (scale < 1) scale = 1;

    int qr_total_px = qr_size * scale;
    int start_x = x + (cw - qr_total_px) / 2;
    int start_y = y + (ch - qr_total_px) / 2;

    // Render modules using qrcode_get_module
    for (int py = 0; py < qr_size; py++) {
        for (int px = 0; px < qr_size; px++) {
            if (qrcode_get_module(qr_buffer, qr_size, px, py)) {
                win_fill_rect(win, start_x + (px * scale), start_y + (py * scale), scale, scale, WIN_RGB(0, 0, 0));
            }
        }
    }
}

static void on_reset(tk_widget_t *w, void *user)
{
    (void)w; (void)user;
    if (txtbox) tk_set_text(txtbox, "");
    qr_generated = 0;
    qr_size = 0;
    if (qrcodedraw) tk_invalidate(qrcodedraw);
}

static void on_generate(tk_widget_t *w, void *user)
{
    (void)w; (void)user;
    if (!txtbox) return;
    const char *text = tk_get_text(txtbox);
    if (!text || text[0] == '\0') {
        qr_generated = 0;
        qr_size = 0;
        if (qrcodedraw) tk_invalidate(qrcodedraw);
        return;
    }

    int res = qrcode_encode(text, QR_ECC_MEDIUM, qr_buffer);
    if (res > 0) {
        qr_size = res;
        qr_generated = 1;
    } else {
        qr_generated = 0;
        qr_size = 0;
    }
    if (qrcodedraw) tk_invalidate(qrcodedraw);
}

int md_main(long argc, char **argv)
{
    (void)argc; (void)argv;
    ui = tk_ui_create_window_flags("QR Code Generator", 350, 400, WIN_FLAG_NO_MAXIMIZE);
    if (!ui) return 1;

    tk_widget_t *root = tk_ui_root(ui);
    tk_set_layout(root, TK_LAYOUT_VBOX, 10, 8);

    tk_widget_t *tb = tk_toolbar(root);
    if (tb) {
        tk_toolbar_button(tb, "Reset", on_reset, NULL);
    }

    qrcodedraw = tk_canvas(root, qr_draw_cb, NULL, NULL);
    if (qrcodedraw) {
        tk_set_weight(qrcodedraw, 1);
    }

    txtbox = tk_textbox(root, "", 128, NULL, NULL);
    if (txtbox) {
        tk_textbox_set_hint(txtbox, "Enter the QR text here");
    }

    tk_button(root, "Generate", on_generate, NULL);

    tk_ui_run(ui);
    tk_ui_destroy(ui);
    return 0;
}