#include <stdint.h>
#include <stddef.h>

#include "moduos/kernel/sqrm.h"
#include "moduos/fs/fs.h"
#include "moduos/kernel/COM/com.h"

/*
 * ext2 filesystem driver for ModuOS.
 *
 * Supports standard rev1 ext2 filesystems with multiple block groups,
 * 1 KiB / 2 KiB / 4 KiB blocks, 128-byte or larger inodes, direct,
 * single-, double- and triple-indirect file blocks, and the common
 * read/write/directory operations exposed by the VFS.
 */

static void *m_memset(void *dest, int val, size_t len) {
    uint8_t *p = (uint8_t*)dest;
    for (size_t i = 0; i < len; i++) p[i] = (uint8_t)val;
    return dest;
}

static void *m_memcpy(void *dest, const void *src, size_t len) {
    uint8_t *d = (uint8_t*)dest;
    const uint8_t *s = (const uint8_t*)src;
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

static char *m_strncat(char *dst, const char *src, size_t n) {
    if (!dst || n == 0) return dst;
    size_t dl = m_strlen(dst);
    if (dl >= n) return dst;
    size_t i = 0;
    if (src) {
        for (; dl + i + 1 < n && src[i]; i++) dst[dl + i] = src[i];
    }
    dst[dl + i] = 0;
    return dst;
}

static void i32_to_dec(char *out, size_t out_sz, int32_t v);

static const sqrm_module_desc_t sqrm_module_desc = {
    .abi_version = 1,
    .type = SQRM_TYPE_FS,
    .name = "ext2",
};

static const sqrm_kernel_api_t *g_api;

#define EXT2_SUPERBLOCK_OFF       1024u
#define EXT2_MAGIC                0xEF53u
#define EXT2_ROOT_INO             2u
#define EXT2_LOST_FOUND_INO       11u
#define EXT2_FIRST_INO_DEFAULT    11u
#define EXT2_INODE_SIZE_MIN       128u

#define EXT2_FEATURE_COMPAT_NONE       0x0000u
#define EXT2_FEATURE_INCOMPAT_FILETYPE 0x0002u
#define EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER 0x0001u

#define EXT2_MODE_DIR  0x4000u
#define EXT2_MODE_FILE 0x8000u
#define EXT2_MODE_LINK 0xA000u

typedef struct __attribute__((packed)) {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count;
    uint32_t s_r_blocks_count;
    uint32_t s_free_blocks_count;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;
    int32_t  s_log_frag_size;
    uint32_t s_blocks_per_group;
    uint32_t s_frags_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_mtime;
    uint32_t s_wtime;
    uint16_t s_mnt_count;
    int16_t  s_max_mnt_count;
    uint16_t s_magic;
    uint16_t s_state;
    uint16_t s_errors;
    uint16_t s_minor_rev_level;
    uint32_t s_lastcheck;
    uint32_t s_checkinterval;
    uint32_t s_creator_os;
    uint32_t s_rev_level;
    uint16_t s_def_resuid;
    uint16_t s_def_resgid;
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    uint16_t s_block_group_nr;
    uint32_t s_feature_compat;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
    uint8_t  s_uuid[16];
    char     s_volume_name[16];
    char     s_last_mounted[64];
    uint32_t s_algorithm_usage_bitmap;
} ext2_superblock_t;

typedef struct __attribute__((packed)) {
    uint32_t bg_block_bitmap;
    uint32_t bg_inode_bitmap;
    uint32_t bg_inode_table;
    uint16_t bg_free_blocks_count;
    uint16_t bg_free_inodes_count;
    uint16_t bg_used_dirs_count;
    uint16_t bg_pad;
    uint8_t  bg_reserved[12];
} ext2_bgdt_t;

typedef struct __attribute__((packed)) {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks;
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15];
    uint32_t i_generation;
    uint32_t i_file_acl;
    uint32_t i_dir_acl;
    uint32_t i_faddr;
    uint8_t  i_osd2[12];
} ext2_inode_t;

typedef struct __attribute__((packed)) {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t name_len;
    uint8_t file_type;
    char name[0];
} ext2_dirent_t;

typedef struct {
    blockdev_handle_t bdev;
    uint64_t part_lba;
    ext2_superblock_t sb;
    uint32_t block_size;
    uint32_t sector_size;
    uint32_t inode_size;
    uint32_t groups;
    uint32_t bgdt_block;
    uint32_t gdt_blocks;
} ext2_mount_ctx_t;

/* ---------------------------------------------------------------- */
/* Block device helpers                                             */
/* ---------------------------------------------------------------- */

static int bdev_read_bytes(ext2_mount_ctx_t *m, uint64_t off, void *buf, size_t sz) {
    if (!g_api || !m || !g_api->block_read || !buf) return -1;
    if (sz == 0) return 0;

    uint32_t ss = m->sector_size ? m->sector_size : 512u;
    uint64_t base = m->part_lba * (uint64_t)ss;
    uint64_t abs = base + off;
    uint64_t first = abs / ss;
    uint64_t last = (abs + sz + ss - 1u) / ss;
    uint64_t cnt64 = last - first;
    if (cnt64 == 0 || cnt64 > 0x7FFFFFFFu) return -2;
    uint32_t cnt = (uint32_t)cnt64;
    size_t tmp_sz = (size_t)cnt * ss;

    uint8_t *tmp = (uint8_t*)g_api->kmalloc(tmp_sz);
    if (!tmp) return -3;
    int rc = g_api->block_read(m->bdev, first, cnt, tmp, tmp_sz);
    if (rc != 0) { g_api->kfree(tmp); return -4; }
    m_memcpy(buf, tmp + (size_t)(abs - first * (uint64_t)ss), sz);
    g_api->kfree(tmp);
    return 0;
}

static int bdev_write_bytes(ext2_mount_ctx_t *m, uint64_t off, const void *buf, size_t sz) {
    if (!g_api || !m || !g_api->block_write || !buf) return -1;
    if (sz == 0) return 0;

    uint32_t ss = m->sector_size ? m->sector_size : 512u;
    uint64_t base = m->part_lba * (uint64_t)ss;
    uint64_t abs = base + off;
    uint64_t first = abs / ss;
    uint64_t last = (abs + sz + ss - 1u) / ss;
    uint64_t cnt64 = last - first;
    if (cnt64 == 0 || cnt64 > 0x7FFFFFFFu) return -2;
    uint32_t cnt = (uint32_t)cnt64;

    if ((abs % ss) == 0 && (sz % ss) == 0) {
        return g_api->block_write(m->bdev, first, cnt, (void*)buf, sz);
    }

    size_t tmp_sz = (size_t)cnt * ss;
    uint8_t *tmp = (uint8_t*)g_api->kmalloc(tmp_sz);
    if (!tmp) return -3;
    int rc = g_api->block_read(m->bdev, first, cnt, tmp, tmp_sz);
    if (rc != 0) { g_api->kfree(tmp); return -4; }
    m_memcpy(tmp + (size_t)(abs - first * (uint64_t)ss), buf, sz);
    rc = g_api->block_write(m->bdev, first, cnt, tmp, tmp_sz);
    g_api->kfree(tmp);
    return rc == 0 ? 0 : -5;
}

static int ext2_read_super(ext2_mount_ctx_t *m, ext2_superblock_t *out) {
    return bdev_read_bytes(m, EXT2_SUPERBLOCK_OFF, out, sizeof(*out));
}

static int ext2_write_super(ext2_mount_ctx_t *m) {
    return bdev_write_bytes(m, EXT2_SUPERBLOCK_OFF, &m->sb, sizeof(m->sb));
}

static int ext2_read_block(ext2_mount_ctx_t *m, uint32_t blk, void *buf) {
    if (!m || blk >= m->sb.s_blocks_count) return -1;
    return bdev_read_bytes(m, (uint64_t)blk * m->block_size, buf, m->block_size);
}

static int ext2_write_block(ext2_mount_ctx_t *m, uint32_t blk, const void *buf) {
    if (!m || blk >= m->sb.s_blocks_count) return -1;
    return bdev_write_bytes(m, (uint64_t)blk * m->block_size, buf, m->block_size);
}

static int ext2_read_bgdt(ext2_mount_ctx_t *m, uint32_t group, ext2_bgdt_t *out) {
    if (!m || !out || group >= m->groups) return -1;
    uint64_t off = (uint64_t)m->bgdt_block * m->block_size +
                   (uint64_t)group * sizeof(ext2_bgdt_t);
    return bdev_read_bytes(m, off, out, sizeof(*out));
}

static int ext2_write_bgdt(ext2_mount_ctx_t *m, uint32_t group, const ext2_bgdt_t *bg) {
    if (!m || !bg || group >= m->groups) return -1;
    uint64_t off = (uint64_t)m->bgdt_block * m->block_size +
                   (uint64_t)group * sizeof(ext2_bgdt_t);
    return bdev_write_bytes(m, off, bg, sizeof(*bg));
}

static void set_bit(uint8_t *bmp, uint32_t bit) {
    bmp[bit >> 3] |= (uint8_t)(1u << (bit & 7u));
}

static void clear_bit(uint8_t *bmp, uint32_t bit) {
    bmp[bit >> 3] &= (uint8_t)~(1u << (bit & 7u));
}

static int test_bit(const uint8_t *bmp, uint32_t bit) {
    return (bmp[bit >> 3] & (uint8_t)(1u << (bit & 7u))) != 0;
}

/* ---------------------------------------------------------------- */
/* Geometry                                                         */
/* ---------------------------------------------------------------- */

static uint32_t ext2_group_start(const ext2_mount_ctx_t *m, uint32_t group) {
    return m->sb.s_first_data_block + group * m->sb.s_blocks_per_group;
}

static uint32_t ext2_group_blocks(const ext2_mount_ctx_t *m, uint32_t group) {
    uint32_t start = ext2_group_start(m, group);
    if (start >= m->sb.s_blocks_count) return 0;
    uint32_t rem = m->sb.s_blocks_count - start;
    return rem < m->sb.s_blocks_per_group ? rem : m->sb.s_blocks_per_group;
}

