#include "../libc/libc.h"
#include "../libc/string.h"
#include <stdint.h>

// ANSI colors
#define COL_RESET   "\033[0m\b"
#define COL_BOLD    "\033[1m\b"
#define COL_CYAN    "\033[36m\b"
#define COL_YELLOW  "\033[33m\b"
#define COL_GREEN   "\033[32m\b"
#define COL_GRAY    "\033[90m\b"
#define COL_WHITE   "\033[97m\b"

// Partition column widths. Drive names and models get their own lines,
// so their length can never shift these.
#define W_PART      8
#define W_SIZE      7
#define W_FS       10
#define W_SLOT     11

// ── Output helpers ────────────────────────────────────────────────────────

static void print_spaces(int n) {
    while (n-- > 0) printf(" ");
}

// Left-aligned cell, truncated so it never runs into the next column
static void print_cell(const char *s, int width) {
    int i = 0;
    for (; s[i] && i < width - 1; i++) printf("%c", s[i]);
    print_spaces(width - i);
}

static void fmt_size(int mb, char *out, int out_sz) {
    if (mb <= 0)
        snprintf(out, out_sz, "<1M");
    else if (mb < 1024)
        snprintf(out, out_sz, "%dM", mb);
    else if (mb < 1024 * 1024)
        snprintf(out, out_sz, "%d.%dG", mb / 1024, (mb % 1024) * 10 / 1024);
    else
        snprintf(out, out_sz, "%d.%dT", mb / (1024 * 1024),
                 (mb % (1024 * 1024)) / 1024 * 10 / 1024);
}

// ── Key-value parser ──────────────────────────────────────────────────────

static char g_buf[2048];
static int  g_buf_len = 0;

static void kv_load(int fd) {
    g_buf_len = 0;
    char tmp[256];
    ssize_t n;
    while ((n = read(fd, tmp, sizeof(tmp))) > 0) {
        if (g_buf_len + (int)n < (int)sizeof(g_buf)) {
            memcpy(g_buf + g_buf_len, tmp, n);
            g_buf_len += n;
        }
    }
    g_buf[g_buf_len] = '\0';
}

static int kv_get(const char *key, char *out, int out_sz) {
    const char *p = g_buf;
    int klen = strlen(key);
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, key, klen) == 0) {
            const char *q = p + klen;
            // Whole-key match only, so "part1_fs" doesn't hit "part1_fstype"
            if (*q == ' ' || *q == ':' || *q == '\t') {
                while (*q == ' ' || *q == ':' || *q == '\t') q++;
                int i = 0;
                while (*q && *q != '\n' && i < out_sz - 1)
                    out[i++] = *q++;
                while (i > 0 && (out[i-1] == ' ' || out[i-1] == '\r')) i--;
                out[i] = '\0';
                return 1;
            }
        }
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    out[0] = '\0';
    return 0;
}

static int kv_get_int(const char *key) {
    char tmp[32];
    kv_get(key, tmp, sizeof(tmp));
    int v = 0;
    for (int i = 0; tmp[i] >= '0' && tmp[i] <= '9'; i++)
        v = v * 10 + (tmp[i] - '0');
    return v;
}

static int part_present(int p) {
    char key[32];
    snprintf(key, sizeof(key), "part%d_present", p);
    return kv_get_int(key);
}

// ── Rows ──────────────────────────────────────────────────────────────────

