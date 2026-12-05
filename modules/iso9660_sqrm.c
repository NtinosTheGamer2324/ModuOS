// iso9660_sqrm.c - ISO9660 SQRM filesystem driver (read-only)
//
// Ported from src/fs/ISOFS. Built -nostdlib: all kernel services come
// through the SQRM API table. Local helpers mirror ext2_sqrm.c.

#include <stdint.h>
#include <stddef.h>

#include "moduos/kernel/sqrm.h"
#include "moduos/fs/fs.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/errno.h"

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
    .name = "iso9660",
};

static const sqrm_kernel_api_t *g_api;

#define ISO9660_MAX_MOUNTS 8
#define ISO9660_MAX_ENTRIES 128
#define ISO9660_SECTOR 2048u
#define ISO9660_PVD_LBA 16u

typedef struct {
    int active;
    int vdrive_id;
    uint32_t partition_lba;   // 512-byte LBA
    uint32_t root_extent;     // 2048-byte logical block
    uint32_t root_size;
} iso9660_mount_t;

typedef struct {
    char name[260];
    uint32_t extent;
    uint32_t size;
    uint8_t is_directory;
} iso9660_ent_t;

typedef struct {
    iso9660_ent_t entries[ISO9660_MAX_ENTRIES];
    int total;
    int pos;
} iso9660_dir_ctx_t;

static iso9660_mount_t g_iso_mounts[ISO9660_MAX_MOUNTS];
static int g_iso_initialized = 0;

static void iso_init_once(void) {
    if (g_iso_initialized) return;
    m_memset(g_iso_mounts, 0, sizeof(g_iso_mounts));
    g_iso_initialized = 1;
}

static int iso_alloc_handle(void) {
    iso_init_once();
    for (int i = 0; i < ISO9660_MAX_MOUNTS; i++) {
        if (!g_iso_mounts[i].active) return i;
    }
    return -1;
}

static int iso_valid_handle(int handle) {
    return handle >= 0 && handle < ISO9660_MAX_MOUNTS &&
           g_iso_mounts[handle].active;
}

// ---------------------------------------------------------------------------
static uint32_t iso_dev_sector_size(int vdrive_id) {
    blockdev_handle_t h = 0;
    blockdev_info_t info;
    if (g_api->block_get_handle_for_vdrive(vdrive_id, &h) != 0 || !h) return 512;
    if (!g_api->block_get_info || g_api->block_get_info(h, &info) != 0) return 512;
    return info.sector_size ? info.sector_size : 512;
}

