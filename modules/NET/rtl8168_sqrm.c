#include "moduos/kernel/sqrm.h"

SQRM_DEFINE_MODULE(SQRM_TYPE_NET, "rtl8168");

#define RTL_VENDOR_ID       0x10EC
#define RTL_DEVICE_ID       0x8168
#define RTL_REVISION_ID     0x15
#define RTL_SUBSYSTEM_VENDOR 0x1849
#define RTL_SUBSYSTEM_ID    0x8168

#define RTL_REG_MAC0        0x00
#define RTL_REG_TX_DESC_LO  0x20
#define RTL_REG_TX_DESC_HI  0x24
#define RTL_REG_RX_DESC_LO  0xE4
#define RTL_REG_RX_DESC_HI  0xE8
#define RTL_REG_CHIP_CMD    0x37
#define RTL_REG_TX_POLL     0x38
#define RTL_REG_INTR_MASK   0x3C
#define RTL_REG_INTR_STATUS 0x3E
#define RTL_REG_TX_CONFIG   0x40
#define RTL_REG_RX_CONFIG   0x44
#define RTL_REG_CFG9346     0x50
#define RTL_REG_PHY_STATUS  0x6C
#define RTL_REG_CPLUS_CMD   0xE0
#define RTL_REG_RX_MAX_SIZE 0xDA
#define RTL_REG_GPHY_OCP    0xB8
#define RTL_REG_OCPDR       0xB0

#define RTL_CMD_RESET       0x10
#define RTL_CMD_RX_ENABLE   0x08
#define RTL_CMD_TX_ENABLE   0x04
#define RTL_TX_POLL_NORMAL  0x40
#define RTL_DESC_OWN        0x80000000u
#define RTL_DESC_EOR        0x40000000u
#define RTL_DESC_FS         0x20000000u
#define RTL_DESC_LS         0x10000000u
#define RTL_DESC_LENGTH     0x00003FFFu
#define RTL_RING_COUNT      64u
#define RTL_BUFFER_SIZE     2048u
#define RTL_MTU             1500u
#define RTL_REG_SPACE       0x100u
#define RTL_PCI_COMMAND     0x04u
#define RTL_PCI_BAR2        0x18u
#define RTL_FW_MAX_SIZE     2048u
#define RTL_FW_HEADER_SIZE  48u
#define RTL_FW_START_OFFSET 36u
#define RTL_FW_LENGTH_OFFSET 40u
#define RTL_OCP_FLAG        0x80000000u
#define RTL_OCP_STD_PHY     0xA400u

/* rtl8168h-2.fw: Copyright (C) 2011-2013 Realtek Semiconductor Corp.
 * Distributed in firmware hexadecimal/equivalent form under the permission
 * stated for rtl_nic/rtl8168h-2.fw in linux-firmware WHENCE.
 */

typedef struct __attribute__((packed, aligned(16))) {
    uint32_t opts1;
    uint32_t opts2;
    uint64_t address;
} rtl_desc_t;

typedef struct {
    const sqrm_kernel_api_t *api;
    pci_device_t *pci;
    volatile uint8_t *regs;
    dma_buffer_t rx_ring_mem;
    dma_buffer_t tx_ring_mem;
    dma_buffer_t rx_buffers_mem;
    dma_buffer_t tx_buffers_mem;
    rtl_desc_t *rx_ring;
    rtl_desc_t *tx_ring;
    uint8_t *rx_buffers;
    uint8_t *tx_buffers;
    uint8_t mac[6];
    uint32_t rx_head;
    uint32_t tx_head;
    uint8_t active;
    uint32_t ocp_base;
} rtl8168_state_t;

static rtl8168_state_t g_rtl;

static inline void rtl_write8(uint32_t reg, uint8_t value) {
    *((volatile uint8_t *)(g_rtl.regs + reg)) = value;
}

static inline void rtl_write16(uint32_t reg, uint16_t value) {
    *((volatile uint16_t *)(g_rtl.regs + reg)) = value;
}

