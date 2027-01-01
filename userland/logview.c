/*
 * logview - tiny TTY pager, mainly for the kernel log in $/dev/serial1.
 *
 *   logview          view the kernel log, USB lines only
 *   logview <file>   view any text file
 *
 * Up/Down or k/j: line   Space/b or PgDn/PgUp: page   g/G: top/bottom
 * u: toggle USB-only     q: quit
 */
#include "libc/libc.h"
#include "libc/tty.h"

#define LOG_PATH  "$/dev/serial1"
#define MAX_BYTES (512 * 1024)
#define MAX_ROWS  16384

static char g_data[MAX_BYTES + 1];
static size_t g_len;

/* One screen row: a slice of g_data (long lines are wrapped). */
static struct { uint32_t off; uint16_t len; } g_rows[MAX_ROWS];
static int g_count;

static int line_has(const char *s, size_t n, const char *word) {
    size_t w = strlen(word);
    for (size_t i = 0; i + w <= n; i++)
        if (memcmp(s + i, word, w) == 0) return 1;
    return 0;
}

static void build_rows(int usb_only, int width) {
    size_t start = 0;
    g_count = 0;
    while (start < g_len && g_count < MAX_ROWS) {
        size_t end = start;
        while (end < g_len && g_data[end] != '\n') end++;
        const char *s = g_data + start;
        size_t n = end - start;
        if (!usb_only || line_has(s, n, "[XHCI]") ||
            line_has(s, n, "[USBMASTER]") || line_has(s, n, "[HID]")) {
            size_t done = 0;
            do {
                size_t part = n - done;
                if (part > (size_t)width) part = (size_t)width;
                g_rows[g_count].off = (uint32_t)(start + done);
                g_rows[g_count].len = (uint16_t)part;
                g_count++;
                done += part;
            } while (done < n && g_count < MAX_ROWS);
        }
        start = end + 1;
    }
}

static void draw(int top, int height, int usb_only) {
    printf("\033[2J\033[H");
    for (int i = top; i < top + height && i < g_count; i++) {
        const char *s = g_data + g_rows[i].off;
        for (int j = 0; j < g_rows[i].len; j++) {
            /* Never pass control bytes (e.g. colour codes) to the terminal. */
            unsigned char c = (unsigned char)s[j];
            putchar(c >= 32 && c < 127 ? c : ' ');
        }
        putchar('\n');
    }
    printf("-- %d/%d %s | arrows, space, b, g, G, u=filter, q=quit --",
           g_count ? top + 1 : 0, g_count, usb_only ? "USB" : "ALL");
    fflush(stdout);
}

static int read_byte(void) {
    unsigned char c;
    return read(STDIN_FILENO, &c, 1) == 1 ? c : -1;
}

/* Returns a key letter; arrow and page keys are mapped to k, j, b, space. */
static int read_key(void) {
    int c = read_byte();
    if (c != 27) return c;
    if (read_byte() != '[') return 0;
    c = read_byte();
    if (c == 'A') return 'k';
    if (c == 'B') return 'j';
    if (c == '5' || c == '6') {
        read_byte(); /* trailing '~' */
        return c == '5' ? 'b' : ' ';
    }
    return 0;
}

int md_main(long argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : LOG_PATH;
    int usb_only = argc <= 1;

    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        printf("logview: cannot open %s\n", path);
        return 1;
    }
    while (g_len < MAX_BYTES) {
        ssize_t n = read(fd, g_data + g_len, MAX_BYTES - g_len);
        if (n <= 0) break;
        g_len += (size_t)n;
    }
    close(fd);

    int width = 80, height = 24;
    winsize_t ws;
    if (tty_getwinsize(STDOUT_FILENO, &ws) == 0 && ws.ws_col && ws.ws_row > 2) {
        width = ws.ws_col;
        height = ws.ws_row;
    }
    width -= 1;  /* avoid the terminal's own wrap */
    height -= 1; /* status line */

    termios_t saved, raw;
    if (tty_getattr(STDIN_FILENO, &saved) != 0) {
        printf("logview: not a terminal\n");
        return 1;
    }
    raw = saved;
    raw.c_lflag &= ~(uint32_t)(TTY_ICANON | TTY_ECHO | TTY_ECHONL |
                               TTY_ISIG | TTY_IEXTEN);
    raw.c_cc[TTY_VMIN] = 1;
    raw.c_cc[TTY_VTIME] = 0;
    tty_setattr(STDIN_FILENO, &raw, 0);

    build_rows(usb_only, width);
    int top = 0;
    for (;;) {
        int max_top = g_count > height ? g_count - height : 0;
        if (top > max_top) top = max_top;
        if (top < 0) top = 0;
        draw(top, height, usb_only);

        int key = read_key();
        if (key == 'q' || key < 0) break;
        if (key == 'j') top++;
        else if (key == 'k') top--;
        else if (key == ' ') top += height;
        else if (key == 'b') top -= height;
        else if (key == 'g') top = 0;
        else if (key == 'G') top = max_top;
        else if (key == 'u') {
            usb_only = !usb_only;
            build_rows(usb_only, width);
            top = 0;
        }
    }

    tty_setattr(STDIN_FILENO, &saved, 0);
    printf("\n");
    return 0;
}
