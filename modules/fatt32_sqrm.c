// fatt32_sqrm.c - FAT32 SQRM filesystem driver
//
// Ported from src/fs/DOS/FAT32. Built -nostdlib: all kernel services come
// through the SQRM API table. Local helpers mirror ext2_sqrm.c.
//
// Supports: FAT32 BPB parsing, LFN names, cluster-chain reads, and
// multi-level path resolution (needed for the boot marker and module dir).

#include <stdint.h>
#include <stddef.h>

#include "moduos/kernel/sqrm.h"
#include "moduos/fs/fs.h"
#include "moduos/kernel/COM/com.h"

// ---------------------------------------------------------------------------
// Minimal libc replacements.
static void *m_memset(void *dest, int val, size_t len) {
    uint8_t *p = (uint8_t *)dest;
    for (size_t i = 0; i < len; i++) p[i] = (uint8_t)val;
    return dest;
}

static void *m_memcpy(void *dest, const void *src, size_t len) {
    uint8_t *d = (uint8_t *)dest;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < len; i++) d[i] = s[i];
    return dest;
}

static size_t m_strlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static int m_strcmp(const char *a, const char *b) {
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && (*a == *b)) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

static unsigned char m_lower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + 32) : c;
}

static int m_strcasecmp(const char *a, const char *b) {
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && m_lower((unsigned char)*a) == m_lower((unsigned char)*b)) {
        a++; b++;
    }
    return (int)m_lower((unsigned char)*a) - (int)m_lower((unsigned char)*b);
}

static char *m_strncpy(char *dst, const char *src, size_t n) {
    if (!dst || n == 0) return dst;
    size_t i = 0;
    if (src) {
        for (; i + 1 < n && src[i]; i++) dst[i] = src[i];
    }
    dst[i] = 0;
    return dst;
}

static int m_memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}

static uint16_t le16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void u32_to_dec(char *out, size_t out_sz, uint32_t v) {
    if (!out || out_sz == 0) return;
    char tmp[16];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v && n < sizeof(tmp));
    size_t pos = 0;
    while (n && pos + 1 < out_sz) out[pos++] = tmp[--n];
    out[pos] = 0;
}

// ---------------------------------------------------------------------------
static const sqrm_module_desc_t sqrm_module_desc = {
    .abi_version = 1,
    .type = SQRM_TYPE_FS,
    .name = "fatt32",
};

static const sqrm_kernel_api_t *g_api;

#define FAT32_MAX_MOUNTS 8
#define FAT32_MAX_ENTRIES 256
#define FAT32_EOC 0x0FFFFFF8u
#define FAT32_BAD 0x0FFFFFF7u

typedef struct {
    int active;
    int vdrive_id;
    uint32_t partition_lba;
    uint32_t bytes_per_sector;
    uint8_t sectors_per_cluster;
    uint16_t reserved_sectors;
    uint8_t num_fats;
    uint32_t sectors_per_fat;
    uint32_t root_cluster;
    uint32_t total_sectors;
    uint32_t first_data_sector;
    uint32_t cluster_count;
} fatt32_mount_t;

typedef struct {
    char name[260];
    uint32_t size;
    uint32_t cluster;
    uint8_t is_directory;
} fatt32_ent_t;

typedef struct {
    fatt32_ent_t entries[FAT32_MAX_ENTRIES];
    int total;
    int pos;
} fatt32_dir_ctx_t;

static fatt32_mount_t g_mounts[FAT32_MAX_MOUNTS];
static int g_initialized = 0;

static void fat_init_once(void) {
    if (g_initialized) return;
    m_memset(g_mounts, 0, sizeof(g_mounts));
    g_initialized = 1;
}

static int fat_alloc_handle(void) {
    fat_init_once();
    for (int i = 0; i < FAT32_MAX_MOUNTS; i++) {
        if (!g_mounts[i].active) return i;
    }
    return -1;
}

static int fat_valid_handle(int h) {
    return h >= 0 && h < FAT32_MAX_MOUNTS && g_mounts[h].active;
}

// ---------------------------------------------------------------------------
static uint32_t dev_sector_size(int vdrive_id) {
    blockdev_handle_t h = 0;
    blockdev_info_t info;
    if (g_api->block_get_handle_for_vdrive(vdrive_id, &h) != 0 || !h) return 512;
    if (!g_api->block_get_info || g_api->block_get_info(h, &info) != 0) return 512;
    return info.sector_size ? info.sector_size : 512;
}

// Read an arbitrary byte range. Devices may expose 2048-byte sectors, so an
// unaligned window is served from an aligned superset.
static int fat_read_bytes(int vdrive_id, uint64_t byte_off, void *out,
                          size_t sz) {
    blockdev_handle_t h = 0;
    if (g_api->block_get_handle_for_vdrive(vdrive_id, &h) != 0 || !h) return -1;

    uint32_t ss = dev_sector_size(vdrive_id);
    uint64_t start = byte_off / ss;
    uint64_t end = (byte_off + sz + ss - 1) / ss;
    uint32_t count = (uint32_t)(end - start);
    size_t need = (size_t)count * ss;

    /*
     * Static scratch buffer to avoid kmalloc/kfree per call on the hot path.
     * FAT32 directory scanning and file reads are sequential, single-threaded.
     * Large unaligned reads fall back to kmalloc.
     */
    static uint8_t fat_scratch[4096] __attribute__((aligned(4096)));
    uint8_t *tmp = fat_scratch;
    if (need > sizeof(fat_scratch)) {
        tmp = (uint8_t *)g_api->kmalloc(need);
        if (!tmp) return -1;
        if (g_api->block_read(h, start, count, tmp, need) != 0) {
            g_api->kfree(tmp);
            return -1;
        }
        m_memcpy(out, tmp + (byte_off - start * ss), sz);
        g_api->kfree(tmp);
        return 0;
    }
    if (g_api->block_read(h, start, count, tmp, need) != 0) return -1;
    m_memcpy(out, tmp + (byte_off - start * ss), sz);
    return 0;
}

// Write an arbitrary byte range. Aligned writes go straight to the device;
// partial-sector writes are merged with the surrounding sectors.
static int fat_write_bytes(int vdrive_id, uint64_t byte_off, const void *in,
                           size_t sz) {
    blockdev_handle_t h = 0;
    if (g_api->block_get_handle_for_vdrive(vdrive_id, &h) != 0 || !h) return -1;

    uint32_t ss = dev_sector_size(vdrive_id);
    if ((byte_off % ss) == 0 && (sz % ss) == 0) {
        return g_api->block_write(h, byte_off / ss, (uint32_t)(sz / ss), in,
                                  sz);
    }

    uint64_t start = byte_off / ss;
    uint64_t end = (byte_off + sz + ss - 1) / ss;
    uint32_t count = (uint32_t)(end - start);
    size_t need = (size_t)count * ss;

    uint8_t *tmp = (uint8_t *)g_api->kmalloc(need);
    if (!tmp) return -1;
    if (g_api->block_read(h, start, count, tmp, need) != 0) {
        g_api->kfree(tmp);
        return -1;
    }
    m_memcpy(tmp + (byte_off - start * ss), in, sz);
    int rc = g_api->block_write(h, start, count, tmp, need);
    g_api->kfree(tmp);
    return rc;
}

// Parse the BPB at sector 0. Returns 0 if it looks like FAT32.
static int fat_parse_bpb(int vdrive_id, uint32_t partition_lba,
                         fatt32_mount_t *out) {
    uint8_t sec[512];
    if (fat_read_bytes(vdrive_id, (uint64_t)partition_lba * 512u, sec,
                       sizeof(sec)) != 0) {
        return -1;
    }

    uint16_t bs = le16(sec + 11);
    uint8_t spc = sec[13];
    uint16_t rsvd = le16(sec + 14);
    uint8_t nfats = sec[16];
    uint16_t root_entries = le16(sec + 17);
    uint16_t tot16 = le16(sec + 19);
    uint16_t fatsz16 = le16(sec + 22);
    uint32_t tot32 = le32(sec + 32);
    uint32_t fatsz32 = le32(sec + 36);
    uint32_t root_cluster = le32(sec + 44);

    if (bs != 512 || spc == 0 || (spc & (spc - 1)) != 0) return -2;
    if (rsvd == 0 || nfats == 0 || nfats > 2) return -3;
    if (fatsz16 != 0 || root_entries != 0 || tot16 != 0) return -4;
    if (fatsz32 == 0 || tot32 == 0) return -5;
    if (root_cluster < 2) return -6;

    uint32_t first_data = (uint32_t)rsvd + (uint32_t)nfats * fatsz32;
    if (first_data >= tot32) return -7;
    uint32_t clusters = (tot32 - first_data) / spc;
    if (clusters == 0) return -8;

    m_memset(out, 0, sizeof(*out));
    out->vdrive_id = vdrive_id;
    out->partition_lba = partition_lba;
    out->bytes_per_sector = bs;
    out->sectors_per_cluster = spc;
    out->reserved_sectors = rsvd;
    out->num_fats = nfats;
    out->sectors_per_fat = fatsz32;
    out->root_cluster = root_cluster;
    out->total_sectors = tot32;
    out->first_data_sector = first_data;
    out->cluster_count = clusters;
    return 0;
}

