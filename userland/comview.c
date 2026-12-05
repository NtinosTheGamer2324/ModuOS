/*
 * comview_gui.c — ModuOS serial port viewer/editor, mdw window client
 *
 * Build: add "comview_gui:fnt" to DYNAMIC_APPS in userland/build.sh (like mdinfo).
 * Uses $/dev/serial/com1..com4 + com_ioc_t (com_abi.h) and the mdw
 * protocol (wm_protocol.h).
 *
 * Mouse: click the COM tabs and the buttons (Baud / Data / Stop / Parity cycle
 * on click, DTR / RTS toggle, Flush, Hex<->ASCII, Send, Clear).
 * Keys (optional shortcuts): 1-4 b d s p t r f x w c, Enter/Esc in send mode.
 */

#include "libc/libc.h"
#include "lib_fnt.h"
#include "wm_protocol.h"
#include "wm_client_resize.h"
#include "../include/moduos/kernel/COM/com_abi.h"

#define FONT_PRIMARY  "/ModuOS/shared/assets/fonts/Terminus.fnt"
#define FONT_FALLBACK "/ModuOS/shared/assets/fonts/Unicode.fnt"

#define INIT_W 640
#define INIT_H 420
#define LOG_CAP 4096

/* palette 0xAARRGGBB */
#define C_BG    0xFF14161Au
#define C_PANEL 0xFF1F2329u
#define C_TEXT  0xFFDDE1E6u
#define C_DIM   0xFF7A828Cu
#define C_GOOD  0xFF4CD27Au
#define C_BAD   0xFFF0525Cu
#define C_WARN  0xFFE8C14Au
#define C_SEL   0xFF3A7BD5u
#define C_BTN   0xFF2A2F37u
#define C_BTN_H 0xFF3C4552u
#define C_BTN_ON 0xFF2E7D4Fu
#define C_BORDER 0xFF4A515Bu

/* button / action ids */
enum {
    A_PORT1 = 1, A_PORT2, A_PORT3, A_PORT4,
    A_BAUD = 10, A_DATA, A_STOP, A_PAR, A_DTR, A_RTS,
    A_FLUSH, A_HEX, A_SEND, A_CLEAR, A_SEND_OK, A_SEND_CANCEL
};

typedef struct { int x, y, w, h, id; } btn_t;
#define MAX_BTNS 24

static const uint32_t BAUDS[] = {300, 1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200};
#define NBAUDS (int)(sizeof BAUDS / sizeof BAUDS[0])
static const char *PAR_NAME[] = {"None", "Odd", "Even", "Mark", "Space"};

static uint32_t *g_buf;
static int g_W = INIT_W, g_H = INIT_H;
static fnt_font_t *g_font;
static int g_cw = 8, g_lh = 16;

static btn_t g_btns[MAX_BTNS];
static int g_nb = 0;
static int g_mx = -1, g_my = -1;

static int g_com = -1;
static int g_port = 1;
static unsigned char g_log[LOG_CAP];
static int g_log_n = 0;
static uint32_t g_rx_total = 0;
static int g_hex = 1;
static int g_sending = 0;
static char g_input[72];
static int g_input_n = 0;
static char g_msg[80] = "";

/* ---------- font / drawing ---------- */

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

static void rect(int x, int y, int w, int h, uint32_t c) {
    for (int j = y; j < y + h; j++) {
        if (j < 0 || j >= g_H) continue;
        for (int i = x; i < x + w; i++)
            if (i >= 0 && i < g_W) g_buf[(size_t)j * g_W + i] = c;
    }
}

static int text(int x, int y, const char *s, uint32_t c) {
    int cx = x;
    while (*s) {
        fnt_glyph_t *gl = fnt_get_glyph(g_font, (uint32_t)(unsigned char)*s);
        if (gl) {
            for (int dy = 0; dy < gl->bitmap_height; dy++)
                for (int dx = 0; dx < gl->bitmap_width; dx++)
                    if (fnt_get_pixel(gl, dx, dy) && cx + dx >= 0 && cx + dx < g_W && y + dy >= 0 && y + dy < g_H)
                        g_buf[(size_t)(y + dy) * g_W + (cx + dx)] = c;
            cx += gl->width;
        }
        s++;
    }
    return cx;
}

