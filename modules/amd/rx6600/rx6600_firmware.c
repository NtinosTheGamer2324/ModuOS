// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c, after rx6600_mmio.c.
 *
 * Reads the chip's firmware package (a TPK archive in the firmware folder)
 * once at boot. The rest of the driver asks rx6600_fw_get for the files in it.
 */

#define RX6600_FW_PACK_MAX          (4u << 20)

#define RX6600_TPK_MAGIC            0x214B5054u     // "TPK!"
#define RX6600_TPK_HEADER_SIZE      8u
#define RX6600_TPK_NAME_SIZE        256u
#define RX6600_TPK_ENTRY_SIZE       264u            // name, u32 offset, u32 size

// Which package belongs to which chip.
static const struct {
    uint16_t device;
    const char *package;
} rx6600_fw_chips[] = {
    {RX6600_DEVICE_ID, "rdna2_n23.tpk"},            // Navi 23
};

static uint8_t *rx6600_fw_pack;     // NULL: not loaded
static uint32_t rx6600_fw_count;

static void rx6600_fw_log(const char *what, const char *name) {
    rx6600_log_string("[RX6600] firmware: ");
    rx6600_log_string(what);
    rx6600_log_string(name);
    rx6600_log_string("\n");
}

static const uint8_t *rx6600_fw_entry(const uint8_t *pack, uint32_t i) {
    return pack + RX6600_TPK_HEADER_SIZE + (size_t)i * RX6600_TPK_ENTRY_SIZE;
}

// Every entry is checked once here, so rx6600_fw_get can trust the table.
// Returns the number of entries, or 0 if the package is damaged.
static uint32_t rx6600_fw_check(const uint8_t *pack, size_t len) {
    if (len < RX6600_TPK_HEADER_SIZE ||
        rx6600_le32(pack) != RX6600_TPK_MAGIC) {
        return 0;
    }
    uint32_t count = rx6600_le32(pack + 4);
    if (count > (len - RX6600_TPK_HEADER_SIZE) / RX6600_TPK_ENTRY_SIZE) {
        return 0;
    }
    size_t data_start = RX6600_TPK_HEADER_SIZE +
                        (size_t)count * RX6600_TPK_ENTRY_SIZE;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = rx6600_fw_entry(pack, i);
        uint32_t offset = rx6600_le32(e + RX6600_TPK_NAME_SIZE);
        uint32_t size = rx6600_le32(e + RX6600_TPK_NAME_SIZE + 4);
        if (e[RX6600_TPK_NAME_SIZE - 1] != 0 || offset < data_start ||
            offset > len || size > len - offset) {
            return 0;
        }
    }
    return count;
}

static void rx6600_fw_free(void) {
    if (rx6600_fw_pack) {
        rx6600_api->kfree(rx6600_fw_pack);
        rx6600_fw_pack = NULL;
    }
    rx6600_fw_count = 0;
}

// Call once, before anything asks for a file.
static void rx6600_fw_load(uint16_t device) {
    const char *package = NULL;
    for (uint32_t i = 0;
         i < sizeof(rx6600_fw_chips) / sizeof(rx6600_fw_chips[0]); i++) {
        if (rx6600_fw_chips[i].device == device) {
            package = rx6600_fw_chips[i].package;
        }
    }
    if (!package || !rx6600_api->fs_read_firmware_file) {
        rx6600_fw_log("no package for this chip", "");
        return;
    }

    uint8_t *big = rx6600_api->kmalloc(RX6600_FW_PACK_MAX);
    if (!big) {
        rx6600_fw_log("out of memory", "");
        return;
    }
    size_t len = 0;
    if (rx6600_api->fs_read_firmware_file(package, big, RX6600_FW_PACK_MAX,
                                          &len) != 0 ||
        len > RX6600_FW_PACK_MAX) {
        rx6600_fw_log("cannot read ", package);
        rx6600_api->kfree(big);
        return;
    }
    uint32_t count = rx6600_fw_check(big, len);
    if (!count) {
        rx6600_fw_log("damaged package ", package);
        rx6600_api->kfree(big);
        return;
    }

    // Keep a copy of the real size. Without room for it, keep the big one.
    uint8_t *pack = rx6600_api->kmalloc(len);
    if (pack) {
        for (size_t i = 0; i < len; i++) {
            pack[i] = big[i];
        }
        rx6600_api->kfree(big);
    } else {
        pack = big;
    }
    rx6600_fw_pack = pack;
    rx6600_fw_count = count;
    rx6600_fw_log("loaded ", package);
}

// Looks up a file of the package by name. Returns 0 and sets data and len, or
// -1. The data stays owned here: do not write to it or free it. It may start
// at any byte alignment.
static int rx6600_fw_get(const char *name, const uint8_t **data,
                         size_t *len) {
    *data = NULL;
    *len = 0;
    for (uint32_t i = 0; i < rx6600_fw_count; i++) {
        const uint8_t *e = rx6600_fw_entry(rx6600_fw_pack, i);
        uint32_t c = 0;
        while (c < RX6600_TPK_NAME_SIZE - 1 && name[c] &&
               e[c] == (uint8_t)name[c]) {
            c++;
        }
        if (!name[c] && !e[c]) {
            *data = rx6600_fw_pack + rx6600_le32(e + RX6600_TPK_NAME_SIZE);
            *len = rx6600_le32(e + RX6600_TPK_NAME_SIZE + 4);
            return 0;
        }
    }
    rx6600_fw_log("not in package: ", name);
    return -1;
}
