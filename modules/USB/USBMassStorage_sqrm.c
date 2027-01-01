#include "moduos/kernel/sqrm.h"
#include "usbmaster/usbmaster_api.h"
#include "usbmaster/usb_types.h"

static const char *usbms_deps[] = { "usbmaster" };
SQRM_DEFINE_MODULE_V2(SQRM_TYPE_DRIVE, "USBMassStorage", 1, 0, 1,
                      usbms_deps);

#define USBMS_MAX_DRIVES 8
#define USBMS_CBW_SIZE 31u
#define USBMS_CSW_SIZE 13u
#define USBMS_MAX_TRANSFER 65536u
#define USBMS_BULK_CLASS 0x08u
#define USBMS_SCSI_TRANSPARENT 0x06u
#define USBMS_BULK_ONLY 0x50u

typedef struct {
    uint8_t active;
    uint8_t address;
    uint8_t interface_number;
    uint8_t endpoint_in;
    uint8_t endpoint_out;
    uint16_t max_packet_in;
    uint16_t max_packet_out;
    uint32_t sector_size;
    uint64_t sector_count;
    uint32_t tag;
    blockdev_handle_t handle;
    volatile int lock;
    char model[64];
} usbms_drive_t;

static const sqrm_kernel_api_t *g_api;
static const usbmaster_api_t *g_usbmaster;
static usbms_drive_t g_drives[USBMS_MAX_DRIVES];
static int g_in_hotplug; /* running on the hotplug thread: may sleep */

static void usbms_log(const char *text) {
    if (g_api && g_api->com_write_string) {
        g_api->com_write_string(0x3F8, text);
    }
}

static void usbms_log_rc(const char *text, int rc) {
    static const char digits[] = "0123456789ABCDEF";
    char value[16] = " rc=0x00000000\n";
    uint32_t bits = (uint32_t)rc;
    for (unsigned i = 0; i < 8; i++) {
        value[6 + i] = digits[(bits >> ((7u - i) * 4u)) & 0xFu];
    }
    usbms_log(text);
    usbms_log(value);
}

static void usbms_log_hex32(const char *text, uint32_t value) {
    static const char digits[] = "0123456789ABCDEF";
    char output[11] = "0x00000000";
    for (unsigned i = 0; i < 8; i++) {
        output[i + 2] = digits[(value >> ((7u - i) * 4u)) & 0xFu];
    }
    output[10] = '\0';
    usbms_log(text);
    usbms_log(output);
    usbms_log("\n");
}

static uint32_t usbms_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t usbms_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t usbms_be64(const uint8_t *p) {
    return ((uint64_t)usbms_be32(p) << 32) | usbms_be32(p + 4);
}

