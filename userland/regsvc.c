// regsvc.c - ModuOS registry service. The only program that writes reg.mreg.
#include "libc/libc.h"
#include "libc/string.h"
#include "errno.h"
#include "reg.h"
#include "reg_ipc.h"

#define REG_MAX_CONNS  32     /* matches the kernel's SHM_MAX_CONNS */
#define REG_MAX_KEYS   256
#define REG_MAX_FILE   (512 * 1024)

typedef struct {
    char name[REG_NAME_MAX];
    char value[REG_VALUE_MAX];
} reg_value_t;

typedef struct {
    char         path[REG_PATH_MAX];
    reg_value_t *values;
    int          count, cap;
} reg_key_t;

/* g_keys[0] is always the root key (""): its values come before any header. */
static reg_key_t g_keys[REG_MAX_KEYS];
static int       g_nkeys;
/* Set when the file holds something we could not load. Saving would then throw
 * it away, so writes are refused until the file is fixed. */
static int       g_readonly;

/* ---------------- names ---------------- */

static int is_blank(char c) { return c == ' ' || c == '\t' || c == '\r'; }

static int path_valid(const char *p) {
    size_t n = strlen(p);
    if (n == 0) return 1;                       /* root */
    if (n >= REG_PATH_MAX) return 0;
    if (p[0] == '/' || p[n - 1] == '/') return 0;
    if (is_blank(p[0]) || is_blank(p[n - 1])) return 0;
    for (size_t i = 0; i < n; i++) {
        if ((unsigned char)p[i] < 32 || p[i] == '[' || p[i] == ']') return 0;
        if (p[i] == '/' && p[i + 1] == '/') return 0;
    }
    return 1;
}

static int name_valid(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n >= REG_NAME_MAX) return 0;
    if (s[0] == '#' || s[0] == '[' || is_blank(s[0]) || is_blank(s[n - 1])) return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 32 || s[i] == '=') return 0;
    return 1;
}

/* ---------------- store ---------------- */

static void store_clear(void) {
    for (int i = 0; i < g_nkeys; i++) free(g_keys[i].values);
    memset(g_keys, 0, sizeof(g_keys));
    g_nkeys = 1;                                /* the root key */
    g_readonly = 0;
}

static reg_key_t *key_find(const char *path) {
    for (int i = 0; i < g_nkeys; i++)
        if (strcmp(g_keys[i].path, path) == 0) return &g_keys[i];
    return NULL;
}

static reg_key_t *key_ensure(const char *path) {
    reg_key_t *k = key_find(path);
    if (k) return k;
    if (g_nkeys >= REG_MAX_KEYS) return NULL;
    k = &g_keys[g_nkeys++];
    memset(k, 0, sizeof(*k));
    strlcpy(k->path, path, sizeof(k->path));
    return k;
}

/* Is `path` strictly below `parent`? */
static int is_below(const char *path, const char *parent) {
    size_t n = strlen(parent);
    if (n == 0) return path[0] != 0;
    return strncmp(path, parent, n) == 0 && path[n] == '/';
}

/* A key exists if it has a section of its own or anything below it. */
static int key_exists(const char *path) {
    if (key_find(path)) return 1;
    for (int i = 0; i < g_nkeys; i++)
        if (is_below(g_keys[i].path, path)) return 1;
    return 0;
}

static reg_value_t *value_find(reg_key_t *k, const char *name) {
    for (int i = 0; k && i < k->count; i++)
        if (strcmp(k->values[i].name, name) == 0) return &k->values[i];
    return NULL;
}

static int value_set(reg_key_t *k, const char *name, const char *value) {
    reg_value_t *v = value_find(k, name);
    if (!v) {
        if (k->count == k->cap) {
            int ncap = k->cap ? k->cap * 2 : 8;
            reg_value_t *nv = realloc(k->values, (size_t)ncap * sizeof(*nv));
            if (!nv) return -ENOSPC;
            k->values = nv;
            k->cap = ncap;
        }
        v = &k->values[k->count++];
        strlcpy(v->name, name, sizeof(v->name));
    }
    strlcpy(v->value, value, sizeof(v->value));
    return 0;
}

