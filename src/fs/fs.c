//fs.c - Kernel-owned mount table with FORMAT support
#include "moduos/fs/fs.h"
#include "moduos/fs/fd.h"
#include "moduos/fs/hvfs_cache.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/errno.h"
#include "moduos/kernel/security/cap.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/arch/AMD64/interrupts/timer.h"

// External FS driver registry (third-party)
#define FS_EXT_MAX_DRIVERS 256

typedef struct {
    int in_use;
    char name[16];
    const fs_ext_driver_ops_t *ops;
} fs_ext_driver_entry_t;

static fs_ext_driver_entry_t g_ext_drivers[FS_EXT_MAX_DRIVERS];

int fs_register_driver(const char *name, const fs_ext_driver_ops_t *ops) {
    fs_init();
    if (!name || !name[0] || !ops || !ops->probe || !ops->mount) return -1;

    for (int i = 0; i < FS_EXT_MAX_DRIVERS; i++) {
        if (g_ext_drivers[i].in_use && strcmp(g_ext_drivers[i].name, name) == 0) return -2;
    }

    for (int i = 0; i < FS_EXT_MAX_DRIVERS; i++) {
        if (!g_ext_drivers[i].in_use) {
            g_ext_drivers[i].in_use = 1;
            strncpy(g_ext_drivers[i].name, name, sizeof(g_ext_drivers[i].name) - 1);
            g_ext_drivers[i].name[sizeof(g_ext_drivers[i].name) - 1] = 0;
            g_ext_drivers[i].ops = ops;
            com_write_string(COM1_PORT, "[FS] Registered external FS driver: ");
            com_write_string(COM1_PORT, g_ext_drivers[i].name);
            com_write_string(COM1_PORT, "\n");
            return 0;
        }
    }

    return -3;
}

int fs_ext_mkfs(const char *driver_name, int vdrive_id, uint32_t partition_lba, uint32_t partition_sectors, const char *volume_label) {
    fs_init();
    if (!driver_name || !driver_name[0]) return -1;

    for (int i = 0; i < FS_EXT_MAX_DRIVERS; i++) {
        if (!g_ext_drivers[i].in_use || !g_ext_drivers[i].ops) continue;
        if (strcmp(g_ext_drivers[i].name, driver_name) != 0) continue;
        if (!g_ext_drivers[i].ops->mkfs) return -2;
        return g_ext_drivers[i].ops->mkfs(vdrive_id, partition_lba, partition_sectors, volume_label);
    }

    return -3;
}

#include "moduos/drivers/Drive/vDrive.h"
#include "moduos/drivers/graphics/VGA.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/memory/memory.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/spinlock.h"

/* Kernel mount table - like Linux's mount namespace */
#define MAX_MOUNTS 26

/* MBR partition table parsing (for P1..P4 labels) */
#define MBR_PARTITION_TABLE_OFFSET 0x1BE
#define MBR_PARTITION_ENTRY_SIZE   16

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Return 0 if not found/unknown, else 1..4 for matching MBR partition entry. */
static int fs_mbr_partition_index_for_lba(int vdrive_id, uint32_t partition_lba) {
    if (partition_lba == 0) return 0;

    vdrive_t *d = vdrive_get((uint8_t)vdrive_id);
    if (!d || !d->present) return 0;

    /* MBR only makes sense on 512-byte sector disks. */
    if (d->sector_size != 512) return 0;

    uint8_t *mbr = (uint8_t*)kmalloc(512);
    if (!mbr) return 0;

    if (vdrive_read_sector((uint8_t)vdrive_id, 0, mbr) != VDRIVE_SUCCESS) { kfree(mbr); return 0; }
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) { kfree(mbr); return 0; }

    for (int i = 0; i < 4; i++) {
        const uint8_t *e = mbr + MBR_PARTITION_TABLE_OFFSET + i * MBR_PARTITION_ENTRY_SIZE;
        uint8_t type = e[4];
        uint32_t first_lba = read_le32(e + 8);
        if (type == 0x00) continue;
        if (first_lba == partition_lba) { kfree(mbr); return i + 1; }
    }
    kfree(mbr);
    return 0;
}

// Return number of valid MBR partitions (0..4) and fill arrays with first LBA/type.
static int fs_mbr_list_partitions(int vdrive_id, uint32_t out_first_lba[4], uint8_t out_type[4]) {
    if (out_first_lba) for (int i = 0; i < 4; i++) out_first_lba[i] = 0;
    if (out_type) for (int i = 0; i < 4; i++) out_type[i] = 0;

    vdrive_t *d = vdrive_get((uint8_t)vdrive_id);
    if (!d || !d->present) return 0;
    if (d->sector_size != 512) return 0;

    uint8_t *mbr = (uint8_t*)kmalloc(512);
    if (!mbr) return 0;

    if (vdrive_read_sector((uint8_t)vdrive_id, 0, mbr) != VDRIVE_SUCCESS) { kfree(mbr); return 0; }
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) { kfree(mbr); return 0; }

    int count = 0;
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = mbr + MBR_PARTITION_TABLE_OFFSET + i * MBR_PARTITION_ENTRY_SIZE;
        uint8_t type = e[4];
        uint32_t first_lba = read_le32(e + 8);
        if (type == 0x00 || first_lba == 0) continue;
        if (out_first_lba) out_first_lba[i] = first_lba;
        if (out_type) out_type[i] = type;
        count++;
    }
    kfree(mbr);
    return count;
}

