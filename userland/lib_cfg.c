#include "lib_cfg.h"
#include "libc/libc.h"

#define CFG_OK          0
#define CFG_E_INVAL    -1
#define CFG_E_NOTFOUND -2
#define CFG_E_PARSE    -3
#define CFG_E_IO       -4

/* The whole file is loaded once and NUL-terminated; every getter is a linear
 * scan over that buffer, which is fine for the small config files this
 * format targets and avoids any per-handle index state. */

int OpenFile(const char *path, config_file_t *out) {
    if (!path || !out) return CFG_E_INVAL;
    out->fd = -1;
    out->position = 0;
    out->file_size = 0;
    out->buffer = NULL;
    out->buffer_size = 0;
    out->is_open = false;

    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return CFG_E_IO;

    off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0 || lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return CFG_E_IO;
    }

    size_t size = (size_t)end;
    char *buf = (char *)malloc(size + 1);
    if (!buf) {
        close(fd);
        return CFG_E_IO;
    }

    size_t got = 0;
    while (got < size) {
        ssize_t r = read(fd, buf + got, size - got);
        if (r < 0) {
            free(buf);
            close(fd);
            return CFG_E_IO;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    buf[got] = 0;

    out->fd = fd;
    out->buffer = buf;
    out->buffer_size = size + 1;
    out->file_size = got;
    out->is_open = true;
    return CFG_OK;
}

int CloseFile(config_file_t *file) {
    if (!file || !file->is_open) return CFG_E_INVAL;
    if (file->buffer) free(file->buffer);
    if (file->fd >= 0) close(file->fd);
    file->buffer = NULL;
    file->buffer_size = 0;
    file->file_size = 0;
    file->position = 0;
    file->fd = -1;
    file->is_open = false;
    return CFG_OK;
}

static int cfg_is_blank(char c) { return c == ' ' || c == '\t' || c == '\r'; }

/* Locate `key` inside `section` and return the raw text after '='. A NULL or
 * empty section addresses keys that appear before the first header. */
static int cfg_find(const config_file_t *f, const char *section,
                    const char *key, const char **val_out) {
    if (!f || !f->is_open || !f->buffer || !key || !*key || !val_out)
        return CFG_E_INVAL;

    size_t klen = strlen(key);
    size_t slen = section ? strlen(section) : 0;
    int in_section = (slen == 0);
    const char *p = f->buffer;

    while (*p) {
        const char *line = p;
        while (cfg_is_blank(*line)) line++;

        /* Block comment "#* ... *#" may span lines. */
        if (line[0] == '#' && line[1] == '*') {
            p = line + 2;
            while (*p && !(p[0] == '*' && p[1] == '#')) p++;
            if (*p) p += 2;
            while (*p && *p != '\n') p++;
            if (*p == '\n') p++;
            continue;
        }

        const char *eol = line;
        while (*eol && *eol != '\n') eol++;
        const char *next = *eol ? eol + 1 : eol;

        if (*line == '#' || line == eol) {
            p = next;
            continue;
        }

        if (*line == '[') {
            const char *name = line + 1;
            const char *close_br = name;
            while (close_br < eol && *close_br != ']') close_br++;
            if (close_br < eol) {
                const char *a = name;
                const char *b = close_br;
                while (a < b && cfg_is_blank(*a)) a++;
                while (b > a && cfg_is_blank(b[-1])) b--;
                in_section = (slen != 0 && (size_t)(b - a) == slen &&
                              strncmp(a, section, slen) == 0);
            }
            p = next;
            continue;
        }

        if (in_section && strncmp(line, key, klen) == 0) {
            const char *q = line + klen;
            while (cfg_is_blank(*q)) q++;
            if (*q == '=') {
                q++;
                while (cfg_is_blank(*q)) q++;
                *val_out = q;
                return CFG_OK;
            }
        }
        p = next;
    }
    return CFG_E_NOTFOUND;
}

/* Length of an unquoted token: up to end of line or an inline '#' comment,
 * with trailing blanks trimmed. */
static size_t cfg_bare_len(const char *v) {
    size_t n = 0;
    while (v[n] && v[n] != '\n' && v[n] != '#') n++;
    while (n > 0 && cfg_is_blank(v[n - 1])) n--;
    return n;
}

int GetStringValue(const char *section, const char *key, config_file_t *file,
                   char *out, size_t out_size) {
    if (!out || out_size == 0) return CFG_E_INVAL;
    const char *v;
    int rc = cfg_find(file, section, key, &v);
    if (rc != CFG_OK) return rc;

    size_t o = 0;
    if (*v == '"') {
        v++;
        for (;;) {
            char c = *v;
            if (c == 0 || c == '\n') return CFG_E_PARSE;
            if (c == '"') break;
            if (c == '\\' && v[1]) {
                v++;
                switch (*v) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                default:  c = *v;   break;
                }
            }
            if (o + 1 >= out_size) return CFG_E_PARSE;
            out[o++] = c;
            v++;
        }
    } else {
        size_t n = cfg_bare_len(v);
        if (n + 1 > out_size) return CFG_E_PARSE;
        for (size_t i = 0; i < n; i++) out[o++] = v[i];
    }
    out[o] = 0;
    return CFG_OK;
}

