// SPDX-License-Identifier: BSD-2-Clause

/* Included by rx6600_sqrm.c.
 *
 * GART for AMD GC 10.3.x discrete GPUs (RDNA2), VMID 0, on the GFX hub.
 *
 * Nothing here depends on a particular card. The register base comes from IP
 * discovery, the VRAM range from the hub's own registers, and the window size
 * and address are computed from those the way Linux does it. The driver is
 * reached only through struct amd_gart_io, so this file can be reused.
 *
 * Follows these Linux amdgpu files (all MIT licensed):
 *   gmc_v10_0.c      gmc_v10_0_mc_init, _gart_init, _flush_gpu_tlb
 *   amdgpu_gmc.c     amdgpu_gmc_gart_location, amdgpu_gmc_pd_addr
 *   amdgpu_gart.c    amdgpu_gart_map, _unbind, _invalidate_tlb
 *   gfxhub_v2_1.c    gfxhub_v2_1_gart_enable
 * Register offsets: gc_10_3_0_offset.h, all in GC segment 0.
 *
 * The page table is one level, in VRAM. It starts out written through
 * MM_INDEX/MM_DATA, which bypasses the HDP write cache. amd_gart_use_bar()
 * switches to what Linux does: one 64-bit store per entry through the VRAM BAR,
 * then an HDP flush (amdgpu_hdp_generic_flush) before the TLB invalidation.
 *
 * MMHUB context 0 is also programmed here because OSS/IH is an MMHUB client.
 * Per-process page tables (VMID 1..15) are not used.
 *
 * The system aperture and L1 TLB must already be programmed. Thread context only.
 */

#define AMD_GART_GCVM_L2_CNTL               0x15BCu
#define AMD_GART_GCVM_L2_CNTL2              0x15BDu
#define AMD_GART_GCVM_L2_CNTL3              0x15BEu
#define AMD_GART_GCVM_FAULT_CNTL            0x15C4u
#define AMD_GART_GCVM_FAULT_CNTL2           0x15C5u
#define AMD_GART_GCVM_FAULT_DEFAULT_LO      0x15CBu
#define AMD_GART_GCVM_FAULT_DEFAULT_HI      0x15CCu
#define AMD_GART_GCVM_IDENTITY_LOW_LO       0x15CEu
#define AMD_GART_GCVM_IDENTITY_LOW_HI       0x15CFu
#define AMD_GART_GCVM_IDENTITY_HIGH_LO      0x15D0u
#define AMD_GART_GCVM_IDENTITY_HIGH_HI      0x15D1u
#define AMD_GART_GCVM_IDENTITY_OFFSET_LO    0x15D2u
#define AMD_GART_GCVM_IDENTITY_OFFSET_HI    0x15D3u
#define AMD_GART_GCVM_L2_CNTL4              0x15D4u
#define AMD_GART_GCVM_L2_CNTL5              0x15DCu
#define AMD_GART_GCVM_CONTEXT0_CNTL         0x15FCu
#define AMD_GART_GCVM_INV17_REQ             0x1630u   // engine 17 is the GART's
#define AMD_GART_GCVM_INV17_ACK             0x1642u
#define AMD_GART_GCVM_INV0_RANGE_LO         0x1643u   // 2 registers per engine
#define AMD_GART_GCVM_PT_BASE_LO            0x1667u
#define AMD_GART_GCVM_PT_BASE_HI            0x1668u
#define AMD_GART_GCVM_PT_START_LO           0x1687u
#define AMD_GART_GCVM_PT_START_HI           0x1688u
#define AMD_GART_GCVM_PT_END_LO             0x16A7u
#define AMD_GART_GCVM_PT_END_HI             0x16A8u
#define AMD_GART_GCMC_FB_OFFSET             0x16E7u
#define AMD_GART_GCMC_FB_BASE               0x16FCu
#define AMD_GART_GCMC_FB_TOP                0x16FDu

