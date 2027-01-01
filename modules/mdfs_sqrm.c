// mdfs_sqrm.c - MDFS (ModularFS) SQRM filesystem driver
//
// Ported from src/fs/MDFS. Built -nostdlib: all kernel services come
// through the SQRM API table. Local helpers mirror ext2_sqrm.c.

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

static char *m_strncpy(char *dst, const char *src, size_t n) {
    if (!dst || n == 0) return dst;
    size_t i = 0;
    if (src) {
        for (; i + 1 < n && src[i]; i++) dst[i] = src[i];
    }
    dst[i] = 0;
    return dst;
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
    .name = "mdfs",
};

static const sqrm_kernel_api_t *g_api;

#define MDFS_MAX_MOUNTS 8
#define MDFS_BLOCK_SIZE 4096u
#define MDFS_INODE_SIZE 256u
#define MDFS_MAX_DIRECT 12u
#define MDFS_MAX_NAME 255u
#define MDFS_DIR_REC_SIZE 32u
#define MDFS_DIRREC_PRIMARY 1u
#define MDFS_DIRREC_NAME 2u
#define MDFS_DIRFLAG_VALID 0x01u
#define MDFS_DIRFLAG_DELETED 0x02u
#define MDFS_MAGIC 0x5346444Du
#define MDFS_VERSION 2u

typedef struct __attribute__((packed)) {
    uint16_t mode;
    uint16_t _pad0;
    uint32_t uid;
    uint32_t gid;
    uint64_t size_bytes;
    uint32_t link_count;
    uint32_t flags;
    uint64_t direct[MDFS_MAX_DIRECT];
    uint64_t indirect1;
    uint8_t _pad[MDFS_INODE_SIZE - 2 - 2 - 4 - 4 - 8 - 4 - 4 -
                 (8 * MDFS_MAX_DIRECT) - 8];
} mdfs_inode_t;

typedef struct __attribute__((packed)) {
    uint8_t rec_type;
    uint8_t flags;
    uint8_t entry_type;
    uint8_t record_count;
    uint32_t inode;
    uint16_t name_len;
    uint16_t _rsv0;
    uint32_t checksum;
    uint8_t _pad[32 - 1 - 1 - 1 - 1 - 4 - 2 - 2 - 4];
} mdfs_dir_primary_t;

typedef struct __attribute__((packed)) {
    uint8_t rec_type;
    uint8_t name_bytes[31];
} mdfs_dir_name_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint32_t _reserved0;
    uint64_t total_blocks;
    uint64_t free_blocks;
    uint64_t total_inodes;
    uint64_t free_inodes;
    uint64_t block_bitmap_start;
    uint64_t block_bitmap_blocks;
    uint64_t inode_bitmap_start;
    uint64_t inode_bitmap_blocks;
    uint64_t inode_table_start;
    uint64_t inode_table_blocks;
    uint64_t root_inode;
    uint8_t uuid[16];
    uint32_t features;
    uint32_t checksum;
    uint8_t pad[MDFS_BLOCK_SIZE - (4 * 4) - (6 * 8) - (1 * 8) - 16 - 4 - 4];
} mdfs_superblock_t;

typedef struct {
    int in_use;
    int vdrive_id;
    uint32_t start_lba;
    mdfs_superblock_t sb;
} mdfs_mount_t;

typedef struct {
    uint32_t inode;
    uint8_t type; // 1=file, 2=dir
    char name[MDFS_MAX_NAME + 1];
} mdfs_dirent_t;

typedef struct {
    mdfs_dirent_t *entries;
    int total;
    int pos;
} mdfs_dir_ctx_t;

static mdfs_mount_t g_mdfs[MDFS_MAX_MOUNTS];
static int g_mdfs_initialized = 0;

static void mdfs_init_once(void) {
    if (g_mdfs_initialized) return;
    m_memset(g_mdfs, 0, sizeof(g_mdfs));
    g_mdfs_initialized = 1;
}

static int mdfs_alloc_handle(void) {
    mdfs_init_once();
    for (int i = 0; i < MDFS_MAX_MOUNTS; i++) {
        if (!g_mdfs[i].in_use) return i;
    }
    return -1;
}

static int mdfs_valid_handle(int handle) {
    return handle >= 0 && handle < MDFS_MAX_MOUNTS && g_mdfs[handle].in_use;
}

// ---------------------------------------------------------------------------
static uint32_t mdfs_crc32(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        uint32_t x = (crc ^ p[i]) & 0xFFu;
        for (int b = 0; b < 8; b++) {
            x = (x >> 1) ^ (0xEDB88320u & (-(int)(x & 1u)));
        }
        crc = (crc >> 8) ^ x;
    }
    return ~crc;
}

static uint32_t mdfs_dev_sector_size(int vdrive_id) {
    blockdev_handle_t h = 0;
    blockdev_info_t info;
    if (g_api->block_get_handle_for_vdrive(vdrive_id, &h) != 0 || !h) return 512;
    if (!g_api->block_get_info || g_api->block_get_info(h, &info) != 0) return 512;
    return info.sector_size ? info.sector_size : 512;
}