// ---------------------------------------------------------------------------
static int fat_read_cluster(const fatt32_mount_t *m, uint32_t cluster,
                            void *buf) {
    if (cluster < 2) return -1;
    uint64_t byte_off = (uint64_t)m->partition_lba * 512u +
                        (uint64_t)m->first_data_sector * m->bytes_per_sector +
                        (uint64_t)(cluster - 2) * m->sectors_per_cluster *
                            m->bytes_per_sector;
    size_t sz = (size_t)m->sectors_per_cluster * m->bytes_per_sector;
    return fat_read_bytes(m->vdrive_id, byte_off, buf, sz);
}

// Returns next cluster, or 0xFFFFFFFF for end-of-chain, 0xFFFFFFFE for bad.
static int fat_next_cluster(const fatt32_mount_t *m, uint32_t cluster,
                            uint32_t *next) {
    uint64_t byte_off = (uint64_t)m->partition_lba * 512u +
                        (uint64_t)m->reserved_sectors * m->bytes_per_sector +
                        (uint64_t)cluster * 4u;

    uint8_t ent[4];
    if (fat_read_bytes(m->vdrive_id, byte_off, ent, sizeof(ent)) != 0) return -1;

    uint32_t v = le32(ent) & 0x0FFFFFFFu;
    if (v >= FAT32_EOC) *next = 0xFFFFFFFFu;
    else if (v == FAT32_BAD) *next = 0xFFFFFFFEu;
    else *next = v;
    return 0;
}

// ---------------------------------------------------------------------------
// Directory scanning with LFN support.
static void fat_short_name(const uint8_t *de, char *out, size_t out_sz) {
    size_t n = 0;
    for (int i = 0; i < 8 && de[i] != ' ' && n + 1 < out_sz; i++)
        out[n++] = (char)de[i];
    if (de[8] != ' ' && n + 1 < out_sz) {
        out[n++] = '.';
        for (int i = 8; i < 11 && de[i] != ' ' && n + 1 < out_sz; i++)
            out[n++] = (char)de[i];
    }
    out[n] = 0;
}

// Iterate one directory cluster-chain. For each valid entry, call the callback
// with its resolved (LFN or 8.3) name and metadata. Callback returns non-zero
// to stop iteration and that value is returned.
typedef int (*fat_dir_cb_t)(void *ctx, const char *name, uint32_t cluster,
                            uint32_t size, uint8_t attr);

static int fat_walk_dir(const fatt32_mount_t *m, uint32_t dir_cluster,
                        fat_dir_cb_t cb, void *ctx) {
    uint32_t cluster_size = (uint32_t)m->sectors_per_cluster *
                            m->bytes_per_sector;
    uint8_t *buf = (uint8_t *)g_api->kmalloc(cluster_size);
    if (!buf) return -1;

    char lfn[260];
    int lfn_valid = 0;
    uint32_t lfn_end = 0;

    uint32_t cluster = dir_cluster;
    uint32_t guard = m->cluster_count + 1;
    int result = 0;

    while (cluster >= 2 && cluster < FAT32_EOC && guard--) {
        if (fat_read_cluster(m, cluster, buf) != 0) { result = -2; break; }

        for (uint32_t off = 0; off + 32 <= cluster_size; off += 32) {
            const uint8_t *de = buf + off;
            if (de[0] == 0x00) { result = 0; goto done; }
            if (de[0] == 0xE5) { lfn_valid = 0; lfn_end = 0; continue; }

            uint8_t attr = de[11];
            if (attr == 0x0F) {
                uint8_t seq = de[0];
                if (seq & 0x40) {
                    lfn_valid = 1;
                    lfn_end = 0;
                    m_memset(lfn, 0, sizeof(lfn));
                }
                uint32_t order = seq & 0x1F;
                if (lfn_valid && order >= 1 && order <= 20) {
                    static const int u16off[13] = {
                        1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
                    };
                    uint32_t base = (order - 1) * 13;
                    for (int i = 0; i < 13; i++) {
                        uint16_t c = le16(de + u16off[i]);
                        if (c == 0 || c == 0xFFFF) continue;
                        uint32_t pos = base + (uint32_t)i;
                        if (pos + 1 < sizeof(lfn)) {
                            lfn[pos] = (char)(c < 128 ? c : '?');
                        }
                    }
                    if (base + 13 > lfn_end) lfn_end = base + 13;
                }
                continue;
            }

            if (attr & 0x08) { lfn_valid = 0; continue; } // volume label

            char name[260];
            if (lfn_valid && lfn_end > 0) {
                if (lfn_end >= sizeof(lfn)) lfn_end = sizeof(lfn) - 1;
                lfn[lfn_end] = 0;
                m_strncpy(name, lfn, sizeof(name));
            } else {
                fat_short_name(de, name, sizeof(name));
            }
            lfn_valid = 0;
            lfn_end = 0;

            if (name[0] == 0) continue;
            if (name[0] == '.' && (name[1] == 0 ||
                                   (name[1] == '.' && name[2] == 0))) {
                continue;
            }

            uint32_t cl = (uint32_t)le16(de + 26) |
                          ((uint32_t)le16(de + 20) << 16);
            uint32_t sz = le32(de + 28);

            int r = cb(ctx, name, cl, sz, attr);
            if (r != 0) { result = r; goto done; }
        }

        uint32_t next = 0;
        if (fat_next_cluster(m, cluster, &next) != 0) { result = -3; break; }
        if (next == 0xFFFFFFFFu || next == 0xFFFFFFFEu) break;
        cluster = next;
    }

done:
    g_api->kfree(buf);
    return result;
}

// Callback state for finding one entry.
typedef struct {
    const char *want;
    uint32_t out_cluster;
    uint32_t out_size;
    uint8_t out_attr;
    int found;
} fat_find_ctx_t;

static int fat_find_cb(void *vctx, const char *name, uint32_t cluster,
                       uint32_t size, uint8_t attr) {
    fat_find_ctx_t *c = (fat_find_ctx_t *)vctx;
    if (m_strcasecmp(name, c->want) == 0) {
        c->out_cluster = cluster;
        c->out_size = size;
        c->out_attr = attr;
        c->found = 1;
        return 1;
    }
    return 0;
}

// Resolve a path to an entry. For "/" returns the root directory.
static int fat_resolve(const fatt32_mount_t *m, const char *path,
                       fatt32_ent_t *out) {
    if (!path || !out) return -1;

    uint32_t dir = m->root_cluster;
    if (path[0] == 0 || (path[0] == '/' && path[1] == 0)) {
        m_memset(out, 0, sizeof(*out));
        m_strncpy(out->name, "/", sizeof(out->name));
        out->cluster = m->root_cluster;
        out->is_directory = 1;
        return 0;
    }

    const char *p = path;
    if (*p == '/') p++;

    char comp[260];
    fatt32_ent_t cur;
    int have = 0;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;

        size_t n = 0;
        while (p[n] && p[n] != '/') {
            if (n + 1 >= sizeof(comp)) return -2;
            comp[n] = p[n];
            n++;
        }
        comp[n] = 0;

        fat_find_ctx_t c;
        m_memset(&c, 0, sizeof(c));
        c.want = comp;
        int r = fat_walk_dir(m, dir, fat_find_cb, &c);
        if (r < 0) return -3;
        if (!c.found) return -4;

        m_memset(&cur, 0, sizeof(cur));
        m_strncpy(cur.name, comp, sizeof(cur.name));
        cur.cluster = c.out_cluster;
        cur.size = c.out_size;
        cur.is_directory = (c.out_attr & 0x10) ? 1 : 0;
        have = 1;

        p += n;
        if (*p == 0) { *out = cur; return 0; }
        if (!cur.is_directory) return -5; // non-dir in middle of path
        dir = cur.cluster;
    }

    if (have) { *out = cur; return 0; } // trailing slash

    m_memset(out, 0, sizeof(*out));
    m_strncpy(out->name, "/", sizeof(out->name));
    out->cluster = m->root_cluster;
    out->is_directory = 1;
    return 0;
}

// Callback state for listing.
typedef struct {
    fatt32_dir_ctx_t *ctx;
    int max;
} fat_list_ctx_t;