/* text at character cell (col,row) */
static int ct(int col, int row, const char *s, uint32_t c) {
    return text(8 + col * g_cw, row * g_lh + 4, s, c);
}

static int led(int x, int y, const char *name, int on) {
    rect(x, y + 3, g_lh - 6, g_lh - 6, on ? C_GOOD : 0xFF3A3F47u);
    return text(x + g_lh - 2, y, name, on ? C_TEXT : C_DIM);
}

/* Draw + register a clickable button. Returns the x just past it. */
static int button(int x, int y, const char *label, int id, int on, uint32_t on_col) {
    int h = g_lh + 6;
    int w = (int)strlen(label) * g_cw + 16;
    int hover = g_mx >= x && g_mx < x + w && g_my >= y && g_my < y + h;
    uint32_t bg = on ? on_col : (hover ? C_BTN_H : C_BTN);
    rect(x, y, w, h, C_BORDER);
    rect(x + 1, y + 1, w - 2, h - 2, bg);
    text(x + 8, y + 4, label, (on || hover) ? 0xFFFFFFFFu : C_TEXT);
    if (g_nb < MAX_BTNS) { g_btns[g_nb].x = x; g_btns[g_nb].y = y; g_btns[g_nb].w = w; g_btns[g_nb].h = h; g_btns[g_nb].id = id; g_nb++; }
    return x + w + 6;
}

static int hit_test(int mx, int my) {
    for (int i = 0; i < g_nb; i++)
        if (mx >= g_btns[i].x && mx < g_btns[i].x + g_btns[i].w &&
            my >= g_btns[i].y && my < g_btns[i].y + g_btns[i].h)
            return g_btns[i].id;
    return 0;
}

/* ---------- serial ---------- */

static int com_cmd(com_ioc_t *io, uint32_t cmd) {
    if (g_com < 0) return -1;
    io->cmd = cmd;
    io->result = 0;
    ssize_t r = invoke(g_com, io, sizeof *io, io, sizeof *io);
    return r < 0 ? (int)r : io->result;
}

static int com_read_all(com_ioc_t *cfg, com_ioc_t *st, com_ioc_t *mdm, com_ioc_t *info) {
    return (g_com >= 0) &&
           com_cmd(info, COM_IOC_GETINFO) >= 0 &&
           com_cmd(cfg, COM_IOC_GETCONFIG) >= 0 &&
           com_cmd(st, COM_IOC_GETSTATUS) >= 0 &&
           com_cmd(mdm, COM_IOC_GETMODEM) >= 0;
}

static void com_open_port(int n) {
    char path[32];
    if (g_com >= 0) { close(g_com); g_com = -1; }
    g_port = n;
    g_log_n = 0;
    g_rx_total = 0;
    snprintf(path, sizeof path, "$/dev/serial/com%d", n);
    g_com = open(path, O_RDWR | O_NONBLOCK, 0);
    if (g_com < 0) snprintf(g_msg, sizeof g_msg, "open %s failed", path);
    else g_msg[0] = 0;
}

static void poll_rx(void) {
    if (g_com < 0) return;
    unsigned char b[64];
    ssize_t n;
    while ((n = read(g_com, b, sizeof b)) > 0) {
        g_rx_total += (uint32_t)n;
        for (ssize_t i = 0; i < n; i++) {
            if (g_log_n >= LOG_CAP) {
                memmove(g_log, g_log + LOG_CAP / 2, LOG_CAP / 2);
                g_log_n = LOG_CAP / 2;
            }
            g_log[g_log_n++] = b[i];
        }
    }
}

static void apply(com_ioc_t *cfg) {
    int r = com_cmd(cfg, COM_IOC_SETCONFIG);
    if (r < 0) snprintf(g_msg, sizeof g_msg, "SETCONFIG failed (%d)", r);
    else snprintf(g_msg, sizeof g_msg, "applied %u baud %u/%u",
                  (unsigned)cfg->baud, (unsigned)cfg->data_bits, (unsigned)cfg->stop_bits);
}