// Read an arbitrary byte range. Devices may expose 2048-byte sectors, so an
// unaligned window is served from an aligned superset.
static int mdfs_read_bytes(int vdrive_id, uint64_t byte_off, void *out,
                           size_t sz) {
    blockdev_handle_t h = 0;
    if (g_api->block_get_handle_for_vdrive(vdrive_id, &h) != 0 || !h) return -1;

    uint32_t ss = mdfs_dev_sector_size(vdrive_id);
    uint64_t start = byte_off / ss;
    uint64_t end = (byte_off + sz + ss - 1) / ss;
    uint32_t count = (uint32_t)(end - start);
    size_t need = (size_t)count * ss;

    /*
     * Static scratch buffer to avoid kmalloc/kfree per call on the hot path.
     * MDFS reads are sequential and single-threaded.
     * Large unaligned reads fall back to kmalloc.
     */
    static uint8_t mdfs_scratch[4096] __attribute__((aligned(4096)));
    uint8_t *tmp = mdfs_scratch;
    if (need > sizeof(mdfs_scratch)) {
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

// Byte offset of an MDFS block. start_lba is a 512-byte unit partition offset.
static int mdfs_block_read(int vdrive_id, uint32_t start_lba, uint64_t block_no,
                           void *out) {
    uint64_t byte_off = (uint64_t)start_lba * 512u + block_no * MDFS_BLOCK_SIZE;
    return mdfs_read_bytes(vdrive_id, byte_off, out, MDFS_BLOCK_SIZE);
}

// Write an arbitrary byte range. Aligned writes go straight to the device;
// partial-sector writes are merged with the surrounding sectors.
static int mdfs_write_bytes(int vdrive_id, uint64_t byte_off, const void *in,
                            size_t sz) {
    blockdev_handle_t h = 0;
    if (g_api->block_get_handle_for_vdrive(vdrive_id, &h) != 0 || !h) return -1;

    uint32_t ss = mdfs_dev_sector_size(vdrive_id);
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

static int mdfs_block_write(int vdrive_id, uint32_t start_lba,
                            uint64_t block_no, const void *in) {
    uint64_t byte_off = (uint64_t)start_lba * 512u + block_no * MDFS_BLOCK_SIZE;
    return mdfs_write_bytes(vdrive_id, byte_off, in, MDFS_BLOCK_SIZE);
}

static int mdfs_read_inode(const mdfs_mount_t *m, uint32_t ino,
                           mdfs_inode_t *out) {
    if (!m || !out || ino == 0) return -1;
    uint64_t byte_off = (uint64_t)ino * MDFS_INODE_SIZE;
    uint64_t block = m->sb.inode_table_start + (byte_off / MDFS_BLOCK_SIZE);
    uint64_t off = byte_off % MDFS_BLOCK_SIZE;

    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return -2;
    if (mdfs_block_read(m->vdrive_id, m->start_lba, block, blk) != 0) {
        g_api->kfree(blk);
        return -3;
    }
    m_memcpy(out, blk + off, sizeof(mdfs_inode_t));
    g_api->kfree(blk);
    return 0;
}

static int mdfs_write_inode(const mdfs_mount_t *m, uint32_t ino,
                            const mdfs_inode_t *in) {
    if (!m || !in || ino == 0) return -1;
    uint64_t byte_off = (uint64_t)ino * MDFS_INODE_SIZE;
    uint64_t block = m->sb.inode_table_start + (byte_off / MDFS_BLOCK_SIZE);
    uint64_t off = byte_off % MDFS_BLOCK_SIZE;

    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return -2;
    if (mdfs_block_read(m->vdrive_id, m->start_lba, block, blk) != 0) {
        g_api->kfree(blk);
        return -3;
    }
    m_memcpy(blk + off, in, sizeof(mdfs_inode_t));
    if (mdfs_block_write(m->vdrive_id, m->start_lba, block, blk) != 0) {
        g_api->kfree(blk);
        return -4;
    }
    g_api->kfree(blk);
    return 0;
}

// ---------------------------------------------------------------------------
// Allocation bitmaps. The v1 layout keeps each bitmap in a single block, so
// the scan is bounded by the bitmap size as well as the superblock counts.
static int mdfs_alloc_inode(const mdfs_mount_t *m, uint32_t *out_ino) {
    uint8_t *bm = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!bm) return -1;
    if (mdfs_block_read(m->vdrive_id, m->start_lba, m->sb.inode_bitmap_start,
                        bm) != 0) {
        g_api->kfree(bm);
        return -2;
    }

    uint64_t total = m->sb.total_inodes;
    if (total > MDFS_BLOCK_SIZE * 8u) total = MDFS_BLOCK_SIZE * 8u;

    for (uint32_t i = 1; i < (uint32_t)total; i++) {
        uint32_t byte = i / 8;
        uint8_t bit = (uint8_t)(1u << (i % 8));
        if ((bm[byte] & bit) == 0) {
            bm[byte] |= bit;
            if (mdfs_block_write(m->vdrive_id, m->start_lba,
                                 m->sb.inode_bitmap_start, bm) != 0) {
                g_api->kfree(bm);
                return -3;
            }
            g_api->kfree(bm);
            *out_ino = i;
            return 0;
        }
    }

    g_api->kfree(bm);
    return -4;
}

static int mdfs_free_inode(const mdfs_mount_t *m, uint32_t ino) {
    if (!m || ino == 0) return -1;
    uint8_t *bm = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!bm) return -2;
    if (mdfs_block_read(m->vdrive_id, m->start_lba, m->sb.inode_bitmap_start,
                        bm) != 0) {
        g_api->kfree(bm);
        return -3;
    }
    uint32_t byte = ino / 8;
    uint8_t bit = (uint8_t)(1u << (ino % 8));
    bm[byte] &= (uint8_t)~bit;
    if (mdfs_block_write(m->vdrive_id, m->start_lba, m->sb.inode_bitmap_start,
                         bm) != 0) {
        g_api->kfree(bm);
        return -4;
    }
    g_api->kfree(bm);
    return 0;
}

static int mdfs_alloc_block(const mdfs_mount_t *m, uint64_t *out_block) {
    uint8_t *bm = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!bm) return -1;
    if (mdfs_block_read(m->vdrive_id, m->start_lba, m->sb.block_bitmap_start,
                        bm) != 0) {
        g_api->kfree(bm);
        return -2;
    }

    uint64_t start = m->sb.inode_table_start + m->sb.inode_table_blocks;
    uint64_t total = m->sb.total_blocks;
    if (total > MDFS_BLOCK_SIZE * 8u) total = MDFS_BLOCK_SIZE * 8u;

    for (uint64_t b = start; b < total; b++) {
        uint64_t byte = b / 8;
        uint8_t bit = (uint8_t)(1u << (b % 8));
        if ((bm[byte] & bit) == 0) {
            bm[byte] |= bit;
            if (mdfs_block_write(m->vdrive_id, m->start_lba,
                                 m->sb.block_bitmap_start, bm) != 0) {
                g_api->kfree(bm);
                return -3;
            }
            g_api->kfree(bm);
            *out_block = b;
            return 0;
        }
    }

    g_api->kfree(bm);
    return -4;
}

static int mdfs_free_block(const mdfs_mount_t *m, uint64_t bno) {
    if (!m || bno == 0) return -1;
    uint8_t *bm = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!bm) return -2;
    if (mdfs_block_read(m->vdrive_id, m->start_lba, m->sb.block_bitmap_start,
                        bm) != 0) {
        g_api->kfree(bm);
        return -3;
    }
    uint64_t byte = bno / 8;
    uint8_t bit = (uint8_t)(1u << (bno % 8));
    bm[byte] &= (uint8_t)~bit;
    if (mdfs_block_write(m->vdrive_id, m->start_lba, m->sb.block_bitmap_start,
                         bm) != 0) {
        g_api->kfree(bm);
        return -4;
    }
    g_api->kfree(bm);
    return 0;
}

// ---------------------------------------------------------------------------
// Directory entry-set helpers (MDFS v2).
static int mdfs_dir_lookup(const mdfs_mount_t *m, uint32_t dir_ino,
                           const char *name, uint32_t *out_ino,
                           uint8_t *out_type) {
    if (!m || !name || !name[0]) return -1;
    size_t req = m_strlen(name);
    if (req > MDFS_MAX_NAME) return -2;

    mdfs_inode_t dir;
    if (mdfs_read_inode(m, dir_ino, &dir) != 0) return -3;
    if ((dir.mode & 0xF000) != 0x4000) return -3;

    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return -4;

    for (uint32_t di = 0; di < MDFS_MAX_DIRECT; di++) {
        uint64_t bno = dir.direct[di];
        if (!bno) continue;
        if (mdfs_block_read(m->vdrive_id, m->start_lba, bno, blk) != 0) {
            g_api->kfree(blk);
            return -5;
        }

        for (uint32_t off = 0; off + MDFS_DIR_REC_SIZE <= MDFS_BLOCK_SIZE;) {
            mdfs_dir_primary_t *pr = (mdfs_dir_primary_t *)(blk + off);
            if (pr->rec_type == 0) break;
            uint32_t adv = (pr->rec_type == MDFS_DIRREC_PRIMARY &&
                            pr->record_count)
                               ? pr->record_count
                               : 1;

            if (pr->rec_type == MDFS_DIRREC_PRIMARY &&
                (pr->flags & MDFS_DIRFLAG_VALID) &&
                !(pr->flags & MDFS_DIRFLAG_DELETED)) {
                uint16_t nl = pr->name_len;
                if ((size_t)nl == req && nl <= MDFS_MAX_NAME) {
                    char tmp[MDFS_MAX_NAME + 1];
                    m_memset(tmp, 0, sizeof(tmp));
                    uint16_t copied = 0;
                    for (uint32_t ri = 1; ri < pr->record_count && copied < nl;
                         ri++) {
                        mdfs_dir_name_t *nr =
                            (mdfs_dir_name_t *)(blk + off +
                                                ri * MDFS_DIR_REC_SIZE);
                        if (nr->rec_type != MDFS_DIRREC_NAME) break;
                        uint16_t take = nl - copied;
                        if (take > 31) take = 31;
                        m_memcpy(tmp + copied, nr->name_bytes, take);
                        copied += take;
                    }
                    tmp[copied] = 0;
                    if (m_strcmp(tmp, name) == 0) {
                        if (out_ino) *out_ino = pr->inode;
                        if (out_type) *out_type = pr->entry_type;
                        g_api->kfree(blk);
                        return 0;
                    }
                }
            }
            off += adv * MDFS_DIR_REC_SIZE;
        }
    }

    g_api->kfree(blk);
    return -6;
}