static int ext2_setup_ctx(ext2_mount_ctx_t *m, const ext2_superblock_t *sb) {
    if (!m || !sb) return -1;
    if (sb->s_magic != EXT2_MAGIC) return -2;
    /* Refuse filesystems with incompatible features (journal, extents, ...)
     * so the driver never writes ext3/ext4 layouts it does not understand. */
    if ((sb->s_feature_incompat &
         ~((uint32_t)EXT2_FEATURE_INCOMPAT_FILETYPE)) != 0)
        return -8;
    if (sb->s_inodes_count == 0 || sb->s_blocks_count == 0) return -3;
    if (sb->s_blocks_per_group == 0 || sb->s_inodes_per_group == 0) return -3;
    if (sb->s_blocks_count <= sb->s_first_data_block) return -3;

    if (sb->s_log_block_size > 2u) return -4;
    uint32_t block_size = 1024u << sb->s_log_block_size;
    if (block_size != 1024u && block_size != 2048u && block_size != 4096u)
        return -4;

    uint32_t expected_first = (block_size == 1024u) ? 1u : 0u;
    if (sb->s_first_data_block != expected_first) return -5;
    if (sb->s_blocks_per_group > block_size * 8u) return -5;
    if (sb->s_inodes_per_group > block_size * 8u) return -5;

    uint32_t inode_size = 128u;
    if (sb->s_rev_level >= 1u && sb->s_inode_size != 0)
        inode_size = sb->s_inode_size;
    if (inode_size < EXT2_INODE_SIZE_MIN || inode_size > block_size)
        return -6;
    if ((inode_size & (inode_size - 1u)) != 0u) return -6;
    if ((inode_size % EXT2_INODE_SIZE_MIN) != 0u) return -6;

    uint32_t data_blocks = sb->s_blocks_count - sb->s_first_data_block;
    uint32_t groups = (data_blocks + sb->s_blocks_per_group - 1u) /
                      sb->s_blocks_per_group;
    if (groups == 0) return -7;

    uint32_t gdt_bytes = groups * (uint32_t)sizeof(ext2_bgdt_t);
    uint32_t gdt_blocks = (gdt_bytes + block_size - 1u) / block_size;
    if (gdt_blocks == 0) gdt_blocks = 1u;

    m->sb = *sb;
    m->block_size = block_size;
    m->inode_size = inode_size;
    m->groups = groups;
    m->bgdt_block = (block_size == 1024u) ? 2u : 1u;
    m->gdt_blocks = gdt_blocks;
    return 0;
}

/* ---------------------------------------------------------------- */
/* Inodes                                                           */
/* ---------------------------------------------------------------- */

static int ext2_read_inode(ext2_mount_ctx_t *m, uint32_t ino, ext2_inode_t *out) {
    if (!m || !out || ino == 0) return -1;
    if (ino > m->sb.s_inodes_count) return -1;
    uint32_t idx = ino - 1u;
    uint32_t group = idx / m->sb.s_inodes_per_group;
    uint32_t in_group = idx % m->sb.s_inodes_per_group;
    if (group >= m->groups) return -1;

    ext2_bgdt_t bg;
    if (ext2_read_bgdt(m, group, &bg) != 0) return -2;

    uint64_t off = (uint64_t)bg.bg_inode_table * m->block_size +
                   (uint64_t)in_group * m->inode_size;
    m_memset(out, 0, sizeof(*out));
    size_t rd = sizeof(*out);
    if (m->inode_size < rd) rd = m->inode_size;
    return bdev_read_bytes(m, off, out, rd);
}

static int ext2_write_inode(ext2_mount_ctx_t *m, uint32_t ino, const ext2_inode_t *in) {
    if (!m || !in || ino == 0) return -1;
    if (ino > m->sb.s_inodes_count) return -1;
    uint32_t idx = ino - 1u;
    uint32_t group = idx / m->sb.s_inodes_per_group;
    uint32_t in_group = idx % m->sb.s_inodes_per_group;
    if (group >= m->groups) return -1;

    ext2_bgdt_t bg;
    if (ext2_read_bgdt(m, group, &bg) != 0) return -2;

    uint64_t off = (uint64_t)bg.bg_inode_table * m->block_size +
                   (uint64_t)in_group * m->inode_size;
    size_t wr = sizeof(*in);
    if (m->inode_size < wr) wr = m->inode_size;
    return bdev_write_bytes(m, off, in, wr);
}

/* ---------------------------------------------------------------- */
/* Allocation                                                       */
/* ---------------------------------------------------------------- */

static int ext2_alloc_block(ext2_mount_ctx_t *m, uint32_t *out_block) {
    if (!g_api || !m || !out_block) return -1;
    uint32_t bs = m->block_size;
    uint8_t *bmp = (uint8_t*)g_api->kmalloc(bs);
    if (!bmp) return -2;

    for (uint32_t g = 0; g < m->groups; g++) {
        ext2_bgdt_t bg;
        if (ext2_read_bgdt(m, g, &bg) != 0) continue;
        if (bg.bg_free_blocks_count == 0) continue;
        if (ext2_read_block(m, bg.bg_block_bitmap, bmp) != 0) continue;

        uint32_t gblocks = ext2_group_blocks(m, g);
        if (gblocks > bs * 8u) gblocks = bs * 8u;
        uint32_t found = 0;
        int have = 0;
        for (uint32_t b = 0; b < gblocks; b++) {
            if (!test_bit(bmp, b)) { found = b; have = 1; break; }
        }
        if (!have) continue;

        set_bit(bmp, found);
        if (ext2_write_block(m, bg.bg_block_bitmap, bmp) != 0) {
            g_api->kfree(bmp);
            return -3;
        }
        if (bg.bg_free_blocks_count > 0) bg.bg_free_blocks_count--;
        if (m->sb.s_free_blocks_count > 0) m->sb.s_free_blocks_count--;
        if (ext2_write_bgdt(m, g, &bg) != 0) {
            g_api->kfree(bmp);
            return -4;
        }
        if (ext2_write_super(m) != 0) {
            g_api->kfree(bmp);
            return -5;
        }

        *out_block = ext2_group_start(m, g) + found;
        g_api->kfree(bmp);
        return 0;
    }

    g_api->kfree(bmp);
    return -6;
}

static int ext2_free_block(ext2_mount_ctx_t *m, uint32_t blk) {
    if (!g_api || !m) return -1;
    if (blk < m->sb.s_first_data_block || blk >= m->sb.s_blocks_count)
        return -1;

    uint32_t rel = blk - m->sb.s_first_data_block;
    uint32_t group = rel / m->sb.s_blocks_per_group;
    uint32_t bit = rel % m->sb.s_blocks_per_group;
    if (group >= m->groups) return -1;

    ext2_bgdt_t bg;
    if (ext2_read_bgdt(m, group, &bg) != 0) return -2;
    uint8_t *bmp = (uint8_t*)g_api->kmalloc(m->block_size);
    if (!bmp) return -3;
    if (ext2_read_block(m, bg.bg_block_bitmap, bmp) != 0) {
        g_api->kfree(bmp);
        return -4;
    }

    if (test_bit(bmp, bit)) {
        clear_bit(bmp, bit);
        if (ext2_write_block(m, bg.bg_block_bitmap, bmp) != 0) {
            g_api->kfree(bmp);
            return -5;
        }
        if (bg.bg_free_blocks_count < 0xFFFFu) bg.bg_free_blocks_count++;
        if (m->sb.s_free_blocks_count < 0xFFFFFFFFu)
            m->sb.s_free_blocks_count++;
        if (ext2_write_bgdt(m, group, &bg) != 0) {
            g_api->kfree(bmp);
            return -6;
        }
        if (ext2_write_super(m) != 0) {
            g_api->kfree(bmp);
            return -7;
        }
    }

    g_api->kfree(bmp);
    return 0;
}

static int ext2_alloc_inode(ext2_mount_ctx_t *m, int is_dir, uint32_t *out_ino) {
    if (!g_api || !m || !out_ino) return -1;
    uint32_t first_ino = EXT2_FIRST_INO_DEFAULT;
    if (m->sb.s_rev_level >= 1u && m->sb.s_first_ino != 0)
        first_ino = m->sb.s_first_ino;

    uint8_t *bmp = (uint8_t*)g_api->kmalloc(m->block_size);
    if (!bmp) return -2;

    for (uint32_t g = 0; g < m->groups; g++) {
        ext2_bgdt_t bg;
        if (ext2_read_bgdt(m, g, &bg) != 0) continue;
        if (bg.bg_free_inodes_count == 0) continue;
        if (ext2_read_block(m, bg.bg_inode_bitmap, bmp) != 0) continue;

        uint32_t start = 0;
        if (g == 0 && first_ino > 1u) start = first_ino - 1u;
        uint32_t ipg = m->sb.s_inodes_per_group;
        uint32_t chosen = ipg;
        for (uint32_t i = start; i < ipg; i++) {
            if (!test_bit(bmp, i)) { chosen = i; break; }
        }
        if (chosen == ipg) continue;

        set_bit(bmp, chosen);
        if (ext2_write_block(m, bg.bg_inode_bitmap, bmp) != 0) {
            g_api->kfree(bmp);
            return -3;
        }
        if (bg.bg_free_inodes_count > 0) bg.bg_free_inodes_count--;
        if (is_dir && bg.bg_used_dirs_count < 0xFFFFu)
            bg.bg_used_dirs_count++;
        if (m->sb.s_free_inodes_count > 0) m->sb.s_free_inodes_count--;
        if (ext2_write_bgdt(m, g, &bg) != 0) {
            g_api->kfree(bmp);
            return -4;
        }
        if (ext2_write_super(m) != 0) {
            g_api->kfree(bmp);
            return -5;
        }

        *out_ino = g * ipg + chosen + 1u;
        g_api->kfree(bmp);
        return 0;
    }

    g_api->kfree(bmp);
    return -6;
}

static int ext2_free_inode(ext2_mount_ctx_t *m, uint32_t ino, int is_dir) {
    if (!g_api || !m || ino == 0) return -1;
    if (ino > m->sb.s_inodes_count) return -1;
    uint32_t idx = ino - 1u;
    uint32_t group = idx / m->sb.s_inodes_per_group;
    uint32_t bit = idx % m->sb.s_inodes_per_group;
    if (group >= m->groups) return -1;

    ext2_bgdt_t bg;
    if (ext2_read_bgdt(m, group, &bg) != 0) return -2;
    uint8_t *bmp = (uint8_t*)g_api->kmalloc(m->block_size);
    if (!bmp) return -3;
    if (ext2_read_block(m, bg.bg_inode_bitmap, bmp) != 0) {
        g_api->kfree(bmp);
        return -4;
    }

    if (test_bit(bmp, bit)) {
        clear_bit(bmp, bit);
        if (ext2_write_block(m, bg.bg_inode_bitmap, bmp) != 0) {
            g_api->kfree(bmp);
            return -5;
        }
        if (bg.bg_free_inodes_count < 0xFFFFu) bg.bg_free_inodes_count++;
        if (is_dir && bg.bg_used_dirs_count > 0) bg.bg_used_dirs_count--;
        if (m->sb.s_free_inodes_count < 0xFFFFFFFFu)
            m->sb.s_free_inodes_count++;
        if (ext2_write_bgdt(m, group, &bg) != 0) {
            g_api->kfree(bmp);
            return -6;
        }
        if (ext2_write_super(m) != 0) {
            g_api->kfree(bmp);
            return -7;
        }
    }

    g_api->kfree(bmp);
    return 0;
}

static int ext2_alloc_zero_block(ext2_mount_ctx_t *m, uint32_t *out_block) {
    uint32_t blk = 0;
    if (ext2_alloc_block(m, &blk) != 0) return -1;
    uint8_t *z = (uint8_t*)g_api->kmalloc(m->block_size);
    if (!z) { (void)ext2_free_block(m, blk); return -2; }
    m_memset(z, 0, m->block_size);
    int rc = ext2_write_block(m, blk, z);
    g_api->kfree(z);
    if (rc != 0) { (void)ext2_free_block(m, blk); return -3; }
    *out_block = blk;
    return 0;
}

