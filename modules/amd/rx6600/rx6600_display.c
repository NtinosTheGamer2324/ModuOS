// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c, after rx6600_framebuffer.c. */

// Read-only dump of what the firmware programmed into the display pipe:
// timing generators (OTG), the output stage (OPTC/ODM), the HDMI/DP encoders
// (DIG) and the clock generator (DCCG). Nothing is written. It tells us how
// the monitor is driven before any mode change is attempted.
//
// Offsets and segments are generated from Linux dcn_3_0_0_offset.h (the same
// header the HUBP offsets in this driver match). Runs at SDMA level 7.
//
// An OTG, and the ODM and DTO registers of the same index, are only read while
// that OTG is enabled (OTG_CONTROL bit 0), so unused pipes are not touched.

struct rx6600_display_reg {
    const char *name;
    uint16_t offset;
    uint8_t segment;        // DMU segment the offset is relative to
    uint16_t gate_offset;   // segment 2 register that must have bit 0 set; 0 = none
};

static const struct rx6600_display_reg rx6600_display_regs[] = {
    {"OTG0_OTG_H_TOTAL: ", 0x1B2A, 2, 0x1B41},
    {"OTG0_OTG_H_BLANK_START_END: ", 0x1B2B, 2, 0x1B41},
    {"OTG0_OTG_H_SYNC_A: ", 0x1B2C, 2, 0x1B41},
    {"OTG0_OTG_H_SYNC_A_CNTL: ", 0x1B2D, 2, 0x1B41},
    {"OTG0_OTG_V_TOTAL: ", 0x1B2F, 2, 0x1B41},
    {"OTG0_OTG_V_BLANK_START_END: ", 0x1B36, 2, 0x1B41},
    {"OTG0_OTG_V_SYNC_A: ", 0x1B37, 2, 0x1B41},
    {"OTG0_OTG_V_SYNC_A_CNTL: ", 0x1B38, 2, 0x1B41},
    {"OTG0_OTG_CONTROL: ", 0x1B41, 2, 0x1B41},
    {"OTG0_OTG_BLANK_CONTROL: ", 0x1B42, 2, 0x1B41},
    {"OTG0_OTG_INTERLACE_CONTROL: ", 0x1B44, 2, 0x1B41},
    {"OTG0_OTG_STATUS: ", 0x1B49, 2, 0x1B41},
    {"OTG0_PIXEL_RATE_CNTL: ", 0x0080, 1, 0x1B41},
    {"OTG0_PHYPLL_PIXEL_RATE_CNTL: ", 0x0083, 1, 0x1B41},
    {"DP_DTO0_PHASE: ", 0x0081, 1, 0x1B41},
    {"DP_DTO0_MODULO: ", 0x0082, 1, 0x1B41},
    {"ODM0_OPTC_DATA_SOURCE_SELECT: ", 0x1ACB, 2, 0x1B41},
    {"ODM0_OPTC_DATA_FORMAT_CONTROL: ", 0x1ACC, 2, 0x1B41},
    {"ODM0_OPTC_WIDTH_CONTROL: ", 0x1ACE, 2, 0x1B41},
    {"ODM0_OPTC_INPUT_CLOCK_CONTROL: ", 0x1ACF, 2, 0x1B41},
    {"OTG1_OTG_H_TOTAL: ", 0x1BAA, 2, 0x1BC1},
    {"OTG1_OTG_H_BLANK_START_END: ", 0x1BAB, 2, 0x1BC1},
    {"OTG1_OTG_H_SYNC_A: ", 0x1BAC, 2, 0x1BC1},
    {"OTG1_OTG_H_SYNC_A_CNTL: ", 0x1BAD, 2, 0x1BC1},
    {"OTG1_OTG_V_TOTAL: ", 0x1BAF, 2, 0x1BC1},
    {"OTG1_OTG_V_BLANK_START_END: ", 0x1BB6, 2, 0x1BC1},
    {"OTG1_OTG_V_SYNC_A: ", 0x1BB7, 2, 0x1BC1},
    {"OTG1_OTG_V_SYNC_A_CNTL: ", 0x1BB8, 2, 0x1BC1},
    {"OTG1_OTG_CONTROL: ", 0x1BC1, 2, 0x1BC1},
    {"OTG1_OTG_BLANK_CONTROL: ", 0x1BC2, 2, 0x1BC1},
    {"OTG1_OTG_INTERLACE_CONTROL: ", 0x1BC4, 2, 0x1BC1},
    {"OTG1_OTG_STATUS: ", 0x1BC9, 2, 0x1BC1},
    {"OTG1_PIXEL_RATE_CNTL: ", 0x0084, 1, 0x1BC1},
    {"OTG1_PHYPLL_PIXEL_RATE_CNTL: ", 0x0087, 1, 0x1BC1},
    {"DP_DTO1_PHASE: ", 0x0085, 1, 0x1BC1},
    {"DP_DTO1_MODULO: ", 0x0086, 1, 0x1BC1},
    {"ODM1_OPTC_DATA_SOURCE_SELECT: ", 0x1ADB, 2, 0x1BC1},
    {"ODM1_OPTC_DATA_FORMAT_CONTROL: ", 0x1ADC, 2, 0x1BC1},
    {"ODM1_OPTC_WIDTH_CONTROL: ", 0x1ADE, 2, 0x1BC1},
    {"ODM1_OPTC_INPUT_CLOCK_CONTROL: ", 0x1ADF, 2, 0x1BC1},
    {"OTG2_OTG_H_TOTAL: ", 0x1C2A, 2, 0x1C41},
    {"OTG2_OTG_H_BLANK_START_END: ", 0x1C2B, 2, 0x1C41},
    {"OTG2_OTG_H_SYNC_A: ", 0x1C2C, 2, 0x1C41},
    {"OTG2_OTG_H_SYNC_A_CNTL: ", 0x1C2D, 2, 0x1C41},
    {"OTG2_OTG_V_TOTAL: ", 0x1C2F, 2, 0x1C41},
    {"OTG2_OTG_V_BLANK_START_END: ", 0x1C36, 2, 0x1C41},
    {"OTG2_OTG_V_SYNC_A: ", 0x1C37, 2, 0x1C41},
    {"OTG2_OTG_V_SYNC_A_CNTL: ", 0x1C38, 2, 0x1C41},
    {"OTG2_OTG_CONTROL: ", 0x1C41, 2, 0x1C41},
    {"OTG2_OTG_BLANK_CONTROL: ", 0x1C42, 2, 0x1C41},
    {"OTG2_OTG_INTERLACE_CONTROL: ", 0x1C44, 2, 0x1C41},
    {"OTG2_OTG_STATUS: ", 0x1C49, 2, 0x1C41},
    {"OTG2_PIXEL_RATE_CNTL: ", 0x0088, 1, 0x1C41},
    {"OTG2_PHYPLL_PIXEL_RATE_CNTL: ", 0x008B, 1, 0x1C41},
    {"DP_DTO2_PHASE: ", 0x0089, 1, 0x1C41},
    {"DP_DTO2_MODULO: ", 0x008A, 1, 0x1C41},
    {"ODM2_OPTC_DATA_SOURCE_SELECT: ", 0x1AEB, 2, 0x1C41},
    {"ODM2_OPTC_DATA_FORMAT_CONTROL: ", 0x1AEC, 2, 0x1C41},
    {"ODM2_OPTC_WIDTH_CONTROL: ", 0x1AEE, 2, 0x1C41},
    {"ODM2_OPTC_INPUT_CLOCK_CONTROL: ", 0x1AEF, 2, 0x1C41},
    {"OTG3_OTG_H_TOTAL: ", 0x1CAA, 2, 0x1CC1},
    {"OTG3_OTG_H_BLANK_START_END: ", 0x1CAB, 2, 0x1CC1},
    {"OTG3_OTG_H_SYNC_A: ", 0x1CAC, 2, 0x1CC1},
    {"OTG3_OTG_H_SYNC_A_CNTL: ", 0x1CAD, 2, 0x1CC1},
    {"OTG3_OTG_V_TOTAL: ", 0x1CAF, 2, 0x1CC1},
    {"OTG3_OTG_V_BLANK_START_END: ", 0x1CB6, 2, 0x1CC1},
    {"OTG3_OTG_V_SYNC_A: ", 0x1CB7, 2, 0x1CC1},
    {"OTG3_OTG_V_SYNC_A_CNTL: ", 0x1CB8, 2, 0x1CC1},
    {"OTG3_OTG_CONTROL: ", 0x1CC1, 2, 0x1CC1},
    {"OTG3_OTG_BLANK_CONTROL: ", 0x1CC2, 2, 0x1CC1},
    {"OTG3_OTG_INTERLACE_CONTROL: ", 0x1CC4, 2, 0x1CC1},
    {"OTG3_OTG_STATUS: ", 0x1CC9, 2, 0x1CC1},
    {"OTG3_PIXEL_RATE_CNTL: ", 0x008C, 1, 0x1CC1},
    {"OTG3_PHYPLL_PIXEL_RATE_CNTL: ", 0x008F, 1, 0x1CC1},
    {"DP_DTO3_PHASE: ", 0x008D, 1, 0x1CC1},
    {"DP_DTO3_MODULO: ", 0x008E, 1, 0x1CC1},
    {"ODM3_OPTC_DATA_SOURCE_SELECT: ", 0x1AFB, 2, 0x1CC1},
    {"ODM3_OPTC_DATA_FORMAT_CONTROL: ", 0x1AFC, 2, 0x1CC1},
    {"ODM3_OPTC_WIDTH_CONTROL: ", 0x1AFE, 2, 0x1CC1},
    {"ODM3_OPTC_INPUT_CLOCK_CONTROL: ", 0x1AFF, 2, 0x1CC1},
    {"OTG4_OTG_H_TOTAL: ", 0x1D2A, 2, 0x1D41},
    {"OTG4_OTG_H_BLANK_START_END: ", 0x1D2B, 2, 0x1D41},
    {"OTG4_OTG_H_SYNC_A: ", 0x1D2C, 2, 0x1D41},
    {"OTG4_OTG_H_SYNC_A_CNTL: ", 0x1D2D, 2, 0x1D41},
    {"OTG4_OTG_V_TOTAL: ", 0x1D2F, 2, 0x1D41},
    {"OTG4_OTG_V_BLANK_START_END: ", 0x1D36, 2, 0x1D41},
    {"OTG4_OTG_V_SYNC_A: ", 0x1D37, 2, 0x1D41},
    {"OTG4_OTG_V_SYNC_A_CNTL: ", 0x1D38, 2, 0x1D41},
    {"OTG4_OTG_CONTROL: ", 0x1D41, 2, 0x1D41},
    {"OTG4_OTG_BLANK_CONTROL: ", 0x1D42, 2, 0x1D41},
    {"OTG4_OTG_INTERLACE_CONTROL: ", 0x1D44, 2, 0x1D41},
    {"OTG4_OTG_STATUS: ", 0x1D49, 2, 0x1D41},
    {"OTG4_PIXEL_RATE_CNTL: ", 0x0090, 1, 0x1D41},
    {"OTG4_PHYPLL_PIXEL_RATE_CNTL: ", 0x0093, 1, 0x1D41},
    {"DP_DTO4_PHASE: ", 0x0091, 1, 0x1D41},
    {"DP_DTO4_MODULO: ", 0x0092, 1, 0x1D41},
    {"ODM4_OPTC_DATA_SOURCE_SELECT: ", 0x1B0B, 2, 0x1D41},
    {"ODM4_OPTC_DATA_FORMAT_CONTROL: ", 0x1B0C, 2, 0x1D41},
    {"ODM4_OPTC_WIDTH_CONTROL: ", 0x1B0E, 2, 0x1D41},
    {"ODM4_OPTC_INPUT_CLOCK_CONTROL: ", 0x1B0F, 2, 0x1D41},
    {"DIG0_DIG_FE_CNTL: ", 0x208B, 2, 0x0000},
    {"DIG0_DIG_BE_CNTL: ", 0x20B0, 2, 0x0000},
    {"DIG0_DIG_BE_EN_CNTL: ", 0x20B1, 2, 0x0000},
    {"DIG0_DIG_CLOCK_PATTERN: ", 0x208E, 2, 0x0000},
    {"DIG0_HDMI_CONTROL: ", 0x2093, 2, 0x0000},
    {"DIG1_DIG_FE_CNTL: ", 0x218B, 2, 0x0000},
    {"DIG1_DIG_BE_CNTL: ", 0x21B0, 2, 0x0000},
    {"DIG1_DIG_BE_EN_CNTL: ", 0x21B1, 2, 0x0000},
    {"DIG1_DIG_CLOCK_PATTERN: ", 0x218E, 2, 0x0000},
    {"DIG1_HDMI_CONTROL: ", 0x2193, 2, 0x0000},
    {"DIG2_DIG_FE_CNTL: ", 0x228B, 2, 0x0000},
    {"DIG2_DIG_BE_CNTL: ", 0x22B0, 2, 0x0000},
    {"DIG2_DIG_BE_EN_CNTL: ", 0x22B1, 2, 0x0000},
    {"DIG2_DIG_CLOCK_PATTERN: ", 0x228E, 2, 0x0000},
    {"DIG2_HDMI_CONTROL: ", 0x2293, 2, 0x0000},
    {"DIG3_DIG_FE_CNTL: ", 0x238B, 2, 0x0000},
    {"DIG3_DIG_BE_CNTL: ", 0x23B0, 2, 0x0000},
    {"DIG3_DIG_BE_EN_CNTL: ", 0x23B1, 2, 0x0000},
    {"DIG3_DIG_CLOCK_PATTERN: ", 0x238E, 2, 0x0000},
    {"DIG3_HDMI_CONTROL: ", 0x2393, 2, 0x0000},
    {"DIG4_DIG_FE_CNTL: ", 0x248B, 2, 0x0000},
    {"DIG4_DIG_BE_CNTL: ", 0x24B0, 2, 0x0000},
    {"DIG4_DIG_BE_EN_CNTL: ", 0x24B1, 2, 0x0000},
    {"DIG4_DIG_CLOCK_PATTERN: ", 0x248E, 2, 0x0000},
    {"DIG4_HDMI_CONTROL: ", 0x2493, 2, 0x0000},
    {"DENTIST_DISPCLK_CNTL: ", 0x0064, 1, 0x0000},
    {"DCCG_GATE_DISABLE_CNTL: ", 0x0074, 1, 0x0000},
    {"DCCG_GATE_DISABLE_CNTL2: ", 0x007C, 1, 0x0000},
    {"DCCG_DISP_CNTL_REG: ", 0x007F, 1, 0x0000},
    {"DPPCLK_DTO_CTRL: ", 0x00B6, 1, 0x0000},
    {"DPPCLK0_DTO_PARAM: ", 0x0099, 1, 0x0000},
    {"REFCLK_CNTL: ", 0x0049, 1, 0x0000},
    {"DPREFCLK_CNTL: ", 0x0058, 1, 0x0000},
    {"DISPCLK_FREQ_CHANGE_CNTL: ", 0x0071, 1, 0x0000},
    {"PHYPLLA_PIXCLK_RESYNC_CNTL: ", 0x0040, 1, 0x0000},
    {"PHYPLLB_PIXCLK_RESYNC_CNTL: ", 0x0041, 1, 0x0000},
    {"PHYPLLC_PIXCLK_RESYNC_CNTL: ", 0x0042, 1, 0x0000},
    {"PHYPLLD_PIXCLK_RESYNC_CNTL: ", 0x0043, 1, 0x0000},
    {"PHYPLLE_PIXCLK_RESYNC_CNTL: ", 0x004C, 1, 0x0000},
    {"PHYPLLF_PIXCLK_RESYNC_CNTL: ", 0x007E, 1, 0x0000},
    // Pipe 0 front end: what set_mode has to reprogram for a new size.
    {"HUBP0_DCSURF_SURFACE_CONFIG: ", 0x05E5, 2, 0x0000},
    {"HUBP0_DCSURF_TILING_CONFIG: ", 0x05E7, 2, 0x0000},
    {"HUBP0_DCSURF_PRI_VIEWPORT_START: ", 0x05E9, 2, 0x0000},
    {"HUBP0_DCHUBP_REQ_SIZE_CONFIG: ", 0x05F1, 2, 0x0000},
    {"HUBPRET0_HUBPRET_CONTROL: ", 0x066C, 2, 0x0000},
    {"HUBPREQ0_DCSURF_SURFACE_CONTROL: ", 0x061A, 2, 0x0000},
    {"HUBPREQ0_DCN_TTU_QOS_WM: ", 0x062A, 2, 0x0000},
    {"HUBPREQ0_DCN_GLOBAL_TTU_CNTL: ", 0x062B, 2, 0x0000},
    {"HUBPREQ0_DCN_SURF0_TTU_CNTL0: ", 0x062C, 2, 0x0000},
    {"HUBPREQ0_DCN_SURF0_TTU_CNTL1: ", 0x062D, 2, 0x0000},
    {"HUBPREQ0_BLANK_OFFSET_0: ", 0x0644, 2, 0x0000},
    {"HUBPREQ0_BLANK_OFFSET_1: ", 0x0645, 2, 0x0000},
    {"HUBPREQ0_DST_DIMENSIONS: ", 0x0646, 2, 0x0000},
    {"HUBPREQ0_DST_AFTER_SCALER: ", 0x0647, 2, 0x0000},
    {"HUBPREQ0_PREFETCH_SETTINGS: ", 0x0648, 2, 0x0000},
    {"HUBPREQ0_VBLANK_PARAMETERS_0: ", 0x064A, 2, 0x0000},
    {"HUBPREQ0_PER_LINE_DELIVERY_PRE: ", 0x065A, 2, 0x0000},
    {"HUBPREQ0_PER_LINE_DELIVERY: ", 0x065B, 2, 0x0000},
    {"HUBPREQ0_REF_FREQ_TO_PIX_FREQ: ", 0x065D, 2, 0x0000},
    {"DSCL0_SCL_MODE: ", 0x0CFB, 2, 0x0000},
    {"DSCL0_SCL_TAP_CONTROL: ", 0x0CFC, 2, 0x0000},
    {"DSCL0_SCL_HORZ_FILTER_SCALE_RATIO: ", 0x0D00, 2, 0x0000},
    {"DSCL0_SCL_VERT_FILTER_SCALE_RATIO: ", 0x0D04, 2, 0x0000},
    {"DSCL0_OTG_H_BLANK: ", 0x0D0F, 2, 0x0000},
    {"DSCL0_OTG_V_BLANK: ", 0x0D10, 2, 0x0000},
    {"DSCL0_RECOUT_START: ", 0x0D11, 2, 0x0000},
    {"DSCL0_RECOUT_SIZE: ", 0x0D12, 2, 0x0000},
    {"DSCL0_MPC_SIZE: ", 0x0D13, 2, 0x0000},
    {"DSCL0_LB_DATA_FORMAT: ", 0x0D14, 2, 0x0000},
    {"DSCL0_LB_MEMORY_CTRL: ", 0x0D15, 2, 0x0000},
    {"FMT0_FMT_CONTROL: ", 0x1840, 2, 0x0000},
    {"FMT0_FMT_BIT_DEPTH_CONTROL: ", 0x1841, 2, 0x0000},
    {"DPG0_DPG_CONTROL: ", 0x1854, 2, 0x0000},
    {"DPG0_DPG_DIMENSIONS: ", 0x1856, 2, 0x0000},
    {"OPPBUF0_OPPBUF_CONTROL: ", 0x1884, 2, 0x0000},
    {"OTG0_OTG_H_TIMING_CNTL: ", 0x1B2E, 2, 0x0000},
    {"OTG0_OTG_MASTER_EN: ", 0x1B5C, 2, 0x0000},
    {"OTG0_OTG_VSTARTUP_PARAM: ", 0x1B87, 2, 0x0000},
    {"OTG0_OTG_VUPDATE_PARAM: ", 0x1B88, 2, 0x0000},
    {"OTG0_OTG_VREADY_PARAM: ", 0x1B89, 2, 0x0000},
};