static inline void rtl_write32(uint32_t reg, uint32_t value) {
    *((volatile uint32_t *)(g_rtl.regs + reg)) = value;
}

static inline uint8_t rtl_read8(uint32_t reg) {
    return *((volatile uint8_t *)(g_rtl.regs + reg));
}

static inline uint16_t rtl_read16(uint32_t reg) {
    return *((volatile uint16_t *)(g_rtl.regs + reg));
}

static inline uint32_t rtl_read32(uint32_t reg) {
    return *((volatile uint32_t *)(g_rtl.regs + reg));
}

static void rtl_log(const char *text) {
    if (g_rtl.api && g_rtl.api->com_write_string)
        g_rtl.api->com_write_string(0x3F8, text);
}

static void rtl_set_bus_mastering(int enabled) {
    uint32_t command = g_rtl.api->pci_cfg_read32(
        g_rtl.pci->bus, g_rtl.pci->device, g_rtl.pci->function,
        RTL_PCI_COMMAND) & 0xFFFFu;
    if (enabled) command |= 0x0006u;
    else command = (command | 0x0002u) & ~0x0004u;
    g_rtl.api->pci_cfg_write32(g_rtl.pci->bus, g_rtl.pci->device,
                               g_rtl.pci->function, RTL_PCI_COMMAND, command);
    (void)g_rtl.api->pci_cfg_read32(g_rtl.pci->bus, g_rtl.pci->device,
                                    g_rtl.pci->function, RTL_PCI_COMMAND);
}

static void rtl_free_dma(void) {
    if (!g_rtl.api || !g_rtl.api->dma_free) return;
    if (g_rtl.rx_buffers_mem.virt) g_rtl.api->dma_free(&g_rtl.rx_buffers_mem);
    if (g_rtl.tx_buffers_mem.virt) g_rtl.api->dma_free(&g_rtl.tx_buffers_mem);
    if (g_rtl.rx_ring_mem.virt) g_rtl.api->dma_free(&g_rtl.rx_ring_mem);
    if (g_rtl.tx_ring_mem.virt) g_rtl.api->dma_free(&g_rtl.tx_ring_mem);
}

static int rtl_alloc_dma(void) {
    if (!g_rtl.api->dma_alloc || !g_rtl.api->dma_free) return -1;
    if (g_rtl.api->dma_alloc(&g_rtl.rx_ring_mem,
                             RTL_RING_COUNT * sizeof(rtl_desc_t), 256) != 0 ||
        g_rtl.api->dma_alloc(&g_rtl.tx_ring_mem,
                             RTL_RING_COUNT * sizeof(rtl_desc_t), 256) != 0 ||
        g_rtl.api->dma_alloc(&g_rtl.rx_buffers_mem,
                             RTL_RING_COUNT * RTL_BUFFER_SIZE, 4096) != 0 ||
        g_rtl.api->dma_alloc(&g_rtl.tx_buffers_mem,
                             RTL_RING_COUNT * RTL_BUFFER_SIZE, 4096) != 0) {
        rtl_free_dma();
        return -1;
    }

    g_rtl.rx_ring = (rtl_desc_t *)g_rtl.rx_ring_mem.virt;
    g_rtl.tx_ring = (rtl_desc_t *)g_rtl.tx_ring_mem.virt;
    g_rtl.rx_buffers = (uint8_t *)g_rtl.rx_buffers_mem.virt;
    g_rtl.tx_buffers = (uint8_t *)g_rtl.tx_buffers_mem.virt;

    for (uint32_t i = 0; i < RTL_RING_COUNT; i++) {
        g_rtl.rx_ring[i].address = g_rtl.rx_buffers_mem.phys +
                                  (uint64_t)i * RTL_BUFFER_SIZE;
        g_rtl.rx_ring[i].opts1 = RTL_DESC_OWN | RTL_BUFFER_SIZE;
        if (i == RTL_RING_COUNT - 1) g_rtl.rx_ring[i].opts1 |= RTL_DESC_EOR;
        g_rtl.tx_ring[i].address = g_rtl.tx_buffers_mem.phys +
                                  (uint64_t)i * RTL_BUFFER_SIZE;
        g_rtl.tx_ring[i].opts1 = i == RTL_RING_COUNT - 1 ? RTL_DESC_EOR : 0;
        g_rtl.tx_ring[i].opts2 = 0;
    }
    return 0;
}