/* ---------------------------------------------------------------- */
/* Block mapping (direct, single, double, triple indirect)          */
/* ---------------------------------------------------------------- */

static int ext2_get_block_ptr(ext2_mount_ctx_t *m, const ext2_inode_t *in,
                              uint32_t lbn, uint32_t *out_pblk) {
    if (!m || !in || !out_pblk) return -1;
    *out_pblk = 0;

    uint32_t ppb = m->block_size / 4u;
    if (lbn < 12u) {
        *out_pblk = in->i_block[lbn];
        return 0;
    }

    uint64_t rel = (uint64_t)lbn - 12u;
    uint32_t depth;
    uint32_t idx[3];

    if (rel < (uint64_t)ppb) {
        depth = 1u;
        idx[0] = (uint32_t)rel;
    } else if (rel < (uint64_t)ppb + (uint64_t)ppb * ppb) {
        depth = 2u;
        rel -= ppb;
        idx[0] = (uint32_t)(rel / ppb);
        idx[1] = (uint32_t)(rel % ppb);
    } else if (rel < (uint64_t)ppb + (uint64_t)ppb * ppb +
                      (uint64_t)ppb * ppb * ppb) {
        depth = 3u;
        rel -= (uint64_t)ppb + (uint64_t)ppb * ppb;
        uint32_t p2 = ppb * ppb;
        idx[0] = (uint32_t)(rel / p2);
        uint32_t rem = (uint32_t)(rel % p2);
        idx[1] = rem / ppb;
        idx[2] = rem % ppb;
    } else {
        return -2;
    }

    uint32_t blk = in->i_block[11u + depth];
    if (blk == 0) return 0;

    for (uint32_t level = 0; level < depth; level++) {
        uint32_t *tbl = (uint32_t*)g_api->kmalloc(m->block_size);
        if (!tbl) return -3;
        if (ext2_read_block(m, blk, tbl) != 0) {
            g_api->kfree(tbl);
            return -4;
        }
        uint32_t next = tbl[idx[level]];
        g_api->kfree(tbl);
        if (next == 0) return 0;
        blk = next;
    }

    *out_pblk = blk;
    return 0;
}

static int ext2_set_indirect_rec(ext2_mount_ctx_t *m, uint32_t *slot, int depth,
                                 const uint32_t *indices, uint32_t pblk,
                                 uint32_t *meta_added) {
    uint32_t bs = m->block_size;
    if (slot == NULL) return -1;

    if (*slot == 0) {
        uint32_t blk = 0;
        if (ext2_alloc_zero_block(m, &blk) != 0) return -2;
        *slot = blk;
        (*meta_added)++;
    }

    uint32_t *tbl = (uint32_t*)g_api->kmalloc(bs);
    if (!tbl) return -3;
    if (ext2_read_block(m, *slot, tbl) != 0) {
        g_api->kfree(tbl);
        return -4;
    }

    int rc = 0;
    if (depth == 1) {
        tbl[indices[0]] = pblk;
        rc = ext2_write_block(m, *slot, tbl);
    } else {
        rc = ext2_set_indirect_rec(m, &tbl[indices[0]], depth - 1,
                                   indices + 1, pblk, meta_added);
        if (rc == 0)
            rc = ext2_write_block(m, *slot, tbl);
    }

    g_api->kfree(tbl);
    return rc;
}

static int ext2_set_block_ptr(ext2_mount_ctx_t *m, ext2_inode_t *in,
                              uint32_t lbn, uint32_t pblk) {
    if (!m || !in) return -1;
    uint32_t ppb = m->block_size / 4u;

    if (lbn < 12u) {
        in->i_block[lbn] = pblk;
        return 0;
    }

    uint64_t rel = (uint64_t)lbn - 12u;
    uint32_t depth;
    uint32_t idx[3];

    if (rel < (uint64_t)ppb) {
        depth = 1u;
        idx[0] = (uint32_t)rel;
    } else if (rel < (uint64_t)ppb + (uint64_t)ppb * ppb) {
        depth = 2u;
        rel -= ppb;
        idx[0] = (uint32_t)(rel / ppb);
        idx[1] = (uint32_t)(rel % ppb);
    } else if (rel < (uint64_t)ppb + (uint64_t)ppb * ppb +
                      (uint64_t)ppb * ppb * ppb) {
        depth = 3u;
        rel -= (uint64_t)ppb + (uint64_t)ppb * ppb;
        uint32_t p2 = ppb * ppb;
        idx[0] = (uint32_t)(rel / p2);
        uint32_t rem = (uint32_t)(rel % p2);
        idx[1] = rem / ppb;
        idx[2] = rem % ppb;
    } else {
        return -2;
    }

    uint32_t meta_added = 0;
    int rc = ext2_set_indirect_rec(m, &in->i_block[11u + depth],
                                   (int)depth, idx, pblk, &meta_added);
    if (rc == 0 && meta_added != 0)
        in->i_blocks += meta_added * (m->block_size / 512u);
    return rc;
}

static int ext2_free_indirect_chain(ext2_mount_ctx_t *m, uint32_t ind_blk,
                                    int level) {
    if (!m || ind_blk == 0) return 0;
    if (level < 1 || level > 3) return -1;

    uint32_t ppb = m->block_size / 4u;
    uint32_t *tbl = (uint32_t*)g_api->kmalloc(m->block_size);
    if (!tbl) return -2;
    if (ext2_read_block(m, ind_blk, tbl) != 0) {
        g_api->kfree(tbl);
        return -3;
    }

    for (uint32_t i = 0; i < ppb; i++) {
        uint32_t v = tbl[i];
        if (v == 0) continue;
        if (level == 1)
            (void)ext2_free_block(m, v);
        else
            (void)ext2_free_indirect_chain(m, v, level - 1);
    }

    g_api->kfree(tbl);
    (void)ext2_free_block(m, ind_blk);
    return 0;
}

static void ext2_free_inode_blocks(ext2_mount_ctx_t *m, const ext2_inode_t *in) {
    for (int i = 0; i < 12; i++) {
        if (in->i_block[i]) (void)ext2_free_block(m, in->i_block[i]);
    }
    if (in->i_block[12]) (void)ext2_free_indirect_chain(m, in->i_block[12], 1);
    if (in->i_block[13]) (void)ext2_free_indirect_chain(m, in->i_block[13], 2);
    if (in->i_block[14]) (void)ext2_free_indirect_chain(m, in->i_block[14], 3);
}

static int ext2_release_inode(ext2_mount_ctx_t *m, uint32_t ino) {
    ext2_inode_t in;
    if (ext2_read_inode(m, ino, &in) != 0) return -1;
    int is_dir = ((in.i_mode & 0xF000u) == EXT2_MODE_DIR);

    if (!is_dir && in.i_links_count > 1) {
        in.i_links_count--;
        return ext2_write_inode(m, ino, &in) == 0 ? 0 : -2;
    }

    ext2_free_inode_blocks(m, &in);

    ext2_inode_t z;
    m_memset(&z, 0, sizeof(z));
    (void)ext2_write_inode(m, ino, &z);
    (void)ext2_free_inode(m, ino, is_dir);
    return 0;
}

/* ---------------------------------------------------------------- */
/* File data                                                        */
/* ---------------------------------------------------------------- */

static int ext2_read_inode_data(ext2_mount_ctx_t *m, const ext2_inode_t *in,
                                uint64_t off, void *buf, size_t sz) {
    uint8_t *out = (uint8_t*)buf;
    uint64_t file_size = in->i_size;
    if (off >= file_size) return 0;
    if (off + sz > file_size) sz = (size_t)(file_size - off);

    uint32_t bs = m->block_size;
    uint32_t start_lbn = (uint32_t)(off / bs);
    uint32_t end_lbn = (uint32_t)((off + sz + bs - 1u) / bs);

    uint8_t *blkbuf = (uint8_t*)g_api->kmalloc(bs);
    if (!blkbuf) return -1;

    size_t outpos = 0;
    for (uint32_t lbn = start_lbn; lbn < end_lbn; lbn++) {
        uint32_t pblk = 0;
        if (ext2_get_block_ptr(m, in, lbn, &pblk) != 0) {
            g_api->kfree(blkbuf);
            return -2;
        }
        m_memset(blkbuf, 0, bs);
        if (pblk != 0) {
            if (ext2_read_block(m, pblk, blkbuf) != 0) {
                g_api->kfree(blkbuf);
                return -3;
            }
        }

        uint64_t lbn_off = (uint64_t)lbn * bs;
        uint64_t copy_start = (off > lbn_off) ? (off - lbn_off) : 0;
        uint64_t copy_end = bs;
        if (lbn_off + copy_end > off + sz) copy_end = (off + sz) - lbn_off;
        if (copy_end > bs) copy_end = bs;
        if (copy_end <= copy_start) continue;

        size_t csz = (size_t)(copy_end - copy_start);
        m_memcpy(out + outpos, blkbuf + copy_start, csz);
        outpos += csz;
    }

    g_api->kfree(blkbuf);
    return (int)outpos;
}

static int ext2_readlink(ext2_mount_ctx_t *m, const ext2_inode_t *in,
                         char *out, size_t out_sz) {
    if (out_sz == 0) return -1;
    size_t len = in->i_size;
    if (len >= out_sz) len = out_sz - 1;

    if (in->i_size <= sizeof(in->i_block)) {
        m_memcpy(out, in->i_block, len);
        out[len] = 0;
        return 0;
    }

    int r = ext2_read_inode_data(m, in, 0, out, len);
    if (r < 0) return r;
    out[r] = 0;
    return 0;
}

/* ---------------------------------------------------------------- */
/* Directory helpers                                                */
/* ---------------------------------------------------------------- */

static uint16_t ext2_dirent_min_rec_len(uint8_t name_len) {
    return (uint16_t)((8u + (uint32_t)name_len + 3u) & ~3u);
}

static int ext2_dirent_match(const ext2_dirent_t *de, const char *name, size_t nlen) {
    if (!de || !name) return 0;
    if (de->inode == 0 || de->name_len != nlen) return 0;
    for (size_t i = 0; i < nlen; i++) {
        if (((const char*)de->name)[i] != name[i]) return 0;
    }
    return 1;
}

static int ext2_lookup_in_dir(ext2_mount_ctx_t *m, const ext2_inode_t *dir,
                              const char *name, uint32_t *out_ino) {
    uint32_t bs = m->block_size;
    uint8_t *blk = (uint8_t*)g_api->kmalloc(bs);
    if (!blk) return -1;

    uint32_t blocks = (dir->i_size + bs - 1u) / bs;
    for (uint32_t lbn = 0; lbn < blocks; lbn++) {
        uint32_t pblk = 0;
        if (ext2_get_block_ptr(m, dir, lbn, &pblk) != 0) continue;
        if (pblk == 0) continue;
        if (ext2_read_block(m, pblk, blk) != 0) continue;

        uint32_t off = 0;
        while (off + sizeof(ext2_dirent_t) <= bs) {
            ext2_dirent_t *de = (ext2_dirent_t*)(blk + off);
            if (de->rec_len < sizeof(ext2_dirent_t) ||
                off + de->rec_len > bs)
                break;
            if (de->inode != 0 && de->name_len > 0) {
                char nm[256];
                size_t nlen = de->name_len;
                if (nlen >= sizeof(nm)) nlen = sizeof(nm) - 1;
                if (nlen + 8u > de->rec_len) { off += de->rec_len; continue; }
                m_memcpy(nm, de->name, nlen);
                nm[nlen] = 0;
                if (m_strcmp(nm, name) == 0) {
                    *out_ino = de->inode;
                    g_api->kfree(blk);
                    return 0;
                }
            }
            off += de->rec_len;
        }
    }

    g_api->kfree(blk);
    return -2;
}