static uint32_t rx6600_display_read(volatile uint32_t *mmio, uint64_t size,
                                    uint32_t index) {
    if ((uint64_t)index * 4 + 4 > size) {
        return 0xFFFFFFFFu;
    }
    return rx6600_read_reg(mmio, index);
}

static void rx6600_display_dump(volatile uint32_t *mmio, uint64_t size,
                                const struct rx6600_bases *b) {
    const uint32_t seg[3] = {b->dmu0, b->dmu1, b->dmu};
    if (!seg[0] || !seg[1] || !seg[2]) {
        rx6600_log_string("[RX6600] display dump skipped: DMU segments unknown\n");
        return;
    }
    rx6600_log_string("[RX6600] display dump begin\n");
    rx6600_log_value("dmu segment 0: ", seg[0]);
    rx6600_log_value("dmu segment 1: ", seg[1]);
    rx6600_log_value("dmu segment 2: ", seg[2]);

    for (uint32_t i = 0; i < sizeof(rx6600_display_regs) /
                             sizeof(rx6600_display_regs[0]); i++) {
        const struct rx6600_display_reg *r = &rx6600_display_regs[i];
        if (r->gate_offset) {
            uint32_t gate = rx6600_display_read(mmio, size,
                                                seg[2] + r->gate_offset);
            if (gate == 0xFFFFFFFFu || !(gate & 1u)) {
                continue;
            }
        }
        rx6600_log_reg(mmio, size, r->name, seg[r->segment] + r->offset);
    }
    rx6600_log_string("[RX6600] display dump end\n");
}

