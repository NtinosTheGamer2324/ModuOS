// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c. */

// ---- GDDR6 memory training -------------------------------------------------------
// Follows Linux psp_v11_0.c (psp_v11_0_memory_training and
// psp_v11_0_memory_training_send_msg), amdgpu_psp.c (psp_sw_init) and
// amdgpu_psp.h. SPDX of those: MIT.
//
// The VBIOS only trains the memory for the clock it boots at (the lowest
// level). With "2 stage BIST training" in the VBIOS capabilities, the driver
// has to ask the PSP bootloader for the second stage, the long training of
// the other levels, BEFORE the sOS is loaded. Without it the memory clock can
// not be switched to a higher level: the first attempt in dpm_mem stage 3
// underflowed the display and took the PC down.
#define RX6600_PSP_BL_DRAM_LONG_TRAIN   0x00100000u
#define RX6600_MEM_TRAIN_SIGNATURE      0x54534942u     // "BIST"
#define RX6600_MEM_TRAIN_P2C_BACK       0x8000u         // from the end of VRAM
#define RX6600_MEM_TRAIN_TIMEOUT_MS     3000u

static int rx6600_wait_bootloader(const volatile uint32_t *mmio, uint32_t mp0);

static struct {
    uint64_t c2p_offset;    // VRAM offset of the training area, 0: no training
    uint32_t header;        // first dword of the PSP's data, read after boot
    int sent;               // the long training was sent and answered
    int failed;             // sent, but no answer in time
} rx6600_train;

// True if the training data the PSP leaves at the end of VRAM is there. It
// stays valid over a warm reboot and is gone after a power off.
static int rx6600_mem_trained(void) {
    return rx6600_train.sent || rx6600_train.header == RX6600_MEM_TRAIN_SIGNATURE;
}

// Training only runs if the firmware folder holds rx6600_mem_train.txt
// starting with "1": a hang here leaves the screen dark and no log behind,
// so it must be possible to switch it off from Windows.
#define RX6600_MEM_TRAIN_FLAG_FILE      "rx6600_mem_train.txt"
#define RX6600_MEM_TRAIN_ENCROACHED     0x2000000u      // BIST_MEM_TRAINING_ENCROACHED_SIZE

static int rx6600_mem_train_flag(void) {
    char text[16] = {0};
    size_t len = 0;
    return rx6600_api->fs_read_firmware_file(RX6600_MEM_TRAIN_FLAG_FILE, text,
                                             sizeof(text), &len) == 0 &&
           len > 0 && text[0] == '1';
}

// psp_v11_0_memory_training_send_msg: 0 if the bootloader answered.
static int rx6600_psp_train_send(volatile uint32_t *mmio,
                                 const struct rx6600_bases *b, uint32_t msg) {
    mmio[b->mp0 + RX6600_MP0_C2PMSG_36] =
        (uint32_t)(rx6600_train.c2p_offset >> 20);
    mmio[b->mp0 + RX6600_MP0_C2PMSG_35] = msg;
    rx6600_api->sleep_ms(2);     // give the bootloader time to clear bit 31

    uint32_t value = 0;
    uint32_t ms = 0;
    for (; ms < RX6600_MEM_TRAIN_TIMEOUT_MS; ms++) {
        value = rx6600_read_reg(mmio, b->mp0 + RX6600_MP0_C2PMSG_35);
        if (value != 0xFFFFFFFFu && (value & RX6600_PSP_BL_READY)) {
            break;
        }
        rx6600_api->sleep_ms(1);
    }
    rx6600_log_value("mem train: answer after ms: ", ms);
    rx6600_log_value("mem train: c2pmsg_35: ", value);
    return ms >= RX6600_MEM_TRAIN_TIMEOUT_MS ? -1 : 0;
}