struct amd_gart_mmhub_regs {
    uint32_t l2_cntl, l2_cntl2, l2_cntl3, l2_cntl4, l2_cntl5;
    uint32_t fault_cntl2, fault_status, fault_addr_lo, fault_addr_hi;
    uint32_t fault_default_lo, fault_default_hi;
    uint32_t context0_cntl, inv_req, inv_ack;
    uint32_t pt_base_lo, pt_base_hi, pt_start_lo, pt_start_hi;
    uint32_t pt_end_lo, pt_end_hi;
    uint32_t agp_top, agp_bot, agp_base;
    uint32_t aperture_low, aperture_high, aperture_default_ls;
    uint32_t aperture_default_ms, l1_tlb_cntl;
    uint32_t identity_low_lo, identity_low_hi;
    uint32_t identity_high_lo, identity_high_hi;
    uint32_t identity_offset_lo, identity_offset_hi;
    uint32_t inv_range_lo, inv_range_hi, inv_range_distance;
};

static const struct amd_gart_mmhub_regs amd_gart_mmhub_v20 = {
    0x0680u, 0x0681u, 0x0682u, 0x0698u, 0x06A1u,
    0x0689u, 0x068Cu, 0x068Du, 0x068Eu, 0x068Fu, 0x0690u,
    0x06C0u, 0x06E3u, 0x06F5u,
    0x072Bu, 0x072Cu, 0x074Bu, 0x074Cu, 0x076Bu, 0x076Cu,
    0x086Eu, 0x086Fu, 0x0870u, 0x0871u, 0x0872u, 0x0858u,
    0x0859u, 0x0873u,
    0x0692u, 0x0693u, 0x0694u, 0x0695u, 0x0696u, 0x0697u,
    0x0707u, 0x0708u, 2u
};

static const struct amd_gart_mmhub_regs amd_gart_mmhub_v23 = {
    0x0700u, 0x0701u, 0x0702u, 0x0718u, 0x0720u,
    0x0709u, 0x070Cu, 0x070Du, 0x070Eu, 0x070Fu, 0x0710u,
    0x0740u, 0x0A01u, 0x0A02u,
    0x0940u, 0x0941u, 0x0942u, 0x0943u, 0x0944u, 0x0945u,
    0x08EEu, 0x08EFu, 0x08F0u, 0x08F1u, 0x08F2u, 0x08D8u,
    0x08D9u, 0x08F3u,
    0x0712u, 0x0713u, 0x0714u, 0x0715u, 0x0716u, 0x0717u,
    0x0A03u, 0x0A04u, 8u
};

// VALID, SYSTEM, SNOOPED, EXECUTABLE, READABLE, WRITEABLE, MTYPE UC (3).
#define AMD_GART_PTE_FLAGS                  0x0003000000000077ull
// VMID 0, flush type 0: L2 PTEs and PDE0..2, L1 PTEs.
#define AMD_GART_INVALIDATE_REQ             0x00F80001u

#define AMD_GART_PAGE                       4096ull
#define AMD_GART_4G                         (1ull << 32)
// 48-bit MC addresses, kept below the hole in the middle of the space.
#define AMD_GART_MAX_MC                     0x00007FFFFFFFFFFFull

struct amd_gart_io {
    uint32_t (*rreg)(uint32_t dword_index);
    void (*wreg)(uint32_t dword_index, uint32_t value);
    // src == NULL writes zeros.
    void (*vram_write)(uint64_t offset, const void *src, uint32_t len);
    // Returns a VRAM offset, or ~0 on failure.
    uint64_t (*vram_alloc)(uint64_t size, uint64_t align, const char *name);
    void (*vram_free)(uint64_t offset);
    void *(*alloc)(size_t size);
    void (*free)(void *p);
    uint64_t (*virt_to_phys)(uint64_t virt);
    void (*sleep_ms)(uint64_t ms);
    void (*log)(const char *s);
    void (*log_value)(const char *label, uint64_t value);
};

static struct {
    const struct amd_gart_io *io;
    uint32_t gc_base;       // GC segment 0, from IP discovery
    uint32_t mmhub_base;    // MMHUB segment 0
    uint32_t mmhub_version;
    const struct amd_gart_mmhub_regs *mmhub_regs;
    uint64_t start, size;   // GPU address window
    uint32_t pages;
    uint64_t table;         // VRAM offset of the page table
    uint64_t *shadow;       // copy of the table
    volatile uint64_t *bar;     // CPU mapping of the table, NULL: MM_INDEX
    uint32_t hdp_flush_reg;     // absolute dword index, 0 until known
    uint32_t hdp_post_reg;      // any harmless register, read to post the flush
    uint64_t *used;         // one bit per page of the window
    uint32_t dirty;         // PTEs written since the last TLB flush
    volatile int lock;
    int ready;
} amd_gart;

