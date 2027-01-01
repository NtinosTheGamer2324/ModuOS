// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c. */

#define RX6600_SDMA_ENABLE_HW       1
// Diagnostic: run one WRITE packet with everything in VRAM, then halt.
#define RX6600_SDMA_VRAM_PROBE      1
// RX6600_SDMA_PROBE_RING: see rx6600_vram.c
#define RX6600_SDMA_PROBE_RPTR      (RX6600_SDMA_PROBE_RING + RX6600_SDMA_RING_BYTES)
#define RX6600_SDMA_PROBE_DST       (RX6600_SDMA_PROBE_RPTR + 4096u)
#define RX6600_SDMA_RING_BYTES      (64u << 10)
#define RX6600_SDMA_STAGING_BYTES   (64u << 10)
#define RX6600_SDMA_TEST_BYTES      64u
#define RX6600_SDMA_TIMEOUT_MS      2000u
#define RX6600_SDMA_IH_WAIT_MS      100u
#define RX6600_SDMA_IH_WAIT_SLICE_MS 20u

#define RX6600_SDMA_OP_COPY         1u
#define RX6600_SDMA_OP_FENCE        5u
#define RX6600_SDMA_OP_TRAP         6u
#define RX6600_SDMA_OP_WRITE        2u
#define RX6600_SDMA_OP_CONST_FILL   11u
#define RX6600_SDMA_SUBOP_LINEAR    0u
// CONSTANT_FILL header bits 30-31: 2 repeats the whole dword, 0 only a byte.
#define RX6600_SDMA_FILL_DWORDS     (2u << 30)

#define RX6600_SDMA_F32_CNTL        0x002Au
#define RX6600_SDMA_CNTL            0x001Cu
#define RX6600_SDMA_GFX_RB_CNTL     0x0080u
#define RX6600_SDMA_GFX_RB_BASE     0x0081u
#define RX6600_SDMA_GFX_RB_BASE_HI  0x0082u
#define RX6600_SDMA_GFX_RB_RPTR     0x0083u
#define RX6600_SDMA_GFX_RB_RPTR_HI  0x0084u
#define RX6600_SDMA_GFX_RB_WPTR     0x0085u
#define RX6600_SDMA_GFX_RB_WPTR_HI  0x0086u
#define RX6600_SDMA_GFX_RB_WPTR_CNTL 0x0087u
#define RX6600_SDMA_GFX_RB_RPTR_WB_LO 0x0089u
#define RX6600_SDMA_GFX_RB_RPTR_WB_HI 0x0088u
#define RX6600_SDMA_GFX_IB_CNTL     0x008Au
#define RX6600_SDMA_MINOR_PTR_UPDATE 0x00B5u
#define RX6600_SDMA_GFX_DOORBELL    0x0092u
#define RX6600_SDMA_GFX_DOORBELL_OFFSET 0x00ABu
#define RX6600_SDMA_GFX_UTCL1_CNTL  0x003Cu
#define RX6600_SDMA_GFX_UTCL1_PAGE  0x0048u
#define RX6600_SDMA_SEM_TIMER_CNTL  0x0021u
#define RX6600_SDMA_UCODE_ADDR      0x5880u
#define RX6600_SDMA_UCODE_DATA      0x5881u
#define RX6600_SDMA_GRBM_SOFT_RESET 0x0DA8u
#define RX6600_SDMA_STATUS_REG      0x0025u
#define RX6600_SDMA_STATUS1_REG     0x0026u
#define RX6600_SDMA_STATUS2_REG     0x0038u

#define RX6600_SDMA_UTCL1_RD_STATUS 0x003Eu
#define RX6600_SDMA_UTCL1_RD_XNACK0 0x0043u

// Built from the reset values in gc_10_3_0_default.h plus the fields that
// sdma_v5_2_gfx_resume_instance changes. These registers must not be written
// from scratch: UTCL1_CNTL also holds REQL2_CREDIT (bits 24-28), the number of
// requests SDMA may send to the L2. With 0 it can never fetch the ring.
//   UTCL1_CNTL: 0xD0000191 with RESP_MODE=3, REDO_DELAY=9
//   UTCL1_PAGE: the reset value already matches what Linux programs
//   CNTL:       0x000000C2 with MIDCMD_PREEMPT_ENABLE, AUTO_CTXSW_ENABLE.
//   Bit 0 is TRAP_ENABLE: trap packets raise an IH interrupt.
#define RX6600_SDMA_UTCL1_CNTL_VALUE 0xD0000793u
#define RX6600_SDMA_UTCL1_PAGE_VALUE 0x010CEC00u
#define RX6600_SDMA_CNTL_VALUE       0x000400E3u

#define RX6600_SDMA_RB_ENABLE       (1u << 0)
#define RX6600_SDMA_RB_PRIV         (1u << 23)
#define RX6600_SDMA_RPTR_WB_ENABLE  (1u << 12)
#define RX6600_SDMA_F32_HALT        (1u << 0)

typedef struct {
    dma_buffer_t ring;
    dma_buffer_t rptr;
    dma_buffer_t fence;
    dma_buffer_t staging;
    dma_buffer_t test_src;
    dma_buffer_t test_dst;
    uint32_t wptr;
    volatile int lock;
    int ready;
    int probe_ok;
    // GPU fill through the ring in VRAM.
    int fill_ready;
    uint64_t fill_wptr;     // bytes, only ever increases
    uint64_t fill_fb_mc;    // MC address of VRAM offset 0
    uint64_t fill_vram_bar;
    uint32_t fill_seq;
    uint32_t fill_count;    // fills the GPU completed
    uint32_t level;         // from the level file
    // The ring in system memory, reached through the GART. NULL while the ring
    // is still in VRAM. See rx6600_sdma_sysring_enable().
    dma_buffer_t sring_buf;
    volatile uint32_t *sring;
    // System memory mapped through GART, allocated once.
    dma_buffer_t gart_src;
    dma_buffer_t gart_dst;
    dma_buffer_t gart_dummy;
    int gart_ready;
    uint32_t gc_version;    // from IP discovery
    uint32_t mmhub;         // MMHUB segment 0
    uint32_t mmhub_version;
    uint32_t osssys;        // OSSSYS (IH) segment 0
    uint32_t osssys_version;
    uint32_t nbio2;         // NBIO segment 2
    uint32_t nbio2_version;
    uint32_t trap_base;     // IH completion sequence before the last kick
    uint32_t hdp_flush_reg; // 0: NBIO not found, table stays on MM_INDEX
    // Zero-copy GPU blit: the caller's own pages are mapped through GART.
    int blit_ready;         // GART usable and the self-test passed
    int blit_gpu_ok;        // blit_ready, faster than the CPU somewhere, healthy
    int blit_full_ok;       // faster for whole-row (one long packet) blits
    int blit_window_ok;     // faster for window (one packet per row) blits
    uint32_t blit_gpu_count;
    uint32_t blit_cpu_count;
} rx6600_sdma_state_t;

static rx6600_sdma_state_t rx6600_sdma;
static volatile uint32_t *rx6600_sdma_mmio;
static uint32_t rx6600_sdma_base;
static uint32_t rx6600_sdma_base1;
static uint64_t rx6600_sdma_mmio_size;

// rx6600_ih.c is included after this file and completes these.
static int rx6600_ih_enabled(void);
static int rx6600_ih_trap_ready(void);
static uint32_t rx6600_ih_trap_sequence(void);
static int rx6600_ih_wait_trap(uint32_t sequence, uint64_t timeout_ms);
static void rx6600_ih_init(void);
static void rx6600_ih_log_summary(void);

static uint32_t rx6600_sdma_log2(uint32_t value) {
    uint32_t result = 0;
    while (value > 1u) {
        value >>= 1;
        result++;
    }
    return result;
}

static inline void rx6600_sdma_mfence(void) {
    __asm__ volatile("mfence" ::: "memory");
}

static void rx6600_sdma_write(uint32_t index, uint32_t value) {
    if ((uint64_t)index * 4u + 4u <= rx6600_sdma_mmio_size) {
        rx6600_sdma_mmio[index] = value;
    }
}

static int rx6600_sdma_dma_alloc(dma_buffer_t *buf, size_t size) {
    if (!rx6600_api->dma_alloc) {
        return -1;
    }
    return rx6600_api->dma_alloc(buf, size, 4096u);
}

static int rx6600_sdma_lock(void) {
    for (uint32_t i = 0; i < 100000u; i++) {
        if (!__sync_lock_test_and_set(&rx6600_sdma.lock, 1)) {
            return 0;
        }
        __asm__ volatile("pause" ::: "memory");
    }
    return -1;
}

static void rx6600_sdma_unlock(void) {
    __sync_lock_release(&rx6600_sdma.lock);
}

static uint32_t rx6600_sdma_read(uint32_t index) {
    if ((uint64_t)index * 4u + 4u <= rx6600_sdma_mmio_size) {
        return rx6600_sdma_mmio[index];
    }
    return 0xFFFFFFFFu;
}

// Segment 1. Linux waits for this and an idle CP after RLC autoload.
#define RX6600_GC_CP_STAT           0x0F40u   // segment 0
#define RX6600_GC_BOOTLOAD_STATUS   0x4E8Du
#define RX6600_BOOTLOAD_COMPLETE    0x80000000u

static int rx6600_sdma_wait_autoload(void) {
    uint32_t status = 0, cp = 0;
    for (uint32_t ms = 0; ms < RX6600_SDMA_TIMEOUT_MS; ms++) {
        status = rx6600_sdma_read(rx6600_sdma_base1 +
                                  RX6600_GC_BOOTLOAD_STATUS);
        cp = rx6600_sdma_read(rx6600_sdma_base + RX6600_GC_CP_STAT);
        if (status != 0xFFFFFFFFu && (status & RX6600_BOOTLOAD_COMPLETE) &&
            cp == 0) {
            rx6600_log_string("[RX6600] RLC AUTOLOAD COMPLETE\n");
            return 0;
        }
        rx6600_api->sleep_ms(1);
    }
    rx6600_log_value("rlc bootload status: ", status);
    rx6600_log_value("cp stat: ", cp);
    return rx6600_fail_probe("RLC autoload not complete");
}

static uint32_t rx6600_sdma_ring_prepare(uint32_t dwords) {
    const uint32_t ring_dwords = RX6600_SDMA_RING_BYTES / 4u;
    uint32_t pos = rx6600_sdma.wptr & (ring_dwords - 1u);
    if (pos + dwords > ring_dwords) {
        uint32_t *ring = rx6600_sdma.ring.virt;
        while (pos < ring_dwords) {
            ring[pos++] = 0;
        }
        rx6600_sdma.wptr = 0;
        pos = 0;
    }
    return pos;
}

static void rx6600_sdma_ring_fence(uint32_t seq) {
    uint32_t *ring = rx6600_sdma.ring.virt;
    uint32_t count = 4u + (rx6600_ih_enabled() ? 2u : 0u);
    uint32_t pos = rx6600_sdma_ring_prepare(count);
    uint64_t addr = rx6600_sdma.fence.phys;

    ring[pos++] = RX6600_SDMA_OP_FENCE | (3u << 16);
    ring[pos++] = (uint32_t)addr;
    ring[pos++] = (uint32_t)(addr >> 32);
    ring[pos++] = seq;
    if (count > 4u) {
        ring[pos++] = RX6600_SDMA_OP_TRAP;
        ring[pos++] = 0;
    }
    rx6600_sdma.wptr = (rx6600_sdma.wptr + count) &
                       ((RX6600_SDMA_RING_BYTES / 4u) - 1u);
}