static int rtl_wait_reset(void) {
    rtl_write8(RTL_REG_CHIP_CMD, RTL_CMD_RESET);
    for (uint32_t i = 0; i < 1000000u; i++) {
        if (!(rtl_read8(RTL_REG_CHIP_CMD) & RTL_CMD_RESET)) return 0;
        __asm__ volatile("pause");
    }
    return -1;
}

static uint32_t rtl_le32(const uint8_t *data) {
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static int rtl_phy_ocp_write(uint32_t reg, uint16_t value) {
    rtl_write32(RTL_REG_GPHY_OCP, RTL_OCP_FLAG | (reg << 15) | value);
    for (uint32_t i = 0; i < 250000u; i++) {
        if (!(rtl_read32(RTL_REG_GPHY_OCP) & RTL_OCP_FLAG)) return 0;
        __asm__ volatile("pause");
    }
    return -1;
}

static int rtl_phy_ocp_read(uint32_t reg, uint16_t *value) {
    rtl_write32(RTL_REG_GPHY_OCP, reg << 15);
    for (uint32_t i = 0; i < 250000u; i++) {
        uint32_t result = rtl_read32(RTL_REG_GPHY_OCP);
        if (result & RTL_OCP_FLAG) {
            *value = (uint16_t)result;
            return 0;
        }
        __asm__ volatile("pause");
    }
    return -1;
}

static int rtl_mac_ocp_write(uint32_t reg, uint16_t value) {
    rtl_write32(RTL_REG_OCPDR, RTL_OCP_FLAG | (reg << 15) | value);
    (void)rtl_read32(RTL_REG_OCPDR);
    return 0;
}

static int rtl_mac_ocp_read(uint32_t reg, uint16_t *value) {
    rtl_write32(RTL_REG_OCPDR, reg << 15);
    *value = (uint16_t)rtl_read32(RTL_REG_OCPDR);
    return 0;
}

static int rtl_fw_phy_read(uint16_t reg, uint16_t *value) {
    if (reg == 0x1Fu) {
        *value = (uint16_t)(g_rtl.ocp_base == RTL_OCP_STD_PHY ? 0 :
                            g_rtl.ocp_base >> 4);
        return 0;
    }
    uint32_t translated = reg;
    if (g_rtl.ocp_base != RTL_OCP_STD_PHY) translated -= 0x10u;
    return rtl_phy_ocp_read(g_rtl.ocp_base + translated * 2u, value);
}

static int rtl_fw_phy_write(uint16_t reg, uint16_t value) {
    if (reg == 0x1Fu) {
        g_rtl.ocp_base = value ? (uint32_t)value << 4 : RTL_OCP_STD_PHY;
        return 0;
    }
    uint32_t translated = reg;
    if (g_rtl.ocp_base != RTL_OCP_STD_PHY) translated -= 0x10u;
    return rtl_phy_ocp_write(g_rtl.ocp_base + translated * 2u, value);
}

static int rtl_fw_mac_read(uint16_t reg, uint16_t *value) {
    if (reg == 0x1Fu) {
        *value = (uint16_t)(g_rtl.ocp_base >> 4);
        return 0;
    }
    return rtl_mac_ocp_read(g_rtl.ocp_base + reg, value);
}

static int rtl_fw_mac_write(uint16_t reg, uint16_t value) {
    if (reg == 0x1Fu) {
        g_rtl.ocp_base = (uint32_t)value << 4;
        return 0;
    }
    return rtl_mac_ocp_write(g_rtl.ocp_base + reg, value);
}

static int rtl_fw_validate_actions(const uint8_t *actions, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        uint32_t action = rtl_le32(actions + i * 4u);
        uint32_t opcode = action >> 28;
        uint32_t reg = (action >> 16) & 0x0FFFu;
        uint32_t data = action & 0xFFFFu;
        switch (opcode) {
        case 0x0: case 0x1: case 0x2: case 0x7: case 0x8:
        case 0xC: case 0xE:
            break;
        case 0x4:
            if (data > 1u) return -1;
            break;
        case 0x3:
            if (reg > i) return -1;
            break;
        case 0x9:
            if (i + 2u >= count) return -1;
            break;
        case 0xA: case 0xB: case 0xD:
            if (i + 1u + reg >= count) return -1;
            break;
        default:
            return -1;
        }
    }
    return 0;
}