// psp_v11_0_memory_training for PSP_MEM_TRAIN_COLD_BOOT: only the long
// training part (the save of the training data is for suspend, not used).
// Every step is logged to COM1 BEFORE it runs.
static void rx6600_psp_train_memory(volatile uint32_t *mmio, uint64_t size,
                                    const struct rx6600_bases *b,
                                    uint64_t vram_bar) {
    if (!rx6600_train.c2p_offset) {
        rx6600_log_string("[RX6600] mem train: not offered by the VBIOS\n");
        return;
    }
    uint64_t last = (uint64_t)b->mp0 + RX6600_MP0_C2PMSG_81;
    if (last * 4 + 4 > size || rx6600_vram.total < RX6600_MEM_TRAIN_P2C_BACK) {
        return;
    }

    uint64_t p2c = rx6600_vram.total - RX6600_MEM_TRAIN_P2C_BACK;
    uint32_t hdr[4] = {0, 0, 0, 0};
    rx6600_read_vram(mmio, p2c, hdr, sizeof(hdr));
    rx6600_log_value("mem train: data header before: ", hdr[0]);
    rx6600_train.header = hdr[0];

    // "SOS is alive, skip memory training."
    if (rx6600_read_reg(mmio, (uint32_t)last) != 0) {
        rx6600_log_string("[RX6600] mem train: sOS already running, skipped\n");
        return;
    }
    if (!rx6600_mem_train_flag()) {
        rx6600_log_string("[RX6600] mem train: OFF (put 1 in "
                          RX6600_MEM_TRAIN_FLAG_FILE " to run it)\n");
        return;
    }
    if (rx6600_wait_bootloader(mmio, b->mp0) != 0) {
        return;
    }

    // "Long training will encroach a certain amount on the bottom of VRAM;
    // save the content from the bottom of VRAM to system memory before
    // training, and restore it after training to avoid VRAM corruption."
    const uint32_t sz = RX6600_MEM_TRAIN_ENCROACHED;
    if (rx6600_vram.visible < sz) {
        rx6600_log_string("[RX6600] mem train: visible VRAM too small\n");
        return;
    }
    dma_buffer_t dma = {0};
    uint32_t *buf = NULL;
    if (rx6600_api->dma_alloc && rx6600_api->dma_alloc(&dma, sz, 4096u) == 0 &&
        dma.virt) {
        buf = (uint32_t *)dma.virt;
    } else {
        buf = (uint32_t *)rx6600_api->kmalloc(sz);
    }
    volatile uint32_t *aper = rx6600_api->ioremap_guarded(vram_bar, sz);
    if (!buf || !aper) {
        rx6600_log_string("[RX6600] mem train: no buffer or no aperture\n");
        goto out;
    }

    rx6600_log_string("[RX6600] mem train: saving the bottom 32 MiB\n");
    for (uint32_t i = 0; i < sz / 4u; i++) {
        buf[i] = aper[i];
    }

    rx6600_log_value("mem train: sending long training, area: ",
                     rx6600_train.c2p_offset);
    if (rx6600_psp_train_send(mmio, b, RX6600_PSP_BL_DRAM_LONG_TRAIN) != 0) {
        // Linux gives up here without restoring.
        rx6600_train.failed = 1;
        rx6600_log_string("[RX6600] mem train: NO ANSWER, memory clock will"
                          " not be touched\n");
        goto out;
    }
    rx6600_train.sent = 1;

    rx6600_log_string("[RX6600] mem train: restoring the bottom 32 MiB\n");
    for (uint32_t i = 0; i < sz / 4u; i++) {
        aper[i] = buf[i];
    }
    // amdgpu_device_flush_hdp
    if (b->nbio2 && ((uint64_t)b->nbio2 + RX6600_NBIO_HDP_FLUSH + 1u) * 4u <= size) {
        mmio[b->nbio2 + RX6600_NBIO_HDP_FLUSH] = 0;
    }
    rx6600_log_string("[RX6600] mem train: restored\n");

    rx6600_read_vram(mmio, p2c, hdr, sizeof(hdr));
    rx6600_log_value("mem train: data header after: ", hdr[0]);
    rx6600_train.header = hdr[0];

out:
    if (dma.virt) {
        rx6600_api->dma_free(&dma);
    } else if (buf) {
        rx6600_api->kfree(buf);
    }
}

// desc is {version, offset, size}; offset is relative to the payload.
static int rx6600_component(const uint8_t *payload, uint32_t payload_size,
                            const uint8_t *desc, struct rx6600_component *out) {
    uint32_t offset = rx6600_le32(desc + 4);
    uint32_t size = rx6600_le32(desc + 8);

    if (size == 0 || size > RX6600_STAGE_SIZE || offset > payload_size ||
        size > payload_size - offset) {
        return rx6600_fail_probe("PSP component out of range");
    }
    out->data = payload + offset;
    out->size = size;
    return 0;
}