static int mdfs_dir_list(const mdfs_mount_t *m, uint32_t dir_ino,
                         mdfs_dirent_t *out, int max_entries) {
    if (!m || !out || max_entries <= 0) return -1;

    mdfs_inode_t dir;
    if (mdfs_read_inode(m, dir_ino, &dir) != 0) return -2;
    if ((dir.mode & 0xF000) != 0x4000) return -2;

    int outc = 0;
    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return -3;

    for (uint32_t di = 0; di < MDFS_MAX_DIRECT; di++) {
        uint64_t bno = dir.direct[di];
        if (!bno) continue;
        if (mdfs_block_read(m->vdrive_id, m->start_lba, bno, blk) != 0) {
            g_api->kfree(blk);
            return -4;
        }

        for (uint32_t off = 0; off + MDFS_DIR_REC_SIZE <= MDFS_BLOCK_SIZE;) {
            mdfs_dir_primary_t *pr = (mdfs_dir_primary_t *)(blk + off);
            if (pr->rec_type == 0) break;
            uint32_t adv = (pr->rec_type == MDFS_DIRREC_PRIMARY &&
                            pr->record_count)
                               ? pr->record_count
                               : 1;

            if (pr->rec_type == MDFS_DIRREC_PRIMARY &&
                (pr->flags & MDFS_DIRFLAG_VALID) &&
                !(pr->flags & MDFS_DIRFLAG_DELETED)) {
                if (outc < max_entries) {
                    mdfs_dirent_t *de = &out[outc++];
                    m_memset(de, 0, sizeof(*de));
                    de->inode = pr->inode;
                    de->type = pr->entry_type;

                    uint16_t nl = pr->name_len;
                    if (nl > MDFS_MAX_NAME) nl = MDFS_MAX_NAME;
                    uint16_t copied = 0;
                    for (uint32_t ri = 1;
                         ri < pr->record_count && copied < nl; ri++) {
                        mdfs_dir_name_t *nr =
                            (mdfs_dir_name_t *)(blk + off +
                                                ri * MDFS_DIR_REC_SIZE);
                        if (nr->rec_type != MDFS_DIRREC_NAME) break;
                        uint16_t take = nl - copied;
                        if (take > 31) take = 31;
                        m_memcpy(de->name + copied, nr->name_bytes, take);
                        copied += take;
                    }
                    de->name[copied] = 0;
                }
            }
            off += adv * MDFS_DIR_REC_SIZE;
        }
    }

    g_api->kfree(blk);
    return outc;
}

static uint8_t mdfs_calc_record_count(uint16_t name_len) {
    uint32_t name_recs = ((uint32_t)name_len + 30u) / 31u;
    uint32_t total = 1 + name_recs;
    if (total > 255) total = 255;
    return (uint8_t)total;
}

static int mdfs_dir_add(const mdfs_mount_t *m, uint32_t dir_ino,
                        const char *name, uint32_t ino, uint8_t type) {
    if (!m || !name || !name[0]) return -1;
    size_t nl = m_strlen(name);
    if (nl > MDFS_MAX_NAME) return -2;

    mdfs_inode_t dir;
    if (mdfs_read_inode(m, dir_ino, &dir) != 0) return -3;

    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return -4;

    uint8_t rec_cnt = mdfs_calc_record_count((uint16_t)nl);
    uint32_t set_bytes = (uint32_t)rec_cnt * MDFS_DIR_REC_SIZE;

    for (uint32_t di = 0; di < MDFS_MAX_DIRECT; di++) {
        uint64_t bno = dir.direct[di];
        if (!bno) continue;
        if (mdfs_block_read(m->vdrive_id, m->start_lba, bno, blk) != 0) {
            g_api->kfree(blk);
            return -5;
        }

        for (uint32_t off = 0; off + set_bytes <= MDFS_BLOCK_SIZE;
             off += MDFS_DIR_REC_SIZE) {
            mdfs_dir_primary_t *pr = (mdfs_dir_primary_t *)(blk + off);
            if (pr->rec_type != 0) continue;

            m_memset(blk + off, 0, set_bytes);
            mdfs_dir_primary_t *w = (mdfs_dir_primary_t *)(blk + off);
            w->rec_type = MDFS_DIRREC_PRIMARY;
            w->flags = MDFS_DIRFLAG_VALID;
            w->entry_type = type;
            w->record_count = rec_cnt;
            w->inode = ino;
            w->name_len = (uint16_t)nl;
            w->checksum = 0;

            uint32_t pos = 0;
            for (uint32_t ri = 1; ri < rec_cnt; ri++) {
                mdfs_dir_name_t *nr =
                    (mdfs_dir_name_t *)(blk + off + ri * MDFS_DIR_REC_SIZE);
                nr->rec_type = MDFS_DIRREC_NAME;
                uint32_t take = (uint32_t)nl - pos;
                if (take > 31) take = 31;
                m_memcpy(nr->name_bytes, (const uint8_t *)name + pos, take);
                pos += take;
            }

            w->checksum = mdfs_crc32(blk + off, set_bytes);
            if (mdfs_block_write(m->vdrive_id, m->start_lba, bno, blk) != 0) {
                g_api->kfree(blk);
                return -6;
            }
            g_api->kfree(blk);
            return 0;
        }
    }

    g_api->kfree(blk);
    return -7;
}

static int mdfs_dir_remove(const mdfs_mount_t *m, uint32_t dir_ino,
                           const char *name) {
    if (!m || !name || !name[0]) return -1;
    size_t req = m_strlen(name);
    if (req > MDFS_MAX_NAME) return -2;

    mdfs_inode_t dir;
    if (mdfs_read_inode(m, dir_ino, &dir) != 0) return -3;

    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return -4;

    for (uint32_t di = 0; di < MDFS_MAX_DIRECT; di++) {
        uint64_t bno = dir.direct[di];
        if (!bno) continue;
        if (mdfs_block_read(m->vdrive_id, m->start_lba, bno, blk) != 0) {
            g_api->kfree(blk);
            return -5;
        }

        for (uint32_t off = 0; off + MDFS_DIR_REC_SIZE <= MDFS_BLOCK_SIZE;) {
            mdfs_dir_primary_t *pr = (mdfs_dir_primary_t *)(blk + off);
            if (pr->rec_type == 0) break;
            uint32_t adv = (pr->rec_type == MDFS_DIRREC_PRIMARY &&
                            pr->record_count)
                               ? pr->record_count
                               : 1;

            if (pr->rec_type == MDFS_DIRREC_PRIMARY &&
                (pr->flags & MDFS_DIRFLAG_VALID) &&
                !(pr->flags & MDFS_DIRFLAG_DELETED)) {
                uint16_t nl = pr->name_len;
                uint32_t set_bytes = (uint32_t)pr->record_count *
                                     MDFS_DIR_REC_SIZE;
                if ((size_t)nl == req && nl <= MDFS_MAX_NAME &&
                    off + set_bytes <= MDFS_BLOCK_SIZE) {
                    char tmp[MDFS_MAX_NAME + 1];
                    m_memset(tmp, 0, sizeof(tmp));
                    uint16_t copied = 0;
                    for (uint32_t ri = 1;
                         ri < pr->record_count && copied < nl; ri++) {
                        mdfs_dir_name_t *nr =
                            (mdfs_dir_name_t *)(blk + off +
                                                ri * MDFS_DIR_REC_SIZE);
                        if (nr->rec_type != MDFS_DIRREC_NAME) break;
                        uint16_t take = nl - copied;
                        if (take > 31) take = 31;
                        m_memcpy(tmp + copied, nr->name_bytes, take);
                        copied += take;
                    }
                    tmp[copied] = 0;

                    if (m_strcmp(tmp, name) == 0) {
                        pr->flags |= MDFS_DIRFLAG_DELETED;
                        pr->checksum = 0;
                        pr->checksum = mdfs_crc32(blk + off, set_bytes);
                        if (mdfs_block_write(m->vdrive_id, m->start_lba, bno,
                                             blk) != 0) {
                            g_api->kfree(blk);
                            return -6;
                        }
                        g_api->kfree(blk);
                        return 0;
                    }
                }
            }

            off += adv * MDFS_DIR_REC_SIZE;
        }
    }

    g_api->kfree(blk);
    return -7;
}