static int rx6600_sdma_submit_wait(void) {
    volatile uint32_t *fence = rx6600_sdma.fence.virt;
    fence[0] = 0;
    rx6600_sdma.trap_base = rx6600_ih_trap_sequence();
    rx6600_sdma_ring_fence(++fence[1]);
    rx6600_sdma_mfence();

    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR,
                      rx6600_sdma.wptr * 4u);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR_HI,
                      0);

    if (rx6600_ih_trap_ready()) {
        uint32_t sequence = rx6600_sdma.trap_base;
        for (uint32_t waited = 0; waited < RX6600_SDMA_IH_WAIT_MS;
             waited += RX6600_SDMA_IH_WAIT_SLICE_MS) {
            if (fence[0] == fence[1]) {
                return 0;
            }
            if (rx6600_ih_wait_trap(sequence,
                                   RX6600_SDMA_IH_WAIT_SLICE_MS) == 0) {
                sequence = rx6600_ih_trap_sequence();
                rx6600_sdma_mfence();
                if (fence[0] == fence[1]) {
                    return 0;
                }
            }
        }
    }
    for (uint32_t ms = 0; ms < RX6600_SDMA_TIMEOUT_MS; ms++) {
        rx6600_sdma_mfence();
        if (fence[0] == fence[1]) {
            return 0;
        }
        rx6600_api->sleep_ms(1);
    }
    return -1;
}

static void rx6600_sdma_ring_program(uint64_t ring_addr, uint64_t rptr_addr);

static int rx6600_sdma_ring_init(void) {
    dma_buffer_t *ring = &rx6600_sdma.ring;
    dma_buffer_t *rptr = &rx6600_sdma.rptr;
    dma_buffer_t *fence = &rx6600_sdma.fence;

    if (rx6600_sdma_dma_alloc(ring, RX6600_SDMA_RING_BYTES) != 0 ||
        rx6600_sdma_dma_alloc(rptr, 4096u) != 0 ||
        rx6600_sdma_dma_alloc(fence, 4096u) != 0) {
        return rx6600_fail_probe("SDMA ring allocation failed");
    }

    volatile uint32_t *rp = rptr->virt;
    rp[0] = 0;
    rp[1] = 0;
    volatile uint32_t *fp = fence->virt;
    fp[0] = 0;
    fp[1] = 0;
    for (uint32_t i = 0; i < RX6600_SDMA_RING_BYTES / 4u; i++) {
        ((uint32_t *)ring->virt)[i] = 0;
    }

    rx6600_sdma_ring_program(ring->phys, rptr->phys);
    return 0;
}

static void rx6600_sdma_ring_program(uint64_t ring_addr, uint64_t rptr_addr) {
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_CNTL, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_IB_CNTL, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_F32_CNTL,
                      RX6600_SDMA_F32_HALT);

    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_RPTR, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_RPTR_HI, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR_HI, 0);

    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_SEM_TIMER_CNTL, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR_CNTL, 0);

    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_BASE,
                      (uint32_t)(ring_addr >> 8));
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_BASE_HI,
                      (uint32_t)(ring_addr >> 40));

    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_RPTR_WB_LO,
                      (uint32_t)(rptr_addr & ~3u));
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_RPTR_WB_HI,
                      (uint32_t)(rptr_addr >> 32));
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR_CNTL, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_MINOR_PTR_UPDATE, 1);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_DOORBELL, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_DOORBELL_OFFSET, 0);

    uint32_t ring_size = rx6600_sdma_log2(
        RX6600_SDMA_RING_BYTES / 4u);
    uint32_t rb_cntl = (ring_size << 1) |
                       RX6600_SDMA_RPTR_WB_ENABLE |
                       RX6600_SDMA_RB_PRIV;
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_CNTL, rb_cntl);
    // Values found here, before our writes. Expected after a reset:
    // 0xD0000191, 0x10CEC00, 0xC2.
    rx6600_log_value("sdma utcl1 cntl was: ", rx6600_sdma_read(
                     rx6600_sdma_base + RX6600_SDMA_GFX_UTCL1_CNTL));
    rx6600_log_value("sdma utcl1 page was: ", rx6600_sdma_read(
                     rx6600_sdma_base + RX6600_SDMA_GFX_UTCL1_PAGE));
    rx6600_log_value("sdma cntl was: ", rx6600_sdma_read(
                     rx6600_sdma_base + RX6600_SDMA_CNTL));
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_UTCL1_CNTL,
                      RX6600_SDMA_UTCL1_CNTL_VALUE);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_UTCL1_PAGE,
                      RX6600_SDMA_UTCL1_PAGE_VALUE);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_CNTL,
                      RX6600_SDMA_CNTL_VALUE);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_MINOR_PTR_UPDATE, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_F32_CNTL, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_CNTL,
                      rb_cntl | RX6600_SDMA_RB_ENABLE);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_IB_CNTL, 1u);

    rx6600_sdma_mfence();
    rx6600_sdma.wptr = 0;
    rx6600_log_value("sdma status 0: ",
                     rx6600_sdma_read(rx6600_sdma_base +
                                      RX6600_SDMA_STATUS_REG));
    rx6600_log_value("sdma status 1: ",
                     rx6600_sdma_read(rx6600_sdma_base +
                                      RX6600_SDMA_STATUS1_REG));
    rx6600_log_value("sdma status 2: ",
                     rx6600_sdma_read(rx6600_sdma_base +
                                      RX6600_SDMA_STATUS2_REG));
    rx6600_log_value("sdma f32 cntl: ",
                     rx6600_sdma_read(rx6600_sdma_base +
                                      RX6600_SDMA_F32_CNTL));
    rx6600_log_value("sdma rb cntl: ",
                     rx6600_sdma_read(rx6600_sdma_base +
                                      RX6600_SDMA_GFX_RB_CNTL));
    rx6600_log_value("sdma rb rptr: ",
                     rx6600_sdma_read(rx6600_sdma_base +
                                      RX6600_SDMA_GFX_RB_RPTR));
    rx6600_log_value("sdma rb wptr: ",
                     rx6600_sdma_read(rx6600_sdma_base +
                                      RX6600_SDMA_GFX_RB_WPTR));
}

static int rx6600_sdma_vram_probe(volatile uint32_t *mmio,
                                  const struct rx6600_bases *b) {
    uint32_t fb_base = rx6600_sdma_read(b->gc + RX6600_GC_FB_LOCATION_BASE);
    if (fb_base == 0xFFFFFFFFu || !(fb_base & RX6600_FB_BASE_MASK)) {
        return rx6600_fail_probe("implausible FB base");
    }
    uint64_t mc = (uint64_t)(fb_base & RX6600_FB_BASE_MASK) << 24;
    uint64_t dst_mc = mc + RX6600_SDMA_PROBE_DST;

    // MM_INDEX/MM_DATA access, the same path that staged the PSP firmware.
    rx6600_write_vram(mmio, RX6600_SDMA_PROBE_RING, NULL,
                      RX6600_SDMA_RING_BYTES + 8192u);

    const uint32_t packet[5] = {
        RX6600_SDMA_OP_WRITE, (uint32_t)dst_mc, (uint32_t)(dst_mc >> 32),
        0, 0xDEADBEEFu
    };
    rx6600_write_vram(mmio, RX6600_SDMA_PROBE_RING,
                      (const uint8_t *)packet, sizeof(packet));

    rx6600_log_value("sdma probe ring mc: ", mc + RX6600_SDMA_PROBE_RING);
    rx6600_sdma_ring_program(mc + RX6600_SDMA_PROBE_RING,
                             mc + RX6600_SDMA_PROBE_RPTR);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR,
                      sizeof(packet));
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR_HI, 0);

    uint32_t got = 0;
    for (uint32_t ms = 0; ms < RX6600_SDMA_TIMEOUT_MS; ms++) {
        rx6600_read_vram(mmio, RX6600_SDMA_PROBE_DST, &got, 4);
        if (got == 0xDEADBEEFu) {
            break;
        }
        rx6600_api->sleep_ms(1);
    }

    rx6600_log_value("sdma probe dst: ", got);
    rx6600_log_value("sdma probe status: ", rx6600_sdma_read(
                     rx6600_sdma_base + RX6600_SDMA_STATUS_REG));
    rx6600_log_value("sdma probe rptr: ", rx6600_sdma_read(
                     rx6600_sdma_base + RX6600_SDMA_GFX_RB_RPTR));
    rx6600_log_value("sdma probe utcl1 rd status: ", rx6600_sdma_read(
                     rx6600_sdma_base + RX6600_SDMA_UTCL1_RD_STATUS));
    rx6600_log_value("sdma probe utcl1 rd xnack: ", rx6600_sdma_read(
                     rx6600_sdma_base + RX6600_SDMA_UTCL1_RD_XNACK0));

    // Never leave the engine running after the test.
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_CNTL, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_IB_CNTL, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_F32_CNTL,
                      RX6600_SDMA_F32_HALT);

    rx6600_sdma.probe_ok = got == 0xDEADBEEFu;
    rx6600_log_string(got == 0xDEADBEEFu
                      ? "[RX6600] SDMA VRAM probe PASSED\n"
                      : "[RX6600] SDMA VRAM probe FAILED\n");
    return 0;
}

// Visible test: one CONSTANT_FILL packet per row into the boot framebuffer,
// then a FENCE. Everything SDMA touches is in VRAM. Call only after the
// framebuffer was adopted, so the boot screen does not draw over the result.
#define RX6600_SDMA_RECT_X          16u
#define RX6600_SDMA_RECT_Y          16u
#define RX6600_SDMA_RECT_W          200u
#define RX6600_SDMA_RECT_H          120u
// Orange. The bytes differ, so a byte-sized fill would show the wrong colour.
#define RX6600_SDMA_RECT_COLOR      0x00FF8000u
#define RX6600_SDMA_RECT_FENCE      0x52454354u
#define RX6600_SDMA_RECT_SHOW_MS    3000u

static void rx6600_sdma_fill_test(const framebuffer_t *fb);
static void rx6600_gart_test(void);
static void rx6600_gart_bar_enable(void);
static void rx6600_sdma_restart(uint64_t ring_addr);
static void rx6600_blit_setup_and_test(const framebuffer_t *fb);
static void rx6600_sdma_sysring_enable(void);

static void rx6600_sdma_halt(void) {
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_CNTL, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_IB_CNTL, 0);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_F32_CNTL,
                      RX6600_SDMA_F32_HALT);
}