static int fat_list_cb(void *vctx, const char *name, uint32_t cluster,
                       uint32_t size, uint8_t attr) {
    fat_list_ctx_t *l = (fat_list_ctx_t *)vctx;
    if (l->ctx->total >= l->max) return 1;
    fatt32_ent_t *e = &l->ctx->entries[l->ctx->total++];
    m_memset(e, 0, sizeof(*e));
    m_strncpy(e->name, name, sizeof(e->name));
    e->cluster = cluster;
    e->size = size;
    e->is_directory = (attr & 0x10) ? 1 : 0;
    return 0;
}

// ---------------------------------------------------------------------------
// Write path. Mirrors src/fs/DOS/FAT32: whole-file overwrite semantics, 8.3
// short names with LFN entries, and cluster allocation through the FAT.
static uint32_t fat_cluster_size(const fatt32_mount_t *m) {
    return (uint32_t)m->sectors_per_cluster * m->bytes_per_sector;
}

static uint64_t fat_cluster_byte(const fatt32_mount_t *m, uint32_t cluster) {
    return (uint64_t)m->partition_lba * 512u +
           (uint64_t)m->first_data_sector * m->bytes_per_sector +
           (uint64_t)(cluster - 2) * m->sectors_per_cluster *
               m->bytes_per_sector;
}

static int fat_write_cluster(const fatt32_mount_t *m, uint32_t cluster,
                             const void *buf) {
    if (cluster < 2) return -1;
    return fat_write_bytes(m->vdrive_id, fat_cluster_byte(m, cluster), buf,
                           fat_cluster_size(m));
}

static int fat_get_fat_entry(const fatt32_mount_t *m, uint32_t cluster,
                             uint32_t *out) {
    uint64_t byte_off = (uint64_t)m->partition_lba * 512u +
                        (uint64_t)m->reserved_sectors * m->bytes_per_sector +
                        (uint64_t)cluster * 4u;
    uint8_t ent[4];
    if (fat_read_bytes(m->vdrive_id, byte_off, ent, sizeof(ent)) != 0)
        return -1;
    *out = le32(ent) & 0x0FFFFFFFu;
    return 0;
}

static int fat_set_fat_entry(const fatt32_mount_t *m, uint32_t cluster,
                             uint32_t value) {
    value &= 0x0FFFFFFFu;
    uint8_t ent[4] = {(uint8_t)(value & 0xFF), (uint8_t)((value >> 8) & 0xFF),
                      (uint8_t)((value >> 16) & 0xFF),
                      (uint8_t)((value >> 24) & 0xFF)};
    uint64_t fat_base = (uint64_t)m->partition_lba * 512u +
                        (uint64_t)m->reserved_sectors * m->bytes_per_sector;
    for (uint32_t f = 0; f < m->num_fats; f++) {
        uint64_t off = fat_base +
                       (uint64_t)f * m->sectors_per_fat * m->bytes_per_sector +
                       (uint64_t)cluster * 4u;
        if (fat_write_bytes(m->vdrive_id, off, ent, sizeof(ent)) != 0)
            return -1;
    }
    return 0;
}

static int fat_zero_cluster(const fatt32_mount_t *m, uint32_t cluster) {
    uint32_t cs = fat_cluster_size(m);
    uint8_t *buf = (uint8_t *)g_api->kmalloc(cs);
    if (!buf) return -1;
    m_memset(buf, 0, cs);
    int rc = fat_write_cluster(m, cluster, buf);
    g_api->kfree(buf);
    return rc;
}

static int fat_alloc_cluster(const fatt32_mount_t *m, uint32_t *out) {
    uint32_t limit = m->cluster_count + 2u;
    for (uint32_t c = 2; c < limit; c++) {
        uint32_t v = 0;
        if (fat_get_fat_entry(m, c, &v) != 0) return -1;
        if (v == 0) {
            if (fat_set_fat_entry(m, c, 0x0FFFFFFFu) != 0) return -2;
            *out = c;
            return 0;
        }
    }
    return -3;
}

static int fat_free_chain(const fatt32_mount_t *m, uint32_t first) {
    uint32_t c = first;
    uint32_t guard = m->cluster_count + 2u;
    while (c >= 2 && c < FAT32_EOC && guard--) {
        uint32_t next = 0;
        if (fat_get_fat_entry(m, c, &next) != 0) return -1;
        if (fat_set_fat_entry(m, c, 0) != 0) return -2;
        if (next >= FAT32_EOC || next == c) break;
        c = next;
    }
    return 0;
}

static int fat_alloc_chain(const fatt32_mount_t *m, uint32_t count,
                           uint32_t *out_first) {
    uint32_t first = 0;
    uint32_t prev = 0;
    *out_first = 0;

    for (uint32_t i = 0; i < count; i++) {
        uint32_t c = 0;
        if (fat_alloc_cluster(m, &c) != 0) {
            if (first) (void)fat_free_chain(m, first);
            return -1;
        }
        if (prev) (void)fat_set_fat_entry(m, prev, c);
        else first = c;
        prev = c;
        (void)fat_zero_cluster(m, c);
    }

    *out_first = first;
    return 0;
}

// Build an uppercase 8.3 candidate. suffix > 0 appends ~N for uniqueness.
static int fat_make_short_name(const char *name, int suffix,
                               uint8_t out11[11]) {
    if (!name || !name[0]) return -1;

    const char *dot = NULL;
    for (const char *p = name; *p; p++)
        if (*p == '.') dot = p;

    char base[9];
    char ext[4];
    m_memset(base, 0, sizeof(base));
    m_memset(ext, 0, sizeof(ext));

    int bi = 0;
    for (const char *p = name; *p && p != dot; p++) {
        char c = *p;
        if (c == ' ' || c == '\t') continue;
        if (c == '/' || c == '\\') return -1;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            c = '_';
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (bi < 8) base[bi++] = c;
    }
    if (bi == 0) return -1;

    if (dot && dot[1]) {
        int ei = 0;
        for (const char *p = dot + 1; *p && ei < 3; p++) {
            char c = *p;
            if (c == ' ' || c == '\t') continue;
            if (c == '/' || c == '\\') return -1;
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-'))
                c = '_';
            if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            ext[ei++] = c;
        }
    }

    char final_base[8];
    m_memset(final_base, ' ', sizeof(final_base));

    if (suffix <= 0) {
        for (int i = 0; i < 8; i++)
            final_base[i] = base[i] ? base[i] : ' ';
    } else {
        char sufbuf[8];
        u32_to_dec(sufbuf, sizeof(sufbuf), (uint32_t)suffix);
        int suflen = (int)m_strlen(sufbuf);
        if (suflen <= 0) suflen = 1;
        int keep = 8 - (1 + suflen);
        if (keep < 1) keep = 1;
        for (int i = 0; i < keep; i++)
            final_base[i] = base[i] ? base[i] : ' ';
        final_base[keep] = '~';
        for (int i = 0; i < suflen && keep + 1 + i < 8; i++)
            final_base[keep + 1 + i] = sufbuf[i];
    }

    for (int i = 0; i < 8; i++) out11[i] = (uint8_t)final_base[i];
    for (int i = 0; i < 3; i++)
        out11[8 + i] = (uint8_t)(ext[i] ? ext[i] : ' ');
    return 0;
}

static uint8_t fat_lfn_checksum(const uint8_t s11[11]) {
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++)
        sum = (uint8_t)(((sum & 1u) << 7) + (sum >> 1) + s11[i]);
    return sum;
}

static int fat_short_exists(const fatt32_mount_t *m, uint32_t dir_cluster,
                            const uint8_t s11[11]) {
    uint32_t cs = fat_cluster_size(m);
    uint8_t *buf = (uint8_t *)g_api->kmalloc(cs);
    if (!buf) return 0;

    uint32_t c = dir_cluster;
    uint32_t guard = m->cluster_count + 2u;
    int found = 0;

    while (c >= 2 && c < FAT32_EOC && guard--) {
        if (fat_read_cluster(m, c, buf) != 0) break;
        for (uint32_t off = 0; off + 32 <= cs; off += 32) {
            const uint8_t *de = buf + off;
            if (de[0] == 0x00) goto done;
            if (de[0] == 0xE5) continue;
            if ((de[11] & 0x0F) == 0x0F) continue;
            if (m_memcmp(de, s11, 11) == 0) { found = 1; goto done; }
        }
        uint32_t next = 0;
        if (fat_get_fat_entry(m, c, &next) != 0) break;
        if (next >= FAT32_EOC || next == c) break;
        c = next;
    }

done:
    g_api->kfree(buf);
    return found;
}