// ---- bringing the display back after the memory training ------------------------
// The long memory training of the PSP bootloader (rx6600_psp.c) switches the
// timing generator off: the dump before and after shows OTG_CONTROL bit 0 and
// OTG_MASTER_EN going from 1 to 0 and nothing else changing (DIG, HUBP, DSCL,
// DCCG, HDMI all identical). The timing registers cannot be seen while it is
// off, so they are saved before the training, written back if they changed,
// and the generator is started the way Linux does it:
// optc2_enable_crtc (optc/dcn20/dcn20_optc.c), called by dcn10_enable_stream_timing.
//   REG_UPDATE(CONTROL, VTG0_ENABLE, 1);                       VTG first, HW workaround
//   REG_UPDATE_2(OTG_CONTROL, OTG_DISABLE_POINT_CNTL, 3, OTG_MASTER_EN, 1);
#define RX6600_DISPLAY_REG_COUNT    (sizeof(rx6600_display_regs) / \
                                     sizeof(rx6600_display_regs[0]))
#define RX6600_OTG0_CONTROL         0x1B41u     // gate of OTG0, segment 2
#define RX6600_OTG_STRIDE           0x80u       // OTG1 is at +0x80
#define RX6600_VTG0_CONTROL         0x0528u     // mmVTG0_CONTROL, segment 2; +1 per OTG
#define RX6600_VTG_ENABLE           0x80000000u // VTG0_ENABLE
#define RX6600_OTG_MASTER_EN        0x00000001u // OTG_CONTROL.OTG_MASTER_EN
#define RX6600_OTG_DISABLE_POINT    0x00000300u // OTG_CONTROL.OTG_DISABLE_POINT_CNTL