int fs_mbr_get_partition(int vdrive_id, int part_no, uint32_t *out_start_lba, uint32_t *out_sectors, uint8_t *out_type) {
    fs_init();
    if (out_start_lba) *out_start_lba = 0;
    if (out_sectors) *out_sectors = 0;
    if (out_type) *out_type = 0;

    if (part_no < 1 || part_no > 4) return -1;

    vdrive_t *d = vdrive_get((uint8_t)vdrive_id);
    if (!d || !d->present) return -2;
    if (d->sector_size != 512) return -3;

    uint8_t *mbr = (uint8_t*)kmalloc(512);
    if (!mbr) return -7;

    if (vdrive_read_sector((uint8_t)vdrive_id, 0, mbr) != VDRIVE_SUCCESS) { kfree(mbr); return -4; }
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) { kfree(mbr); return -5; }

    int idx = part_no - 1;
    const uint8_t *e = mbr + MBR_PARTITION_TABLE_OFFSET + idx * MBR_PARTITION_ENTRY_SIZE;
    uint8_t type = e[4];
    uint32_t first_lba = read_le32(e + 8);
    uint32_t sectors = read_le32(e + 12);

    if (type == 0x00 || first_lba == 0 || sectors == 0) { kfree(mbr); return -6; }

    if (out_start_lba) *out_start_lba = first_lba;
    if (out_sectors) *out_sectors = sectors;
    if (out_type) *out_type = type;
    kfree(mbr);
    return 0;
}

static int fs_try_external_mount(int vdrive_id, uint32_t lba, fs_mount_t *mount, const char **out_name) {
    if (out_name) *out_name = NULL;
    if (!mount) return 0;

    for (int i = 0; i < FS_EXT_MAX_DRIVERS; i++) {
        if (!g_ext_drivers[i].in_use || !g_ext_drivers[i].ops) continue;

#ifdef FS_EXT_DEBUG
        // Debug: show probe address to verify SQRM relocations worked
        {
            uint64_t opsp = (uint64_t)g_ext_drivers[i].ops;
            uint64_t probep = (uint64_t)g_ext_drivers[i].ops->probe;
            com_printf(COM1_PORT,
                       "[FS] ext probe %s ops=%08x%08x probe=%08x%08x lba=%u\n",
                       g_ext_drivers[i].name,
                       (unsigned)(opsp >> 32), (unsigned)(opsp & 0xFFFFFFFFu),
                       (unsigned)(probep >> 32), (unsigned)(probep & 0xFFFFFFFFu),
                       (unsigned)lba);
        }
#endif

        int pr = g_ext_drivers[i].ops->probe(vdrive_id, lba);
        if (pr != 1) continue;

        // prepare external mount
        mount->type = FS_TYPE_EXTERNAL;
        mount->handle = -1;
        mount->valid = 1;
        mount->ext_ops = g_ext_drivers[i].ops;
        mount->ext_ctx = NULL;
        memset(mount->ext_name, 0, sizeof(mount->ext_name));
        strncpy(mount->ext_name, g_ext_drivers[i].name, sizeof(mount->ext_name) - 1);

        if (g_ext_drivers[i].ops->mount(vdrive_id, lba, mount) == 0) {
            if (out_name) *out_name = mount->ext_name;
            return 1;
        }

        // mount failed; clear and continue
        mount->valid = 0;
        mount->ext_ops = NULL;
        mount->ext_ctx = NULL;
        mount->ext_name[0] = 0;
    }

    return 0;
}

// Try one named external driver on a specific partition. Used when the caller
// asks for an explicit filesystem type.
static int fs_try_external_mount_named(int vdrive_id, uint32_t lba,
                                       const char *name, fs_mount_t *mount) {
    if (!name || !mount) return 0;

    for (int i = 0; i < FS_EXT_MAX_DRIVERS; i++) {
        if (!g_ext_drivers[i].in_use || !g_ext_drivers[i].ops) continue;
        if (strcmp(g_ext_drivers[i].name, name) != 0) continue;
        if (g_ext_drivers[i].ops->probe(vdrive_id, lba) != 1) return 0;

        mount->type = FS_TYPE_EXTERNAL;
        mount->handle = -1;
        mount->valid = 1;
        mount->ext_ops = g_ext_drivers[i].ops;
        mount->ext_ctx = NULL;
        memset(mount->ext_name, 0, sizeof(mount->ext_name));
        strncpy(mount->ext_name, g_ext_drivers[i].name,
                sizeof(mount->ext_name) - 1);

        if (g_ext_drivers[i].ops->mount(vdrive_id, lba, mount) == 0) return 1;

        mount->valid = 0;
        mount->ext_ops = NULL;
        mount->ext_ctx = NULL;
        mount->ext_name[0] = 0;
        return 0;
    }

    return 0;
}

