#include "libc/libc.h"
#include <stdbool.h>
#include <stdint.h>
#include "libc/string.h"
#include "libc/tty.h"
#include "userctl_ipc.h"
#include "reg.h"

#ifndef WNOHANG
#define WNOHANG 1
#endif

#define ANSI_RED     "\033[31m\b"
#define ANSI_PURPLE  "\033[35m\b"
#define ANSI_GREEN   "\033[32m\b"
#define ANSI_CYAN    "\033[36m\b"
#define ANSI_ORANGE  "\033[38;5;214m\b"
#undef ANSI_RESET
#define ANSI_RESET   "\033[0m\b"

#define ZS_VERSION   "0.5.1"

/* ---- limits ------------------------------------------------------------ */
#define SH_LINE      256     /* matches input()'s 256-byte buffer            */
#define SH_TOKBUF    1024    /* expanded text of one command line            */
#define SH_TOKS      64
#define SH_ARGS      32
#define SH_PATHLIST  256
#define SH_PATHMAX   256
#define SH_JOBS      16
#define SH_ALIASES   8
#define SH_ALIAS_LEN 96
#define SH_RC_FILE   "/ModuOS/System64/zenith.rc"

/* ---- shell state ------------------------------------------------------- */
static int  g_running     = 1;
static int  g_exit_code   = 0;
static int  g_last_status = 0;
static int  g_src_depth   = 0;
static char g_prev_cwd[256] = "/";
static char g_path[SH_PATHLIST];          /* ';'-separated command search list */

static int  g_jobs[SH_JOBS];
static int  g_njobs = 0;

static struct { char name[32]; char value[SH_ALIAS_LEN]; } g_alias[SH_ALIASES];

/* ---- small helpers ----------------------------------------------------- */

