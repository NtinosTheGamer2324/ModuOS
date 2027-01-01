// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c, after rx6600_sdma.c.
 *
 * Message-signalled interrupt handling for the RX 6600: OSSSYS interrupt ring
 * in system memory (mapped through the GART), one vector, SDMA trap
 * interrupts. MSI-X is used when the card exposes it, otherwise MSI.
 *
 * The ring layout and control flow follow Linux amdgpu (MIT licensed):
 *   navi10_ih.c, ih_v6_0.c   ring setup, overflow/wptr handling, irq enable
 *   amdgpu_ih.c              IV decode and process loop
 *   nbio_v2_3.c              NBIO interrupt control and doorbell range
 * Register offsets and field masks come from osssys_5_0_0_*, osssys_6_0_0_*
 * and nbio_2_3_*, selected by the IP versions read from the card.
 *
 * $/dev/gpu/ih reports the current state and register snapshot.
 */

#define RX6600_IH_RING_SIZE          (256u << 10)
#define RX6600_IH_RING_MASK          (RX6600_IH_RING_SIZE - 1u)
// Ring plus the 8 bytes holding the wptr/rptr writeback shadows.
#define RX6600_IH_RING_ALLOC         (RX6600_IH_RING_SIZE + 8u)
#define RX6600_IH_RING_PAGES \
    ((RX6600_IH_RING_ALLOC + 4095u) / 4096u)
#define RX6600_IH_IV_SIZE            32u
#define RX6600_IH_MAX_IVS            32u
#define RX6600_IH_MAX_PASSES         64u
#define RX6600_IH_REPORT_BYTES       4096u

#define RX6600_IH_RB_CNTL            0x0080u
#define RX6600_IH_RB_BASE            0x0081u
#define RX6600_IH_RB_BASE_HI         0x0082u
#define RX6600_IH_RB_RPTR            0x0083u
#define RX6600_IH_RB_WPTR            0x0084u
#define RX6600_IH_RB_WPTR_ADDR_HI    0x0085u
#define RX6600_IH_RB_WPTR_ADDR_LO    0x0086u
#define RX6600_IH_DOORBELL_RPTR      0x0087u
#define RX6600_IH_INT_FLOOD_CNTL     0x00D5u
#define RX6600_IH_STORM_CLIENT_LIST  0x00DAu
#define RX6600_IH_RETRY_INT_CAM_CNTL 0x00EFu
#define RX6600_IH_MSI_STORM_CTRL     0x00F1u
#define RX6600_IH_CHICKEN_GEN6       0x018Du

#define RX6600_IH_NBIO_INTERRUPT_CNTL  0x00F1u
#define RX6600_IH_NBIO_INTERRUPT_CNTL2 0x00F2u
#define RX6600_IH_NBIO_DOORBELL_RANGE  0x01D2u

#define RX6600_IH_RB_CNTL_RB_ENABLE          (1u << 0)
#define RX6600_IH_RB_CNTL_RB_GPU_TS_ENABLE   (1u << 7)
#define RX6600_IH_RB_CNTL_WPTR_WB            (1u << 8)
#define RX6600_IH_RB_CNTL_WPTR_OVERFLOW_EN   (1u << 16)
#define RX6600_IH_RB_CNTL_ENABLE_INTR        (1u << 17)
#define RX6600_IH_RB_CNTL_MC_SNOOP           (1u << 20)
#define RX6600_IH_RB_CNTL_RPTR_REARM         (1u << 21)
#define RX6600_IH_RB_CNTL_MC_SPACE_4         (4u << 28)
#define RX6600_IH_RB_CNTL_OVERFLOW_CLEAR     (1u << 31)
// Fields the driver owns; bit 7 (RB_GPU_TS_ENABLE) is handled separately.
#define RX6600_IH_RB_CNTL_OWNED              0xFF7FFF3Fu

#define RX6600_IH_WPTR_OVERFLOW              (1u << 0)

#define RX6600_IH_STORM_CLIENT18             (1u << 18)
#define RX6600_IH_FLOOD_ENABLE               (1u << 3)
#define RX6600_IH_MSI_STORM_DELAY_MASK       0x0FFFu
#define RX6600_IH_RETRY_CAM_ENABLE           (1u << 16)

#define RX6600_IH_NBIO_DUMMY_OVERRIDE        (1u << 0)
#define RX6600_IH_NBIO_REQ_NONSNOOP          (1u << 3)
#define RX6600_IH_NBIO_DOORBELL_SIZE_MASK    0x001F0000u

#define RX6600_IH_CLIENT_SDMA0               0x08u
#define RX6600_IH_CLIENT_SDMA1               0x09u
#define RX6600_IH_SRC_SDMA_TRAP              0xE0u