typedef struct {
    fs_mount_t mount;
    int vdrive_id;
    uint32_t partition_lba;
    int partition_index; /* 0=none/unknown, else 1..4 for MBR partitions */
    char mount_point[256];
    int in_use;
} mount_entry_t;

static mount_entry_t mount_table[MAX_MOUNTS];
static int mount_table_initialized = 0;
static spinlock_t mount_table_lock;

/* FS tracing (timing) */
static int g_fs_trace = 0;
void fs_set_trace(int enabled) { g_fs_trace = enabled ? 1 : 0; }
int fs_get_trace(void) { return g_fs_trace; }

/* Initialize mount table */
void fs_init(void) {
    if (mount_table_initialized) return;
    
    for (int i = 0; i < MAX_MOUNTS; i++) {
        mount_table[i].in_use = 0;
        mount_table[i].mount.valid = 0;
        mount_table[i].mount.type = FS_TYPE_UNKNOWN;
        mount_table[i].mount.handle = -1;
        mount_table[i].vdrive_id = -1;
        mount_table[i].partition_lba = 0;
        mount_table[i].partition_index = 0;
        mount_table[i].mount_point[0] = '\0';
    }
    
    mount_table_initialized = 1;
    spinlock_init(&mount_table_lock);
    com_write_string(COM1_PORT, "[FS] Mount table initialized\n");
}

/* Find free slot */
static int find_free_slot(void) {
    for (int i = 0; i < MAX_MOUNTS; i++) {
        /* Open files name a mount by slot number, so a slot whose volume
         * went away stays reserved until they are closed. */
        if (!mount_table[i].in_use && !fd_mount_slot_busy(i)) return i;
    }
    return -1;
}

/* Check if drive already mounted */
static int find_existing_mount(int vdrive_id, uint32_t partition_lba) {
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mount_table[i].in_use &&
            mount_table[i].vdrive_id == vdrive_id &&
            mount_table[i].partition_lba == partition_lba) {
            return i;
        }
    }
    return -1;
}

/* Format a partition with FAT32 */
int fs_format(int vdrive_id, uint32_t partition_lba, uint32_t partition_sectors,
              const char* volume_label, uint32_t sectors_per_cluster) {
    fs_init();
    
    /* Validate vDrive */
    if (!vdrive_is_ready(vdrive_id)) {
        com_write_string(COM1_PORT, "[FS] Format failed: vDrive not ready\n");
        VGA_Write("FS: vDrive not ready\n");
        return -1;
    }
    
    /* Check if already mounted - must unmount first */
    int existing = find_existing_mount(vdrive_id, partition_lba);
    if (existing >= 0) {
        com_write_string(COM1_PORT, "[FS] Format failed: Drive is mounted (unmount first)\n");
        VGA_Write("FS: Drive is mounted - unmount first\n");
        return -2;
    }
    
    /* Validate partition size */
    if (partition_sectors == 0) {
        com_write_string(COM1_PORT, "[FS] Format failed: Invalid partition size\n");
        VGA_Write("FS: Invalid partition size\n");
        return -3;
    }
    
    /* Format using FAT32 driver */
    com_write_string(COM1_PORT, "[FS] Formatting vDrive ");
    char vd_str[4];
    vd_str[0] = '0' + vdrive_id;
    vd_str[1] = '\0';
    com_write_string(COM1_PORT, vd_str);
    com_write_string(COM1_PORT, " at LBA ");
    char lba_str[16];
    itoa(partition_lba, lba_str, 10);
    com_write_string(COM1_PORT, lba_str);
    com_write_string(COM1_PORT, "...\n");
    
    VGA_Write("FS: Formatting ");
    VGA_Write(volume_label ? volume_label : "NO NAME");
    VGA_Write("...\n");
    
    int result = fs_ext_mkfs("fat32", vdrive_id, partition_lba,
                             partition_sectors, volume_label);
    (void)sectors_per_cluster; /* cluster size is derived from volume size */
    
    if (result != 0) {
        com_write_string(COM1_PORT, "[FS] Format failed with code ");
        char code_str[8];
        itoa(result, code_str, 10);
        com_write_string(COM1_PORT, code_str);
        com_write_string(COM1_PORT, "\n");
        VGA_Write("FS: Format FAILED\n");
        return -4;
    }
    
    com_write_string(COM1_PORT, "[FS] Format successful!\n");
    VGA_Write("FS: Format complete!\n");
    
    return 0;
}