static void rx6600_sdma_rect_test(const framebuffer_t *fb, uint64_t vram_bar) {
    if (!rx6600_sdma.probe_ok) {
        return;
    }
    if (fb->bpp != 32 || fb->phys_addr < vram_bar ||
        fb->width < RX6600_SDMA_RECT_X + RX6600_SDMA_RECT_W + 1u ||
        fb->height < RX6600_SDMA_RECT_Y + RX6600_SDMA_RECT_H) {
        rx6600_log_string("[RX6600] SDMA rect test skipped: framebuffer unsuitable\n");
        return;
    }

    volatile uint32_t *mmio = rx6600_sdma_mmio;
    uint64_t mc = (uint64_t)(rx6600_sdma_read(rx6600_sdma_base +
                             RX6600_GC_FB_LOCATION_BASE) &
                             RX6600_FB_BASE_MASK) << 24;
    // BAR0 offset and VRAM offset are the same thing.
    uint64_t fb_off = fb->phys_addr - vram_bar;
    uint64_t first = fb_off + (uint64_t)RX6600_SDMA_RECT_Y * fb->pitch +
                     RX6600_SDMA_RECT_X * 4u;
    uint64_t last_row = first +
                        (uint64_t)(RX6600_SDMA_RECT_H - 1u) * fb->pitch;
    uint64_t outside = first + RX6600_SDMA_RECT_W * 4u;

    rx6600_write_vram(mmio, RX6600_SDMA_PROBE_RING, NULL,
                      RX6600_SDMA_RING_BYTES + 8192u);
    uint32_t bytes = 0;
    for (uint32_t row = 0; row < RX6600_SDMA_RECT_H; row++) {
        uint64_t dst = mc + first + (uint64_t)row * fb->pitch;
        const uint32_t fill[5] = {
            RX6600_SDMA_OP_CONST_FILL | RX6600_SDMA_FILL_DWORDS,
            (uint32_t)dst, (uint32_t)(dst >> 32),
            RX6600_SDMA_RECT_COLOR, RX6600_SDMA_RECT_W * 4u - 1u
        };
        rx6600_write_vram(mmio, RX6600_SDMA_PROBE_RING + bytes,
                          (const uint8_t *)fill, sizeof(fill));
        bytes += sizeof(fill);
    }
    uint64_t fence_mc = mc + RX6600_SDMA_PROBE_DST;
    const uint32_t fence_packet[4] = {
        RX6600_SDMA_OP_FENCE | (3u << 16), (uint32_t)fence_mc,
        (uint32_t)(fence_mc >> 32), RX6600_SDMA_RECT_FENCE
    };
    rx6600_write_vram(mmio, RX6600_SDMA_PROBE_RING + bytes,
                      (const uint8_t *)fence_packet, sizeof(fence_packet));
    bytes += sizeof(fence_packet);

    uint32_t before = 0;
    rx6600_read_vram(mmio, outside, &before, 4);

    // The probe left the engine halted: reset and program the ring again.
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GRBM_SOFT_RESET,
                      (1u << 23));
    rx6600_api->sleep_ms(1);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GRBM_SOFT_RESET, 0);
    rx6600_api->sleep_ms(1);
    rx6600_sdma_ring_program(mc + RX6600_SDMA_PROBE_RING,
                             mc + RX6600_SDMA_PROBE_RPTR);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR, bytes);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR_HI, 0);

    uint32_t fence = 0;
    for (uint32_t ms = 0; ms < RX6600_SDMA_TIMEOUT_MS; ms++) {
        rx6600_read_vram(mmio, RX6600_SDMA_PROBE_DST, &fence, 4);
        if (fence == RX6600_SDMA_RECT_FENCE) {
            break;
        }
        rx6600_api->sleep_ms(1);
    }

    // Four corners must have the colour, the pixel to the right must not move.
    const uint64_t corners[4] = {
        first, first + (RX6600_SDMA_RECT_W - 1u) * 4u,
        last_row, last_row + (RX6600_SDMA_RECT_W - 1u) * 4u
    };
    int good = fence == RX6600_SDMA_RECT_FENCE;
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t pixel = 0;
        rx6600_read_vram(mmio, corners[i], &pixel, 4);
        rx6600_log_value("sdma rect corner: ", pixel);
        if (pixel != RX6600_SDMA_RECT_COLOR) {
            good = 0;
        }
    }
    uint32_t after = 0;
    rx6600_read_vram(mmio, outside, &after, 4);
    if (after != before) {
        good = 0;
    }
    rx6600_log_value("sdma rect outside before: ", before);
    rx6600_log_value("sdma rect outside after: ", after);
    rx6600_log_value("sdma rect fence: ", fence);
    rx6600_log_value("sdma rect rptr: ", rx6600_sdma_read(
                     rx6600_sdma_base + RX6600_SDMA_GFX_RB_RPTR));
    rx6600_log_value("sdma rect wptr: ", bytes);

    if (!good) {
        rx6600_sdma_halt();
        rx6600_log_string("[RX6600] SDMA rect test FAILED\n");
        return;
    }
    rx6600_log_string("[RX6600] SDMA rect test PASSED\n");

    // Leave the engine running: GPU fills continue on this ring.
    // The fence slot still holds the rect test's marker. Waits compare
    // "fence >= seq", so a stale large value would look like instant success.
    rx6600_write_vram(mmio, RX6600_SDMA_PROBE_DST, NULL, 4u);
    rx6600_sdma.fill_wptr = bytes;
    rx6600_sdma.fill_fb_mc = mc;
    rx6600_sdma.fill_vram_bar = vram_bar;
    rx6600_sdma.fill_seq = 0;
    rx6600_sdma.fill_count = 0;
    rx6600_sdma.fill_ready = 1;
    rx6600_sdma_fill_test(fb);
    if (rx6600_sdma.level >= 5 && rx6600_sdma.fill_ready) {
        rx6600_gart_test();
        if (rx6600_sdma.gart_ready) {
            rx6600_gart_bar_enable();
        }
        if (rx6600_sdma.gart_ready) {
            rx6600_ih_init();
        }
        if (rx6600_sdma.gart_ready) {
            rx6600_sdma_sysring_enable();
        }
        if (rx6600_sdma.level >= 6 && rx6600_sdma.gart_ready) {
            rx6600_blit_setup_and_test(fb);
        }
        if (rx6600_sdma.gart_ready) {
            rx6600_ih_log_summary();
        }
    }
    // Keep the result on screen long enough to see.
    rx6600_api->sleep_ms(RX6600_SDMA_RECT_SHOW_MS);
}

static int rx6600_sdma_copy_test(void) {
    if (rx6600_sdma_dma_alloc(&rx6600_sdma.test_src,
                              RX6600_SDMA_TEST_BYTES) != 0 ||
        rx6600_sdma_dma_alloc(&rx6600_sdma.test_dst,
                              RX6600_SDMA_TEST_BYTES) != 0) {
        return rx6600_fail_probe("SDMA self-test allocation failed");
    }

    volatile uint32_t *src = rx6600_sdma.test_src.virt;
    volatile uint32_t *dst = rx6600_sdma.test_dst.virt;
    for (uint32_t i = 0; i < RX6600_SDMA_TEST_BYTES / 4u; i++) {
        src[i] = 0xC0DEC0DEu ^ i;
        dst[i] = 0;
    }

    if (rx6600_sdma_lock() != 0) {
        return rx6600_fail_probe("SDMA self-test lock timeout");
    }

    uint32_t *ring = rx6600_sdma.ring.virt;
    uint32_t write_pos = rx6600_sdma_ring_prepare(5u);
    ring[write_pos++] = RX6600_SDMA_OP_WRITE;
    ring[write_pos++] = (uint32_t)rx6600_sdma.test_dst.phys;
    ring[write_pos++] = (uint32_t)(rx6600_sdma.test_dst.phys >> 32);
    ring[write_pos++] = 0;
    ring[write_pos++] = 0xDEADBEEFu;
    rx6600_sdma.wptr = (rx6600_sdma.wptr + 5u) &
                       ((RX6600_SDMA_RING_BYTES / 4u) - 1u);
    rx6600_sdma_mfence();
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR,
                      rx6600_sdma.wptr * 4u);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR_HI, 0);
    int write_result = -1;
    for (uint32_t ms = 0; ms < RX6600_SDMA_TIMEOUT_MS; ms++) {
        rx6600_sdma_mfence();
        if (dst[0] == 0xDEADBEEFu) {
            write_result = 0;
            break;
        }
        rx6600_api->sleep_ms(1);
    }
    rx6600_sdma_unlock();
    if (write_result != 0) {
        rx6600_log_value("sdma status after write timeout: ",
                         rx6600_sdma_read(rx6600_sdma_base +
                                          RX6600_SDMA_STATUS_REG));
        rx6600_log_value("sdma rb rptr after write timeout: ",
                         rx6600_sdma_read(rx6600_sdma_base +
                                          RX6600_SDMA_GFX_RB_RPTR));
        rx6600_log_value("sdma rb wptr after write timeout: ",
                         rx6600_sdma_read(rx6600_sdma_base +
                                          RX6600_SDMA_GFX_RB_WPTR));
        return rx6600_fail_probe("SDMA ring write self-test timed out");
    }
    if (dst[0] != 0xDEADBEEFu) {
        return rx6600_fail_probe("SDMA ring write verification failed");
    }
    rx6600_log_string("[RX6600] SDMA ring write test passed\n");

    for (uint32_t i = 0; i < RX6600_SDMA_TEST_BYTES / 4u; i++) {
        dst[i] = 0;
    }
    if (rx6600_sdma_lock() != 0) {
        return rx6600_fail_probe("SDMA self-test lock timeout");
    }

    uint32_t pos = rx6600_sdma_ring_prepare(7u);
    ring[pos++] = RX6600_SDMA_OP_COPY | (RX6600_SDMA_SUBOP_LINEAR << 8);
    ring[pos++] = RX6600_SDMA_TEST_BYTES - 1u;
    ring[pos++] = 0;
    ring[pos++] = (uint32_t)rx6600_sdma.test_src.phys;
    ring[pos++] = (uint32_t)(rx6600_sdma.test_src.phys >> 32);
    ring[pos++] = (uint32_t)rx6600_sdma.test_dst.phys;
    ring[pos++] = (uint32_t)(rx6600_sdma.test_dst.phys >> 32);
    rx6600_sdma.wptr = (rx6600_sdma.wptr + 7u) &
                       ((RX6600_SDMA_RING_BYTES / 4u) - 1u);
    int result = rx6600_sdma_submit_wait();
    rx6600_sdma_unlock();
    if (result != 0) {
        return rx6600_fail_probe("SDMA copy/fence self-test timed out");
    }

    rx6600_sdma_mfence();
    for (uint32_t i = 0; i < RX6600_SDMA_TEST_BYTES / 4u; i++) {
        if (dst[i] != (0xC0DEC0DEu ^ i)) {
            return rx6600_fail_probe("SDMA copy verification failed");
        }
    }
    rx6600_log_string("[RX6600] SDMA copy/fence self-test passed\n");
    return 0;
}

// GFX memory hub, which SDMA goes through to reach memory. Segment 0.
// Follows gfxhub_v2_1.c, reduced to what VRAM access by MC address needs.
#define RX6600_GCVM_L2_CNTL          0x15BCu
#define RX6600_GCVM_L2_CNTL2         0x15BDu
#define RX6600_GCVM_FAULT_STATUS     0x15C8u
#define RX6600_GCVM_FAULT_ADDR       0x15C9u
#define RX6600_GCVM_CONTEXT0_CNTL    0x15FCu
#define RX6600_GCMC_FB_OFFSET        0x16E7u
#define RX6600_GCMC_DEFAULT_LSB      0x16E8u
#define RX6600_GCMC_DEFAULT_MSB      0x16E9u
#define RX6600_GCMC_FB_TOP           0x16FDu
#define RX6600_GCMC_AGP_TOP          0x16FEu
#define RX6600_GCMC_AGP_BOT          0x16FFu
#define RX6600_GCMC_AGP_BASE         0x1700u
#define RX6600_GCMC_APERTURE_LOW     0x1701u
#define RX6600_GCMC_APERTURE_HIGH    0x1702u
#define RX6600_GCMC_L1_TLB_CNTL      0x1703u
// RX6600_GFXHUB_SCRATCH: see rx6600_vram.c

static void rx6600_gfxhub_reg(const char *name, uint32_t reg) {
    rx6600_log_value(name, rx6600_sdma_read(rx6600_sdma_base + reg));
}