static void amd_gart_lock(void) {
    while (__sync_lock_test_and_set(&amd_gart.lock, 1)) {
        __asm__ volatile("pause" ::: "memory");
    }
}

static void amd_gart_unlock(void) {
    __sync_lock_release(&amd_gart.lock);
}

static uint32_t amd_gart_rreg(uint32_t reg) {
    return amd_gart.io->rreg(amd_gart.gc_base + reg);
}

static void amd_gart_wreg(uint32_t reg, uint32_t value) {
    amd_gart.io->wreg(amd_gart.gc_base + reg, value);
}

static uint32_t amd_gart_mm_rreg(uint32_t reg) {
    return amd_gart.io->rreg(amd_gart.mmhub_base + reg);
}

static void amd_gart_mm_wreg(uint32_t reg, uint32_t value) {
    amd_gart.io->wreg(amd_gart.mmhub_base + reg, value);
}

static const struct amd_gart_mmhub_regs *
amd_gart_mmhub_registers(uint32_t version) {
    switch (version) {
    case 0x020000u:
    case 0x020002u:
    case 0x020100u:
    case 0x020101u:
    case 0x020102u:
        return &amd_gart_mmhub_v20;
    case 0x020300u:
    case 0x020400u:
    case 0x020401u:
        return &amd_gart_mmhub_v23;
    default:
        return NULL;
    }
}

// GC versions are (major << 16) | (minor << 8) | revision. Linux uses
// gfxhub_v2_1 for all of 10.3; 10.3.1/3/6/7 are APUs, which need extra setup.
static int amd_gart_gc_supported(uint32_t gc_version) {
    uint32_t rev = gc_version & 0xFFu;
    return (gc_version >> 8) == 0x0A03u &&
           rev != 1u && rev != 3u && rev != 6u && rev != 7u;
}

// amdgpu_gmc_gart_location with AMDGPU_GART_PLACEMENT_BEST_FIT: put the window
// below or above VRAM, whichever fits. Returns 0 on success.
static int amd_gart_location(uint64_t fb_start, uint64_t fb_end,
                             uint64_t want, uint64_t *start, uint64_t *size) {
    uint64_t after = (fb_end + AMD_GART_4G) & ~(AMD_GART_4G - 1u);
    uint64_t size_bf = fb_start;
    uint64_t size_af = after <= AMD_GART_MAX_MC
                           ? AMD_GART_MAX_MC + 1u - after : 0;
    uint64_t room = size_bf > size_af ? size_bf : size_af;
    if (want > room) {
        want = room;
    }
    want &= ~(AMD_GART_PAGE - 1u);
    if (!want) {
        return -1;
    }
    uint64_t at = ((size_bf >= want && size_bf < size_af) || size_af < want)
                      ? 0 : AMD_GART_MAX_MC - want + 1u;
    *start = at & ~(AMD_GART_4G - 1u);
    *size = want;
    return 0;
}

// Caller holds the lock.
static void amd_gart_set_pte(uint32_t page, uint64_t pte) {
    if (amd_gart.shadow[page] == pte) {
        return;
    }
    if (amd_gart.bar) {
        amd_gart.bar[page] = pte;
    } else {
        amd_gart.io->vram_write(amd_gart.table + (uint64_t)page * 8u, &pte, 8u);
    }
    amd_gart.shadow[page] = pte;
    amd_gart.dirty = 1;
}

// Pushes BAR writes out of the HDP cache into VRAM.
static void amd_gart_flush_hdp(void) {
    if (!amd_gart.hdp_flush_reg) {
        return;
    }
    __asm__ volatile("mfence" ::: "memory");
    amd_gart.io->wreg(amd_gart.hdp_flush_reg, 0);
    (void)amd_gart.io->rreg(amd_gart.hdp_post_reg);
}