struct rx6600_ih_state {
    volatile int enabled;
    volatile int trap_ok;
    int gen6;
    int regs_ok;
    int msix_enabled;
    int msi_enabled;
    int gart_alloc;
    int gart_mapped;
    int msix_table_size;
    int registered;
    uint32_t osssys;
    uint32_t osssys_version;
    uint32_t mmhub;
    uint32_t mmhub_version;
    uint32_t nbio2;
    uint32_t nbio2_version;
    int completion_ready;
    sqrm_irq_completion_t trap_completion;
    uint32_t rptr;
    dma_buffer_t ring_buf;
    uint64_t ring_gpu;
    uint32_t ring_pages;
    volatile uint32_t *ring;
    volatile uint32_t *wptr_shadow;
    volatile uint32_t *rptr_shadow;
    uint32_t irq_count;
    uint32_t iv_count;
    uint32_t trap_count;
    uint32_t overflow_count;
    volatile uint32_t last_valid;
    volatile uint32_t last_client;
    volatile uint32_t last_src;
    volatile uint32_t last_ring;
    volatile uint32_t last_trap_client;
    volatile uint32_t last_trap_src;
};

static struct rx6600_ih_state rx6600_ih;

static uint32_t rx6600_ih_count(const volatile uint32_t *counter) {
    return __atomic_load_n(counter, __ATOMIC_ACQUIRE);
}

static uint32_t rx6600_ih_trap_sequence(void) {
    if (rx6600_ih.completion_ready) {
        return rx6600_api->irq_completion_snapshot(
            &rx6600_ih.trap_completion);
    }
    return __atomic_load_n(&rx6600_ih.trap_count, __ATOMIC_ACQUIRE);
}

static int rx6600_ih_enabled(void) {
    return rx6600_ih.enabled;
}

static int rx6600_ih_trap_ready(void) {
    return rx6600_ih.enabled && rx6600_ih.trap_ok &&
           rx6600_ih.completion_ready;
}

static int rx6600_ih_wait_trap(uint32_t sequence, uint64_t timeout_ms) {
    if (!rx6600_ih.completion_ready ||
        !rx6600_api->irq_completion_wait) {
        return -1;
    }
    return rx6600_api->irq_completion_wait(&rx6600_ih.trap_completion,
                                           sequence, timeout_ms);
}

static uint32_t rx6600_ih_read_reg(uint32_t reg) {
    return rx6600_sdma_read(rx6600_ih.osssys + reg);
}

static void rx6600_ih_write_reg(uint32_t reg, uint32_t value) {
    rx6600_sdma_write(rx6600_ih.osssys + reg, value);
}

static uint32_t rx6600_ih_nbio_read(uint32_t reg) {
    return rx6600_sdma_read(rx6600_ih.nbio2 + reg);
}

static void rx6600_ih_nbio_write(uint32_t reg, uint32_t value) {
    rx6600_sdma_write(rx6600_ih.nbio2 + reg, value);
}

static int rx6600_ih_version_supported(uint32_t version, int *gen6) {
    switch (version) {
    case 0x050000u:
    case 0x050001u:
    case 0x050002u:
    case 0x050003u:
    case 0x050200u:
    case 0x050201u:
        *gen6 = 0;
        return 1;
    case 0x060000u:
    case 0x060001u:
    case 0x060002u:
        *gen6 = 1;
        return 1;
    default:
        return 0;
    }
}

static int rx6600_ih_nbio_supported(uint32_t version) {
    return version == 0x020101u || (version >> 8) == 0x0203u ||
           (version >> 8) == 0x0303u;
}

static void rx6600_ih_disable_hw(void) {
    if (!rx6600_ih.regs_ok) {
        return;
    }
    uint32_t cntl = rx6600_ih_read_reg(RX6600_IH_RB_CNTL);
    cntl &= ~(RX6600_IH_RB_CNTL_RB_ENABLE |
              RX6600_IH_RB_CNTL_ENABLE_INTR |
              RX6600_IH_RB_CNTL_OVERFLOW_CLEAR);
    rx6600_ih_write_reg(RX6600_IH_RB_CNTL, cntl);
    rx6600_ih_write_reg(RX6600_IH_RB_RPTR, 0);
    rx6600_ih_write_reg(RX6600_IH_RB_WPTR, 0);
    (void)rx6600_ih_read_reg(RX6600_IH_RB_RPTR);
}

// Reads the wptr shadow, falling back to the register and handling overflow
// the same way navi10_ih_get_wptr / ih_v6_0_get_wptr do.
static uint32_t rx6600_ih_get_wptr(void) {
    uint32_t wptr = *rx6600_ih.wptr_shadow;
    uint32_t raw = rx6600_ih_read_reg(RX6600_IH_RB_WPTR);
    if (wptr == 0 && raw != 0) {
        wptr = raw;
    }
    if (!(wptr & RX6600_IH_WPTR_OVERFLOW) &&
        !(raw & RX6600_IH_WPTR_OVERFLOW) &&
        raw != 0) {
        wptr = raw;
    }
    if (!(wptr & RX6600_IH_WPTR_OVERFLOW)) {
        return wptr & RX6600_IH_RING_MASK;
    }
    wptr &= ~RX6600_IH_WPTR_OVERFLOW;
    rx6600_ih.rptr =
        (wptr + RX6600_IH_IV_SIZE) & RX6600_IH_RING_MASK;
    __atomic_fetch_add(&rx6600_ih.overflow_count, 1u, __ATOMIC_RELAXED);
    uint32_t cntl = rx6600_ih_read_reg(RX6600_IH_RB_CNTL);
    cntl |= RX6600_IH_RB_CNTL_OVERFLOW_CLEAR;
    rx6600_ih_write_reg(RX6600_IH_RB_CNTL, cntl);
    cntl &= ~RX6600_IH_RB_CNTL_OVERFLOW_CLEAR;
    rx6600_ih_write_reg(RX6600_IH_RB_CNTL, cntl);
    return wptr & RX6600_IH_RING_MASK;
}

