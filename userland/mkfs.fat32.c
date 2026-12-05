/*
 * mkfs.fat32.c — FAT32 formatter for ModuOS userland.
 *
 * Usage:
 *   mkfs.fat32 <vdrive_id> <p1|p2|p3|p4> [--label LABEL] [-f]
 *
 * Without -f, asks for confirmation. Formatting is destructive.
 */

#include "libc/moduos.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#define SECTOR_SIZE       512u
#define RESERVED_SECTORS  32u
#define NUM_FATS          2u
#define FAT32_MIN_CLUSTERS 65525u
#define FAT32_MAX_CLUSTERS 0x0FFFFFF5u
#define DEVICE_PATH_MAX   64

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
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
    unsigned long v = 0;

    if (!s || !*s)
        return -1;

    for (; *s; ++s) {
        unsigned digit;
        if (*s < '0' || *s > '9')
            return -1;
        digit = (unsigned)(*s - '0');
        if ((unsigned long)digit > max || v > (max - digit) / 10)
            return -1;
        v = v * 10 + digit;
    }

    *out = v;
    return 0;
}

static uint32_t choose_sectors_per_cluster(uint32_t partition_sectors)
{
    uint64_t size_mb = ((uint64_t)partition_sectors * SECTOR_SIZE) /
                       (1024u * 1024u);

    /* Conventional cluster sizing; final FAT32 cluster-count validation
       below rejects partitions that are too small for a real FAT32 volume. */
    if (size_mb <= 8192)  return 8;   /* 4 KiB */
    if (size_mb <= 16384) return 16;  /* 8 KiB */
    if (size_mb <= 32768) return 32;  /* 16 KiB */
    return 64;                        /* 32 KiB */
}

/*
 * Solve FAT size and data-cluster count together. FAT size includes the
 * two reserved FAT entries, and is rounded up to an 8-sector boundary.
 */
static int calculate_layout(uint32_t total_sectors, uint32_t spc,
                            uint32_t *fat_sectors_out,
                            uint32_t *clusters_out,
                            uint32_t *first_data_out)
{
    uint64_t fat_sectors = 8;
    uint64_t previous;
    uint64_t clusters;
    unsigned iterations;

    if (total_sectors <= RESERVED_SECTORS)
        return -1;

    for (iterations = 0; iterations < 32; ++iterations) {
        uint64_t overhead = RESERVED_SECTORS + NUM_FATS * fat_sectors;
        uint64_t needed;

        if (overhead >= total_sectors)
            return -1;

        clusters = (total_sectors - overhead) / spc;
        needed = ((clusters + 2) * 4 + (SECTOR_SIZE - 1)) /
                 SECTOR_SIZE;
        needed = ((needed + 7) / 8) * 8;

        previous = fat_sectors;
        fat_sectors = needed;
        if (fat_sectors == previous)
            break;
    }

    if (iterations == 32 || fat_sectors > UINT32_MAX)
        return -1;

    {
        uint64_t first_data = RESERVED_SECTORS + NUM_FATS * fat_sectors;
        if (first_data >= total_sectors)
            return -1;

        clusters = (total_sectors - first_data) / spc;
        if (clusters < FAT32_MIN_CLUSTERS ||
            clusters > FAT32_MAX_CLUSTERS)
            return -1;

        *fat_sectors_out = (uint32_t)fat_sectors;
        *clusters_out = (uint32_t)clusters;
        *first_data_out = (uint32_t)first_data;
    }

    return 0;
}

/* Read the MBR partition table using explicit little-endian decoding. */
static int get_partition_info(uint8_t drive, int part_num,
                              uint32_t *start_lba, uint32_t *sector_count)
{
    uint8_t *mbr;
    const uint8_t *entry;

    if (part_num < 1 || part_num > 4) {
        printf("mkfs.fat32: partition must be p1 through p4\n");
        return -1;
    }

    mbr = (uint8_t *)malloc(SECTOR_SIZE);
    if (!mbr) {
        printf("mkfs.fat32: out of memory reading MBR\n");
        return -1;
    }

    /* vdrive_* returns 0 on success and a negative error on failure. */
    if (vdrive_read_sector(drive, 0, mbr) < 0) {
        printf("mkfs.fat32: cannot read MBR from vDrive%u\n", drive);
        free(mbr);
        return -1;
    }

    if (mbr[510] != 0x55 || mbr[511] != 0xAA) {
        printf("mkfs.fat32: invalid MBR signature on vDrive%u\n", drive);
        free(mbr);
        return -1;
    }

    entry = mbr + 446 + (part_num - 1) * 16;
    *start_lba = le32(entry + 8);
    *sector_count = le32(entry + 12);
    free(mbr);

    if (*sector_count == 0) {
        printf("mkfs.fat32: partition p%d is empty\n", part_num);
        return -1;
    }

    return 0;
}