// Caller holds the lock. Returns 0 once the hub has acknowledged.
static int amd_gart_flush_locked(void) {
    if (!amd_gart.dirty) {
        return 0;
    }
    __asm__ volatile("mfence" ::: "memory");
    if (amd_gart.bar) {
        amd_gart_flush_hdp();
    }
    amd_gart_wreg(AMD_GART_GCVM_INV17_REQ, AMD_GART_INVALIDATE_REQ);
    if (amd_gart.mmhub_base && amd_gart.mmhub_regs) {
        amd_gart_mm_wreg(amd_gart.mmhub_regs->inv_req,
                         AMD_GART_INVALIDATE_REQ);
    }
    // The ack normally arrives within microseconds: spin before sleeping.
    for (uint32_t i = 0; i < 10000u + 100u; i++) {
        int gc_done = (amd_gart_rreg(AMD_GART_GCVM_INV17_ACK) & 1u) != 0;
        int mm_done = !amd_gart.mmhub_base || !amd_gart.mmhub_regs ||
                      (amd_gart_mm_rreg(amd_gart.mmhub_regs->inv_ack) & 1u);
        if (gc_done && mm_done) {
            amd_gart.dirty = 0;
            return 0;
        }
        if (i >= 10000u) {
            amd_gart.io->sleep_ms(1);
        }
    }
    amd_gart.io->log("[GART] TLB flush not acknowledged\n");
    return -1;
}

static int amd_gart_flush(void) {
    if (!amd_gart.ready) {
        return -1;
    }
    amd_gart_lock();
    int rc = amd_gart_flush_locked();
    amd_gart_unlock();
    return rc;
}

// From now on entries are written through cpu_table, an uncached or
// write-combining mapping of the table's VRAM. The caller must have checked
// that the table lies inside the BAR, and should test the result.
static int amd_gart_use_bar(volatile void *cpu_table, uint32_t hdp_flush_reg,
                            uint32_t hdp_post_reg) {
    if (!amd_gart.ready || !cpu_table || !hdp_flush_reg) {
        return -1;
    }
    amd_gart_lock();
    amd_gart.hdp_flush_reg = hdp_flush_reg;
    amd_gart.hdp_post_reg = hdp_post_reg;
    amd_gart.bar = cpu_table;
    amd_gart_unlock();
    return 0;
}

// Back to MM_INDEX. Rewrites the whole table from the copy, so nothing that a
// failed BAR write lost or damaged stays behind.
static int amd_gart_use_mm(void) {
    if (!amd_gart.ready) {
        return -1;
    }
    amd_gart_lock();
    // Anything still in the HDP cache must not land on top of the rewrite.
    amd_gart_flush_hdp();
    amd_gart.bar = NULL;
    amd_gart.io->vram_write(amd_gart.table, amd_gart.shadow,
                            amd_gart.pages * 8u);
    amd_gart.dirty = 1;
    int rc = amd_gart_flush_locked();
    amd_gart_unlock();
    return rc;
}

// Reserves a run of pages in the window (first fit). Returns its GPU address,
// or 0. The first page of the window is never handed out, so 0 always means
// failure even when the window starts at GPU address 0.
static uint64_t amd_gart_alloc(uint32_t pages) {
    if (!amd_gart.ready || !pages || pages >= amd_gart.pages) {
        return 0;
    }
    uint64_t result = 0;
    uint32_t run = 0;
    amd_gart_lock();
    for (uint32_t i = 1; i < amd_gart.pages; i++) {
        if (amd_gart.used[i / 64u] & (1ull << (i % 64u))) {
            run = 0;
            continue;
        }
        if (++run == pages) {
            uint32_t first = i + 1u - pages;
            for (uint32_t p = first; p <= i; p++) {
                amd_gart.used[p / 64u] |= 1ull << (p % 64u);
            }
            result = amd_gart.start + (uint64_t)first * AMD_GART_PAGE;
            break;
        }
    }
    amd_gart_unlock();
    return result;
}

// First page index of [gpu, gpu + pages), or 0 if that is not inside the window.
static uint32_t amd_gart_index(uint64_t gpu, uint32_t pages) {
    if (!amd_gart.ready || !pages || gpu < amd_gart.start ||
        (gpu & (AMD_GART_PAGE - 1u))) {
        return 0;
    }
    uint64_t first = (gpu - amd_gart.start) / AMD_GART_PAGE;
    if (first >= amd_gart.pages || pages > amd_gart.pages - first) {
        return 0;
    }
    return (uint32_t)first;
}

// Maps physically contiguous system memory. Call amd_gart_flush() afterwards.
static int amd_gart_map(uint64_t gpu, uint64_t phys, uint32_t pages) {
    uint32_t first = amd_gart_index(gpu, pages);
    if (!first || (phys & (AMD_GART_PAGE - 1u))) {
        return -1;
    }
    amd_gart_lock();
    for (uint32_t i = 0; i < pages; i++) {
        amd_gart_set_pte(first + i,
                         (phys + (uint64_t)i * AMD_GART_PAGE) |
                         AMD_GART_PTE_FLAGS);
    }
    amd_gart_unlock();
    return 0;
}