int GetIntValue(const char *section, const char *key, config_file_t *file,
                int *out) {
    if (!out) return CFG_E_INVAL;
    const char *v;
    int rc = cfg_find(file, section, key, &v);
    if (rc != CFG_OK) return rc;

    size_t n = cfg_bare_len(v);
    if (n == 0) return CFG_E_PARSE;
    char tmp[32];
    if (n >= sizeof(tmp)) return CFG_E_PARSE;
    for (size_t i = 0; i < n; i++) tmp[i] = v[i];
    tmp[n] = 0;

    char *end = NULL;
    long val = strtol(tmp, &end, 0);
    if (!end || *end != 0) return CFG_E_PARSE;
    *out = (int)val;
    return CFG_OK;
}

/* libc has no strtof; parse [+-]digits[.digits][e[+-]digits][f]. */
int GetFloatValue(const char *section, const char *key, config_file_t *file,
                  float *out) {
    if (!out) return CFG_E_INVAL;
    const char *v;
    int rc = cfg_find(file, section, key, &v);
    if (rc != CFG_OK) return rc;

    size_t n = cfg_bare_len(v);
    if (n > 0 && (v[n - 1] == 'f' || v[n - 1] == 'F')) n--;
    if (n == 0) return CFG_E_PARSE;

    size_t i = 0;
    int neg = 0;
    if (v[i] == '+' || v[i] == '-') { neg = (v[i] == '-'); i++; }

    double val = 0.0;
    int digits = 0;
    while (i < n && v[i] >= '0' && v[i] <= '9') {
        val = val * 10.0 + (v[i] - '0');
        digits++;
        i++;
    }
    if (i < n && v[i] == '.') {
        i++;
        double scale = 0.1;
        while (i < n && v[i] >= '0' && v[i] <= '9') {
            val += (v[i] - '0') * scale;
            scale *= 0.1;
            digits++;
            i++;
        }
    }
    if (digits == 0) return CFG_E_PARSE;

    if (i < n && (v[i] == 'e' || v[i] == 'E')) {
        i++;
        int eneg = 0;
        if (i < n && (v[i] == '+' || v[i] == '-')) { eneg = (v[i] == '-'); i++; }
        int exp = 0, ed = 0;
        while (i < n && v[i] >= '0' && v[i] <= '9') {
            if (exp < 400) exp = exp * 10 + (v[i] - '0');
            ed++;
            i++;
        }
        if (ed == 0) return CFG_E_PARSE;
        while (exp-- > 0) val = eneg ? val / 10.0 : val * 10.0;
    }
    if (i != n) return CFG_E_PARSE;

    *out = (float)(neg ? -val : val);
    return CFG_OK;
}

int GetBoolValue(const char *section, const char *key, config_file_t *file,
                 bool *out) {
    if (!out) return CFG_E_INVAL;
    const char *v;
    int rc = cfg_find(file, section, key, &v);
    if (rc != CFG_OK) return rc;

    size_t n = cfg_bare_len(v);
    char tmp[8];
    if (n == 0 || n >= sizeof(tmp)) return CFG_E_PARSE;
    for (size_t i = 0; i < n; i++) tmp[i] = v[i];
    tmp[n] = 0;

    if (!strcasecmp(tmp, "true") || !strcmp(tmp, "1") || !strcasecmp(tmp, "yes") ||
        !strcasecmp(tmp, "on")) {
        *out = true;
        return CFG_OK;
    }
    if (!strcasecmp(tmp, "false") || !strcmp(tmp, "0") || !strcasecmp(tmp, "no") ||
        !strcasecmp(tmp, "off")) {
        *out = false;
        return CFG_OK;
    }
    return CFG_E_PARSE;
}