static int ext2_resolve_path(ext2_mount_ctx_t *m, const char *path,
                             uint32_t *out_ino, int hop) {
    if (!path || !out_ino) return -1;
    if (hop > 8) return -9;

    uint32_t cur_ino = EXT2_ROOT_INO;
    ext2_inode_t cur;
    if (ext2_read_inode(m, cur_ino, &cur) != 0) return -2;

    while (*path == '/') path++;
    if (!*path) { *out_ino = cur_ino; return 0; }

    char seg[256];
    const char *p = path;
    while (*p) {
        size_t i = 0;
        while (p[i] && p[i] != '/') {
            if (i + 1 < sizeof(seg)) seg[i] = p[i];
            i++;
        }
        size_t seg_len = i < sizeof(seg) ? i : sizeof(seg) - 1;
        seg[seg_len] = 0;

        while (p[i] == '/') i++;
        const char *next = p + i;

        uint32_t next_ino = 0;
        if (ext2_lookup_in_dir(m, &cur, seg, &next_ino) != 0) return -3;

        ext2_inode_t nin;
        if (ext2_read_inode(m, next_ino, &nin) != 0) return -4;

        if ((nin.i_mode & 0xF000u) == EXT2_MODE_LINK) {
            char target[512];
            if (ext2_readlink(m, &nin, target, sizeof(target)) != 0) return -5;

            char newp[1024];
            newp[0] = 0;
            if (target[0] == '/') {
                m_strncpy(newp, target, sizeof(newp) - 1);
            } else {
                m_strncpy(newp, "/", sizeof(newp) - 1);
                m_strncat(newp, target, sizeof(newp) - 1);
            }
            if (*next) {
                if (newp[m_strlen(newp) - 1] != '/')
                    m_strncat(newp, "/", sizeof(newp) - 1);
                m_strncat(newp, next, sizeof(newp) - 1);
            }
            return ext2_resolve_path(m, newp, out_ino, hop + 1);
        }

        cur_ino = next_ino;
        cur = nin;
        p = next;
        if (!*p) break;
    }

    *out_ino = cur_ino;
    return 0;
}

static int ext2_split_parent(const char *path, char *parent, size_t parent_sz,
                             const char **out_name) {
    if (!path || !parent || parent_sz == 0 || !out_name) return -1;
    *out_name = NULL;
    parent[0] = 0;
    if (path[0] != '/') return -2;

    size_t len = m_strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;

    size_t last = 0;
    for (size_t i = 0; i < len; i++) if (path[i] == '/') last = i;

    if (last == 0) {
        m_strncpy(parent, "/", parent_sz);
        *out_name = path + 1;
        return 0;
    }

    size_t plen = last;
    if (plen >= parent_sz) plen = parent_sz - 1;
    for (size_t i = 0; i < plen; i++) parent[i] = path[i];
    parent[plen] = 0;
    *out_name = path + last + 1;
    return 0;
}

static int ext2_dir_add_entry(ext2_mount_ctx_t *m, uint32_t dir_ino,
                              const char *name, uint32_t ino, uint8_t ftype) {
    if (!m || !name || !*name) return -1;
    size_t nlen = m_strlen(name);
    if (nlen == 0 || nlen > 255) return -3;

    ext2_inode_t dir;
    if (ext2_read_inode(m, dir_ino, &dir) != 0) return -4;
    if ((dir.i_mode & 0xF000u) != EXT2_MODE_DIR) return -5;

    uint32_t exists_ino = 0;
    if (ext2_lookup_in_dir(m, &dir, name, &exists_ino) == 0) return -6;

    uint32_t bs = m->block_size;
    uint8_t *blk = (uint8_t*)g_api->kmalloc(bs);
    if (!blk) return -7;

    uint16_t need = ext2_dirent_min_rec_len((uint8_t)nlen);
    uint32_t scan_blocks = (dir.i_size + bs - 1u) / bs;

    for (uint32_t lbn = 0; lbn < scan_blocks; lbn++) {
        uint32_t pblk = 0;
        if (ext2_get_block_ptr(m, &dir, lbn, &pblk) != 0) continue;
        if (pblk == 0) continue;
        if (ext2_read_block(m, pblk, blk) != 0) continue;

        uint32_t off = 0;
        while (off + sizeof(ext2_dirent_t) <= bs) {
            ext2_dirent_t *de = (ext2_dirent_t*)(blk + off);
            if (de->rec_len < sizeof(ext2_dirent_t) ||
                off + de->rec_len > bs)
                break;

            if (de->inode == 0) {
                if (de->rec_len >= need) {
                    uint16_t old = de->rec_len;
                    de->inode = ino;
                    de->name_len = (uint8_t)nlen;
                    de->file_type = ftype;
                    de->rec_len = need;
                    m_memcpy(de->name, name, nlen);

                    uint16_t rem = (uint16_t)(old - need);
                    if (rem >= 8) {
                        ext2_dirent_t *ne = (ext2_dirent_t*)((uint8_t*)de + need);
                        m_memset(ne, 0, sizeof(*ne));
                        ne->rec_len = rem;
                    } else {
                        de->rec_len = old;
                    }

                    int rc = ext2_write_block(m, pblk, blk);
                    g_api->kfree(blk);
                    return rc;
                }
            } else {
                uint16_t used = ext2_dirent_min_rec_len(de->name_len);
                if (de->rec_len > used) {
                    uint16_t slack = (uint16_t)(de->rec_len - used);
                    if (slack >= need) {
                        de->rec_len = used;
                        ext2_dirent_t *ins =
                            (ext2_dirent_t*)((uint8_t*)de + used);
                        m_memset(ins, 0, sizeof(*ins));
                        ins->inode = ino;
                        ins->name_len = (uint8_t)nlen;
                        ins->file_type = ftype;
                        ins->rec_len = slack;
                        m_memcpy(ins->name, name, nlen);

                        int rc = ext2_write_block(m, pblk, blk);
                        g_api->kfree(blk);
                        return rc;
                    }
                }
            }
            off += de->rec_len;
        }
    }

    uint32_t newblk = 0;
    if (ext2_alloc_block(m, &newblk) != 0) {
        g_api->kfree(blk);
        return -8;
    }

    m_memset(blk, 0, bs);
    ext2_dirent_t *de = (ext2_dirent_t*)blk;
    de->inode = ino;
    de->name_len = (uint8_t)nlen;
    de->file_type = ftype;
    de->rec_len = (uint16_t)bs;
    m_memcpy(de->name, name, nlen);

    uint32_t new_lbn = scan_blocks;
    if (ext2_set_block_ptr(m, &dir, new_lbn, newblk) != 0) {
        (void)ext2_free_block(m, newblk);
        g_api->kfree(blk);
        return -9;
    }
    dir.i_size += bs;
    dir.i_blocks += bs / 512u;
    if (ext2_write_inode(m, dir_ino, &dir) != 0) {
        g_api->kfree(blk);
        return -10;
    }
    int wrc = ext2_write_block(m, newblk, blk);
    g_api->kfree(blk);
    return wrc;
}

static int ext2_dir_remove_entry(ext2_mount_ctx_t *m, uint32_t dir_ino,
                                 const char *name) {
    if (!m || !name || !*name) return -1;
    size_t nlen = m_strlen(name);
    if (nlen == 0 || nlen > 255) return -3;

    ext2_inode_t dir;
    if (ext2_read_inode(m, dir_ino, &dir) != 0) return -4;
    if ((dir.i_mode & 0xF000u) != EXT2_MODE_DIR) return -5;

    uint32_t bs = m->block_size;
    uint8_t *blk = (uint8_t*)g_api->kmalloc(bs);
    if (!blk) return -6;

    uint32_t blocks = (dir.i_size + bs - 1u) / bs;
    for (uint32_t lbn = 0; lbn < blocks; lbn++) {
        uint32_t pblk = 0;
        if (ext2_get_block_ptr(m, &dir, lbn, &pblk) != 0) continue;
        if (pblk == 0) continue;
        if (ext2_read_block(m, pblk, blk) != 0) continue;

        uint32_t off = 0;
        ext2_dirent_t *prev = NULL;
        while (off + sizeof(ext2_dirent_t) <= bs) {
            ext2_dirent_t *de = (ext2_dirent_t*)(blk + off);
            if (de->rec_len < sizeof(ext2_dirent_t) ||
                off + de->rec_len > bs)
                break;
            if (ext2_dirent_match(de, name, nlen)) {
                if (prev && prev->inode == 0) {
                    prev->rec_len = (uint16_t)(prev->rec_len + de->rec_len);
                } else {
                    de->inode = 0;
                    de->name_len = 0;
                }
                int rc = ext2_write_block(m, pblk, blk);
                g_api->kfree(blk);
                return rc;
            }
            prev = de;
            off += de->rec_len;
        }
    }

    g_api->kfree(blk);
    return -7;
}

// 1 when `path` is the same as `parent` or below it.
static int ext2_path_is_below(const char *path, const char *parent) {
    if (!path || !parent) return 0;
    size_t n = m_strlen(parent);
    if (n == 0) return 0;
    for (size_t i = 0; i < n; i++) {
        if (path[i] != parent[i]) return 0;
    }
    return path[n] == '/' || path[n] == 0;
}

static int ext2_dir_is_empty(ext2_mount_ctx_t *m, uint32_t dir_ino) {
    ext2_inode_t din;
    if (ext2_read_inode(m, dir_ino, &din) != 0) return 0;
    if ((din.i_mode & 0xF000u) != EXT2_MODE_DIR) return 0;

    uint32_t bs = m->block_size;
    uint8_t *blk = (uint8_t*)g_api->kmalloc(bs);
    if (!blk) return 0;

    int empty = 1;
    uint32_t blocks = (din.i_size + bs - 1u) / bs;
    for (uint32_t lbn = 0; lbn < blocks && empty; lbn++) {
        uint32_t pblk = 0;
        if (ext2_get_block_ptr(m, &din, lbn, &pblk) != 0) continue;
        if (pblk == 0) continue;
        if (ext2_read_block(m, pblk, blk) != 0) continue;

        uint32_t off = 0;
        while (off + sizeof(ext2_dirent_t) <= bs) {
            ext2_dirent_t *de = (ext2_dirent_t*)(blk + off);
            if (de->rec_len < sizeof(ext2_dirent_t) ||
                off + de->rec_len > bs)
                break;
            if (de->inode != 0 && de->name_len > 0) {
                if (!(de->name_len == 1 && de->name[0] == '.') &&
                    !(de->name_len == 2 && de->name[0] == '.' &&
                      de->name[1] == '.')) {
                    empty = 0;
                    break;
                }
            }
            off += de->rec_len;
        }
    }

    g_api->kfree(blk);
    return empty;
}