// Maps kernel virtual memory, page by page. virt must be page aligned.
// Unchanged entries are not rewritten, so remapping the same buffer is cheap.
static int amd_gart_map_kernel(uint64_t gpu, uint64_t virt, uint32_t pages) {
    uint32_t first = amd_gart_index(gpu, pages);
    if (!first || (virt & (AMD_GART_PAGE - 1u))) {
        return -1;
    }
    int rc = 0;
    amd_gart_lock();
    for (uint32_t i = 0; i < pages; i++) {
        uint64_t phys = amd_gart.io->virt_to_phys(virt +
                                                  (uint64_t)i * AMD_GART_PAGE);
        if (!phys) {
            rc = -1;
            break;
        }
        amd_gart_set_pte(first + i,
                         (phys & ~(AMD_GART_PAGE - 1u)) | AMD_GART_PTE_FLAGS);
    }
    amd_gart_unlock();
    return rc;
}

// Unmaps and releases a range from amd_gart_alloc. The GPU must be done with it.
// Returns nonzero if the TLB flush failed: the pages must then not be reused.
static __attribute__((unused)) int amd_gart_free(uint64_t gpu, uint32_t pages) {
    uint32_t first = amd_gart_index(gpu, pages);
    if (!first) {
        return -1;
    }
    amd_gart_lock();
    for (uint32_t i = first; i < first + pages; i++) {
        amd_gart_set_pte(i, 0);
    }
    int rc = amd_gart_flush_locked();
    if (rc == 0) {
        for (uint32_t i = first; i < first + pages; i++) {
            amd_gart.used[i / 64u] &= ~(1ull << (i % 64u));
        }
    }
    amd_gart_unlock();
    return rc;
}

static void amd_gart_log_fault(void) {
    if (!amd_gart.io) {
        return;
    }
    // Status and address registers of the last protection fault.
    amd_gart.io->log_value("gart fault status: ", amd_gart_rreg(0x15C8u));
    amd_gart.io->log_value("gart fault page lo: ", amd_gart_rreg(0x15C9u));
    amd_gart.io->log_value("gart fault page hi: ", amd_gart_rreg(0x15CAu));
}

