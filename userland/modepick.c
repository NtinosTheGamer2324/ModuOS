#include "libc/libc.h"
#include "libc/string.h"
#include "libc/tty.h"

#include "mvc3.h"

#define MVI0_PATH "$/dev/mvc/mvi0"

static void mvc3_hdr_init(mvc3_hdr_t *h, mvc3_cmd_t cmd, uint32_t size_bytes) {
    h->magic       = MVC3_MAGIC;
    h->abi_version = MVC3_ABI_VERSION;
    h->cmd         = (uint32_t)cmd;
    h->size_bytes  = size_bytes;
}

static int mvc3_get_info(int fd, mvc3_get_info_resp_t *out) {
    mvc3_get_info_req_t req;
    memset(&req, 0, sizeof(req));
    mvc3_hdr_init(&req.hdr, MVC3_CMD_GET_INFO, sizeof(req));

    if (write(fd, &req, sizeof(req)) != (ssize_t)sizeof(req)) return -1;

    memset(out, 0, sizeof(*out));
    if (read(fd, out, sizeof(*out)) != (ssize_t)sizeof(*out)) return -2;
    if (out->hdr.magic != MVC3_MAGIC || out->hdr.cmd != MVC3_CMD_GET_INFO)
        return -3;
    return 0;
}

static int mvc3_get_modes(int fd, mvc3_mode_t *out, uint32_t max_modes,
                          uint32_t *out_count) {
    if (!out || max_modes == 0) return -1;
    if (out_count) *out_count = 0;

    uint32_t start = 0;
    uint32_t got = 0;
    uint32_t total = 0;

    for (;;) {
        mvc3_get_available_resolutions_req_t req;
        memset(&req, 0, sizeof(req));
        mvc3_hdr_init(&req.hdr, MVC3_CMD_GET_AVAILABLE_RESOLUTIONS, sizeof(req));
        req.start_index = start;
        req.max_modes = max_modes - got;
        if (req.max_modes > MVC3_MODES_PER_RESP)
            req.max_modes = MVC3_MODES_PER_RESP;

        if (write(fd, &req, sizeof(req)) != (ssize_t)sizeof(req)) return -2;

        mvc3_get_available_resolutions_resp_t resp;
        memset(&resp, 0, sizeof(resp));
        if (read(fd, &resp, sizeof(resp)) != (ssize_t)sizeof(resp)) return -3;
        if (resp.hdr.magic != MVC3_MAGIC ||
            resp.hdr.cmd != MVC3_CMD_GET_AVAILABLE_RESOLUTIONS)
            return -4;
        if (resp.status != 0)
            return resp.status < 0 ? resp.status : -5;
        if (resp.start_index != start) return -6;

        total = resp.total_count;
        if (resp.count == 0) break;
        if (resp.count > MVC3_MODES_PER_RESP || resp.count > max_modes - got)
            return -7;
        if (start + resp.count > total) return -7;

        for (uint32_t i = 0; i < resp.count; i++)
            out[got + i] = resp.modes[i];

        got += resp.count;
        start += resp.count;
        if (start >= total || got >= max_modes) break;
    }

    if (out_count) *out_count = got;
    return 0;
}

static int mvc3_tty_cmd(int fd, mvc3_cmd_t cmd, int32_t vt) {
    mvc3_set_target_tty_req_t req;
    memset(&req, 0, sizeof(req));
    mvc3_hdr_init(&req.hdr, cmd, sizeof(req));
    req.vt = vt;

    if (write(fd, &req, sizeof(req)) != (ssize_t)sizeof(req)) return -1;

    mvc3_set_target_tty_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    if (read(fd, &resp, sizeof(resp)) != (ssize_t)sizeof(resp)) return -2;
    if (resp.hdr.magic != MVC3_MAGIC || resp.hdr.cmd != (uint32_t)cmd)
        return -3;
    return resp.status;
}

static int mvc3_set_resolution_raw(int fd, uint32_t width, uint32_t height,
                                   uint32_t bpp) {
    mvc3_set_resolution_req_t req;
    memset(&req, 0, sizeof(req));
    mvc3_hdr_init(&req.hdr, MVC3_CMD_SET_RESOLUTION, sizeof(req));
    req.width  = width;
    req.height = height;
    req.bpp    = bpp;

    if (write(fd, &req, sizeof(req)) != (ssize_t)sizeof(req)) return -1;

    mvc3_set_resolution_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    if (read(fd, &resp, sizeof(resp)) != (ssize_t)sizeof(resp)) return -2;
    if (resp.hdr.magic != MVC3_MAGIC ||
        resp.hdr.cmd != MVC3_CMD_SET_RESOLUTION)
        return -3;
    return resp.status;
}

/* Bind the current VT as MVC3's target for the mode switch (the TTY stops
 * drawing while the display is reprogrammed), then release it right away so
 * the VT returns to text mode and repaints at the new geometry. That keeps
 * the confirmation prompt below readable. */
static int mvc3_set_resolution(int fd, uint32_t width, uint32_t height,
                               uint32_t bpp) {
    int rc = mvc3_tty_cmd(fd, MVC3_CMD_SET_TARGET_TTY, 0);
    if (rc != 0) return rc;
    int mrc = mvc3_set_resolution_raw(fd, width, height, bpp);
    (void)mvc3_tty_cmd(fd, MVC3_CMD_RELEASE_TARGET_TTY, 0);
    return mrc;
}