/* One entry point for both mouse clicks and key shortcuts. */
static void act(int id, com_ioc_t *cfg, com_ioc_t *st, com_ioc_t *mdm, com_ioc_t *info, int *ok) {
    switch (id) {
    case A_PORT1: case A_PORT2: case A_PORT3: case A_PORT4:
        com_open_port(id - A_PORT1 + 1); g_sending = 0; break;
    case A_HEX:   g_hex = !g_hex; break;
    case A_CLEAR: g_log_n = 0; g_rx_total = 0; break;
    case A_SEND:
        if (g_com >= 0) { g_sending = 1; g_input_n = 0; g_input[0] = 0; }
        break;
    case A_SEND_CANCEL: g_sending = 0; g_msg[0] = 0; break;
    case A_SEND_OK: {
        if (g_com >= 0) {
            g_input[g_input_n++] = '\r';
            g_input[g_input_n++] = '\n';
            ssize_t w = write(g_com, g_input, g_input_n);
            snprintf(g_msg, sizeof g_msg, "sent %d bytes", (int)w);
        }
        g_sending = 0;
        break;
    }
    case A_FLUSH: {
        com_ioc_t io = {0};
        io.value = COM_FLUSH_RX | COM_FLUSH_TX;
        com_cmd(&io, COM_IOC_FLUSH);
        snprintf(g_msg, sizeof g_msg, "FIFOs flushed");
        break;
    }
    default:
        if (!*ok) break;
        if (id == A_BAUD) {
            int i = 0;
            for (; i < NBAUDS; i++) if (BAUDS[i] >= cfg->baud) break;
            if (i < NBAUDS && BAUDS[i] == cfg->baud) i++;
            cfg->baud = BAUDS[i % NBAUDS];
            apply(cfg);
        } else if (id == A_DATA) {
            cfg->data_bits = cfg->data_bits >= 8 ? 5 : cfg->data_bits + 1;
            apply(cfg);
        } else if (id == A_STOP) {
            cfg->stop_bits = cfg->stop_bits == 1 ? 2 : 1;
            apply(cfg);
        } else if (id == A_PAR) {
            cfg->parity = (cfg->parity + 1) % 5;
            apply(cfg);
        } else if (id == A_DTR) {
            mdm->value ^= COM_MCR_DTR;
            com_cmd(mdm, COM_IOC_SETMODEM);
        } else if (id == A_RTS) {
            mdm->value ^= COM_MCR_RTS;
            com_cmd(mdm, COM_IOC_SETMODEM);
        }
        break;
    }
    *ok = com_read_all(cfg, st, mdm, info); /* show the new state this frame */
}

/* ---------- render ---------- */