/* Bounded copy that always terminates (no overflow, unlike strcpy). */
static void sh_copy(char *dst, const char *src, size_t dsz) {
    if (dsz == 0) return;
    size_t i = 0;
    while (src[i] && i + 1 < dsz) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static int is_blank(char c)    { return c == ' ' || c == '\t'; }
static int is_opchar(char c)   { return c == ';' || c == '&' || c == '>' || c == '<'; }
static int is_namechar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static int file_exists(const char *path) {
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

static int has_suffix(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}

/* ---- history ------------------------------------------------------------ */

#define HIST_MAX      100
#define HIST_LOAD_BUF 8192

static char g_hist[HIST_MAX][SH_LINE];
static int  g_hist_n    = 0;     /* entries currently held                   */
static int  g_hist_base = 0;     /* entries dropped from the front so far    */
static char g_hist_file[256];    /* persistent history ("" = memory only)    */
static char g_prompt2[320];      /* second prompt line, for Ctrl-L redraw    */

/* Adds a line to the in-memory history. Returns 1 if it was added (empty
 * lines and immediate repeats are skipped). */
static int hist_push(const char *line) {
    if (!line[0]) return 0;
    if (g_hist_n > 0 && strcmp(g_hist[g_hist_n - 1], line) == 0) return 0;
    if (g_hist_n == HIST_MAX) {
        memmove(g_hist[0], g_hist[1], (size_t)(HIST_MAX - 1) * SH_LINE);
        g_hist_n--;
        g_hist_base++;
    }
    sh_copy(g_hist[g_hist_n++], line, SH_LINE);
    return 1;
}

static void hist_file_append(const char *line) {
    if (!g_hist_file[0] || !line[0]) return;
    int fd = open(g_hist_file, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return;
    write(fd, line, strlen(line));
    write(fd, "\n", 1);
    close(fd);
}

static void hist_file_truncate(void) {
    if (!g_hist_file[0]) return;
    int fd = open(g_hist_file, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) close(fd);
}

/* Loads the last HIST_MAX lines of the history file. If the file has grown
 * past that, it is rewritten down to what was kept. Silent on any failure. */
static void hist_load(void) {
    if (!g_hist_file[0]) return;
    int fd = open(g_hist_file, O_RDONLY, 0);
    if (fd < 0) return;

    static char buf[HIST_LOAD_BUF];
    long size = (long)lseek(fd, 0, SEEK_END);
    int partial = 0;
    if (size < 0) { close(fd); return; }
    if (size >= (long)sizeof(buf) - 1) {
        lseek(fd, size - ((long)sizeof(buf) - 1), SEEK_SET);
        partial = 1;                         /* first line may be cut off */
    } else {
        lseek(fd, 0, SEEK_SET);
    }
    int n = (int)read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';

    char *p = buf;
    if (partial) {
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
    int lines = 0;
    while (*p) {
        char *e = p;
        while (*e && *e != '\n') e++;
        char saved = *e;
        *e = '\0';
        size_t l = strlen(p);
        if (l > 0 && p[l - 1] == '\r') p[l - 1] = '\0';
        if (p[0]) { hist_push(p); lines++; }
        if (!saved) break;
        p = e + 1;
    }

    if (partial || lines > HIST_MAX) {        /* compact the file */
        int wfd = open(g_hist_file, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (wfd >= 0) {
            for (int i = 0; i < g_hist_n; i++) {
                write(wfd, g_hist[i], strlen(g_hist[i]));
                write(wfd, "\n", 1);
            }
            close(wfd);
        }
    }
}

/* Expands a leading "!!" or "!N" (N = number shown by `history`).
 * Returns 0 if nothing to expand, 1 if expanded (and echoed), -1 on error. */
static int hist_expand(char *line, size_t sz) {
    if (line[0] != '!') return 0;
    const char *ev;
    int consumed;

    if (line[1] == '!') {
        if (g_hist_n == 0) {
            printf("%szenith: !!: event not found%s\n", ANSI_RED, ANSI_RESET);
            return -1;
        }
        ev = g_hist[g_hist_n - 1];
        consumed = 2;
    } else if (line[1] >= '0' && line[1] <= '9') {
        int num = 0, i = 1;
        while (line[i] >= '0' && line[i] <= '9' && num < 100000) { num = num * 10 + (line[i] - '0'); i++; }
        int idx = num - g_hist_base - 1;
        if (idx < 0 || idx >= g_hist_n) {
            printf("%szenith: !%d: event not found%s\n", ANSI_RED, num, ANSI_RESET);
            return -1;
        }
        ev = g_hist[idx];
        consumed = i;
    } else {
        return 0;
    }

    char tmp[SH_LINE * 2];
    snprintf(tmp, sizeof(tmp), "%s%s", ev, line + consumed);
    sh_copy(line, tmp, sz);
    printf("%s\n", line);
    return 1;
}

/* ---- line editor (raw tty, ANSI escape sequences) ----------------------- */

static void tw(const char *s, size_t n) { if (n) write(STDOUT_FILENO, s, n); }

static void tmove(int n, char dir) {
    if (n <= 0) return;
    char t[16];
    int l = snprintf(t, sizeof(t), "\033[%d%c", n, dir);
    if (l > 0) tw(t, (size_t)l);
}

static int rd_byte(void) {
    unsigned char c;
    ssize_t r = read(STDIN_FILENO, &c, 1);
    return (r == 1) ? (int)c : -1;
}

/* Reprints the whole line. The terminal cursor is currently at `old_cur`
 * characters into the text; afterwards it sits at `new_cur`. */
static void ed_refresh(const char *buf, int len, int old_cur, int new_cur) {
    tmove(old_cur, 'D');
    tw(buf, (size_t)len);
    tw("\033[K", 3);
    tmove(len - new_cur, 'D');
}

static void ed_set(char *buf, int *len, int *cur, const char *s) {
    int old_cur = *cur;
    sh_copy(buf, s, SH_LINE);
    *len = (int)strlen(buf);
    *cur = *len;
    ed_refresh(buf, *len, old_cur, *cur);
}

/* Reads one line with editing and history. Returns the length, or -1 on
 * Ctrl-D at an empty prompt / tty failure (caller should exit the shell).
 * Without a usable tty it falls back to the plain canonical input(). */
static int read_line_edit(char *out_buf, int max) {
    termios_t saved, raw;
    int have_raw = 0;

    /* Under mdterm the pty is only the controlling tty: nothing is dup'ed onto
     * fd 0, so read()/write() reach it but the termios calls on fd 0 fail.
     * Use $/dev/tty for those calls instead. */
    int tfd = STDIN_FILENO;
    int got = tty_getattr(tfd, &saved);
    if (got != 0) {
        tfd = tty_open_ctty();
        if (tfd >= 0) got = tty_getattr(tfd, &saved);
    }

    if (got == 0) {
        raw = saved;
        raw.c_lflag &= ~(uint32_t)(TTY_ICANON | TTY_ECHO | TTY_ECHONL | TTY_ISIG | TTY_IEXTEN);
        raw.c_iflag &= ~(uint32_t)(TTY_ICRNL | TTY_INLCR | TTY_IGNCR | TTY_IXON);
        raw.c_cc[TTY_VMIN] = 1;
        raw.c_cc[TTY_VTIME] = 0;
        if (tty_setattr(tfd, &raw, 0) == 0) have_raw = 1;
    }

    if (!have_raw) {
        if (tfd > STDERR_FILENO) close(tfd);
        char *s = input();
        sh_copy(out_buf, s ? s : "", (size_t)max);
        return (int)strlen(out_buf);
    }

    char buf[SH_LINE];
    char draft[SH_LINE];
    int len = 0, cur = 0, hi = g_hist_n, result = 0;
    buf[0] = '\0';
    draft[0] = '\0';

    fflush(stdout);

    for (;;) {
        int c = rd_byte();
        if (c < 0) { if (len == 0) result = -1; break; }

        if (c == '\r' || c == '\n') { tw("\n", 1); break; }

        if (c == 3) {                                   /* Ctrl-C */
            tw("^C\n", 3);
            len = 0; cur = 0; buf[0] = '\0';
            break;
        }

        if (c == 4) {                                   /* Ctrl-D */
            if (len == 0) { tw("\n", 1); result = -1; break; }
            c = 0x100;                                  /* act as Delete */
        }

        if (c == 27) {                                  /* escape sequence */
            int c2 = rd_byte();
            int key = 0;                                /* 'A'..'D','H','F' or '~'-style */
            int param = 0;
            if (c2 == '[' || c2 == 'O') {
                int seen_semi = 0, c3;
                for (;;) {
                    c3 = rd_byte();
                    if (c3 < 0) break;
                    if (c3 >= 0x40 && c3 <= 0x7E) break;        /* final byte */
                    if (c3 == ';') seen_semi = 1;
                    else if (c3 >= '0' && c3 <= '9' && !seen_semi) param = param * 10 + (c3 - '0');
                }
                key = c3;
            }
            if (key == '~') {
                if (param == 1 || param == 7) key = 'H';
                else if (param == 4 || param == 8) key = 'F';
                else if (param == 3) key = 'X';         /* Delete */
                else key = 0;
            }
            switch (key) {
            case 'A': c = 0x10; break;                  /* up    */
            case 'B': c = 0x0E; break;                  /* down  */
            case 'C': c = 0x06; break;                  /* right */
            case 'D': c = 0x02; break;                  /* left  */
            case 'H': c = 0x01; break;                  /* home  */
            case 'F': c = 0x05; break;                  /* end   */
            case 'X': c = 0x100; break;                 /* delete */
            default:  continue;
            }
        }

        switch (c) {
        case 0x10:                                      /* history: older */
            if (hi > 0) {
                if (hi == g_hist_n) sh_copy(draft, buf, sizeof(draft));
                hi--;
                ed_set(buf, &len, &cur, g_hist[hi]);
            }
            break;
        case 0x0E:                                      /* history: newer */
            if (hi < g_hist_n) {
                hi++;
                ed_set(buf, &len, &cur, (hi == g_hist_n) ? draft : g_hist[hi]);
            }
            break;
        case 0x02:                                      /* left */
            if (cur > 0) { cur--; tw("\033[D", 3); }
            break;
        case 0x06:                                      /* right */
            if (cur < len) { cur++; tw("\033[C", 3); }
            break;
        case 0x01:                                      /* home / Ctrl-A */
            tmove(cur, 'D'); cur = 0;
            break;
        case 0x05:                                      /* end / Ctrl-E */
            tmove(len - cur, 'C'); cur = len;
            break;
        case 0x7F: case 0x08:                           /* backspace */
            if (cur > 0) {
                if (cur == len) {
                    len--; cur--; buf[len] = '\0';
                    tw("\b \b", 3);
                } else {
                    memmove(buf + cur - 1, buf + cur, (size_t)(len - cur + 1));
                    len--; cur--;
                    ed_refresh(buf, len, cur + 1, cur);
                }
            }
            break;
        case 0x100:                                     /* delete under cursor */
            if (cur < len) {
                memmove(buf + cur, buf + cur + 1, (size_t)(len - cur));
                len--;
                ed_refresh(buf, len, cur, cur);
            }
            break;
        case 0x0B:                                      /* Ctrl-K: kill to end */
            if (cur < len) { len = cur; buf[len] = '\0'; tw("\033[K", 3); }
            break;
        case 0x15:                                      /* Ctrl-U: kill to start */
            if (cur > 0) {
                int old = cur;
                memmove(buf, buf + cur, (size_t)(len - cur + 1));
                len -= cur; cur = 0;
                ed_refresh(buf, len, old, 0);
            }
            break;
        case 0x17:                                      /* Ctrl-W: kill word */
            if (cur > 0) {
                int j = cur, old = cur;
                while (j > 0 && buf[j - 1] == ' ') j--;
                while (j > 0 && buf[j - 1] != ' ') j--;
                memmove(buf + j, buf + cur, (size_t)(len - cur + 1));
                len -= cur - j; cur = j;
                ed_refresh(buf, len, old, cur);
            }
            break;
        case 0x0C:                                      /* Ctrl-L: clear screen */
            tw("\033[2J\033[H", 7);
            tw(g_prompt2, strlen(g_prompt2));
            tw(buf, (size_t)len);
            tmove(len - cur, 'D');
            break;
        default:
            if (c >= 32 && c < 127 && len + 1 < max && len + 1 < SH_LINE) {
                if (cur == len) {
                    buf[len++] = (char)c;
                    buf[len] = '\0';
                    cur++;
                    char ch = (char)c;
                    tw(&ch, 1);
                } else {
                    memmove(buf + cur + 1, buf + cur, (size_t)(len - cur + 1));
                    buf[cur] = (char)c;
                    len++; cur++;
                    ed_refresh(buf, len, cur - 1, cur);
                }
            }
            break;
        }
    }

    tty_setattr(tfd, &saved, 0);            /* children expect the normal tty mode */
    if (tfd > STDERR_FILENO) close(tfd);

    if (result < 0) { out_buf[0] = '\0'; return -1; }
    buf[len] = '\0';
    sh_copy(out_buf, buf, (size_t)max);
    return len;
}

/* ---- tokenizer (quoting, $VAR, $?, ~, operators) ------------------------ */

enum { T_WORD = 0, T_SEMI, T_AND, T_OUT, T_APPEND, T_IN, T_BG };

typedef struct { int type; char *s; } tok_t;

typedef struct {
    char  buf[SH_TOKBUF];
    int   len;
    tok_t toks[SH_TOKS];
    int   n;
} parse_t;

#define PB_PUT(P, c) do { \
        if ((P)->len + 1 >= (int)sizeof((P)->buf)) { \
            printf("%szenith: command line too long%s\n", ANSI_RED, ANSI_RESET); \
            return -1; } \
        (P)->buf[(P)->len++] = (c); } while (0)

#define PB_PUTS(P, str) do { \
        const char *_s = (str); \
        while (*_s) PB_PUT((P), *_s++); } while (0)

/* *pp points just past a '$'. Appends the expansion, advances *pp. */
static int expand_var(parse_t *P, const char **pp) {
    const char *p = *pp;
    if (*p == '?') {
        char t[16];
        itoa(g_last_status, t, 10);
        PB_PUTS(P, t);
        *pp = p + 1;
        return 0;
    }
    char name[64];
    int n = 0;
    while (is_namechar(p[n]) && n < (int)sizeof(name) - 1) { name[n] = p[n]; n++; }
    name[n] = '\0';
    if (n == 0) {            /* lone '$' stays literal */
        PB_PUT(P, '$');
        return 0;
    }
    const char *v = getenv(name);
    if (v) PB_PUTS(P, v);
    *pp = p + n;
    return 0;
}

static int add_op(parse_t *P, int type) {
    if (P->n >= SH_TOKS - 1) {
        printf("%szenith: too many tokens%s\n", ANSI_RED, ANSI_RESET);
        return -1;
    }
    P->toks[P->n].type = type;
    P->toks[P->n].s = NULL;
    P->n++;
    return 0;
}

static int tokenize(parse_t *P, const char *line) {
    P->len = 0;
    P->n = 0;
    const char *p = line;

    while (*p) {
        while (is_blank(*p)) p++;
        if (!*p) break;

        if (*p == ';') { if (add_op(P, T_SEMI)) return -1; p++; continue; }
        if (*p == '&') {
            if (p[1] == '&') { if (add_op(P, T_AND)) return -1; p += 2; }
            else             { if (add_op(P, T_BG))  return -1; p++; }
            continue;
        }
        if (*p == '>') {
            if (p[1] == '>') { if (add_op(P, T_APPEND)) return -1; p += 2; }
            else             { if (add_op(P, T_OUT))    return -1; p++; }
            continue;
        }
        if (*p == '<') { if (add_op(P, T_IN)) return -1; p++; continue; }

        if (P->n >= SH_TOKS - 1) {
            printf("%szenith: too many tokens%s\n", ANSI_RED, ANSI_RESET);
            return -1;
        }

        int start = P->len;
        while (*p && !is_blank(*p) && !is_opchar(*p)) {
            char c = *p;
            if (c == '\'') {
                p++;
                while (*p && *p != '\'') { PB_PUT(P, *p); p++; }
                if (!*p) goto unterminated;
                p++;
            } else if (c == '"') {
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && (p[1] == '"' || p[1] == '\\' || p[1] == '$')) {
                        p++;
                        PB_PUT(P, *p);
                        p++;
                    } else if (*p == '$') {
                        p++;
                        if (expand_var(P, &p)) return -1;
                    } else {
                        PB_PUT(P, *p);
                        p++;
                    }
                }
                if (!*p) goto unterminated;
                p++;
            } else if (c == '\\') {
                p++;
                if (*p) { PB_PUT(P, *p); p++; }
            } else if (c == '$') {
                p++;
                if (expand_var(P, &p)) return -1;
            } else if (c == '~' && P->len == start &&
                       (p[1] == '\0' || p[1] == '/' || is_blank(p[1]))) {
                const char *h = getenv("HOME");
                PB_PUTS(P, (h && *h) ? h : "/");
                p++;
            } else {
                PB_PUT(P, c);
                p++;
            }
        }
        PB_PUT(P, '\0');
        P->toks[P->n].type = T_WORD;
        P->toks[P->n].s = P->buf + start;
        P->n++;
    }
    return P->n;

unterminated:
    printf("%szenith: unterminated quote%s\n", ANSI_RED, ANSI_RESET);
    return -1;
}

/* ---- command search ---------------------------------------------------- */

/* Next ';'-separated entry of the search list. Returns 0 when exhausted. */
static int next_dir(const char **cur, char *out, size_t osz) {
    const char *p = *cur;
    while (*p == ';') p++;
    if (!*p) { *cur = p; return 0; }
    size_t i = 0;
    while (*p && *p != ';') {
        if (i + 1 < osz) out[i++] = *p;
        p++;
    }
    out[i] = '\0';
    *cur = p;
    return 1;
}

/* Finds the program file for `name`. Names containing '/' are used as given
 * (with ".sqr" appended as a fallback); bare names are searched for in the
 * configured path list as <dir>/<name>.sqr. */
static int resolve_command(const char *name, char *out, size_t osz) {
    if (strchr(name, '/')) {
        sh_copy(out, name, osz);
        if (file_exists(out)) return 1;
        if (!has_suffix(name, ".sqr") && strlen(name) + 5 <= osz) {
            snprintf(out, osz, "%s.sqr", name);
            if (file_exists(out)) return 1;
        }
        return 0;
    }

    const char *cur = g_path;
    char dir[SH_PATHMAX];
    while (next_dir(&cur, dir, sizeof(dir))) {
        size_t dl = strlen(dir);
        const char *sep = (dl > 0 && dir[dl - 1] == '/') ? "" : "/";
        if (has_suffix(name, ".sqr")) snprintf(out, osz, "%s%s%s", dir, sep, name);
        else                          snprintf(out, osz, "%s%s%s.sqr", dir, sep, name);
        if (file_exists(out)) return 1;
    }
    return 0;
}

/* ---- background jobs --------------------------------------------------- */

static void reap_jobs(void) {
    for (int i = 0; i < g_njobs; ) {
        int st = 0;
        int r = waitpid(g_jobs[i], &st, WNOHANG);
        if (r == 0) { i++; continue; }               /* still running */
        if (r > 0) printf("[%d] done (exit %d)\n", g_jobs[i], st);
        g_jobs[i] = g_jobs[--g_njobs];               /* finished or gone */
    }
}

/* ---- parsed command ---------------------------------------------------- */

typedef struct {
    char       *argv[SH_ARGS];
    int         argc;
    const char *in_file;
    const char *out_file;
    int         append;
    int         bg;
} cmd_t;

static int run_line(const char *raw);

/* ---- builtins ---------------------------------------------------------- */

static void builtin_help(void) {
    printf("Available commands:\n");
    printf("Command            Description\n");
    printf("-------------------------------------------------\n");
    printf(" help              Show this help\n");
    printf(" cd [dir|-|~]      Change directory\n");
    printf(" pwd               Show current directory\n");
    printf(" cls | clear       Clear the screen\n");
    printf(" export K=V        Set an environment variable\n");
    printf(" unset K           Remove an environment variable\n");
    printf(" alias [n=cmd]     Define / list aliases\n");
    printf(" unalias n         Remove an alias\n");
    printf(" history [N|-c]    Show (last N) / clear command history\n");
    printf(" !! | !N           Re-run the last command / history entry N\n");
    printf(" which <cmd>       Show what a command resolves to\n");
    printf(" source <file>     Run commands from a file\n");
    printf(" bg <cmd> [args]   Run a program in the background\n");
    printf(" ver               Show shell version\n");
    printf(" exit [n]          Exit shell\n");
    printf("-------------------------------------------------\n");
    printf("Syntax: \"quotes\" 'quotes' \\x $VAR $? ~  ;  &&  &  >  >>  <\n");
    printf("Keys:   Up/Down history  Left/Right/Home/End  Del  ^A ^E ^K ^U ^W ^L ^C ^D\n");
}

static int builtin_history(const cmd_t *c) {
    if (c->argc > 1 && strcmp(c->argv[1], "-c") == 0) {
        g_hist_n = 0;
        hist_file_truncate();
        return 0;
    }
    int start = 0;
    if (c->argc > 1) {
        int k = atoi(c->argv[1]);
        if (k > 0 && k < g_hist_n) start = g_hist_n - k;
    }
    for (int i = start; i < g_hist_n; i++)
        printf("%5d  %s\n", g_hist_base + i + 1, g_hist[i]);
    return 0;
}

static int builtin_cd(const cmd_t *c) {
    if (c->argc > 2) {
        printf("%scd: too many arguments%s\n", ANSI_RED, ANSI_RESET);
        return 1;
    }

    char target[256];
    int print_it = 0;

    if (c->argc < 2 || strcmp(c->argv[1], "~") == 0) {
        const char *h = getenv("HOME");
        sh_copy(target, (h && *h) ? h : "/", sizeof(target));
    } else if (strcmp(c->argv[1], "-") == 0) {
        sh_copy(target, g_prev_cwd, sizeof(target));
        print_it = 1;
    } else {
        sh_copy(target, c->argv[1], sizeof(target));
    }

    /* Strip trailing slashes, but keep a lone "/" and the "$/" virtual root
     * (stripping that one leaves "$", which the kernel reads as a relative name). */
    size_t len = strlen(target);
    while (len > 1 && target[len - 1] == '/' && !(len == 2 && target[0] == '$'))
        target[--len] = '\0';
    if (len == 0) { target[0] = '/'; target[1] = '\0'; }

    char saved[256];
    if (getcwd(saved, sizeof(saved)) == NULL) sh_copy(saved, "/", sizeof(saved));

    if (chdir(target) != 0) {
        printf("%scd: %s: no such directory%s\n", ANSI_RED, target, ANSI_RESET);
        return 1;
    }

    sh_copy(g_prev_cwd, saved, sizeof(g_prev_cwd));
    if (print_it) {
        char now[256];
        if (getcwd(now, sizeof(now))) printf("%s\n", now);
    }
    return 0;
}

static int builtin_export(const cmd_t *c) {
    if (c->argc < 2) { printf("usage: export NAME=value\n"); return 1; }
    int rc = 0;
    for (int i = 1; i < c->argc; i++) {
        if (!strchr(c->argv[i], '=') || c->argv[i][0] == '=') {
            printf("%sexport: expected NAME=value: %s%s\n", ANSI_RED, c->argv[i], ANSI_RESET);
            rc = 1;
            continue;
        }
        char kv[256];
        sh_copy(kv, c->argv[i], sizeof(kv));
        if (putenv(kv) != 0) {
            printf("%sexport: failed: %s%s\n", ANSI_RED, c->argv[i], ANSI_RESET);
            rc = 1;
        }
    }
    return rc;
}

static int builtin_unset(const cmd_t *c) {
    if (c->argc < 2) { printf("usage: unset NAME\n"); return 1; }
    for (int i = 1; i < c->argc; i++) unsetenv(c->argv[i]);
    return 0;
}

static int builtin_alias(const cmd_t *c) {
    if (c->argc < 2) {
        for (int i = 0; i < SH_ALIASES; i++)
            if (g_alias[i].name[0]) printf("alias %s='%s'\n", g_alias[i].name, g_alias[i].value);
        return 0;
    }
    int rc = 0;
    for (int a = 1; a < c->argc; a++) {
        char *eq = strchr(c->argv[a], '=');
        if (!eq || eq == c->argv[a]) {
            /* "alias name" prints a single alias */
            int found = 0;
            for (int i = 0; i < SH_ALIASES; i++) {
                if (g_alias[i].name[0] && strcmp(g_alias[i].name, c->argv[a]) == 0) {
                    printf("alias %s='%s'\n", g_alias[i].name, g_alias[i].value);
                    found = 1;
                }
            }
            if (!found) { printf("%salias: %s: not found%s\n", ANSI_RED, c->argv[a], ANSI_RESET); rc = 1; }
            continue;
        }
        char name[32];
        size_t nl = (size_t)(eq - c->argv[a]);
        if (nl >= sizeof(name)) { printf("%salias: name too long%s\n", ANSI_RED, ANSI_RESET); rc = 1; continue; }
        memcpy(name, c->argv[a], nl);
        name[nl] = '\0';

        int slot = -1;
        for (int i = 0; i < SH_ALIASES; i++)
            if (g_alias[i].name[0] && strcmp(g_alias[i].name, name) == 0) { slot = i; break; }
        if (slot < 0)
            for (int i = 0; i < SH_ALIASES; i++)
                if (!g_alias[i].name[0]) { slot = i; break; }
        if (slot < 0) { printf("%salias: table full%s\n", ANSI_RED, ANSI_RESET); rc = 1; continue; }

        sh_copy(g_alias[slot].name, name, sizeof(g_alias[slot].name));
        sh_copy(g_alias[slot].value, eq + 1, sizeof(g_alias[slot].value));
    }
    return rc;
}

static int builtin_unalias(const cmd_t *c) {
    if (c->argc < 2) { printf("usage: unalias NAME\n"); return 1; }
    for (int a = 1; a < c->argc; a++)
        for (int i = 0; i < SH_ALIASES; i++)
            if (g_alias[i].name[0] && strcmp(g_alias[i].name, c->argv[a]) == 0)
                g_alias[i].name[0] = '\0';
    return 0;
}

static int is_builtin(const char *n) {
    static const char *names[] = {
        "help", "exit", "cd", "pwd", "cls", "clear", "export", "unset",
        "alias", "unalias", "which", "source", "ver", "bg", "history", NULL
    };
    for (int i = 0; names[i]; i++)
        if (strcmp(names[i], n) == 0) return 1;
    return 0;
}

static int builtin_which(const cmd_t *c) {
    if (c->argc < 2) { printf("usage: which <command>\n"); return 1; }
    int rc = 0;
    for (int i = 1; i < c->argc; i++) {
        char p[SH_PATHMAX];
        if (is_builtin(c->argv[i])) printf("%s: shell builtin\n", c->argv[i]);
        else if (resolve_command(c->argv[i], p, sizeof(p))) printf("%s\n", p);
        else { printf("%s%s: not found%s\n", ANSI_RED, c->argv[i], ANSI_RESET); rc = 1; }
    }
    return rc;
}

static int builtin_source(const cmd_t *c) {
    if (c->argc < 2) { printf("usage: source <file>\n"); return 1; }
    if (g_src_depth >= 1) {
        printf("%ssource: nesting not supported%s\n", ANSI_RED, ANSI_RESET);
        return 1;
    }
    int fd = open(c->argv[1], O_RDONLY, 0);
    if (fd < 0) {
        printf("%ssource: %s: cannot open%s\n", ANSI_RED, c->argv[1], ANSI_RESET);
        return 1;
    }
    static char buf[2048];
    int n = (int)read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';

    g_src_depth++;
    char *p = buf;
    while (*p && g_running) {
        char *e = p;
        while (*e && *e != '\n') e++;
        char saved = *e;
        *e = '\0';
        size_t l = strlen(p);
        if (l > 0 && p[l - 1] == '\r') p[l - 1] = '\0';
        char *q = p;
        while (is_blank(*q)) q++;
        if (*q && *q != '#') run_line(q);
        if (!saved) break;
        p = e + 1;
    }
    g_src_depth--;
    return g_last_status;
}

/* Returns -1 if `c` is not a builtin, otherwise the builtin's exit status. */
static int run_builtin(const cmd_t *c) {
    const char *n = c->argv[0];

    if (strcmp(n, "help") == 0)    { builtin_help(); return 0; }
    if (strcmp(n, "exit") == 0) {
        g_exit_code = (c->argc > 1) ? atoi(c->argv[1]) : g_last_status;
        g_running = 0;
        return g_exit_code;
    }
    if (strcmp(n, "cd") == 0)      return builtin_cd(c);
    if (strcmp(n, "pwd") == 0) {
        char b[256];
        if (getcwd(b, sizeof(b)) == NULL) { printf("%spwd: failed%s\n", ANSI_RED, ANSI_RESET); return 1; }
        printf("%s\n", b);
        return 0;
    }
    if (strcmp(n, "cls") == 0 || strcmp(n, "clear") == 0) { printf("\033[2J\033[H"); return 0; }
    if (strcmp(n, "export") == 0)  return builtin_export(c);
    if (strcmp(n, "unset") == 0)   return builtin_unset(c);
    if (strcmp(n, "alias") == 0)   return builtin_alias(c);
    if (strcmp(n, "unalias") == 0) return builtin_unalias(c);
    if (strcmp(n, "history") == 0) return builtin_history(c);
    if (strcmp(n, "which") == 0)   return builtin_which(c);
    if (strcmp(n, "source") == 0)  return builtin_source(c);
    if (strcmp(n, "ver") == 0)     { printf("Zenith v%s\n", ZS_VERSION); return 0; }
    return -1;
}

/* ---- external programs ------------------------------------------------- */

static int run_external(cmd_t *c) {
    char path[SH_PATHMAX];

    if (!resolve_command(c->argv[0], path, sizeof(path))) {
        printf("%s%s : The term '%s' is not recognized as a klet or program.\n"
               "Check spelling and try again.%s\n",
               ANSI_RED, c->argv[0], c->argv[0], ANSI_RESET);
        return 127;
    }

    printf("\n");

    int pid = fork();
    if (pid < 0) {
        printf("%sError: fork failed%s\n", ANSI_RED, ANSI_RESET);
        return 1;
    }

    if (pid == 0) {
        /* argv[0] stays the resolved path, as before. */
        c->argv[0] = path;
        c->argv[c->argc] = NULL;

        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);

        if (c->in_file) {
            int fd = open(c->in_file, O_RDONLY, 0);
            if (fd < 0) {
                printf("%szenith: cannot open %s%s\n", ANSI_RED, c->in_file, ANSI_RESET);
                exit(1);
            }
            dup2(fd, 0);
            close(fd);
        }
        if (c->out_file) {
            int fl = O_WRONLY | O_CREAT | (c->append ? O_APPEND : O_TRUNC);
            int fd = open(c->out_file, fl, 0666);
            if (fd < 0) {
                printf("%szenith: cannot write %s%s\n", ANSI_RED, c->out_file, ANSI_RESET);
                exit(1);
            }
            dup2(fd, 1);
            close(fd);
        }

        /* NULL envp = inherit the shell's environment (USER, HOME, ...).
         * Passing an empty list here is what used to wipe it. */
        execve(path, c->argv, NULL);
        printf("%sFailed to execute %s%s\n", ANSI_RED, path, ANSI_RESET);
        exit(127);
    }

    if (c->bg) {
        printf("[%d] Background process started\n", pid);
        if (g_njobs < SH_JOBS) g_jobs[g_njobs++] = pid;
        else printf("%swarning: job table full, %d will not be reaped%s\n", ANSI_ORANGE, pid, ANSI_RESET);
        return 0;
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return 1;
    return status;
}

static int run_cmd(cmd_t *c) {
    /* Legacy "bg <cmd> ..." prefix. */
    if (strcmp(c->argv[0], "bg") == 0) {
        if (c->argc < 2) { printf("usage: bg <command> [args]\n"); return 1; }
        for (int i = 1; i < c->argc; i++) c->argv[i - 1] = c->argv[i];
        c->argc--;
        c->bg = 1;
    }

    int rc = run_builtin(c);
    if (rc >= 0) return rc;
    return run_external(c);
}

/* ---- line execution ---------------------------------------------------- */

static void execute_tokens(parse_t *P) {
    int n = P->n;
    int i = 0;
    int skip = 0;

    while (i < n && g_running) {
        cmd_t c;
        memset(&c, 0, sizeof(c));
        int bad = 0;
        int j = i;

        while (j < n && P->toks[j].type != T_SEMI &&
               P->toks[j].type != T_AND && P->toks[j].type != T_BG) {
            int t = P->toks[j].type;
            if (t == T_WORD) {
                if (c.argc < SH_ARGS - 1) c.argv[c.argc++] = P->toks[j].s;
                else if (!bad) {
                    printf("%szenith: too many arguments (max %d)%s\n", ANSI_RED, SH_ARGS - 2, ANSI_RESET);
                    bad = 1;
                }
            } else {
                if (j + 1 >= n || P->toks[j + 1].type != T_WORD) {
                    if (!bad) printf("%szenith: missing file after redirection%s\n", ANSI_RED, ANSI_RESET);
                    bad = 1;
                } else {
                    const char *f = P->toks[j + 1].s;
                    if (t == T_IN)          c.in_file = f;
                    else if (t == T_OUT)    { c.out_file = f; c.append = 0; }
                    else if (t == T_APPEND) { c.out_file = f; c.append = 1; }
                    j++;
                }
            }
            j++;
        }

        int endt = (j < n) ? P->toks[j].type : -1;
        if (endt == T_BG) c.bg = 1;

        if (bad) {
            g_last_status = 2;
        } else if (c.argc > 0 && !skip) {
            g_last_status = run_cmd(&c);
        }

        if (endt == T_AND) skip = (g_last_status != 0);
        else               skip = 0;

        i = j + 1;
    }
}

/* Expands a leading alias (one level), then tokenizes and runs the line. */
static int run_line(const char *raw) {
    char line[SH_LINE * 2];
    sh_copy(line, raw, SH_LINE);

    const char *p = line;
    while (is_blank(*p)) p++;
    if (*p == '\0' || *p == '#') return g_last_status;

    /* alias on the first word */
    int wl = 0;
    while (p[wl] && !is_blank(p[wl]) && !is_opchar(p[wl])) wl++;
    for (int i = 0; i < SH_ALIASES; i++) {
        if (g_alias[i].name[0] && (int)strlen(g_alias[i].name) == wl &&
            strncmp(g_alias[i].name, p, (size_t)wl) == 0) {
            char tmp[SH_LINE * 2];
            snprintf(tmp, sizeof(tmp), "%s%s", g_alias[i].value, p + wl);
            sh_copy(line, tmp, sizeof(line));
            break;
        }
    }

    parse_t P;
    if (tokenize(&P, line) < 0) { g_last_status = 2; return g_last_status; }
    execute_tokens(&P);
    return g_last_status;
}

/* ---- UI ---------------------------------------------------------------- */

static void zsbanner(void) {
    printf(ANSI_PURPLE "$$$$$$$$\\                    $$\\   $$\\     $$\\       \n");
    printf(ANSI_PURPLE "\\____$$  |                   \\__|  $$ |    $$ |      \n");
    printf(ANSI_PURPLE "    $$  / $$$$$$\\  $$$$$$$\\  $$\\ $$$$$$\\   $$$$$$$\\  \n");
    printf(ANSI_PURPLE "   $$  / $$  __$$\\ $$  __$$\\ $$ |\\_$$  _|  $$  __$$\\ \n");
    printf(ANSI_PURPLE "  $$  /  $$$$$$$$ |$$ |  $$ |$$ |  $$ |    $$ |  $$ |\n");
    printf(ANSI_PURPLE " $$  /   $$   ____|$$ |  $$ |$$ |  $$ |$$\\ $$ |  $$ |\n");
    printf(ANSI_PURPLE "$$$$$$$$\\ $$$$$$$\\ $$ |  $$ |$$ |  \\$$$$  |$$ |  $$ |\n");
    printf(ANSI_PURPLE "\\________|\\_______|\\__|  \\__|\\__|   \\____/ \\__|  \\__| ");
    printf(ANSI_CYAN "v" ZS_VERSION "\n" ANSI_RESET);
}

int md_main(long argc, char **argv) {
    /* ^C at the prompt must not kill the shell; children restore SIG_DFL. */
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    (void)argc; (void)argv;

    printf("\033[2J\033[H");

    zsbanner();

    printf(ANSI_CYAN "New Technologies Software (c) 2027\n" ANSI_RESET);
    printf(ANSI_ORANGE "Type 'help' for available builtin commands.\n" ANSI_RESET);
    printf(ANSI_ORANGE "Run ls /Apps/ to see installed applications.\n" ANSI_RESET);

    char host[128];

    /* Defaults; the registry may override the search list. A missing or
     * unreadable registry must not take the shell down. */
    sh_copy(g_path, "/Apps/;/ModuOS/System64/;", sizeof(g_path));
    host[0] = '\0';

    config_file_t cfg;
    if (reg_open(&cfg) == 0) {
        if (GetStringValue(REG_KEY_NETWORK, "hostname", &cfg, host, sizeof(host)) != 0)
            host[0] = '\0';
        char pl[SH_PATHLIST];
        if (GetStringValue(REG_KEY_ENVIRONMENT, "path", &cfg, pl, sizeof(pl)) == 0 && pl[0])
            sh_copy(g_path, pl, sizeof(g_path));
        CloseFile(&cfg);
    } else {
        printf("%swarning: registry missing%s\n", ANSI_ORANGE, ANSI_RESET);
    }

    int who = (int)syscall(SYS_GETUID, 0, 0, 0);
    if (who < 0) who = 1;
    char name[UCTL_NAME_MAX];

    uctl_shm_t *shm = uctl_attach();

    if (!shm || uctl_name_of_uid(shm, (uint64_t)who, name, sizeof(name)) != 0) {
        itoa(who, name, 10);
    }

    if (host[0] == '\0') sh_copy(host, "{unknown}", sizeof(host));

    /* Persistent history lives in the user's home (or "/" without HOME). */
    {
        const char *h = getenv("HOME");
        if (h && h[0] && strcmp(h, "/") != 0) {
            size_t hl = strlen(h);
            snprintf(g_hist_file, sizeof(g_hist_file), "%s%s.zenith_history",
                     h, (h[hl - 1] == '/') ? "" : "/");
        } else {
            sh_copy(g_hist_file, "/.zenith_history", sizeof(g_hist_file));
        }
        hist_load();
    }

    /* Optional startup script (aliases, exports). Silent if absent. */
    if (file_exists(SH_RC_FILE)) {
        char rc[SH_LINE];
        snprintf(rc, sizeof(rc), "source %s", SH_RC_FILE);
        run_line(rc);
        g_last_status = 0;
    }

    while (g_running) {
        char cwd[256];
        reap_jobs();

        if (getcwd(cwd, sizeof(cwd)) == NULL) {
            sh_copy(cwd, "?", sizeof(cwd));
        }

        if (who == 0) {
            printf("\n┌─%s# %s%s@%s", ANSI_RED, ANSI_RESET, name, host);
        } else {
            printf("\n┌─%s$ %s%s@%s", ANSI_GREEN, ANSI_RESET, name, host);
        }
        if (g_last_status != 0) {
            printf(" %s[%d]%s", ANSI_RED, g_last_status, ANSI_RESET);
        }
        snprintf(g_prompt2, sizeof(g_prompt2), "└─[%s]>", cwd);
        printf("\n%s", g_prompt2);

        char line[SH_LINE];
        int n = read_line_edit(line, (int)sizeof(line));
        if (n < 0) break;                       /* Ctrl-D on an empty line */

        int hx = hist_expand(line, sizeof(line));
        if (hx < 0) { g_last_status = 1; continue; }

        if (hist_push(line)) hist_file_append(line);
        run_line(line);
    }

    printf("Goodbye!\n");
    return g_exit_code;
}