static void rx6600_gfxhub_log(void) {
    rx6600_gfxhub_reg("hub fb base: ", RX6600_GC_FB_LOCATION_BASE);
    rx6600_gfxhub_reg("hub fb top: ", RX6600_GCMC_FB_TOP);
    rx6600_gfxhub_reg("hub fb offset: ", RX6600_GCMC_FB_OFFSET);
    rx6600_gfxhub_reg("hub aperture low: ", RX6600_GCMC_APERTURE_LOW);
    rx6600_gfxhub_reg("hub aperture high: ", RX6600_GCMC_APERTURE_HIGH);
    rx6600_gfxhub_reg("hub l1 tlb cntl: ", RX6600_GCMC_L1_TLB_CNTL);
    rx6600_gfxhub_reg("hub l2 cntl: ", RX6600_GCVM_L2_CNTL);
    rx6600_gfxhub_reg("hub context0 cntl: ", RX6600_GCVM_CONTEXT0_CNTL);
    rx6600_gfxhub_reg("hub fault status: ", RX6600_GCVM_FAULT_STATUS);
    rx6600_gfxhub_reg("hub fault addr: ", RX6600_GCVM_FAULT_ADDR);
}

static int rx6600_gfxhub_init(void) {
    uint32_t base = rx6600_sdma_read(rx6600_sdma_base +
                                     RX6600_GC_FB_LOCATION_BASE);
    uint32_t top = rx6600_sdma_read(rx6600_sdma_base + RX6600_GCMC_FB_TOP);
    uint32_t off = rx6600_sdma_read(rx6600_sdma_base + RX6600_GCMC_FB_OFFSET);
    if (base == 0xFFFFFFFFu || top == 0xFFFFFFFFu || off == 0xFFFFFFFFu) {
        return rx6600_fail_probe("hub registers unreadable");
    }
    base &= RX6600_FB_BASE_MASK;
    top &= RX6600_FB_BASE_MASK;
    if (!base || top < base) {
        return rx6600_fail_probe("implausible FB range");
    }
    uint64_t fb_start = (uint64_t)base << 24;
    uint64_t fb_end = ((uint64_t)top << 24) | 0xFFFFFFu;
    uint64_t page = ((uint64_t)(off & RX6600_FB_BASE_MASK) << 24) +
                    RX6600_GFXHUB_SCRATCH;
    uint32_t b = rx6600_sdma_base;

    // No AGP window: bottom above top.
    rx6600_sdma_write(b + RX6600_GCMC_AGP_BASE, 0);
    rx6600_sdma_write(b + RX6600_GCMC_AGP_BOT, 0x00FFFFFFu);
    rx6600_sdma_write(b + RX6600_GCMC_AGP_TOP, 0);
    rx6600_sdma_write(b + RX6600_GCMC_APERTURE_LOW,
                      (uint32_t)(fb_start >> 18));
    rx6600_sdma_write(b + RX6600_GCMC_APERTURE_HIGH,
                      (uint32_t)(fb_end >> 18));
    rx6600_sdma_write(b + RX6600_GCMC_DEFAULT_LSB, (uint32_t)(page >> 12));
    rx6600_sdma_write(b + RX6600_GCMC_DEFAULT_MSB, (uint32_t)(page >> 44));

    // L1 TLB on, system access mode 3, advanced driver model, uncached.
    uint32_t v = rx6600_sdma_read(b + RX6600_GCMC_L1_TLB_CNTL);
    v &= ~((1u << 0) | (3u << 3) | (1u << 5) | (1u << 6) | (7u << 11));
    v |= (1u << 0) | (3u << 3) | (1u << 6) | (3u << 11);
    rx6600_sdma_write(b + RX6600_GCMC_L1_TLB_CNTL, v);

    v = rx6600_sdma_read(b + RX6600_GCVM_L2_CNTL);
    rx6600_sdma_write(b + RX6600_GCVM_L2_CNTL, v | 1u);
    v = rx6600_sdma_read(b + RX6600_GCVM_L2_CNTL2);
    rx6600_sdma_write(b + RX6600_GCVM_L2_CNTL2, v | 3u);  // invalidate L1, L2
    v = rx6600_sdma_read(b + RX6600_GCVM_CONTEXT0_CNTL);
    rx6600_sdma_write(b + RX6600_GCVM_CONTEXT0_CNTL, (v & ~6u) | 1u);

    rx6600_log_string("[RX6600] gfxhub programmed\n");
    return 0;
}

// How far to go, from a one-digit file in the firmware folder, so a hang can
// be undone from another OS without rebuilding. No file means 0.
// 0 off, 1 wait for autoload, 2 also reset the engine, 3 also run the probe,
// 4 the same with the GFX memory hub set up first, 5 also set up GART and
// copy to and from system memory.
// 7 and 8 also enable the display dump. 9 also starts the display
// microcontroller (DMUB).
#define RX6600_SDMA_LEVEL_FILE      "rx6600_sdma_level.txt"

static uint32_t rx6600_sdma_level(void) {
    char text[16] = {0};
    size_t len = 0;
    if (rx6600_api->fs_read_firmware_file(RX6600_SDMA_LEVEL_FILE, text,
                                          sizeof(text), &len) != 0 ||
        len == 0 || text[0] < '0' || text[0] > '9') {
        return 0;
    }
    return (uint32_t)(text[0] - '0');
}

static int rx6600_sdma_init(volatile uint32_t *mmio, uint64_t size,
                            const struct rx6600_bases *b) {
    rx6600_sdma_mmio = mmio;
    rx6600_sdma_mmio_size = size;
    rx6600_sdma_base = b->gc;
    rx6600_sdma_base1 = b->gc1;
    rx6600_sdma.gc_version = b->gc_version;
    rx6600_sdma.mmhub = b->mmhub;
    rx6600_sdma.mmhub_version = b->mmhub_version;
    rx6600_sdma.osssys = b->osssys;
    rx6600_sdma.osssys_version = b->osssys_version;
    rx6600_sdma.nbio2 = b->nbio2;
    rx6600_sdma.nbio2_version = b->nbio2_version;
    rx6600_sdma.hdp_flush_reg = b->nbio2 ? b->nbio2 + RX6600_NBIO_HDP_FLUSH : 0;
    rx6600_sdma.ready = 0;

    if (!RX6600_SDMA_ENABLE_HW ||
        !rx6600_sdma_base1 ||
        ((uint64_t)rx6600_sdma_base1 + 0x5882u) * 4u > size) {
        rx6600_log_string("[RX6600] SDMA disabled: switched off or segment unavailable\n");
        return 0;
    }

    uint32_t level = rx6600_sdma_level();
    rx6600_log_value("sdma test level: ", level);
    rx6600_sdma.level = level;
    if (level == 0) {
        return 0;
    }

    if (rx6600_sdma_wait_autoload() != 0) {
        rx6600_log_string("[RX6600] SDMA acceleration disabled\n");
        return -1;
    }

    rx6600_gfxhub_log();
    if (level < 2) {
        return 0;
    }
    if (level >= 4) {
        if (rx6600_gfxhub_init() != 0) {
            return -1;
        }
        rx6600_gfxhub_log();
    }

    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GRBM_SOFT_RESET,
                      (1u << 23));
    rx6600_api->sleep_ms(1);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GRBM_SOFT_RESET, 0);
    rx6600_api->sleep_ms(1);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_F32_CNTL, 0);

    if (level < 3) {
        rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_F32_CNTL,
                          RX6600_SDMA_F32_HALT);
        rx6600_log_string("[RX6600] SDMA reset done\n");
        return 0;
    }

    if (RX6600_SDMA_VRAM_PROBE) {
        if (rx6600_api->pci_enable_bus_mastering) {
            pci_device_t *dev = rx6600_find_device();
            if (dev) {
                rx6600_api->pci_enable_bus_mastering(dev);
            }
        }
        int probe = rx6600_sdma_vram_probe(mmio, b);
        // Seen on hardware: the engine sometimes reads all zero right after
        // start on one boot and works on the next. Reset it and try again.
        for (uint32_t retry = 1; retry <= 3u && probe == 0 &&
             !rx6600_sdma.probe_ok; retry++) {
            rx6600_log_value("sdma probe retry: ", retry);
            rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GRBM_SOFT_RESET,
                              (1u << 23));
            rx6600_api->sleep_ms(10);
            rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GRBM_SOFT_RESET,
                              0);
            rx6600_api->sleep_ms(50);
            probe = rx6600_sdma_vram_probe(mmio, b);
        }
        rx6600_gfxhub_log();
        return probe;
    }

    if (rx6600_sdma_dma_alloc(&rx6600_sdma.staging,
                              RX6600_SDMA_STAGING_BYTES) != 0) {
        return rx6600_fail_probe("SDMA staging allocation failed");
    }

    if (rx6600_api->pci_enable_memory_space) {
        pci_device_t *dev = rx6600_find_device();
        if (dev) {
            rx6600_api->pci_enable_memory_space(dev);
        }
    }
    if (rx6600_api->pci_enable_bus_mastering) {
        pci_device_t *dev = rx6600_find_device();
        if (dev) {
            rx6600_api->pci_enable_bus_mastering(dev);
        }
    }

    if (rx6600_sdma_ring_init() != 0) {
        rx6600_log_string("[RX6600] SDMA ring unavailable\n");
        return -1;
    }
    if (rx6600_sdma_copy_test() != 0) {
        rx6600_log_string("[RX6600] SDMA acceleration disabled\n");
        return -1;
    }
    rx6600_sdma.ready = 1;
    rx6600_log_string("[RX6600] hardware SDMA acceleration ready\n");
    return 0;
}

static __attribute__((unused)) int rx6600_sdma_ready(void) {
    return rx6600_sdma.ready;
}

static void rx6600_flush(const framebuffer_t *fb,
                         uint32_t x, uint32_t y,
                         uint32_t width, uint32_t height) {
    (void)fb;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
    // Push out any pixels still sitting in the write-combining buffers.
    __asm__ volatile("sfence" ::: "memory");
    if (!rx6600_sdma.ready || rx6600_sdma_lock() != 0) {
        return;
    }
    (void)rx6600_sdma_submit_wait();
    rx6600_sdma_unlock();
}

static __attribute__((unused)) int rx6600_sdma_blit(const void *src_pixels, uint32_t src_pitch,
                            uint64_t dst_phys, uint32_t dst_pitch,
                            uint32_t row_bytes, uint32_t height) {
    if (!rx6600_sdma.ready || !src_pixels ||
        row_bytes == 0 || row_bytes > RX6600_SDMA_STAGING_BYTES) {
        return -1;
    }
    if (rx6600_sdma_lock() != 0) {
        return -1;
    }

    const uint8_t *src = src_pixels;
    volatile uint8_t *staging = rx6600_sdma.staging.virt;
    int result = 0;
    for (uint32_t row = 0; row < height; row++) {
        for (uint32_t i = 0; i < row_bytes; i++) {
            staging[i] = src[i];
        }
        rx6600_sdma_mfence();

        uint32_t *ring = rx6600_sdma.ring.virt;
        uint32_t pos = rx6600_sdma_ring_prepare(7u);
        ring[pos++] = RX6600_SDMA_OP_COPY |
                      (RX6600_SDMA_SUBOP_LINEAR << 8);
        ring[pos++] = row_bytes - 1u;
        ring[pos++] = 0;
        ring[pos++] = (uint32_t)rx6600_sdma.staging.phys;
        ring[pos++] = (uint32_t)(rx6600_sdma.staging.phys >> 32);
        ring[pos++] = (uint32_t)(dst_phys + (uint64_t)row * dst_pitch);
        ring[pos++] = (uint32_t)((dst_phys +
                                  (uint64_t)row * dst_pitch) >> 32);
        rx6600_sdma.wptr = (rx6600_sdma.wptr + 7u) &
                           ((RX6600_SDMA_RING_BYTES / 4u) - 1u);
        src += src_pitch;
    }

    if (rx6600_sdma_submit_wait() != 0) {
        result = -1;
    }
    rx6600_sdma_unlock();
    return result;
}