// Split an absolute path into its parent directory and leaf name.
static int mdfs_split_path(const char *path, char *parent, size_t parent_sz,
                           char *base, size_t base_sz) {
    if (!path || !parent || !base || parent_sz == 0 || base_sz == 0) return -1;

    size_t len = m_strlen(path);
    while (len > 0 && path[len - 1] == '/') len--;
    if (len == 0) return -2;

    size_t start = len;
    while (start > 0 && path[start - 1] != '/') start--;

    size_t blen = len - start;
    if (blen == 0 || blen >= base_sz) return -3;
    m_memcpy(base, path + start, blen);
    base[blen] = 0;

    if (start <= 1) {
        m_strncpy(parent, "/", parent_sz);
    } else {
        size_t plen = start - 1;
        if (plen >= parent_sz) plen = parent_sz - 1;
        m_memcpy(parent, path, plen);
        parent[plen] = 0;
    }
    return 0;
}

static int mdfs_lookup_path(const mdfs_mount_t *m, const char *path,
                            uint32_t *out_ino, uint8_t *out_type) {
    if (!m || !path) return -1;
    if (path[0] == 0 || (path[0] == '/' && path[1] == 0)) {
        if (out_ino) *out_ino = (uint32_t)m->sb.root_inode;
        if (out_type) *out_type = 2;
        return 0;
    }

    uint32_t cur = (uint32_t)m->sb.root_inode;
    uint8_t cur_type = 2;
    const char *p = path;
    if (*p == '/') p++;

    char name[MDFS_MAX_NAME + 1];
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;

        size_t n = 0;
        while (p[n] && p[n] != '/') {
            if (n >= MDFS_MAX_NAME) return -2;
            name[n] = p[n];
            n++;
        }
        name[n] = 0;

        uint32_t nxt = 0;
        uint8_t nt = 0;
        if (mdfs_dir_lookup(m, cur, name, &nxt, &nt) != 0) return -3;
        cur = nxt;
        cur_type = nt;

        p += n;
        if (*p == '/' && cur_type != 2) return -4;
    }

    if (out_ino) *out_ino = cur;
    if (out_type) *out_type = cur_type;
    return 0;
}

// ---------------------------------------------------------------------------
// Block map: 12 direct 4KiB blocks plus a single-indirect table of 64-bit
// block numbers (512 entries, ~2 MiB capacity in the v2 inode layout).
#define MDFS_PTRS_PER_BLOCK (MDFS_BLOCK_SIZE / 8u)
#define MDFS_MAX_FILE_BLOCKS ((uint64_t)MDFS_MAX_DIRECT + MDFS_PTRS_PER_BLOCK)
#define MDFS_MAX_FILE_BYTES (MDFS_MAX_FILE_BLOCKS * MDFS_BLOCK_SIZE)

static int mdfs_inode_get_block(const mdfs_mount_t *m, const mdfs_inode_t *ino,
                                uint64_t bi, uint64_t *out_bno) {
    if (!m || !ino || !out_bno) return -1;
    *out_bno = 0;
    if (bi < MDFS_MAX_DIRECT) {
        *out_bno = ino->direct[bi];
        return 0;
    }
    uint64_t idx = bi - MDFS_MAX_DIRECT;
    if (idx >= MDFS_PTRS_PER_BLOCK) return -1;
    if (!ino->indirect1) return 0;

    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return -1;
    if (mdfs_block_read(m->vdrive_id, m->start_lba, ino->indirect1, blk) != 0) {
        g_api->kfree(blk);
        return -1;
    }
    *out_bno = ((const uint64_t *)blk)[idx];
    g_api->kfree(blk);
    return 0;
}

static int mdfs_inode_set_block(const mdfs_mount_t *m, mdfs_inode_t *ino,
                                uint64_t bi, uint64_t bno) {
    if (!m || !ino) return -1;
    if (bi < MDFS_MAX_DIRECT) {
        ino->direct[bi] = bno;
        return 0;
    }
    uint64_t idx = bi - MDFS_MAX_DIRECT;
    if (idx >= MDFS_PTRS_PER_BLOCK) return -1;

    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return -1;
    if (!ino->indirect1) {
        uint64_t ind = 0;
        if (mdfs_alloc_block(m, &ind) != 0) {
            g_api->kfree(blk);
            return -1;
        }
        m_memset(blk, 0, MDFS_BLOCK_SIZE);
        if (mdfs_block_write(m->vdrive_id, m->start_lba, ind, blk) != 0) {
            (void)mdfs_free_block(m, ind);
            g_api->kfree(blk);
            return -1;
        }
        ino->indirect1 = ind;
    }

    if (mdfs_block_read(m->vdrive_id, m->start_lba, ino->indirect1, blk) != 0) {
        g_api->kfree(blk);
        return -1;
    }
    ((uint64_t *)blk)[idx] = bno;
    int rc = mdfs_block_write(m->vdrive_id, m->start_lba, ino->indirect1, blk);
    g_api->kfree(blk);
    return rc == 0 ? 0 : -1;
}

static void mdfs_free_inode_blocks(const mdfs_mount_t *m, mdfs_inode_t *ino) {
    if (!m || !ino) return;
    for (uint32_t i = 0; i < MDFS_MAX_DIRECT; i++) {
        if (ino->direct[i]) {
            (void)mdfs_free_block(m, ino->direct[i]);
            ino->direct[i] = 0;
        }
    }
    if (ino->indirect1) {
        uint64_t ind = ino->indirect1;
        uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
        if (blk) {
            if (mdfs_block_read(m->vdrive_id, m->start_lba, ind, blk) == 0) {
                uint64_t *tbl = (uint64_t *)blk;
                for (uint32_t i = 0; i < MDFS_PTRS_PER_BLOCK; i++) {
                    if (tbl[i]) (void)mdfs_free_block(m, tbl[i]);
                }
            }
            g_api->kfree(blk);
        }
        (void)mdfs_free_block(m, ind);
        ino->indirect1 = 0;
    }
}

// ---------------------------------------------------------------------------
// Write path. Mirrors src/fs/MDFS: entry-set directory mutation and the same
// v1 on-disk layout for mkfs. Supports truncate-on-overwrite and offset writes
// so the FD layer can stream files in chunks.
static int mdfs_write_file_impl(const mdfs_mount_t *m, const char *path,
                                const void *buffer, size_t size, size_t offset,
                                int truncate) {
    if (!m || !path || (!buffer && size != 0)) return -1;
    if (path[0] == 0 || (path[0] == '/' && path[1] == 0)) return -2;
    if (size > 0 &&
        ((uint64_t)offset > MDFS_MAX_FILE_BYTES ||
         (uint64_t)size > MDFS_MAX_FILE_BYTES - (uint64_t)offset))
        return -18;

    char parent[256];
    char base[MDFS_MAX_NAME + 1];
    if (mdfs_split_path(path, parent, sizeof(parent), base, sizeof(base)) != 0)
        return -3;

    uint32_t dir_ino = 0;
    uint8_t dir_type = 0;
    if (mdfs_lookup_path(m, parent, &dir_ino, &dir_type) != 0) return -4;
    if (dir_type != 2) return -5;

    uint32_t existing = 0;
    uint8_t existing_type = 0;
    int exists = (mdfs_dir_lookup(m, dir_ino, base, &existing,
                                  &existing_type) == 0);

    uint32_t ino_num = 0;
    if (exists) {
        if (existing_type != 1) return -6;
        ino_num = existing;
    } else {
        if (mdfs_alloc_inode(m, &ino_num) != 0) return -7;
        mdfs_inode_t ni;
        m_memset(&ni, 0, sizeof(ni));
        ni.mode = 0x8000;
        ni.link_count = 1;
        if (mdfs_write_inode(m, ino_num, &ni) != 0) return -8;
        if (mdfs_dir_add(m, dir_ino, base, ino_num, 1) != 0) return -9;
    }

    mdfs_inode_t ino;
    if (mdfs_read_inode(m, ino_num, &ino) != 0) return -10;

    if (truncate) {
        mdfs_free_inode_blocks(m, &ino);
        ino.size_bytes = 0;
    }

    uint64_t end_off = (uint64_t)offset + (uint64_t)size;
    uint64_t new_size = ino.size_bytes;
    if (size > 0 && end_off > new_size) new_size = end_off;

    uint8_t *blk = NULL;
    if (size > 0) {
        blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
        if (!blk) return -11;

        size_t done = 0;
        while (done < size) {
            uint64_t fpos = (uint64_t)offset + (uint64_t)done;
            uint64_t bi = fpos / MDFS_BLOCK_SIZE;
            size_t boff = (size_t)(fpos % MDFS_BLOCK_SIZE);
            size_t chunk = MDFS_BLOCK_SIZE - boff;
            if (chunk > size - done) chunk = size - done;

            uint64_t bno = 0;
            if (mdfs_inode_get_block(m, &ino, bi, &bno) != 0) {
                g_api->kfree(blk);
                return -15;
            }
            int existed = (bno != 0);
            if (!existed) {
                if (mdfs_alloc_block(m, &bno) != 0) {
                    g_api->kfree(blk);
                    return -13;
                }
                if (mdfs_inode_set_block(m, &ino, bi, bno) != 0) {
                    (void)mdfs_free_block(m, bno);
                    g_api->kfree(blk);
                    return -14;
                }
                m_memset(blk, 0, MDFS_BLOCK_SIZE);
            } else {
                if (mdfs_block_read(m->vdrive_id, m->start_lba, bno, blk) != 0) {
                    g_api->kfree(blk);
                    return -15;
                }
            }
            m_memcpy(blk + boff, (const uint8_t *)buffer + done, chunk);
            if (mdfs_block_write(m->vdrive_id, m->start_lba, bno, blk) != 0) {
                g_api->kfree(blk);
                return -16;
            }
            done += chunk;
        }

        g_api->kfree(blk);
    }

    ino.size_bytes = new_size;
    if (mdfs_write_inode(m, ino_num, &ino) != 0) return -17;

    return 0;
}