// Locate the short entry for `leaf`, returning its cluster and slot index.
static int fat_find_slot(const fatt32_mount_t *m, uint32_t dir_cluster,
                         const char *leaf, uint32_t *out_cluster,
                         uint32_t *out_index) {
    uint32_t cs = fat_cluster_size(m);
    uint8_t *buf = (uint8_t *)g_api->kmalloc(cs);
    if (!buf) return -1;

    char lfn[260];
    int lfn_valid = 0;
    uint32_t lfn_end = 0;

    uint32_t c = dir_cluster;
    uint32_t guard = m->cluster_count + 2u;
    int rc = -3;

    while (c >= 2 && c < FAT32_EOC && guard--) {
        if (fat_read_cluster(m, c, buf) != 0) { rc = -2; break; }

        for (uint32_t off = 0; off + 32 <= cs; off += 32) {
            const uint8_t *de = buf + off;
            if (de[0] == 0x00) { rc = -3; goto done; }
            if (de[0] == 0xE5) { lfn_valid = 0; lfn_end = 0; continue; }

            uint8_t attr = de[11];
            if (attr == 0x0F) {
                uint8_t seq = de[0];
                if (seq & 0x40) {
                    lfn_valid = 1;
                    lfn_end = 0;
                    m_memset(lfn, 0, sizeof(lfn));
                }
                uint32_t order = seq & 0x1F;
                if (lfn_valid && order >= 1 && order <= 20) {
                    static const int u16off[13] = {1,  3,  5,  7,  9,  14, 16,
                                                   18, 20, 22, 24, 28, 30};
                    uint32_t base = (order - 1) * 13;
                    for (int i = 0; i < 13; i++) {
                        uint16_t ch = le16(de + u16off[i]);
                        if (ch == 0 || ch == 0xFFFF) continue;
                        uint32_t pos = base + (uint32_t)i;
                        if (pos + 1 < sizeof(lfn))
                            lfn[pos] = (char)(ch < 128 ? ch : '?');
                    }
                    if (base + 13 > lfn_end) lfn_end = base + 13;
                }
                continue;
            }

            if (attr & 0x08) { lfn_valid = 0; continue; }

            char nm[260];
            if (lfn_valid && lfn_end > 0) {
                if (lfn_end >= sizeof(lfn)) lfn_end = sizeof(lfn) - 1;
                lfn[lfn_end] = 0;
                m_strncpy(nm, lfn, sizeof(nm));
            } else {
                fat_short_name(de, nm, sizeof(nm));
            }
            lfn_valid = 0;
            lfn_end = 0;

            if (nm[0] == 0) continue;
            if (nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0)))
                continue;

            if (m_strcasecmp(nm, leaf) == 0) {
                *out_cluster = c;
                *out_index = off / 32;
                rc = 0;
                goto done;
            }
        }

        uint32_t next = 0;
        if (fat_get_fat_entry(m, c, &next) != 0) { rc = -2; break; }
        if (next >= FAT32_EOC || next == c) { rc = -3; break; }
        c = next;
    }

done:
    g_api->kfree(buf);
    return rc;
}

// Find `needed` consecutive free slots; extend the directory if required.
static int fat_find_free_run(const fatt32_mount_t *m, uint32_t dir_cluster,
                             uint32_t needed, uint32_t *out_cluster,
                             uint32_t *out_index) {
    uint32_t cs = fat_cluster_size(m);
    uint8_t *buf = (uint8_t *)g_api->kmalloc(cs);
    if (!buf) return -1;

    uint32_t c = dir_cluster;
    uint32_t prev = 0;
    uint32_t guard = m->cluster_count + 2u;

    while (c >= 2 && c < FAT32_EOC && guard--) {
        if (fat_read_cluster(m, c, buf) != 0) {
            g_api->kfree(buf);
            return -2;
        }

        uint32_t run = 0;
        uint32_t run_start = 0;
        for (uint32_t i = 0; i + 32 <= cs; i += 32) {
            uint8_t first = buf[i];
            if (first == 0x00 || first == 0xE5) {
                if (run == 0) run_start = i / 32;
                run++;
                if (run >= needed) {
                    *out_cluster = c;
                    *out_index = run_start;
                    g_api->kfree(buf);
                    return 0;
                }
            } else {
                run = 0;
            }
        }

        prev = c;
        uint32_t next = 0;
        if (fat_get_fat_entry(m, c, &next) != 0) break;
        if (next >= FAT32_EOC || next == c) break;
        c = next;
    }

    g_api->kfree(buf);

    // Directory chain is full: append one cluster.
    uint32_t nc = 0;
    if (fat_alloc_cluster(m, &nc) != 0) return -3;
    if (prev) (void)fat_set_fat_entry(m, prev, nc);
    (void)fat_zero_cluster(m, nc);
    *out_cluster = nc;
    *out_index = 0;
    return 0;
}

static int fat_split_path(const char *path, char *parent, size_t parent_sz,
                          const char **out_leaf) {
    if (!path || !parent || parent_sz == 0 || !out_leaf) return -1;
    const char *leaf = path;
    const char *last = NULL;
    for (const char *p = path; *p; p++)
        if (*p == '/') last = p;

    if (last) {
        size_t n = (size_t)(last - path);
        if (n == 0) {
            m_strncpy(parent, "/", parent_sz);
        } else {
            if (n >= parent_sz) n = parent_sz - 1;
            m_memcpy(parent, path, n);
            parent[n] = 0;
        }
        leaf = last + 1;
    } else {
        m_strncpy(parent, "/", parent_sz);
    }

    if (!leaf || !leaf[0]) return -2;
    *out_leaf = leaf;
    return 0;
}

static int fat_parent_cluster(const fatt32_mount_t *m, const char *parent,
                              uint32_t *out) {
    if (parent[0] == '/' && parent[1] == 0) {
        *out = m->root_cluster;
        return 0;
    }
    fatt32_ent_t de;
    if (fat_resolve(m, parent, &de) != 0) return -1;
    if (!de.is_directory) return -2;
    *out = de.cluster;
    return 0;
}

// Write an LFN run plus the 8.3 short entry into a directory.
static int fat_write_entry_set(const fatt32_mount_t *m, uint32_t dir_cluster,
                               const char *leaf, uint32_t first_cluster,
                               uint32_t size, uint8_t attr) {
    uint8_t s11[11];
    int ok = -1;
    for (int suffix = 0; suffix < 10000; suffix++) {
        if (fat_make_short_name(leaf, suffix, s11) != 0) continue;
        if (!fat_short_exists(m, dir_cluster, s11)) { ok = 0; break; }
    }
    if (ok != 0) return -1;

    size_t namelen = m_strlen(leaf);
    if (namelen > 255) namelen = 255;
    uint32_t lfn_count = (uint32_t)((namelen + 12) / 13);
    uint32_t needed = lfn_count + 1;

    uint32_t tcl = 0;
    uint32_t tidx = 0;
    if (fat_find_free_run(m, dir_cluster, needed, &tcl, &tidx) != 0) return -2;

    uint32_t cs = fat_cluster_size(m);
    uint8_t *buf = (uint8_t *)g_api->kmalloc(cs);
    if (!buf) return -3;
    if (fat_read_cluster(m, tcl, buf) != 0) {
        g_api->kfree(buf);
        return -4;
    }

    uint8_t cks = fat_lfn_checksum(s11);
    for (uint32_t e = 0; e < lfn_count; e++) {
        uint32_t part = lfn_count - e;
        uint8_t *l = buf + (tidx + e) * 32;
        m_memset(l, 0, 32);
        l[0] = (uint8_t)(part | ((part == lfn_count) ? 0x40u : 0u));
        l[11] = 0x0F;
        l[13] = cks;
        for (int i = 0; i < 13; i++) {
            size_t idx = (size_t)(part - 1) * 13 + (size_t)i;
            uint16_t wc;
            if (idx < namelen) wc = (uint16_t)(uint8_t)leaf[idx];
            else if (idx == namelen) wc = 0x0000;
            else wc = 0xFFFF;
            uint32_t off;
            if (i < 5) off = 1 + (uint32_t)i * 2;
            else if (i < 11) off = 14 + (uint32_t)(i - 5) * 2;
            else off = 28 + (uint32_t)(i - 11) * 2;
            l[off] = (uint8_t)(wc & 0xFF);
            l[off + 1] = (uint8_t)(wc >> 8);
        }
    }

    uint8_t *se = buf + (tidx + lfn_count) * 32;
    m_memset(se, 0, 32);
    m_memcpy(se, s11, 11);
    se[11] = attr;
    se[20] = (uint8_t)((first_cluster >> 16) & 0xFF);
    se[21] = (uint8_t)((first_cluster >> 24) & 0xFF);
    se[26] = (uint8_t)(first_cluster & 0xFF);
    se[27] = (uint8_t)((first_cluster >> 8) & 0xFF);
    se[28] = (uint8_t)(size & 0xFF);
    se[29] = (uint8_t)((size >> 8) & 0xFF);
    se[30] = (uint8_t)((size >> 16) & 0xFF);
    se[31] = (uint8_t)((size >> 24) & 0xFF);

    int rc = fat_write_cluster(m, tcl, buf);
    g_api->kfree(buf);
    return rc;
}