static int ext2_update_dotdot(ext2_mount_ctx_t *m, uint32_t dir_ino,
                              uint32_t parent_ino) {
    ext2_inode_t dir;
    if (ext2_read_inode(m, dir_ino, &dir) != 0) return -1;
    if ((dir.i_mode & 0xF000u) != EXT2_MODE_DIR) return -2;

    uint32_t pblk = 0;
    if (ext2_get_block_ptr(m, &dir, 0, &pblk) != 0 || pblk == 0) return -3;

    uint32_t bs = m->block_size;
    uint8_t *blk = (uint8_t*)g_api->kmalloc(bs);
    if (!blk) return -4;
    if (ext2_read_block(m, pblk, blk) != 0) {
        g_api->kfree(blk);
        return -5;
    }

    int rc = -6;
    uint32_t off = 0;
    while (off + sizeof(ext2_dirent_t) <= bs) {
        ext2_dirent_t *de = (ext2_dirent_t*)(blk + off);
        if (de->rec_len < sizeof(ext2_dirent_t) ||
            off + de->rec_len > bs)
            break;
        if (de->inode != 0 && de->name_len == 2 &&
            de->name[0] == '.' && de->name[1] == '.') {
            de->inode = parent_ino;
            rc = ext2_write_block(m, pblk, blk);
            break;
        }
        off += de->rec_len;
    }

    g_api->kfree(blk);
    return rc;
}

/* ---------------------------------------------------------------- */
/* File operations                                                  */
/* ---------------------------------------------------------------- */

static int ext2_stat(fs_mount_t *mount, const char *path, fs_file_info_t *info) {
    ext2_mount_ctx_t *m = (ext2_mount_ctx_t*)mount->ext_ctx;
    uint32_t ino = 0;
    if (!m || !info) return -1;
    if (ext2_resolve_path(m, path, &ino, 0) != 0) return -1;
    ext2_inode_t in;
    if (ext2_read_inode(m, ino, &in) != 0) return -2;

    m_memset(info, 0, sizeof(*info));
    info->size = in.i_size;
    info->is_directory = ((in.i_mode & 0xF000u) == EXT2_MODE_DIR);
    return 0;
}

static int ext2_file_exists(fs_mount_t *mount, const char *path) {
    fs_file_info_t i;
    if (ext2_stat(mount, path, &i) != 0) return 0;
    return i.is_directory ? 0 : 1;
}

static int ext2_dir_exists(fs_mount_t *mount, const char *path) {
    fs_file_info_t i;
    if (ext2_stat(mount, path, &i) != 0) return 0;
    return i.is_directory ? 1 : 0;
}

static int ext2_read_file(fs_mount_t *mount, const char *path, void *buffer,
                          size_t buffer_size, size_t *bytes_read) {
    ext2_mount_ctx_t *m = (ext2_mount_ctx_t*)mount->ext_ctx;
    uint32_t ino = 0;
    if (!m) return -1;
    if (ext2_resolve_path(m, path, &ino, 0) != 0) return -1;
    ext2_inode_t in;
    if (ext2_read_inode(m, ino, &in) != 0) return -2;
    if ((in.i_mode & 0xF000u) != EXT2_MODE_FILE &&
        (in.i_mode & 0xF000u) != EXT2_MODE_LINK)
        return -3;

    int r = ext2_read_inode_data(m, &in, 0, buffer, buffer_size);
    if (r < 0) return r;
    if (bytes_read) *bytes_read = (size_t)r;
    return 0;
}

static int ext2_write_file_impl(fs_mount_t *mount, const char *path,
                                const void *buffer, size_t size, size_t offset,
                                int truncate) {
    ext2_mount_ctx_t *m = (ext2_mount_ctx_t*)mount->ext_ctx;
    if (!m || !g_api || !g_api->block_write) return -1;
    if (!path || path[0] != '/') return -3;
    if (!buffer && size != 0) return -1;
    if (offset > 0xFFFFFFFFu || size > (size_t)(0xFFFFFFFFu - offset))
        return -18;

    uint32_t ino = 0;
    int exists = (ext2_resolve_path(m, path, &ino, 0) == 0);

    char parent_path[512];
    const char *name = NULL;
    if (ext2_split_parent(path, parent_path, sizeof(parent_path), &name) != 0)
        return -4;
    if (!name || !*name) return -5;

    uint32_t parent_ino = 0;
    if (ext2_resolve_path(m, parent_path, &parent_ino, 0) != 0) return -6;

    ext2_inode_t pin;
    if (ext2_read_inode(m, parent_ino, &pin) != 0) return -7;
    if ((pin.i_mode & 0xF000u) != EXT2_MODE_DIR) return -8;

    ext2_inode_t in;
    if (exists) {
        if (ext2_read_inode(m, ino, &in) != 0) return -9;
        if ((in.i_mode & 0xF000u) != EXT2_MODE_FILE) return -10;

        if (truncate) {
            ext2_free_inode_blocks(m, &in);
            in.i_block[0] = 0; in.i_block[1] = 0; in.i_block[2] = 0;
            in.i_block[3] = 0; in.i_block[4] = 0; in.i_block[5] = 0;
            in.i_block[6] = 0; in.i_block[7] = 0; in.i_block[8] = 0;
            in.i_block[9] = 0; in.i_block[10] = 0; in.i_block[11] = 0;
            in.i_block[12] = 0; in.i_block[13] = 0; in.i_block[14] = 0;
            in.i_size = 0;
            in.i_blocks = 0;
        }
    } else {
        if (ext2_alloc_inode(m, 0, &ino) != 0) return -11;
        m_memset(&in, 0, sizeof(in));
        in.i_mode = (uint16_t)(EXT2_MODE_FILE | 0644u);
        in.i_links_count = 1;
        in.i_size = 0;
        in.i_blocks = 0;

        if (ext2_dir_add_entry(m, parent_ino, name, ino, 1) != 0) {
            (void)ext2_free_inode(m, ino, 0);
            return -12;
        }
    }

    uint32_t bs = m->block_size;
    uint64_t end_off = (uint64_t)offset + (uint64_t)size;
    uint64_t new_size = in.i_size;
    if (size > 0 && end_off > new_size) new_size = end_off;

    if (size > 0) {
        const uint8_t *src = (const uint8_t*)buffer;
        uint8_t *blkbuf = (uint8_t*)g_api->kmalloc(bs);
        if (!blkbuf) return -13;

        size_t done = 0;
        while (done < size) {
            uint64_t fpos = (uint64_t)offset + (uint64_t)done;
            uint32_t lbn = (uint32_t)(fpos / bs);
            size_t boff = (size_t)(fpos % bs);
            size_t chunk = bs - boff;
            if (chunk > size - done) chunk = size - done;

            uint32_t pblk = 0;
            if (ext2_get_block_ptr(m, &in, lbn, &pblk) != 0) {
                g_api->kfree(blkbuf);
                return -14;
            }
            int existed = (pblk != 0);
            if (pblk == 0) {
                if (ext2_alloc_block(m, &pblk) != 0) {
                    g_api->kfree(blkbuf);
                    return -15;
                }
                if (ext2_set_block_ptr(m, &in, lbn, pblk) != 0) {
                    (void)ext2_free_block(m, pblk);
                    g_api->kfree(blkbuf);
                    return -16;
                }
                in.i_blocks += bs / 512u;
            }

            if (chunk == bs) {
                m_memcpy(blkbuf, src + done, bs);
            } else {
                if (existed) {
                    if (ext2_read_block(m, pblk, blkbuf) != 0) {
                        g_api->kfree(blkbuf);
                        return -17;
                    }
                } else {
                    m_memset(blkbuf, 0, bs);
                }
                m_memcpy(blkbuf + boff, src + done, chunk);
            }
            if (ext2_write_block(m, pblk, blkbuf) != 0) {
                g_api->kfree(blkbuf);
                return -17;
            }
            done += chunk;
        }
        g_api->kfree(blkbuf);
    }

    in.i_size = (uint32_t)new_size;
    if (ext2_write_inode(m, ino, &in) != 0) return -18;
    return 0;
}

static int ext2_write_file(fs_mount_t *mount, const char *path,
                           const void *buffer, size_t size) {
    return ext2_write_file_impl(mount, path, buffer, size, 0, 1);
}

static int ext2_write_file_at(fs_mount_t *mount, const char *path,
                              const void *buffer, size_t size, size_t offset) {
    return ext2_write_file_impl(mount, path, buffer, size, offset, 0);
}

static int ext2_create_file(fs_mount_t *mount, const char *path, int truncate) {
    return ext2_write_file_impl(mount, path, NULL, 0, 0, truncate ? 1 : 0);
}

/* ---------------------------------------------------------------- */
/* Directory mutations                                              */
/* ---------------------------------------------------------------- */

static int ext2_mkdir(fs_mount_t *mount, const char *path) {
    ext2_mount_ctx_t *m = (ext2_mount_ctx_t*)mount->ext_ctx;
    if (!m || !g_api || !g_api->block_write) return -1;
    if (!path || path[0] != '/') return -2;

    uint32_t existing = 0;
    if (ext2_resolve_path(m, path, &existing, 0) == 0) return -3;

    char parent_path[512];
    const char *name = NULL;
    if (ext2_split_parent(path, parent_path, sizeof(parent_path), &name) != 0)
        return -4;
    if (!name || !*name) return -5;

    uint32_t parent_ino = 0;
    if (ext2_resolve_path(m, parent_path, &parent_ino, 0) != 0) return -6;

    ext2_inode_t pin;
    if (ext2_read_inode(m, parent_ino, &pin) != 0) return -7;
    if ((pin.i_mode & 0xF000u) != EXT2_MODE_DIR) return -8;

    uint32_t ino = 0;
    if (ext2_alloc_inode(m, 1, &ino) != 0) return -9;

    uint32_t blkno = 0;
    if (ext2_alloc_block(m, &blkno) != 0) {
        (void)ext2_free_inode(m, ino, 1);
        return -10;
    }

    if (ext2_dir_add_entry(m, parent_ino, name, ino, 2) != 0) {
        (void)ext2_free_block(m, blkno);
        (void)ext2_free_inode(m, ino, 1);
        return -11;
    }

    ext2_inode_t din;
    m_memset(&din, 0, sizeof(din));
    din.i_mode = (uint16_t)(EXT2_MODE_DIR | 0755u);
    din.i_size = m->block_size;
    din.i_links_count = 2;
    din.i_blocks = m->block_size / 512u;
    din.i_block[0] = blkno;

    if (ext2_write_inode(m, ino, &din) != 0) return -12;

    uint32_t bs = m->block_size;
    uint8_t *blk = (uint8_t*)g_api->kmalloc(bs);
    if (!blk) return -13;
    m_memset(blk, 0, bs);

    ext2_dirent_t *de1 = (ext2_dirent_t*)blk;
    de1->inode = ino;
    de1->name_len = 1;
    de1->file_type = 2;
    de1->rec_len = 12;
    ((char*)blk)[8] = '.';

    ext2_dirent_t *de2 = (ext2_dirent_t*)(blk + de1->rec_len);
    de2->inode = parent_ino;
    de2->name_len = 2;
    de2->file_type = 2;
    de2->rec_len = (uint16_t)(bs - de1->rec_len);
    ((char*)blk)[de1->rec_len + 8] = '.';
    ((char*)blk)[de1->rec_len + 9] = '.';

    if (ext2_write_block(m, blkno, blk) != 0) {
        g_api->kfree(blk);
        return -14;
    }
    g_api->kfree(blk);

    pin.i_links_count++;
    (void)ext2_write_inode(m, parent_ino, &pin);
    return 0;
}