static struct {
    int valid;
    uint8_t have[RX6600_DISPLAY_REG_COUNT];     // 1: the pipe was on, value is real
    uint32_t value[RX6600_DISPLAY_REG_COUNT];
} rx6600_display_snap;

static int rx6600_display_name_has(const char *name, const char *part) {
    for (; *name; name++) {
        const char *a = name, *c = part;
        while (*a && *c && *a == *c) {
            a++;
            c++;
        }
        if (!*c) {
            return 1;
        }
    }
    return 0;
}

// Reads what a pipe that is on has programmed. Reads only.
static void rx6600_display_snapshot(volatile uint32_t *mmio, uint64_t size,
                                    const struct rx6600_bases *b) {
    const uint32_t seg[3] = {b->dmu0, b->dmu1, b->dmu};
    rx6600_display_snap.valid = 0;
    if (!seg[0] || !seg[1] || !seg[2]) {
        return;
    }
    for (uint32_t i = 0; i < RX6600_DISPLAY_REG_COUNT; i++) {
        const struct rx6600_display_reg *r = &rx6600_display_regs[i];
        rx6600_display_snap.have[i] = 0;
        if (!r->gate_offset) {
            continue;
        }
        uint32_t gate = rx6600_display_read(mmio, size, seg[2] + r->gate_offset);
        if (gate == 0xFFFFFFFFu || !(gate & 1u)) {
            continue;
        }
        rx6600_display_snap.value[i] =
            rx6600_display_read(mmio, size, seg[r->segment] + r->offset);
        rx6600_display_snap.have[i] = 1;
    }
    rx6600_display_snap.valid = 1;
    rx6600_log_string("[RX6600] display: timing generators saved\n");
}

