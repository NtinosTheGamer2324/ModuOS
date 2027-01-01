// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c. */
// Every offset comes from the card, so each one is bounds checked before use.
static int rx6600_parse_discovery(const uint8_t *bin, uint32_t len,
                                  struct rx6600_bases *out) {
    if (len < 60 || rx6600_le32(bin) != RX6600_BINARY_SIGNATURE) {
        return rx6600_fail_probe("bad discovery signature");
    }

    uint32_t bin_size = rx6600_le16(bin + 10);
    if (bin_size < 60 || bin_size > len ||
        rx6600_byte_sum(bin + 10, bin_size - 10) != rx6600_le16(bin + 8)) {
        return rx6600_fail_probe("bad discovery binary size or checksum");
    }

    uint32_t table = rx6600_le16(bin + 12);
    if (table + 80 > bin_size ||
        rx6600_le32(bin + table) != RX6600_TABLE_SIGNATURE) {
        return rx6600_fail_probe("bad IP table");
    }

    uint32_t version = rx6600_le16(bin + table + 4);
    uint32_t table_size = rx6600_le16(bin + table + 6);
    uint32_t num_dies = rx6600_le16(bin + table + 12);
    if (table_size < 80 || table + table_size > bin_size ||
        rx6600_byte_sum(bin + table, table_size) != rx6600_le16(bin + 14)) {
        return rx6600_fail_probe("bad IP table size or checksum");
    }
    if (num_dies == 0 || num_dies > 16 ||
        (version == 4 && (bin[table + 78] & 1))) {
        return rx6600_fail_probe("unsupported IP table layout");
    }
    rx6600_log_value("ip table version: ", version);

    for (uint32_t die = 0; die < num_dies; die++) {
        uint32_t off = rx6600_le16(bin + table + 14 + die * 4 + 2);
        if (off + 4 > bin_size) {
            return rx6600_fail_probe("die header out of range");
        }
        uint32_t num_ips = rx6600_le16(bin + off + 2);
        off += 4;

        for (uint32_t i = 0; i < num_ips; i++) {
            if (off + 8 > bin_size || off + 8 + bin[off + 3] * 4u > bin_size) {
                return rx6600_fail_probe("IP entry out of range");
            }
            const uint8_t *ip = bin + off;

            uint32_t hw_id = rx6600_le16(ip);
            uint32_t ver = ((uint32_t)ip[4] << 16) |
                           ((uint32_t)ip[5] << 8) | ip[6];
            if (ip[2] == 0) {
                if (hw_id == RX6600_HWID_GC &&
                    (ver >> 8) == RX6600_VER_GC_FAMILY && ip[3] > 0) {
                    out->gc_version = ver;
                    out->gc = rx6600_le32(ip + 8);
                    if (ip[3] > 1) {
                        out->gc1 = rx6600_le32(ip + 12);
                    }
                } else if (hw_id == RX6600_HWID_NBIF && ip[3] > 2 &&
                           (ver == 0x020101u || (ver >> 8) == 0x0203u ||
                            (ver >> 8) == 0x0303u)) {
                    out->nbio2 = rx6600_le32(ip + 16);
                    out->nbio2_version = ver;
                } else if (hw_id == RX6600_HWID_OSSSYS && ip[3] > 0) {
                    out->osssys = rx6600_le32(ip + 8);
                    out->osssys_version = ver;
                } else if (hw_id == RX6600_HWID_MMHUB &&
                           ip[3] > 0 &&
                           (ver >> 16) == 2u) {
                    out->mmhub = rx6600_le32(ip + 8);
                    out->mmhub_version = ver;
                } else if (hw_id == RX6600_HWID_MP1 &&
                           (ver >> 8) == 0x0B00u && ip[3] > 0) {
                    out->mp1 = rx6600_le32(ip + 8);
                    out->mp1_version = ver;
                } else if (hw_id == RX6600_HWID_SMUIO &&
                           (ver >> 16) == 11u && ip[3] > 0) {
                    out->smuio = rx6600_le32(ip + 8);
                } else if (hw_id == RX6600_HWID_MP0 &&
                           ver == RX6600_VER_MP0 && ip[3] > 0) {
                    out->mp0 = rx6600_le32(ip + 8);
                } else if (hw_id == RX6600_HWID_DMU &&
                           ver == RX6600_VER_DMU && ip[3] > 2) {
                    out->dmu0 = rx6600_le32(ip + 8);
                    out->dmu1 = rx6600_le32(ip + 12);
                    out->dmu = rx6600_le32(ip + 16);
                }
            }
            off += 8 + ip[3] * 4u;
        }
    }
    return 0;
}

static int rx6600_discover(volatile uint32_t *mmio, uint32_t vram_mib,
                           struct rx6600_bases *out) {
    uint32_t *bin = rx6600_api->kmalloc(RX6600_TMR_SIZE);
    if (!bin) {
        return rx6600_fail_probe("out of memory");
    }

    uint64_t pos = ((uint64_t)vram_mib << 20) - RX6600_TMR_OFFSET;
    rx6600_log_value("discovery at vram offset: ", pos);
    rx6600_read_vram(mmio, pos, bin, RX6600_TMR_SIZE);

    int result = rx6600_parse_discovery((const uint8_t *)bin, RX6600_TMR_SIZE,
                                        out);
    rx6600_api->kfree(bin);
    return result;
}