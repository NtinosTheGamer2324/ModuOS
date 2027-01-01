// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c. */

// SMU mailbox, following Linux smu_cmn.c. Only query messages are sent here:
// nothing changes clocks, voltages or fan settings.

#define RX6600_MP1_C2PMSG_66            0x0282u   // message
#define RX6600_MP1_C2PMSG_82            0x0292u   // argument
#define RX6600_MP1_C2PMSG_90            0x029Au   // response, 1 = OK

#define RX6600_SMU_MSG_TEST             0x1u
#define RX6600_SMU_MSG_GET_VERSION      0x2u
#define RX6600_SMU_MSG_GET_DRIVER_IF    0x3u
#define RX6600_SMU_DRIVER_IF_VERSION    0xFu      // Dimgrey Cavefish
#define RX6600_SMU_TIMEOUT_MS           3000u

static uint32_t rx6600_smu_waited_ms;   // duration of the last poll

// What boot learned about the SMU, for rx6600_dpm.c.
static struct {
    int smu_ok;
    int pptable_ok;
    uint32_t fw_version;
    uint32_t features_low;      // FeaturesToRun[0] of this card's pptable
} rx6600_pm;

static uint32_t rx6600_smu_poll(const volatile uint32_t *mmio, uint32_t mp1) {
    uint32_t reg = 0;
    rx6600_smu_waited_ms = 0;
    for (uint32_t ms = 0; ms < RX6600_SMU_TIMEOUT_MS; ms++) {
        rx6600_smu_waited_ms = ms;
        reg = rx6600_read_reg(mmio, mp1 + RX6600_MP1_C2PMSG_90);
        if (reg != 0) {
            break;
        }
        rx6600_api->sleep_ms(1);
    }
    return reg;
}

static int rx6600_smu_send(volatile uint32_t *mmio, uint32_t mp1,
                           uint32_t msg, uint32_t param, uint32_t *out) {
    // As in Linux, the previous response must be present before sending.
    uint32_t reg = rx6600_smu_poll(mmio, mp1);
    if (reg == 0 || reg == 0xFFFFFFFFu) {
        rx6600_log_value("smu not ready, response: ", reg);
        return -1;
    }
    mmio[mp1 + RX6600_MP1_C2PMSG_90] = 0;
    mmio[mp1 + RX6600_MP1_C2PMSG_82] = param;
    mmio[mp1 + RX6600_MP1_C2PMSG_66] = msg;

    reg = rx6600_smu_poll(mmio, mp1);
    rx6600_log_value("smu message: ", msg);
    rx6600_log_value("smu response: ", reg);
    rx6600_log_value("smu wait ms: ", rx6600_smu_waited_ms);
    if (reg != 1u) {
        return -1;
    }
    if (out) {
        *out = rx6600_read_reg(mmio, mp1 + RX6600_MP1_C2PMSG_82);
    }
    return 0;
}

static int rx6600_smu_handshake(volatile uint32_t *mmio, uint64_t size,
                                const struct rx6600_bases *b) {
    if (!b->mp1 ||
        ((uint64_t)b->mp1 + RX6600_MP1_C2PMSG_90 + 1u) * 4u > size) {
        return rx6600_fail_probe("MP1 segment unavailable");
    }

    uint32_t version = 0, driver_if = 0;
    if (rx6600_smu_send(mmio, b->mp1, RX6600_SMU_MSG_TEST, 0, NULL) != 0 ||
        rx6600_smu_send(mmio, b->mp1, RX6600_SMU_MSG_GET_DRIVER_IF, 0,
                        &driver_if) != 0 ||
        rx6600_smu_send(mmio, b->mp1, RX6600_SMU_MSG_GET_VERSION, 0,
                        &version) != 0) {
        return rx6600_fail_probe("SMU handshake failed");
    }
    rx6600_log_value("smu driver if version: ", driver_if);
    rx6600_log_value("smu firmware version: ", version);
    if (driver_if != RX6600_SMU_DRIVER_IF_VERSION) {
        rx6600_log_string("[RX6600] note: driver if version differs from 0xF\n");
    }
    rx6600_pm.smu_ok = 1;
    rx6600_pm.fw_version = version;
    rx6600_log_string("[RX6600] SMU HANDSHAKE PASSED\n");
    return 0;
}