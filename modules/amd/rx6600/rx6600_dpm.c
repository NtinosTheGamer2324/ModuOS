// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c, after rx6600_framebuffer.c.
 *
 * Temperature and clock readout, and DPM switched on one clock at a time.
 *
 *   cat $/dev/gpu/sensors    reads the SMU metrics table. Changes nothing.
 *   cat $/dev/gpu/dpm_step   turns on DPM for the NEXT clock, then times the
 *                            blits. Order: SOCCLK, GFXCLK, FCLK.
 *   cat $/dev/gpu/dpm_mem    memory clock (UCLK), in separate stages, one per
 *                            read, because the first try took the machine
 *                            down (black screen, reset). Each read does ONE
 *                            stage and says which one it is. A stage that
 *                            resets the PC is the one that did it.
 *                              1 probe    changes nothing, shows whether the
 *                                         memory was trained at boot
 *                              2 enable   UCLK DPM on, nothing else, no VRAM
 *                                         access from the CPU afterwards
 *                              3 pin      memory clock held at the top level
 *                              4 check    blit timings and sensors
 *                              5 scaling  memory voltage scaling, if offered
 *
 * Both reports are also written to COM1, so they are in $/dev/serial1.
 * Nothing is enabled at boot. The SMU keeps its features across a warm
 * reboot, so only a full power-off returns to the state without DPM.
 *
 * Follows these Linux amdgpu files (all MIT licensed):
 *   smu11_driver_if_sienna_cichlid.h  SmuMetrics_t, SmuMetrics_V2_t, PPCLK_e
 *   sienna_cichlid_ppt.c              metrics version by SMU firmware
 *   smu_cmn.c                         table transfer, feature enable
 *   smu_v11_0.c                       DPM level queries, frequency limits
 *   dcn30_clk_mgr.c                   memory clock held at maximum while the
 *                                     display cannot take part in switching
 * Clock frequencies, levels and features all come from the card.
 */

#define RX6600_SMU_MSG_ENABLE_LOW       0x08u
#define RX6600_SMU_MSG_TABLE_TO_DRAM    0x12u
#define RX6600_SMU_MSG_HARD_MIN         0x1Bu
#define RX6600_SMU_MSG_DPM_BY_INDEX     0x1Fu
#define RX6600_SMU_TABLE_METRICS        5u
#define RX6600_SMU_DPM_COUNT_INDEX      0xFFu

#define RX6600_PPCLK_GFXCLK             0u
#define RX6600_PPCLK_SOCCLK             1u
#define RX6600_PPCLK_UCLK               2u
#define RX6600_PPCLK_FCLK               3u

// Feature bits, all in the low dword.
#define RX6600_FEAT_GFXCLK              (1u << 1)
#define RX6600_FEAT_UCLK                (1u << 3)
#define RX6600_FEAT_FCLK                (1u << 4)
#define RX6600_FEAT_SOCCLK              (1u << 5)
#define RX6600_FEAT_MEM_SCALING         ((1u << 10) | (1u << 11))
// High dword: fan control and thermal protection.
#define RX6600_FEAT_HIGH_COOLING        0x3u

// Byte offsets in the metrics table. Every version shares the first 96 bytes.
#define RX6600_METRICS_BYTES            128u
#define RX6600_MET_CURRCLK              0u      // u32 per PPCLK
#define RX6600_MET_GFXCLK_AVG           54u
#define RX6600_MET_UCLK_AVG             62u
#define RX6600_MET_GFX_ACTIVITY         64u
#define RX6600_MET_UCLK_ACTIVITY        66u
#define RX6600_MET_POWER                72u
#define RX6600_MET_TEMP_EDGE            74u
#define RX6600_MET_TEMP_HOTSPOT         76u
#define RX6600_MET_TEMP_MEM             78u
#define RX6600_MET_TEMP_VRGFX           80u
#define RX6600_MET_FAN_RPM_V1           102u
#define RX6600_MET_FAN_RPM_V2           122u

#define RX6600_DPM_REPORT_BYTES         4096u
#define RX6600_DPM_BENCH_ROWS           128u
#define RX6600_DPM_BENCH_WINDOW         512u
#define RX6600_DPM_BENCH_US             100000u
#define RX6600_DPM_CPU_ROUNDS           4u

struct rx6600_dpm_step {
    const char *name;
    uint32_t ppclk;
    uint32_t primary;       // the feature that is the DPM itself
    uint32_t extra;         // enabled with it if the card's pptable has them
};

// The memory clock is not in this table: it has its own staged node, dpm_mem.
static const struct rx6600_dpm_step rx6600_dpm_steps[] = {
    {"SOCCLK", RX6600_PPCLK_SOCCLK, RX6600_FEAT_SOCCLK, 0},
    {"GFXCLK", RX6600_PPCLK_GFXCLK, RX6600_FEAT_GFXCLK, 0},
    {"FCLK",   RX6600_PPCLK_FCLK,   RX6600_FEAT_FCLK,   0},
};
#define RX6600_DPM_STEPS \
    (sizeof(rx6600_dpm_steps) / sizeof(rx6600_dpm_steps[0]))