static int ext2_unlink(fs_mount_t *mount, const char *path) {
    ext2_mount_ctx_t *m = (ext2_mount_ctx_t*)mount->ext_ctx;
    if (!m || !g_api || !g_api->block_write) return -1;
    if (!path || path[0] != '/') return -2;
    if (path[0] == '/' && path[1] == 0) return -3;

    char parent_path[512];
    const char *name = NULL;
    if (ext2_split_parent(path, parent_path, sizeof(parent_path), &name) != 0)
        return -4;
    if (!name || !*name) return -5;

    uint32_t parent_ino = 0;
    if (ext2_resolve_path(m, parent_path, &parent_ino, 0) != 0) return -6;

    uint32_t ino = 0;
    if (ext2_resolve_path(m, path, &ino, 0) != 0) return -7;

    ext2_inode_t pin;
    if (ext2_read_inode(m, parent_ino, &pin) != 0) return -8;
    if ((pin.i_mode & 0xF000u) != EXT2_MODE_DIR) return -9;

    ext2_inode_t in;
    if (ext2_read_inode(m, ino, &in) != 0) return -10;
    if ((in.i_mode & 0xF000u) == EXT2_MODE_DIR) return -11;

    if (ext2_dir_remove_entry(m, parent_ino, name) != 0) return -12;

    if (in.i_links_count > 1) {
        in.i_links_count--;
        (void)ext2_write_inode(m, ino, &in);
    } else {
        ext2_free_inode_blocks(m, &in);

        ext2_inode_t z;
        m_memset(&z, 0, sizeof(z));
        (void)ext2_write_inode(m, ino, &z);
        (void)ext2_free_inode(m, ino, 0);
    }
    return 0;
}

static int ext2_rmdir(fs_mount_t *mount, const char *path) {
    ext2_mount_ctx_t *m = (ext2_mount_ctx_t*)mount->ext_ctx;
    if (!m || !g_api || !g_api->block_write) return -1;
    if (!path || path[0] != '/') return -2;
    if (path[0] == '/' && path[1] == 0) return -3;

    char parent_path[512];
    const char *name = NULL;
    if (ext2_split_parent(path, parent_path, sizeof(parent_path), &name) != 0)
        return -4;
    if (!name || !*name) return -5;

    uint32_t parent_ino = 0;
    if (ext2_resolve_path(m, parent_path, &parent_ino, 0) != 0) return -6;

    uint32_t ino = 0;
    if (ext2_resolve_path(m, path, &ino, 0) != 0) return -7;

    ext2_inode_t pin;
    if (ext2_read_inode(m, parent_ino, &pin) != 0) return -8;
    if ((pin.i_mode & 0xF000u) != EXT2_MODE_DIR) return -9;

    ext2_inode_t din;
    if (ext2_read_inode(m, ino, &din) != 0) return -10;
    if ((din.i_mode & 0xF000u) != EXT2_MODE_DIR) return -11;
    if (!ext2_dir_is_empty(m, ino)) return -13;

    if (ext2_dir_remove_entry(m, parent_ino, name) != 0) return -14;

    ext2_free_inode_blocks(m, &din);

    ext2_inode_t z;
    m_memset(&z, 0, sizeof(z));
    (void)ext2_write_inode(m, ino, &z);
    (void)ext2_free_inode(m, ino, 1);

    if (pin.i_links_count > 2) pin.i_links_count--;
    (void)ext2_write_inode(m, parent_ino, &pin);
    return 0;
}

