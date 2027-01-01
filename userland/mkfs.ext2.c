/*
 * mkfs.ext2.c — Minimal EXT2 formatter for ModuOS userland.
 *
 * Usage:
 *   mkfs.ext2 <vdrive_id> <p1|p2|p3|p4> [--label LABEL] [-f]
 *
 * Creates a single-block-group EXT2 filesystem with 4 KiB blocks,
 * 128-byte inodes, 1024 inodes, and the root/lost+found directories.
 * Without -f, asks for confirmation. Formatting is destructive.
 */

#include "libc/moduos.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#define SECTOR_SIZE          512u
#define EXT2_BLOCK_SIZE      4096u
#define SECTORS_PER_BLOCK    (EXT2_BLOCK_SIZE / SECTOR_SIZE)
#define EXT2_MAGIC           0xEF53u
#define EXT2_INODES_PER_GROUP 1024u
#define EXT2_INODE_SIZE      128u
#define EXT2_LABEL_MAX       16u
#define DEVICE_PATH_MAX      64
#define DEVICE_INFO_MAX      2048
#define EXT2_MAX_GROUP_BLOCKS (EXT2_BLOCK_SIZE * 8u)

/* One block group only. Layout is relative to the partition start. */
#define SUPER_BLOCK          0u
#define BGDT_BLOCK           1u
#define BLOCK_BITMAP_BLOCK   2u
#define INODE_BITMAP_BLOCK   3u
#define INODE_TABLE_BLOCK    4u
#define INODE_TABLE_BLOCKS   ((EXT2_INODES_PER_GROUP * EXT2_INODE_SIZE) / EXT2_BLOCK_SIZE)
#define FIRST_DATA_BLOCK     (INODE_TABLE_BLOCK + INODE_TABLE_BLOCKS)
#define ROOT_INODE           2u
#define LOST_FOUND_INODE     11u

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static int parse_uint(const char *s, unsigned long max, unsigned long *out)
{
    unsigned long value = 0;

    if (!s || !*s)
        return -1;

    for (; *s; ++s) {
        unsigned digit;
        if (*s < '0' || *s > '9')
            return -1;
        digit = (unsigned)(*s - '0');
        if ((unsigned long)digit > max || value > (max - digit) / 10)
            return -1;
        value = value * 10 + digit;
    }

    *out = value;
    return 0;
}

static void set_bit(uint8_t *bitmap, uint32_t bit)
{
    bitmap[bit >> 3] |= (uint8_t)(1u << (bit & 7));
}

static int get_partition_info(uint8_t drive, int part_num,
                              uint32_t *start_lba, uint32_t *sector_count)
{
    uint8_t *mbr;
    const uint8_t *entry;

    if (part_num < 1 || part_num > 4) {
        printf("mkfs.ext2: partition must be p1 through p4\n");
        return -1;
    }

    mbr = (uint8_t *)malloc(SECTOR_SIZE);
    if (!mbr) {
        printf("mkfs.ext2: out of memory reading MBR\n");
        return -1;
    }

    if (vdrive_read_sector(drive, 0, mbr) < 0) {
        printf("mkfs.ext2: cannot read MBR from vDrive%u\n", drive);
        free(mbr);
        return -1;
    }

    if (mbr[510] != 0x55 || mbr[511] != 0xAA) {
        printf("mkfs.ext2: invalid MBR signature on vDrive%u\n", drive);
        free(mbr);
        return -1;
    }

    entry = mbr + 446 + (part_num - 1) * 16;
    *start_lba = get_le32(entry + 8);
    *sector_count = get_le32(entry + 12);
    free(mbr);

    if (*sector_count == 0) {
        printf("mkfs.ext2: partition p%d is empty\n", part_num);
        return -1;
    }

    return 0;
}