static int rx6600_parse_sos(const uint8_t *file, size_t len,
                            struct rx6600_psp_fw *fw) {
    if (len < RX6600_SOS_HEADER_SIZE || rx6600_le32(file) != len ||
        rx6600_le32(file + 4) < RX6600_SOS_HEADER_SIZE) {
        return rx6600_fail_probe("truncated or malformed sos file");
    }

    uint32_t major = rx6600_le16(file + 8);
    uint32_t minor = rx6600_le16(file + 10);
    rx6600_log_value("sos header major: ", major);
    rx6600_log_value("sos header minor: ", minor);
    if (major != 1 || minor != 3 || rx6600_le16(file + 12) != 11) {
        return rx6600_fail_probe("unsupported sos file version");
    }
    rx6600_log_value("sos ucode version: ", rx6600_le32(file + 16));

    uint32_t payload_size = rx6600_le32(file + 20);
    uint32_t payload_off = rx6600_le32(file + 24);
    if (payload_off < RX6600_SOS_HEADER_SIZE || payload_off > len ||
        payload_size > len - payload_off) {
        return rx6600_fail_probe("sos payload out of range");
    }
    const uint8_t *payload = file + payload_off;

    // The system driver is everything in front of the sOS image.
    uint32_t sos_offset = rx6600_le32(file + 36);
    if (sos_offset == 0 || sos_offset > RX6600_STAGE_SIZE ||
        sos_offset > payload_size) {
        return rx6600_fail_probe("system driver out of range");
    }
    fw->sys.data = payload;
    fw->sys.size = sos_offset;

    if (rx6600_component(payload, payload_size, file + 32, &fw->sos) != 0 ||
        rx6600_component(payload, payload_size, file + 56, &fw->kdb) != 0 ||
        rx6600_component(payload, payload_size, file + 68, &fw->spl) != 0) {
        return -1;
    }
    return 0;
}

// Copies one component into the staging window and reads it back.
static int rx6600_stage_component(volatile uint32_t *mmio, const char *label,
                                  const struct rx6600_component *c) {
    rx6600_write_vram(mmio, RX6600_STAGE_OFFSET, NULL, RX6600_STAGE_SIZE);
    rx6600_write_vram(mmio, RX6600_STAGE_OFFSET, c->data, c->size);

    for (uint32_t i = 0; i < c->size; i += 4) {
        uint32_t got;
        uint32_t want = 0;
        for (uint32_t b = 0; b < 4 && i + b < c->size; b++) {
            want |= (uint32_t)c->data[i + b] << (b * 8);
        }
        rx6600_read_vram(mmio, RX6600_STAGE_OFFSET + i, &got, 4);
        if (got != want) {
            rx6600_log_value("mismatch at byte: ", i);
            rx6600_log_value("wrote: ", want);
            rx6600_log_value("read: ", got);
            return rx6600_fail_probe("VRAM read-back failed");
        }
    }
    rx6600_log_value(label, c->size);
    return 0;
}

static int rx6600_wait_bootloader(const volatile uint32_t *mmio,
                                  uint32_t mp0) {
    uint32_t value = 0;
    for (uint32_t ms = 0; ms < RX6600_PSP_TIMEOUT_MS; ms++) {
        value = rx6600_read_reg(mmio, mp0 + RX6600_MP0_C2PMSG_35);
        if (value != 0xFFFFFFFFu &&
            (value & RX6600_PSP_BL_READY_MASK) == RX6600_PSP_BL_READY) {
            return 0;
        }
        rx6600_api->sleep_ms(1);
    }
    rx6600_log_value("psp c2pmsg_35: ", value);
    return rx6600_fail_probe("PSP bootloader timeout");
}

static int rx6600_wait_sos(const volatile uint32_t *mmio, uint32_t mp0) {
    for (uint32_t ms = 0; ms < RX6600_PSP_TIMEOUT_MS; ms++) {
        uint32_t sol = rx6600_read_reg(mmio, mp0 + RX6600_MP0_C2PMSG_81);
        if (sol != 0 && sol != 0xFFFFFFFFu) {
            rx6600_log_value("psp c2pmsg_81: ", sol);
            return 0;
        }
        rx6600_api->sleep_ms(1);
    }
    return rx6600_fail_probe("sOS did not report in");
}