static int mdfs_create_file_impl(const mdfs_mount_t *m, const char *path,
                                 int truncate) {
    if (!m || !path) return -1;

    uint32_t ino = 0;
    uint8_t typ = 0;
    if (mdfs_lookup_path(m, path, &ino, &typ) == 0) {
        if (typ != 1) return -2;
        if (!truncate) return 0;
    }
    return mdfs_write_file_impl(m, path, NULL, 0, 0, truncate ? 1 : 0);
}

static int mdfs_mkdir_impl(const mdfs_mount_t *m, const char *path) {
    if (!m || !path) return -1;
    if (path[0] == 0 || (path[0] == '/' && path[1] == 0)) return -2;

    char parent[256];
    char base[MDFS_MAX_NAME + 1];
    if (mdfs_split_path(path, parent, sizeof(parent), base, sizeof(base)) != 0)
        return -3;

    uint32_t dir_ino = 0;
    uint8_t dir_type = 0;
    if (mdfs_lookup_path(m, parent, &dir_ino, &dir_type) != 0) return -4;
    if (dir_type != 2) return -5;

    uint32_t existing = 0;
    uint8_t existing_type = 0;
    if (mdfs_dir_lookup(m, dir_ino, base, &existing, &existing_type) == 0)
        return (existing_type == 2) ? 0 : -6;

    uint32_t ino_num = 0;
    if (mdfs_alloc_inode(m, &ino_num) != 0) return -7;

    uint64_t bno = 0;
    if (mdfs_alloc_block(m, &bno) != 0) return -8;

    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return -9;
    m_memset(blk, 0, MDFS_BLOCK_SIZE);
    if (mdfs_block_write(m->vdrive_id, m->start_lba, bno, blk) != 0) {
        g_api->kfree(blk);
        return -10;
    }
    g_api->kfree(blk);

    mdfs_inode_t ni;
    m_memset(&ni, 0, sizeof(ni));
    ni.mode = 0x4000;
    ni.link_count = 1;
    ni.size_bytes = 0;
    ni.direct[0] = bno;
    if (mdfs_write_inode(m, ino_num, &ni) != 0) return -11;

    if (mdfs_dir_add(m, dir_ino, base, ino_num, 2) != 0) return -12;
    return 0;
}

static int mdfs_rmdir_impl(const mdfs_mount_t *m, const char *path) {
    if (!m || !path) return -1;
    if (path[0] == 0 || (path[0] == '/' && path[1] == 0)) return -2;

    char parent[256];
    char base[MDFS_MAX_NAME + 1];
    if (mdfs_split_path(path, parent, sizeof(parent), base, sizeof(base)) != 0)
        return -3;

    uint32_t pino = 0;
    uint8_t ptype = 0;
    if (mdfs_lookup_path(m, parent, &pino, &ptype) != 0) return -4;
    if (ptype != 2) return -5;

    uint32_t ino = 0;
    uint8_t typ = 0;
    if (mdfs_dir_lookup(m, pino, base, &ino, &typ) != 0) return -6;
    if (typ != 2) return -7;

    mdfs_dirent_t tmp;
    int c = mdfs_dir_list(m, ino, &tmp, 1);
    if (c < 0) return -8;
    if (c > 0) return -9;

    mdfs_inode_t din;
    if (mdfs_read_inode(m, ino, &din) != 0) return -10;

    if (mdfs_dir_remove(m, pino, base) != 0) return -11;

    mdfs_free_inode_blocks(m, &din);

    mdfs_inode_t z;
    m_memset(&z, 0, sizeof(z));
    (void)mdfs_write_inode(m, ino, &z);
    (void)mdfs_free_inode(m, ino);
    return 0;
}

static int mdfs_unlink_impl(const mdfs_mount_t *m, const char *path) {
    if (!m || !path) return -1;
    if (path[0] == 0 || (path[0] == '/' && path[1] == 0)) return -2;

    char parent[256];
    char base[MDFS_MAX_NAME + 1];
    if (mdfs_split_path(path, parent, sizeof(parent), base, sizeof(base)) != 0)
        return -3;

    uint32_t pino = 0;
    uint8_t ptype = 0;
    if (mdfs_lookup_path(m, parent, &pino, &ptype) != 0) return -4;
    if (ptype != 2) return -5;

    uint32_t ino = 0;
    uint8_t typ = 0;
    if (mdfs_dir_lookup(m, pino, base, &ino, &typ) != 0) return -6;
    if (typ != 1) return -7;

    mdfs_inode_t fin;
    if (mdfs_read_inode(m, ino, &fin) != 0) return -8;

    if (mdfs_dir_remove(m, pino, base) != 0) return -9;

    mdfs_free_inode_blocks(m, &fin);

    mdfs_inode_t z;
    m_memset(&z, 0, sizeof(z));
    (void)mdfs_write_inode(m, ino, &z);
    (void)mdfs_free_inode(m, ino);
    return 0;
}

// 1 when `path` is the same as `parent` or below it.
static int mdfs_path_is_below(const char *path, const char *parent) {
    if (!path || !parent) return 0;
    size_t n = m_strlen(parent);
    if (n == 0) return 0;
    for (size_t i = 0; i < n; i++) {
        if (path[i] != parent[i]) return 0;
    }
    return path[n] == '/' || path[n] == 0;
}

// Free every data block owned by `ino`, then clear and release the inode.
static int mdfs_release_inode(const mdfs_mount_t *m, uint32_t ino) {
    mdfs_inode_t in;
    if (mdfs_read_inode(m, ino, &in) != 0) return -1;

    mdfs_free_inode_blocks(m, &in);

    mdfs_inode_t z;
    m_memset(&z, 0, sizeof(z));
    (void)mdfs_write_inode(m, ino, &z);
    (void)mdfs_free_inode(m, ino);
    return 0;
}