/* Match mdparted's DevFS key/value metadata checks where available. */
static int check_device_state(uint8_t drive, int part_num)
{
    char path[DEVICE_PATH_MAX];
    char buf[DEVICE_INFO_MAX];
    char part_key[32];
    int fd;
    ssize_t n;
    size_t used = 0;
    int read_only = 0;
    int mounted = 0;

    snprintf(path, sizeof(path), "$/dev/vDrive%u", drive);
    fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return 0; /* Metadata node is optional on some builds. */

    while (used < sizeof(buf) - 1 &&
           (n = read(fd, buf + used, sizeof(buf) - 1 - used)) > 0)
        used += (size_t)n;
    close(fd);
    buf[used] = '\0';

    snprintf(part_key, sizeof(part_key), "part%d_mounted", part_num);
    {
        const char *p = buf;
        while (*p) {
            const char *line = p;
            const char *end;
            const char *value;
            size_t key_len;

            while (*p && *p != '\n')
                ++p;
            end = p;
            if (*p == '\n')
                ++p;

            value = line;
            if ((size_t)(end - line) >= 9 &&
                memcmp(line, "read_only", 9) == 0) {
                value = line + 9;
                while (value < end && (*value == ' ' || *value == ':' || *value == '\t' || *value == '='))
                    ++value;
                read_only = (value < end && *value != '0' && *value != 'n' && *value != 'N' && *value != 'f' && *value != 'F');
            }

            key_len = strlen(part_key);
            if ((size_t)(end - line) >= key_len &&
                memcmp(line, part_key, key_len) == 0) {
                value = line + key_len;
                while (value < end && (*value == ' ' || *value == ':' || *value == '\t' || *value == '='))
                    ++value;
                mounted = (value < end && *value != '0' && *value != 'n' && *value != 'N' && *value != 'f' && *value != 'F');
            }
        }
    }

    if (read_only) {
        printf("mkfs.ext2: vDrive%u is read-only\n", drive);
        return -1;
    }
    if (mounted) {
        printf("mkfs.ext2: partition p%d is mounted; unmount it first\n", part_num);
        return -1;
    }

    return 0;
}

/* Write one 4 KiB filesystem block (eight 512-byte sectors). */
static int write_block(uint8_t drive, uint32_t partition_lba,
                       uint32_t block_no, const uint8_t *buffer)
{
    uint64_t lba = (uint64_t)partition_lba +
                   (uint64_t)block_no * SECTORS_PER_BLOCK;

    if (vdrive_write(drive, lba, SECTORS_PER_BLOCK, buffer) < 0) {
        printf("mkfs.ext2: write failed at LBA %lu (block %u)\n",
               (unsigned long)lba, block_no);
        return -1;
    }
    return 0;
}

static void make_superblock(uint8_t *sb, uint32_t total_blocks,
                            uint32_t free_blocks, const char *label,
                            uint8_t drive)
{
    uint32_t i;

    memset(sb, 0, 1024);

    put_le32(sb + 0, EXT2_INODES_PER_GROUP);          /* s_inodes_count */
    put_le32(sb + 4, total_blocks);                   /* s_blocks_count */
    put_le32(sb + 8, 0);                              /* s_r_blocks_count */
    put_le32(sb + 12, free_blocks);                   /* s_free_blocks_count */
    put_le32(sb + 16, EXT2_INODES_PER_GROUP - 11);    /* s_free_inodes_count */
    put_le32(sb + 20, 0);                             /* s_first_data_block */
    put_le32(sb + 24, 2);                             /* s_log_block_size: 4096 */
    put_le32(sb + 28, 2);                             /* s_log_frag_size */
    put_le32(sb + 32, total_blocks);                  /* s_blocks_per_group */
    put_le32(sb + 36, total_blocks);                  /* s_frags_per_group */
    put_le32(sb + 40, EXT2_INODES_PER_GROUP);         /* s_inodes_per_group */
    put_le16(sb + 52, 0);                             /* s_mnt_count */
    put_le16(sb + 54, 0xFFFF);                        /* s_max_mnt_count */
    put_le16(sb + 56, EXT2_MAGIC);                    /* s_magic */
    put_le16(sb + 58, 1);                             /* s_state: clean */
    put_le16(sb + 60, 1);                             /* s_errors: continue */
    put_le16(sb + 62, 0);                             /* s_minor_rev_level */
    put_le32(sb + 64, 0);                             /* s_lastcheck */
    put_le32(sb + 68, 0);                             /* s_checkinterval */
    put_le32(sb + 72, 0);                             /* s_creator_os: Linux */
    put_le32(sb + 76, 1);                             /* s_rev_level: dynamic */
    put_le16(sb + 80, 0);                             /* s_def_resuid */
    put_le16(sb + 82, 0);                             /* s_def_resgid */
    put_le32(sb + 84, 11);                            /* s_first_ino */
    put_le16(sb + 88, EXT2_INODE_SIZE);               /* s_inode_size */
    put_le16(sb + 90, 0);                             /* s_block_group_nr */
    put_le32(sb + 92, 0);                             /* s_feature_compat */
    put_le32(sb + 96, 2);                             /* s_feature_incompat: FILETYPE */
    put_le32(sb + 100, 0);                            /* s_feature_ro_compat */

    for (i = 0; i < 16; ++i)
        sb[104 + i] = (uint8_t)(0xA5u ^ (uint8_t)(i * 17u));
    sb[104] ^= drive;

    if (label && label[0]) {
        size_t len = strlen(label);
        if (len > EXT2_LABEL_MAX)
            len = EXT2_LABEL_MAX;
        memcpy(sb + 120, label, len);                /* s_volume_name */
    }
}