/* Mount filesystem - USES vDrive! */
static int fs_mount_drive_locked(int vdrive_id, uint32_t partition_lba, fs_type_t type) {
    fs_init();
    
    /* Validate vDrive */
    if (!vdrive_is_ready(vdrive_id)) {
        com_write_string(COM1_PORT, "[FS] vDrive not ready\n");
        return -6;
    }
    
    /* Check if already mounted */
    int existing = find_existing_mount(vdrive_id, partition_lba);
    if (existing >= 0) {
        com_write_string(COM1_PORT, "[FS] Drive already mounted\n");
        return -2;
    }
    
    /* Find free slot */
    int slot = find_free_slot();
    if (slot < 0) {
        com_write_string(COM1_PORT, "[FS] Mount table full\n");
        return -3;
    }
    
    /* Mount the filesystem. Every filesystem is an external SQRM module now. */
    fs_mount_t mount = {0};
    int mounted = 0;
    const char *ext_name = NULL;

    /* If partition_lba is 0, auto-detect. Otherwise, use specified LBA */
    if (partition_lba == 0 && type == FS_TYPE_UNKNOWN) {
        /* Prefer a whole-disk (superfloppy) match, then scan MBR partitions. */
        if (fs_try_external_mount(vdrive_id, 0, &mount, &ext_name)) {
            mounted = 1;
        } else {
            uint32_t first_lba[4];
            uint8_t ptype[4];
            (void)ptype;
            int pc = fs_mbr_list_partitions(vdrive_id, first_lba, ptype);
            if (pc > 0) {
                for (int pi = 0; pi < 4; pi++) {
                    if (first_lba[pi] == 0) continue;
                    if (fs_try_external_mount(vdrive_id, first_lba[pi], &mount,
                                              &ext_name)) {
                        partition_lba = first_lba[pi];
                        mounted = 1;
                        break;
                    }
                }
            }
        }
    } else if (type == FS_TYPE_UNKNOWN) {
        /* User specified an LBA but no type: probe external drivers there. */
        if (fs_try_external_mount(vdrive_id, partition_lba, &mount, &ext_name))
            mounted = 1;
    } else {
        /* User specified both LBA and type: map the legacy fs_type_t onto the
         * module names and mount that driver only. */
        const char *name = NULL;
        switch (type) {
            case FS_TYPE_FAT32:   name = "fatt32";  break;
            case FS_TYPE_ISO9660: name = "iso9660"; break;
            case FS_TYPE_MDFS:    name = "mdfs";    break;
            default: return -4;
        }
        if (fs_try_external_mount_named(vdrive_id, partition_lba, name, &mount))
            mounted = 1;
    }

    if (!mounted || !mount.valid) {
        com_printf(COM1_PORT,
                   "[FS] fs_mount_drive failed: vDrive=%d lba=%u type=%d\n",
                   vdrive_id, (unsigned)partition_lba, (int)type);
        return -5;
    }
    
    /* Store in mount table */
    mount_table[slot].mount = mount;
    mount_table[slot].vdrive_id = vdrive_id;
    mount_table[slot].partition_lba = partition_lba;
    mount_table[slot].partition_index = fs_mbr_partition_index_for_lba(vdrive_id, partition_lba);
    mount_table[slot].in_use = 1;
    
    com_write_string(COM1_PORT, "[FS] Mounted ");
    if (mount.type == FS_TYPE_EXTERNAL && mount.ext_name[0]) {
        com_write_string(COM1_PORT, mount.ext_name);
    } else {
        com_write_string(COM1_PORT, fs_type_name(mount.type));
    }
    com_write_string(COM1_PORT, " ");
    {
        char label[32];
        if (fs_get_mount_label(slot, label, sizeof(label)) == 0) {
            com_write_string(COM1_PORT, "(");
            com_write_string(COM1_PORT, label);
            com_write_string(COM1_PORT, ") ");
        }
    }
    com_write_string(COM1_PORT, "at LBA ");
    {
        char lba_str[16];
        itoa(partition_lba, lba_str, 10);
        com_write_string(COM1_PORT, lba_str);
    }
    com_write_string(COM1_PORT, " in slot ");
    {
        char slot_str[16];
        itoa(slot, slot_str, 10);
        com_write_string(COM1_PORT, slot_str);
    }
    com_write_string(COM1_PORT, "\n");

    return slot;
}

int fs_mount_drive(int vdrive_id, uint32_t partition_lba, fs_type_t type) {
    int token = fs_lock();
    int rc = fs_mount_drive_locked(vdrive_id, partition_lba, type);
    fs_unlock(token);
    return rc;
}

void fs_unmount_vdrive(int vdrive_id) {
    for (int slot = 0; slot < MAX_MOUNTS; slot++) {
        if (mount_table[slot].in_use && mount_table[slot].vdrive_id == vdrive_id) {
            (void)fs_unmount_slot(slot);
        }
    }
}

/* Unmount by slot ID */
static int fs_unmount_slot_locked(int slot) {
    fs_init();
    
    if (slot < 0 || slot >= MAX_MOUNTS || !mount_table[slot].in_use) {
        return -1;
    }
    
    fs_mount_t* mount = &mount_table[slot].mount;
    
    if (mount->type == FS_TYPE_EXTERNAL && mount->ext_ops &&
        mount->ext_ops->unmount) {
        mount->ext_ops->unmount(mount);
    }
    
    mount_table[slot].in_use = 0;
    mount_table[slot].mount.valid = 0;
    hvfs_cache_drop_mount(slot);
    
    com_write_string(COM1_PORT, "[FS] Unmounted slot ");
    char slot_str[4];
    slot_str[0] = '0' + slot;
    slot_str[1] = '\0';
    com_write_string(COM1_PORT, slot_str);
    com_write_string(COM1_PORT, "\n");
    
    return 0;
}