static int mdfs_rename_impl(const mdfs_mount_t *m, const char *old_path,
                            const char *new_path) {
    if (!m || !old_path || !new_path) return -1;
    if (old_path[0] == 0 || new_path[0] == 0) return -2;
    if ((old_path[0] == '/' && old_path[1] == 0) ||
        (new_path[0] == '/' && new_path[1] == 0))
        return -3;

    if (m_strcmp(old_path, new_path) == 0) return 0;

    uint32_t src_ino = 0;
    uint8_t src_type = 0;
    if (mdfs_lookup_path(m, old_path, &src_ino, &src_type) != 0) return -4;

    char old_parent[256];
    char new_parent[256];
    char old_base[MDFS_MAX_NAME + 1];
    char new_base[MDFS_MAX_NAME + 1];
    if (mdfs_split_path(old_path, old_parent, sizeof(old_parent),
                        old_base, sizeof(old_base)) != 0)
        return -5;
    if (mdfs_split_path(new_path, new_parent, sizeof(new_parent),
                        new_base, sizeof(new_base)) != 0)
        return -5;

    uint32_t old_dir = 0;
    uint32_t new_dir = 0;
    uint8_t old_type = 0;
    uint8_t new_type = 0;
    if (mdfs_lookup_path(m, old_parent, &old_dir, &old_type) != 0) return -6;
    if (mdfs_lookup_path(m, new_parent, &new_dir, &new_type) != 0) return -6;
    if (old_type != 2 || new_type != 2) return -6;

    if (old_dir == new_dir && m_strcmp(old_base, new_base) == 0) return 0;

    if (src_type == 2) {
        if (mdfs_path_is_below(new_path, old_path)) return -7;
        if (mdfs_path_is_below(old_path, new_path)) return -7;
    }

    uint32_t dst_ino = 0;
    uint8_t dst_type = 0;
    if (mdfs_dir_lookup(m, new_dir, new_base, &dst_ino, &dst_type) == 0) {
        if (dst_ino == src_ino) return 0;
        if (src_type != dst_type) return -8;
        if (dst_type == 2) {
            mdfs_dirent_t tmp;
            int c = mdfs_dir_list(m, dst_ino, &tmp, 1);
            if (c < 0) return -9;
            if (c > 0) return -9;
        }
        if (mdfs_dir_remove(m, new_dir, new_base) != 0) return -10;
        if (mdfs_release_inode(m, dst_ino) != 0) return -11;
    }

    if (mdfs_dir_add(m, new_dir, new_base, src_ino, src_type) != 0)
        return -12;
    if (mdfs_dir_remove(m, old_dir, old_base) != 0) return -13;

    return 0;
}

static int mdfs_mkfs_impl(int vdrive_id, uint32_t partition_lba,
                          uint32_t partition_sectors,
                          const char *volume_label) {
    (void)volume_label;

    if (partition_sectors < (MDFS_BLOCK_SIZE / 512u) * 32u) return -1;

    uint64_t total_blocks = (uint64_t)partition_sectors /
                            (MDFS_BLOCK_SIZE / 512u);

    // block0 reserved, block1 super, block2 backup, block3 block bitmap,
    // block4 inode bitmap, blocks 5..12 inode table, data after.
    uint64_t block_bitmap_start = 3;
    uint64_t inode_bitmap_start = 4;
    uint64_t inode_table_start = 5;
    uint64_t inode_table_blocks = 8;

    uint64_t meta_end = inode_table_start + inode_table_blocks;
    if (meta_end >= total_blocks) return -2;

    uint64_t total_inodes = inode_table_blocks *
                            (MDFS_BLOCK_SIZE / MDFS_INODE_SIZE);

    mdfs_superblock_t sb;
    m_memset(&sb, 0, sizeof(sb));
    sb.magic = MDFS_MAGIC;
    sb.version = MDFS_VERSION;
    sb.block_size = MDFS_BLOCK_SIZE;
    sb.total_blocks = total_blocks;
    sb.free_blocks = total_blocks - meta_end;
    sb.total_inodes = total_inodes;
    sb.free_inodes = total_inodes - 1; // root inode allocated
    sb.block_bitmap_start = block_bitmap_start;
    sb.block_bitmap_blocks = 1;
    sb.inode_bitmap_start = inode_bitmap_start;
    sb.inode_bitmap_blocks = 1;
    sb.inode_table_start = inode_table_start;
    sb.inode_table_blocks = inode_table_blocks;
    sb.root_inode = 1;

    sb.checksum = 0;
    sb.checksum = mdfs_crc32(&sb, sizeof(sb));

    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return -3;

    m_memset(blk, 0, MDFS_BLOCK_SIZE);
    m_memcpy(blk, &sb, sizeof(sb));
    if (mdfs_block_write(vdrive_id, partition_lba, 1, blk) != 0) {
        g_api->kfree(blk);
        return -4;
    }
    if (mdfs_block_write(vdrive_id, partition_lba, 2, blk) != 0) {
        g_api->kfree(blk);
        return -5;
    }

    uint64_t root_dir_block = meta_end;
    if (root_dir_block >= total_blocks) {
        g_api->kfree(blk);
        return -2;
    }

    m_memset(blk, 0, MDFS_BLOCK_SIZE);
    for (uint64_t b = 0; b < meta_end; b++)
        blk[b / 8] |= (uint8_t)(1u << (b % 8));
    blk[root_dir_block / 8] |= (uint8_t)(1u << (root_dir_block % 8));
    if (sb.free_blocks > 0) sb.free_blocks--;
    if (mdfs_block_write(vdrive_id, partition_lba, block_bitmap_start, blk) !=
        0) {
        g_api->kfree(blk);
        return -6;
    }

    m_memset(blk, 0, MDFS_BLOCK_SIZE);
    blk[0] |= 0x02; // inode #1 (root)
    if (mdfs_block_write(vdrive_id, partition_lba, inode_bitmap_start, blk) !=
        0) {
        g_api->kfree(blk);
        return -7;
    }

    m_memset(blk, 0, MDFS_BLOCK_SIZE);
    for (uint64_t i = 0; i < inode_table_blocks; i++) {
        if (mdfs_block_write(vdrive_id, partition_lba,
                             inode_table_start + i, blk) != 0) {
            g_api->kfree(blk);
            return -8;
        }
    }

    mdfs_inode_t root;
    m_memset(&root, 0, sizeof(root));
    root.mode = 0x4000;
    root.link_count = 1;
    root.direct[0] = root_dir_block;

    uint64_t byte_off = (uint64_t)sb.root_inode * MDFS_INODE_SIZE;
    uint64_t inode_blk = inode_table_start + (byte_off / MDFS_BLOCK_SIZE);
    uint64_t inode_off = byte_off % MDFS_BLOCK_SIZE;

    m_memset(blk, 0, MDFS_BLOCK_SIZE);
    if (mdfs_block_read(vdrive_id, partition_lba, inode_blk, blk) != 0) {
        g_api->kfree(blk);
        return -9;
    }
    m_memcpy(blk + inode_off, &root, sizeof(root));
    if (mdfs_block_write(vdrive_id, partition_lba, inode_blk, blk) != 0) {
        g_api->kfree(blk);
        return -10;
    }

    m_memset(blk, 0, MDFS_BLOCK_SIZE);
    if (mdfs_block_write(vdrive_id, partition_lba, root_dir_block, blk) != 0) {
        g_api->kfree(blk);
        return -11;
    }

    // Seed content matching the in-kernel formatter.
    mdfs_mount_t tmp;
    m_memset(&tmp, 0, sizeof(tmp));
    tmp.in_use = 1;
    tmp.vdrive_id = vdrive_id;
    tmp.start_lba = partition_lba;
    tmp.sb = sb;

    uint32_t lf_ino = 0;
    if (mdfs_alloc_inode(&tmp, &lf_ino) == 0) {
        uint64_t lf_block = 0;
        if (mdfs_alloc_block(&tmp, &lf_block) == 0) {
            m_memset(blk, 0, MDFS_BLOCK_SIZE);
            (void)mdfs_block_write(vdrive_id, partition_lba, lf_block, blk);
            mdfs_inode_t lf;
            m_memset(&lf, 0, sizeof(lf));
            lf.mode = 0x4000;
            lf.link_count = 1;
            lf.direct[0] = lf_block;
            (void)mdfs_write_inode(&tmp, lf_ino, &lf);
            (void)mdfs_dir_add(&tmp, (uint32_t)sb.root_inode, "lost+found",
                               lf_ino, 2);
        }
    }

    uint32_t tf_ino = 0;
    if (mdfs_alloc_inode(&tmp, &tf_ino) == 0) {
        const char *msg = "MDFS OK\n";
        size_t msg_len = m_strlen(msg);
        uint64_t fb = 0;
        if (mdfs_alloc_block(&tmp, &fb) == 0) {
            m_memset(blk, 0, MDFS_BLOCK_SIZE);
            m_memcpy(blk, msg, msg_len);
            (void)mdfs_block_write(vdrive_id, partition_lba, fb, blk);
            mdfs_inode_t fi;
            m_memset(&fi, 0, sizeof(fi));
            fi.mode = 0x8000;
            fi.link_count = 1;
            fi.direct[0] = fb;
            fi.size_bytes = msg_len;
            (void)mdfs_write_inode(&tmp, tf_ino, &fi);
            (void)mdfs_dir_add(&tmp, (uint32_t)sb.root_inode, "test.txt",
                               tf_ino, 1);
        }
    }

    sb.checksum = 0;
    sb.checksum = mdfs_crc32(&sb, sizeof(sb));
    m_memset(blk, 0, MDFS_BLOCK_SIZE);
    m_memcpy(blk, &sb, sizeof(sb));
    if (mdfs_block_write(vdrive_id, partition_lba, 1, blk) != 0) {
        g_api->kfree(blk);
        return -12;
    }
    if (mdfs_block_write(vdrive_id, partition_lba, 2, blk) != 0) {
        g_api->kfree(blk);
        return -13;
    }

    g_api->kfree(blk);
    return 0;
}

