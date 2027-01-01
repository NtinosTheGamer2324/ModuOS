// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c. */

static pci_device_t *rx6600_find_device(void) {
    int count = rx6600_api->pci_get_device_count();

    for (int i = 0; i < count; i++) {
        pci_device_t *dev = rx6600_api->pci_get_device(i);
        if (dev && dev->vendor_id == RX6600_VENDOR_ID &&
            dev->device_id == RX6600_DEVICE_ID) {
            return dev;
        }
    }
    return NULL;
}

static uint16_t rx6600_read_config16(const pci_device_t *dev,
                                     uint16_t offset) {
    return rx6600_api->pcie_cfg_read16(0, dev->bus, dev->device,
                                       dev->function, offset);
}

static uint32_t rx6600_read_reg(const volatile uint32_t *mmio,
                                uint32_t index) {
    return mmio[index];
}

// MM_INDEX and MM_DATA are one pair for the whole card. The sensor and DPM
// reads run while the desktop is blitting, so each access takes this lock.
static volatile int rx6600_mm_busy;

static void rx6600_mm_lock(void) {
    while (__sync_lock_test_and_set(&rx6600_mm_busy, 1)) {
        __asm__ volatile("pause" ::: "memory");
    }
}

static void rx6600_mm_unlock(void) {
    __sync_lock_release(&rx6600_mm_busy);
}

// pos and len must be dword aligned.
static void rx6600_read_vram(volatile uint32_t *mmio, uint64_t pos,
                             uint32_t *out, uint32_t len) {
    for (uint32_t i = 0; i < len / 4; i++, pos += 4) {
        rx6600_mm_lock();
        mmio[RX6600_REG_MM_INDEX] = (uint32_t)pos | RX6600_MM_INDEX_VRAM;
        mmio[RX6600_REG_MM_INDEX_HI] = (uint32_t)(pos >> 31);
        out[i] = mmio[RX6600_REG_MM_DATA];
        mmio[RX6600_REG_MM_INDEX_HI] = 0;
        rx6600_mm_unlock();
    }
}

// pos must be dword aligned. A NULL src writes zeros; a short tail is padded.
static void rx6600_write_vram(volatile uint32_t *mmio, uint64_t pos,
                              const uint8_t *src, uint32_t len) {
    for (uint32_t i = 0; i < len; i += 4, pos += 4) {
        uint32_t value = 0;
        for (uint32_t b = 0; src && b < 4 && i + b < len; b++) {
            value |= (uint32_t)src[i + b] << (b * 8);
        }
        rx6600_mm_lock();
        mmio[RX6600_REG_MM_INDEX] = (uint32_t)pos | RX6600_MM_INDEX_VRAM;
        mmio[RX6600_REG_MM_INDEX_HI] = (uint32_t)(pos >> 31);
        mmio[RX6600_REG_MM_DATA] = value;
        mmio[RX6600_REG_MM_INDEX_HI] = 0;
        rx6600_mm_unlock();
    }
}

static uint16_t rx6600_le16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rx6600_le32(const uint8_t *p) {
    return (uint32_t)rx6600_le16(p) | ((uint32_t)rx6600_le16(p + 2) << 16);
}

static uint16_t rx6600_byte_sum(const uint8_t *p, uint32_t len) {
    uint16_t sum = 0;
    while (len--) {
        sum = (uint16_t)(sum + *p++);
    }
    return sum;
}