static int fat_update_entry(const fatt32_mount_t *m, const char *path,
                            uint32_t first_cluster, uint32_t size) {
    char parent[256];
    const char *leaf = NULL;
    if (fat_split_path(path, parent, sizeof(parent), &leaf) != 0) return -1;

    uint32_t dir = 0;
    if (fat_parent_cluster(m, parent, &dir) != 0) return -2;

    uint32_t tcl = 0;
    uint32_t tidx = 0;
    if (fat_find_slot(m, dir, leaf, &tcl, &tidx) != 0) return -3;

    uint32_t cs = fat_cluster_size(m);
    uint8_t *buf = (uint8_t *)g_api->kmalloc(cs);
    if (!buf) return -4;
    if (fat_read_cluster(m, tcl, buf) != 0) {
        g_api->kfree(buf);
        return -5;
    }

    uint8_t *se = buf + tidx * 32;
    se[20] = (uint8_t)((first_cluster >> 16) & 0xFF);
    se[21] = (uint8_t)((first_cluster >> 24) & 0xFF);
    se[26] = (uint8_t)(first_cluster & 0xFF);
    se[27] = (uint8_t)((first_cluster >> 8) & 0xFF);
    se[28] = (uint8_t)(size & 0xFF);
    se[29] = (uint8_t)((size >> 8) & 0xFF);
    se[30] = (uint8_t)((size >> 16) & 0xFF);
    se[31] = (uint8_t)((size >> 24) & 0xFF);

    int rc = fat_write_cluster(m, tcl, buf);
    g_api->kfree(buf);
    return rc;
}

static int fat_chain_len(const fatt32_mount_t *m, uint32_t first,
                         uint32_t *out_len, uint32_t *out_tail) {
    *out_len = 0;
    *out_tail = 0;
    if (first < 2 || first >= FAT32_EOC) return 0;

    uint32_t c = first;
    uint32_t n = 0;
    uint32_t tail = 0;
    uint32_t guard = m->cluster_count + 2u;
    while (c >= 2 && c < FAT32_EOC && guard--) {
        n++;
        tail = c;
        uint32_t next = 0;
        if (fat_get_fat_entry(m, c, &next) != 0) return -1;
        if (next < 2 || next >= FAT32_EOC || next == c) break;
        c = next;
    }
    *out_len = n;
    *out_tail = tail;
    return 0;
}

static int fat_write_file_impl(const fatt32_mount_t *m, const char *path,
                               const void *data, size_t size, size_t offset,
                               int truncate) {
    if (!m || !path || (!data && size != 0)) return -1;
    uint32_t cs = fat_cluster_size(m);
    if (!cs) return -2;
    if (offset > 0xFFFFFFFFu || size > (size_t)(0xFFFFFFFFu - offset))
        return -1; // FAT directory entry size is 32-bit

    fatt32_ent_t fe;
    int have = (fat_resolve(m, path, &fe) == 0);
    if (have && fe.is_directory) return -3;

    uint32_t old_size = have ? fe.size : 0;
    uint32_t first = have ? fe.cluster : 0;
    if (have && truncate) {
        if (first >= 2) (void)fat_free_chain(m, first);
        first = 0;
        old_size = 0;
    }
    if (first < 2 || first >= FAT32_EOC) first = 0;

    uint64_t end_off = (uint64_t)offset + (uint64_t)size;
    uint64_t new_size64 = old_size;
    if (size > 0 && end_off > new_size64) new_size64 = end_off;
    if (new_size64 > 0xFFFFFFFFu) return -1;
    uint32_t new_size = (uint32_t)new_size64;
    uint32_t need = new_size
                        ? (uint32_t)((new_size64 + cs - 1) / cs)
                        : 0;

    char parent[256];
    const char *leaf = NULL;
    uint32_t dir = 0;
    if (!have) {
        if (fat_split_path(path, parent, sizeof(parent), &leaf) != 0)
            return -5;
        if (fat_parent_cluster(m, parent, &dir) != 0) return -6;
    }

    if (first) {
        uint32_t have_len = 0;
        uint32_t tail = 0;
        if (fat_chain_len(m, first, &have_len, &tail) != 0) return -4;
        if (have_len < need) {
            uint32_t add_first = 0;
            if (fat_alloc_chain(m, need - have_len, &add_first) != 0)
                return -4;
            if (fat_set_fat_entry(m, tail, add_first) != 0) {
                (void)fat_free_chain(m, add_first);
                return -11;
            }
        }
    } else if (need > 0) {
        if (fat_alloc_chain(m, need, &first) != 0) return -4;
    }

    if (!have) {
        if (fat_write_entry_set(m, dir, leaf, first, new_size, 0x20) != 0) {
            if (first) (void)fat_free_chain(m, first);
            return -7;
        }
    } else {
        if (fat_update_entry(m, path, first, new_size) != 0) return -8;
    }

    if (size == 0) return 0;

    uint8_t *buf = (uint8_t *)g_api->kmalloc(cs);
    if (!buf) return -9;

    uint64_t start_idx = (uint64_t)offset / cs;
    uint32_t c = first;
    for (uint64_t i = 0; i < start_idx; i++) {
        uint32_t next = 0;
        if (c < 2 || c >= FAT32_EOC) { g_api->kfree(buf); return -12; }
        if (fat_get_fat_entry(m, c, &next) != 0) {
            g_api->kfree(buf);
            return -13;
        }
        if (next < 2 || next >= FAT32_EOC) { g_api->kfree(buf); return -12; }
        c = next;
    }

    size_t done = 0;
    size_t boff = (size_t)((uint64_t)offset % cs);
    uint32_t guard = m->cluster_count + 2u;
    while (done < size && guard--) {
        if (c < 2 || c >= FAT32_EOC) { g_api->kfree(buf); return -12; }
        if (fat_read_cluster(m, c, buf) != 0) {
            g_api->kfree(buf);
            return -14;
        }
        size_t chunk = cs - boff;
        if (chunk > size - done) chunk = size - done;
        m_memcpy(buf + boff, (const uint8_t *)data + done, chunk);
        if (fat_write_cluster(m, c, buf) != 0) {
            g_api->kfree(buf);
            return -15;
        }
        done += chunk;
        boff = 0;

        if (done >= size) break;
        uint32_t next = 0;
        if (fat_get_fat_entry(m, c, &next) != 0) {
            g_api->kfree(buf);
            return -16;
        }
        if (next < 2 || next >= FAT32_EOC) { g_api->kfree(buf); return -12; }
        c = next;
    }

    g_api->kfree(buf);
    return 0;
}

static int fat_dir_is_empty(const fatt32_mount_t *m, uint32_t dir_cluster) {
    uint32_t cs = fat_cluster_size(m);
    uint8_t *buf = (uint8_t *)g_api->kmalloc(cs);
    if (!buf) return -1;

    uint32_t c = dir_cluster;
    uint32_t guard = m->cluster_count + 2u;
    int empty = 1;

    while (c >= 2 && c < FAT32_EOC && guard--) {
        if (fat_read_cluster(m, c, buf) != 0) { empty = -1; break; }
        for (uint32_t off = 0; off + 32 <= cs; off += 32) {
            const uint8_t *de = buf + off;
            if (de[0] == 0x00) goto done;
            if (de[0] == 0xE5) continue;
            if ((de[11] & 0x0F) == 0x0F) continue;
            if (de[11] & 0x08) continue;
            if (de[0] == '.' &&
                (de[1] == ' ' || (de[1] == '.' && de[2] == ' ')))
                continue;
            empty = 0;
            goto done;
        }
        uint32_t next = 0;
        if (fat_get_fat_entry(m, c, &next) != 0) break;
        if (next >= FAT32_EOC || next == c) break;
        c = next;
    }

done:
    g_api->kfree(buf);
    return empty;
}

// Mark the short entry and its preceding LFN run as deleted.
static int fat_mark_deleted(const fatt32_mount_t *m, uint32_t tcl,
                            uint32_t tidx) {
    uint32_t cs = fat_cluster_size(m);
    uint8_t *buf = (uint8_t *)g_api->kmalloc(cs);
    if (!buf) return -1;
    if (fat_read_cluster(m, tcl, buf) != 0) {
        g_api->kfree(buf);
        return -2;
    }

    buf[tidx * 32] = 0xE5;
    for (uint32_t i = tidx; i > 0; i--) {
        uint8_t *prev = buf + (i - 1) * 32;
        if ((prev[11] & 0x3F) != 0x0F) break;
        prev[0] = 0xE5;
    }

    int rc = fat_write_cluster(m, tcl, buf);
    g_api->kfree(buf);
    return rc;
}