int fs_unmount_slot(int slot) {
    int token = fs_lock();
    int rc = fs_unmount_slot_locked(slot);
    fs_unlock(token);
    return rc;
}

/* Get mount by slot ID */
fs_mount_t* fs_get_mount(int slot) {
    fs_init();
    
    if (slot < 0 || slot >= MAX_MOUNTS || !mount_table[slot].in_use) {
        return NULL;
    }
    
    return &mount_table[slot].mount;
}

/* Get mount info by slot ID */
int fs_get_mount_info(int slot, int* vdrive_id, uint32_t* partition_lba, fs_type_t* type) {
    fs_init();

    if (slot < 0 || slot >= MAX_MOUNTS || !mount_table[slot].in_use) {
        return -1;
    }

    if (vdrive_id) *vdrive_id = mount_table[slot].vdrive_id;
    if (partition_lba) *partition_lba = mount_table[slot].partition_lba;
    if (type) *type = mount_table[slot].mount.type;

    return 0;
}

int fs_get_mount_partition_index(int slot) {
    fs_init();
    if (slot < 0 || slot >= MAX_MOUNTS || !mount_table[slot].in_use) return 0;
    return mount_table[slot].partition_index;
}

int fs_get_mount_label(int slot, char *out, size_t out_size) {
    fs_init();
    if (!out || out_size == 0) return -1;
    out[0] = 0;
    if (slot < 0 || slot >= MAX_MOUNTS || !mount_table[slot].in_use) return -1;

    int vdid = mount_table[slot].vdrive_id;
    int pidx = mount_table[slot].partition_index;

    strcpy(out, "vDrive");
    char nbuf[16];
    itoa(vdid, nbuf, 10);
    strncat(out, nbuf, out_size - strlen(out) - 1);

    if (pidx > 0) {
        strncat(out, "-P", out_size - strlen(out) - 1);
        char pbuf[8];
        itoa(pidx, pbuf, 10);
        strncat(out, pbuf, out_size - strlen(out) - 1);
    }

    return 0;
}

/* List all mounts  (Deprecated)*/
void fs_list_mounts(void) {
    fs_init();

    VGA_Write("Slot  Label         Type      vDrive  LBA         Access Path (DevFS Namespace)\n");
    VGA_Write("----  ------------  --------  ------  ----------  -----------------------------\n");

    // NOTE to users:
    // Mounted filesystems are exposed via DevFS under $/mnt/<Label>/

    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mount_table[i].in_use) {
            char num[16];

            /* Slot */
            itoa(i, num, 10);
            VGA_Write(num);
            for (int p = strlen(num); p < 4; p++) VGA_Write(" ");

            /* Label */
            char label[32];
            VGA_Write("  ");
            if (fs_get_mount_label(i, label, sizeof(label)) != 0) {
                strcpy(label, "<unknown>");
            }
            VGA_Write(label);
            for (int p = strlen(label); p < 14; p++) VGA_Write(" ");

            /* Type */
            const char* fs_name = fs_type_name(mount_table[i].mount.type);
            VGA_Write(fs_name);
            for (int p = strlen(fs_name); p < 10; p++) VGA_Write(" ");

            /* vDrive */
            itoa(mount_table[i].vdrive_id, num, 10);
            VGA_Write(num);
            for (int p = strlen(num); p < 7; p++) VGA_Write(" ");

            /* LBA */
            itoa(mount_table[i].partition_lba, num, 10);
            VGA_Write(num);
            for (int p = strlen(num); p < 12; p++) VGA_Write(" ");

            /* Access Path */
            VGA_Write("$/mnt/");
            VGA_Write(label);
            VGA_Write("/\n");
        }
    }

    VGA_Write("\nTip: use 'cd $/mnt/<Label>/' (example: cd $/mnt/vDrive1-P1/)\n");
}

/* Get total mount count */
int fs_get_mount_count(void) {
    fs_init();
    
    int count = 0;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mount_table[i].in_use) count++;
    }
    return count;
}

/* --- FILE OPERATIONS --- */

/* ---------------------------------------------------------------------------
 * FS lock + yield point
 *
 * Every syscall runs with interrupts masked and is never preempted, and disk
 * reads are polled. So a single app launch (read the ELF, walk the FAT, ...)
 * used to own the CPU for its whole duration and nothing else -- the window
 * manager, input, rendering -- ran until it finished.
 *
 * Fix: let the process hand the CPU back *while the disk is the bottleneck*.
 * vdrive_read() calls fs_yield_point() right before each real device command.
 * That is only safe if no other process can be inside a filesystem driver at
 * the same time (static scratch buffers, half-updated FAT state), hence this
 * lock: it is recursive, taken around every driver entry, and waiters yield
 * instead of spinning, so the lock owner (parked in a disk wait) always gets
 * the CPU back. Boot / idle contexts (no current process, or pid 0) skip it
 * entirely and behave exactly as before.
 * ------------------------------------------------------------------------- */