// ---------------------------------------------------------------------------
static int mdfs_probe(int vdrive_id, uint32_t partition_lba) {
    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return 0;
    int ok = 0;
    if (mdfs_block_read(vdrive_id, partition_lba, 1, blk) == 0) {
        mdfs_superblock_t *sb = (mdfs_superblock_t *)blk;
        if (sb->magic == MDFS_MAGIC && sb->version == MDFS_VERSION &&
            sb->block_size == MDFS_BLOCK_SIZE) {
            ok = 1;
        }
    }
    g_api->kfree(blk);
    return ok;
}

static int mdfs_mount(int vdrive_id, uint32_t partition_lba,
                      fs_mount_t *mount) {
    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return -1;
    if (mdfs_block_read(vdrive_id, partition_lba, 1, blk) != 0) {
        g_api->kfree(blk);
        return -2;
    }

    mdfs_superblock_t sb;
    m_memcpy(&sb, blk, sizeof(sb));
    g_api->kfree(blk);

    if (sb.magic != MDFS_MAGIC) return -3;
    if (sb.version != MDFS_VERSION) return -4;
    if (sb.block_size != MDFS_BLOCK_SIZE) return -5;

    mdfs_init_once();
    int handle = mdfs_alloc_handle();
    if (handle < 0) return handle;

    mdfs_mount_t *m = &g_mdfs[handle];
    m->in_use = 1;
    m->vdrive_id = vdrive_id;
    m->start_lba = partition_lba;
    m->sb = sb;

    // Core owns mount->type (FS_TYPE_EXTERNAL) and ext_ops/ext_name.
    mount->handle = handle;
    mount->valid = 1;

    if (g_api->com_write_string) {
        char nb[16];
        g_api->com_write_string(COM1_PORT, "[SQRM-MDFS] mount vDrive=");
        u32_to_dec(nb, sizeof(nb), (uint32_t)vdrive_id);
        g_api->com_write_string(COM1_PORT, nb);
        g_api->com_write_string(COM1_PORT, " root_inode=");
        u32_to_dec(nb, sizeof(nb), (uint32_t)sb.root_inode);
        g_api->com_write_string(COM1_PORT, nb);
        g_api->com_write_string(COM1_PORT, "\n");
    }
    return 0;
}

static void mdfs_unmount(fs_mount_t *mount) {
    if (!mount) return;
    if (mdfs_valid_handle(mount->handle)) {
        g_mdfs[mount->handle].in_use = 0;
    }
}

static int mdfs_mkfs(int vdrive_id, uint32_t partition_lba,
                     uint32_t partition_sectors, const char *volume_label) {
    return mdfs_mkfs_impl(vdrive_id, partition_lba, partition_sectors,
                          volume_label);
}

// ---------------------------------------------------------------------------
static int mdfs_read_file(fs_mount_t *mount, const char *path, void *buffer,
                          size_t buffer_size, size_t *bytes_read) {
    if (bytes_read) *bytes_read = 0;
    if (!mount || !mount->valid || !path || !buffer) return -1;
    if (!mdfs_valid_handle(mount->handle)) return -1;

    mdfs_mount_t *m = &g_mdfs[mount->handle];
    uint32_t ino_n = 0;
    uint8_t typ = 0;
    if (mdfs_lookup_path(m, path, &ino_n, &typ) != 0) return -2;
    if (typ != 1) return -3;

    mdfs_inode_t ino;
    if (mdfs_read_inode(m, ino_n, &ino) != 0) return -4;

    size_t to_read = (size_t)ino.size_bytes;
    if (to_read > buffer_size) to_read = buffer_size;

    uint8_t *blk = (uint8_t *)g_api->kmalloc(MDFS_BLOCK_SIZE);
    if (!blk) return -5;

    size_t done = 0;
    while (done < to_read) {
        uint64_t bi = done / MDFS_BLOCK_SIZE;
        size_t boff = (size_t)(done % MDFS_BLOCK_SIZE);
        uint64_t bno = 0;
        if (mdfs_inode_get_block(m, &ino, bi, &bno) != 0) {
            g_api->kfree(blk);
            return -6;
        }
        size_t chunk = MDFS_BLOCK_SIZE - boff;
        if (chunk > (to_read - done)) chunk = to_read - done;
        if (bno) {
            if (mdfs_block_read(m->vdrive_id, m->start_lba, bno, blk) != 0) {
                g_api->kfree(blk);
                return -6;
            }
            m_memcpy((uint8_t *)buffer + done, blk + boff, chunk);
        } else {
            m_memset((uint8_t *)buffer + done, 0, chunk);
        }
        done += chunk;
    }

    g_api->kfree(blk);
    if (bytes_read) *bytes_read = done;
    return 0;
}

static int mdfs_write_file(fs_mount_t *mount, const char *path,
                           const void *buffer, size_t size) {
    if (!mount || !mount->valid || !mdfs_valid_handle(mount->handle)) return -1;
    return mdfs_write_file_impl(&g_mdfs[mount->handle], path, buffer, size,
                                0, 1);
}

static int mdfs_write_file_at(fs_mount_t *mount, const char *path,
                              const void *buffer, size_t size, size_t offset) {
    if (!mount || !mount->valid || !mdfs_valid_handle(mount->handle)) return -1;
    return mdfs_write_file_impl(&g_mdfs[mount->handle], path, buffer, size,
                                offset, 0);
}

static int mdfs_create_file(fs_mount_t *mount, const char *path, int truncate) {
    if (!mount || !mount->valid || !mdfs_valid_handle(mount->handle)) return -1;
    return mdfs_create_file_impl(&g_mdfs[mount->handle], path, truncate);
}

static int mdfs_stat(fs_mount_t *mount, const char *path, fs_file_info_t *info) {
    if (!info || !mount || !mount->valid) return -1;
    if (!mdfs_valid_handle(mount->handle)) return -1;

    mdfs_mount_t *m = &g_mdfs[mount->handle];
    m_memset(info, 0, sizeof(*info));
    m_strncpy(info->name, path ? path : "/", sizeof(info->name));

    if (!path || path[0] == 0 || (path[0] == '/' && path[1] == 0)) {
        info->is_directory = 1;
        return 0;
    }

    uint32_t ino_n = 0;
    uint8_t typ = 0;
    if (mdfs_lookup_path(m, path, &ino_n, &typ) != 0) return -2;

    info->is_directory = (typ == 2);
    if (typ == 1) {
        mdfs_inode_t ino;
        if (mdfs_read_inode(m, ino_n, &ino) == 0) {
            info->size = (uint32_t)ino.size_bytes;
        }
    }
    return 0;
}