/* The index-th distinct direct child of `path`. */
static int enum_keys(const char *path, uint32_t index, char *out, size_t out_sz) {
    size_t plen = strlen(path);
    size_t skip = plen ? plen + 1 : 0;
    uint32_t seen = 0;

    for (int i = 0; i < g_nkeys; i++) {
        if (!is_below(g_keys[i].path, path)) continue;
        const char *child = g_keys[i].path + skip;
        size_t len = 0;
        while (child[len] && child[len] != '/') len++;

        int duplicate = 0;
        for (int j = 0; j < i && !duplicate; j++) {
            if (!is_below(g_keys[j].path, path)) continue;
            const char *other = g_keys[j].path + skip;
            duplicate = strncmp(other, child, len) == 0 &&
                        (other[len] == 0 || other[len] == '/');
        }
        if (duplicate) continue;

        if (seen++ == index) {
            if (len >= out_sz) len = out_sz - 1;
            memcpy(out, child, len);
            out[len] = 0;
            return 0;
        }
    }
    return -ENOENT;
}

/* ---------------- loading ---------------- */

static char *read_file(const char *path) {
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return NULL;
    char *buf = malloc(REG_MAX_FILE + 1);
    if (!buf) { close(fd); g_readonly = 1; return NULL; }
    size_t len = 0;
    while (len < REG_MAX_FILE) {
        ssize_t n = read(fd, buf + len, REG_MAX_FILE - len);
        if (n < 0) { g_readonly = 1; break; }
        if (n == 0) break;
        len += (size_t)n;
    }
    if (len == REG_MAX_FILE) g_readonly = 1;    /* truncated */
    close(fd);
    buf[len] = 0;
    return buf;
}

/* Decodes the text after '=' the way lib_cfg reads it. */
static int parse_value(char *v, char *out, size_t out_sz) {
    size_t o = 0;
    while (is_blank(*v)) v++;
    if (*v == '"') {
        for (v++; *v != '"'; v++) {
            char c = *v;
            if (!c) return -1;
            if (c == '\\' && v[1]) {
                c = *++v;
                if (c == 'n') c = '\n';
                else if (c == 't') c = '\t';
                else if (c == 'r') c = '\r';
            }
            if (o + 1 >= out_sz) return -1;
            out[o++] = c;
        }
    } else {
        size_t n = 0;
        while (v[n] && v[n] != '#') n++;
        while (n && is_blank(v[n - 1])) n--;
        if (n >= out_sz) return -1;
        memcpy(out, v, n);
        o = n;
    }
    out[o] = 0;
    return 0;
}

static void parse(char *buf) {
    reg_key_t *cur = &g_keys[0];
    char value[REG_VALUE_MAX];
    int in_comment = 0;

    for (char *p = buf; *p; ) {
        char *line = p;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;

        while (is_blank(*line)) line++;

        if (in_comment || (line[0] == '#' && line[1] == '*')) {
            in_comment = strstr(in_comment ? line : line + 2, "*#") == NULL;
            continue;
        }
        if (!*line || *line == '#') continue;

        if (*line == '[') {
            char *a = line + 1;
            char *b = strchr(a, ']');
            if (!b) { g_readonly = 1; continue; }
            while (is_blank(*a)) a++;
            while (b > a && is_blank(b[-1])) b--;
            *b = 0;
            cur = path_valid(a) ? key_ensure(a) : NULL;
            if (!cur) g_readonly = 1;
            continue;
        }

        char *eq = strchr(line, '=');
        if (!eq || !cur) { g_readonly = 1; continue; }
        char *end = eq;
        while (end > line && is_blank(end[-1])) end--;
        *end = 0;

        if (!name_valid(line) || parse_value(eq + 1, value, sizeof(value)) != 0 ||
            value_set(cur, line, value) != 0)
            g_readonly = 1;
    }
}

static void reg_load(void) {
    store_clear();
    char *buf = read_file(REG_FILE);
    if (!buf) buf = read_file(REG_FILE_OLD);
    if (!buf) return;                           /* empty registry */
    parse(buf);
    free(buf);
    if (g_readonly)
        printf("regsvc: %s has lines that cannot be loaded; writes disabled\n", REG_FILE);
}

/* ---------------- saving ---------------- */

typedef struct {
    int    fd;
    int    failed;
    size_t len;
    char   buf[1024];
} out_t;

static void out_flush(out_t *o) {
    size_t off = 0;
    while (off < o->len && !o->failed) {
        ssize_t n = write(o->fd, o->buf + off, o->len - off);
        if (n <= 0) o->failed = 1;
        else off += (size_t)n;
    }
    o->len = 0;
}

static void out_char(out_t *o, char c) {
    if (o->len == sizeof(o->buf)) out_flush(o);
    o->buf[o->len++] = c;
}

static void out_str(out_t *o, const char *s) {
    while (*s) out_char(o, *s++);
}

/* Numbers and booleans are written bare so GetIntValue() and friends accept
 * them; everything else is quoted. */