static void render(const com_ioc_t *cfg, const com_ioc_t *st, const com_ioc_t *mdm,
                   const com_ioc_t *info, int ok) {
    char b[128];
    int cols = (g_W - 16) / g_cw;
    int btn_h = g_lh + 6;
    int panel_h = g_lh + 4 + 2 * (btn_h + 4) + 2;
    int panel_y = g_H - panel_h;

    g_nb = 0;
    rect(0, 0, g_W, g_H, C_BG);

    /* port tabs (clickable) */
    rect(0, 0, g_W, btn_h + 6, C_PANEL);
    int x = 6;
    for (int i = 1; i <= 4; i++) {
        snprintf(b, sizeof b, "COM%d", i);
        x = button(x, 3, b, A_PORT1 + i - 1, i == g_port, C_SEL);
    }
    if (ok && info->value) {
        snprintf(b, sizeof b, "I/O 0x%x  present", (unsigned)info->port);
        text(x + 10, 7, b, C_GOOD);
    } else {
        text(x + 10, 7, "not present", C_BAD);
    }

    int y = btn_h + 14;
    if (!ok) {
        text(8, y, "Cannot talk to this port.", C_BAD);
        y += g_lh + 4;
    } else {
        unsigned par = cfg->parity > 4 ? 0 : cfg->parity;
        snprintf(b, sizeof b, "Config   %u baud   %u%c%u   parity %s",
                 (unsigned)cfg->baud, (unsigned)cfg->data_bits, "NOEMS"[par],
                 (unsigned)cfg->stop_bits, PAR_NAME[par]);
        text(8, y, b, C_TEXT);
        y += g_lh + 2;

        int xx = text(8, y, "Inputs   ", C_DIM);
        xx = led(xx, y, "CTS", st->msr & COM_MSR_CTS) + 12;
        xx = led(xx, y, "DSR", st->msr & COM_MSR_DSR) + 12;
        xx = led(xx, y, "RI", st->msr & COM_MSR_RI) + 12;
        led(xx, y, "DCD", st->msr & COM_MSR_DCD);
        y += g_lh + 2;

        snprintf(b, sizeof b, "Status   LSR=0x%02x  RX:%s  TX:%s  ERR:%s   rx total %u",
                 (unsigned)st->lsr,
                 (st->value & COM_ST_RX_READY) ? "data" : "-",
                 (st->value & COM_ST_TX_READY) ? "ready" : "busy",
                 (st->value & COM_ST_ERROR) ? "YES" : "no",
                 (unsigned)g_rx_total);
        text(8, y, b, (st->value & COM_ST_ERROR) ? C_BAD : C_TEXT);
        y += g_lh + 6;
    }

    snprintf(b, sizeof b, "Receive (%s)", g_hex ? "hex" : "ascii");
    text(8, y, b, C_WARN);
    y += g_lh;
    rect(8, y, g_W - 16, 1, C_DIM);
    y += 4;

    int log_rows = (panel_y - y - 4) / g_lh;
    if (log_rows < 1) log_rows = 1;

    if (g_hex) {
        int per = (cols - 8) / 4;
        per = per > 16 ? 16 : per;
        if (per < 4) per = 4;
        int total_rows = (g_log_n + per - 1) / per;
        int first = total_rows > log_rows ? total_rows - log_rows : 0;
        for (int r = first; r < total_rows; r++) {
            int base = r * per;
            snprintf(b, sizeof b, "%04x", base & 0xFFFF);
            int ly = y + (r - first) * g_lh;
            int xx = text(8, ly, b, C_DIM) + g_cw;
            for (int j = 0; j < per && base + j < g_log_n; j++) {
                snprintf(b, sizeof b, "%02x ", g_log[base + j]);
                xx = text(xx, ly, b, C_TEXT);
            }
            xx = 8 + (5 + per * 3 + 1) * g_cw;
            for (int j = 0; j < per && base + j < g_log_n; j++) {
                unsigned char c = g_log[base + j];
                char s[2] = { (c >= 32 && c < 127) ? (char)c : '.', 0 };
                xx = text(xx, ly, s, C_GOOD);
            }
        }
    } else {
        static char lines[64][160];
        int nl = 0, col = 0;
        int maxc = cols < 159 ? cols : 159;
        lines[0][0] = 0;
        for (int i = 0; i < g_log_n; i++) {
            unsigned char c = g_log[i];
            if (c == '\r') continue;
            if (c == '\n' || col >= maxc) {
                lines[nl][col] = 0;
                if (++nl >= 64) { memmove(lines[0], lines[1], 63 * 160); nl = 63; }
                col = 0;
                lines[nl][0] = 0;
                if (c == '\n') continue;
            }
            lines[nl][col++] = (c >= 32 && c < 127) ? (char)c : '.';
        }
        lines[nl][col] = 0;
        int first = nl + 1 > log_rows ? nl + 1 - log_rows : 0;
        for (int r = first; r <= nl; r++)
            text(8, y + (r - first) * g_lh, lines[r], C_GOOD);
    }

    /* ---- bottom button panel ---- */
    rect(0, panel_y, g_W, panel_h, C_PANEL);
    rect(0, panel_y, g_W, 1, C_BORDER);
    text(8, panel_y + 3, g_msg, C_WARN);

    int r1 = panel_y + g_lh + 4;
    int r2 = r1 + btn_h + 4;

    if (g_sending) {
        snprintf(b, sizeof b, "send> %s_", g_input);
        text(8, r1 + 4, b, 0xFFFFFFFFu);
        int bx = button(8, r2, "Send", A_SEND_OK, 0, 0);
        button(bx, r2, "Cancel", A_SEND_CANCEL, 0, 0);
        return;
    }

    int bx = 8;
    if (ok) {
        snprintf(b, sizeof b, "Baud %u", (unsigned)cfg->baud);
        bx = button(bx, r1, b, A_BAUD, 0, 0);
        snprintf(b, sizeof b, "Data %u", (unsigned)cfg->data_bits);
        bx = button(bx, r1, b, A_DATA, 0, 0);
        snprintf(b, sizeof b, "Stop %u", (unsigned)cfg->stop_bits);
        bx = button(bx, r1, b, A_STOP, 0, 0);
        snprintf(b, sizeof b, "Parity %s", PAR_NAME[cfg->parity > 4 ? 0 : cfg->parity]);
        bx = button(bx, r1, b, A_PAR, 0, 0);
        bx = button(bx, r1, "DTR", A_DTR, (mdm->value & COM_MCR_DTR) != 0, C_BTN_ON);
        bx = button(bx, r1, "RTS", A_RTS, (mdm->value & COM_MCR_RTS) != 0, C_BTN_ON);
    }
    bx = 8;
    bx = button(bx, r2, "Flush", A_FLUSH, 0, 0);
    bx = button(bx, r2, g_hex ? "View: Hex" : "View: ASCII", A_HEX, 0, 0);
    bx = button(bx, r2, "Send...", A_SEND, 0, 0);
    bx = button(bx, r2, "Clear", A_CLEAR, 0, 0);
}