static void amd_gart_program_mmhub(uint64_t table_pa, uint64_t dummy_phys,
                                   uint64_t fb_start, uint64_t fb_end) {
    if (!amd_gart.mmhub_base || !amd_gart.mmhub_regs) {
        return;
    }
    const struct amd_gart_mmhub_regs *r = amd_gart.mmhub_regs;
    uint64_t pd = table_pa | 1u;
    uint64_t end = amd_gart.start + amd_gart.size - 1u;

    amd_gart_mm_wreg(r->pt_base_lo, (uint32_t)pd);
    amd_gart_mm_wreg(r->pt_base_hi, (uint32_t)(pd >> 32));
    amd_gart_mm_wreg(r->pt_start_lo, (uint32_t)(amd_gart.start >> 12));
    amd_gart_mm_wreg(r->pt_start_hi, (uint32_t)(amd_gart.start >> 44));
    amd_gart_mm_wreg(r->pt_end_lo, (uint32_t)(end >> 12));
    amd_gart_mm_wreg(r->pt_end_hi, (uint32_t)(end >> 44));

    // A zero/zero BOT/TOP pair aliases low GART VAs; BOT > TOP disables AGP.
    amd_gart_mm_wreg(r->agp_base, 0);
    amd_gart_mm_wreg(r->agp_bot, 0x00FFFFFFu);
    amd_gart_mm_wreg(r->agp_top, 0);
    amd_gart_mm_wreg(r->aperture_low, fb_start >> 18);
    amd_gart_mm_wreg(r->aperture_high, fb_end >> 18);
    amd_gart_mm_wreg(r->aperture_default_ls, (uint32_t)(dummy_phys >> 12));
    amd_gart_mm_wreg(r->aperture_default_ms,
                     (uint32_t)(dummy_phys >> 44));

    amd_gart_mm_wreg(r->fault_default_lo, (uint32_t)(dummy_phys >> 12));
    amd_gart_mm_wreg(r->fault_default_hi, (uint32_t)(dummy_phys >> 44));
    uint32_t v = amd_gart_mm_rreg(r->fault_cntl2);
    amd_gart_mm_wreg(r->fault_cntl2, v | (1u << 18));

    v = amd_gart_mm_rreg(r->l1_tlb_cntl);
    v &= ~((3u << 3) | (1u << 5) | (1u << 6) | (7u << 11));
    v |= 1u | (3u << 3) | (1u << 6) | (3u << 11);
    amd_gart_mm_wreg(r->l1_tlb_cntl, v);

    v = amd_gart_mm_rreg(r->l2_cntl);
    v &= ~((1u << 1) | (1u << 8) | (1u << 18) | (3u << 19) |
           (0x1Fu << 21));
    v |= (1u << 0) | (1u << 11) | (1u << 19);
    amd_gart_mm_wreg(r->l2_cntl, v);
    v = amd_gart_mm_rreg(r->l2_cntl2);
    amd_gart_mm_wreg(r->l2_cntl2, v | 3u);
    amd_gart_mm_wreg(r->l2_cntl3, 0x80130009u);
    amd_gart_mm_wreg(r->l2_cntl4, 0x00000001u);
    amd_gart_mm_wreg(r->l2_cntl5, 0x00003FE0u);

    v = amd_gart_mm_rreg(r->context0_cntl);
    v &= ~((3u << 1) | (1u << 7));
    amd_gart_mm_wreg(r->context0_cntl, v | 1u);

    amd_gart_mm_wreg(r->identity_low_lo, 0xFFFFFFFFu);
    amd_gart_mm_wreg(r->identity_low_hi, 0x0000000Fu);
    amd_gart_mm_wreg(r->identity_high_lo, 0);
    amd_gart_mm_wreg(r->identity_high_hi, 0);
    amd_gart_mm_wreg(r->identity_offset_lo, 0);
    amd_gart_mm_wreg(r->identity_offset_hi, 0);

    for (uint32_t i = 0; i < 18u; i++) {
        uint32_t distance = i * r->inv_range_distance;
        amd_gart_mm_wreg(r->inv_range_lo + distance, 0xFFFFFFFFu);
        amd_gart_mm_wreg(r->inv_range_hi + distance, 0x1Fu);
    }
}