static void usbms_put_be32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static void usbms_put_be16(uint8_t *p, uint16_t value) {
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

static void usbms_put_be64(uint8_t *p, uint64_t value) {
    usbms_put_be32(p, (uint32_t)(value >> 32));
    usbms_put_be32(p + 4, (uint32_t)value);
}

static void usbms_put_le32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static int usbms_request_sense(usbms_drive_t *drive);

static int usbms_bulk(usbms_drive_t *drive, uint8_t endpoint,
                      uint16_t max_packet, void *buffer, size_t length,
                      size_t *transferred) {
    size_t actual = 0;
    int rc = g_usbmaster->bulk_transfer(
        drive->address, endpoint, max_packet, buffer, length, &actual);
    if (transferred) *transferred = actual;
    return rc;
}

static void usbms_reset_recovery(usbms_drive_t *drive) {
    usb_setup_packet_t setup = {
        .RequestType = 0x21,
        .Request = 0xFF,
        .Index = drive->interface_number,
        .Length = 0
    };
    int rc = g_usbmaster->control_transfer(drive->address, setup, NULL, 0);
    if (rc != esuccess) {
        usbms_log_rc("[USBMassStorage] BOT reset failed", rc);
        return;
    }

    rc = g_usbmaster->clear_halt(drive->address, drive->endpoint_in);
    if (rc != esuccess) {
        usbms_log_rc("[USBMassStorage] Clear IN halt failed", rc);
    }
    rc = g_usbmaster->clear_halt(drive->address, drive->endpoint_out);
    if (rc != esuccess) {
        usbms_log_rc("[USBMassStorage] Clear OUT halt failed", rc);
    }
}

static int usbms_command(usbms_drive_t *drive, const uint8_t *cdb,
                         uint8_t cdb_length, void *data, uint32_t data_length,
                         int data_in) {
    uint8_t cbw[USBMS_CBW_SIZE] = {0};
    uint8_t csw[USBMS_CSW_SIZE] = {0};
    uint32_t tag = ++drive->tag;
    if (!tag) tag = ++drive->tag;

    usbms_put_le32(cbw, 0x43425355u);
    usbms_put_le32(cbw + 4, tag);
    usbms_put_le32(cbw + 8, data_length);
    cbw[12] = data_in ? 0x80u : 0;
    cbw[13] = 0;
    cbw[14] = cdb_length;
    for (uint8_t i = 0; i < cdb_length; i++) cbw[15 + i] = cdb[i];

    size_t transferred = 0;
    int rc = usbms_bulk(drive, drive->endpoint_out, drive->max_packet_out,
                        cbw, sizeof(cbw), &transferred);
    if (rc != esuccess) {
        usbms_log_rc("[USBMassStorage] CBW transfer failed", rc);
        usbms_reset_recovery(drive);
        return rc;
    }
    if (transferred != sizeof(cbw)) {
        usbms_log_rc("[USBMassStorage] short CBW transfer",
                     -eshortpacket);
        usbms_reset_recovery(drive);
        return -eshortpacket;
    }
    size_t data_transferred = 0;
    if (data_length) {
        uint8_t endpoint = data_in ? drive->endpoint_in : drive->endpoint_out;
        uint16_t max_packet = data_in ? drive->max_packet_in :
                                        drive->max_packet_out;
        rc = usbms_bulk(drive, endpoint, max_packet, data, data_length,
                        &data_transferred);
        if (rc == -estall) {
            /* The device ends a data stage early by stalling (BOT 6.7).
             * Clear it, then read the status that says why. */
            rc = g_usbmaster->clear_halt(drive->address, endpoint);
        }
        if (rc != esuccess) {
            usbms_log_rc("[USBMassStorage] SCSI data transfer failed", rc);
            usbms_reset_recovery(drive);
            return rc;
        }
    }
    rc = usbms_bulk(drive, drive->endpoint_in, drive->max_packet_in,
                    csw, sizeof(csw), &transferred);
    if (rc == -estall &&
        g_usbmaster->clear_halt(drive->address,
                                drive->endpoint_in) == esuccess) {
        /* One retry, as BOT 6.7.2 requires. */
        rc = usbms_bulk(drive, drive->endpoint_in, drive->max_packet_in,
                        csw, sizeof(csw), &transferred);
    }
    if (rc != esuccess) {
        usbms_log_rc("[USBMassStorage] CSW transfer failed", rc);
        usbms_reset_recovery(drive);
        return rc;
    }
    if (transferred != sizeof(csw)) {
        usbms_log_rc("[USBMassStorage] short CSW transfer",
                     -eshortpacket);
        usbms_reset_recovery(drive);
        return -eshortpacket;
    }
    uint32_t residue = usbms_le32(csw + 8);
    if (usbms_le32(csw) != 0x53425355u || usbms_le32(csw + 4) != tag ||
        residue > data_length || csw[12] > 2) {
        usbms_log_hex32("[USBMassStorage] CSW signature=",
                        usbms_le32(csw));
        usbms_log_hex32("[USBMassStorage] CSW tag=", usbms_le32(csw + 4));
        usbms_log_hex32("[USBMassStorage] expected tag=", tag);
        usbms_log_hex32("[USBMassStorage] CSW residue=", residue);
        usbms_log_rc("[USBMassStorage] CSW status=", csw[12]);
        usbms_reset_recovery(drive);
        return -exfererr;
    }
    if (csw[12] == 1) {
        usbms_log_hex32("[USBMassStorage] SCSI command failed, opcode=",
                        cdb_length ? cdb[0] : 0);
        if (cdb_length && cdb[0] != 0x03u) {
            (void)usbms_request_sense(drive);
        }
        return -egeneral;
    }
    if (csw[12] == 2) {
        usbms_log("[USBMassStorage] BOT phase error.\n");
        usbms_reset_recovery(drive);
        return -exfererr;
    }
    if (data_transferred != data_length || residue != 0) {
        usbms_log_rc("[USBMassStorage] incomplete SCSI data stage",
                     -eshortpacket);
        return -eshortpacket; /* the protocol itself is still in step */
    }
    return esuccess;
}

static int usbms_request_sense(usbms_drive_t *drive) {
    uint8_t cdb[6] = {0x03u, 0, 0, 0, 18, 0};
    uint8_t sense[18] = {0};
    int rc = usbms_command(drive, cdb, sizeof(cdb), sense, sizeof(sense), 1);
    if (rc != esuccess) {
        usbms_log_rc("[USBMassStorage] REQUEST SENSE failed", rc);
        return rc;
    }
    uint8_t response = sense[0] & 0x7Fu;
    uint8_t key = (response == 0x72 || response == 0x73) ?
                  sense[1] & 0x0Fu : sense[2] & 0x0Fu;
    uint8_t asc = (response == 0x72 || response == 0x73) ?
                  sense[2] : sense[12];
    uint8_t ascq = (response == 0x72 || response == 0x73) ?
                   sense[3] : sense[13];
    usbms_log_hex32("[USBMassStorage] Sense key=", key);
    usbms_log_hex32("[USBMassStorage] ASC=", asc);
    usbms_log_hex32("[USBMassStorage] ASCQ=", ascq);
    return esuccess;
}

static int usbms_get_info(void *ctx, blockdev_info_t *out) {
    usbms_drive_t *drive = (usbms_drive_t *)ctx;
    if (!drive || !drive->active || !out) return -egeneral;
    out->sector_size = drive->sector_size;
    out->sector_count = drive->sector_count;
    out->flags = BLOCKDEV_F_REMOVABLE;
    for (size_t i = 0; i < sizeof(out->model); i++) {
        out->model[i] = drive->model[i];
        if (!drive->model[i]) break;
    }
    out->model[sizeof(out->model) - 1] = '\0';
    return esuccess;
}

static int usbms_transfer_blocks(usbms_drive_t *drive, uint64_t lba,
                                 uint32_t count, void *buffer, size_t buf_size,
                                 int write) {
    if (!drive || !drive->active || (!buffer && count)) return -egeneral;
    if (lba > drive->sector_count || count > drive->sector_count - lba) {
        return -enotfound;
    }
    if ((uint64_t)count * drive->sector_size > buf_size) return -edatabuf;
    if (!count) return esuccess;
    if (__sync_lock_test_and_set(&drive->lock, 1)) return -ebusy;

    uint8_t *bytes = (uint8_t *)buffer;
    uint32_t done = 0;
    int rc = esuccess;
    while (done < count) {
        uint32_t max_blocks = USBMS_MAX_TRANSFER / drive->sector_size;
        if (!max_blocks) {
            rc = -eunsupported;
            break;
        }
        uint32_t blocks = count - done;
        if (blocks > max_blocks) blocks = max_blocks;
        if (blocks > UINT16_MAX) blocks = UINT16_MAX;
        uint32_t length = blocks * drive->sector_size;
        uint8_t cdb[16] = {0};
        uint64_t current_lba = lba + done;
        uint8_t cdb_length;
        if (current_lba <= UINT32_MAX &&
            blocks <= (uint64_t)UINT32_MAX - current_lba + 1u) {
            cdb[0] = write ? 0x2Au : 0x28u;
            usbms_put_be32(cdb + 2, (uint32_t)current_lba);
            usbms_put_be16(cdb + 7, (uint16_t)blocks);
            cdb_length = 10;
        } else {
            cdb[0] = write ? 0x8Au : 0x88u;
            usbms_put_be64(cdb + 2, current_lba);
            usbms_put_be32(cdb + 10, blocks);
            cdb_length = 16;
        }
        rc = usbms_command(drive, cdb, cdb_length, bytes, length, !write);
        if (rc != esuccess) break;
        bytes += length;
        done += blocks;
    }
    __sync_lock_release(&drive->lock);
    return rc;
}

static int usbms_read(void *ctx, uint64_t lba, uint32_t count,
                      void *buffer, size_t buffer_size) {
    return usbms_transfer_blocks((usbms_drive_t *)ctx, lba, count, buffer,
                                 buffer_size, 0);
}

static int usbms_write(void *ctx, uint64_t lba, uint32_t count,
                       const void *buffer, size_t buffer_size) {
    return usbms_transfer_blocks((usbms_drive_t *)ctx, lba, count,
                                 (void *)buffer, buffer_size, 1);
}

static const blockdev_ops_t g_usbms_block_ops = {
    .get_info = usbms_get_info,
    .read = usbms_read,
    .write = usbms_write,
};

static int usbms_probe_capacity(usbms_drive_t *drive) {
    uint8_t cdb[16] = {0};
    uint8_t data[32] = {0};
    cdb[0] = 0x25u;
    int rc = usbms_command(drive, cdb, 10, data, 8, 1);
    if (rc != esuccess) return rc;
    uint32_t last_lba = usbms_be32(data);
    drive->sector_size = usbms_be32(data + 4);
    if (!drive->sector_size) return -egeneral;
    if (last_lba == UINT32_MAX) {
        cdb[0] = 0x9Eu;
        cdb[1] = 0x10u;
        usbms_put_be32(cdb + 10, sizeof(data));
        rc = usbms_command(drive, cdb, 16, data, sizeof(data), 1);
        if (rc != esuccess) return rc;
        drive->sector_count = usbms_be64(data) + 1u;
        drive->sector_size = usbms_be32(data + 8);
    } else {
        drive->sector_count = (uint64_t)last_lba + 1u;
    }
    return drive->sector_count && drive->sector_size ? esuccess : -egeneral;
}

/* Sticks commonly fail their first commands after a reset (UNIT ATTENTION or
 * still spinning up). Poll TEST UNIT READY for a while before giving up. */
static void usbms_wait_ready(usbms_drive_t *drive) {
    uint8_t cdb[6] = {0};
    for (unsigned attempt = 0; attempt < 30; attempt++) {
        if (usbms_command(drive, cdb, sizeof(cdb), NULL, 0, 0) == esuccess) {
            return;
        }
        if (g_in_hotplug) {
            g_api->kthread_sleep_ms(100);
            continue;
        }
        uint64_t start = g_api->ticks_to_ms(g_api->get_system_ticks());
        for (uint32_t spins = 0; spins < 100000000u; spins++) {
            if (g_api->ticks_to_ms(g_api->get_system_ticks()) - start >= 100) {
                break;
            }
        }
    }
    usbms_log("[USBMassStorage] Unit did not become ready.\n");
}

static int usbms_probe(usbms_drive_t *drive) {
    uint8_t inquiry_cdb[6] = {0x12u, 0, 0, 0, 36, 0};
    uint8_t inquiry[36] = {0};
    int rc = usbms_command(drive, inquiry_cdb, sizeof(inquiry_cdb),
                           inquiry, sizeof(inquiry), 1);
    if (rc != esuccess) return rc;
    size_t out = 0;
    for (size_t i = 8; i < 36 && out + 1 < sizeof(drive->model); i++) {
        uint8_t ch = inquiry[i];
        if (ch < 0x20 || ch > 0x7E) ch = ' ';
        drive->model[out++] = (char)ch;
    }
    while (out && drive->model[out - 1] == ' ') out--;
    drive->model[out] = '\0';
    if (!out) {
        const char fallback[] = "USB Mass Storage";
        for (size_t i = 0; i < sizeof(fallback); i++) {
            drive->model[i] = fallback[i];
        }
    }
    usbms_wait_ready(drive);
    return usbms_probe_capacity(drive);
}

static usbms_drive_t *usbms_drive_alloc(void) {
    for (size_t i = 0; i < USBMS_MAX_DRIVES; i++) {
        if (!g_drives[i].active && !g_drives[i].lock) return &g_drives[i];
    }
    return NULL;
}

static int usbms_find_interface(const usbmaster_device_info_t *device,
                                usbms_drive_t *drive) {
    uint8_t interface_number = 0;
    int candidate = 0;
    size_t endpoint_count = g_usbmaster->endpoint_count();
    for (size_t i = 0; i < endpoint_count; i++) {
        const usbmaster_endpoint_info_t *ep = g_usbmaster->endpoint_get(i);
        if (!ep || ep->device_address != device->address ||
            ep->alternate_setting != 0 ||
            ep->interface_class != USBMS_BULK_CLASS ||
            ep->interface_subclass != USBMS_SCSI_TRANSPARENT ||
            ep->interface_protocol != USBMS_BULK_ONLY) {
            continue;
        }
        if (!candidate || ep->interface_number != interface_number) {
            if (candidate) break;
            interface_number = ep->interface_number;
            candidate = 1;
        }
        if ((ep->attributes & 3u) != 2u || !ep->max_packet) continue;
        if (ep->endpoint_address & 0x80u) {
            drive->endpoint_in = ep->endpoint_address;
            drive->max_packet_in = ep->max_packet;
        } else {
            drive->endpoint_out = ep->endpoint_address;
            drive->max_packet_out = ep->max_packet;
        }
    }
    if (!candidate || !drive->endpoint_in || !drive->endpoint_out) {
        return -enotfound;
    }
    drive->interface_number = interface_number;
    return esuccess;
}

static void usbms_add_device(const usbmaster_device_info_t *device) {
    usbms_drive_t *drive = usbms_drive_alloc();
    if (!drive) return;
    *drive = (usbms_drive_t){0};
    drive->address = device->address;
    if (usbms_find_interface(device, drive) != esuccess) return;
    drive->active = 1;
    int rc = usbms_probe(drive);
    /* A stick that was just plugged in may reject its first commands. */
    for (int retry = 0; rc != esuccess && g_in_hotplug && retry < 3; retry++) {
        g_api->kthread_sleep_ms(500);
        rc = usbms_probe(drive);
    }
    if (rc != esuccess) {
        usbms_log_rc("[USBMassStorage] SCSI probe failed", rc);
        drive->active = 0;
        return;
    }
    rc = g_api->block_register(&g_usbms_block_ops, drive, &drive->handle);
    if (rc != 0) {
        usbms_log_rc("[USBMassStorage] block registration failed", rc);
        drive->active = 0;
        return;
    }
    usbms_log("[USBMassStorage] Block device registered.\n");
}

/* Adds the drive at `address`, or every drive if `address` is 0. */
static void usbms_scan(uint8_t address) {
    size_t count = g_usbmaster->device_count();
    for (size_t i = 0; i < count; i++) {
        const usbmaster_device_info_t *device = g_usbmaster->device_get(i);
        if (!device || device->state != USBMASTER_DEV_CONFIGURED) continue;
        if (address && device->address != address) continue;
        usbms_add_device(device);
    }
}

static void usbms_attached(uint8_t address) {
    g_in_hotplug = 1;
    usbms_scan(address);
    g_in_hotplug = 0;
}

static void usbms_detached(uint8_t address) {
    for (size_t i = 0; i < USBMS_MAX_DRIVES; i++) {
        usbms_drive_t *drive = &g_drives[i];
        if (!drive->active || drive->address != address) continue;
        drive->active = 0;
        if (g_api->block_unregister(drive->handle) == 0) {
            usbms_log("[USBMassStorage] Drive removed.\n");
        }
    }
}

static const usbmaster_listener_t g_usbms_listener = {
    .attached = usbms_attached,
    .detached = usbms_detached
};

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || api->abi_version != SQRM_ABI_VERSION ||
        !api->sqrm_service_get || !api->block_register) {
        return -egeneral;
    }
    g_api = api;
    size_t api_size = 0;
    g_usbmaster = (const usbmaster_api_t *)api->sqrm_service_get(
        "usbmaster", &api_size);
    if (!g_usbmaster || api_size != sizeof(*g_usbmaster) ||
        !g_usbmaster->device_count || !g_usbmaster->device_get ||
        !g_usbmaster->endpoint_count || !g_usbmaster->endpoint_get ||
        !g_usbmaster->control_transfer || !g_usbmaster->bulk_transfer ||
        !g_usbmaster->clear_halt) {
        return -enotfound;
    }

    usbms_scan(0);

    size_t hotplug_size = 0;
    const usbmaster_hotplug_api_t *hotplug =
        (const usbmaster_hotplug_api_t *)api->sqrm_service_get(
            "usbmaster_hotplug", &hotplug_size);
    if (hotplug && hotplug_size == sizeof(*hotplug) &&
        api->sdk_version >= SQRM_SDK_VERSION_MAKE(2, 1) &&
        api->block_unregister && api->kthread_sleep_ms) {
        (void)hotplug->add_listener(&g_usbms_listener);
    }
    return esuccess;
}