// GPU fill. The ring stays in VRAM and is written through MM_INDEX, so it
// needs neither GART nor an HDP flush. The caller holds the SDMA lock.
#define RX6600_SDMA_FILL_BATCH_ROWS 1024u
#define RX6600_SDMA_FILL_SPINS      2000u

static void rx6600_sdma_fill_emit(const uint32_t *dwords, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        // A packet may wrap around the end of the ring.
        uint32_t pos = (uint32_t)(rx6600_sdma.fill_wptr &
                                  (RX6600_SDMA_RING_BYTES - 1u));
        if (rx6600_sdma.sring) {
            rx6600_sdma.sring[pos / 4u] = dwords[i];
        } else {
            rx6600_write_vram(rx6600_sdma_mmio, RX6600_SDMA_PROBE_RING + pos,
                              (const uint8_t *)&dwords[i], 4u);
        }
        rx6600_sdma.fill_wptr += 4u;
    }
}

static void rx6600_sdma_fill_packet(uint64_t dst, uint32_t bytes,
                                    uint32_t pixel) {
    const uint32_t packet[5] = {
        RX6600_SDMA_OP_CONST_FILL | RX6600_SDMA_FILL_DWORDS,
        (uint32_t)dst, (uint32_t)(dst >> 32), pixel, bytes - 1u
    };
    rx6600_sdma_fill_emit(packet, 5);
}

// Appends a fence and starts the engine on everything queued. Returns the
// fence number; rx6600_sdma_wait() waits for it. Same steps as before, just
// split in two so the blit can keep one batch running while it prepares the next.
static uint32_t rx6600_sdma_kick(void) {
    uint64_t fence_mc = rx6600_sdma.fill_fb_mc + RX6600_SDMA_PROBE_DST;
    uint32_t seq = ++rx6600_sdma.fill_seq;
    const uint32_t packet[4] = {
        RX6600_SDMA_OP_FENCE | (3u << 16), (uint32_t)fence_mc,
        (uint32_t)(fence_mc >> 32), seq
    };
    rx6600_sdma_fill_emit(packet, 4);
    if (rx6600_ih_enabled()) {
        const uint32_t trap[2] = { RX6600_SDMA_OP_TRAP, 0 };
        rx6600_sdma_fill_emit(trap, 2);
    }
    rx6600_sdma.trap_base = rx6600_ih_trap_sequence();

    // Earlier CPU writes to the framebuffer must not land after the fill.
    rx6600_sdma_mfence();
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR,
                      (uint32_t)rx6600_sdma.fill_wptr);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GFX_RB_WPTR_HI,
                      (uint32_t)(rx6600_sdma.fill_wptr >> 32));
    return seq;
}

// Waits until the fence has reached seq. The engine runs in order, so a newer
// fence also means every older batch is done.
static int rx6600_sdma_wait(uint32_t seq) {
    if (rx6600_ih_trap_ready()) {
        uint32_t sequence = rx6600_sdma.trap_base;
        for (uint32_t waited = 0; waited < RX6600_SDMA_IH_WAIT_MS;
             waited += RX6600_SDMA_IH_WAIT_SLICE_MS) {
            uint32_t done = 0;
            rx6600_read_vram(rx6600_sdma_mmio, RX6600_SDMA_PROBE_DST,
                             &done, 4);
            if ((int32_t)(done - seq) >= 0) {
                return 0;
            }
            if (rx6600_ih_wait_trap(sequence,
                                   RX6600_SDMA_IH_WAIT_SLICE_MS) == 0) {
                sequence = rx6600_ih_trap_sequence();
                rx6600_read_vram(rx6600_sdma_mmio, RX6600_SDMA_PROBE_DST,
                                 &done, 4);
                if ((int32_t)(done - seq) >= 0) {
                    return 0;
                }
            }
        }
    }
    // Spin first: a fill is far shorter than one sleep.
    uint32_t done = 0;
    for (uint32_t i = 0;
         i < RX6600_SDMA_FILL_SPINS + RX6600_SDMA_TIMEOUT_MS; i++) {
        rx6600_read_vram(rx6600_sdma_mmio, RX6600_SDMA_PROBE_DST, &done, 4);
        if ((int32_t)(done - seq) >= 0) {
            return 0;
        }
        if (i >= RX6600_SDMA_FILL_SPINS) {
            rx6600_api->sleep_ms(1);
        }
    }
    return -1;
}

static int rx6600_sdma_fill_submit(void) {
    return rx6600_sdma_wait(rx6600_sdma_kick());
}

static int rx6600_sdma_fill(const framebuffer_t *fb, uint32_t x, uint32_t y,
                            uint32_t width, uint32_t height, uint32_t pixel) {
    if (!rx6600_sdma.fill_ready ||
        fb->phys_addr < rx6600_sdma.fill_vram_bar ||
        rx6600_sdma_lock() != 0) {
        return -1;
    }

    uint64_t dst = rx6600_sdma.fill_fb_mc +
                   (fb->phys_addr - rx6600_sdma.fill_vram_bar) +
                   (uint64_t)y * fb->pitch + (uint64_t)x * 4u;
    int result = 0;
    if (x == 0 && (uint64_t)width * 4u == fb->pitch) {
        // Rows touch each other: one packet covers the whole rectangle.
        rx6600_sdma_fill_packet(dst, fb->pitch * height, pixel);
        result = rx6600_sdma_fill_submit();
    } else {
        for (uint32_t row = 0; row < height && result == 0;) {
            for (uint32_t n = 0;
                 n < RX6600_SDMA_FILL_BATCH_ROWS && row < height; n++, row++) {
                rx6600_sdma_fill_packet(dst + (uint64_t)row * fb->pitch,
                                        width * 4u, pixel);
            }
            result = rx6600_sdma_fill_submit();
        }
    }

    if (result == 0) {
        rx6600_sdma.fill_count++;
    } else {
        rx6600_sdma.fill_ready = 0;
        rx6600_sdma_halt();
        rx6600_log_string("[RX6600] SDMA fill timed out, using the CPU from now on\n");
    }
    rx6600_sdma_unlock();
    return result;
}

// Screen-to-screen copy upwards (console scrolling), done by the GPU so the
// CPU never has to read VRAM back. Only moves rows up in the same columns;
// anything else returns -1. Each batch is at most as tall as the distance
// moved, so no packet reads rows that the same batch writes.
static int rx6600_blit_rect32(const framebuffer_t *fb,
                              uint32_t src_x, uint32_t src_y,
                              uint32_t dst_x, uint32_t dst_y,
                              uint32_t width, uint32_t height) {
    if (!fb || fb->bpp != 32 || src_x != dst_x || src_y <= dst_y ||
        !width || !height || (uint64_t)src_x + width > fb->width ||
        (uint64_t)src_y + height > fb->height ||
        !rx6600_sdma.fill_ready ||
        fb->phys_addr < rx6600_sdma.fill_vram_bar ||
        rx6600_sdma_lock() != 0) {
        return -1;
    }

    uint64_t base = rx6600_sdma.fill_fb_mc +
                    (fb->phys_addr - rx6600_sdma.fill_vram_bar) +
                    (uint64_t)src_x * 4u;
    uint32_t shift = src_y - dst_y;
    uint32_t row_bytes = width * 4u;
    int contiguous = row_bytes == fb->pitch;    // full width, no padding
    int result = 0;

    for (uint32_t done = 0; done < height && result == 0;) {
        uint32_t rows = height - done;
        if (rows > shift) rows = shift;
        if (rows > 64u) rows = 64u;
        uint32_t packets = contiguous ? 1u : rows;
        for (uint32_t i = 0; i < packets; i++) {
            uint64_t src = base + (uint64_t)(src_y + done + i) * fb->pitch;
            uint64_t dst = base + (uint64_t)(dst_y + done + i) * fb->pitch;
            const uint32_t packet[7] = {
                RX6600_SDMA_OP_COPY | (RX6600_SDMA_SUBOP_LINEAR << 8),
                (contiguous ? row_bytes * rows : row_bytes) - 1u, 0,
                (uint32_t)src, (uint32_t)(src >> 32),
                (uint32_t)dst, (uint32_t)(dst >> 32)
            };
            rx6600_sdma_fill_emit(packet, 7);
        }
        result = rx6600_sdma_fill_submit();
        done += rows;
    }
    if (result != 0) {
        rx6600_sdma.fill_ready = 0;
        rx6600_log_string("[RX6600] GPU scroll timed out, GPU fills off\n");
    }
    rx6600_sdma_unlock();
    return result;
}

// The kernel copies our descriptor before the engine is fully tested, so this
// hook must always fill: on any GPU problem the CPU does it.
static int rx6600_fill_rect32_native(const framebuffer_t *fb,
                                     uint32_t x, uint32_t y,
                                     uint32_t width, uint32_t height,
                                     uint32_t native_pixel) {
    if (!fb || !fb->addr || fb->bpp != 32 ||
        x >= fb->width || y >= fb->height) {
        return -1;
    }
    if ((uint64_t)x + width > fb->width) {
        width = fb->width - x;
    }
    if ((uint64_t)y + height > fb->height) {
        height = fb->height - y;
    }
    if (width == 0 || height == 0) {
        return 0;
    }
    if (rx6600_sdma_fill(fb, x, y, width, height, native_pixel) == 0) {
        return 0;
    }

    for (uint32_t row = 0; row < height; row++) {
        volatile uint32_t *line = (volatile uint32_t *)
            ((uint8_t *)fb->addr + (uint64_t)(y + row) * fb->pitch) + x;
        for (uint32_t col = 0; col < width; col++) {
            line[col] = native_pixel;
        }
    }
    return 0;
}

// Six colour bars near the bottom, drawn often enough to wrap the ring.
#define RX6600_SDMA_BARS        6u
#define RX6600_SDMA_BAR_W       100u
#define RX6600_SDMA_BAR_H       60u
#define RX6600_SDMA_BAR_ROUNDS  12u