static void rx6600_ih_handle_iv(void) {
    uint32_t dw0 = rx6600_ih.ring[rx6600_ih.rptr >> 2];
    uint32_t client = dw0 & 0xFFu;
    uint32_t src = (dw0 >> 8) & 0xFFu;
    uint32_t ring = (dw0 >> 16) & 0xFFu;

    rx6600_ih.last_client = client;
    rx6600_ih.last_src = src;
    rx6600_ih.last_ring = ring;
    rx6600_ih.last_valid = 1;
    if ((client == RX6600_IH_CLIENT_SDMA0 ||
         client == RX6600_IH_CLIENT_SDMA1) &&
        src == RX6600_IH_SRC_SDMA_TRAP) {
        rx6600_ih.last_trap_client = client;
        rx6600_ih.last_trap_src = src;
        __atomic_fetch_add(&rx6600_ih.trap_count, 1u, __ATOMIC_RELEASE);
        if (rx6600_ih.completion_ready) {
            rx6600_api->irq_completion_signal(&rx6600_ih.trap_completion);
        }
    }
    __atomic_fetch_add(&rx6600_ih.iv_count, 1u, __ATOMIC_RELAXED);
    rx6600_ih.rptr =
        (rx6600_ih.rptr + RX6600_IH_IV_SIZE) & RX6600_IH_RING_MASK;
}

static void rx6600_ih_handler(void *ctx) {
    (void)ctx;
    if (!rx6600_ih.enabled || !rx6600_ih.ring) {
        return;
    }
    __atomic_fetch_add(&rx6600_ih.irq_count, 1u, __ATOMIC_RELAXED);
    uint32_t wptr = rx6600_ih_get_wptr();
    for (uint32_t pass = 0; pass < RX6600_IH_MAX_PASSES; pass++) {
        __asm__ volatile("lfence" ::: "memory");
        uint32_t count = RX6600_IH_MAX_IVS;
        while (rx6600_ih.rptr != wptr && count--) {
            rx6600_ih_handle_iv();
        }
        __asm__ volatile("mfence" ::: "memory");
        // Writing rptr rearms the interrupt (RPTR_REARM).
        rx6600_ih_write_reg(RX6600_IH_RB_RPTR, rx6600_ih.rptr);
        wptr = rx6600_ih_get_wptr();
        if (wptr == rx6600_ih.rptr) {
            break;
        }
    }
}

// ---- report -----------------------------------------------------------------

struct rx6600_ih_report {
    char *text;
    uint32_t len;
};

static void rx6600_ih_rep_str(struct rx6600_ih_report *r, const char *s) {
    while (*s && r->len < RX6600_IH_REPORT_BYTES - 1u) {
        r->text[r->len++] = *s++;
    }
    r->text[r->len] = '\0';
}