static process_t *volatile g_fs_owner;
static int                 g_fs_depth;

int fs_lock(void) {
    process_t *me = process_get_current();
    if (!me || me->pid == 0) return 0;
    if (g_fs_owner == me) { g_fs_depth++; return 1; }
    for (;;) {
        process_t *expected = NULL;
        if (__atomic_compare_exchange_n(&g_fs_owner, &expected, me, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            break;
        process_yield(); /* owner is runnable (or parked in a disk wait): let it run */
    }
    g_fs_depth = 1;
    return 1;
}

void fs_unlock(int token) {
    if (!token) return;
    if (--g_fs_depth == 0)
        __atomic_store_n(&g_fs_owner, (process_t *)NULL, __ATOMIC_RELEASE);
}

void fs_yield_point(void) {
    process_t *me = process_get_current();
    if (me && me->is_user && g_fs_owner == me)
        process_yield();
}

/* The volume can be unplugged while we wait for the lock, so validity is
 * checked again once it is held. */
#define FSCALL(m, fail, expr) ({ int _fl = fs_lock(); \
    __typeof__(expr) _fr = (m)->valid ? (expr) : (fail); \
    fs_unlock(_fl); _fr; })

int fs_read_file(fs_mount_t* mount, const char* path, void* buffer, 
                 size_t buffer_size, size_t* bytes_read) {
    if (!mount || !mount->valid || !path || !buffer) {
        return -1;
    }

    uint64_t t0 = 0;
    if (g_fs_trace) t0 = get_system_ticks();

    int result = -1;
    size_t size = 0;

    if (mount->type != FS_TYPE_EXTERNAL || !mount->ext_ops ||
        !mount->ext_ops->read_file) {
        return -3;
    }
    result = FSCALL(mount, -1, mount->ext_ops->read_file(mount, path, buffer, buffer_size, &size));

    if (bytes_read) *bytes_read = size;

    if (g_fs_trace) {
        uint64_t t1 = get_system_ticks();
        uint64_t dt = t1 - t0;
        uint32_t hz = get_pit_frequency();
        uint64_t ms = ticks_to_ms(dt);
        com_printf(COM1_PORT, "[FS-TRACE] read %s bytes=%u rc=%d dticks=%u hz=%u time=%ums\n",
                   path,
                   (unsigned)size,
                   result,
                   (unsigned)dt,
                   (unsigned)hz,
                   (unsigned)ms);
    }

    return result;
}

int fs_write_file(fs_mount_t* mount, const char* path, const void* buffer, size_t size) {
    if (!mount || !mount->valid || !path || (!buffer && size != 0)) {
        return -1;
    }
    if (mount->type != FS_TYPE_EXTERNAL) return -3;
    if (!mount->ext_ops || !mount->ext_ops->write_file) return -4;
    return FSCALL(mount, -1, mount->ext_ops->write_file(mount, path, buffer, size));
}

int fs_write_file_at(fs_mount_t* mount, const char* path, const void* buffer, size_t size, size_t offset) {
    if (!mount || !mount->valid || !path || (!buffer && size != 0)) {
        return -1;
    }

    uint64_t t0 = 0;
    if (g_fs_trace) t0 = get_system_ticks();

    if (mount->type != FS_TYPE_EXTERNAL) return -3;
    if (!mount->ext_ops) return -4;

    int rc;
    if (mount->ext_ops->write_file_at) {
        rc = FSCALL(mount, -1,
                    mount->ext_ops->write_file_at(mount, path, buffer, size, offset));
    } else if (offset == 0 && mount->ext_ops->write_file) {
        rc = FSCALL(mount, -1, mount->ext_ops->write_file(mount, path, buffer, size));
    } else {
        return -10;
    }

    if (g_fs_trace) {
        uint64_t t1 = get_system_ticks();
        uint64_t dt = t1 - t0;
        uint32_t hz = get_pit_frequency();
        uint64_t ms = ticks_to_ms(dt);
        com_printf(COM1_PORT, "[FS-TRACE] write %s bytes=%u off=%u rc=%d dticks=%u hz=%u time=%ums\n",
                   path,
                   (unsigned)size,
                   (unsigned)offset,
                   rc,
                   (unsigned)dt,
                   (unsigned)hz,
                   (unsigned)ms);
    }

    return rc;
}

int fs_stat(fs_mount_t* mount, const char* path, fs_file_info_t* info) {
    if (!mount || !mount->valid || !path || !info) {
        return -1;
    }
    
    memset(info, 0, sizeof(fs_file_info_t));

    if (mount->type != FS_TYPE_EXTERNAL || !mount->ext_ops ||
        !mount->ext_ops->stat) {
        return -4;
    }
    return FSCALL(mount, -1, mount->ext_ops->stat(mount, path, info));
}