static void make_group_descriptor(uint8_t *bgdt, uint32_t free_blocks)
{
    memset(bgdt, 0, EXT2_BLOCK_SIZE);
    put_le32(bgdt + 0, BLOCK_BITMAP_BLOCK);
    put_le32(bgdt + 4, INODE_BITMAP_BLOCK);
    put_le32(bgdt + 8, INODE_TABLE_BLOCK);
    put_le16(bgdt + 12, (uint16_t)free_blocks);
    put_le16(bgdt + 14, (uint16_t)(EXT2_INODES_PER_GROUP - 11));
    put_le16(bgdt + 16, 2); /* root and lost+found directories */
}

static void make_inode(uint8_t *inode, uint16_t mode, uint32_t size,
                       uint16_t links, uint32_t data_block)
{
    memset(inode, 0, EXT2_INODE_SIZE);
    put_le16(inode + 0, mode);
    put_le32(inode + 4, size);
    put_le16(inode + 26, links);
    put_le32(inode + 28, SECTORS_PER_BLOCK); /* i_blocks is in 512-byte sectors */
    put_le32(inode + 40, data_block);         /* i_block[0] */
}

static void make_directory_entry(uint8_t *entry, uint32_t inode,
                                 uint16_t rec_len, uint8_t name_len,
                                 uint8_t file_type, const char *name)
{
    put_le32(entry + 0, inode);
    put_le16(entry + 4, rec_len);
    entry[6] = name_len;
    entry[7] = file_type;
    if (name_len)
        memcpy(entry + 8, name, name_len);
}