static void rx6600_sdma_fill_test(const framebuffer_t *fb) {
    static const uint32_t colors[RX6600_SDMA_BARS] = {
        0x00FF0000u, 0x0000FF00u, 0x000000FFu,
        0x00FFFF00u, 0x0000FFFFu, 0x00FF00FFu,
    };
    if (fb->width < 16u + RX6600_SDMA_BARS * (RX6600_SDMA_BAR_W + 4u) ||
        fb->height < RX6600_SDMA_BAR_H + 16u) {
        return;
    }
    uint32_t y = fb->height - RX6600_SDMA_BAR_H - 16u;

    for (uint32_t round = 0; round < RX6600_SDMA_BAR_ROUNDS; round++) {
        for (uint32_t i = 0; i < RX6600_SDMA_BARS; i++) {
            rx6600_fill_rect32_native(fb, 16u + i * (RX6600_SDMA_BAR_W + 4u),
                                      y, RX6600_SDMA_BAR_W, RX6600_SDMA_BAR_H,
                                      colors[i]);
        }
    }

    // The CPU fallback would also colour the pixels, so count GPU fills too.
    int good = rx6600_sdma.fill_count ==
               RX6600_SDMA_BARS * RX6600_SDMA_BAR_ROUNDS;
    uint64_t base = fb->phys_addr - rx6600_sdma.fill_vram_bar;
    for (uint32_t i = 0; i < RX6600_SDMA_BARS; i++) {
        uint64_t first = base + (uint64_t)y * fb->pitch +
                         (uint64_t)(16u + i * (RX6600_SDMA_BAR_W + 4u)) * 4u;
        uint64_t last = first +
                        (uint64_t)(RX6600_SDMA_BAR_H - 1u) * fb->pitch +
                        (RX6600_SDMA_BAR_W - 1u) * 4u;
        uint32_t a = 0, b = 0;
        rx6600_read_vram(rx6600_sdma_mmio, first, &a, 4);
        rx6600_read_vram(rx6600_sdma_mmio, last, &b, 4);
        if (a != colors[i] || b != colors[i]) {
            rx6600_log_value("sdma fill test bad bar: ", i);
            good = 0;
        }
    }
    rx6600_log_value("sdma fill test gpu fills: ", rx6600_sdma.fill_count);
    rx6600_log_value("sdma fill test ring bytes: ", rx6600_sdma.fill_wptr);
    rx6600_log_string(good ? "[RX6600] SDMA fill test PASSED\n"
                           : "[RX6600] SDMA fill test FAILED\n");
}

// GART: the manager is in amd_gart.c. Here are its hooks into this driver and
// the tests. Extends rx6600_gfxhub_init, which runs first.
// RX6600_GART_VRAM_TEST: see rx6600_vram.c
#define RX6600_GART_TEST_BYTES          (16u << 10)     // four pages
#define RX6600_GART_TEST_PAGES          (RX6600_GART_TEST_BYTES / 4096u)

static uint64_t rx6600_gart_test_va;    // source pages, then destination pages

static void rx6600_gart_vram_write(uint64_t offset, const void *src,
                                   uint32_t len) {
    rx6600_write_vram(rx6600_sdma_mmio, offset, src, len);
}

static uint64_t rx6600_gart_vram_alloc(uint64_t size, uint64_t align,
                                       const char *name) {
    return rx6600_vram_alloc(size, align, 0, name);
}

static void rx6600_gart_vram_free(uint64_t offset) {
    (void)rx6600_vram_free(offset);
}

static void *rx6600_gart_kmalloc(size_t size) {
    return rx6600_api->kmalloc(size);
}

static void rx6600_gart_kfree(void *p) {
    rx6600_api->kfree(p);
}

static void rx6600_gart_sleep(uint64_t ms) {
    rx6600_api->sleep_ms(ms);
}

static struct amd_gart_io rx6600_gart_io = {
    .rreg = rx6600_sdma_read,
    .wreg = rx6600_sdma_write,
    .vram_write = rx6600_gart_vram_write,
    .vram_alloc = rx6600_gart_vram_alloc,
    .vram_free = rx6600_gart_vram_free,
    .alloc = rx6600_gart_kmalloc,
    .free = rx6600_gart_kfree,
    .sleep_ms = rx6600_gart_sleep,
    .log = rx6600_log_string,
    .log_value = rx6600_log_value,
};

static void rx6600_gart_copy_packet(uint64_t src, uint64_t dst,
                                    uint32_t bytes) {
    const uint32_t packet[7] = {
        RX6600_SDMA_OP_COPY | (RX6600_SDMA_SUBOP_LINEAR << 8), bytes - 1u, 0,
        (uint32_t)src, (uint32_t)(src >> 32),
        (uint32_t)dst, (uint32_t)(dst >> 32)
    };
    rx6600_sdma_fill_emit(packet, 7);
}

// Stops using the engine after a failed test.
static void rx6600_gart_fail(const char *what) {
    rx6600_log_string(what);
    amd_gart_log_fault();
}

// System memory to VRAM, then VRAM back to a second system buffer.
static void rx6600_gart_test(void) {
    if (rx6600_sdma_dma_alloc(&rx6600_sdma.gart_src,
                              RX6600_GART_TEST_BYTES) != 0 ||
        rx6600_sdma_dma_alloc(&rx6600_sdma.gart_dst,
                              RX6600_GART_TEST_BYTES) != 0 ||
        rx6600_sdma_dma_alloc(&rx6600_sdma.gart_dummy, 4096u) != 0) {
        rx6600_log_string("[RX6600] GART test: allocation failed\n");
        return;
    }
    volatile uint32_t *src = rx6600_sdma.gart_src.virt;
    volatile uint32_t *dst = rx6600_sdma.gart_dst.virt;
    for (uint32_t i = 0; i < RX6600_GART_TEST_BYTES / 4u; i++) {
        src[i] = 0xC0DE0000u | i;
        dst[i] = 0;
    }
    rx6600_log_value("gart src phys: ", rx6600_sdma.gart_src.phys);
    rx6600_log_value("gart dst phys: ", rx6600_sdma.gart_dst.phys);

    if (rx6600_sdma_lock() != 0) {
        rx6600_log_string("[RX6600] GART test: engine busy\n");
        return;
    }
    rx6600_gart_io.virt_to_phys = rx6600_api->virt_to_phys;
    if (amd_gart_init(&rx6600_gart_io, rx6600_sdma_base,
                      rx6600_sdma.gc_version,
                      rx6600_sdma.mmhub,
                      rx6600_sdma.mmhub_version,
                      rx6600_sdma.gart_dummy.phys) != 0) {
        rx6600_log_string("[RX6600] GART unavailable\n");
        rx6600_sdma_unlock();
        return;
    }
    rx6600_gart_test_va = amd_gart_alloc(2u * RX6600_GART_TEST_PAGES);
    if (!rx6600_gart_test_va ||
        amd_gart_map(rx6600_gart_test_va, rx6600_sdma.gart_src.phys,
                     RX6600_GART_TEST_PAGES) != 0 ||
        amd_gart_map(rx6600_gart_test_va + RX6600_GART_TEST_BYTES,
                     rx6600_sdma.gart_dst.phys, RX6600_GART_TEST_PAGES) != 0 ||
        amd_gart_flush() != 0) {
        rx6600_log_string("[RX6600] GART test: mapping failed\n");
        rx6600_sdma_unlock();
        return;
    }
    rx6600_log_string("[RX6600] GART enabled\n");

    uint64_t vram_mc = rx6600_sdma.fill_fb_mc + RX6600_GART_VRAM_TEST;
    rx6600_write_vram(rx6600_sdma_mmio, RX6600_GART_VRAM_TEST, NULL,
                      RX6600_GART_TEST_BYTES);
    rx6600_gart_copy_packet(rx6600_gart_test_va, vram_mc,
                            RX6600_GART_TEST_BYTES);
    int good = rx6600_sdma_fill_submit() == 0;
    if (good) {
        for (uint32_t i = 0; good && i < RX6600_GART_TEST_BYTES / 4u; i++) {
            uint32_t value = 0;
            rx6600_read_vram(rx6600_sdma_mmio,
                             RX6600_GART_VRAM_TEST + (uint64_t)i * 4u,
                             &value, 4);
            if (value != (0xC0DE0000u | i)) {
                rx6600_log_value("gart bad dword: ", i);
                rx6600_log_value("gart got: ", value);
                good = 0;
            }
        }
    }
    if (!good) {
        rx6600_gart_fail("[RX6600] GART read from system memory FAILED\n");
    } else {
        rx6600_log_string("[RX6600] GART read from system memory PASSED\n");
        rx6600_gart_copy_packet(vram_mc,
                                rx6600_gart_test_va + RX6600_GART_TEST_BYTES,
                                RX6600_GART_TEST_BYTES);
        good = rx6600_sdma_fill_submit() == 0;
        rx6600_sdma_mfence();
        for (uint32_t i = 0; good && i < RX6600_GART_TEST_BYTES / 4u; i++) {
            if (dst[i] != (0xC0DE0000u | i)) {
                rx6600_log_value("gart bad dword: ", i);
                good = 0;
            }
        }
        if (good) {
            rx6600_log_string("[RX6600] GART write to system memory PASSED\n");
        } else {
            rx6600_gart_fail("[RX6600] GART write to system memory FAILED\n");
        }
    }

    rx6600_sdma.gart_ready = good;
    if (!good) {
        rx6600_sdma.fill_ready = 0;
        rx6600_sdma_halt();
    }
    rx6600_sdma_unlock();
}

// Points the test window at a buffer, has the GPU copy it to VRAM, and checks
// that the pattern of exactly that buffer arrived. A stale table entry or TLB
// shows the other buffer's pattern. Call with the SDMA lock held.
static int rx6600_gart_remap_check(uint64_t phys, uint32_t pattern) {
    uint64_t vram_mc = rx6600_sdma.fill_fb_mc + RX6600_GART_VRAM_TEST;
    if (amd_gart_map(rx6600_gart_test_va, phys, RX6600_GART_TEST_PAGES) != 0 ||
        amd_gart_flush() != 0) {
        return -1;
    }
    rx6600_write_vram(rx6600_sdma_mmio, RX6600_GART_VRAM_TEST, NULL,
                      RX6600_GART_TEST_BYTES);
    rx6600_gart_copy_packet(rx6600_gart_test_va, vram_mc,
                            RX6600_GART_TEST_BYTES);
    if (rx6600_sdma_fill_submit() != 0) {
        return -1;
    }
    for (uint32_t i = 0; i < RX6600_GART_TEST_BYTES / 4u; i++) {
        uint32_t value = 0;
        rx6600_read_vram(rx6600_sdma_mmio,
                         RX6600_GART_VRAM_TEST + (uint64_t)i * 4u, &value, 4);
        if (value != (pattern | i)) {
            rx6600_log_value("gart remap bad dword: ", i);
            rx6600_log_value("gart remap got: ", value);
            return -1;
        }
    }
    return 0;
}

// Writes the page table through the BAR from now on, if that passes a test.
static void rx6600_gart_bar_enable(void) {
    uint32_t reg = rx6600_sdma.hdp_flush_reg;
    uint64_t bytes = (uint64_t)amd_gart.pages * 8u;
    // rx6600_sdma_write drops out-of-range writes silently, so check here.
    if (!reg || ((uint64_t)reg + 1u) * 4u > rx6600_sdma_mmio_size) {
        rx6600_log_string("[RX6600] gart bar: off (no HDP flush register)\n");
        return;
    }
    if (amd_gart.table + bytes > rx6600_vram.visible) {
        rx6600_log_string("[RX6600] gart bar: off (table outside the BAR)\n");
        return;
    }
    volatile void *map = rx6600_api->ioremap_guarded(
        rx6600_sdma.fill_vram_bar + amd_gart.table, bytes);
    if (!map) {
        rx6600_log_string("[RX6600] gart bar: off (mapping failed)\n");
        return;
    }
    volatile uint32_t *other = rx6600_sdma.gart_dst.virt;
    for (uint32_t i = 0; i < RX6600_GART_TEST_BYTES / 4u; i++) {
        other[i] = 0xBA500000u | i;
    }
    if (rx6600_sdma_lock() != 0) {
        rx6600_log_string("[RX6600] gart bar: off (engine busy)\n");
        return;
    }
    rx6600_log_value("gart hdp flush register: ", reg);

    // The window points at gart_src now, so every round changes the entries.
    int good = amd_gart_use_bar(map, reg, RX6600_REG_CONFIG_MEMSIZE) == 0;
    for (uint32_t round = 0; good && round < 4u; round++) {
        int src = round & 1u;
        good = rx6600_gart_remap_check(
                   src ? rx6600_sdma.gart_src.phys : rx6600_sdma.gart_dst.phys,
                   src ? 0xC0DE0000u : 0xBA500000u) == 0;
    }

    if (good) {
        rx6600_log_string("[RX6600] gart bar: PASSED, table written through the BAR\n");
    } else {
        rx6600_log_string("[RX6600] gart bar: FAILED, back to MM_INDEX\n");
        amd_gart_log_fault();
        int mm = amd_gart_use_mm();
        // The engine may be stuck on the failed copy: start it again.
        rx6600_sdma_restart(rx6600_sdma.fill_fb_mc + RX6600_SDMA_PROBE_RING);
        if (mm != 0 || rx6600_gart_remap_check(rx6600_sdma.gart_dst.phys,
                                               0xBA500000u) != 0) {
            rx6600_log_string("[RX6600] gart bar: GART does not recover, GPU fills off\n");
            rx6600_sdma.gart_ready = 0;
            rx6600_sdma.fill_ready = 0;
            rx6600_sdma_halt();
        }
    }
    rx6600_sdma_unlock();
}