int fs_file_exists(fs_mount_t* mount, const char* path) {
    fs_file_info_t info;
    int result = fs_stat(mount, path, &info);
    return (result == 0 && !info.is_directory) ? 1 : 0;
}

/* --- DIRECTORY OPERATIONS --- */

int fs_list_directory(fs_mount_t* mount, const char* path) {
    if (!mount || !mount->valid) {
        VGA_Write("FS: Invalid mount\n");
        return -1;
    }

    // Unified listing implementation for all filesystem types.
    // Do not call filesystem-specific list_directory() printers (they emit different headers).
    // Instead, always go through fs_opendir/fs_readdir and print here.
    fs_dir_t *d = fs_opendir(mount, path ? path : "/");
    if (!d) return -2;

    fs_dirent_t e;
    while (1) {
        int rc = fs_readdir(d, &e);
        if (rc <= 0) break;
        VGA_Write(e.name);
        if (e.is_directory) VGA_Write("/");
        VGA_Write("  ");
    }
    VGA_Write("\n");

    fs_closedir(d);
    return 0;
}

int fs_directory_exists(fs_mount_t* mount, const char* path) {
    if (!mount || !mount->valid) return 0;
    
    if (mount->type != FS_TYPE_EXTERNAL || !mount->ext_ops ||
        !mount->ext_ops->directory_exists) {
        return 0;
    }
    return FSCALL(mount, 0, mount->ext_ops->directory_exists(mount, path));
}

int fs_mkdir(fs_mount_t* mount, const char* path) {
    if (!mount || !mount->valid || !path) return -1;

    if (mount->type != FS_TYPE_EXTERNAL) return -3;
    if (mount->ext_ops && mount->ext_ops->mkdir) {
        return FSCALL(mount, -1, mount->ext_ops->mkdir(mount, path));
    }
    return -4;
}

int fs_rmdir(fs_mount_t* mount, const char* path) {
    if (!mount || !mount->valid || !path) return -1;

    if (mount->type != FS_TYPE_EXTERNAL) return -3;
    if (mount->ext_ops && mount->ext_ops->rmdir) {
        return FSCALL(mount, -1, mount->ext_ops->rmdir(mount, path));
    }
    return -4;
}

int fs_unlink(fs_mount_t* mount, const char* path) {
    if (!mount || !mount->valid || !path) return -1;

    if (mount->type != FS_TYPE_EXTERNAL) return -3;
    if (mount->ext_ops && mount->ext_ops->unlink) {
        return FSCALL(mount, -1, mount->ext_ops->unlink(mount, path));
    }
    return -4;
}

int fs_rename(fs_mount_t* mount, const char* old_path, const char* new_path) {
    if (!mount || !mount->valid || !old_path || !new_path) return -1;

    if (mount->type != FS_TYPE_EXTERNAL) return -3;
    if (mount->ext_ops && mount->ext_ops->rename) {
        return FSCALL(mount, -1, mount->ext_ops->rename(mount, old_path, new_path));
    }
    return -4;
}

/* --- UTILITY FUNCTIONS --- */

const char* fs_type_name(fs_type_t type) {
    switch (type) {
        case FS_TYPE_FAT32:   return "FAT32";
        case FS_TYPE_ISO9660: return "ISO9660";
        case FS_TYPE_EXTERNAL:return "External";
        case FS_TYPE_MDFS:    return "MDFS";
        case FS_TYPE_UNKNOWN: return "Unknown";
        default:              return "Invalid";
    }
}

void fs_rescan_all(void) {
    fs_init();
    int count = vdrive_get_count();
    (void)count;

    com_write_string(COM1_PORT, "[FS] Rescanning drives for new filesystems...\n");
    for (int vdrive_id = 0; vdrive_id < VDRIVE_MAX_DRIVES; vdrive_id++) {
        if (!vdrive_is_ready(vdrive_id)) continue;

        // Try mount whole disk (auto-detect may choose a partition internally).
        int existing = find_existing_mount(vdrive_id, 0);
        if (existing >= 0) continue;

        int slot = fs_mount_drive(vdrive_id, 0, FS_TYPE_UNKNOWN);
        if (slot >= 0) {
            fs_mount_t *m = fs_get_mount(slot);
            if (m && m->valid && m->type == FS_TYPE_EXTERNAL) {
                com_write_string(COM1_PORT, "[FS] Rescan mounted external FS: ");
                com_write_string(COM1_PORT, m->ext_name);
                com_write_string(COM1_PORT, "\n");
            }
        }
    }
}



/* --- DIRECTORY ITERATION FUNCTIONS --- */

fs_dir_t* fs_opendir(fs_mount_t* mount, const char* path) {
    if (!mount || !mount->valid) return NULL;
    if (mount->type != FS_TYPE_EXTERNAL || !mount->ext_ops ||
        !mount->ext_ops->opendir) {
        return NULL;
    }

    /* The driver allocates and owns its fs_dir_t. */
    return FSCALL(mount, NULL, mount->ext_ops->opendir(mount, path));
}