static int rtl_fw_run(void) {
    if (!g_rtl.api->fs_read_module_file || !g_rtl.api->sleep_ms) return -1;
    uint8_t *fw = (uint8_t *)g_rtl.api->kmalloc(RTL_FW_MAX_SIZE);
    if (!fw) return -1;
    size_t fw_size = 0;
    int rc = g_rtl.api->fs_read_firmware_file("rtl8168h-2.fw", fw,
                                            RTL_FW_MAX_SIZE, &fw_size);
    if (rc != 0 || fw_size < RTL_FW_HEADER_SIZE || rtl_le32(fw) != 0) {
        g_rtl.api->kfree(fw);
        return -1;
    }

    uint8_t checksum = 0;
    for (size_t i = 0; i < fw_size; i++) checksum += fw[i];
    uint32_t start = rtl_le32(fw + RTL_FW_START_OFFSET);
    uint32_t count = rtl_le32(fw + RTL_FW_LENGTH_OFFSET);
    if (checksum != 0 || count == 0 || start > fw_size ||
        count > (fw_size - start) / 4u || start < RTL_FW_HEADER_SIZE ||
        rtl_fw_validate_actions(fw + start, count) != 0) {
        g_rtl.api->kfree(fw);
        return -1;
    }

    g_rtl.ocp_base = RTL_OCP_STD_PHY;
    uint16_t previous = 0;
    uint32_t reads = 0;
    int mac_mcu = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t action = rtl_le32(fw + start + i * 4u);
        uint32_t opcode = action >> 28;
        uint16_t reg = (uint16_t)((action >> 16) & 0x0FFFu);
        uint16_t data = (uint16_t)action;
        int op_rc = 0;
        switch (opcode) {
        case 0x0:
            op_rc = mac_mcu ? rtl_fw_mac_read(reg, &previous) :
                              rtl_fw_phy_read(reg, &previous);
            reads++;
            break;
        case 0x1: previous |= data; break;
        case 0x2: previous &= data; break;
        case 0x3: i -= reg + 1u; break;
        case 0x4: mac_mcu = data != 0; break;
        case 0x7: reads = 0; break;
        case 0x8:
            op_rc = mac_mcu ? rtl_fw_mac_write(reg, data) :
                              rtl_fw_phy_write(reg, data);
            break;
        case 0x9: if (reads == data) i++; break;
        case 0xA: if (previous == data) i += reg; break;
        case 0xB: if (previous != data) i += reg; break;
        case 0xC:
            op_rc = mac_mcu ? rtl_fw_mac_write(reg, previous) :
                              rtl_fw_phy_write(reg, previous);
            break;
        case 0xD: i += reg; break;
        case 0xE: g_rtl.api->sleep_ms(data); break;
        default: op_rc = -1; break;
        }
        if (op_rc != 0) {
            g_rtl.api->kfree(fw);
            return -1;
        }
    }
    g_rtl.api->kfree(fw);
    return 0;
}

static int rtl_find_device(void) {
    if (!g_rtl.api->pci_get_device_count || !g_rtl.api->pci_get_device)
        return -1;

    int count = g_rtl.api->pci_get_device_count();
    for (int i = 0; i < count; i++) {
        pci_device_t *dev = g_rtl.api->pci_get_device(i);
        if (!dev || dev->vendor_id != RTL_VENDOR_ID ||
            dev->device_id != RTL_DEVICE_ID || dev->revision_id != RTL_REVISION_ID)
            continue;

        uint32_t subsystem = g_rtl.api->pci_cfg_read32(
            dev->bus, dev->device, dev->function, 0x2C);
        if ((subsystem & 0xFFFFu) != RTL_SUBSYSTEM_VENDOR ||
            (subsystem >> 16) != RTL_SUBSYSTEM_ID)
            continue;
        g_rtl.pci = dev;
        return 0;
    }
    return -1;
}