/*
 * Read DevFS metadata in the same key/value format used by mdparted.
 * Unknown/missing keys are left as zero; the actual disk read remains the
 * authoritative test that the vDrive is accessible.
 */
static int check_device_state(uint8_t drive, int part_num)
{
    char path[DEVICE_PATH_MAX];
    char buf[2048];
    char tmp[32];
    int fd;
    ssize_t n;
    size_t used = 0;
    int read_only = 0;
    int mounted = 0;

    snprintf(path, sizeof(path), "$/dev/vDrive%u", drive);
    fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return 0; /* Some builds may not expose this metadata node. */

    while (used < sizeof(buf) - 1 &&
           (n = read(fd, buf + used, sizeof(buf) - 1 - used)) > 0)
        used += (size_t)n;
    close(fd);
    buf[used] = '\0';

    {
        const char *p = buf;
        while (*p) {
            const char *line = p;
            const char *end;
            size_t key_len;

            while (*p && *p != '\n')
                ++p;
            end = p;
            if (*p == '\n')
                ++p;

            key_len = (size_t)(end - line);
            if (key_len > 9 && memcmp(line, "read_only", 9) == 0) {
                const char *v = line + 9;
                while (v < end && (*v == ' ' || *v == ':' || *v == '\t'))
                    ++v;
                read_only = (v < end && *v != '0');
            }

            snprintf(tmp, sizeof(tmp), "part%d_mounted", part_num);
            key_len = strlen(tmp);
            if ((size_t)(end - line) >= key_len &&
                memcmp(line, tmp, key_len) == 0) {
                const char *v = line + key_len;
                while (v < end && (*v == ' ' || *v == ':' || *v == '\t'))
                    ++v;
                mounted = (v < end && *v != '0');
            }
        }
    }

    if (read_only) {
        printf("mkfs.fat32: vDrive%u is read-only\n", drive);
        return -1;
    }
    if (mounted) {
        printf("mkfs.fat32: partition p%d is mounted; unmount it first\n",
               part_num);
        return -1;
    }

    return 0;
}

static void make_boot_sector(uint8_t *boot, uint32_t partition_lba,
                             uint32_t total_sectors, uint32_t spc,
                             uint32_t fat_sectors, const char *label)
{
    static const char no_name[11] = "NO NAME    ";
    static const char boot_msg[] =
        "This is not a bootable device. Please insert a bootable medium.";

    memset(boot, 0, SECTOR_SIZE);

    boot[0] = 0xEB;
    boot[1] = 0x58;
    boot[2] = 0x90;
    memcpy(boot + 3, "MODUOS  ", 8);

    put_le16(boot + 11, SECTOR_SIZE);
    boot[13] = (uint8_t)spc;
    put_le16(boot + 14, RESERVED_SECTORS);
    boot[16] = NUM_FATS;
    put_le16(boot + 17, 0);             /* FAT32 root entry count */
    put_le16(boot + 19, 0);             /* FAT32 total sectors 16 */
    boot[21] = 0xF8;
    put_le16(boot + 22, 0);             /* FAT16 FAT size */
    put_le16(boot + 24, 63);            /* sectors per track */
    put_le16(boot + 26, 255);            /* heads */
    put_le32(boot + 28, partition_lba);
    put_le32(boot + 32, total_sectors);
    put_le32(boot + 36, fat_sectors);
    put_le16(boot + 40, 0);             /* ext flags */
    put_le16(boot + 42, 0);             /* filesystem version */
    put_le32(boot + 44, 2);             /* root directory cluster */
    put_le16(boot + 48, 1);             /* FSInfo sector */
    put_le16(boot + 50, 6);             /* backup boot sector */

    boot[64] = 0x80;                    /* drive number */
    boot[66] = 0x29;                    /* extended boot signature */
    put_le32(boot + 67, 0x78563412);    /* volume serial */

    if (label && label[0]) {
        size_t i;
        for (i = 0; i < 11 && label[i]; ++i)
            boot[71 + i] = (uint8_t)label[i];
        while (i < 11)
            boot[71 + i++] = ' ';
    } else {
        memcpy(boot + 71, no_name, 11);
    }

    memcpy(boot + 82, "FAT32   ", 8);
    memcpy(boot + 90, boot_msg,
           sizeof(boot_msg) - 1 < 420 ? sizeof(boot_msg) - 1 : 420);
    boot[510] = 0x55;
    boot[511] = 0xAA;
}