// ---------------------------------------------------------------------------
// The ring in system memory.
//
// Linux allocates every ring from the GTT domain (amdgpu_ring_init in
// amdgpu_ring.c): system memory, mapped through the GART. The CPU writes
// packets with ordinary cached stores and the GPU reads them snooped, so no
// HDP flush is needed. A ring in VRAM written through the BAR would need one,
// because BAR writes sit in the HDP write cache.
//
// Until now the ring lived in VRAM and every dword cost two uncached register
// writes (MM_INDEX, MM_DATA). A window blit sends one packet per row, which is
// why it lost to the CPU. In system memory the same packets are plain stores.
//
// Off unless the firmware folder holds rx6600_sdma_sysring.txt starting with
// "1". It switches only after the GART test passed, checks itself with a fill,
// and goes back to the VRAM ring if that fails.
// ---------------------------------------------------------------------------
#define RX6600_SRING_PAGES          (RX6600_SDMA_RING_BYTES / 4096u)
#define RX6600_SRING_FLAG_FILE      "rx6600_sdma_sysring.txt"
#define RX6600_SRING_PATTERN        0x4D595353u
#define RX6600_SRING_TEST_BYTES     64u

static int rx6600_sdma_flag(const char *file) {
    char text[16] = {0};
    size_t len = 0;
    return rx6600_api->fs_read_firmware_file(file, text, sizeof(text),
                                             &len) == 0 &&
           len > 0 && text[0] == '1';
}

// Resets the engine and starts it on the ring at ring_addr. Its own pointers
// start at 0 again, so the byte counter does too. Call with the SDMA lock held.
static void rx6600_sdma_restart(uint64_t ring_addr) {
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GRBM_SOFT_RESET, (1u << 23));
    rx6600_api->sleep_ms(1);
    rx6600_sdma_write(rx6600_sdma_base + RX6600_SDMA_GRBM_SOFT_RESET, 0);
    rx6600_api->sleep_ms(1);
    rx6600_sdma_ring_program(ring_addr,
                             rx6600_sdma.fill_fb_mc + RX6600_SDMA_PROBE_RPTR);
    rx6600_sdma.fill_wptr = 0;
}

// One fill into the spare VRAM test area, checked through MM_INDEX. A fence
// alone would only prove the engine read the ring, this also proves it read
// the right packet.
static int rx6600_sdma_sysring_test(void) {
    rx6600_write_vram(rx6600_sdma_mmio, RX6600_GART_VRAM_TEST, NULL,
                      RX6600_SRING_TEST_BYTES);
    rx6600_sdma_fill_packet(rx6600_sdma.fill_fb_mc + RX6600_GART_VRAM_TEST,
                            RX6600_SRING_TEST_BYTES, RX6600_SRING_PATTERN);
    if (rx6600_sdma_fill_submit() != 0) {
        return -1;
    }
    for (uint32_t i = 0; i < RX6600_SRING_TEST_BYTES / 4u; i++) {
        uint32_t value = 0;
        rx6600_read_vram(rx6600_sdma_mmio,
                         RX6600_GART_VRAM_TEST + (uint64_t)i * 4u, &value, 4);
        if (value != RX6600_SRING_PATTERN) {
            return -1;
        }
    }
    return 0;
}

static void rx6600_sdma_sysring_enable(void) {
    if (!rx6600_sdma_flag(RX6600_SRING_FLAG_FILE)) {
        rx6600_log_string("[RX6600] sysring: off (no flag file)\n");
        return;
    }
    if (!rx6600_sdma.gart_ready || !rx6600_sdma.fill_ready ||
        rx6600_sdma.sring) {
        return;
    }
    dma_buffer_t *buf = &rx6600_sdma.sring_buf;
    if (rx6600_sdma_dma_alloc(buf, RX6600_SDMA_RING_BYTES) != 0) {
        rx6600_log_string("[RX6600] sysring: allocation failed\n");
        return;
    }
    volatile uint32_t *ring = buf->virt;
    for (uint32_t i = 0; i < RX6600_SDMA_RING_BYTES / 4u; i++) {
        ring[i] = 0;
    }
    rx6600_log_value("sysring phys: ", buf->phys);

    if (rx6600_sdma_lock() != 0) {
        rx6600_log_string("[RX6600] sysring: engine busy\n");
        return;
    }
    uint64_t va = amd_gart_alloc(RX6600_SRING_PAGES);
    if (!va || amd_gart_map(va, buf->phys, RX6600_SRING_PAGES) != 0 ||
        amd_gart_flush() != 0) {
        // The engine was not touched: it is still on the VRAM ring.
        rx6600_sdma_unlock();
        return;
    }
    rx6600_log_value("sysring gpu address: ", va);

    rx6600_sdma.sring = ring;
    rx6600_sdma_restart(va);
    if (rx6600_sdma_sysring_test() == 0) {
        rx6600_log_string("[RX6600] sysring: PASSED, ring is in system memory\n");
        rx6600_sdma_unlock();
        return;
    }

    rx6600_log_string("[RX6600] sysring: FAILED, back to the VRAM ring\n");
    amd_gart_log_fault();
    rx6600_sdma.sring = NULL;
    rx6600_sdma_restart(rx6600_sdma.fill_fb_mc + RX6600_SDMA_PROBE_RING);
    if (rx6600_sdma_sysring_test() != 0) {
        rx6600_log_string("[RX6600] sysring: VRAM ring does not recover, GPU fills off\n");
        rx6600_sdma.fill_ready = 0;
        rx6600_sdma.blit_gpu_ok = 0;
        rx6600_sdma_halt();
    }
    rx6600_sdma_unlock();
}

// ---------------------------------------------------------------------------
// GPU blit: pixels in system memory -> framebuffer in VRAM, with no CPU copy.
//
// The caller's buffer is contiguous in kernel virtual memory but not in
// physical memory. Each of its pages is looked up and entered into the GART,
// which gives the GPU one contiguous view of the buffer, and SDMA reads it
// directly. The entries are snooped, so the CPU cache needs no flush.
//
// The GART manager keeps a copy of the table. A buffer that is presented again
// and again (a backbuffer) finds its entries already in place: no table writes,
// no TLB flush.
//
// The blit is synchronous: the caller may reuse its pixels when we return.
// ---------------------------------------------------------------------------
#define RX6600_BLIT_MAX_PACKET      (2u << 20)
// Packets per fence: 1024 * 7 dwords, well inside the 16384 dword ring.
#define RX6600_BLIT_BATCH           1024u
// Below this a GPU round trip costs more than copying.
#define RX6600_BLIT_MIN_BYTES       (64u << 10)
#define RX6600_BLIT_TEST_ROWS       128u
#define RX6600_BLIT_TEST_WINDOW_W   512u
#define RX6600_BLIT_TEST_ITERS      4u

static uint64_t rx6600_blit_va;         // our range in the GART
static uint32_t rx6600_blit_pages;      // its size, from the framebuffer

static inline uint64_t rx6600_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline void rx6600_copy_bytes(void *dst, const void *src, size_t n) {
    __asm__ volatile("rep movsb" : "+D"(dst), "+S"(src), "+c"(n) :: "memory");
}

// Same as rx6600_sdma_fill_emit, minus the MM_INDEX_HI write: the ring is far
// below 2 GiB and every VRAM helper leaves MM_INDEX_HI at 0.
static void rx6600_blit_emit(const uint32_t *dwords, uint32_t count) {
    volatile uint32_t *mmio = rx6600_sdma_mmio;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t pos = (uint32_t)(rx6600_sdma.fill_wptr &
                                  (RX6600_SDMA_RING_BYTES - 1u));
        if (rx6600_sdma.sring) {
            rx6600_sdma.sring[pos / 4u] = dwords[i];
        } else {
            rx6600_mm_lock();
            mmio[RX6600_REG_MM_INDEX] =
                (uint32_t)(RX6600_SDMA_PROBE_RING + pos) | RX6600_MM_INDEX_VRAM;
            mmio[RX6600_REG_MM_DATA] = dwords[i];
            rx6600_mm_unlock();
        }
        rx6600_sdma.fill_wptr += 4u;
    }
}

static void rx6600_blit_packet(uint64_t src, uint64_t dst, uint32_t bytes) {
    const uint32_t packet[7] = {
        RX6600_SDMA_OP_COPY | (RX6600_SDMA_SUBOP_LINEAR << 8), bytes - 1u, 0,
        (uint32_t)src, (uint32_t)(src >> 32),
        (uint32_t)dst, (uint32_t)(dst >> 32)
    };
    rx6600_blit_emit(packet, 7);
}

// Copies pixels the plain way, for the CPU reference and as the fallback.
static void rx6600_cpu_blit(const framebuffer_t *fb, uint32_t x, uint32_t y,
                            const void *src_pixels, uint32_t src_pitch,
                            uint32_t width, uint32_t height) {
    const uint8_t *src = src_pixels;
    uint8_t *dst = (uint8_t *)fb->addr + (uint64_t)y * fb->pitch +
                   (uint64_t)x * 4u;
    for (uint32_t row = 0; row < height; row++) {
        rx6600_copy_bytes(dst, src, (size_t)width * 4u);
        src += src_pitch;
        dst += fb->pitch;
    }
}

// Points the blit window at the pages holding [src, src + span). Returns 0 when
// the GPU can read them. Call with the SDMA lock held.
static int rx6600_blit_map(const uint8_t *src, uint64_t span) {
    uint64_t va = (uint64_t)(uintptr_t)src;
    uint64_t first = va & ~0xFFFull;
    uint64_t pages = ((va + span - 1u - first) >> 12) + 1u;
    if (pages > rx6600_blit_pages ||
        amd_gart_map_kernel(rx6600_blit_va, first, (uint32_t)pages) != 0) {
        return -1;
    }
    if (amd_gart_flush() != 0) {
        // Do not pay the timeout again on every blit.
        rx6600_sdma.blit_ready = 0;
        rx6600_sdma.blit_gpu_ok = 0;
        return -1;
    }
    return 0;
}

