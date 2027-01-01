// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c. */

// Stage 3: register reads only.
static void rx6600_read_status(const volatile uint32_t *mmio, uint64_t size,
                               const struct rx6600_bases *b) {
    rx6600_log_reg(mmio, size, "psp c2pmsg_35: ", b->mp0 + RX6600_MP0_C2PMSG_35);
    rx6600_log_reg(mmio, size, "psp sos version: ", b->mp0 + RX6600_MP0_C2PMSG_58);
    uint32_t sol = rx6600_log_reg(mmio, size, "psp c2pmsg_81: ",
                                  b->mp0 + RX6600_MP0_C2PMSG_81);
    rx6600_log_string(sol == 0 ? "[RX6600] psp sos: NOT running\n"
                      : sol == 0xFFFFFFFFu ? "[RX6600] psp sos: unreadable\n"
                      : "[RX6600] psp sos: running\n");

    rx6600_log_reg(mmio, size, "gc fb base: ", b->gc + RX6600_GC_FB_LOCATION_BASE);
    rx6600_log_reg(mmio, size, "dcn fb base: ", b->dmu + RX6600_DCN_FB_LOCATION_BASE);
    rx6600_log_reg(mmio, size, "dcn fb offset: ", b->dmu + RX6600_DCN_FB_OFFSET);

    for (uint32_t pipe = 0; pipe < RX6600_NUM_PIPES; pipe++) {
        uint32_t base = b->dmu + pipe * RX6600_HUBP_STRIDE;
        rx6600_log_value("pipe: ", pipe);
        rx6600_log_reg(mmio, size, "  hubp cntl: ", base + RX6600_HUBP_CNTL);
        rx6600_log_reg(mmio, size, "  viewport: ", base + RX6600_HUBP_VIEWPORT);
        rx6600_log_reg(mmio, size, "  pitch: ", base + RX6600_HUBP_PITCH);
        rx6600_log_reg(mmio, size, "  addr high: ", base + RX6600_HUBP_ADDR_HIGH);
        rx6600_log_reg(mmio, size, "  addr: ", base + RX6600_HUBP_ADDR);
        rx6600_log_reg(mmio, size, "  inuse high: ", base + RX6600_HUBP_INUSE_HIGH);
        rx6600_log_reg(mmio, size, "  inuse: ", base + RX6600_HUBP_INUSE);
    }
}

// MMIO reads from a function that is asleep or not decoding return all-ones
// at best and can stall the bus at worst, so both are ruled out first.
static int rx6600_check_access(pci_device_t *dev) {
    uint16_t command = rx6600_read_config16(dev, PCI_COMMAND);
    uint8_t pm_cap = rx6600_api->pci_find_capability(dev, PCI_CAP_ID_PM);

    rx6600_log_value("pci command: ", command);
    if (!(command & PCI_COMMAND_MEMORY)) {
        return rx6600_fail_probe("memory decode disabled by firmware");
    }
    if (!pm_cap) {
        return rx6600_fail_probe("no PM capability");
    }

    uint16_t pmcsr = rx6600_read_config16(
        dev, (uint16_t)(pm_cap + RX6600_PMCSR_OFFSET));
    rx6600_log_value("pmcsr: ", pmcsr);
    if (pmcsr & RX6600_PMCSR_STATE_MASK) {
        return rx6600_fail_probe("device is not in D0");
    }
    return 0;
}