static int format_ext2(uint8_t drive, int part_num,
                       uint32_t partition_lba, uint32_t partition_sectors,
                       const char *label)
{
    uint32_t total_blocks = partition_sectors / SECTORS_PER_BLOCK;
    uint32_t root_block = FIRST_DATA_BLOCK;
    uint32_t lost_found_block = FIRST_DATA_BLOCK + 1;
    uint32_t used_blocks = lost_found_block + 1;
    uint32_t free_blocks;
    uint64_t partition_end = (uint64_t)partition_lba + partition_sectors;
    uint8_t *block = NULL;
    uint8_t *block_bitmap = NULL;
    uint8_t *inode_bitmap = NULL;
    uint32_t b;
    int rc = -1;

    if (check_device_state(drive, part_num) < 0)
        return -1;

    if (partition_end > 0x100000000ULL) {
        printf("mkfs.ext2: partition LBA range overflows MBR address space\n");
        return -1;
    }
    if (partition_sectors < 128 || total_blocks < used_blocks + 1) {
        printf("mkfs.ext2: partition is too small for this EXT2 layout\n");
        return -1;
    }
    if (total_blocks > EXT2_MAX_GROUP_BLOCKS) {
        printf("mkfs.ext2: this single-group formatter supports at most %u blocks\n",
               EXT2_MAX_GROUP_BLOCKS);
        return -1;
    }

    free_blocks = total_blocks - used_blocks;

    printf("EXT2: vDrive%u p%d, start LBA %u, sectors %u\n",
           drive, part_num, partition_lba, partition_sectors);
    printf("EXT2: block size %u bytes, blocks %u, inodes %u\n",
           EXT2_BLOCK_SIZE, total_blocks, EXT2_INODES_PER_GROUP);
    printf("EXT2: block bitmap %u, inode bitmap %u, inode table %u-%u\n",
           BLOCK_BITMAP_BLOCK, INODE_BITMAP_BLOCK, INODE_TABLE_BLOCK,
           INODE_TABLE_BLOCK + INODE_TABLE_BLOCKS - 1);

    block = (uint8_t *)malloc(EXT2_BLOCK_SIZE);
    block_bitmap = (uint8_t *)malloc(EXT2_BLOCK_SIZE);
    inode_bitmap = (uint8_t *)malloc(EXT2_BLOCK_SIZE);
    if (!block || !block_bitmap || !inode_bitmap) {
        printf("mkfs.ext2: out of memory allocating filesystem buffers\n");
        goto out;
    }

    /* Clear all metadata blocks and the two initial directory blocks. */
    memset(block, 0, EXT2_BLOCK_SIZE);
    for (b = 0; b < FIRST_DATA_BLOCK + 2; ++b) {
        if (write_block(drive, partition_lba, b, block) < 0)
            goto out;
    }

    /* Initialize the entire inode table (not just its first block). */
    for (b = 0; b < INODE_TABLE_BLOCKS; ++b) {
        if (write_block(drive, partition_lba, INODE_TABLE_BLOCK + b, block) < 0)
            goto out;
    }

    /* Block bitmap: metadata and directory blocks are allocated. */
    memset(block_bitmap, 0, EXT2_BLOCK_SIZE);
    for (b = 0; b < used_blocks; ++b)
        set_bit(block_bitmap, b);
    for (b = total_blocks; b < EXT2_MAX_GROUP_BLOCKS; ++b)
        set_bit(block_bitmap, b); /* mark bitmap padding as unavailable */

    /* Inodes 1 through 11 are reserved/allocated, including root and lost+found. */
    memset(inode_bitmap, 0, EXT2_BLOCK_SIZE);
    for (b = 0; b < 11; ++b)
        set_bit(inode_bitmap, b);
    for (b = EXT2_INODES_PER_GROUP; b < EXT2_MAX_GROUP_BLOCKS; ++b)
        set_bit(inode_bitmap, b);

    /* Superblock is at byte offset 1024 within filesystem block zero. */
    memset(block, 0, EXT2_BLOCK_SIZE);
    make_superblock(block + 1024, total_blocks, free_blocks, label, drive);
    if (write_block(drive, partition_lba, SUPER_BLOCK, block) < 0)
        goto out;

    make_group_descriptor(block, free_blocks);
    if (write_block(drive, partition_lba, BGDT_BLOCK, block) < 0)
        goto out;
    if (write_block(drive, partition_lba, BLOCK_BITMAP_BLOCK, block_bitmap) < 0)
        goto out;
    if (write_block(drive, partition_lba, INODE_BITMAP_BLOCK, inode_bitmap) < 0)
        goto out;

    /* Root inode (#2) and lost+found inode (#11), both in table block 4. */
    memset(block, 0, EXT2_BLOCK_SIZE);
    make_inode(block + EXT2_INODE_SIZE * (ROOT_INODE - 1),
               (uint16_t)(0x4000u | 0755u), EXT2_BLOCK_SIZE, 3, root_block);
    make_inode(block + EXT2_INODE_SIZE * (LOST_FOUND_INODE - 1),
               (uint16_t)(0x4000u | 0700u), EXT2_BLOCK_SIZE, 2, lost_found_block);
    if (write_block(drive, partition_lba, INODE_TABLE_BLOCK, block) < 0)
        goto out;

    /* Root directory: '.', '..', and 'lost+found'. */
    memset(block, 0, EXT2_BLOCK_SIZE);
    make_directory_entry(block, 2, 12, 1, 2, ".");
    make_directory_entry(block + 12, 2, 12, 2, 2, "..");
    make_directory_entry(block + 24, LOST_FOUND_INODE,
                         (uint16_t)(EXT2_BLOCK_SIZE - 24), 10, 2, "lost+found");
    if (write_block(drive, partition_lba, root_block, block) < 0)
        goto out;

    /* lost+found directory: '.', '..'. */
    memset(block, 0, EXT2_BLOCK_SIZE);
    make_directory_entry(block, LOST_FOUND_INODE, 12, 1, 2, ".");
    make_directory_entry(block + 12, ROOT_INODE,
                         (uint16_t)(EXT2_BLOCK_SIZE - 12), 2, 2, "..");
    if (write_block(drive, partition_lba, lost_found_block, block) < 0)
        goto out;

    printf("EXT2: format complete; label '%s'\n",
           (label && label[0]) ? label : "(none)");
    rc = 0;

out:
    free(inode_bitmap);
    free(block_bitmap);
    free(block);
    return rc;
}