static void print_disk(const char *name) {
    char model[48], type[24], serial[24], size[16], backend[32];
    kv_get("model",  model,  sizeof(model));
    kv_get("type",   type,   sizeof(type));
    kv_get("serial", serial, sizeof(serial));
    kv_get("backend", backend, sizeof(backend));
    fmt_size(kv_get_int("capacity_mb"), size, sizeof(size));
    int ro = kv_get_int("read_only");

    printf(COL_BOLD);
    printf(ro ? COL_CYAN : COL_GREEN);
    printf("%s\n" COL_RESET, name);

    if (model[0])
        printf(COL_GRAY "│  " COL_RESET COL_BOLD "%s\n" COL_RESET, model);

    printf(COL_GRAY "│  " COL_RESET "%s", size);
    if (type[0])   printf(" · %s", type);
    printf(ro ? " · ro" : " · rw");
    if (serial[0] && strncmp(serial, "(none)", 6) != 0) printf(" · %s", serial);
    printf("\n");

    printf(COL_GRAY "│  " COL_RESET "backend: %s\n", backend[0] ? backend : "?");
}

static void print_partition(int p, int is_last) {
    char key[32], lba[16], fs[16], fstype[16], size[16];
    char name[16], slot[16];

    snprintf(key, sizeof(key), "part%d_mb",      p); fmt_size(kv_get_int(key), size, sizeof(size));
    snprintf(key, sizeof(key), "part%d_lba",     p); kv_get(key, lba,    sizeof(lba));
    snprintf(key, sizeof(key), "part%d_fs",      p); kv_get(key, fs,     sizeof(fs));
    snprintf(key, sizeof(key), "part%d_fstype",  p); kv_get(key, fstype, sizeof(fstype));
    snprintf(key, sizeof(key), "part%d_mounted", p);
    int mounted = kv_get_int(key);

    if (mounted) {
        snprintf(key, sizeof(key), "part%d_slot", p);
        snprintf(slot, sizeof(slot), "slot %d", kv_get_int(key));
    } else {
        snprintf(slot, sizeof(slot), "unmounted");
    }

    // Use mounted fstype if available, else fall back to the MBR string
    const char *fs_show = (mounted && fstype[0]) ? fstype : fs;

    snprintf(name, sizeof(name), "part%d", p);

    printf(COL_GRAY);
    printf(is_last ? "└─ " : "├─ ");
    printf(COL_RESET COL_YELLOW);
    print_cell(name, W_PART);
    printf(COL_RESET);
    print_cell(size, W_SIZE);
    print_cell(fs_show[0] ? fs_show : "?", W_FS);
    print_cell(slot, W_SLOT);
    printf("LBA %s\n", lba[0] ? lba : "?");
}

// ── Main ──────────────────────────────────────────────────────────────────

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    int dir = opendir("$/dev/");
    if (dir < 0) {
        printf(COL_YELLOW "lsblk: cannot open $/dev/\n" COL_RESET);
        return 1;
    }

    printf("\n");

    char entry[96];
    int  is_dir_flag;
    uint32_t entry_size;
    int  disks = 0, parts = 0;

    while (readdir(dir, entry, sizeof(entry), &is_dir_flag, &entry_size) > 0) {
        if (is_dir_flag) continue;
        if (strncmp(entry, "vDrive", 6) != 0) continue;

        char full[128];
        snprintf(full, sizeof(full), "$/dev/%s", entry);
        int fd = open(full, O_RDONLY, 0);
        if (fd < 0) continue;
        kv_load(fd);
        close(fd);

        if (disks > 0) printf("\n");
        print_disk(entry);
        disks++;

        // Find the last partition first, to close the tree correctly
        int last = 0;
        for (int p = 1; p <= 4; p++)
            if (part_present(p)) last = p;

        if (!last)
            printf(COL_GRAY "└─ no partitions\n" COL_RESET);
        else
            printf(COL_GRAY "│\n" COL_RESET);

        for (int p = 1; p <= last; p++) {
            if (!part_present(p)) continue;
            print_partition(p, p == last);
            parts++;
        }
    }

    closedir(dir);

    if (disks == 0)
        printf(COL_GRAY "(no drives found)\n" COL_RESET);

    printf(COL_GRAY "\n%d disk%s, %d partition%s\n" COL_RESET,
           disks, disks == 1 ? "" : "s", parts, parts == 1 ? "" : "s");

    return 0;
}