static int fat_mkdir_impl(const fatt32_mount_t *m, const char *path) {
    if (!path) return -1;
    if (path[0] == 0 || (path[0] == '/' && path[1] == 0)) return -2;

    fatt32_ent_t existing;
    if (fat_resolve(m, path, &existing) == 0)
        return existing.is_directory ? 0 : -3;

    char parent[256];
    const char *leaf = NULL;
    if (fat_split_path(path, parent, sizeof(parent), &leaf) != 0) return -4;

    uint32_t pdir = 0;
    if (fat_parent_cluster(m, parent, &pdir) != 0) return -5;

    uint32_t dir_cluster = 0;
    if (fat_alloc_chain(m, 1, &dir_cluster) != 0) return -6;

    uint32_t cs = fat_cluster_size(m);
    uint8_t *buf = (uint8_t *)g_api->kmalloc(cs);
    if (!buf) {
        (void)fat_free_chain(m, dir_cluster);
        return -7;
    }
    m_memset(buf, 0, cs);

    uint8_t *dot = buf;
    m_memcpy(dot, ".          ", 11);
    dot[11] = 0x10;
    dot[20] = (uint8_t)((dir_cluster >> 16) & 0xFF);
    dot[21] = (uint8_t)((dir_cluster >> 24) & 0xFF);
    dot[26] = (uint8_t)(dir_cluster & 0xFF);
    dot[27] = (uint8_t)((dir_cluster >> 8) & 0xFF);

    uint8_t *dotdot = buf + 32;
    m_memcpy(dotdot, "..         ", 11);
    dotdot[11] = 0x10;
    dotdot[20] = (uint8_t)((pdir >> 16) & 0xFF);
    dotdot[21] = (uint8_t)((pdir >> 24) & 0xFF);
    dotdot[26] = (uint8_t)(pdir & 0xFF);
    dotdot[27] = (uint8_t)((pdir >> 8) & 0xFF);

    int rc = fat_write_cluster(m, dir_cluster, buf);
    g_api->kfree(buf);
    if (rc != 0) {
        (void)fat_free_chain(m, dir_cluster);
        return -8;
    }

    if (fat_write_entry_set(m, pdir, leaf, dir_cluster, 0, 0x10) != 0) {
        (void)fat_free_chain(m, dir_cluster);
        return -9;
    }
    return 0;
}

static int fat_unlink_impl(const fatt32_mount_t *m, const char *path) {
    fatt32_ent_t e;
    if (fat_resolve(m, path, &e) != 0) return -1;
    if (e.is_directory) return -2;

    char parent[256];
    const char *leaf = NULL;
    if (fat_split_path(path, parent, sizeof(parent), &leaf) != 0) return -3;

    uint32_t dir = 0;
    if (fat_parent_cluster(m, parent, &dir) != 0) return -4;

    uint32_t tcl = 0;
    uint32_t tidx = 0;
    if (fat_find_slot(m, dir, leaf, &tcl, &tidx) != 0) return -5;

    if (e.cluster >= 2) (void)fat_free_chain(m, e.cluster);
    return fat_mark_deleted(m, tcl, tidx) == 0 ? 0 : -6;
}

static int fat_rmdir_impl(const fatt32_mount_t *m, const char *path) {
    fatt32_ent_t e;
    if (fat_resolve(m, path, &e) != 0) return -1;
    if (!e.is_directory) return -2;

    char parent[256];
    const char *leaf = NULL;
    if (fat_split_path(path, parent, sizeof(parent), &leaf) != 0) return -3;

    uint32_t dir = 0;
    if (fat_parent_cluster(m, parent, &dir) != 0) return -4;

    uint32_t tcl = 0;
    uint32_t tidx = 0;
    if (fat_find_slot(m, dir, leaf, &tcl, &tidx) != 0) return -5;

    if (fat_dir_is_empty(m, e.cluster) != 1) return -6;

    if (e.cluster >= 2) (void)fat_free_chain(m, e.cluster);
    return fat_mark_deleted(m, tcl, tidx) == 0 ? 0 : -7;
}

// 1 when `path` names the same object as `parent` or something below it.
// FAT names are case-insensitive, so the component-boundary prefix test folds
// case.
static int fat_path_is_below(const char *path, const char *parent) {
    if (!path || !parent) return 0;
    size_t n = m_strlen(parent);
    if (n == 0) return 0;
    for (size_t i = 0; i < n; i++) {
        if (m_lower((unsigned char)path[i]) !=
            m_lower((unsigned char)parent[i]))
            return 0;
    }
    return path[n] == '/' || path[n] == 0;
}

// Repoint the ".." entry of a moved directory at its new parent.
static int fat_update_dotdot(const fatt32_mount_t *m, uint32_t dir_cluster,
                             uint32_t parent_cluster) {
    uint32_t cs = fat_cluster_size(m);
    uint8_t *buf = (uint8_t *)g_api->kmalloc(cs);
    if (!buf) return -1;
    if (fat_read_cluster(m, dir_cluster, buf) != 0) {
        g_api->kfree(buf);
        return -2;
    }

    uint8_t *dotdot = NULL;
    for (uint32_t off = 0; off + 32 <= cs; off += 32) {
        uint8_t *de = buf + off;
        if (de[0] == 0x00) break;
        if (de[0] == 0xE5) continue;
        if ((de[11] & 0x0F) == 0x0F) continue;
        if (de[0] == '.' && de[1] == '.' && de[2] == ' ') {
            dotdot = de;
            break;
        }
    }
    if (!dotdot) {
        g_api->kfree(buf);
        return -3;
    }

    dotdot[20] = (uint8_t)((parent_cluster >> 16) & 0xFF);
    dotdot[21] = (uint8_t)((parent_cluster >> 24) & 0xFF);
    dotdot[26] = (uint8_t)(parent_cluster & 0xFF);
    dotdot[27] = (uint8_t)((parent_cluster >> 8) & 0xFF);

    int rc = fat_write_cluster(m, dir_cluster, buf);
    g_api->kfree(buf);
    return rc;
}

static int fat_rename_impl(const fatt32_mount_t *m, const char *old_path,
                           const char *new_path) {
    if (!m || !old_path || !new_path) return -1;
    if (old_path[0] == 0 || new_path[0] == 0) return -2;
    if ((old_path[0] == '/' && old_path[1] == 0) ||
        (new_path[0] == '/' && new_path[1] == 0))
        return -3;

    if (m_strcmp(old_path, new_path) == 0) return 0;

    fatt32_ent_t src;
    if (fat_resolve(m, old_path, &src) != 0) return -4;

    char old_parent[256];
    char new_parent[256];
    const char *old_leaf = NULL;
    const char *new_leaf = NULL;
    if (fat_split_path(old_path, old_parent, sizeof(old_parent),
                       &old_leaf) != 0)
        return -5;
    if (fat_split_path(new_path, new_parent, sizeof(new_parent),
                       &new_leaf) != 0)
        return -5;

    uint32_t old_dir = 0;
    uint32_t new_dir = 0;
    if (fat_parent_cluster(m, old_parent, &old_dir) != 0) return -6;
    if (fat_parent_cluster(m, new_parent, &new_dir) != 0) return -6;

    if (old_dir == new_dir && m_strcasecmp(old_leaf, new_leaf) == 0)
        return 0;

    if (src.is_directory) {
        if (fat_path_is_below(new_path, old_path)) return -7;
        if (fat_path_is_below(old_path, new_path)) return -7;
    }

    fatt32_ent_t dst;
    if (fat_resolve(m, new_path, &dst) == 0) {
        if (src.is_directory != dst.is_directory) return -8;
        if (dst.is_directory && fat_dir_is_empty(m, dst.cluster) != 1)
            return -9;

        uint32_t dst_cl = 0;
        uint32_t dst_idx = 0;
        if (fat_find_slot(m, new_dir, new_leaf, &dst_cl, &dst_idx) != 0)
            return -10;

        if (dst.cluster >= 2) (void)fat_free_chain(m, dst.cluster);
        if (fat_mark_deleted(m, dst_cl, dst_idx) != 0) return -11;
    }

    uint32_t src_cl = 0;
    uint32_t src_idx = 0;
    if (fat_find_slot(m, old_dir, old_leaf, &src_cl, &src_idx) != 0)
        return -12;

    uint8_t attr = src.is_directory ? 0x10 : 0x20;
    uint32_t size = src.is_directory ? 0 : src.size;
    if (fat_write_entry_set(m, new_dir, new_leaf, src.cluster, size,
                            attr) != 0)
        return -13;

    if (fat_mark_deleted(m, src_cl, src_idx) != 0) return -14;

    if (src.is_directory && old_dir != new_dir) {
        if (fat_update_dotdot(m, src.cluster, new_dir) != 0) return -15;
    }

    return 0;
}