static int is_bare(const char *s) {
    static const char *const words[] = { "true", "false", "yes", "no", "on", "off" };
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++)
        if (strcasecmp(s, words[i]) == 0) return 1;

    if (*s == '+' || *s == '-') s++;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        if (!*s) return 0;
        while ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f') ||
               (*s >= 'A' && *s <= 'F')) s++;
        return *s == 0;
    }
    int digits = 0, dots = 0;
    for (; (*s >= '0' && *s <= '9') || *s == '.'; s++) {
        if (*s == '.') dots++;
        else digits++;
    }
    if (digits && *s == 'f') s++;
    return digits && dots <= 1 && *s == 0;
}

static void out_value(out_t *o, const reg_value_t *v) {
    out_str(o, v->name);
    out_char(o, '=');
    if (is_bare(v->value)) {
        out_str(o, v->value);
    } else {
        out_char(o, '"');
        for (const char *s = v->value; *s; s++) {
            if (*s == '"' || *s == '\\') { out_char(o, '\\'); out_char(o, *s); }
            else if (*s == '\n') out_str(o, "\\n");
            else if (*s == '\t') out_str(o, "\\t");
            else if (*s == '\r') out_str(o, "\\r");
            else out_char(o, *s);
        }
        out_char(o, '"');
    }
    out_char(o, '\n');
}

/* Writes a complete new file, then swaps it in, so a crash or a full disk
 * cannot leave a half-written registry. */
static int reg_save(void) {
    mkdir(REG_DIR);                             /* fine if it exists */
    chmod(REG_DIR, 0755);

    static out_t o;
    memset(&o, 0, sizeof(o));
    o.fd = open(REG_FILE_NEW, O_WRONLY | O_CREAT | O_TRUNC, 0);
    if (o.fd < 0) return -EROFS;

    out_str(&o, "# ModuOS registry. Written by regsvc.\n");
    for (int i = 0; i < g_nkeys; i++) {
        if (i > 0) {
            out_str(&o, "\n[");
            out_str(&o, g_keys[i].path);
            out_str(&o, "]\n");
        }
        for (int j = 0; j < g_keys[i].count; j++) out_value(&o, &g_keys[i].values[j]);
    }
    out_flush(&o);
    close(o.fd);
    if (o.failed) { unlink(REG_FILE_NEW); return -EIO; }

    chmod(REG_FILE_NEW, 0644);                  /* world readable, service writes */

    /* rename() over an existing file is not supported by every filesystem
     * driver, so move the current one aside first. */
    unlink(REG_FILE_OLD);
    rename(REG_FILE, REG_FILE_OLD);             /* fails harmlessly on first save */
    if (rename(REG_FILE_NEW, REG_FILE) != 0) {
        rename(REG_FILE_OLD, REG_FILE);
        unlink(REG_FILE_NEW);
        return -EIO;
    }
    unlink(REG_FILE_OLD);
    return 0;
}

/* ---------------- requests ---------------- */

/* Applies one change to the in-memory store. */
static int apply(const reg_request_t *req) {
    switch (req->cmd) {
        case REG_CMD_SET: {
            if (!name_valid(req->name)) return -EINVAL;
            reg_key_t *k = key_ensure(req->path);
            return k ? value_set(k, req->name, req->value) : -ENOSPC;
        }

        case REG_CMD_DELETE_VALUE: {
            reg_key_t *k = key_find(req->path);
            reg_value_t *v = value_find(k, req->name);
            if (!v) return -ENOENT;
            int i = (int)(v - k->values);
            memmove(v, v + 1, (size_t)(k->count - i - 1) * sizeof(*v));
            k->count--;
            return 0;
        }

        case REG_CMD_CREATE_KEY:
            if (!req->path[0]) return -EINVAL;
            if (key_exists(req->path)) return -EEXIST;
            return key_ensure(req->path) ? 0 : -ENOSPC;

        case REG_CMD_DELETE_KEY: {
            if (!req->path[0]) return -EINVAL;
            if (!key_exists(req->path)) return -ENOENT;
            int kept = 1;                       /* never the root */
            for (int i = 1; i < g_nkeys; i++) {
                if (strcmp(g_keys[i].path, req->path) == 0 ||
                    is_below(g_keys[i].path, req->path)) {
                    free(g_keys[i].values);
                    continue;
                }
                g_keys[kept++] = g_keys[i];
            }
            g_nkeys = kept;

            /* The parent may only have existed through this child. */
            char parent[REG_PATH_MAX];
            strlcpy(parent, req->path, sizeof(parent));
            char *slash = strrchr(parent, '/');
            if (slash) {
                *slash = 0;
                if (!key_exists(parent)) key_ensure(parent);
            }
            return 0;
        }

        default:
            return -ENOSYS;
    }
}