static int rtl_init(void) {
    if (!g_rtl.pci || !g_rtl.api->pci_enable_memory_space ||
        !g_rtl.api->pci_enable_bus_mastering || !g_rtl.api->ioremap ||
        !g_rtl.api->pci_cfg_read32 || !g_rtl.api->pci_cfg_write32)
        return -1;

    uint32_t bar = g_rtl.api->pci_cfg_read32(
        g_rtl.pci->bus, g_rtl.pci->device, g_rtl.pci->function, RTL_PCI_BAR2);
    if ((bar & 1u) || !(bar & ~0xFu)) return -1;
    uint64_t mmio_phys = (uint64_t)(bar & ~0xFu);

    rtl_set_bus_mastering(0);
    g_rtl.api->pci_enable_memory_space(g_rtl.pci);
    g_rtl.regs = (volatile uint8_t *)g_rtl.api->ioremap(mmio_phys, RTL_REG_SPACE);
    if (!g_rtl.regs) return -1;

    uint32_t xid = (rtl_read32(RTL_REG_TX_CONFIG) >> 20) & 0x7CFu;
    if (xid != 0x541u) {
        rtl_log("[rtl8168] unexpected chip XID; refusing unsupported revision\n");
        return -1;
    }

    rtl_write16(RTL_REG_INTR_MASK, 0);
    (void)rtl_read16(RTL_REG_INTR_STATUS);
    if (rtl_wait_reset() != 0) return -1;

    if (rtl_fw_run() != 0) {
        rtl_log("[rtl8168] RTL8168H firmware load or execution failed\n");
        return -1;
    }

    for (uint32_t i = 0; i < 6; i++) g_rtl.mac[i] = rtl_read8(RTL_REG_MAC0 + i);
    if ((g_rtl.mac[0] & 1u) ||
        !(g_rtl.mac[0] | g_rtl.mac[1] | g_rtl.mac[2] |
          g_rtl.mac[3] | g_rtl.mac[4] | g_rtl.mac[5]))
        return -1;

    if (rtl_alloc_dma() != 0) return -1;

    rtl_write32(RTL_REG_TX_DESC_LO, (uint32_t)g_rtl.tx_ring_mem.phys);
    rtl_write32(RTL_REG_TX_DESC_HI, (uint32_t)(g_rtl.tx_ring_mem.phys >> 32));
    rtl_write32(RTL_REG_RX_DESC_LO, (uint32_t)g_rtl.rx_ring_mem.phys);
    rtl_write32(RTL_REG_RX_DESC_HI, (uint32_t)(g_rtl.rx_ring_mem.phys >> 32));
    rtl_write32(RTL_REG_TX_CONFIG, 0x03000700u);
    rtl_write32(RTL_REG_RX_CONFIG, 0x0000E70Eu);
    rtl_write16(RTL_REG_RX_MAX_SIZE, RTL_BUFFER_SIZE);
    rtl_write16(RTL_REG_CPLUS_CMD, rtl_read16(RTL_REG_CPLUS_CMD) | (1u << 3));
    rtl_write8(RTL_REG_CFG9346, 0x00);
    (void)rtl_read32(RTL_REG_RX_DESC_LO);

    rtl_set_bus_mastering(1);
    rtl_write8(RTL_REG_CHIP_CMD, RTL_CMD_RX_ENABLE | RTL_CMD_TX_ENABLE);
    g_rtl.active = 1;
    return 0;
}

static int rtl_get_link(void) {
    return g_rtl.active && (rtl_read8(RTL_REG_PHY_STATUS) & 0x02u) != 0;
}

static int rtl_get_mtu(uint32_t *out) {
    if (!out) return -22;
    *out = RTL_MTU;
    return 0;
}