// ---------------------------------------------------------------------------
// Formatting. The external mkfs hook carries no geometry, so cluster size is
// picked from the volume size the same way sys_vfs_mkfs used to.
static uint32_t fat_auto_sectors_per_cluster(uint32_t sectors) {
    uint64_t size_mb = ((uint64_t)sectors * 512u) / (1024u * 1024u);
    if (size_mb <= 260) return 1;
    if (size_mb <= 8192) return 8;
    if (size_mb <= 16384) return 16;
    if (size_mb <= 32768) return 32;
    return 64;
}

static int fat_mkfs_impl(int vdrive_id, uint32_t partition_lba,
                         uint32_t partition_sectors,
                         const char *volume_label) {
    if (partition_sectors < 65536) return -1;

    uint32_t spc = fat_auto_sectors_per_cluster(partition_sectors);
    if (spc == 0 || spc > 128 || (spc & (spc - 1)) != 0) return -2;

    const uint16_t bytes_per_sector = 512;
    const uint16_t reserved_sectors = 32;
    const uint8_t num_fats = 2;
    const uint16_t media_type = 0xF8;

    uint32_t total_clusters = (partition_sectors - reserved_sectors) / spc;
    uint32_t fat_size = ((total_clusters * 4) + (bytes_per_sector - 1)) /
                        bytes_per_sector;
    fat_size = ((fat_size + 7) / 8) * 8;
    uint32_t first_data_sector = reserved_sectors + (num_fats * fat_size);
    if (first_data_sector >= partition_sectors) return -3;

    uint64_t base = (uint64_t)partition_lba * 512u;

    uint8_t *sec = (uint8_t *)g_api->kmalloc(512);
    if (!sec) return -4;

    // Boot sector.
    m_memset(sec, 0, 512);
    sec[0] = 0xEB;
    sec[1] = 0x58;
    sec[2] = 0x90;
    m_memcpy(sec + 3, "MODUOS  ", 8);
    sec[11] = (uint8_t)(bytes_per_sector & 0xFF);
    sec[12] = (uint8_t)(bytes_per_sector >> 8);
    sec[13] = (uint8_t)spc;
    sec[14] = (uint8_t)(reserved_sectors & 0xFF);
    sec[15] = (uint8_t)(reserved_sectors >> 8);
    sec[16] = num_fats;
    sec[21] = media_type;
    sec[24] = 63;
    sec[26] = 255;
    sec[28] = (uint8_t)(partition_lba & 0xFF);
    sec[29] = (uint8_t)((partition_lba >> 8) & 0xFF);
    sec[30] = (uint8_t)((partition_lba >> 16) & 0xFF);
    sec[31] = (uint8_t)((partition_lba >> 24) & 0xFF);
    sec[32] = (uint8_t)(partition_sectors & 0xFF);
    sec[33] = (uint8_t)((partition_sectors >> 8) & 0xFF);
    sec[34] = (uint8_t)((partition_sectors >> 16) & 0xFF);
    sec[35] = (uint8_t)((partition_sectors >> 24) & 0xFF);
    sec[36] = (uint8_t)(fat_size & 0xFF);
    sec[37] = (uint8_t)((fat_size >> 8) & 0xFF);
    sec[38] = (uint8_t)((fat_size >> 16) & 0xFF);
    sec[39] = (uint8_t)((fat_size >> 24) & 0xFF);
    sec[44] = 2; // root cluster
    sec[48] = 1; // FSInfo sector
    sec[50] = 6; // backup boot sector
    sec[64] = 0x80;
    sec[66] = 0x29;
    sec[67] = 0x12;
    sec[68] = 0x34;
    sec[69] = 0x56;
    sec[70] = 0x78;

    if (volume_label && volume_label[0]) {
        int len = 0;
        while (volume_label[len] && len < 11) {
            sec[71 + len] = (uint8_t)volume_label[len];
            len++;
        }
        while (len < 11) sec[71 + len++] = ' ';
    } else {
        m_memcpy(sec + 71, "NO NAME    ", 11);
    }
    m_memcpy(sec + 82, "FAT32   ", 8);
    sec[510] = 0x55;
    sec[511] = 0xAA;

    if (fat_write_bytes(vdrive_id, base, sec, 512) != 0) goto fail;
    if (fat_write_bytes(vdrive_id, base + 6u * 512u, sec, 512) != 0) goto fail;

    // FSInfo.
    m_memset(sec, 0, 512);
    sec[0] = 0x52;
    sec[1] = 0x52;
    sec[2] = 0x61;
    sec[3] = 0x41;
    sec[484] = 0x72;
    sec[485] = 0x72;
    sec[486] = 0x41;
    sec[487] = 0x61;
    sec[488] = 0xFF;
    sec[489] = 0xFF;
    sec[490] = 0xFF;
    sec[491] = 0xFF;
    sec[492] = 3;
    sec[510] = 0x55;
    sec[511] = 0xAA;
    if (fat_write_bytes(vdrive_id, base + 512u, sec, 512) != 0) goto fail;

    // FAT tables: media descriptor plus the two reserved EOC entries.
    for (uint32_t f = 0; f < num_fats; f++) {
        uint64_t fat_start = base +
                             (uint64_t)(reserved_sectors + f * fat_size) * 512u;
        m_memset(sec, 0, 512);
        sec[0] = media_type;
        sec[1] = 0xFF;
        sec[2] = 0xFF;
        sec[3] = 0x0F;
        sec[4] = 0xFF;
        sec[5] = 0xFF;
        sec[6] = 0xFF;
        sec[7] = 0x0F;
        sec[8] = 0xFF;
        sec[9] = 0xFF;
        sec[10] = 0xFF;
        sec[11] = 0x0F;
        if (fat_write_bytes(vdrive_id, fat_start, sec, 512) != 0) goto fail;

        m_memset(sec, 0, 512);
        for (uint32_t i = 1; i < fat_size; i++) {
            if (fat_write_bytes(vdrive_id, fat_start + (uint64_t)i * 512u, sec,
                                512) != 0)
                goto fail;
        }
    }

    // Root directory cluster.
    m_memset(sec, 0, 512);
    {
        uint64_t root = base + (uint64_t)first_data_sector * 512u;
        for (uint32_t i = 0; i < spc; i++) {
            if (fat_write_bytes(vdrive_id, root + (uint64_t)i * 512u, sec,
                                512) != 0)
                goto fail;
        }
    }

    g_api->kfree(sec);
    return 0;

fail:
    g_api->kfree(sec);
    return -5;
}

// ---------------------------------------------------------------------------
static int fat_probe(int vdrive_id, uint32_t partition_lba) {
    fatt32_mount_t tmp;
    return fat_parse_bpb(vdrive_id, partition_lba, &tmp) == 0 ? 1 : 0;
}

static int fat_mount(int vdrive_id, uint32_t partition_lba,
                     fs_mount_t *mount) {
    fatt32_mount_t tmp;
    if (fat_parse_bpb(vdrive_id, partition_lba, &tmp) != 0) return -1;

    fat_init_once();
    int handle = fat_alloc_handle();
    if (handle < 0) return handle;

    g_mounts[handle] = tmp;
    g_mounts[handle].active = 1;

    // Core owns mount->type (FS_TYPE_EXTERNAL) and ext_ops/ext_name.
    mount->handle = handle;
    mount->valid = 1;

    if (g_api->com_write_string) {
        char nb[16];
        g_api->com_write_string(COM1_PORT, "[SQRM-FAT32] mount vDrive=");
        u32_to_dec(nb, sizeof(nb), (uint32_t)vdrive_id);
        g_api->com_write_string(COM1_PORT, nb);
        g_api->com_write_string(COM1_PORT, " lba=");
        u32_to_dec(nb, sizeof(nb), partition_lba);
        g_api->com_write_string(COM1_PORT, nb);
        g_api->com_write_string(COM1_PORT, "\n");
    }
    return 0;
}

static void fat_unmount(fs_mount_t *mount) {
    if (!mount) return;
    if (fat_valid_handle(mount->handle)) g_mounts[mount->handle].active = 0;
}

static int fat_mkfs(int vdrive_id, uint32_t partition_lba,
                    uint32_t partition_sectors, const char *volume_label) {
    return fat_mkfs_impl(vdrive_id, partition_lba, partition_sectors,
                         volume_label);
}