static int iso_read_bytes(int vdrive_id, uint64_t byte_off, void *out,
                          size_t sz) {
    blockdev_handle_t h = 0;
    if (g_api->block_get_handle_for_vdrive(vdrive_id, &h) != 0 || !h) return -1;

    uint32_t ss = iso_dev_sector_size(vdrive_id);
    uint64_t start = byte_off / ss;
    uint64_t end = (byte_off + sz + ss - 1) / ss;
    uint32_t count = (uint32_t)(end - start);
    size_t need = (size_t)count * ss;

    /*
     * Use a static scratch buffer instead of kmalloc/kfree per call.
     * ISO9660 is read-only and single-threaded at the FS level, so a
     * 4KiB static buffer is safe and avoids allocation churn on the hot path.
     */
    static uint8_t iso_scratch[4096] __attribute__((aligned(4096)));
    uint8_t *tmp = iso_scratch;
    if (need > sizeof(iso_scratch)) {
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

// Byte offset of a 2048-byte ISO logical block within the partition.
static uint64_t iso_block_byte(const iso9660_mount_t *m, uint32_t block) {
    return (uint64_t)m->partition_lba * 512u + (uint64_t)block * ISO9660_SECTOR;
}

// ---------------------------------------------------------------------------
static int iso_probe(int vdrive_id, uint32_t partition_lba) {
    uint8_t pvd[ISO9660_SECTOR];
    if (iso_read_bytes(vdrive_id,
                       (uint64_t)partition_lba * 512u +
                           (uint64_t)ISO9660_PVD_LBA * ISO9660_SECTOR,
                       pvd, sizeof(pvd)) != 0) {
        return 0;
    }
    if (pvd[0] != 0x01) return 0;
    if (pvd[1] != 'C' || pvd[2] != 'D' || pvd[3] != '0' ||
        pvd[4] != '0' || pvd[5] != '1') {
        return 0;
    }
    return 1;
}

static int iso_mount(int vdrive_id, uint32_t partition_lba, fs_mount_t *mount) {
    uint8_t pvd[ISO9660_SECTOR];
    if (iso_read_bytes(vdrive_id,
                       (uint64_t)partition_lba * 512u +
                           (uint64_t)ISO9660_PVD_LBA * ISO9660_SECTOR,
                       pvd, sizeof(pvd)) != 0) {
        return -1;
    }
    if (pvd[0] != 0x01 || pvd[1] != 'C' || pvd[2] != 'D' || pvd[3] != '0' ||
        pvd[4] != '0' || pvd[5] != '1') {
        return -2;
    }

    iso_init_once();
    int handle = iso_alloc_handle();
    if (handle < 0) return handle;

    const uint8_t *root = pvd + 156; // root directory record
    uint8_t root_len = root[0];
    if (root_len < 34) return -3;

    iso9660_mount_t *m = &g_iso_mounts[handle];
    m->active = 1;
    m->vdrive_id = vdrive_id;
    m->partition_lba = partition_lba;
    m->root_extent = le32(root + 2);
    m->root_size = le32(root + 10);

    // Core owns mount->type (FS_TYPE_EXTERNAL) and ext_ops/ext_name.
    mount->handle = handle;
    mount->valid = 1;

    if (g_api->com_write_string) {
        char nb[16];
        g_api->com_write_string(COM1_PORT, "[SQRM-ISO9660] mount vDrive=");
        u32_to_dec(nb, sizeof(nb), (uint32_t)vdrive_id);
        g_api->com_write_string(COM1_PORT, nb);
        g_api->com_write_string(COM1_PORT, " root_extent=");
        u32_to_dec(nb, sizeof(nb), m->root_extent);
        g_api->com_write_string(COM1_PORT, nb);
        g_api->com_write_string(COM1_PORT, "\n");
    }
    return 0;
}

static void iso_unmount(fs_mount_t *mount) {
    if (!mount) return;
    if (iso_valid_handle(mount->handle)) {
        g_iso_mounts[mount->handle].active = 0;
    }
}

static int iso_mkfs(int vdrive_id, uint32_t partition_lba,
                    uint32_t partition_sectors, const char *volume_label) {
    (void)vdrive_id; (void)partition_lba; (void)partition_sectors;
    (void)volume_label;
    return -1; // ISO9660 is read-only
}

// ---------------------------------------------------------------------------
// Directory record decoding.
static void iso_record_name(const uint8_t *rec, char *out, size_t out_sz) {
    uint8_t name_len = rec[32];
    const uint8_t *name = rec + 33;
    size_t n = 0;

    // Skip "." (0x00) and ".." (0x01).
    if (name_len == 1 && (name[0] == 0x00 || name[0] == 0x01)) {
        if (out_sz) out[0] = 0;
        return;
    }

    for (size_t i = 0; i < name_len && n + 1 < out_sz; i++) {
        uint8_t c = name[i];
        if (c == ';') break; // strip version suffix ";1"
        if (c == '.' && i + 1 == name_len) break; // trailing dot
        out[n++] = (char)c;
    }
    out[n] = 0;

    // Rock Ridge NM supersedes the 8.3-style identifier: mkisofs-built images
    // truncate/rewrite long names ("ld-moduos.sqrl" -> "LD_MODUO.SQR"), so
    // lookups by the real name only succeed through the alternate name.
    // Continuation (CE) areas are not followed; names live in-record.
    size_t sua = 33 + (size_t)name_len;
    if ((name_len & 1) == 0) sua++;
    size_t rec_len = rec[0];
    if (sua + 4 > rec_len) return;

    char rr[256];
    size_t rn = 0;
    int have_rr = 0;
    while (sua + 4 <= rec_len) {
        uint8_t sue_len = rec[sua + 2];
        if (sue_len < 4 || sua + sue_len > rec_len) break;

        if (rec[sua] == 'N' && rec[sua + 1] == 'M' && rec[sua + 3] == 1 &&
            sue_len >= 5) {
            uint8_t nflags = rec[sua + 4];
            if (nflags & 0x06) break; // names for "." / ".."; keep ISO form
            for (size_t i = 5; i < sue_len && rn + 1 < sizeof(rr); i++) {
                rr[rn++] = (char)rec[sua + i];
            }
            have_rr = 1;
            if (!(nflags & 0x01)) break;
        }
        sua += sue_len;
    }

    if (have_rr && rn > 0) {
        rr[rn] = 0;
        size_t k = 0;
        while (rr[k] && k + 1 < out_sz) {
            out[k] = rr[k];
            k++;
        }
        out[k] = 0;
    }
}

static int iso_scan_dir(iso9660_mount_t *m, uint32_t extent, uint32_t size,
                        iso9660_ent_t *out, int max_entries) {
    int count = 0;
    uint8_t block[ISO9660_SECTOR];

    for (uint32_t off = 0; off < size && count < max_entries;
         off += ISO9660_SECTOR) {
        if (iso_read_bytes(m->vdrive_id,
                           iso_block_byte(m, extent + off / ISO9660_SECTOR),
                           block, sizeof(block)) != 0) {
            break;
        }

        uint32_t pos = 0;
        while (pos + 33 <= ISO9660_SECTOR && count < max_entries) {
            uint8_t len = block[pos];
            if (len == 0) break; // rest of this sector is padding
            if (pos + len > ISO9660_SECTOR) break;

            const uint8_t *rec = block + pos;
            char nm[260];
            iso_record_name(rec, nm, sizeof(nm));
            if (nm[0] != 0) {
                iso9660_ent_t *e = &out[count++];
                m_memset(e, 0, sizeof(*e));
                m_strncpy(e->name, nm, sizeof(e->name));
                e->extent = le32(rec + 2);
                e->size = le32(rec + 10);
                e->is_directory = (rec[25] & 0x02) ? 1 : 0;
            }
            pos += len;
        }
    }
    return count;
}

// Find one entry in a directory extent (case-insensitive; ISO names are
// upper-case while kernel queries are mixed-case).
static int iso_dir_find(const iso9660_mount_t *m, uint32_t extent,
                        uint32_t size, const char *name,
                        iso9660_ent_t *out) {
    uint8_t block[ISO9660_SECTOR];

    for (uint32_t off = 0; off < size; off += ISO9660_SECTOR) {
        if (iso_read_bytes(m->vdrive_id,
                           iso_block_byte(m, extent + off / ISO9660_SECTOR),
                           block, sizeof(block)) != 0) {
            return -1;
        }

        uint32_t pos = 0;
        while (pos + 33 <= ISO9660_SECTOR) {
            uint8_t len = block[pos];
            if (len == 0) break; // rest of this sector is padding
            if (pos + len > ISO9660_SECTOR) break;

            const uint8_t *rec = block + pos;
            char nm[260];
            iso_record_name(rec, nm, sizeof(nm));
            if (nm[0] != 0 && m_strcasecmp(nm, name) == 0) {
                m_memset(out, 0, sizeof(*out));
                m_strncpy(out->name, nm, sizeof(out->name));
                out->extent = le32(rec + 2);
                out->size = le32(rec + 10);
                out->is_directory = (rec[25] & 0x02) ? 1 : 0;
                return 0;
            }
            pos += len;
        }
    }
    return -2;
}

// Resolve a multi-level path from the root directory.
static int iso_lookup(fs_mount_t *mount, const char *path, iso9660_ent_t *out) {
    if (!mount || !mount->valid || !path || !out) return -1;
    if (!iso_valid_handle(mount->handle)) return -1;

    iso9660_mount_t *m = &g_iso_mounts[mount->handle];

    if (path[0] == 0 || m_strcmp(path, "/") == 0) {
        m_memset(out, 0, sizeof(*out));
        m_strncpy(out->name, "/", sizeof(out->name));
        out->extent = m->root_extent;
        out->size = m->root_size;
        out->is_directory = 1;
        return 0;
    }

    uint32_t dir_extent = m->root_extent;
    uint32_t dir_size = m->root_size;

    const char *p = path;
    if (*p == '/') p++;

    char comp[260];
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

        iso9660_ent_t e;
        if (iso_dir_find(m, dir_extent, dir_size, comp, &e) != 0) return -2;

        p += n;
        if (*p == 0) { *out = e; return 0; }
        if (!e.is_directory) return -3;
        dir_extent = e.extent;
        dir_size = e.size;
    }

    m_memset(out, 0, sizeof(*out));
    m_strncpy(out->name, "/", sizeof(out->name));
    out->extent = m->root_extent;
    out->size = m->root_size;
    out->is_directory = 1;
    return 0;
}

// ---------------------------------------------------------------------------
static int iso_read_file(fs_mount_t *mount, const char *path, void *buffer,
                         size_t buffer_size, size_t *bytes_read) {
    if (bytes_read) *bytes_read = 0;
    iso9660_ent_t e;
    if (iso_lookup(mount, path, &e) != 0) return -2;
    if (e.is_directory) return -1;
    size_t want = e.size;
    if (want > buffer_size) want = buffer_size;
    if (want == 0) return 0;

    iso9660_mount_t *m = &g_iso_mounts[mount->handle];
    uint32_t done = 0;
    uint8_t block[ISO9660_SECTOR];
    while (done < want) {
        uint32_t lba = e.extent + done / ISO9660_SECTOR;
        if (iso_read_bytes(m->vdrive_id, iso_block_byte(m, lba), block,
                           sizeof(block)) != 0) {
            return -1;
        }
        uint32_t chunk = (uint32_t)(want - done);
        if (chunk > ISO9660_SECTOR) chunk = ISO9660_SECTOR;
        m_memcpy((uint8_t *)buffer + done, block, chunk);
        done += chunk;
    }
    if (bytes_read) *bytes_read = done;
    return 0;
}

static int iso_write_file(fs_mount_t *mount, const char *path,
                          const void *buffer, size_t size) {
    (void)mount; (void)path; (void)buffer; (void)size;
    return -1; // read-only
}

static int iso_stat(fs_mount_t *mount, const char *path, fs_file_info_t *info) {
    if (!info) return -1;
    iso9660_ent_t e;
    if (iso_lookup(mount, path, &e) != 0) return -2;
    m_memset(info, 0, sizeof(*info));
    m_strncpy(info->name, e.name, sizeof(info->name));
    info->size = e.size;
    info->is_directory = e.is_directory;
    info->cluster = e.extent;
    return 0;
}

static int iso_file_exists(fs_mount_t *mount, const char *path) {
    iso9660_ent_t e;
    if (iso_lookup(mount, path, &e) != 0) return 0;
    return e.is_directory ? 0 : 1;
}

static int iso_dir_exists(fs_mount_t *mount, const char *path) {
    iso9660_ent_t e;
    if (iso_lookup(mount, path, &e) != 0) return 0;
    return e.is_directory ? 1 : 0;
}

static int iso_list_directory(fs_mount_t *mount, const char *path) {
    (void)mount; (void)path;
    return -1;
}

static int iso_mkdir(fs_mount_t *m, const char *p) { (void)m; (void)p; return -1; }
static int iso_rmdir(fs_mount_t *m, const char *p) { (void)m; (void)p; return -1; }
static int iso_unlink(fs_mount_t *m, const char *p) { (void)m; (void)p; return -1; }

static fs_dir_t *iso_opendir(fs_mount_t *mount, const char *path) {
    iso9660_ent_t target;
    if (iso_lookup(mount, path ? path : "/", &target) != 0) return NULL;
    if (!target.is_directory) return NULL;

    iso9660_mount_t *m = &g_iso_mounts[mount->handle];

    fs_dir_t *dir = (fs_dir_t *)g_api->kmalloc(sizeof(fs_dir_t));
    if (!dir) return NULL;
    m_memset(dir, 0, sizeof(*dir));

    iso9660_dir_ctx_t *ctx =
        (iso9660_dir_ctx_t *)g_api->kmalloc(sizeof(*ctx));
    if (!ctx) { g_api->kfree(dir); return NULL; }
    m_memset(ctx, 0, sizeof(*ctx));

    ctx->total = iso_scan_dir(m, target.extent, target.size, ctx->entries,
                              ISO9660_MAX_ENTRIES);

    dir->mount = mount;
    dir->fs_specific = ctx;
    return dir;
}

static int iso_readdir(fs_dir_t *dir, fs_dirent_t *entry) {
    if (!dir || !entry || !dir->fs_specific) return -1;
    iso9660_dir_ctx_t *ctx = (iso9660_dir_ctx_t *)dir->fs_specific;
    if (ctx->pos >= ctx->total) return 0;

    iso9660_ent_t *src = &ctx->entries[ctx->pos];
    m_memset(entry, 0, sizeof(*entry));
    m_strncpy(entry->name, src->name, sizeof(entry->name));
    entry->size = src->size;
    entry->is_directory = src->is_directory;
    ctx->pos++;
    dir->position++;
    return 1;
}

static void iso_closedir(fs_dir_t *dir) {
    if (!dir) return;
    if (dir->fs_specific) g_api->kfree(dir->fs_specific);
    g_api->kfree(dir);
}

static int iso_rename(fs_mount_t *mount, const char *old_path, const char *new_path) {
    (void)mount;
    (void)old_path;
    (void)new_path;

    return -ENOSYS;
}

static const fs_ext_driver_ops_t g_iso_ops = {
    .probe = iso_probe,
    .mount = iso_mount,
    .unmount = iso_unmount,
    .mkfs = iso_mkfs,
    .read_file = iso_read_file,
    .write_file = iso_write_file,
    .stat = iso_stat,
    .file_exists = iso_file_exists,
    .directory_exists = iso_dir_exists,
    .list_directory = iso_list_directory,
    .mkdir = iso_mkdir,
    .rmdir = iso_rmdir,
    .unlink = iso_unlink,
    .opendir = iso_opendir,
    .readdir = iso_readdir,
    .closedir = iso_closedir,
    .rename = iso_rename,
};

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    g_api = api;
    if (!api || api->abi_version != 1) return -1;
    if (!api->fs_register_driver) return -2;
    if (!api->block_get_handle_for_vdrive || !api->block_read) return -3;

    int r = api->fs_register_driver("iso9660", &g_iso_ops);
    if (api->com_write_string) {
        api->com_write_string(COM1_PORT, "[SQRM-ISO9660] registered rc=");
        char nb[16];
        u32_to_dec(nb, sizeof(nb), (uint32_t)(r < 0 ? 0u : (uint32_t)r));
        api->com_write_string(COM1_PORT, nb);
        api->com_write_string(COM1_PORT, "\n");
    }
    return r;
}