struct rx6600_report {
    char *text;
    uint32_t len;
};

static struct {
    volatile uint32_t *mmio;
    uint32_t mp1;
    uint32_t hubp_cntl;         // absolute index for pipe 0
    uint64_t mmio_size;
    int metrics_v2;
    uint64_t tsc_per_us;
    framebuffer_t bench_fb;     // off screen, in VRAM
    uint32_t *bench_src;        // NULL: no benchmark
    volatile int busy;
    // Memory clock stages already done on this boot (see dpm_mem).
    int mem_probed;
    int mem_pinned;
    int mem_checked;
} rx6600_dpm;

// ---- report text ------------------------------------------------------------

static void rx6600_rep_str(struct rx6600_report *r, const char *s) {
    while (*s && r->len < RX6600_DPM_REPORT_BYTES - 1u) {
        r->text[r->len++] = *s++;
    }
    r->text[r->len] = '\0';
}

static void rx6600_rep_num(struct rx6600_report *r, const char *label,
                           uint64_t value, const char *unit) {
    char digits[24];
    int pos = 23;
    digits[pos] = '\0';
    do {
        digits[--pos] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    rx6600_rep_str(r, label);
    rx6600_rep_str(r, &digits[pos]);
    rx6600_rep_str(r, unit);
}

static void rx6600_rep_hex(struct rx6600_report *r, const char *label,
                           uint32_t value, const char *tail) {
    char text[11];
    text[0] = '0';
    text[1] = 'x';
    for (int i = 0; i < 8; i++) {
        uint32_t nibble = (value >> (28 - i * 4)) & 0xFu;
        text[2 + i] = (char)(nibble < 10u ? '0' + nibble : 'A' + nibble - 10u);
    }
    text[10] = '\0';
    rx6600_rep_str(r, label);
    rx6600_rep_str(r, text);
    rx6600_rep_str(r, tail);
}

// ---- SMU ----------------------------------------------------------------------

static int rx6600_dpm_msg(uint32_t msg, uint32_t param, uint32_t *out) {
    return rx6600_smu_send(rx6600_dpm.mmio, rx6600_dpm.mp1, msg, param, out);
}

static int rx6600_dpm_running(uint32_t *low, uint32_t *high) {
    if (rx6600_dpm_msg(RX6600_SMU_MSG_RUNNING_LOW, 0, low) != 0 ||
        rx6600_dpm_msg(RX6600_SMU_MSG_RUNNING_HIGH, 0, high) != 0) {
        return -1;
    }
    return 0;
}

static int rx6600_dpm_level(uint32_t ppclk, uint32_t index, uint32_t *value) {
    if (rx6600_dpm_msg(RX6600_SMU_MSG_DPM_BY_INDEX,
                       (ppclk << 16) | index, value) != 0) {
        return -1;
    }
    // As in dcn30_smu_get_dpm_freq_by_index: the count query answers with the
    // number of levels in bits 7:0 and mode flags above it (bit 31: fine
    // grained, so only the lowest and highest level are listed). A level
    // query answers with the frequency in bits 15:0.
    *value &= index == RX6600_SMU_DPM_COUNT_INDEX ? 0xFFu : 0xFFFFu;
    return 0;
}

// Holds a clock at the top level the SMU reports for it. `answer` receives
// the frequency the SMU says it set (may be NULL).
static int rx6600_dpm_pin_max(uint32_t ppclk, uint32_t *mhz,
                              uint32_t *answer) {
    uint32_t count = 0;
    if (rx6600_dpm_level(ppclk, RX6600_SMU_DPM_COUNT_INDEX, &count) != 0 ||
        count == 0 || count > 32u ||
        rx6600_dpm_level(ppclk, count - 1u, mhz) != 0 ||
        *mhz == 0 || *mhz > 0xFFFFu) {
        return -1;
    }
    return rx6600_dpm_msg(RX6600_SMU_MSG_HARD_MIN, (ppclk << 16) | *mhz,
                          answer);
}

// "levels MHz: a b c" for one clock, or why there is none.
static void rx6600_dpm_rep_levels(struct rx6600_report *r, uint32_t ppclk) {
    uint32_t count = 0;
    if (rx6600_dpm_level(ppclk, RX6600_SMU_DPM_COUNT_INDEX, &count) != 0) {
        rx6600_rep_str(r, "levels MHz: the SMU does not answer\n");
        return;
    }
    rx6600_rep_str(r, "levels MHz:");
    for (uint32_t i = 0; i < count && i < 16u; i++) {
        uint32_t mhz = 0;
        if (rx6600_dpm_level(ppclk, i, &mhz) != 0) {
            break;
        }
        rx6600_rep_num(r, " ", mhz, "");
    }
    rx6600_rep_str(r, "\n");
}

static uint32_t rx6600_met16(const uint32_t *raw, uint32_t off) {
    return (raw[off / 4u] >> ((off & 2u) * 8u)) & 0xFFFFu;
}

// Has the SMU write its metrics into the driver table in VRAM, and reads them.
static int rx6600_dpm_metrics(uint32_t *raw) {
    // Zeroed first, so a transfer that writes nothing cannot pass for data.
    rx6600_write_vram(rx6600_dpm.mmio, RX6600_PPTABLE_VRAM_OFFSET, NULL,
                      RX6600_METRICS_BYTES);
    if (rx6600_dpm_msg(RX6600_SMU_MSG_TABLE_TO_DRAM, RX6600_SMU_TABLE_METRICS,
                       NULL) != 0) {
        return -1;
    }
    rx6600_read_vram(rx6600_dpm.mmio, RX6600_PPTABLE_VRAM_OFFSET, raw,
                     RX6600_METRICS_BYTES);
    // Not judged by a clock: CurrClock reads 0 for every domain whose DPM is
    // still off, which at boot is all of them.
    for (uint32_t i = 0; i < RX6600_METRICS_BYTES / 4u; i++) {
        if (raw[i] != 0) {
            return 0;
        }
    }
    return -1;
}

static void rx6600_dpm_rep_sensors(struct rx6600_report *r) {
    uint32_t raw[RX6600_METRICS_BYTES / 4u];
    if (rx6600_dpm_metrics(raw) != 0) {
        rx6600_rep_str(r, "sensors: the SMU returned no metrics\n");
        return;
    }
    const uint32_t *clk = &raw[RX6600_MET_CURRCLK / 4u];
    rx6600_rep_num(r, "temp C    edge ", rx6600_met16(raw, RX6600_MET_TEMP_EDGE), "");
    rx6600_rep_num(r, "  hotspot ", rx6600_met16(raw, RX6600_MET_TEMP_HOTSPOT), "");
    rx6600_rep_num(r, "  memory ", rx6600_met16(raw, RX6600_MET_TEMP_MEM), "");
    rx6600_rep_num(r, "  vr gfx ", rx6600_met16(raw, RX6600_MET_TEMP_VRGFX), "\n");
    rx6600_rep_num(r, "clock MHz gfx ", clk[RX6600_PPCLK_GFXCLK], "");
    rx6600_rep_num(r, "  soc ", clk[RX6600_PPCLK_SOCCLK], "");
    rx6600_rep_num(r, "  memory ", clk[RX6600_PPCLK_UCLK], "");
    rx6600_rep_num(r, "  fabric ", clk[RX6600_PPCLK_FCLK], "\n");
    rx6600_rep_num(r, "average   gfx ", rx6600_met16(raw, RX6600_MET_GFXCLK_AVG), "");
    rx6600_rep_num(r, " MHz  memory ", rx6600_met16(raw, RX6600_MET_UCLK_AVG), " MHz\n");
    rx6600_rep_num(r, "busy %    gfx ", rx6600_met16(raw, RX6600_MET_GFX_ACTIVITY), "");
    rx6600_rep_num(r, "  memory ", rx6600_met16(raw, RX6600_MET_UCLK_ACTIVITY), "\n");
    rx6600_rep_num(r, "power ", rx6600_met16(raw, RX6600_MET_POWER), " W");
    rx6600_rep_num(r, "  fan ", rx6600_met16(raw, rx6600_dpm.metrics_v2
                   ? RX6600_MET_FAN_RPM_V2 : RX6600_MET_FAN_RPM_V1), " rpm\n");
}

// Underflow bits of every display pipe: the display ran out of pixels.
static void rx6600_dpm_rep_underflow(struct rx6600_report *r) {
    uint32_t bits = 0;
    for (uint32_t pipe = 0; pipe < RX6600_NUM_PIPES; pipe++) {
        uint64_t reg = (uint64_t)rx6600_dpm.hubp_cntl +
                       pipe * RX6600_HUBP_STRIDE;
        if (reg * 4u + 4u <= rx6600_dpm.mmio_size) {
            uint32_t v = rx6600_dpm.mmio[reg];
            if (v != 0xFFFFFFFFu && ((v >> 28) & 7u)) {
                bits |= 1u << pipe;
            }
        }
    }
    rx6600_rep_num(r, "display underflow, pipe mask: ", bits, "\n");
}

// ---- benchmark -----------------------------------------------------------------

static int rx6600_dpm_bench_check(uint32_t width) {
    const framebuffer_t *fb = &rx6600_dpm.bench_fb;
    uint64_t base = fb->phys_addr - rx6600_sdma.fill_vram_bar;
    const uint32_t cols[3] = {0, width / 2u, width - 1u};
    for (uint32_t row = 0; row < RX6600_DPM_BENCH_ROWS; row++) {
        for (uint32_t k = 0; k < 3u; k++) {
            uint32_t got = 0;
            rx6600_read_vram(rx6600_dpm.mmio, base + (uint64_t)row * fb->pitch +
                             (uint64_t)cols[k] * 4u, &got, 4);
            if (got != rx6600_dpm.bench_src[(size_t)row * width + cols[k]]) {
                return 0;
            }
        }
    }
    return 1;
}

// Times one blit shape for about 100 ms on the GPU, which is long enough for
// the SMU to raise the clocks, then on the CPU. Returns 1 if the GPU is
// faster and its pixels were right, 0 if not, -1 if the GPU copy failed.
static int rx6600_dpm_bench_shape(struct rx6600_report *r, const char *name,
                                  uint32_t width) {
    framebuffer_t *fb = &rx6600_dpm.bench_fb;
    const uint32_t *src = rx6600_dpm.bench_src;
    uint64_t limit = rx6600_dpm.tsc_per_us * RX6600_DPM_BENCH_US;

    // Cleared first, so pixels from an earlier run cannot pass the check.
    volatile uint32_t *clear = fb->addr;
    for (size_t i = 0; i < (size_t)fb->pitch / 4u * RX6600_DPM_BENCH_ROWS; i++) {
        clear[i] = 0;
    }
    __asm__ volatile("sfence" ::: "memory");

    // A desktop blit holding the engine makes one try fail: just try again.
    // A real GPU timeout clears fill_ready.
    uint64_t start = rx6600_rdtsc(), took = 0, count = 0;
    do {
        if (rx6600_gpu_blit(fb, 0, 0, src, width * 4u, width,
                            RX6600_DPM_BENCH_ROWS) == 0) {
            count++;
        }
        took = rx6600_rdtsc() - start;
    } while (took < limit && rx6600_sdma.fill_ready);
    if (!count || !rx6600_sdma.fill_ready) {
        rx6600_rep_str(r, name);
        rx6600_rep_str(r, ": GPU blit FAILED\n");
        return -1;
    }
    uint64_t gpu_us = took / count / rx6600_dpm.tsc_per_us;
    uint64_t gpu_cycles = took / count;
    int good = rx6600_dpm_bench_check(width);

    start = rx6600_rdtsc();
    for (uint32_t i = 0; i < RX6600_DPM_CPU_ROUNDS; i++) {
        rx6600_cpu_blit(fb, 0, 0, src, width * 4u, width,
                        RX6600_DPM_BENCH_ROWS);
    }
    __asm__ volatile("sfence" ::: "memory");
    uint64_t cpu_cycles = (rx6600_rdtsc() - start) / RX6600_DPM_CPU_ROUNDS;

    rx6600_rep_str(r, name);
    rx6600_rep_num(r, ": ", (uint64_t)width * 4u * RX6600_DPM_BENCH_ROWS / 1024u,
                   " KiB");
    rx6600_rep_num(r, "  gpu ", gpu_us, " us");
    rx6600_rep_num(r, "  cpu ", cpu_cycles / rx6600_dpm.tsc_per_us, " us");
    rx6600_rep_str(r, good ? "  pixels ok\n" : "  pixels BAD\n");
    return good && gpu_cycles < cpu_cycles;
}

// Blit timings, then the sensors right after, while the clocks are still up.
// The result also decides which path the desktop's blits take from now on.
static void rx6600_dpm_bench(struct rx6600_report *r) {
    if (!rx6600_dpm.bench_src || !rx6600_sdma.blit_ready ||
        !rx6600_sdma.fill_ready) {
        rx6600_rep_str(r, "blit timing: the GPU blit path is not available\n");
    } else {
        uint32_t window = rx6600_dpm.bench_fb.width < RX6600_DPM_BENCH_WINDOW
                              ? rx6600_dpm.bench_fb.width
                              : RX6600_DPM_BENCH_WINDOW;
        int full = rx6600_dpm_bench_shape(r, "blit full width",
                                          rx6600_dpm.bench_fb.width);
        int win = full < 0 ? -1
                  : rx6600_dpm_bench_shape(r, "blit window", window);
        if (full >= 0 && win >= 0) {
            rx6600_sdma.blit_full_ok = full;
            rx6600_sdma.blit_window_ok = win;
            rx6600_sdma.blit_gpu_ok = full || win;
        }
    }
    rx6600_dpm_rep_sensors(r);
    rx6600_dpm_rep_underflow(r);
}

// ---- DPM steps ---------------------------------------------------------------

static void rx6600_dpm_step_run(struct rx6600_report *r) {
    uint32_t low = 0, high = 0;
    if (rx6600_dpm_running(&low, &high) != 0) {
        rx6600_rep_str(r, "dpm: cannot read the running features\n");
        return;
    }

    const struct rx6600_dpm_step *step = NULL;
    for (uint32_t i = 0; i < RX6600_DPM_STEPS; i++) {
        const struct rx6600_dpm_step *s = &rx6600_dpm_steps[i];
        if (low & s->primary) {
            continue;
        }
        if (!(rx6600_pm.features_low & s->primary)) {
            rx6600_rep_str(r, s->name);
            rx6600_rep_str(r, ": not offered by this card's pptable, skipped\n");
            continue;
        }
        step = s;
        break;
    }
    if (!step) {
        rx6600_rep_str(r, "dpm: nothing left to enable here."
                          " The memory clock is separate: cat $/dev/gpu/dpm_mem\n");
        rx6600_dpm_bench(r);
        return;
    }
    if (!rx6600_pm.pptable_ok) {
        rx6600_rep_str(r, "dpm: the SMU did not accept the pptable on this boot."
                          " Power off fully and try again.\n");
        return;
    }
    if ((high & RX6600_FEAT_HIGH_COOLING) != RX6600_FEAT_HIGH_COOLING) {
        rx6600_rep_str(r, "dpm: fan control and thermal protection are not"
                          " both running, refusing to raise clocks\n");
        return;
    }

    rx6600_rep_str(r, "=== before ===\n");
    rx6600_dpm_bench(r);
    rx6600_rep_str(r, "=== enabling DPM for ");
    rx6600_rep_str(r, step->name);
    rx6600_rep_str(r, " ===\n");
    // To COM1 now: if the machine hangs, the last line names the step.
    rx6600_log_string("[RX6600] dpm: enabling ");
    rx6600_log_string(step->name);
    rx6600_log_string("\n");

    uint32_t want = step->primary | (step->extra & rx6600_pm.features_low);
    uint32_t allowed = RX6600_ALLOWED_LOW | low | want;
    if (rx6600_dpm_msg(RX6600_SMU_MSG_ALLOW_LOW, allowed, NULL) != 0) {
        rx6600_rep_str(r, "dpm: the SMU refused the allowed mask\n");
        return;
    }
    // Linux enables everything allowed at once; here the single features are
    // asked for first, and EnableAll is the fallback.
    (void)rx6600_dpm_msg(RX6600_SMU_MSG_ENABLE_LOW, want, NULL);
    uint32_t now = 0;
    if (rx6600_dpm_running(&now, &high) != 0 || !(now & step->primary)) {
        (void)rx6600_dpm_msg(RX6600_SMU_MSG_ENABLE_ALL, 0, NULL);
        if (rx6600_dpm_running(&now, &high) != 0 || !(now & step->primary)) {
            (void)rx6600_dpm_msg(RX6600_SMU_MSG_ALLOW_LOW,
                                 RX6600_ALLOWED_LOW | low, NULL);
            rx6600_rep_str(r, "dpm: FAILED, the feature did not start\n");
            return;
        }
    }

    rx6600_dpm_rep_levels(r, step->ppclk);
    rx6600_api->sleep_ms(100);
    rx6600_rep_str(r, "=== after ===\n");
    rx6600_dpm_bench(r);
}

// ---- memory clock, in stages ----------------------------------------------------

// Everything the next stage needs to know, from the SMU and from what this
// boot already did. Returns 0 if the memory clock can be worked on at all.
static int rx6600_dpm_mem_ready(struct rx6600_report *r, uint32_t *low) {
    uint32_t high = 0;
    if (rx6600_dpm_running(low, &high) != 0) {
        rx6600_rep_str(r, "dpm: cannot read the running features\n");
        return -1;
    }
    if (!(rx6600_pm.features_low & RX6600_FEAT_UCLK)) {
        rx6600_rep_str(r, "memory: not offered by this card's pptable\n");
        return -1;
    }
    if (!rx6600_pm.pptable_ok) {
        rx6600_rep_str(r, "dpm: the SMU did not accept the pptable on this boot."
                          " Power off fully and try again.\n");
        return -1;
    }
    if ((high & RX6600_FEAT_HIGH_COOLING) != RX6600_FEAT_HIGH_COOLING) {
        rx6600_rep_str(r, "dpm: fan control and thermal protection are not"
                          " both running, refusing to raise clocks\n");
        return -1;
    }
    return 0;
}

// Whether the second stage of the memory training was done (rx6600_psp.c).
// Without it the memory clock must not move: the first try, at a clock the
// memory was never trained for, underflowed the display and reset the PC.
static void rx6600_dpm_rep_training(struct rx6600_report *r) {
    if (!rx6600_train.c2p_offset) {
        rx6600_rep_str(r, "memory training: not offered by the VBIOS\n");
    } else if (rx6600_train.sent) {
        rx6600_rep_hex(r, "memory training: done at boot, data header ",
                       rx6600_train.header, "\n");
    } else if (rx6600_mem_trained()) {
        rx6600_rep_hex(r, "memory training: data from an earlier boot, header ",
                       rx6600_train.header, "\n");
    } else {
        rx6600_rep_hex(r, rx6600_train.failed
                          ? "memory training: NO ANSWER from the PSP, header "
                          : "memory training: NOT done on this power cycle, header ",
                       rx6600_train.header, "\n");
    }
}

// The memory clock may only be touched on a trained memory. A VBIOS without
// the two stage training does not need it.
static int rx6600_dpm_mem_trained_or_refuse(struct rx6600_report *r) {
    if (!rx6600_train.c2p_offset || rx6600_mem_trained()) {
        return 0;
    }
    rx6600_dpm_rep_training(r);
    rx6600_rep_str(r, "dpm: refusing to change the memory clock without"
                      " trained memory. Put 1 in rx6600_mem_train.txt (firmware folder),"
                      " power off fully and boot again.\n");
    return -1;
}

// Stage names go to the report and to COM1 BEFORE the stage runs, so the last
// line on COM1 names the stage a hang happened in.
static void rx6600_dpm_mem_announce(struct rx6600_report *r, const char *what) {
    rx6600_rep_str(r, "=== memory clock: ");
    rx6600_rep_str(r, what);
    rx6600_rep_str(r, " ===\n");
    rx6600_log_string("[RX6600] dpm: memory clock: ");
    rx6600_log_string(what);
    rx6600_log_string("\n");
}

static void rx6600_dpm_mem_run(struct rx6600_report *r) {
    uint32_t low = 0;
    if (rx6600_dpm_mem_ready(r, &low) != 0) {
        return;
    }

    if (!(low & RX6600_FEAT_UCLK)) {
        if (!rx6600_dpm.mem_probed) {
            // Stage 1: nothing is changed. What the SMU says about the memory
            // clock while its DPM is still off, and the state of the display.
            rx6600_dpm_mem_announce(r, "stage 1 of 5, probe (changes nothing)");
            rx6600_dpm_rep_training(r);
            rx6600_dpm_rep_levels(r, RX6600_PPCLK_UCLK);
            rx6600_dpm_rep_sensors(r);
            rx6600_dpm_rep_underflow(r);
            rx6600_dpm.mem_probed = 1;
            rx6600_rep_str(r, "next: read dpm_mem again for stage 2, enable\n");
            return;
        }

        if (rx6600_dpm_mem_trained_or_refuse(r) != 0) {
            return;
        }
        // Stage 2: the one risky message. The SMU may reprogram the memory
        // clock as soon as the feature runs, while the display is reading
        // from that memory. Only the SMU mailbox is used afterwards (it is
        // registers): no VRAM access from the CPU, no blit, no metrics table.
        rx6600_dpm_mem_announce(r, "stage 2 of 5, enable UCLK DPM, nothing else");
        uint32_t allowed = RX6600_ALLOWED_LOW | low | RX6600_FEAT_UCLK;
        if (rx6600_dpm_msg(RX6600_SMU_MSG_ALLOW_LOW, allowed, NULL) != 0) {
            rx6600_rep_str(r, "dpm: the SMU refused the allowed mask\n");
            return;
        }
        rx6600_log_string("[RX6600] dpm: memory clock: allowed, enabling\n");
        (void)rx6600_dpm_msg(RX6600_SMU_MSG_ENABLE_LOW, RX6600_FEAT_UCLK, NULL);
        rx6600_log_string("[RX6600] dpm: memory clock: enable message done\n");
        rx6600_api->sleep_ms(50);

        uint32_t now = 0, high = 0;
        if (rx6600_dpm_running(&now, &high) != 0 || !(now & RX6600_FEAT_UCLK)) {
            (void)rx6600_dpm_msg(RX6600_SMU_MSG_ALLOW_LOW,
                                 RX6600_ALLOWED_LOW | low, NULL);
            rx6600_rep_str(r, "dpm: FAILED, the feature did not start\n");
            return;
        }
        rx6600_rep_str(r, "UCLK DPM is running\n");
        rx6600_dpm_rep_levels(r, RX6600_PPCLK_UCLK);
        rx6600_dpm_rep_underflow(r);
        rx6600_rep_str(r, "next: read dpm_mem again for stage 3, pin\n");
        return;
    }

    if (!rx6600_dpm.mem_pinned) {
        if (rx6600_dpm_mem_trained_or_refuse(r) != 0) {
            return;
        }
        // Stage 3: the display cannot take part in memory clock switching yet
        // (no watermarks), so the clock goes to the top level and stays. As in
        // dcn30_clk_mgr: SetHardMinByFreq with the top level, no hard max.
        rx6600_dpm_mem_announce(r, "stage 3 of 5, hold at the top level");
        uint32_t mhz = 0, answer = 0;
        if (rx6600_dpm_pin_max(RX6600_PPCLK_UCLK, &mhz, &answer) != 0) {
            rx6600_rep_str(r, "dpm: could NOT pin the memory clock\n");
            return;
        }
        rx6600_dpm.mem_pinned = 1;
        rx6600_rep_num(r, "memory clock held at ", mhz, " MHz");
        rx6600_rep_num(r, "  the SMU answered ", answer & 0xFFFFu, " MHz\n");
        rx6600_api->sleep_ms(100);
        rx6600_dpm_rep_underflow(r);
        rx6600_rep_str(r, "next: read dpm_mem again for stage 4, check\n");
        return;
    }

    if (!rx6600_dpm.mem_checked) {
        // Stage 4: the first CPU and GPU traffic to VRAM since the switch.
        rx6600_dpm_mem_announce(r, "stage 4 of 5, blit timings and sensors");
        rx6600_dpm_bench(r);
        rx6600_dpm.mem_checked = 1;
        rx6600_rep_str(r, (rx6600_pm.features_low & RX6600_FEAT_MEM_SCALING)
                           ? "next: read dpm_mem again for stage 5, scaling\n"
                           : "memory clock: done\n");
        return;
    }

    uint32_t scaling = RX6600_FEAT_MEM_SCALING & rx6600_pm.features_low;
    if (scaling && (low & scaling) != scaling) {
        // Stage 5: memory voltage scaling. Left for last: it moves voltages,
        // and with the clock held at the top it should have nothing to do.
        rx6600_dpm_mem_announce(r, "stage 5 of 5, memory voltage scaling");
        uint32_t allowed = RX6600_ALLOWED_LOW | low | scaling;
        if (rx6600_dpm_msg(RX6600_SMU_MSG_ALLOW_LOW, allowed, NULL) != 0) {
            rx6600_rep_str(r, "dpm: the SMU refused the allowed mask\n");
            return;
        }
        (void)rx6600_dpm_msg(RX6600_SMU_MSG_ENABLE_LOW, scaling, NULL);
        rx6600_api->sleep_ms(100);
        uint32_t now = 0, high = 0;
        if (rx6600_dpm_running(&now, &high) == 0) {
            rx6600_rep_hex(r, "features running now, low dword: ", now, "\n");
        }
        rx6600_dpm_bench(r);
        return;
    }
    rx6600_rep_str(r, "memory clock: nothing left to do\n");
    rx6600_dpm_bench(r);
}

// ---- DevFS -----------------------------------------------------------------------

#define RX6600_DPM_NODE_SENSORS     0
#define RX6600_DPM_NODE_STEP        1
#define RX6600_DPM_NODE_MEM         2

struct rx6600_dpm_file {
    int node;
    int done;       // the report is built on the first read
    uint32_t pos;
    uint32_t len;
    char text[RX6600_DPM_REPORT_BYTES];
};

static void *rx6600_dpm_open(void *ctx, int flags) {
    (void)flags;
    struct rx6600_dpm_file *f = rx6600_api->kmalloc(sizeof(*f));
    if (f) {
        f->node = (int)(uintptr_t)ctx;
        f->done = 0;
        f->pos = 0;
        f->len = 0;
    }
    return f;
}

static ssize_t rx6600_dpm_read(void *ctx, void *buf, size_t count) {
    struct rx6600_dpm_file *f = ctx;
    if (!f || !buf) {
        return -1;
    }
    if (!f->done) {
        struct rx6600_report r = {f->text, 0};
        f->text[0] = '\0';
        if (__sync_lock_test_and_set(&rx6600_dpm.busy, 1)) {
            rx6600_rep_str(&r, "gpu: busy with another request\n");
        } else {
            if (f->node == RX6600_DPM_NODE_STEP) {
                rx6600_dpm_step_run(&r);
            } else if (f->node == RX6600_DPM_NODE_MEM) {
                rx6600_dpm_mem_run(&r);
            } else {
                rx6600_dpm_rep_sensors(&r);
            }
            __sync_lock_release(&rx6600_dpm.busy);
        }
        rx6600_log_string("[RX6600] report:\n");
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
    return (ssize_t)count;      // 0: end of file
}

static int rx6600_dpm_close(void *ctx) {
    if (ctx) {
        rx6600_api->kfree(ctx);
    }
    return 0;
}

static const devfs_device_ops_t rx6600_dpm_sensors_ops = {
    .name  = "sensors",
    .open  = rx6600_dpm_open,
    .read  = rx6600_dpm_read,
    .close = rx6600_dpm_close,
};

static const devfs_device_ops_t rx6600_dpm_step_ops = {
    .name  = "dpm_step",
    .open  = rx6600_dpm_open,
    .read  = rx6600_dpm_read,
    .close = rx6600_dpm_close,
};

static const devfs_device_ops_t rx6600_dpm_mem_ops = {
    .name  = "dpm_mem",
    .open  = rx6600_dpm_open,
    .read  = rx6600_dpm_read,
    .close = rx6600_dpm_close,
};

// ---- setup -----------------------------------------------------------------------

// Off-screen target and source for the benchmark. Mapped here because the
// kernel only allows ioremap during module init.
static void rx6600_dpm_bench_init(uint64_t vram_bar) {
    uint32_t width = rx6600_gpu.fb.width;
    if (!rx6600_sdma.blit_ready || !width || rx6600_gpu.fb.bpp != 32) {
        return;
    }
    uint64_t bytes = (uint64_t)width * 4u * RX6600_DPM_BENCH_ROWS;
    uint64_t off = rx6600_vram_alloc(bytes, 4096u, RX6600_VRAM_CPU_VISIBLE,
                                     "dpm bench");
    if (off == RX6600_VRAM_NONE) {
        return;
    }
    void *addr = rx6600_map_fb(vram_bar + off, bytes);
    uint32_t *src = addr ? rx6600_api->kmalloc((size_t)bytes) : NULL;
    if (!src) {
        rx6600_vram_free(off);
        return;
    }
    for (uint64_t i = 0; i < bytes / 4u; i++) {
        src[i] = (uint32_t)(i * 2654435761u) & 0x00FFFFFFu;
    }
    // Field by field: a struct copy could become a call to memcpy.
    rx6600_dpm.bench_fb.addr = addr;
    rx6600_dpm.bench_fb.width = width;
    rx6600_dpm.bench_fb.bpp = 32;
    rx6600_dpm.bench_fb.fmt = rx6600_gpu.fb.fmt;
    rx6600_dpm.bench_fb.phys_addr = vram_bar + off;
    rx6600_dpm.bench_fb.size_bytes = bytes;
    rx6600_dpm.bench_fb.height = RX6600_DPM_BENCH_ROWS;
    rx6600_dpm.bench_fb.pitch = width * 4u;
    rx6600_dpm.bench_src = src;
}

static void rx6600_dpm_init(volatile uint32_t *mmio, uint64_t size,
                            const struct rx6600_bases *b, uint64_t vram_bar) {
    if (!rx6600_pm.smu_ok || !rx6600_api->devfs_register_path) {
        rx6600_log_string("[RX6600] dpm: no SMU or no devfs, not available\n");
        return;
    }
    rx6600_dpm.mmio = mmio;
    rx6600_dpm.mmio_size = size;
    rx6600_dpm.mp1 = b->mp1;
    rx6600_dpm.hubp_cntl = b->dmu + RX6600_HUBP_CNTL;

    // From which firmware on the longer metrics layout is used
    // (sienna_cichlid_get_smu_metrics_data).
    uint32_t v2_from = b->mp1_version == 0x0B0007u ? 0x3A4300u
                     : b->mp1_version == 0x0B000Bu ? 0x412D00u
                     : b->mp1_version == 0x0B000Cu ? 0x3B2300u
                     : b->mp1_version == 0x0B000Du ? 0x491100u : 0u;
    if (!v2_from) {
        rx6600_log_value("dpm: unknown SMU version, not available: ",
                         b->mp1_version);
        return;
    }
    rx6600_dpm.metrics_v2 = rx6600_pm.fw_version >= v2_from;

    // Where the SMU writes tables. The pptable step sets this too, but not on
    // a boot where it failed before getting that far.
    uint32_t fb = rx6600_read_reg(mmio, b->gc + RX6600_GC_FB_LOCATION_BASE);
    uint64_t mc = ((uint64_t)(fb & RX6600_FB_BASE_MASK) << 24) +
                  RX6600_PPTABLE_VRAM_OFFSET;
    if (rx6600_dpm_msg(RX6600_SMU_MSG_DRAM_HIGH, (uint32_t)(mc >> 32),
                       NULL) != 0 ||
        rx6600_dpm_msg(RX6600_SMU_MSG_DRAM_LOW, (uint32_t)mc, NULL) != 0) {
        rx6600_log_string("[RX6600] dpm: cannot set the SMU table address\n");
        return;
    }

    uint64_t t0 = rx6600_rdtsc();
    rx6600_api->sleep_ms(100);
    rx6600_dpm.tsc_per_us = (rx6600_rdtsc() - t0) / 100000u;
    if (!rx6600_dpm.tsc_per_us) {
        rx6600_dpm.tsc_per_us = 1;
    }
    rx6600_dpm_bench_init(vram_bar);

    // A warm reboot can find memory DPM already on: hold the clock again.
    uint32_t low = 0, high = 0, mhz = 0;
    if (rx6600_dpm_running(&low, &high) == 0 && (low & RX6600_FEAT_UCLK) &&
        (!rx6600_train.c2p_offset || rx6600_mem_trained()) &&
        rx6600_dpm_pin_max(RX6600_PPCLK_UCLK, &mhz, NULL) == 0) {
        rx6600_log_value("dpm: memory clock held at MHz: ", mhz);
        rx6600_dpm.mem_probed = 1;
        rx6600_dpm.mem_pinned = 1;
    }

    // Boot reading, the baseline for everything later.
    char *text = rx6600_api->kmalloc(RX6600_DPM_REPORT_BYTES);
    if (text) {
        struct rx6600_report r = {text, 0};
        text[0] = '\0';
        rx6600_dpm_rep_sensors(&r);
        rx6600_log_string(text);
        rx6600_api->kfree(text);
    }

    rx6600_api->devfs_register_path("gpu/sensors", &rx6600_dpm_sensors_ops,
                                    (void *)(uintptr_t)RX6600_DPM_NODE_SENSORS);
    rx6600_api->devfs_register_path("gpu/dpm_step", &rx6600_dpm_step_ops,
                                    (void *)(uintptr_t)RX6600_DPM_NODE_STEP);
    rx6600_api->devfs_register_path("gpu/dpm_mem", &rx6600_dpm_mem_ops,
                                    (void *)(uintptr_t)RX6600_DPM_NODE_MEM);
    rx6600_log_string("[RX6600] dpm: $/dev/gpu/sensors, dpm_step and dpm_mem"
                      " ready\n");
}