static void amd_gart_program(uint64_t table_pa, uint64_t dummy_phys) {
    uint64_t pd = table_pa | 1u;    // bit 0: valid
    uint64_t end = amd_gart.start + amd_gart.size - 1u;

    amd_gart_wreg(AMD_GART_GCVM_PT_BASE_LO, (uint32_t)pd);
    amd_gart_wreg(AMD_GART_GCVM_PT_BASE_HI, (uint32_t)(pd >> 32));
    amd_gart_wreg(AMD_GART_GCVM_PT_START_LO, (uint32_t)(amd_gart.start >> 12));
    amd_gart_wreg(AMD_GART_GCVM_PT_START_HI, (uint32_t)(amd_gart.start >> 44));
    amd_gart_wreg(AMD_GART_GCVM_PT_END_LO, (uint32_t)(end >> 12));
    amd_gart_wreg(AMD_GART_GCVM_PT_END_HI, (uint32_t)(end >> 44));

    // Faulting accesses go to a spare page instead of address 0.
    amd_gart_wreg(AMD_GART_GCVM_FAULT_DEFAULT_LO, (uint32_t)(dummy_phys >> 12));
    amd_gart_wreg(AMD_GART_GCVM_FAULT_DEFAULT_HI, (uint32_t)(dummy_phys >> 44));
    uint32_t v = amd_gart_rreg(AMD_GART_GCVM_FAULT_CNTL2);
    amd_gart_wreg(AMD_GART_GCVM_FAULT_CNTL2, v | (1u << 18) | (1u << 19));

    // L2 cache on, fragment processing off, default page to system memory,
    // identity access mode 1, PDE0 tag mode and fault classification 0.
    v = amd_gart_rreg(AMD_GART_GCVM_L2_CNTL);
    v &= ~((1u << 1) | (1u << 8) | (1u << 18) | (3u << 19) | (0x1Fu << 21));
    v |= (1u << 0) | (1u << 11) | (1u << 19);
    amd_gart_wreg(AMD_GART_GCVM_L2_CNTL, v);
    v = amd_gart_rreg(AMD_GART_GCVM_L2_CNTL2);
    amd_gart_wreg(AMD_GART_GCVM_L2_CNTL2, v | 3u);    // invalidate L1 and L2
    // Register defaults with the fields Linux sets.
    amd_gart_wreg(AMD_GART_GCVM_L2_CNTL3, 0x80130009u);
    amd_gart_wreg(AMD_GART_GCVM_L2_CNTL4, 0x00000001u);
    amd_gart_wreg(AMD_GART_GCVM_L2_CNTL5, 0x00003FE0u);

    // Context 0: enabled, one level, no fault retry (retry would hang).
    v = amd_gart_rreg(AMD_GART_GCVM_CONTEXT0_CNTL);
    v &= ~((3u << 1) | (1u << 7));
    amd_gart_wreg(AMD_GART_GCVM_CONTEXT0_CNTL, v | 1u);

    // No identity aperture.
    amd_gart_wreg(AMD_GART_GCVM_IDENTITY_LOW_LO, 0xFFFFFFFFu);
    amd_gart_wreg(AMD_GART_GCVM_IDENTITY_LOW_HI, 0x0000000Fu);
    amd_gart_wreg(AMD_GART_GCVM_IDENTITY_HIGH_LO, 0);
    amd_gart_wreg(AMD_GART_GCVM_IDENTITY_HIGH_HI, 0);
    amd_gart_wreg(AMD_GART_GCVM_IDENTITY_OFFSET_LO, 0);
    amd_gart_wreg(AMD_GART_GCVM_IDENTITY_OFFSET_HI, 0);

    for (uint32_t i = 0; i < 18u; i++) {
        amd_gart_wreg(AMD_GART_GCVM_INV0_RANGE_LO + i * 2u, 0xFFFFFFFFu);
        amd_gart_wreg(AMD_GART_GCVM_INV0_RANGE_LO + i * 2u + 1u, 0x1Fu);
    }

    // set_fault_enable_default(true): faults are redirected to the dummy page
    // (bits 2..12) and do not crash the engine (bits 30, 31).
    v = amd_gart_rreg(AMD_GART_GCVM_FAULT_CNTL);
    v |= 0x00001FFCu;
    v &= ~((1u << 30) | (1u << 31));
    amd_gart_wreg(AMD_GART_GCVM_FAULT_CNTL, v);
}

static void amd_gart_release(void) {
    if (amd_gart.shadow) amd_gart.io->free(amd_gart.shadow);
    if (amd_gart.used) amd_gart.io->free(amd_gart.used);
    if (amd_gart.table != ~0ull) amd_gart.io->vram_free(amd_gart.table);
    amd_gart.shadow = NULL;
    amd_gart.used = NULL;
    amd_gart.table = ~0ull;
}

