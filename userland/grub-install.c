/*
 * grub-install.c - ModuOS GRUB installer (BIOS / MBR only)
 *
 * core.img is built on the host by real grub-mkimage (make-grub.sh). This
 * program only does what grub-bios-setup does: merge boot.img into the MBR,
 * write core.img into the gap before the first partition, and verify both.
 *
 * Usage:
 *   grub-install <vDriveN> [--part N] [--dir <path>] [--yes]
 *
 * Files expected in --dir (default /appdata/grub-install/):
 *   boot.img core.img unicode.pf2 (font optional)
 */

#include "libc/libc.h"
#include "libc/string.h"
#include <stdint.h>

#define DEFAULT_GRUB_DIR  "/appdata/grub-install/"
#define SECTOR_SIZE       512u
#define CORE_LBA          1u
#define MAX_CORE_SIZE     (0x78000u)          /* i386-pc low memory limit */

#define GRUB_SUBDIR       "/ModuOS/System64/boot/grub"
#define MARKER_NAME       "moduos.installed"  /* searched for by core.img */

/* boot.img layout (include/grub/i386/pc/boot.h) */
#define BOOT_BPB_START      0x03
#define BOOT_BPB_END        0x5A
#define BOOT_KERNEL_SECTOR  0x5C
#define BOOT_DRIVE          0x64
#define BOOT_DRIVE_CHECK    0x66
#define MBR_DISKSIG         0x1B8
#define MBR_PARTTABLE       0x1BE

/* diskboot.img blocklist: the last 12 bytes of core.img's first sector */
#define BLOCKLIST_START     0x1F4
#define BLOCKLIST_LEN       0x1FC
#define BLOCKLIST_SEG       0x1FE

static uint32_t rd16(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p) {
    return rd16(p) | (rd16(p + 2) << 16);
}

static int parse_uint(const char *s, uint32_t *out) {
    uint32_t v = 0;
    if (!*s) return 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return 0;
        v = v * 10 + (uint32_t)(*s - '0');
        if (v > 255) return 0;
    }
    *out = v;
    return 1;
}

/* Accepts exactly "vDriveN" or "$/dev/vDriveN". Never guesses drive 0. */
static int parse_drive(const char *s, uint8_t *vid) {
    uint32_t v;
    if (strncmp(s, "$/dev/", 6) == 0) s += 6;
    if (strncmp(s, "vDrive", 6) != 0 || !parse_uint(s + 6, &v)) return 0;
    *vid = (uint8_t)v;
    return 1;
}

static uint8_t *read_file(const char *path, size_t *out_size) {
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return NULL;

    off_t sz = lseek(fd, 0, SEEK_END);
    if (sz <= 0 || lseek(fd, 0, SEEK_SET) != 0) { close(fd); return NULL; }

    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { close(fd); return NULL; }

    size_t got = 0;
    while (got < (size_t)sz) {
        ssize_t n = read(fd, buf + got, (size_t)sz - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);

    if (got != (size_t)sz) { free(buf); return NULL; }
    *out_size = got;
    return buf;
}

static int write_file(const char *path, const uint8_t *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, data + done, len - done);
        if (n <= 0) break;
        done += (size_t)n;
    }
    close(fd);
    return done == len ? 0 : -1;
}