// Returns 0 when the GPU did the whole copy. Any other value means the caller
// must do the rectangle on the CPU (copying it twice is harmless).
static int rx6600_gpu_blit(const framebuffer_t *fb, uint32_t x, uint32_t y,
                           const void *src_pixels, uint32_t src_pitch,
                           uint32_t width, uint32_t height) {
    const uint8_t *src = src_pixels;
    uint64_t va = (uint64_t)(uintptr_t)src_pixels;
    uint32_t row_bytes = width * 4u;
    // Kernel addresses only, dword aligned.
    if (!rx6600_sdma.blit_ready || !rx6600_sdma.fill_ready ||
        fb->phys_addr < rx6600_sdma.fill_vram_bar ||
        row_bytes == 0 || height == 0 || va < 0xFFFF800000000000ull ||
        (va & 3u) || (src_pitch & 3u)) {
        return -1;
    }
    if (rx6600_sdma_lock() != 0) {
        return -1;
    }
    if (rx6600_blit_map(src, (uint64_t)(height - 1u) * src_pitch +
                             row_bytes) != 0) {
        rx6600_sdma_unlock();
        return -1;
    }

    uint64_t src_mc = rx6600_blit_va + (va & 0xFFFu);
    uint64_t dst_mc = rx6600_sdma.fill_fb_mc +
                      (fb->phys_addr - rx6600_sdma.fill_vram_bar) +
                      (uint64_t)y * fb->pitch + (uint64_t)x * 4u;
    int result = 0;

    rx6600_sdma_mmio[RX6600_REG_MM_INDEX_HI] = 0;

    if (src_pitch == row_bytes && fb->pitch == row_bytes) {
        // Rows touch each other on both sides: a few long packets.
        uint64_t left = (uint64_t)row_bytes * height;
        while (left) {
            uint32_t n = left > RX6600_BLIT_MAX_PACKET
                             ? RX6600_BLIT_MAX_PACKET : (uint32_t)left;
            rx6600_blit_packet(src_mc, dst_mc, n);
            src_mc += n;
            dst_mc += n;
            left -= n;
        }
    } else {
        for (uint32_t row = 0; row < height; row++) {
            if (row && row % RX6600_BLIT_BATCH == 0 &&
                rx6600_sdma_wait(rx6600_sdma_kick()) != 0) {
                result = -1;
                break;
            }
            rx6600_blit_packet(src_mc + (uint64_t)row * src_pitch,
                               dst_mc + (uint64_t)row * fb->pitch, row_bytes);
        }
    }

    if (result == 0) {
        result = rx6600_sdma_wait(rx6600_sdma_kick());
    }
    if (result != 0) {
        rx6600_sdma.fill_ready = 0;
        rx6600_sdma.blit_gpu_ok = 0;
        rx6600_sdma_halt();
        rx6600_log_string("[RX6600] SDMA blit timed out, using the CPU from now on\n");
    }
    rx6600_sdma_unlock();
    return result;
}

// What the driver's blit_buffer hook calls. Returns 0 once the pixels are on
// screen, whichever processor put them there.
static int rx6600_blit_to_fb(const framebuffer_t *fb, uint32_t x, uint32_t y,
                             const void *src_pixels, uint32_t src_pitch,
                             uint32_t width, uint32_t height) {
    if (!fb->addr) {
        return -1;
    }
    uint32_t row_bytes = width * 4u;
    int whole_rows = src_pitch == row_bytes && fb->pitch == row_bytes;
    if (rx6600_sdma.blit_gpu_ok &&
        (uint64_t)row_bytes * height >= RX6600_BLIT_MIN_BYTES &&
        (whole_rows ? rx6600_sdma.blit_full_ok : rx6600_sdma.blit_window_ok) &&
        rx6600_gpu_blit(fb, x, y, src_pixels, src_pitch, width, height) == 0) {
        rx6600_sdma.blit_gpu_count++;
        return 0;
    }
    rx6600_cpu_blit(fb, x, y, src_pixels, src_pitch, width, height);
    rx6600_sdma.blit_cpu_count++;
    return 0;
}

// One test rectangle: GPU blit (timed and checked), then the CPU doing the same
// copy (timed). The source comes from kmalloc, like real callers' buffers, and
// does not start on a page boundary. The first GPU blit writes the GART entries
// ("first"), the later ones reuse them ("repeat"). Returns 1 when the GPU's
// pixels were all correct.
static int rx6600_blit_run_test(const framebuffer_t *fb, const char *name,
                                uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                uint64_t *gpu_cycles, uint64_t *cpu_cycles) {
    uint32_t *raw = rx6600_api->kmalloc((size_t)w * h * 4u + 128u);
    if (!raw) {
        rx6600_log_string("[RX6600] GPU blit test: source allocation failed\n");
        return 0;
    }
    uint32_t *src = (uint32_t *)(((uintptr_t)raw + 3u) & ~(uintptr_t)3u) + 17;
    for (uint32_t r = 0; r < h; r++) {
        for (uint32_t c = 0; c < w; c++) {
            src[(size_t)r * w + c] =
                ((c * 255u / (w > 1u ? w - 1u : 1u)) << 16) |
                ((r * 255u / (h > 1u ? h - 1u : 1u)) << 8) | 0x40u;
        }
    }

    // Clear the target, so pixels left from an earlier boot cannot pass.
    for (uint32_t r = 0; r < h; r++) {
        volatile uint32_t *row = (volatile uint32_t *)
            ((uint8_t *)fb->addr + (uint64_t)(y + r) * fb->pitch) + x;
        for (uint32_t c = 0; c < w; c++) {
            row[c] = 0;
        }
    }
    __asm__ volatile("sfence" ::: "memory");

    rx6600_log_string(name);
    rx6600_log_value("  blit bytes: ", (uint64_t)w * h * 4u);

    uint64_t first = 0, repeat = 0;
    int good = 1;
    for (uint32_t i = 0; i < RX6600_BLIT_TEST_ITERS && good; i++) {
        uint64_t t0 = rx6600_rdtsc();
        int rc = rx6600_gpu_blit(fb, x, y, src, w * 4u, w, h);
        uint64_t took = rx6600_rdtsc() - t0;
        if (i == 0) {
            first = took;
        } else {
            repeat += took;
        }
        if (rc != 0) {
            rx6600_log_value("  gpu blit failed, rc: ", (uint64_t)(int64_t)rc);
            good = 0;
        }
    }
    *gpu_cycles = repeat / (RX6600_BLIT_TEST_ITERS - 1u);

    // Compare first, middle and last pixel of every row (through MM_INDEX, so
    // this reads what the GPU wrote and not a CPU cache).
    uint64_t base = (fb->phys_addr - rx6600_sdma.fill_vram_bar) +
                    (uint64_t)y * fb->pitch + (uint64_t)x * 4u;
    const uint32_t cols[3] = {0, w / 2u, w - 1u};
    for (uint32_t r = 0; good && r < h; r++) {
        for (uint32_t k = 0; k < 3u; k++) {
            uint32_t got = 0;
            rx6600_read_vram(rx6600_sdma_mmio,
                             base + (uint64_t)r * fb->pitch +
                             (uint64_t)cols[k] * 4u, &got, 4);
            uint32_t want = src[(size_t)r * w + cols[k]];
            if (got != want) {
                rx6600_log_value("  blit bad row: ", r);
                rx6600_log_value("  blit bad col: ", cols[k]);
                rx6600_log_value("  blit got: ", got);
                rx6600_log_value("  blit want: ", want);
                good = 0;
                break;
            }
        }
    }

    uint64_t total = 0;
    for (uint32_t i = 0; i < RX6600_BLIT_TEST_ITERS; i++) {
        uint64_t t0 = rx6600_rdtsc();
        rx6600_cpu_blit(fb, x, y, src, w * 4u, w, h);
        total += rx6600_rdtsc() - t0;
    }
    *cpu_cycles = total / RX6600_BLIT_TEST_ITERS;

    rx6600_log_value("  gpu cycles, first blit: ", first);
    rx6600_log_value("  gpu cycles, repeat blit: ", *gpu_cycles);
    rx6600_log_value("  cpu cycles per blit: ", *cpu_cycles);

    rx6600_api->kfree(raw);
    return good;
}

// Needs the GART window from the level 5 test to be up and working.
static void rx6600_blit_setup_and_test(const framebuffer_t *fb) {
    const uint32_t need_height = RX6600_SDMA_BAR_H + 16u + 8u +
                                 2u * (RX6600_BLIT_TEST_ROWS + 8u);
    if (fb->bpp != 32 || !fb->addr || fb->phys_addr < rx6600_sdma.fill_vram_bar ||
        fb->width < 16u + RX6600_BLIT_TEST_WINDOW_W ||
        (uint64_t)fb->width * 4u > fb->pitch || fb->height < need_height) {
        rx6600_log_string("[RX6600] GPU blit test skipped: framebuffer unsuitable\n");
        return;
    }
    if (!rx6600_api->virt_to_phys || !rx6600_api->kmalloc ||
        !rx6600_api->kfree) {
        rx6600_log_string("[RX6600] GPU blit: kernel API missing\n");
        return;
    }
    // Room for a source twice the size of the screen (padded pitch), but never
    // more than a quarter of the window.
    rx6600_blit_pages = (uint32_t)(((uint64_t)fb->pitch * fb->height * 2u +
                                    4095u) >> 12) + 1u;
    if (rx6600_blit_pages > amd_gart.pages / 4u) {
        rx6600_blit_pages = amd_gart.pages / 4u;
    }
    rx6600_blit_va = amd_gart_alloc(rx6600_blit_pages);
    if (!rx6600_blit_va) {
        rx6600_log_string("[RX6600] GPU blit: no GART space\n");
        return;
    }
    rx6600_sdma.blit_ready = 1;

    uint32_t y_a = fb->height - RX6600_SDMA_BAR_H - 16u - 8u -
                   RX6600_BLIT_TEST_ROWS;
    uint32_t y_b = y_a - 8u - RX6600_BLIT_TEST_ROWS;
    uint64_t gpu_full = 0, cpu_full = 0, gpu_win = 0, cpu_win = 0;

    int ok_full = rx6600_blit_run_test(
        fb, "[RX6600] blit test full width\n", 0, y_a, fb->width,
        RX6600_BLIT_TEST_ROWS, &gpu_full, &cpu_full);
    int ok_win = ok_full && rx6600_blit_run_test(
        fb, "[RX6600] blit test window\n", 16u, y_b,
        RX6600_BLIT_TEST_WINDOW_W, RX6600_BLIT_TEST_ROWS, &gpu_win, &cpu_win);

    if (!ok_full || !ok_win || !rx6600_sdma.fill_ready) {
        rx6600_sdma.blit_ready = 0;
        rx6600_sdma.blit_gpu_ok = 0;
        rx6600_log_string("[RX6600] GPU blit test FAILED\n");
        return;
    }
    rx6600_log_string("[RX6600] GPU blit test PASSED\n");

    // Each shape takes the GPU path only if it measured faster.
    rx6600_sdma.blit_full_ok = gpu_full < cpu_full;
    rx6600_sdma.blit_window_ok = gpu_win < cpu_win;
    rx6600_sdma.blit_gpu_ok = rx6600_sdma.blit_full_ok ||
                              rx6600_sdma.blit_window_ok;
    rx6600_log_string(rx6600_sdma.blit_full_ok
        ? "[RX6600] full-row blits: GPU\n" : "[RX6600] full-row blits: CPU\n");
    rx6600_log_string(rx6600_sdma.blit_window_ok
        ? "[RX6600] window blits: GPU\n" : "[RX6600] window blits: CPU\n");
}