/* ---------- main ---------- */

int md_main(long argc, char **argv) {
    int start = 1;
    if (argc > 1 && argv[1][0] >= '1' && argv[1][0] <= '4') start = argv[1][0] - '0';

    wm_shm_t *mb = wm_ipc_connect(3000);
    if (!mb) { printf("comview: mdw never came up (waited 3s)\n"); return 1; }

    wm_request_t req; memset(&req, 0, sizeof(req));
    req.cmd = WM_CMD_CREATE;
    req.w = INIT_W; req.h = INIT_H;
    req.pid = (uint32_t)getpid();
    { const char *t = "COM Viewer"; int i = 0; while (t[i] && i < 63) { req.title[i] = t[i]; i++; } req.title[i] = 0; }

    wm_response_t resp;
    if (wm_ipc_call(mb, &req, &resp, 3000) != 0 || !resp.success) {
        printf("comview: create failed: %s\n", resp.message);
        return 1;
    }

    int shmfd = shm_open(resp.shm_name, O_RDWR, 0, 0);
    if (shmfd < 0) { puts("comview: shm_open failed\n"); return 1; }
    g_buf = (uint32_t *)mmap(NULL, (size_t)resp.shm_size, PROT_R | PROT_W, MAP_SHARED, shmfd);
    if (g_buf == MAP_FAILED) { puts("comview: mmap failed\n"); return 1; }

    wm_key_ring_t *keys = NULL;
    int keyfd = shm_open(resp.key_shm_name, O_RDWR, 0, 0);
    if (keyfd >= 0) {
        void *p = mmap(NULL, (size_t)resp.key_shm_size, PROT_R | PROT_W, MAP_SHARED, keyfd);
        if (p != MAP_FAILED) keys = (wm_key_ring_t *)p;
    }

    wm_mouse_ring_t *mice = NULL;
    int mousefd = shm_open(resp.mouse_shm_name, O_RDWR, 0, 0);
    if (mousefd >= 0) {
        void *p = mmap(NULL, (size_t)resp.mouse_shm_size, PROT_R | PROT_W, MAP_SHARED, mousefd);
        if (p != MAP_FAILED) mice = (wm_mouse_ring_t *)p;
    }

    g_font = try_load_font(FONT_PRIMARY);
    if (!g_font) g_font = try_load_font(FONT_FALLBACK);
    if (!g_font) { printf("comview: failed to get a font\n"); return 1; }
    {
        fnt_glyph_t *m = fnt_get_glyph(g_font, 'M');
        if (m && m->width > 0) g_cw = m->width;
        if (g_font->header.glyph_height > 0) g_lh = g_font->header.glyph_height + 2;
    }

    g_W = INIT_W; g_H = INIT_H;
    wm_client_surface_t surf;
    wm_client_surface_init(&surf, g_buf, resp.shm_name, resp.shm_size, g_W, g_H);

    com_open_port(start);

    uint64_t next_resize_poll = time_ms();
    uint64_t next_refresh = 0;
    uint64_t next_tick = time_ms();
    int quit = 0;

    while (!quit) {
        int dirty = 0;

        /* mdw owns the titlebar: resize/close only show up by polling */
        if (time_ms() >= next_resize_poll) {
            int rc = wm_client_surface_poll(mb, resp.win_id, &surf);
            if (rc < 0) { quit = 1; break; }
            if (rc > 0) { g_buf = surf.buf; g_W = surf.w; g_H = surf.h; dirty = 1; }
            next_resize_poll = time_ms() + 200;
        }
        if (surf.minimized) { yield(); continue; }

        com_ioc_t cfg = {0}, st = {0}, mdm = {0}, info = {0};
        int ok = com_read_all(&cfg, &st, &mdm, &info);

        uint32_t before = g_rx_total;
        poll_rx();
        if (g_rx_total != before) dirty = 1;

        /* ---- mouse ---- */
        if (mice) {
            wm_mouse_event_t m;
            while (wm_mouse_ring_pop(mice, &m)) {
                if (m.type == WM_MOUSE_LEAVE) { g_mx = g_my = -1; dirty = 1; continue; }
                if (m.x != g_mx || m.y != g_my) { g_mx = m.x; g_my = m.y; dirty = 1; }
                if (m.type == WM_MOUSE_DOWN && (m.changed & WM_MBTN_LEFT)) {
                    int id = hit_test(m.x, m.y);
                    if (id) { act(id, &cfg, &st, &mdm, &info, &ok); dirty = 1; }
                }
            }
        }

        /* ---- keyboard (shortcuts + send-line editing) ---- */
        if (keys) {
            KeyboardEventData k;
            while (wm_key_ring_pop(keys, &k)) {
                char a = k.ascii;
                if (!a) continue;
                dirty = 1;

                if (g_sending) {
                    if (a == '\n' || a == '\r') act(A_SEND_OK, &cfg, &st, &mdm, &info, &ok);
                    else if (a == 27) act(A_SEND_CANCEL, &cfg, &st, &mdm, &info, &ok);
                    else if ((a == 8 || a == 127) && g_input_n > 0) g_input[--g_input_n] = 0;
                    else if (a >= 32 && a < 127 && g_input_n < 60) { g_input[g_input_n++] = a; g_input[g_input_n] = 0; }
                    continue;
                }

                int id = 0;
                if (a >= '1' && a <= '4') id = A_PORT1 + (a - '1');
                else switch (a | 0x20) {
                    case 'b': id = A_BAUD; break;   case 'd': id = A_DATA; break;
                    case 's': id = A_STOP; break;   case 'p': id = A_PAR; break;
                    case 't': id = A_DTR; break;    case 'r': id = A_RTS; break;
                    case 'f': id = A_FLUSH; break;  case 'x': id = A_HEX; break;
                    case 'w': id = A_SEND; break;   case 'c': id = A_CLEAR; break;
                }
                if (id) act(id, &cfg, &st, &mdm, &info, &ok);
            }
        }

        /* line status can change with no event: repaint ~4x/sec */
        if (time_ms() >= next_refresh) { dirty = 1; next_refresh = time_ms() + 250; }

        if (dirty) {
            render(&cfg, &st, &mdm, &info, ok);
            wm_damage(mb, resp.win_id, 0, 0, g_W, g_H);
        }

        next_tick += 16;
        while (time_ms() < next_tick) yield();
        if (time_ms() > next_tick + 200) next_tick = time_ms();
    }

    wm_request_t close_req; memset(&close_req, 0, sizeof(close_req));
    close_req.cmd = WM_CMD_CLOSE;
    close_req.win_id = resp.win_id;
    wm_response_t cresp;
    wm_ipc_call(mb, &close_req, &cresp, 3000);

    if (g_com >= 0) close(g_com);
    if (surf.buf) munmap(surf.buf, (size_t)surf.shm_size);
    fnt_free_font(g_font);
    return 0;
}