static void print_modes(const mvc3_mode_t *modes, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        printf("%u) %ux%u %ubpp\n",
               (unsigned)i,
               (unsigned)modes[i].width,
               (unsigned)modes[i].height,
               (unsigned)modes[i].bpp);
    }
}

/* Wait up to timeout_ms for the user to type "ok" + Enter on stdin.
 * Reads STDIN like the shell does: the TTY layer owns the keyboard, so the
 * tty is switched to raw, non-blocking-poll mode (VMIN=0/VTIME=0) for the
 * wait and restored afterwards. ESC cancels at once.
 * Returns 1 = keep, 0 = revert on timeout, -1 = revert on ESC. */
static int wait_for_ok(uint64_t timeout_ms) {
    termios_t saved, raw;
    if (tty_getattr(STDIN_FILENO, &saved) != 0) {
        /* No usable tty: blocking line read, no auto-revert possible. */
        puts_raw("(warning) stdin is not a tty; cannot auto-revert safely\n");
        char *line = input();
        return (line && strcmp(line, "ok") == 0) ? 1 : 0;
    }

    raw = saved;
    raw.c_lflag &= ~(uint32_t)(TTY_ICANON | TTY_ECHO | TTY_ECHONL | TTY_ISIG | TTY_IEXTEN);
    raw.c_iflag &= ~(uint32_t)(TTY_ICRNL | TTY_INLCR | TTY_IGNCR | TTY_IXON);
    raw.c_cc[TTY_VMIN]  = 0;
    raw.c_cc[TTY_VTIME] = 0;
    if (tty_setattr(STDIN_FILENO, &raw, 1) != 0) {   /* flush stale input */
        puts_raw("(warning) could not set tty raw mode; cannot auto-revert safely\n");
        char *line = input();
        return (line && strcmp(line, "ok") == 0) ? 1 : 0;
    }

    char buf[16];
    size_t used = 0;
    int result = 0;
    const uint64_t deadline_ms = time_ms() + timeout_ms;

    while (time_ms() < deadline_ms) {
        unsigned char ch;
        ssize_t r = read(STDIN_FILENO, &ch, 1);
        if (r == 1) {
            if (ch == 0x1B) { result = -1; break; }
            if (ch == '\n' || ch == '\r') {
                buf[used] = 0;
                puts_raw("\n");
                if (strcmp(buf, "ok") == 0) { result = 1; break; }
                used = 0;
                buf[0] = 0;
            } else if (ch == '\b' || ch == 127) {
                if (used > 0) { used--; buf[used] = 0; puts_raw("\b \b"); }
            } else if (ch >= 32 && ch < 127 && used + 1 < sizeof(buf)) {
                buf[used++] = (char)ch;
                buf[used] = 0;
                char echo[2] = { (char)ch, 0 };
                puts_raw(echo);
            }
            continue;           /* more bytes may already be queued */
        }
        yield();
    }

    tty_setattr(STDIN_FILENO, &saved, 0);
    return result;
}

int md_main(long argc, char **argv) {
    (void)argc;
    (void)argv;

    int fd = open(MVI0_PATH, O_RDWR, 0);
    if (fd < 0) {
        puts_raw("modepick: failed to open $/dev/mvc/mvi0\n");
        return 1;
    }

    mvc3_get_info_resp_t orig;
    memset(&orig, 0, sizeof(orig));
    if (mvc3_get_info(fd, &orig) != 0) {
        puts_raw("modepick: failed to query display info\n");
        close(fd);
        return 1;
    }

    mvc3_mode_t modes[MVC3_MAX_MODES];
    uint32_t mode_count = 0;
    if (mvc3_get_modes(fd, modes, MVC3_MAX_MODES, &mode_count) != 0 ||
        mode_count == 0) {
        puts_raw("modepick: no mode list available\n");
        close(fd);
        return 2;
    }

    puts_raw("Available modes:\n");
    print_modes(modes, mode_count);

    printf("\nCurrent: %ux%u %ubpp\n",
           (unsigned)orig.width,
           (unsigned)orig.height,
           (unsigned)orig.bpp);

    puts_raw("\nType the mode number to test (or 'q' to quit): ");

    char *s = input();
    if (!s || s[0] == 0) {
        close(fd);
        return 0;
    }
    if (s[0] == 'q') {
        close(fd);
        return 0;
    }

    int sel = atoi(s);
    if (sel < 0 || (uint32_t)sel >= mode_count) {
        puts_raw("Invalid selection\n");
        close(fd);
        return 3;
    }

    mvc3_mode_t chosen = modes[(uint32_t)sel];

    printf("Switching to %ux%u %ubpp...\n",
           (unsigned)chosen.width,
           (unsigned)chosen.height,
           (unsigned)chosen.bpp);

    int rc = mvc3_set_resolution(fd, chosen.width, chosen.height, chosen.bpp);
    if (rc != 0) {
        printf("modepick: set_resolution failed (%d)\n", rc);
        close(fd);
        return 4;
    }

    puts_raw("\nIf you can see this, type 'ok' within 5 seconds to keep this mode.\n");
    puts_raw("Otherwise it will revert automatically.\n\n");

    int wait_rc = wait_for_ok(5000ULL);
    int keep = (wait_rc == 1);
    int revert_now = (wait_rc < 0);

    if (!keep) {
        if (revert_now) {
            puts_raw("Reverting (ESC pressed)...\n");
        } else {
            puts_raw("Reverting...\n");
        }
        (void)mvc3_set_resolution(fd, orig.width, orig.height, orig.bpp);
    } else {
        puts_raw("Keeping new mode.\n");
    }

    close(fd);
    return 0;
}