// The bootloader consumes one image at a time from the same buffer.
static int rx6600_psp_submit(volatile uint32_t *mmio, uint32_t mp0,
                             uint64_t mc, const char *label,
                             const struct rx6600_component *c, uint32_t cmd) {
    if (rx6600_wait_bootloader(mmio, mp0) != 0 ||
        rx6600_stage_component(mmio, label, c) != 0) {
        return -1;
    }
    rx6600_log_value("psp command: ", cmd);
    mmio[mp0 + RX6600_MP0_C2PMSG_36] = (uint32_t)(mc >> 20);
    mmio[mp0 + RX6600_MP0_C2PMSG_35] = cmd;

    // The sOS command ends the bootloader, so it is checked by the caller.
    if (cmd == RX6600_PSP_BL_SOSDRV) {
        return 0;
    }
    if (rx6600_wait_bootloader(mmio, mp0) != 0) {
        return -1;
    }
    rx6600_log_string("[RX6600] psp accepted\n");
    return 0;
}

static int rx6600_boot_psp(volatile uint32_t *mmio, uint64_t size,
                           const struct rx6600_bases *b,
                           const struct rx6600_psp_fw *fw) {
    uint64_t fb_reg = (uint64_t)b->gc + RX6600_GC_FB_LOCATION_BASE;
    uint64_t last_reg = (uint64_t)b->mp0 + RX6600_MP0_C2PMSG_81;
    if (fb_reg * 4 + 4 > size || last_reg * 4 + 4 > size) {
        return rx6600_fail_probe("PSP or FB register outside BAR");
    }

    uint32_t fb_base = rx6600_read_reg(mmio, (uint32_t)fb_reg);
    if (fb_base == 0xFFFFFFFFu || !(fb_base & RX6600_FB_BASE_MASK)) {
        return rx6600_fail_probe("implausible FB base");
    }
    uint64_t mc = ((uint64_t)(fb_base & RX6600_FB_BASE_MASK) << 24) +
                  RX6600_STAGE_OFFSET;
    if ((mc >> 20) > 0xFFFFFFFFu) {
        return rx6600_fail_probe("staging address out of PSP range");
    }
    rx6600_log_value("stage mc address: ", mc);

    if (rx6600_psp_submit(mmio, b->mp0, mc, "staged kdb: ", &fw->kdb,
                          RX6600_PSP_BL_KDB) != 0 ||
        rx6600_psp_submit(mmio, b->mp0, mc, "staged spl: ", &fw->spl,
                          RX6600_PSP_BL_SPL) != 0 ||
        rx6600_psp_submit(mmio, b->mp0, mc, "staged sys: ", &fw->sys,
                          RX6600_PSP_BL_SYSDRV) != 0 ||
        rx6600_psp_submit(mmio, b->mp0, mc, "staged sos: ", &fw->sos,
                          RX6600_PSP_BL_SOSDRV) != 0) {
        return -1;
    }
    rx6600_api->sleep_ms(20);
    return rx6600_wait_sos(mmio, b->mp0);
}

static int rx6600_load_sos(volatile uint32_t *mmio, uint64_t size,
                           const struct rx6600_bases *b) {
    uint64_t sol_reg = (uint64_t)b->mp0 + RX6600_MP0_C2PMSG_81;
    if (sol_reg * 4 + 4 > size) {
        return rx6600_fail_probe("PSP register outside BAR");
    }
    uint32_t sol = rx6600_read_reg(mmio, (uint32_t)sol_reg);
    if (sol == 0xFFFFFFFFu) {
        return rx6600_fail_probe("PSP unreadable");
    }
    // A warm reboot can leave the secure OS up; it must not be loaded twice.
    if (sol != 0) {
        rx6600_log_string("[RX6600] sOS already running, load skipped\n");
        return 0;
    }

    const uint8_t *file;
    size_t len;
    struct rx6600_psp_fw fw;
    if (rx6600_fw_get(RX6600_SOS_FILE, &file, &len) != 0) {
        return rx6600_fail_probe("cannot get " RX6600_SOS_FILE);
    }
    if (rx6600_parse_sos(file, len, &fw) != 0) {
        return -1;
    }
    return rx6600_boot_psp(mmio, size, b, &fw);
}