static int rx6600_probe_registers(pci_device_t *dev) {
    uint64_t phys = rx6600_api->pci_get_bar_phys(dev, RX6600_BAR_MMIO);
    uint64_t size = rx6600_api->pci_get_bar_size64(dev, RX6600_BAR_MMIO);
    uint64_t needed = (uint64_t)(RX6600_REG_MP0_C2PMSG_33 + 1) * 4;

    rx6600_log_value("mmio phys: ", phys);
    rx6600_log_value("mmio size: ", size);
    if (!phys || size < needed) {
        return rx6600_fail_probe("unexpected register BAR");
    }

    volatile uint32_t *mmio = rx6600_api->ioremap_guarded(phys, size);
    if (!mmio) {
        return rx6600_fail_probe("register BAR mapping failed");
    }

    uint32_t memsize = rx6600_read_reg(mmio, RX6600_REG_CONFIG_MEMSIZE);
    rx6600_log_value("vram MiB: ", memsize);
    if (memsize == 0 || memsize == 0xFFFFFFFFu) {
        return rx6600_fail_probe("implausible VRAM size");
    }

    rx6600_vram_init((uint64_t)memsize << 20);
    uint32_t ifwi = rx6600_read_reg(mmio, RX6600_REG_MP0_C2PMSG_33);
    rx6600_log_value("c2pmsg_33: ", ifwi);
    if (ifwi == 0xFFFFFFFFu || !(ifwi & RX6600_IFWI_DONE)) {
        return rx6600_fail_probe("IFWI init not reported complete");
    }
    rx6600_log_string("[RX6600] stage 1 probe passed\n");
    struct rx6600_bases bases = {0};
    if (rx6600_discover(mmio, memsize, &bases) != 0) {
        return -1;
    }
    if (!bases.gc || !bases.gc1 || !bases.mp0 || !bases.dmu) {
        return rx6600_fail_probe("GC, MP0 or DMU segment not supported");
    }

    uint64_t vram_bar = rx6600_api->pci_get_bar_phys(dev, RX6600_BAR_VRAM);
    rx6600_log_value("vram bar phys: ", vram_bar);
    rx6600_vram_set_visible(rx6600_api->pci_get_bar_size64(dev, RX6600_BAR_VRAM));
    rx6600_log_boot_framebuffer(vram_bar);
    rx6600_read_status(mmio, size, &bases);

    rx6600_rom_load(mmio, size, &bases);
    rx6600_vram_apply_vbios();
    rx6600_vram_log();

    // The staging window has to be real VRAM.
    if (((uint64_t)memsize << 20) < RX6600_STAGE_OFFSET + RX6600_STAGE_SIZE) {
        return rx6600_fail_probe("VRAM too small for staging");
    }
    // Before the sOS, as in Linux: the bootloader only takes the training
    // request while it waits for the sOS. A failure is logged and survived;
    // it only keeps the memory clock from being switched later.
    // Level 7 or more: the display registers before and after the training,
    // to see what it does to the display (it leaves the screen dark).
    int dump_display = rx6600_sdma_level() >= 7;
    if (dump_display) {
        rx6600_log_string("[RX6600] display state BEFORE the memory training\n");
        rx6600_display_dump(mmio, size, &bases);
    }
    if (rx6600_mem_train_flag()) {
        rx6600_display_snapshot(mmio, size, &bases);
    }
    rx6600_psp_train_memory(mmio, size, &bases, vram_bar);
    if (rx6600_train.sent) {
        // The training switches the timing generator off, see rx6600_display.c.
        rx6600_display_recover(mmio, size, &bases);
    }
    if (dump_display) {
        rx6600_log_string("[RX6600] display state AFTER the memory training\n");
        rx6600_display_dump(mmio, size, &bases);
    }
    if (rx6600_load_sos(mmio, size, &bases) != 0) {
        return -1;
    }
    rx6600_log_reg(mmio, size, "psp sos version: ",
                   bases.mp0 + RX6600_MP0_C2PMSG_58);
    rx6600_log_value("gc segment 0: ", bases.gc);
    rx6600_log_value("gc segment 1: ", bases.gc1);
    if (rx6600_psp_toc_stage(mmio, &bases) == 0) {
        int smu_ok = rx6600_smu_handshake(mmio, size, &bases) == 0;
        if (rx6600_pptable_load(mmio, &bases, smu_ok) == 0) {
            rx6600_smu_enable_features(mmio, bases.mp1);
        }
    }
    rx6600_sdma_init(mmio, size, &bases);
    rx6600_edid_load(mmio, size, &bases);
    rx6600_mode_setup(mmio, size, &bases);
    int result = rx6600_register_boot_framebuffer(
        vram_bar, rx6600_api->pci_get_bar_size64(dev, RX6600_BAR_VRAM));
    if (result == 0 && rx6600_sdma.level >= 7) {
        rx6600_display_dump(mmio, size, &bases);
    }
    if (result == 0 && rx6600_sdma.level >= 9) {
        rx6600_dmub_start(mmio, size, &bases);
    }
    if (result == 0) {
        rx6600_sdma_rect_test(&rx6600_gpu.fb, vram_bar);
        rx6600_dpm_init(mmio, size, &bases, vram_bar);
    }
    return result;
}

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || !api->com_write_string) {
        return -1;
    }
    rx6600_api = api;

    if (api->sdk_version < SQRM_SDK_VERSION_MAKE(1, 1) ||
        !api->pci_get_device_count || !api->pci_get_device ||
        !api->pcie_cfg_read16 || !api->pci_find_capability ||
        !api->pci_get_bar_phys || !api->pci_get_bar_size64 ||
        !api->ioremap_guarded || !api->kmalloc || !api->kfree ||
        !api->dma_alloc || !api->dma_free ||
        !api->sleep_ms || !api->gfx_register_framebuffer) {
        return rx6600_fail_probe("kernel API too old");
    }

    pci_device_t *dev = rx6600_find_device();
    if (!dev) {
        return rx6600_fail_probe("no 1002:73FF device");
    }

    rx6600_log_value("bus: ", dev->bus);
    rx6600_log_value("revision: ", dev->revision_id);
    rx6600_log_value("link speed: ", dev->link_speed);
    rx6600_log_value("link width: ", dev->link_width);
    rx6600_log_value("vram bar size: ",
                     api->pci_get_bar_size64(dev, RX6600_BAR_VRAM));
    rx6600_log_value("doorbell bar size: ",
                     api->pci_get_bar_size64(dev, RX6600_BAR_DOORBELL));

    if (rx6600_check_access(dev) != 0) {
        return -1;
    }
    rx6600_fw_load(dev->device_id);
    if (rx6600_probe_registers(dev) != 0) {
        rx6600_fw_free();
        return -1;
    }

    rx6600_log_string("[RX6600] stage 5 sOS running\n");
    return 0;
}