int md_main(long argc, char **argv)
{
    unsigned long parsed;
    uint8_t drive;
    int part_num;
    uint32_t partition_lba;
    uint32_t partition_sectors;
    const char *label = "";
    int force = 0;
    int i;
    char answer[16];

    if (argc < 3) {
        printf("Usage: mkfs.ext2 <vdrive_id> <p1|p2|p3|p4> [--label LABEL] [-f]\n");
        return 1;
    }

    if (parse_uint(argv[1], 255, &parsed) < 0) {
        printf("mkfs.ext2: invalid vDrive ID '%s'\n", argv[1]);
        return 1;
    }
    drive = (uint8_t)parsed;

    if ((argv[2][0] != 'p' && argv[2][0] != 'P') ||
        parse_uint(argv[2] + 1, 4, &parsed) < 0 || parsed < 1) {
        printf("mkfs.ext2: expected partition p1 through p4\n");
        return 1;
    }
    part_num = (int)parsed;

    for (i = 3; i < argc; ++i) {
        if (strcmp(argv[i], "--label") == 0) {
            if (i + 1 >= argc) {
                printf("mkfs.ext2: --label requires a value\n");
                return 1;
            }
            label = argv[++i];
        } else if (strcmp(argv[i], "-f") == 0) {
            force = 1;
        } else {
            printf("mkfs.ext2: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }

    if (strlen(label) > EXT2_LABEL_MAX) {
        printf("mkfs.ext2: volume label must be at most %u characters\n",
               EXT2_LABEL_MAX);
        return 1;
    }

    if (get_partition_info(drive, part_num, &partition_lba,
                           &partition_sectors) < 0)
        return 1;
    if (check_device_state(drive, part_num) < 0)
        return 1;

    printf("\nWARNING: this will DESTROY all data on vDrive%u partition p%d.\n",
           drive, part_num);
    printf("Target: LBA %u, %u sectors (%lu MiB)\n",
           partition_lba, partition_sectors,
           (unsigned long)(((uint64_t)partition_sectors * SECTOR_SIZE) /
                           (1024u * 1024u)));

    if (!force) {
        printf("Type 'yes' to continue: ");
        if (input_line_to_buffer(answer, sizeof(answer)) < 0 ||
            strcmp(answer, "yes") != 0) {
            printf("mkfs.ext2: aborted\n");
            return 1;
        }
    }

    return format_ext2(drive, part_num, partition_lba,
                       partition_sectors, label);
}