// ---------------------------------------------------------------------------
static int fat_read_file(fs_mount_t *mount, const char *path, void *buffer,
                         size_t buffer_size, size_t *bytes_read) {
    if (bytes_read) *bytes_read = 0;
    if (!mount || !mount->valid || !path || !buffer) return -1;
    if (!fat_valid_handle(mount->handle)) return -1;

    fatt32_mount_t *m = &g_mounts[mount->handle];
    fatt32_ent_t e;
    if (fat_resolve(m, path, &e) != 0) return -2;
    if (e.is_directory) return -3;
    size_t want = e.size;
    if (want > buffer_size) want = buffer_size;
    if (want == 0) return 0;

    uint32_t cluster_size = (uint32_t)m->sectors_per_cluster *
                            m->bytes_per_sector;
    uint8_t *buf = (uint8_t *)g_api->kmalloc(cluster_size);
    if (!buf) return -5;

    size_t done = 0;
    uint32_t cluster = e.cluster;
    uint32_t guard = m->cluster_count + 1;
    while (done < want && cluster >= 2 && cluster < FAT32_EOC && guard--) {
        if (fat_read_cluster(m, cluster, buf) != 0) {
            g_api->kfree(buf);
            return -6;
        }
        size_t chunk = cluster_size;
        if (chunk > want - done) chunk = want - done;
        m_memcpy((uint8_t *)buffer + done, buf, chunk);
        done += chunk;

        if (done >= want) break;
        uint32_t next = 0;
        if (fat_next_cluster(m, cluster, &next) != 0) break;
        if (next == 0xFFFFFFFFu || next == 0xFFFFFFFEu) break;
        cluster = next;
    }

    g_api->kfree(buf);
    if (bytes_read) *bytes_read = done;
    return 0;
}

static int fat_write_file(fs_mount_t *mount, const char *path,
                          const void *buffer, size_t size) {
    if (!mount || !mount->valid || !fat_valid_handle(mount->handle)) return -1;
    return fat_write_file_impl(&g_mounts[mount->handle], path, buffer, size,
                               0, 1);
}

static int fat_write_file_at(fs_mount_t *mount, const char *path,
                             const void *buffer, size_t size, size_t offset) {
    if (!mount || !mount->valid || !fat_valid_handle(mount->handle)) return -1;
    return fat_write_file_impl(&g_mounts[mount->handle], path, buffer, size,
                               offset, 0);
}

static int fat_create_file(fs_mount_t *mount, const char *path, int truncate) {
    if (!mount || !mount->valid || !fat_valid_handle(mount->handle)) return -1;
    if (!path || !path[0]) return -2;

    const fatt32_mount_t *m = &g_mounts[mount->handle];
    fatt32_ent_t e;
    if (fat_resolve(m, path, &e) == 0) {
        if (e.is_directory) return -3;
        if (!truncate) return 0;
    }
    return fat_write_file_impl(m, path, NULL, 0, 0, 1);
}

static int fat_stat(fs_mount_t *mount, const char *path, fs_file_info_t *info) {
    if (!info || !mount || !mount->valid) return -1;
    if (!fat_valid_handle(mount->handle)) return -1;

    fatt32_ent_t e;
    if (fat_resolve(&g_mounts[mount->handle], path, &e) != 0) return -2;
    m_memset(info, 0, sizeof(*info));
    m_strncpy(info->name, e.name, sizeof(info->name));
    info->size = e.size;
    info->is_directory = e.is_directory;
    info->cluster = e.cluster;
    return 0;
}

static int fat_file_exists(fs_mount_t *mount, const char *path) {
    if (!mount || !mount->valid || !fat_valid_handle(mount->handle)) return 0;
    fatt32_ent_t e;
    if (fat_resolve(&g_mounts[mount->handle], path, &e) != 0) return 0;
    return e.is_directory ? 0 : 1;
}

static int fat_dir_exists(fs_mount_t *mount, const char *path) {
    if (!mount || !mount->valid || !fat_valid_handle(mount->handle)) return 0;
    fatt32_ent_t e;
    if (fat_resolve(&g_mounts[mount->handle], path, &e) != 0) return 0;
    return e.is_directory ? 1 : 0;
}

static int fat_list_directory(fs_mount_t *mount, const char *path) {
    (void)mount; (void)path;
    return -1;
}

static int fat_mkdir(fs_mount_t *m, const char *p) {
    if (!m || !m->valid || !fat_valid_handle(m->handle)) return -1;
    return fat_mkdir_impl(&g_mounts[m->handle], p);
}

static int fat_rmdir(fs_mount_t *m, const char *p) {
    if (!m || !m->valid || !fat_valid_handle(m->handle)) return -1;
    return fat_rmdir_impl(&g_mounts[m->handle], p);
}

static int fat_unlink(fs_mount_t *m, const char *p) {
    if (!m || !m->valid || !fat_valid_handle(m->handle)) return -1;
    return fat_unlink_impl(&g_mounts[m->handle], p);
}

static int fat_rename(fs_mount_t *m, const char *old_path,
                      const char *new_path) {
    if (!m || !m->valid || !fat_valid_handle(m->handle)) return -1;
    return fat_rename_impl(&g_mounts[m->handle], old_path, new_path);
}

static fs_dir_t *fat_opendir(fs_mount_t *mount, const char *path) {
    if (!mount || !mount->valid || !fat_valid_handle(mount->handle))
        return NULL;

    fatt32_mount_t *m = &g_mounts[mount->handle];
    fatt32_ent_t e;
    if (fat_resolve(m, path ? path : "/", &e) != 0) return NULL;
    if (!e.is_directory) return NULL;

    fs_dir_t *dir = (fs_dir_t *)g_api->kmalloc(sizeof(fs_dir_t));
    if (!dir) return NULL;
    m_memset(dir, 0, sizeof(*dir));

    fatt32_dir_ctx_t *ctx =
        (fatt32_dir_ctx_t *)g_api->kmalloc(sizeof(*ctx));
    if (!ctx) { g_api->kfree(dir); return NULL; }
    m_memset(ctx, 0, sizeof(*ctx));

    fat_list_ctx_t lc;
    lc.ctx = ctx;
    lc.max = FAT32_MAX_ENTRIES;
    (void)fat_walk_dir(m, e.cluster, fat_list_cb, &lc);

    dir->mount = mount;
    dir->fs_specific = ctx;
    return dir;
}

static int fat_readdir(fs_dir_t *dir, fs_dirent_t *entry) {
    if (!dir || !entry || !dir->fs_specific) return -1;
    fatt32_dir_ctx_t *ctx = (fatt32_dir_ctx_t *)dir->fs_specific;
    if (ctx->pos >= ctx->total) return 0;

    fatt32_ent_t *src = &ctx->entries[ctx->pos];
    m_memset(entry, 0, sizeof(*entry));
    m_strncpy(entry->name, src->name, sizeof(entry->name));
    entry->size = src->size;
    entry->is_directory = src->is_directory;
    ctx->pos++;
    dir->position++;
    return 1;
}

static void fat_closedir(fs_dir_t *dir) {
    if (!dir) return;
    if (dir->fs_specific) g_api->kfree(dir->fs_specific);
    g_api->kfree(dir);
}

static const fs_ext_driver_ops_t g_fat_ops = {
    .probe = fat_probe,
    .mount = fat_mount,
    .unmount = fat_unmount,
    .mkfs = fat_mkfs,
    .read_file = fat_read_file,
    .write_file = fat_write_file,
    .create_file = fat_create_file,
    .write_file_at = fat_write_file_at,
    .stat = fat_stat,
    .file_exists = fat_file_exists,
    .directory_exists = fat_dir_exists,
    .list_directory = fat_list_directory,
    .mkdir = fat_mkdir,
    .rmdir = fat_rmdir,
    .unlink = fat_unlink,
    .rename = fat_rename,
    .opendir = fat_opendir,
    .readdir = fat_readdir,
    .closedir = fat_closedir,
};

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    g_api = api;
    if (!api || api->abi_version != 1) return -1;
    if (!api->fs_register_driver) return -2;
    if (!api->block_get_handle_for_vdrive || !api->block_read) return -3;

    int r = api->fs_register_driver("fat32", &g_fat_ops);
    if (api->com_write_string) {
        api->com_write_string(COM1_PORT, "[SQRM-FAT32] registered rc=");
        char nb[16];
        u32_to_dec(nb, sizeof(nb), (uint32_t)(r < 0 ? 0u : (uint32_t)r));
        api->com_write_string(COM1_PORT, nb);
        api->com_write_string(COM1_PORT, "\n");
    }
    return r;
}