static int rtl_get_mac(uint8_t out[6]) {
    if (!out || !g_rtl.active) return -22;
    for (uint32_t i = 0; i < 6; i++) out[i] = g_rtl.mac[i];
    return 0;
}

static int rtl_tx_frame(const void *frame, size_t len) {
    if (!g_rtl.active || !frame || len == 0 || len > RTL_BUFFER_SIZE) return -22;
    uint32_t index = g_rtl.tx_head;
    rtl_desc_t *desc = &g_rtl.tx_ring[index];
    if (desc->opts1 & RTL_DESC_OWN) return -11;

    uint8_t *buffer = g_rtl.tx_buffers + (size_t)index * RTL_BUFFER_SIZE;
    const uint8_t *src = (const uint8_t *)frame;
    for (size_t i = 0; i < len; i++) buffer[i] = src[i];
    uint32_t eor = index == RTL_RING_COUNT - 1 ? RTL_DESC_EOR : 0;
    desc->opts2 = 0;
    desc->opts1 = RTL_DESC_OWN | RTL_DESC_FS | RTL_DESC_LS | eor |
                  ((uint32_t)len & RTL_DESC_LENGTH);
    __asm__ volatile("sfence" ::: "memory");
    g_rtl.tx_head = (index + 1) % RTL_RING_COUNT;
    rtl_write8(RTL_REG_TX_POLL, RTL_TX_POLL_NORMAL);
    return 0;
}

static int rtl_rx_poll(void *out, size_t cap, size_t *out_len) {
    if (!g_rtl.active || !out || !out_len) return -22;
    rtl_desc_t *desc = &g_rtl.rx_ring[g_rtl.rx_head];
    __asm__ volatile("lfence" ::: "memory");
    if (desc->opts1 & RTL_DESC_OWN) { *out_len = 0; return 0; }

    uint32_t len = desc->opts1 & RTL_DESC_LENGTH;
    if (len < 4u) { *out_len = 0; return -5; }
    len -= 4u;
    if (len > cap) { *out_len = 0; return -28; }
    uint8_t *src = g_rtl.rx_buffers + (size_t)g_rtl.rx_head * RTL_BUFFER_SIZE;
    uint8_t *dst = (uint8_t *)out;
    for (uint32_t i = 0; i < len; i++) dst[i] = src[i];
    *out_len = len;
    return 0;
}

static int rtl_rx_consume(void) {
    if (!g_rtl.active) return -1;
    uint32_t index = g_rtl.rx_head;
    rtl_desc_t *desc = &g_rtl.rx_ring[index];
    uint32_t eor = index == RTL_RING_COUNT - 1 ? RTL_DESC_EOR : 0;
    desc->opts1 = RTL_DESC_OWN | RTL_BUFFER_SIZE | eor;
    __asm__ volatile("sfence" ::: "memory");
    g_rtl.rx_head = (index + 1) % RTL_RING_COUNT;
    return 0;
}

static const sqrm_net_api_v1_t g_net_api = {
    .get_link_up = rtl_get_link,
    .get_mtu = rtl_get_mtu,
    .get_mac = rtl_get_mac,
    .tx_frame = rtl_tx_frame,
    .rx_poll = rtl_rx_poll,
    .rx_consume = rtl_rx_consume,
};

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || api->abi_version != SQRM_ABI_VERSION) return -1;
    g_rtl.api = api;
    rtl_log("[rtl8168] probing 10ec:8168 rev 15\n");
    if (rtl_find_device() != 0) return -1;

    if (rtl_init() != 0) {
        rtl_log("[rtl8168] initialization failed\n");
        rtl_free_dma();
        return -1;
    }

    if (!api->sqrm_service_register ||
        api->sqrm_service_register("net", &g_net_api, sizeof(g_net_api)) < 0) {
        rtl_write8(RTL_REG_CHIP_CMD, 0);
        rtl_set_bus_mastering(0);
        g_rtl.active = 0;
        rtl_free_dma();
        return -1;
    }

    rtl_log("[rtl8168] RTL8168H initialized; link status is polled\n");
    return 0;
}