static int ext2_rename(fs_mount_t *mount, const char *old_path,
                       const char *new_path) {
    ext2_mount_ctx_t *m = (ext2_mount_ctx_t*)mount->ext_ctx;
    if (!m || !g_api || !g_api->block_write) return -1;
    if (!old_path || !new_path) return -2;
    if (old_path[0] != '/' || new_path[0] != '/') return -3;
    if ((old_path[0] == '/' && old_path[1] == 0) ||
        (new_path[0] == '/' && new_path[1] == 0))
        return -4;
    if (m_strcmp(old_path, new_path) == 0) return 0;

    uint32_t src_ino = 0;
    if (ext2_resolve_path(m, old_path, &src_ino, 0) != 0) return -5;

    char old_parent_path[512];
    char new_parent_path[512];
    const char *old_name = NULL;
    const char *new_name = NULL;
    if (ext2_split_parent(old_path, old_parent_path,
                          sizeof(old_parent_path), &old_name) != 0)
        return -6;
    if (ext2_split_parent(new_path, new_parent_path,
                          sizeof(new_parent_path), &new_name) != 0)
        return -6;
    if (!old_name || !*old_name || !new_name || !*new_name) return -7;

    uint32_t old_parent_ino = 0;
    uint32_t new_parent_ino = 0;
    if (ext2_resolve_path(m, old_parent_path, &old_parent_ino, 0) != 0)
        return -8;
    if (ext2_resolve_path(m, new_parent_path, &new_parent_ino, 0) != 0)
        return -8;

    ext2_inode_t src;
    if (ext2_read_inode(m, src_ino, &src) != 0) return -9;
    int src_is_dir = ((src.i_mode & 0xF000u) == EXT2_MODE_DIR);

    if (old_parent_ino == new_parent_ino && m_strcmp(old_name, new_name) == 0)
        return 0;

    if (src_is_dir) {
        if (ext2_path_is_below(new_path, old_path)) return -10;
        if (ext2_path_is_below(old_path, new_path)) return -10;
    }

    uint32_t dst_ino = 0;
    if (ext2_resolve_path(m, new_path, &dst_ino, 0) == 0) {
        if (dst_ino == src_ino) return 0;

        ext2_inode_t dst;
        if (ext2_read_inode(m, dst_ino, &dst) != 0) return -11;
        int dst_is_dir = ((dst.i_mode & 0xF000u) == EXT2_MODE_DIR);
        if (src_is_dir != dst_is_dir) return -12;

        if (dst_is_dir && !ext2_dir_is_empty(m, dst_ino)) return -13;
        if (ext2_dir_remove_entry(m, new_parent_ino, new_name) != 0)
            return -14;
        if (ext2_release_inode(m, dst_ino) != 0) return -15;

        if (dst_is_dir) {
            ext2_inode_t pin;
            if (ext2_read_inode(m, new_parent_ino, &pin) == 0 &&
                pin.i_links_count > 2) {
                pin.i_links_count--;
                (void)ext2_write_inode(m, new_parent_ino, &pin);
            }
        }
    }

    if (ext2_dir_add_entry(m, new_parent_ino, new_name, src_ino,
                           src_is_dir ? 2 : 1) != 0)
        return -16;
    if (ext2_dir_remove_entry(m, old_parent_ino, old_name) != 0)
        return -17;

    if (src_is_dir && old_parent_ino != new_parent_ino) {
        if (ext2_update_dotdot(m, src_ino, new_parent_ino) != 0)
            return -18;

        ext2_inode_t pin;
        if (ext2_read_inode(m, old_parent_ino, &pin) == 0 &&
            pin.i_links_count > 2) {
            pin.i_links_count--;
            (void)ext2_write_inode(m, old_parent_ino, &pin);
        }
        if (ext2_read_inode(m, new_parent_ino, &pin) == 0) {
            pin.i_links_count++;
            (void)ext2_write_inode(m, new_parent_ino, &pin);
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- */
/* Directory iteration                                              */
/* ---------------------------------------------------------------- */

typedef struct {
    ext2_mount_ctx_t *m;
    ext2_inode_t dir_inode;
    uint32_t lbn;
    uint32_t off;
    uint8_t *blk;
} ext2_dir_iter_t;

static fs_dir_t* ext2_opendir(fs_mount_t *mount, const char *path) {
    ext2_mount_ctx_t *m = (ext2_mount_ctx_t*)mount->ext_ctx;
    if (!m) return NULL;
    uint32_t ino = 0;
    if (ext2_resolve_path(m, path, &ino, 0) != 0) return NULL;
    ext2_inode_t in;
    if (ext2_read_inode(m, ino, &in) != 0) return NULL;
    if ((in.i_mode & 0xF000u) != EXT2_MODE_DIR) return NULL;

    fs_dir_t *d = (fs_dir_t*)g_api->kmalloc(sizeof(fs_dir_t));
    if (!d) return NULL;
    m_memset(d, 0, sizeof(*d));
    d->mount = mount;
    m_strncpy(d->path, path, sizeof(d->path) - 1);

    ext2_dir_iter_t *it = (ext2_dir_iter_t*)g_api->kmalloc(sizeof(ext2_dir_iter_t));
    if (!it) { g_api->kfree(d); return NULL; }
    m_memset(it, 0, sizeof(*it));
    it->m = m;
    it->dir_inode = in;
    it->blk = (uint8_t*)g_api->kmalloc(m->block_size);
    if (!it->blk) { g_api->kfree(it); g_api->kfree(d); return NULL; }

    d->fs_specific = it;
    return d;
}

static int ext2_readdir(fs_dir_t *dir, fs_dirent_t *entry) {
    ext2_dir_iter_t *it = (ext2_dir_iter_t*)dir->fs_specific;
    if (!it || !entry) return 0;

    uint32_t bs = it->m->block_size;
    while (it->lbn * bs < it->dir_inode.i_size) {
        if (it->off == 0) {
            uint32_t pblk = 0;
            int grc = ext2_get_block_ptr(it->m, &it->dir_inode, it->lbn, &pblk);
            if (grc != 0) return -1;
            if (pblk == 0) {
                it->lbn++;
                it->off = 0;
                continue;
            }
            if (ext2_read_block(it->m, pblk, it->blk) != 0) return -1;
        }

        if (it->off + sizeof(ext2_dirent_t) > bs) {
            it->lbn++;
            it->off = 0;
            continue;
        }

        ext2_dirent_t *de = (ext2_dirent_t*)(it->blk + it->off);
        if (de->rec_len < sizeof(ext2_dirent_t) ||
            it->off + de->rec_len > bs) {
            it->lbn++;
            it->off = 0;
            continue;
        }
        it->off += de->rec_len;

        if (de->inode == 0 || de->name_len == 0) continue;

        size_t nlen = de->name_len;
        if (nlen + 8u > de->rec_len) continue;
        if (nlen >= sizeof(entry->name)) nlen = sizeof(entry->name) - 1;
        m_memcpy(entry->name, de->name, nlen);
        entry->name[nlen] = 0;
        entry->reserved = 0;

        ext2_inode_t cin;
        if (ext2_read_inode(it->m, de->inode, &cin) != 0) continue;
        entry->is_directory = ((cin.i_mode & 0xF000u) == EXT2_MODE_DIR);
        entry->size = cin.i_size;
        return 1;
    }
    return 0;
}

static void ext2_closedir(fs_dir_t *dir) {
    if (!dir) return;
    ext2_dir_iter_t *it = (ext2_dir_iter_t*)dir->fs_specific;
    if (it) {
        if (it->blk) g_api->kfree(it->blk);
        g_api->kfree(it);
    }
    g_api->kfree(dir);
}

/* ---------------------------------------------------------------- */
/* Mount / probe / unmount                                          */
/* ---------------------------------------------------------------- */

static int ext2_probe(int vdrive_id, uint32_t partition_lba) {
    if (!g_api || !g_api->block_get_handle_for_vdrive) return 0;

    blockdev_handle_t bdev = BLOCKDEV_INVALID_HANDLE;
    if (g_api->block_get_handle_for_vdrive(vdrive_id, &bdev) != 0) return 0;

    blockdev_info_t info;
    m_memset(&info, 0, sizeof(info));
    if (g_api->block_get_info && g_api->block_get_info(bdev, &info) != 0)
        return 0;

    ext2_mount_ctx_t tmp;
    m_memset(&tmp, 0, sizeof(tmp));
    tmp.bdev = bdev;
    tmp.part_lba = partition_lba;
    tmp.sector_size = info.sector_size ? info.sector_size : 512u;

    ext2_superblock_t sb;
    if (ext2_read_super(&tmp, &sb) != 0) return 0;
    if (ext2_setup_ctx(&tmp, &sb) != 0) return 0;

    ext2_inode_t root;
    if (ext2_read_inode(&tmp, EXT2_ROOT_INO, &root) != 0) return 0;
    if ((root.i_mode & 0xF000u) != EXT2_MODE_DIR) return 0;
    if (root.i_links_count < 2) return 0;
    return 1;
}

static int ext2_mount(int vdrive_id, uint32_t partition_lba, fs_mount_t *mount) {
    if (!g_api || !g_api->block_get_handle_for_vdrive) return -10;

    blockdev_handle_t bdev = BLOCKDEV_INVALID_HANDLE;
    if (g_api->block_get_handle_for_vdrive(vdrive_id, &bdev) != 0) return -11;

    blockdev_info_t info;
    uint32_t sector_size = 512u;
    if (g_api->block_get_info && g_api->block_get_info(bdev, &info) == 0 &&
        info.sector_size)
        sector_size = info.sector_size;

    ext2_mount_ctx_t *m = (ext2_mount_ctx_t*)g_api->kmalloc(sizeof(ext2_mount_ctx_t));
    if (!m) return -1;
    m_memset(m, 0, sizeof(*m));
    m->bdev = bdev;
    m->part_lba = partition_lba;
    m->sector_size = sector_size;

    ext2_superblock_t sb;
    if (ext2_read_super(m, &sb) != 0 || ext2_setup_ctx(m, &sb) != 0) {
        g_api->kfree(m);
        return -2;
    }

    ext2_inode_t root;
    if (ext2_read_inode(m, EXT2_ROOT_INO, &root) != 0 ||
        (root.i_mode & 0xF000u) != EXT2_MODE_DIR) {
        g_api->kfree(m);
        return -3;
    }

    mount->ext_ctx = m;
    return 0;
}

static void ext2_unmount(fs_mount_t *mount) {
    if (!mount || !g_api) return;
    ext2_mount_ctx_t *m = (ext2_mount_ctx_t*)mount->ext_ctx;
    if (m) g_api->kfree(m);
    mount->ext_ctx = NULL;
}

static int ext2_list_directory(fs_mount_t *mount, const char *path) {
    if (!g_api || !g_api->com_write_string) return -1;
    fs_dir_t *d = ext2_opendir(mount, path);
    if (!d) return -2;

    g_api->com_write_string(COM1_PORT, "[ext2] dir ");
    g_api->com_write_string(COM1_PORT, path ? path : "/");
    g_api->com_write_string(COM1_PORT, "\n");

    fs_dirent_t e;
    int rc;
    while ((rc = ext2_readdir(d, &e)) > 0) {
        g_api->com_write_string(COM1_PORT, e.is_directory ? "  [D] " : "  [F] ");
        g_api->com_write_string(COM1_PORT, e.name);
        g_api->com_write_string(COM1_PORT, "\n");
    }

    ext2_closedir(d);
    return rc < 0 ? -3 : 0;
}

/* ---------------------------------------------------------------- */
/* mkfs                                                             */
/* ---------------------------------------------------------------- */

static int ext2_is_power_of(uint32_t n, uint32_t base) {
    if (n == 0) return 0;
    while (n > 1u) {
        if ((n % base) != 0u) return 0;
        n /= base;
    }
    return 1;
}

static int ext2_has_super(uint32_t group) {
    if (group == 0 || group == 1) return 1;
    return ext2_is_power_of(group, 3u) ||
           ext2_is_power_of(group, 5u) ||
           ext2_is_power_of(group, 7u);
}

static int ext2_mkfs(int vdrive_id, uint32_t partition_lba,
                     uint32_t partition_sectors, const char *volume_label) {
    if (!g_api || !g_api->block_get_handle_for_vdrive || !g_api->block_write)
        return -1;
    if (partition_sectors < 256u) return -2;

    blockdev_handle_t bdev = BLOCKDEV_INVALID_HANDLE;
    if (g_api->block_get_handle_for_vdrive(vdrive_id, &bdev) != 0) return -3;

    blockdev_info_t info;
    uint32_t sector_size = 512u;
    if (g_api->block_get_info && g_api->block_get_info(bdev, &info) == 0) {
        if (info.sector_size && info.sector_size != 512u) return -4;
    }

    const uint32_t block_size = 4096u;
    const uint32_t sectors_per_block = block_size / 512u;
    /* One block bitmap covers 32768 blocks (128 MiB at 4 KiB blocks); larger
     * volumes are split into multiple block groups. */
    const uint32_t max_bpg = block_size * 8u;
    const uint32_t inode_size = 128u;
    const uint32_t inodes_per_block = block_size / inode_size;

    uint64_t total64 = (uint64_t)partition_sectors / sectors_per_block;
    if (total64 < 64u || total64 > 0xFFFFFFFFu) return -5;
    uint32_t total_blocks = (uint32_t)total64;

    ext2_mount_ctx_t mk;
    m_memset(&mk, 0, sizeof(mk));
    mk.bdev = bdev;
    mk.part_lba = partition_lba;
    mk.sector_size = sector_size;
    mk.block_size = block_size;
    mk.inode_size = inode_size;

    /* Choose a block-group size and count. For multi-group layouts keep the
     * final group comfortably larger than its metadata. */
    uint32_t bpg;
    uint32_t groups;
    if (total_blocks <= max_bpg) {
        bpg = total_blocks;
        groups = 1u;
    } else {
        const uint32_t reserve = 2048u;
        bpg = max_bpg;
        for (;;) {
            groups = (total_blocks + bpg - 1u) / bpg;
            if (groups < 2u) groups = 2u;
            uint32_t last = total_blocks - (groups - 1u) * bpg;
            if (last >= reserve) break;
            if (bpg <= 64u) return -5;
            bpg--;
        }
    }

    /* Roughly one inode per 64 KiB of data, with at least 1024 per group. */
    uint32_t inodes_per_group = bpg / 16u;
    if (inodes_per_group < 1024u) inodes_per_group = 1024u;
    inodes_per_group = ((inodes_per_group + inodes_per_block - 1u) /
                        inodes_per_block) * inodes_per_block;
    if (inodes_per_group > block_size * 8u) inodes_per_group = block_size * 8u;

    uint32_t inode_table_blocks =
        (inodes_per_group * inode_size + block_size - 1u) / block_size;

    uint32_t gdt_bytes = groups * (uint32_t)sizeof(ext2_bgdt_t);
    uint32_t gdt_blocks = (gdt_bytes + block_size - 1u) / block_size;
    if (gdt_blocks == 0) gdt_blocks = 1u;
    uint32_t bgdt_block = 1u; /* block 0 holds the primary superblock */
    uint32_t super_gdt_blocks = 1u + gdt_blocks;

    if (groups == 1u) {
        uint32_t prefix = super_gdt_blocks + 2u + inode_table_blocks;
        if (prefix + 2u > total_blocks) return -6;
    }

    uint32_t gdt_buf_sz = gdt_blocks * block_size;
    uint8_t *gdt_buf = (uint8_t*)g_api->kmalloc(gdt_buf_sz);
    if (!gdt_buf) return -7;
    m_memset(gdt_buf, 0, gdt_buf_sz);
    ext2_bgdt_t *gdt = (ext2_bgdt_t*)gdt_buf;

    uint64_t total_free_blocks = 0;
    uint64_t total_free_inodes = 0;
    const uint32_t first_ino = EXT2_FIRST_INO_DEFAULT;

    for (uint32_t g = 0; g < groups; g++) {
        uint32_t start = g * bpg;
        if (start >= total_blocks) {
            g_api->kfree(gdt_buf);
            return -8;
        }
        uint32_t gblocks = total_blocks - start;
        if (gblocks > bpg) gblocks = bpg;

        int has_sb = ext2_has_super(g);
        uint32_t meta = has_sb ? super_gdt_blocks : 0u;
        uint32_t block_bmp = start + meta;
        uint32_t inode_bmp = block_bmp + 1u;
        uint32_t inode_table = inode_bmp + 1u;
        uint32_t prefix = meta + 2u + inode_table_blocks;
        uint32_t used = prefix;
        if (g == 0) used += 2u; /* root and lost+found directory blocks */

        if (prefix > gblocks || used > gblocks ||
            inodes_per_group <= 11u) {
            g_api->kfree(gdt_buf);
            return -8;
        }

        ext2_bgdt_t bg;
        m_memset(&bg, 0, sizeof(bg));
        bg.bg_block_bitmap = block_bmp;
        bg.bg_inode_bitmap = inode_bmp;
        bg.bg_inode_table = inode_table;
        bg.bg_free_blocks_count = (uint16_t)(gblocks - used);
        uint32_t free_inodes = inodes_per_group - (g == 0 ? 11u : 0u);
        bg.bg_free_inodes_count = (uint16_t)free_inodes;
        bg.bg_used_dirs_count = (uint16_t)(g == 0 ? 2u : 0u);

        gdt[g] = bg;
        total_free_blocks += bg.bg_free_blocks_count;
        total_free_inodes += bg.bg_free_inodes_count;
    }

    ext2_superblock_t sb;
    m_memset(&sb, 0, sizeof(sb));
    sb.s_inodes_count = groups * inodes_per_group;
    sb.s_blocks_count = total_blocks;
    sb.s_r_blocks_count = 0;
    sb.s_free_blocks_count = (uint32_t)total_free_blocks;
    sb.s_free_inodes_count = (uint32_t)total_free_inodes;
    sb.s_first_data_block = 0;
    sb.s_log_block_size = 2; /* 4096 bytes */
    sb.s_log_frag_size = 2;
    sb.s_blocks_per_group = bpg;
    sb.s_frags_per_group = bpg;
    sb.s_inodes_per_group = inodes_per_group;
    sb.s_mnt_count = 0;
    sb.s_max_mnt_count = -1;
    sb.s_magic = EXT2_MAGIC;
    sb.s_state = 1;
    sb.s_errors = 1;
    sb.s_minor_rev_level = 0;
    sb.s_creator_os = 0;
    sb.s_rev_level = 1;
    sb.s_def_resuid = 0;
    sb.s_def_resgid = 0;
    sb.s_first_ino = first_ino;
    sb.s_inode_size = inode_size;
    sb.s_block_group_nr = 0;
    sb.s_feature_compat = EXT2_FEATURE_COMPAT_NONE;
    sb.s_feature_incompat = EXT2_FEATURE_INCOMPAT_FILETYPE;
    sb.s_feature_ro_compat = EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER;

    for (int i = 0; i < 16; i++)
        sb.s_uuid[i] = (uint8_t)(0xA5u ^ (uint8_t)(i * 17u));
    sb.s_uuid[0] ^= (uint8_t)(vdrive_id & 0xFF);
    if (volume_label)
        m_strncpy(sb.s_volume_name, volume_label, sizeof(sb.s_volume_name));

    mk.sb = sb;
    mk.groups = groups;
    mk.bgdt_block = bgdt_block;
    mk.gdt_blocks = gdt_blocks;
    mk.sector_size = sector_size;

    uint8_t *blk = (uint8_t*)g_api->kmalloc(block_size);
    uint8_t *bmp = (uint8_t*)g_api->kmalloc(block_size);
    if (!blk || !bmp) {
        if (blk) g_api->kfree(blk);
        if (bmp) g_api->kfree(bmp);
        g_api->kfree(gdt_buf);
        return -9;
    }

    int rc = 0;

    /* Primary superblock and group descriptor table. */
    m_memset(blk, 0, block_size);
    m_memcpy(blk + EXT2_SUPERBLOCK_OFF, &sb, sizeof(sb));
    if (bdev_write_bytes(&mk, 0, blk, block_size) != 0) rc = -10;

    if (rc == 0 &&
        bdev_write_bytes(&mk, (uint64_t)bgdt_block * block_size,
                         gdt_buf, gdt_buf_sz) != 0)
        rc = -11;

    uint32_t block_bmp_buf = 0;
    uint32_t inode_bmp_buf = 0;
    uint32_t itbl_buf = 0;
    uint32_t root_block = 0;
    uint32_t lostfound_block = 0;

    for (uint32_t g = 0; g < groups && rc == 0; g++) {
        ext2_bgdt_t bg = gdt[g];
        uint32_t start = g * bpg;
        uint32_t gblocks = total_blocks - start;
        if (gblocks > bpg) gblocks = bpg;

        block_bmp_buf = bg.bg_block_bitmap;
        inode_bmp_buf = bg.bg_inode_bitmap;
        itbl_buf = bg.bg_inode_table;

        int has_sb = ext2_has_super(g);
        if (g > 0 && has_sb) {
            ext2_superblock_t bsb = sb;
            bsb.s_block_group_nr = (uint16_t)g;
            m_memset(blk, 0, block_size);
            m_memcpy(blk, &bsb, sizeof(bsb));
            if (bdev_write_bytes(&mk, (uint64_t)start * block_size,
                                 blk, block_size) != 0) {
                rc = -12;
                break;
            }
            if (bdev_write_bytes(&mk,
                                 (uint64_t)(start + 1u) * block_size,
                                 gdt_buf, gdt_buf_sz) != 0) {
                rc = -13;
                break;
            }
        }

        /* Block bitmap */
        m_memset(bmp, 0, block_size);
        uint32_t used_blocks = gblocks - bg.bg_free_blocks_count;
        for (uint32_t b = 0; b < used_blocks; b++) set_bit(bmp, b);
        for (uint32_t b = gblocks; b < block_size * 8u; b++) set_bit(bmp, b);
        if (bdev_write_bytes(&mk, (uint64_t)block_bmp_buf * block_size,
                             bmp, block_size) != 0) {
            rc = -14;
            break;
        }

        /* Inode bitmap */
        m_memset(bmp, 0, block_size);
        if (g == 0) {
            for (uint32_t i = 0; i < EXT2_LOST_FOUND_INO; i++)
                set_bit(bmp, i);
        }
        for (uint32_t b = inodes_per_group; b < block_size * 8u; b++)
            set_bit(bmp, b);
        if (bdev_write_bytes(&mk, (uint64_t)inode_bmp_buf * block_size,
                             bmp, block_size) != 0) {
            rc = -15;
            break;
        }

        /* Inode table */
        ext2_inode_t root;
        ext2_inode_t lf;
        uint32_t prefix = (has_sb ? super_gdt_blocks : 0u) + 2u +
                          inode_table_blocks;
        if (g == 0) {
            root_block = start + prefix;
            lostfound_block = root_block + 1u;

            m_memset(&root, 0, sizeof(root));
            root.i_mode = (uint16_t)(EXT2_MODE_DIR | 0755u);
            root.i_size = block_size;
            root.i_links_count = 3;
            root.i_blocks = block_size / 512u;
            root.i_block[0] = root_block;

            m_memset(&lf, 0, sizeof(lf));
            lf.i_mode = (uint16_t)(EXT2_MODE_DIR | 0700u);
            lf.i_size = block_size;
            lf.i_links_count = 2;
            lf.i_blocks = block_size / 512u;
            lf.i_block[0] = lostfound_block;

            m_memset(blk, 0, block_size);
            m_memcpy(blk + inode_size * (EXT2_ROOT_INO - 1u),
                     &root, sizeof(root));
            m_memcpy(blk + inode_size * (EXT2_LOST_FOUND_INO - 1u),
                     &lf, sizeof(lf));
            if (bdev_write_bytes(&mk, (uint64_t)itbl_buf * block_size,
                                 blk, block_size) != 0) {
                rc = -16;
                break;
            }
            m_memset(blk, 0, block_size);
            for (uint32_t b = 1; b < inode_table_blocks; b++) {
                if (bdev_write_bytes(&mk,
                                     (uint64_t)(itbl_buf + b) * block_size,
                                     blk, block_size) != 0) {
                    rc = -16;
                    break;
                }
            }
            if (rc != 0) break;
        } else {
            m_memset(blk, 0, block_size);
            for (uint32_t b = 0; b < inode_table_blocks; b++) {
                if (bdev_write_bytes(&mk,
                                     (uint64_t)(itbl_buf + b) * block_size,
                                     blk, block_size) != 0) {
                    rc = -16;
                    break;
                }
            }
            if (rc != 0) break;
        }
    }

    if (rc == 0) {
        /* Root directory: '.', '..', 'lost+found'. */
        m_memset(blk, 0, block_size);
        ext2_dirent_t *de1 = (ext2_dirent_t*)blk;
        de1->inode = EXT2_ROOT_INO;
        de1->name_len = 1;
        de1->file_type = 2;
        de1->rec_len = 12;
        ((char*)blk)[8] = '.';

        ext2_dirent_t *de2 = (ext2_dirent_t*)(blk + de1->rec_len);
        de2->inode = EXT2_ROOT_INO;
        de2->name_len = 2;
        de2->file_type = 2;
        de2->rec_len = 12;
        ((char*)blk)[de1->rec_len + 8] = '.';
        ((char*)blk)[de1->rec_len + 9] = '.';

        ext2_dirent_t *de3 =
            (ext2_dirent_t*)(blk + de1->rec_len + de2->rec_len);
        de3->inode = EXT2_LOST_FOUND_INO;
        de3->name_len = 10;
        de3->file_type = 2;
        de3->rec_len =
            (uint16_t)(block_size - (de1->rec_len + de2->rec_len));
        m_memcpy((uint8_t*)de3 + 8, "lost+found", 10);

        if (bdev_write_bytes(&mk, (uint64_t)root_block * block_size,
                             blk, block_size) != 0) rc = -17;

        /* lost+found directory: '.', '..'. */
        if (rc == 0) {
            m_memset(blk, 0, block_size);
            ext2_dirent_t *lf1 = (ext2_dirent_t*)blk;
            lf1->inode = EXT2_LOST_FOUND_INO;
            lf1->name_len = 1;
            lf1->file_type = 2;
            lf1->rec_len = 12;
            ((char*)blk)[8] = '.';

            ext2_dirent_t *lf2 = (ext2_dirent_t*)(blk + lf1->rec_len);
            lf2->inode = EXT2_ROOT_INO;
            lf2->name_len = 2;
            lf2->file_type = 2;
            lf2->rec_len = (uint16_t)(block_size - lf1->rec_len);
            ((char*)blk)[lf1->rec_len + 8] = '.';
            ((char*)blk)[lf1->rec_len + 9] = '.';

            if (bdev_write_bytes(&mk, (uint64_t)lostfound_block * block_size,
                                 blk, block_size) != 0)
                rc = -18;
        }
    }

    g_api->kfree(blk);
    g_api->kfree(bmp);
    g_api->kfree(gdt_buf);
    return rc;
}

static const fs_ext_driver_ops_t g_ext2_ops = {
    .probe = ext2_probe,
    .mount = ext2_mount,
    .unmount = ext2_unmount,
    .mkfs = ext2_mkfs,
    .read_file = ext2_read_file,
    .write_file = ext2_write_file,
    .create_file = ext2_create_file,
    .write_file_at = ext2_write_file_at,
    .stat = ext2_stat,
    .file_exists = ext2_file_exists,
    .directory_exists = ext2_dir_exists,
    .list_directory = ext2_list_directory,
    .mkdir = ext2_mkdir,
    .rmdir = ext2_rmdir,
    .unlink = ext2_unlink,
    .rename = ext2_rename,
    .opendir = ext2_opendir,
    .readdir = ext2_readdir,
    .closedir = ext2_closedir,
};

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

static void i32_to_dec(char *out, size_t out_sz, int32_t v) {
    if (!out || out_sz == 0) return;
    if (v < 0) {
        if (out_sz < 2) { out[0] = 0; return; }
        out[0] = '-';
        u32_to_dec(out + 1, out_sz - 1, (uint32_t)(-v));
    } else {
        u32_to_dec(out, out_sz, (uint32_t)v);
    }
}

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    g_api = api;
    if (!api || api->abi_version != 1) return -1;
    if (!api->fs_register_driver) return -2;
    if (!api->block_get_handle_for_vdrive || !api->block_read ||
        !api->block_get_info)
        return -3;

    int r = api->fs_register_driver("ext2", &g_ext2_ops);
    if (api->com_write_string) {
        api->com_write_string(COM1_PORT, "[SQRM-EXT2] registered ext2 driver rc=");
        char buf[16];
        i32_to_dec(buf, sizeof(buf), r);
        api->com_write_string(COM1_PORT, buf);
        api->com_write_string(COM1_PORT, "\n");
    }
    return r;
}