static void make_fsinfo(uint8_t *fsinfo, uint32_t free_clusters)
{
    memset(fsinfo, 0, SECTOR_SIZE);
    put_le32(fsinfo + 0,   0x41615252);
    put_le32(fsinfo + 484, 0x61417272);
    put_le32(fsinfo + 488, free_clusters);
    put_le32(fsinfo + 492, 3);          /* next free cluster */
    put_le32(fsinfo + 508, 0xAA550000); /* bytes 510-511 = 55 AA */
}

static int write_zeros(uint8_t drive, uint64_t lba, uint32_t count,
                       uint8_t *zero_sector)
{
    uint32_t i;
    memset(zero_sector, 0, SECTOR_SIZE);
    for (i = 0; i < count; ++i) {
        if (vdrive_write_sector(drive, lba + i, zero_sector) < 0) {
            printf("mkfs.fat32: write failed at LBA %lu\n",
                   (unsigned long)(lba + i));
            return -1;
        }
    }
    return 0;
}

static int format_fat32(uint8_t drive, int part_num,
                        uint32_t partition_lba, uint32_t partition_sectors,
                        const char *label, uint32_t requested_spc)
{
    uint32_t spc = requested_spc ? requested_spc :
                   choose_sectors_per_cluster(partition_sectors);
    uint32_t fat_sectors, clusters, first_data;
    uint8_t *boot = NULL, *fsinfo = NULL, *sector = NULL;
    uint64_t partition_end = (uint64_t)partition_lba + partition_sectors;
    uint32_t fat_num, i;
    int rc = -1;

    if (partition_end > 0x100000000ULL) {
        printf("mkfs.fat32: partition LBA range overflows MBR address space\n");
        return -1;
    }

    if (check_device_state(drive, part_num) < 0)
        return -1;

    if (spc == 0 || spc > 128 || (spc & (spc - 1)) != 0) {
        printf("mkfs.fat32: invalid sectors-per-cluster value\n");
        return -1;
    }

    if (calculate_layout(partition_sectors, spc, &fat_sectors,
                         &clusters, &first_data) < 0) {
        printf("mkfs.fat32: partition is too small or too large for FAT32 "
               "with %u sectors/cluster\n", spc);
        printf("mkfs.fat32: FAT32 requires at least %u data clusters\n",
               FAT32_MIN_CLUSTERS);
        return -1;
    }

    printf("FAT32: vDrive%u p%d, start LBA %u, sectors %u\n",
           drive, part_num, partition_lba, partition_sectors);
    printf("FAT32: cluster size %u sectors (%u KiB), clusters %u\n",
           spc, spc / 2, clusters);
    printf("FAT32: reserved %u, FAT size %u sectors each, data starts at %u\n",
           RESERVED_SECTORS, fat_sectors, first_data);

    /*
     * Keep disk-I/O buffers on the heap as in the original formatter.
     * mdparted demonstrates that stack buffers also work with the current
     * vdrive_* interface, but heap buffers preserve this tool's existing
     * buffer strategy.
     */
    boot = (uint8_t *)malloc(SECTOR_SIZE);
    fsinfo = (uint8_t *)malloc(SECTOR_SIZE);
    sector = (uint8_t *)malloc(SECTOR_SIZE);
    if (!boot || !fsinfo || !sector) {
        printf("mkfs.fat32: out of memory allocating sector buffers\n");
        goto out;
    }

    make_boot_sector(boot, partition_lba, partition_sectors, spc,
                     fat_sectors, label);
    make_fsinfo(fsinfo, clusters - 1); /* root cluster 2 is allocated */

    /* Primary and backup boot sectors. */
    if (vdrive_write_sector(drive, partition_lba, boot) < 0 ||
        vdrive_write_sector(drive, (uint64_t)partition_lba + 6, boot) < 0) {
        printf("mkfs.fat32: failed writing primary/backup boot sector\n");
        goto out;
    }

    /* Primary and backup FSInfo sectors (relative sectors 1 and 7). */
    if (vdrive_write_sector(drive, (uint64_t)partition_lba + 1, fsinfo) < 0 ||
        vdrive_write_sector(drive, (uint64_t)partition_lba + 7, fsinfo) < 0) {
        printf("mkfs.fat32: failed writing primary/backup FSInfo\n");
        goto out;
    }

    /* Initialise both FAT copies. FAT entries 0, 1 and 2 are reserved/EOC. */
    for (fat_num = 0; fat_num < NUM_FATS; ++fat_num) {
        uint64_t fat_start = (uint64_t)partition_lba + RESERVED_SECTORS +
                             (uint64_t)fat_num * fat_sectors;

        if (write_zeros(drive, fat_start, fat_sectors, sector) < 0)
            goto out;

        memset(sector, 0, SECTOR_SIZE);
        sector[0] = 0xF8;
        sector[1] = 0xFF; sector[2] = 0xFF; sector[3] = 0x0F;
        sector[4] = 0xFF; sector[5] = 0xFF; sector[6] = 0xFF; sector[7] = 0x0F;
        sector[8] = 0xFF; sector[9] = 0xFF; sector[10] = 0xFF; sector[11] = 0x0F;

        if (vdrive_write_sector(drive, fat_start, sector) < 0) {
            printf("mkfs.fat32: failed initialising FAT copy %u\n", fat_num + 1);
            goto out;
        }
    }

    /* Cluster 2 is the root directory; its FAT entry is already EOC. */
    if (write_zeros(drive, (uint64_t)partition_lba + first_data,
                    spc, sector) < 0)
        goto out;

    printf("FAT32: format complete; label '%s'\n",
           (label && label[0]) ? label : "NO NAME");
    rc = 0;

out:
    free(sector);
    free(fsinfo);
    free(boot);
    return rc;
}