static void rx6600_display_write(volatile uint32_t *mmio, uint64_t size,
                                 uint32_t index, uint32_t value) {
    if ((uint64_t)index * 4 + 4 <= size) {
        mmio[index] = value;
    }
}

// Starts again every pipe that was on in the snapshot and is off now.
static void rx6600_display_recover(volatile uint32_t *mmio, uint64_t size,
                                   const struct rx6600_bases *b) {
    const uint32_t seg[3] = {b->dmu0, b->dmu1, b->dmu};
    if (!rx6600_display_snap.valid || !seg[0] || !seg[1] || !seg[2]) {
        return;
    }
    for (uint32_t i = 0; i < RX6600_DISPLAY_REG_COUNT; i++) {
        const struct rx6600_display_reg *r = &rx6600_display_regs[i];
        // One pass per pipe: its OTG_CONTROL entry is the gate itself.
        if (!rx6600_display_snap.have[i] || !r->gate_offset ||
            r->offset != r->gate_offset || r->segment != 2) {
            continue;
        }
        uint32_t control = rx6600_display_read(mmio, size, seg[2] + r->offset);
        if (control == 0xFFFFFFFFu) {
            continue;
        }
        if (control & RX6600_OTG_MASTER_EN) {
            rx6600_log_value("display: timing generator still on, control: ", control);
            continue;
        }
        rx6600_log_value("display: timing generator OFF, was on: ", r->gate_offset);

        // Timing, pixel clock and ODM registers back to what they were.
        for (uint32_t j = 0; j < RX6600_DISPLAY_REG_COUNT; j++) {
            const struct rx6600_display_reg *q = &rx6600_display_regs[j];
            if (!rx6600_display_snap.have[j] || q->gate_offset != r->gate_offset ||
                q->offset == q->gate_offset ||
                rx6600_display_name_has(q->name, "STATUS")) {
                continue;
            }
            uint32_t index = seg[q->segment] + q->offset;
            uint32_t now = rx6600_display_read(mmio, size, index);
            if (now != rx6600_display_snap.value[j]) {
                rx6600_log_string("[RX6600] display: restoring ");
                rx6600_log_string(q->name);
                rx6600_log_string("\n");
                rx6600_log_value("  now: ", now);
                rx6600_log_value("  was: ", rx6600_display_snap.value[j]);
                rx6600_display_write(mmio, size, index, rx6600_display_snap.value[j]);
            }
        }

        // optc2_enable_crtc: VTG first, then the generator.
        uint32_t inst = (r->gate_offset - RX6600_OTG0_CONTROL) / RX6600_OTG_STRIDE;
        uint32_t vtg_index = seg[2] + RX6600_VTG0_CONTROL + inst;
        uint32_t vtg = rx6600_display_read(mmio, size, vtg_index);
        rx6600_log_value("display: VTG control before: ", vtg);
        if (vtg != 0xFFFFFFFFu) {
            rx6600_display_write(mmio, size, vtg_index, vtg | RX6600_VTG_ENABLE);
        }
        uint32_t want = (control & ~(RX6600_OTG_DISABLE_POINT | RX6600_OTG_MASTER_EN)) |
                        RX6600_OTG_DISABLE_POINT | RX6600_OTG_MASTER_EN;
        rx6600_log_value("display: starting the timing generator, control: ", want);
        rx6600_display_write(mmio, size, seg[2] + r->offset, want);
        rx6600_api->sleep_ms(50);

        rx6600_log_value("display: control now: ",
                         rx6600_display_read(mmio, size, seg[2] + r->offset));
        rx6600_log_value("display: VTG control now: ",
                         rx6600_display_read(mmio, size, vtg_index));
        rx6600_log_value("display: OTG status now: ",
                         rx6600_display_read(mmio, size,
                                             seg[2] + r->gate_offset + 8u));
    }
}