static int mdfs_file_exists(fs_mount_t *mount, const char *path) {
    if (!mount || !mount->valid || !mdfs_valid_handle(mount->handle)) return 0;
    uint32_t ino = 0;
    uint8_t typ = 0;
    if (mdfs_lookup_path(&g_mdfs[mount->handle], path, &ino, &typ) != 0) return 0;
    return typ == 1 ? 1 : 0;
}

static int mdfs_dir_exists(fs_mount_t *mount, const char *path) {
    if (!mount || !mount->valid || !mdfs_valid_handle(mount->handle)) return 0;
    uint32_t ino = 0;
    uint8_t typ = 0;
    if (mdfs_lookup_path(&g_mdfs[mount->handle], path, &ino, &typ) != 0) return 0;
    return typ == 2 ? 1 : 0;
}

static int mdfs_list_directory(fs_mount_t *mount, const char *path) {
    (void)mount; (void)path;
    return -1;
}

static int mdfs_mkdir(fs_mount_t *m, const char *p) {
    if (!m || !m->valid || !mdfs_valid_handle(m->handle)) return -1;
    return mdfs_mkdir_impl(&g_mdfs[m->handle], p);
}

static int mdfs_rmdir(fs_mount_t *m, const char *p) {
    if (!m || !m->valid || !mdfs_valid_handle(m->handle)) return -1;
    return mdfs_rmdir_impl(&g_mdfs[m->handle], p);
}

static int mdfs_unlink(fs_mount_t *m, const char *p) {
    if (!m || !m->valid || !mdfs_valid_handle(m->handle)) return -1;
    return mdfs_unlink_impl(&g_mdfs[m->handle], p);
}

static int mdfs_rename(fs_mount_t *m, const char *old_path,
                       const char *new_path) {
    if (!m || !m->valid || !mdfs_valid_handle(m->handle)) return -1;
    return mdfs_rename_impl(&g_mdfs[m->handle], old_path, new_path);
}

static fs_dir_t *mdfs_opendir(fs_mount_t *mount, const char *path) {
    if (!mount || !mount->valid || !mdfs_valid_handle(mount->handle))
        return NULL;

    mdfs_mount_t *m = &g_mdfs[mount->handle];
    uint32_t ino = 0;
    uint8_t typ = 0;
    if (mdfs_lookup_path(m, path ? path : "/", &ino, &typ) != 0) return NULL;
    if (typ != 2) return NULL;

    fs_dir_t *dir = (fs_dir_t *)g_api->kmalloc(sizeof(fs_dir_t));
    if (!dir) return NULL;
    m_memset(dir, 0, sizeof(*dir));

    mdfs_dir_ctx_t *ctx = (mdfs_dir_ctx_t *)g_api->kmalloc(sizeof(*ctx));
    if (!ctx) { g_api->kfree(dir); return NULL; }
    m_memset(ctx, 0, sizeof(*ctx));

    // One entry per record would over-allocate (each mdfs_dirent_t carries a
    // full 256-byte name); bound the listing to a practical directory size.
    int cap = 256;
    ctx->entries = (mdfs_dirent_t *)g_api->kmalloc(
        (size_t)cap * sizeof(mdfs_dirent_t));
    if (!ctx->entries) {
        g_api->kfree(ctx);
        g_api->kfree(dir);
        return NULL;
    }

    ctx->total = mdfs_dir_list(m, ino, ctx->entries, cap);
    if (ctx->total < 0) ctx->total = 0;

    dir->mount = mount;
    dir->fs_specific = ctx;
    return dir;
}

static int mdfs_readdir(fs_dir_t *dir, fs_dirent_t *entry) {
    if (!dir || !entry || !dir->fs_specific) return -1;
    mdfs_dir_ctx_t *ctx = (mdfs_dir_ctx_t *)dir->fs_specific;
    if (ctx->pos >= ctx->total) return 0;

    mdfs_dirent_t *src = &ctx->entries[ctx->pos];
    m_memset(entry, 0, sizeof(*entry));
    m_strncpy(entry->name, src->name, sizeof(entry->name));
    entry->size = 0;
    entry->is_directory = (src->type == 2) ? 1 : 0;
    ctx->pos++;
    dir->position++;
    return 1;
}

static void mdfs_closedir(fs_dir_t *dir) {
    if (!dir) return;
    if (dir->fs_specific) {
        mdfs_dir_ctx_t *ctx = (mdfs_dir_ctx_t *)dir->fs_specific;
        if (ctx->entries) g_api->kfree(ctx->entries);
        g_api->kfree(ctx);
    }
    g_api->kfree(dir);
}

/* inode.flags bit: permission bits were set explicitly. Older inodes (and the
 * root made by mkfs) don't have it and read as 0755. */
#define MDFS_INODE_HAS_PERMS 1u

static int mdfs_get_perm(fs_mount_t *mount, const char *path, uint32_t *mode,
                         uint32_t *uid, uint32_t *gid) {
    if (!mount || !mount->valid || !mdfs_valid_handle(mount->handle)) return -1;
    mdfs_mount_t *m = &g_mdfs[mount->handle];
    uint32_t n = 0;
    uint8_t typ = 0;
    mdfs_inode_t in;
    if (mdfs_lookup_path(m, path, &n, &typ) != 0) return -2;
    if (mdfs_read_inode(m, n, &in) != 0) return -1;
    *mode = (in.flags & MDFS_INODE_HAS_PERMS) ? (in.mode & 07777u) : 0755u;
    *uid = in.uid;
    *gid = in.gid;
    return 0;
}

static int mdfs_set_perm(fs_mount_t *mount, const char *path, uint32_t mode,
                         uint32_t uid, uint32_t gid) {
    if (!mount || !mount->valid || !mdfs_valid_handle(mount->handle)) return -1;
    mdfs_mount_t *m = &g_mdfs[mount->handle];
    uint32_t n = 0;
    uint8_t typ = 0;
    mdfs_inode_t in;
    if (mdfs_lookup_path(m, path, &n, &typ) != 0) return -2;
    if (mdfs_read_inode(m, n, &in) != 0) return -1;
    in.mode = (uint16_t)((in.mode & 0xF000u) | (mode & 07777u));
    in.flags |= MDFS_INODE_HAS_PERMS;
    in.uid = uid;
    in.gid = gid;
    return mdfs_write_inode(m, n, &in) != 0 ? -1 : 0;
}

static const fs_ext_driver_ops_t g_mdfs_ops = {
    .probe = mdfs_probe,
    .mount = mdfs_mount,
    .unmount = mdfs_unmount,
    .mkfs = mdfs_mkfs,
    .read_file = mdfs_read_file,
    .write_file = mdfs_write_file,
    .create_file = mdfs_create_file,
    .write_file_at = mdfs_write_file_at,
    .stat = mdfs_stat,
    .file_exists = mdfs_file_exists,
    .directory_exists = mdfs_dir_exists,
    .list_directory = mdfs_list_directory,
    .mkdir = mdfs_mkdir,
    .rmdir = mdfs_rmdir,
    .unlink = mdfs_unlink,
    .rename = mdfs_rename,
    .opendir = mdfs_opendir,
    .readdir = mdfs_readdir,
    .closedir = mdfs_closedir,
    .get_perm = mdfs_get_perm,
    .set_perm = mdfs_set_perm,
};

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    g_api = api;
    if (!api || api->abi_version != 1) return -1;
    if (!api->fs_register_driver) return -2;
    if (!api->block_get_handle_for_vdrive || !api->block_read) return -3;

    int r = api->fs_register_driver("mdfs", &g_mdfs_ops);
    if (api->com_write_string) {
        api->com_write_string(COM1_PORT, "[SQRM-MDFS] registered rc=");
        char nb[16];
        u32_to_dec(nb, sizeof(nb), (uint32_t)(r < 0 ? 0u : (uint32_t)r));
        api->com_write_string(COM1_PORT, nb);
        api->com_write_string(COM1_PORT, "\n");
    }
    return r;
}