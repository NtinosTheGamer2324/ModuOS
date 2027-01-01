// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c, after rx6600_smu.c. */

// RunDcBtc, allowed mask, then EnableAllSmuFeatures, in the order of
// smu_smc_hw_setup in Linux. Call only once the pptable was accepted.

#define RX6600_SMU_MSG_ALLOW_LOW     0x04u
#define RX6600_SMU_MSG_ALLOW_HIGH    0x05u
#define RX6600_SMU_MSG_ENABLE_ALL    0x06u
#define RX6600_SMU_MSG_RUNNING_LOW   0x0Cu
#define RX6600_SMU_MSG_RUNNING_HIGH  0x0Du
#define RX6600_SMU_MSG_RUN_DC_BTC    0x36u

// A cautious first set, smaller than Linux allows. No clock DPM, deep sleep
// or GFXOFF: there is no GFX firmware and the boot display must stay up.
// Bits: 0 prefetcher, 24 PPT, 25 TDC, 29 VR0 hot, 31 firmware thermal trip,
// 32 fan control, 33 thermal, 38 out of band monitor.
#define RX6600_ALLOWED_LOW           0xA3000001u
#define RX6600_ALLOWED_HIGH          0x00000043u

static int rx6600_smu_enable_features(volatile uint32_t *mmio, uint32_t mp1) {
    if (rx6600_smu_send(mmio, mp1, RX6600_SMU_MSG_RUN_DC_BTC, 0, NULL) != 0 ||
        rx6600_smu_send(mmio, mp1, RX6600_SMU_MSG_ALLOW_HIGH,
                        RX6600_ALLOWED_HIGH, NULL) != 0 ||
        rx6600_smu_send(mmio, mp1, RX6600_SMU_MSG_ALLOW_LOW,
                        RX6600_ALLOWED_LOW, NULL) != 0 ||
        rx6600_smu_send(mmio, mp1, RX6600_SMU_MSG_ENABLE_ALL, 0, NULL) != 0) {
        return rx6600_fail_probe("SMU feature enable failed");
    }

    uint32_t low = 0, high = 0;
    if (rx6600_smu_send(mmio, mp1, RX6600_SMU_MSG_RUNNING_LOW, 0, &low) != 0 ||
        rx6600_smu_send(mmio, mp1, RX6600_SMU_MSG_RUNNING_HIGH, 0,
                        &high) != 0) {
        return rx6600_fail_probe("cannot read running features");
    }
    rx6600_log_value("features running low: ", low);
    rx6600_log_value("features running high: ", high);
    rx6600_log_string((high & 1u) ? "[RX6600] FAN CONTROL RUNNING\n"
                                  : "[RX6600] fan control NOT running\n");
    return 0;
}