/* Any user may change anything below Software/; everything else (and the
 * Software key itself) needs CAP_USERADMIN. path_valid() has already run. */
static int user_writable(const reg_request_t *req) {
    return strncmp(req->path, "Software/", 9) == 0;
}

static int handle(const reg_request_t *req, const shm_peer_t *peer,
                  reg_response_t *resp) {
    if (!path_valid(req->path)) return -EINVAL;

    switch (req->cmd) {
        case REG_CMD_RELOAD:
            reg_load();
            return 0;

        case REG_CMD_KEY_EXISTS:
            return key_exists(req->path) ? 0 : -ENOENT;

        case REG_CMD_ENUM_KEYS:
            return enum_keys(req->path, req->index, resp->name, sizeof(resp->name));

        case REG_CMD_ENUM_VALUES: {
            reg_key_t *k = key_find(req->path);
            if (!k || req->index >= (uint32_t)k->count) return -ENOENT;
            strlcpy(resp->name, k->values[req->index].name, sizeof(resp->name));
            strlcpy(resp->value, k->values[req->index].value, sizeof(resp->value));
            return 0;
        }

        case REG_CMD_GET: {
            reg_value_t *v = value_find(key_find(req->path), req->name);
            if (!v) return -ENOENT;
            strlcpy(resp->name, v->name, sizeof(resp->name));
            strlcpy(resp->value, v->value, sizeof(resp->value));
            return 0;
        }

        default: {
            /* Everything else changes the registry. */
            if (!(peer->caps & CAP_USERADMIN) && !user_writable(req)) return -EACCES;
            reg_load();                         /* keep hand edits */
            if (g_readonly) return -EROFS;
            int rc = apply(req);
            if (rc == 0) rc = reg_save();
            if (rc != 0) reg_load();            /* drop the unsaved change */
            return rc;
        }
    }
}

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    reg_load();

    int h = shm_open(REG_IPC_SHM_NAME,
                     O_RDWR | SHM_O_CREAT | SHM_O_EXCL | SHM_O_AUTH, 0666,
                     sizeof(reg_shm_t));
    if (h < 0) {
        printf("regsvc: shm_open(%s) failed (errno=%d)\n", REG_IPC_SHM_NAME, -h);
        return 1;
    }
    printf("regsvc: service '%s' ready\n", REG_IPC_SHM_NAME);

    static struct { uint64_t id; reg_shm_t *shm; } conn[REG_MAX_CONNS];
    static reg_request_t  req;
    static reg_response_t resp;

    for (;;) {
        /* Take on one new client per pass, if there is room. */
        for (int i = 0; i < REG_MAX_CONNS; i++) {
            if (conn[i].shm) continue;
            shm_peer_t peer;
            int ch = shm_accept(REG_IPC_SHM_NAME, &peer);
            if (ch < 0) break;
            void *m = mmap(NULL, sizeof(reg_shm_t), PROT_R | PROT_W, MAP_SHARED, ch);
            if (m != MAP_FAILED) {
                conn[i].shm = (reg_shm_t *)m;
                conn[i].id  = peer.conn_id;
            }
            break;
        }

        for (int i = 0; i < REG_MAX_CONNS; i++) {
            reg_shm_t *shm = conn[i].shm;
            if (!shm) continue;

            /* Asked afresh each time: credentials may have changed. */
            shm_peer_t peer;
            if (shm_peer(conn[i].id, &peer) != 0) {
                munmap(shm, sizeof(reg_shm_t));
                conn[i].shm = NULL;
                continue;
            }
            if (!reg_transition(shm, REG_SLOT_REQUEST_PENDING, REG_SLOT_PROCESSING))
                continue;

            /* The client can still write its segment: work on a copy. */
            memcpy(&req, &shm->req, sizeof(req));
            req.path[sizeof(req.path) - 1] = 0;
            req.name[sizeof(req.name) - 1] = 0;
            req.value[sizeof(req.value) - 1] = 0;

            memset(&resp, 0, sizeof(resp));
            resp.status = handle(&req, &peer, &resp);

            memcpy(&shm->resp, &resp, sizeof(resp));
            if (!reg_transition(shm, REG_SLOT_PROCESSING, REG_SLOT_RESPONSE_READY))
                reg_transition(shm, REG_SLOT_ABANDONED, REG_SLOT_IDLE);
        }
        yield();
    }
    return 0;
}