int md_main(long argc, char **argv)
{
    unsigned long parsed;
    uint8_t drive;
    int part_num;
    uint32_t partition_lba, partition_sectors;
    const char *label = "NO NAME";
    int force = 0;
    int i;
    char answer[16];

    if (argc < 3) {
        printf("Usage: mkfs.fat32 <vdrive_id> <p1|p2|p3|p4> "
               "[--label LABEL] [-f]\n");
        return 1;
    }

    if (parse_uint(argv[1], 255, &parsed) < 0) {
        printf("mkfs.fat32: invalid vDrive ID '%s'\n", argv[1]);
        return 1;
    }
    drive = (uint8_t)parsed;

    if ((argv[2][0] != 'p' && argv[2][0] != 'P') ||
        parse_uint(argv[2] + 1, 4, &parsed) < 0 || parsed < 1) {
        printf("mkfs.fat32: expected partition p1 through p4\n");
        return 1;
    }
    part_num = (int)parsed;

    for (i = 3; i < argc; ++i) {
        if (strcmp(argv[i], "--label") == 0) {
            if (i + 1 >= argc) {
                printf("mkfs.fat32: --label requires a value\n");
                return 1;
            }
            label = argv[++i];
        } else if (strcmp(argv[i], "-f") == 0) {
            force = 1;
        } else {
            printf("mkfs.fat32: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }

    if (label[0] == '\0' || strlen(label) > 11) {
        printf("mkfs.fat32: volume label must contain 1-11 characters\n");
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
            printf("mkfs.fat32: aborted\n");
            return 1;
        }
    }

    return format_fat32(drive, part_num, partition_lba,
                        partition_sectors, label, 0);
}