static int file_exists(const char *path) {
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

static int dir_exists(const char *path) {
    int fd = opendir(path);
    if (fd < 0) return 0;
    closedir(fd);
    return 1;
}

/* ---- Target partition ------------------------------------------------ */

typedef struct {
    int  slot;
    int  we_mounted;
    char path[160];              /* $/mnt/<name> */
} target_t;

static int mounted_slot(uint8_t vid, uint32_t lba) {
    fs_mount_info_t mi[MAX_MOUNTS];
    int n = list_mounts(mi, MAX_MOUNTS);
    for (int i = 0; i < n; i++)
        if (mi[i].vdrive_id == (int)vid && (uint32_t)mi[i].partition_lba == lba)
            return mi[i].slot;
    return -1;
}

static int mount_path(uint8_t vid, int part, int slot, char *out, size_t cap) {
    /* Device-based name first: labels are often identical (MODUOS). */
    char want[40];
    snprintf(want, sizeof(want), "vDrive%u-p%d", (unsigned)vid, part);

    int dir = opendir("$/mnt");
    if (dir >= 0) {
        char name[128]; int isd; uint32_t sz;
        while (readdir(dir, name, sizeof(name), &isd, &sz) > 0) {
            if (strncmp(name, want, strlen(want)) == 0) {
                snprintf(out, cap, "$/mnt/%s", name);
                closedir(dir);
                return 1;
            }
        }
        closedir(dir);
    }

    fs_mount_info_t mi[MAX_MOUNTS];
    int n = list_mounts(mi, MAX_MOUNTS);
    for (int i = 0; i < n; i++) {
        if (mi[i].slot != slot || !mi[i].label[0]) continue;
        snprintf(out, cap, "$/mnt/%s", mi[i].label);
        if (dir_exists(out)) return 1;
    }
    return 0;
}

static void release_target(target_t *t) {
    if (t->we_mounted) unmount_slot(t->slot);
    t->we_mounted = 0;
}

/* Mounts partition `part` (1-4) and checks that ModuOS is installed on it. */
static int open_target(uint8_t vid, int part, uint32_t lba, target_t *t) {
    char probe[256];

    memset(t, 0, sizeof(*t));
    t->slot = mounted_slot(vid, lba);
    if (t->slot < 0) {
        t->slot = mount_drive((int)vid, lba, 0);
        if (t->slot < 0) return 0;
        t->we_mounted = 1;
    }

    if (mount_path(vid, part, t->slot, t->path, sizeof(t->path))) {
        snprintf(probe, sizeof(probe), "%s/ModuOS/System64/mdsys.sqr", t->path);
        if (file_exists(probe)) {
            snprintf(probe, sizeof(probe), "%s" GRUB_SUBDIR "/grub.cfg", t->path);
            if (file_exists(probe)) return 1;
        }
    }
    release_target(t);
    return 0;
}

/* ---- Validation ------------------------------------------------------ */

static const char *check_images(const uint8_t *boot, size_t boot_size,
                                const uint8_t *core, size_t core_size) {
    if (boot_size != SECTOR_SIZE || rd16(boot + 510) != 0xAA55)
        return "boot.img is not a 512-byte boot sector";
    if (rd32(boot + BOOT_KERNEL_SECTOR) != CORE_LBA ||
        rd32(boot + BOOT_KERNEL_SECTOR + 4) != 0 || boot[BOOT_DRIVE] != 0xFF)
        return "boot.img is not an unmodified GRUB i386-pc boot.img";
    if (core_size <= SECTOR_SIZE || core_size > MAX_CORE_SIZE)
        return "core.img has an impossible size";

    uint32_t rest = (uint32_t)((core_size - SECTOR_SIZE + SECTOR_SIZE - 1) / SECTOR_SIZE);
    if (rd32(core + BLOCKLIST_START) != CORE_LBA + 1 ||
        rd32(core + BLOCKLIST_START + 4) != 0 ||
        rd16(core + BLOCKLIST_LEN) != rest ||
        rd16(core + BLOCKLIST_SEG) != 0x820)
        return "core.img was not built by grub-mkimage -O i386-pc (run make-grub.sh)";
    return NULL;
}

/* Returns an error string, or NULL if core_sectors fit before every partition. */
static const char *check_mbr(const uint8_t *mbr, uint32_t core_sectors) {
    if (rd16(mbr + 510) != 0xAA55)
        return "no MBR on this drive (partition it and run setup first)";

    int used = 0;
    for (int p = 0; p < 4; p++) {
        const uint8_t *e = mbr + MBR_PARTTABLE + p * 16;
        if (e[4] == 0) continue;
        if (e[4] == 0xEE) return "this is a GPT disk; only MBR disks are supported";
        if (rd32(e + 12) == 0) continue;
        if (rd32(e + 8) < CORE_LBA + core_sectors)
            return "not enough space between the MBR and the first partition";
        used++;
    }
    return used ? NULL : "the drive has no partitions";
}

/* ---- Disk I/O -------------------------------------------------------- */

static int write_verified(uint8_t vid, uint32_t lba, uint32_t count,
                          const uint8_t *data) {
    uint8_t back[SECTOR_SIZE];
    for (uint32_t i = 0; i < count; i++)
        if (vdrive_write_sector(vid, lba + i, data + (size_t)i * SECTOR_SIZE) < 0)
            return -1;
    for (uint32_t i = 0; i < count; i++) {
        if (vdrive_read_sector(vid, lba + i, back) < 0) return -1;
        if (memcmp(back, data + (size_t)i * SECTOR_SIZE, SECTOR_SIZE) != 0) return -1;
    }
    return 0;
}

/* ---- Entry point ----------------------------------------------------- */

static int usage(void) {
    printf("Usage: grub-install <vDriveN> [options]\n\n"
           "  --part N      partition holding ModuOS (1-4), if more than one does\n"
           "  --dir <path>  directory with boot.img and core.img\n"
           "                (default " DEFAULT_GRUB_DIR ")\n"
           "  --yes         do not ask for confirmation\n");
    return 1;
}

static int fail(const char *msg) {
    printf("grub-install: error: %s\n", msg);
    return 1;
}

int md_main(long argc, char **argv) {
    const char *dir = DEFAULT_GRUB_DIR;
    const char *device = NULL;
    uint32_t want_part = 0;
    int assume_yes = 0;
    uint8_t vid = 0;

    for (long i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--yes") == 0) {
            assume_yes = 1;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            dir = argv[++i];
        } else if (strcmp(argv[i], "--part") == 0 && i + 1 < argc) {
            if (!parse_uint(argv[++i], &want_part) || want_part < 1 || want_part > 4)
                return fail("--part must be 1, 2, 3 or 4");
        } else if (argv[i][0] != '-' && !device) {
            device = argv[i];
        } else {
            return usage();
        }
    }
    if (!device) return usage();
    if (!parse_drive(device, &vid)) return fail("drive must look like vDrive0");

    /* Load and check everything before touching the disk. */
    char path[256];
    size_t boot_size = 0, core_size = 0, font_size = 0;

    snprintf(path, sizeof(path), "%s/boot.img", dir);
    uint8_t *boot = read_file(path, &boot_size);
    if (!boot) return fail("cannot read boot.img");

    snprintf(path, sizeof(path), "%s/core.img", dir);
    uint8_t *core_file = read_file(path, &core_size);
    if (!core_file) return fail("cannot read core.img (run make-grub.sh and rebuild the ISO)");

    const char *err = check_images(boot, boot_size, core_file, core_size);
    if (err) return fail(err);

    uint32_t core_sectors = (uint32_t)((core_size + SECTOR_SIZE - 1) / SECTOR_SIZE);
    uint8_t *core = (uint8_t *)malloc((size_t)core_sectors * SECTOR_SIZE);
    if (!core) return fail("out of memory");
    memset(core, 0, (size_t)core_sectors * SECTOR_SIZE);
    memcpy(core, core_file, core_size);
    free(core_file);

    uint8_t mbr[SECTOR_SIZE];
    if (vdrive_read_sector(vid, 0, mbr) < 0) return fail("cannot read the MBR");
    err = check_mbr(mbr, core_sectors);
    if (err) return fail(err);

    /* Find the partition that setup installed to. */
    target_t target;
    int part = 0, found = 0;
    for (int p = 1; p <= 4; p++) {
        const uint8_t *e = mbr + MBR_PARTTABLE + (p - 1) * 16;
        if (want_part && (uint32_t)p != want_part) continue;
        if (e[4] == 0 || rd32(e + 12) == 0) continue;
        if (!open_target(vid, p, rd32(e + 8), &target)) continue;
        release_target(&target);
        part = p;
        found++;
    }
    if (!found) return fail("no ModuOS installation found on this drive (run setup first)");
    if (found > 1) return fail("several ModuOS partitions; choose one with --part N");

    uint32_t part_lba = rd32(mbr + MBR_PARTTABLE + (part - 1) * 16 + 8);

    printf("Drive:      vDrive%u (MBR)\n", (unsigned)vid);
    printf("ModuOS on:  partition %d\n", part);
    printf("core.img:   %u sectors at LBA %u\n", (unsigned)core_sectors, CORE_LBA);
    printf("\nThis replaces the boot code on vDrive%u. Partitions are kept.\n", (unsigned)vid);
    if (!assume_yes) {
        printf("Type yes to continue: ");
        if (strcmp(input(), "yes") != 0) return fail("cancelled, nothing was written");
    }

    /* Files first: if this fails the disk's boot code is still untouched. */
    if (!open_target(vid, part, part_lba, &target))
        return fail("cannot mount the ModuOS partition");

    snprintf(path, sizeof(path), "%s" GRUB_SUBDIR "/" MARKER_NAME, target.path);
    if (write_file(path, (const uint8_t *)"ModuOS\n", 7) != 0) {
        release_target(&target);
        return fail("cannot write to the ModuOS partition");
    }

    snprintf(path, sizeof(path), "%s/unicode.pf2", dir);
    uint8_t *font = read_file(path, &font_size);
    if (font) {
        snprintf(path, sizeof(path), "%s" GRUB_SUBDIR "/unicode.pf2", target.path);
        if (write_file(path, font, font_size) != 0)
            printf("Warning: could not copy unicode.pf2; the menu will be text mode.\n");
        free(font);
    } else {
        printf("Warning: no unicode.pf2; the menu will be text mode.\n");
    }
    release_target(&target);

    /* core.img goes first, so a failure here leaves the old MBR in place. */
    if (write_verified(vid, CORE_LBA, core_sectors, core) != 0)
        return fail("writing core.img failed; the MBR was not changed");
    free(core);

    /* Same merge that grub-bios-setup performs for a hard disk. */
    memcpy(boot + BOOT_BPB_START, mbr + BOOT_BPB_START, BOOT_BPB_END - BOOT_BPB_START);
    memcpy(boot + MBR_DISKSIG, mbr + MBR_DISKSIG, 510 - MBR_DISKSIG);
    boot[BOOT_DRIVE_CHECK]     = 0x90;
    boot[BOOT_DRIVE_CHECK + 1] = 0x90;

    if (write_verified(vid, 0, 1, boot) != 0) {
        vdrive_write_sector(vid, 0, mbr);   /* best effort restore */
        return fail("writing the MBR failed; tried to restore the old one");
    }
    free(boot);

    printf("Installation finished. No error reported.\n");
    return 0;
}