// Builds the table and turns VMID 0 translation on. dummy_phys is one page of
// system memory that stays allocated for as long as the GART is enabled.
static int amd_gart_init(const struct amd_gart_io *io, uint32_t gc_base,
                         uint32_t gc_version, uint32_t mmhub_base,
                         uint32_t mmhub_version, uint64_t dummy_phys) {
    if (amd_gart.ready) {
        return 0;
    }
    if (!io || !io->virt_to_phys || !gc_base || !mmhub_base ||
        !dummy_phys) {
        return -1;
    }
    amd_gart.io = io;
    amd_gart.gc_base = gc_base;
    amd_gart.mmhub_base = mmhub_base;
    amd_gart.mmhub_version = mmhub_version;
    amd_gart.mmhub_regs = amd_gart_mmhub_registers(mmhub_version);
    amd_gart.table = ~0ull;
    if (!amd_gart_gc_supported(gc_version)) {
        io->log_value("gart: unsupported GC version: ", gc_version);
        return -1;
    }
    if (!amd_gart.mmhub_regs) {
        io->log_value("gart: unsupported MMHUB version: ", mmhub_version);
        return -1;
    }

    uint32_t base = amd_gart_rreg(AMD_GART_GCMC_FB_BASE);
    uint32_t top = amd_gart_rreg(AMD_GART_GCMC_FB_TOP);
    uint32_t off = amd_gart_rreg(AMD_GART_GCMC_FB_OFFSET);
    if (base == 0xFFFFFFFFu || top == 0xFFFFFFFFu || off == 0xFFFFFFFFu ||
        (top & 0x00FFFFFFu) < (base & 0x00FFFFFFu)) {
        io->log("[GART] implausible VRAM range\n");
        return -1;
    }
    uint64_t fb_start = (uint64_t)(base & 0x00FFFFFFu) << 24;
    uint64_t fb_end = ((uint64_t)(top & 0x00FFFFFFu) << 24) | 0xFFFFFFull;
    uint64_t fb_offset = (uint64_t)(off & 0x00FFFFFFu) << 24;

    // Linux's default for GC 10.3 discrete GPUs: 512 MiB.
    if (amd_gart_location(fb_start, fb_end, 512ull << 20,
                          &amd_gart.start, &amd_gart.size) != 0) {
        io->log("[GART] no room for the window\n");
        return -1;
    }
    amd_gart.pages = (uint32_t)(amd_gart.size / AMD_GART_PAGE);
    uint32_t table_bytes = amd_gart.pages * 8u;
    size_t used_bytes = (size_t)((amd_gart.pages + 63u) / 64u) * 8u;

    amd_gart.table = io->vram_alloc(table_bytes, AMD_GART_PAGE, "gart table");
    amd_gart.shadow = io->alloc(table_bytes);
    amd_gart.used = io->alloc(used_bytes);
    if (amd_gart.table == ~0ull || !amd_gart.shadow || !amd_gart.used) {
        io->log("[GART] out of memory\n");
        amd_gart_release();
        return -1;
    }
    // volatile: the compiler must not turn these loops into memset calls.
    for (uint32_t i = 0; i < amd_gart.pages; i++) {
        ((volatile uint64_t *)amd_gart.shadow)[i] = 0;
    }
    for (size_t i = 0; i < used_bytes / 8u; i++) {
        ((volatile uint64_t *)amd_gart.used)[i] = 0;
    }
    io->vram_write(amd_gart.table, NULL, table_bytes);

    amd_gart_program(fb_offset + amd_gart.table, dummy_phys);
    amd_gart_program_mmhub(fb_offset + amd_gart.table, dummy_phys,
                           fb_start, fb_end);
    amd_gart.dirty = 1;
    if (amd_gart_flush_locked() != 0) {
        amd_gart_wreg(AMD_GART_GCVM_CONTEXT0_CNTL, 0);
        amd_gart_release();
        return -1;
    }
    amd_gart.ready = 1;
    io->log_value("gart vram start: ", fb_start);
    io->log_value("gart vram end: ", fb_end);
    io->log_value("gart window start: ", amd_gart.start);
    io->log_value("gart window bytes: ", amd_gart.size);
    io->log_value("gart table vram offset: ", amd_gart.table);
    io->log_value("gart mmhub base: ", amd_gart.mmhub_base);
    io->log_value("gart mmhub version: ", amd_gart.mmhub_version);
    io->log_value("gart mmhub agp bot: ",
                  amd_gart_mm_rreg(amd_gart.mmhub_regs->agp_bot));
    io->log_value("gart mmhub agp top: ",
                  amd_gart_mm_rreg(amd_gart.mmhub_regs->agp_top));
    io->log_value("gart mmhub aperture low: ",
                  amd_gart_mm_rreg(amd_gart.mmhub_regs->aperture_low));
    io->log_value("gart mmhub aperture high: ",
                  amd_gart_mm_rreg(amd_gart.mmhub_regs->aperture_high));
    io->log_value("gart mmhub page table base low: ",
                  amd_gart_mm_rreg(amd_gart.mmhub_regs->pt_base_lo));
    io->log_value("gart mmhub page table base high: ",
                  amd_gart_mm_rreg(amd_gart.mmhub_regs->pt_base_hi));
    io->log_value("gart mmhub context0 cntl: ",
                  amd_gart_mm_rreg(amd_gart.mmhub_regs->context0_cntl));
    io->log_value("gart mmhub fault status: ",
                  amd_gart_mm_rreg(amd_gart.mmhub_regs->fault_status));
    io->log_value("gart mmhub fault address low: ",
                  amd_gart_mm_rreg(amd_gart.mmhub_regs->fault_addr_lo));
    io->log_value("gart mmhub fault address high: ",
                  amd_gart_mm_rreg(amd_gart.mmhub_regs->fault_addr_hi));
    return 0;
}