static void rx6600_ih_rep_num(struct rx6600_ih_report *r, const char *label,
                              uint64_t value, const char *unit) {
    char digits[24];
    int pos = 23;
    digits[pos] = '\0';
    do {
        digits[--pos] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    rx6600_ih_rep_str(r, label);
    rx6600_ih_rep_str(r, &digits[pos]);
    rx6600_ih_rep_str(r, unit);
}

static void rx6600_ih_rep_hex(struct rx6600_ih_report *r, const char *label,
                              uint32_t value, const char *tail) {
    char text[11];
    text[0] = '0';
    text[1] = 'x';
    for (int i = 0; i < 8; i++) {
        uint32_t nibble = (value >> (28 - i * 4)) & 0xFu;
        text[2 + i] =
            (char)(nibble < 10u ? '0' + nibble : 'A' + nibble - 10u);
    }
    text[10] = '\0';
    rx6600_ih_rep_str(r, label);
    rx6600_ih_rep_str(r, text);
    rx6600_ih_rep_str(r, tail);
}

static void rx6600_ih_rep_hex64(struct rx6600_ih_report *r, const char *label,
                                uint64_t value, const char *tail) {
    char text[19];
    text[0] = '0';
    text[1] = 'x';
    for (int i = 0; i < 16; i++) {
        uint32_t nibble = (uint32_t)((value >> (60 - i * 4)) & 0xFu);
        text[2 + i] =
            (char)(nibble < 10u ? '0' + nibble : 'A' + nibble - 10u);
    }
    text[18] = '\0';
    rx6600_ih_rep_str(r, label);
    rx6600_ih_rep_str(r, text);
    rx6600_ih_rep_str(r, tail);
}

static void rx6600_ih_build_report(struct rx6600_ih_report *r) {
    struct rx6600_ih_state *ih = &rx6600_ih;
    rx6600_ih_rep_str(r, "ih: ");
    rx6600_ih_rep_str(r, ih->enabled ? "enabled" : "disabled");
    rx6600_ih_rep_str(r, ", trap self-test ");
    rx6600_ih_rep_str(r, ih->trap_ok ? "passed" : "not passed");
    rx6600_ih_rep_str(r, ", ");
    rx6600_ih_rep_str(r, ih->gen6 ? "IH 6.x" : "IH 5.x");
    rx6600_ih_rep_str(r, "\n");
    rx6600_ih_rep_str(r, "irq completion wait: ");
    rx6600_ih_rep_str(r, ih->completion_ready ? "available\n" : "unavailable\n");
    rx6600_ih_rep_hex(r, "osssys base: ", ih->osssys, "\n");
    rx6600_ih_rep_hex(r, "osssys version: ", ih->osssys_version, "\n");
    rx6600_ih_rep_hex(r, "mmhub base: ", ih->mmhub, "\n");
    rx6600_ih_rep_hex(r, "mmhub version: ", ih->mmhub_version, "\n");
    rx6600_ih_rep_hex(r, "nbio2 base: ", ih->nbio2, "\n");
    rx6600_ih_rep_hex(r, "nbio2 version: ", ih->nbio2_version, "\n");
    rx6600_ih_rep_num(r, "msix table entries: ",
                      (uint64_t)(uint32_t)ih->msix_table_size, "\n");
    rx6600_ih_rep_str(r, "msix enabled: ");
    rx6600_ih_rep_str(r, ih->msix_enabled ? "1\n" : "0\n");
    rx6600_ih_rep_str(r, "msi enabled: ");
    rx6600_ih_rep_str(r, ih->msi_enabled ? "1\n" : "0\n");
    rx6600_ih_rep_hex64(r, "ring gpu: ", ih->ring_gpu, "\n");
    rx6600_ih_rep_hex64(r, "ring phys: ", ih->ring_buf.phys, "\n");
    rx6600_ih_rep_num(r, "ring pages: ", ih->ring_pages, "\n");
    if (ih->wptr_shadow) {
        rx6600_ih_rep_hex(r, "wptr shadow: ", *ih->wptr_shadow, "\n");
        rx6600_ih_rep_hex(r, "rptr shadow: ", *ih->rptr_shadow, "\n");
        rx6600_ih_rep_hex(r, "ring rptr dw0: ",
                          ih->ring[ih->rptr >> 2], "\n");
    } else {
        rx6600_ih_rep_str(r, "wptr shadow: none\n");
        rx6600_ih_rep_str(r, "rptr shadow: none\n");
    }
    rx6600_ih_rep_num(r, "irq count: ", rx6600_ih_count(&ih->irq_count),
                      "\n");
    rx6600_ih_rep_num(r, "iv count: ", rx6600_ih_count(&ih->iv_count),
                      "\n");
    rx6600_ih_rep_num(r, "trap count: ", rx6600_ih_count(&ih->trap_count),
                      "\n");
    rx6600_ih_rep_num(r, "overflow count: ",
                      rx6600_ih_count(&ih->overflow_count), "\n");
    if (ih->last_valid) {
        rx6600_ih_rep_hex(r, "last iv client: ", ih->last_client, "\n");
        rx6600_ih_rep_hex(r, "last iv source: ", ih->last_src, "\n");
        rx6600_ih_rep_hex(r, "last iv ring: ", ih->last_ring, "\n");
    } else {
        rx6600_ih_rep_str(r, "last iv: none\n");
    }
    rx6600_ih_rep_hex(r, "last trap client: ", ih->last_trap_client, "\n");
    rx6600_ih_rep_hex(r, "last trap source: ", ih->last_trap_src, "\n");
    if (ih->regs_ok) {
        rx6600_ih_rep_hex(r, "IH_RB_CNTL: ",
                          rx6600_ih_read_reg(RX6600_IH_RB_CNTL), "\n");
        rx6600_ih_rep_hex(r, "IH_RB_BASE: ",
                          rx6600_ih_read_reg(RX6600_IH_RB_BASE), "\n");
        rx6600_ih_rep_hex(r, "IH_RB_BASE_HI: ",
                          rx6600_ih_read_reg(RX6600_IH_RB_BASE_HI), "\n");
        rx6600_ih_rep_hex(r, "IH_RB_RPTR: ",
                          rx6600_ih_read_reg(RX6600_IH_RB_RPTR), "\n");
        rx6600_ih_rep_hex(r, "IH_RB_WPTR: ",
                          rx6600_ih_read_reg(RX6600_IH_RB_WPTR), "\n");
        rx6600_ih_rep_hex(r, "IH_RB_WPTR_ADDR_LO: ",
                          rx6600_ih_read_reg(RX6600_IH_RB_WPTR_ADDR_LO),
                          "\n");
        rx6600_ih_rep_hex(r, "IH_RB_WPTR_ADDR_HI: ",
                          rx6600_ih_read_reg(RX6600_IH_RB_WPTR_ADDR_HI),
                          "\n");
        rx6600_ih_rep_hex(r, "IH_DOORBELL_RPTR: ",
                          rx6600_ih_read_reg(RX6600_IH_DOORBELL_RPTR), "\n");
        rx6600_ih_rep_hex(r, "NBIO_INTERRUPT_CNTL: ",
                          rx6600_ih_nbio_read(RX6600_IH_NBIO_INTERRUPT_CNTL),
                          "\n");
        rx6600_ih_rep_hex(r, "NBIO_INTERRUPT_CNTL2: ",
                          rx6600_ih_nbio_read(RX6600_IH_NBIO_INTERRUPT_CNTL2),
                          "\n");
        rx6600_ih_rep_hex(r, "NBIO_IH_DOORBELL_RANGE: ",
                          rx6600_ih_nbio_read(RX6600_IH_NBIO_DOORBELL_RANGE),
                          "\n");
    }
}

static void rx6600_ih_log_summary(void) {
    rx6600_log_value("ih enabled: ", rx6600_ih.enabled ? 1u : 0u);
    rx6600_log_value("ih trap ready: ", rx6600_ih.trap_ok ? 1u : 0u);
    rx6600_log_value("ih irq count: ",
                     rx6600_ih_count(&rx6600_ih.irq_count));
    rx6600_log_value("ih iv count: ",
                     rx6600_ih_count(&rx6600_ih.iv_count));
    rx6600_log_value("ih trap count: ",
                     rx6600_ih_count(&rx6600_ih.trap_count));
    rx6600_log_value("ih overflow count: ",
                     rx6600_ih_count(&rx6600_ih.overflow_count));
}

// ---- DevFS ------------------------------------------------------------------

struct rx6600_ih_file {
    int done;
    uint32_t pos;
    uint32_t len;
    char text[RX6600_IH_REPORT_BYTES];
};

static void *rx6600_ih_open(void *ctx, int flags) {
    (void)ctx;
    (void)flags;
    struct rx6600_ih_file *f = rx6600_api->kmalloc(sizeof(*f));
    if (f) {
        f->done = 0;
        f->pos = 0;
        f->len = 0;
    }
    return f;
}

static ssize_t rx6600_ih_read(void *ctx, void *buf, size_t count) {
    struct rx6600_ih_file *f = ctx;
    if (!f || !buf) {
        return -1;
    }
    if (!f->done) {
        struct rx6600_ih_report r = {f->text, 0};
        f->text[0] = '\0';
        rx6600_ih_build_report(&r);
        rx6600_log_string("[RX6600] ih report:\n");
        rx6600_log_string(f->text);
        f->len = r.len;
        f->done = 1;
    }
    size_t left = f->len - f->pos;
    if (count > left) {
        count = left;
    }
    for (size_t i = 0; i < count; i++) {
        ((char *)buf)[i] = f->text[f->pos + i];
    }
    f->pos += (uint32_t)count;
    return (ssize_t)count;
}

static int rx6600_ih_close(void *ctx) {
    if (ctx) {
        rx6600_api->kfree(ctx);
    }
    return 0;
}

static const devfs_device_ops_t rx6600_ih_ops = {
    .name  = "ih",
    .open  = rx6600_ih_open,
    .read  = rx6600_ih_read,
    .close = rx6600_ih_close,
};

// ---- setup and self-test -----------------------------------------------------

static void rx6600_ih_fail(const char *reason) {
    rx6600_log_string("[RX6600] IH: ");
    rx6600_log_string(reason);
    rx6600_log_string("\n");
}

static void rx6600_ih_cleanup_ring(void) {
    if (rx6600_ih.gart_alloc) {
        if (amd_gart_free(rx6600_ih.ring_gpu, rx6600_ih.ring_pages) != 0) {
            // The PTE clear did not reach the GPU, so the buffer stays alive.
            rx6600_log_string("[RX6600] IH: GART cleanup flush failed, "
                              "ring kept\n");
            return;
        }
        rx6600_ih.gart_alloc = 0;
        rx6600_ih.gart_mapped = 0;
    }
    if (rx6600_ih.ring_buf.virt) {
        rx6600_api->dma_free(&rx6600_ih.ring_buf);
    }
    rx6600_ih.ring_buf.virt = NULL;
    rx6600_ih.ring_buf.phys = 0;
    rx6600_ih.ring_buf.size = 0;
    rx6600_ih.ring = NULL;
    rx6600_ih.wptr_shadow = NULL;
    rx6600_ih.rptr_shadow = NULL;
    rx6600_ih.ring_gpu = 0;
    rx6600_ih.ring_pages = 0;
}

static void rx6600_ih_selftest(void) {
    if (!rx6600_ih.enabled) {
        return;
    }
    if (rx6600_sdma_lock() != 0) {
        rx6600_log_string("[RX6600] IH trap self-test FAILED: SDMA busy\n");
        return;
    }
    rx6600_ih.trap_ok = 0;
    uint32_t before = rx6600_ih_trap_sequence();
    uint32_t seq = rx6600_sdma_kick();
    int rc = rx6600_sdma_wait(seq);
    int trap = 0;
    if (rc == 0) {
        for (uint32_t i = 0; i < 100u; i++) {
            if (rx6600_ih_trap_sequence() != before) {
                trap = 1;
                break;
            }
            rx6600_api->sleep_ms(1);
        }
    }
    rx6600_sdma_unlock();
    if (rc == 0 && trap) {
        rx6600_ih.trap_ok = 1;
        rx6600_log_string("[RX6600] IH trap self-test PASSED\n");
    } else {
        rx6600_log_string("[RX6600] IH trap self-test FAILED\n");
        if (rc != 0) {
            rx6600_log_string("[RX6600] IH: SDMA fence wait timed out\n");
        } else {
            rx6600_log_string("[RX6600] IH: no trap interrupt received\n");
        }
    }
    rx6600_ih_log_summary();
}

static void rx6600_ih_init(void) {
    struct rx6600_ih_state *ih = &rx6600_ih;
    pci_device_t *dev = NULL;
    int gen6 = 0;
    int table = 0;
    int use_msix = 0;

    ih->osssys = rx6600_sdma.osssys;
    ih->osssys_version = rx6600_sdma.osssys_version;
    ih->mmhub = rx6600_sdma.mmhub;
    ih->mmhub_version = rx6600_sdma.mmhub_version;
    ih->nbio2 = rx6600_sdma.nbio2;
    ih->nbio2_version = rx6600_sdma.nbio2_version;
    ih->enabled = 0;
    ih->trap_ok = 0;
    ih->regs_ok = 0;
    ih->msix_enabled = 0;
    ih->msi_enabled = 0;
    ih->gart_alloc = 0;
    ih->gart_mapped = 0;
    ih->completion_ready = 0;
    ih->msix_table_size = 0;
    ih->ring = NULL;
    ih->wptr_shadow = NULL;
    ih->rptr_shadow = NULL;
    ih->rptr = 0;
    ih->ring_buf.virt = NULL;
    ih->ring_buf.phys = 0;
    ih->ring_buf.size = 0;
    if (rx6600_api->sdk_version >= SQRM_SDK_VERSION_MAKE(2, 3) &&
        rx6600_api->irq_completion_init &&
        rx6600_api->irq_completion_snapshot &&
        rx6600_api->irq_completion_signal &&
        rx6600_api->irq_completion_wait) {
        rx6600_api->irq_completion_init(&ih->trap_completion);
        ih->completion_ready = 1;
    }

    if (!rx6600_sdma_mmio || !rx6600_sdma.gart_ready || !amd_gart.ready ||
        !rx6600_sdma.gart_dummy.phys) {
        rx6600_ih_fail("GART not ready");
        goto fail;
    }
    dev = rx6600_find_device();
    if (!dev) {
        rx6600_ih_fail("PCI device not found");
        goto fail;
    }
    if (rx6600_api->pci_msix_table_size) {
        table = rx6600_api->pci_msix_table_size(dev);
        if (table < 0) {
            table = 0;
        }
        ih->msix_table_size = table;
    }
    if (!rx6600_ih_version_supported(ih->osssys_version, &gen6)) {
        rx6600_log_value("ih osssys version: ", ih->osssys_version);
        rx6600_ih_fail("unsupported OSSSYS version");
        goto fail;
    }
    ih->gen6 = gen6;
    if (!ih->osssys || !ih->nbio2 ||
        !rx6600_ih_nbio_supported(ih->nbio2_version)) {
        rx6600_log_value("ih nbio2 version: ", ih->nbio2_version);
        rx6600_ih_fail("NBIO base or version unavailable");
        goto fail;
    }
    if (((uint64_t)ih->osssys + RX6600_IH_CHICKEN_GEN6 + 1u) * 4u >
        rx6600_sdma_mmio_size) {
        rx6600_ih_fail("OSSSYS base out of MMIO range");
        goto fail;
    }
    if (((uint64_t)ih->nbio2 + RX6600_IH_NBIO_DOORBELL_RANGE + 1u) * 4u >
        rx6600_sdma_mmio_size) {
        rx6600_ih_fail("NBIO base out of MMIO range");
        goto fail;
    }

    // The RX 6600 exposes only MSI, so MSI-X is optional; either way the
    // interrupt must be message-signalled.
    use_msix = table > 0 && rx6600_api->pci_msix_enable &&
               rx6600_api->pci_msix_set_handler &&
               rx6600_api->pci_msix_disable;
    int use_msi = !use_msix && rx6600_api->pci_msi_enable &&
                  rx6600_api->pci_msi_disable;
    if (!use_msix && !use_msi) {
        rx6600_ih_fail(table > 0 ? "MSI/MSI-X kernel API unavailable"
                                 : "no MSI-X table and MSI unavailable");
        goto fail;
    }

    uint32_t cntl = rx6600_ih_read_reg(RX6600_IH_RB_CNTL);
    if (cntl == 0xFFFFFFFFu) {
        rx6600_ih_fail("OSSSYS registers unreadable");
        goto fail;
    }
    if (rx6600_ih_nbio_read(RX6600_IH_NBIO_INTERRUPT_CNTL) == 0xFFFFFFFFu) {
        rx6600_ih_fail("NBIO registers unreadable");
        goto fail;
    }
    ih->regs_ok = 1;
    cntl &= ~(RX6600_IH_RB_CNTL_RB_ENABLE |
              RX6600_IH_RB_CNTL_ENABLE_INTR |
              RX6600_IH_RB_CNTL_OVERFLOW_CLEAR);
    rx6600_ih_write_reg(RX6600_IH_RB_CNTL, cntl);
    rx6600_ih_write_reg(RX6600_IH_RB_RPTR, 0);
    rx6600_ih_write_reg(RX6600_IH_RB_WPTR, 0);
    (void)rx6600_ih_read_reg(RX6600_IH_RB_RPTR);

    dma_buffer_t *buf = &ih->ring_buf;
    if (rx6600_sdma_dma_alloc(buf, RX6600_IH_RING_ALLOC) != 0 ||
        !buf->virt || buf->size < RX6600_IH_RING_ALLOC) {
        rx6600_ih_fail("ring allocation failed");
        goto fail;
    }
    volatile uint32_t *ring = buf->virt;
    for (uint32_t i = 0; i < RX6600_IH_RING_ALLOC / 4u; i++) {
        ring[i] = 0;
    }
    ih->ring = ring;
    ih->wptr_shadow = ring + RX6600_IH_RING_SIZE / 4u;
    ih->rptr_shadow = ih->wptr_shadow + 1;

    uint32_t pages = RX6600_IH_RING_PAGES;
    uint64_t gpu = amd_gart_alloc(pages);
    if (!gpu) {
        rx6600_ih_fail("no GART space for ring");
        goto fail;
    }
    ih->ring_gpu = gpu;
    ih->ring_pages = pages;
    ih->gart_alloc = 1;
    if (amd_gart_map(gpu, buf->phys, pages) != 0) {
        rx6600_ih_fail("GART map failed");
        goto fail;
    }
    ih->gart_mapped = 1;
    if (amd_gart_flush() != 0) {
        amd_gart_log_fault();
        rx6600_ih_fail("GART flush failed");
        goto fail;
    }
    rx6600_log_value("ih ring phys: ", buf->phys);
    rx6600_log_value("ih ring gpu: ", gpu);

    rx6600_ih_write_reg(RX6600_IH_RB_BASE, (uint32_t)(gpu >> 8));
    rx6600_ih_write_reg(RX6600_IH_RB_BASE_HI,
                        (uint32_t)((gpu >> 40) & 0xFFu));
    cntl = rx6600_ih_read_reg(RX6600_IH_RB_CNTL);
    cntl &= ~(RX6600_IH_RB_CNTL_OWNED |
              RX6600_IH_RB_CNTL_RB_GPU_TS_ENABLE);
    uint32_t rb_size = rx6600_sdma_log2(RX6600_IH_RING_SIZE / 4u);
    cntl |= (rb_size << 1) |
            RX6600_IH_RB_CNTL_WPTR_WB |
            RX6600_IH_RB_CNTL_WPTR_OVERFLOW_EN |
            RX6600_IH_RB_CNTL_MC_SNOOP |
            RX6600_IH_RB_CNTL_RPTR_REARM |
            RX6600_IH_RB_CNTL_MC_SPACE_4 |
            RX6600_IH_RB_CNTL_OVERFLOW_CLEAR;
    rx6600_ih_write_reg(RX6600_IH_RB_CNTL, cntl);
    uint64_t wptr_addr = gpu + RX6600_IH_RING_SIZE;
    rx6600_ih_write_reg(RX6600_IH_RB_WPTR_ADDR_LO,
                        (uint32_t)(wptr_addr & 0xFFFFFFFCu));
    rx6600_ih_write_reg(RX6600_IH_RB_WPTR_ADDR_HI,
                        (uint32_t)((wptr_addr >> 32) & 0xFFFFu));
    rx6600_ih_write_reg(RX6600_IH_RB_WPTR, 0);
    rx6600_ih_write_reg(RX6600_IH_RB_RPTR, 0);
    rx6600_ih_write_reg(RX6600_IH_DOORBELL_RPTR, 0);

    rx6600_ih_nbio_write(RX6600_IH_NBIO_INTERRUPT_CNTL2,
                         (uint32_t)(rx6600_sdma.gart_dummy.phys >> 8));
    uint32_t nbio_cntl = rx6600_ih_nbio_read(RX6600_IH_NBIO_INTERRUPT_CNTL);
    nbio_cntl &= ~(RX6600_IH_NBIO_DUMMY_OVERRIDE |
                   RX6600_IH_NBIO_REQ_NONSNOOP);
    rx6600_ih_nbio_write(RX6600_IH_NBIO_INTERRUPT_CNTL, nbio_cntl);
    uint32_t range = rx6600_ih_nbio_read(RX6600_IH_NBIO_DOORBELL_RANGE);
    range &= ~RX6600_IH_NBIO_DOORBELL_SIZE_MASK;
    rx6600_ih_nbio_write(RX6600_IH_NBIO_DOORBELL_RANGE, range);

    if (gen6) {
        uint32_t v = rx6600_ih_read_reg(RX6600_IH_STORM_CLIENT_LIST);
        rx6600_ih_write_reg(RX6600_IH_STORM_CLIENT_LIST,
                            v | RX6600_IH_STORM_CLIENT18);
        v = rx6600_ih_read_reg(RX6600_IH_INT_FLOOD_CNTL);
        rx6600_ih_write_reg(RX6600_IH_INT_FLOOD_CNTL,
                            v | RX6600_IH_FLOOD_ENABLE);
        v = rx6600_ih_read_reg(RX6600_IH_MSI_STORM_CTRL);
        v = (v & ~RX6600_IH_MSI_STORM_DELAY_MASK) | 3u;
        rx6600_ih_write_reg(RX6600_IH_MSI_STORM_CTRL, v);
        v = rx6600_ih_read_reg(RX6600_IH_RETRY_INT_CAM_CNTL);
        rx6600_ih_write_reg(RX6600_IH_RETRY_INT_CAM_CNTL,
                            v & ~RX6600_IH_RETRY_CAM_ENABLE);
    }

    if (use_msix) {
        if (rx6600_api->pci_msix_enable(dev, 1) != 0) {
            rx6600_ih_fail("MSI-X enable failed");
            goto fail;
        }
        ih->msix_enabled = 1;
        if (rx6600_api->pci_msix_set_handler(dev, 0, rx6600_ih_handler,
                                             NULL) != 0) {
            rx6600_ih_fail("MSI-X handler setup failed");
            goto fail;
        }
    } else {
        if (rx6600_api->pci_msi_enable(dev, rx6600_ih_handler, NULL) != 0) {
            rx6600_ih_fail("MSI enable failed");
            goto fail;
        }
        ih->msi_enabled = 1;
    }

    cntl = rx6600_ih_read_reg(RX6600_IH_RB_CNTL);
    if (!gen6) {
        cntl |= RX6600_IH_RB_CNTL_RB_GPU_TS_ENABLE;
    }
    cntl |= RX6600_IH_RB_CNTL_RB_ENABLE;
    // Toggle OVERFLOW_CLEAR 0 -> 1 -> 0 to clear stale overflow state.
    cntl &= ~RX6600_IH_RB_CNTL_OVERFLOW_CLEAR;
    rx6600_ih_write_reg(RX6600_IH_RB_CNTL, cntl);
    cntl |= RX6600_IH_RB_CNTL_OVERFLOW_CLEAR;
    rx6600_ih_write_reg(RX6600_IH_RB_CNTL, cntl);
    cntl &= ~RX6600_IH_RB_CNTL_OVERFLOW_CLEAR;
    cntl |= RX6600_IH_RB_CNTL_ENABLE_INTR;
    ih->enabled = 1;
    rx6600_sdma_mfence();
    rx6600_ih_write_reg(RX6600_IH_RB_CNTL, cntl);
    uint32_t verify = rx6600_ih_read_reg(RX6600_IH_RB_CNTL);
    if ((verify & (RX6600_IH_RB_CNTL_RB_ENABLE |
                   RX6600_IH_RB_CNTL_ENABLE_INTR)) !=
        (RX6600_IH_RB_CNTL_RB_ENABLE |
         RX6600_IH_RB_CNTL_ENABLE_INTR)) {
        rx6600_ih_fail("IH enable not acknowledged");
        goto fail;
    }

    rx6600_log_value("ih osssys base: ", ih->osssys);
    rx6600_log_value("ih osssys version: ", ih->osssys_version);
    rx6600_log_value("ih nbio2 version: ", ih->nbio2_version);
    rx6600_log_value("ih msix entries: ", (uint64_t)(uint32_t)table);
    rx6600_log_string(use_msix ? "[RX6600] IH enabled, MSI-X vector 0\n"
                               : "[RX6600] IH enabled, MSI\n");
    rx6600_ih_selftest();
    goto done;

fail:
    ih->enabled = 0;
    ih->trap_ok = 0;
    if (dev && ih->msix_enabled) {
        rx6600_api->pci_msix_disable(dev);
        ih->msix_enabled = 0;
    }
    if (dev && ih->msi_enabled) {
        rx6600_api->pci_msi_disable(dev);
        ih->msi_enabled = 0;
    }
    rx6600_ih_disable_hw();
    rx6600_ih_cleanup_ring();
done:
    if (rx6600_api->devfs_register_path && !ih->registered) {
        if (rx6600_api->devfs_register_path("gpu/ih", &rx6600_ih_ops,
                                            NULL) == 0) {
            ih->registered = 1;
            rx6600_log_string("[RX6600] ih: $/dev/gpu/ih ready\n");
        } else {
            rx6600_log_string("[RX6600] ih: $/dev/gpu/ih registration "
                              "failed\n");
        }
    }
}