int fs_readdir(fs_dir_t* dir, fs_dirent_t* entry) {
    if (!dir || !entry || !dir->mount) return -1;
    if (dir->mount->type != FS_TYPE_EXTERNAL || !dir->mount->ext_ops ||
        !dir->mount->ext_ops->readdir) {
        return -1;
    }
    return FSCALL(dir->mount, -1, dir->mount->ext_ops->readdir(dir, entry));
}

void fs_closedir(fs_dir_t* dir) {
    if (!dir) return;
    if (dir->mount && dir->mount->type == FS_TYPE_EXTERNAL &&
        dir->mount->ext_ops && dir->mount->ext_ops->closedir) {
        dir->mount->ext_ops->closedir(dir);
        return;
    }
    kfree(dir);
}
/* --- PERMISSIONS --------------------------------------------------------
 * Policy lives here; the driver only stores mode/uid/gid. Filesystems without
 * ownership (FAT, ISO, ...) are unrestricted. Checked at the syscall boundary,
 * so the kernel's own file loads are not affected. */
static int fs_has_perms(fs_mount_t *m) {
    /* By name: modules built against the old ops struct lack these fields. */
    return m && m->valid && m->type == FS_TYPE_EXTERNAL && m->ext_ops &&
           strcmp(m->ext_name, "mdfs") == 0 && m->ext_ops->get_perm && m->ext_ops->set_perm;
}

/* 0 ok, 1 filesystem has no permissions, <0 error. */
int fs_perm_get(fs_mount_t *m, const char *path, uint32_t *mode, uint32_t *uid, uint32_t *gid) {
    if (!fs_has_perms(m)) return 1;
    int rc = FSCALL(m, -1, m->ext_ops->get_perm(m, path, mode, uid, gid));
    return rc == 0 ? 0 : (rc == -2 ? -ENOENT : -EACCES);
}

int fs_perm_set(fs_mount_t *m, const char *path, uint32_t mode, uint32_t uid, uint32_t gid) {
    if (!fs_has_perms(m)) return -ENOSYS;
    return FSCALL(m, -1, m->ext_ops->set_perm(m, path, mode, uid, gid)) == 0 ? 0 : -EIO;
}

static int fs_perm_one(fs_mount_t *m, const char *path, int want) {
    uint32_t mode = 0, uid = 0, gid = 0;
    process_t *p = process_get_current();
    int rc = fs_perm_get(m, path, &mode, &uid, &gid);
    /* Missing files are allowed through so the operation reports ENOENT. */
    if (rc == 1 || rc == -ENOENT) return 0;
    if (rc != 0 || !p) return rc;
    uint32_t bits = p->euid == uid ? mode >> 6 : (p->egid == gid ? mode >> 3 : mode);
    return (bits & (uint32_t)want) == (uint32_t)want ? 0 : -EACCES;
}

int fs_perm_check(fs_mount_t *m, const char *path, int want) {
    if (!process_get_current() || capable(CAP_FS_OVERRIDE) || !fs_has_perms(m)) return 0;
    char dir[256];
    size_t n = strlen(path);
    if (n >= sizeof(dir)) return -EACCES;
    if (n == 0 || strcmp(path, "/") == 0) return fs_perm_one(m, "/", want);

    /* Every directory on the way needs search permission. */
    int rc = fs_perm_one(m, "/", 1);
    for (size_t i = 1; rc == 0 && i < n; i++) {
        if (path[i] != '/') continue;
        memcpy(dir, path, i);
        dir[i] = 0;
        rc = fs_perm_one(m, dir, 1);
    }
    if (rc == 0 && want) rc = fs_perm_one(m, path, want);
    return rc;
}

int fs_perm_check_entry(fs_mount_t *m, const char *path, int removing) {
    if (!process_get_current() || capable(CAP_FS_OVERRIDE) || !fs_has_perms(m)) return 0;
    char parent[256];
    size_t n = strlen(path);
    if (n >= sizeof(parent)) return -EACCES;
    memcpy(parent, path, n + 1);
    while (n && parent[n - 1] != '/') n--;
    if (n > 1) n--;
    parent[n] = 0;
    if (!n) strcpy(parent, "/");

    int rc = fs_perm_check(m, parent, 3);
    if (rc != 0 || !removing) return rc;

    /* Sticky directory (e.g. 1777): only the file or directory owner may remove. */
    uint32_t dm = 0, du = 0, dg = 0, fm = 0, fu = 0, fg = 0;
    uint32_t me = process_get_current()->euid;
    if (fs_perm_get(m, parent, &dm, &du, &dg) == 0 && (dm & 01000) && me != du &&
        fs_perm_get(m, path, &fm, &fu, &fg) == 0 && me != fu)
        return -EACCES;
    return 0;
}

/* Stamp a freshly created file or directory with its creator. */
void fs_perm_new(fs_mount_t *m, const char *path) {
    process_t *p = process_get_current();
    if (p && fs_has_perms(m)) (void)fs_perm_set(m, path, 0755, p->euid, p->egid);
}
