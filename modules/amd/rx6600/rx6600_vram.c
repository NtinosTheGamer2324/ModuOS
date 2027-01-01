// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c, right after rx6600_mmio.c.
 *
 * VRAM layout and allocator.
 *
 * All offsets are from the start of VRAM (GPU address = FB location base +
 * offset). VRAM is not ordinary RAM: the CPU cannot dereference it, it only
 * sees it through the BAR window or the MM_INDEX/MM_DATA registers. So this
 * allocator never touches the memory itself. It only hands out ranges of
 * offsets, and keeps the books.
 *
 * Two kinds of ranges:
 *   - fixed: places the driver and the firmware already depend on. They are
 *     listed in one table below instead of being scattered over the source
 *     files. At init the table is checked for overlaps.
 *   - dynamic: handed out by rx6600_vram_alloc() from the gaps between them,
 *     first fit from the bottom.
 *
 * The addresses of the fixed ranges are exactly what the driver used before
 * this file existed. Nothing moved.
 *
 * What the firmware keeps at the top of VRAM (discovery table, memory training
 * data) is not guessed: rx6600_vram_apply_vbios() in rx6600_vbios.c reads it
 * from the VBIOS firmwareinfo table, the way Linux amdgpu_ttm.c does.
 *
 * Not for interrupt context: the lock is a plain spinlock.
 */

#define RX6600_VRAM_MIB(n)          ((uint64_t)(n) << 20)
#define RX6600_VRAM_KIB(n)          ((uint64_t)(n) << 10)

// ---- Fixed layout -----------------------------------------------------------
// RX6600_STAGE_OFFSET / RX6600_STAGE_SIZE (64 MiB, 1 MiB) live in
// rx6600_sqrm.c, because PSP needs 1 MiB alignment there.
#define RX6600_PSP_RING_OFFSET      (65ull << 20)
#define RX6600_SDMA_PROBE_RING      (66ull << 20)
#define RX6600_GART_VRAM_TEST       (69ull << 20)
#define RX6600_CUR_VRAM_OFFSET      (72ull << 20)
#define RX6600_PPTABLE_VRAM_OFFSET  (96ull << 20)   // between PSP ring and TMR
#define RX6600_GFXHUB_SCRATCH       (97ull << 20)   // default page in VRAM
// PSP keeps the TMR for as long as the GPU is powered. 4 MiB aligned.
#define RX6600_TMR_VRAM_OFFSET      (128ull << 20)
#define RX6600_TMR_MAX              (64u << 20)
#define RX6600_DMUB_VRAM_OFFSET     (208ull << 20)  // above the TMR
#define RX6600_DMUB_VRAM_SIZE       (32u << 20)

// The scanout buffer(s) start at offset 0 and may grow up to the staging area.
#define RX6600_VRAM_SCANOUT_SIZE    RX6600_STAGE_OFFSET

// Margin below the end of VRAM that dynamic allocations stay out of until
// rx6600_vram_apply_vbios() has read the real firmware reservation. It is only
// what is used when the VBIOS cannot be read.
#define RX6600_VRAM_TOP_RESERVE     RX6600_VRAM_MIB(16)

// ---- Allocator --------------------------------------------------------------
#define RX6600_VRAM_MAX_RANGES      64u
#define RX6600_VRAM_GRANULE         4096u
#define RX6600_VRAM_NONE            (~0ull)

// The range must lie inside the part of VRAM the CPU can map through the BAR.
// Not needed for memory only the GPU touches, or that the CPU reads and
// writes through MM_INDEX/MM_DATA (rx6600_read_vram / rx6600_write_vram).
#define RX6600_VRAM_CPU_VISIBLE     1u

struct rx6600_vram_range {
    uint64_t start;
    uint64_t size;
    const char *name;
    uint8_t fixed;
};

static struct {
    struct rx6600_vram_range r[RX6600_VRAM_MAX_RANGES];  // sorted by start
    uint32_t count;
    uint64_t total;         // VRAM size in bytes
    uint64_t heap_end;      // dynamic allocations stay below this
    uint64_t visible;       // CPU-visible bytes (BAR size), 0 until known
    volatile int lock;
    int ready;
} rx6600_vram;

struct rx6600_vram_fixed_def {
    const char *name;
    uint64_t start;
    uint64_t size;
};

// Sizes of this driver's own slots come from how the code uses them:
//   psp ring:   ring at +0, command at +0x1000, fence at +0x2000   (16 KiB)
//   sdma ring:  64 KiB ring, rptr at +64 KiB, fence page after it  (128 KiB)
//   gart test:  four pages                                         (64 KiB)
//   cursor:     two 64x64 ARGB images                              (64 KiB)
//   pptable:    1668 bytes                                         (64 KiB)
//   gfxhub scratch: one 4 KiB default page                         (64 KiB)
// The firmware's own reservations at the top are added by
// rx6600_vram_apply_vbios().
static const struct rx6600_vram_fixed_def rx6600_vram_fixed_defs[] = {
    {"scanout",        0,                          RX6600_VRAM_SCANOUT_SIZE},
    {"psp staging",    RX6600_STAGE_OFFSET,        RX6600_STAGE_SIZE},
    {"psp ring",       RX6600_PSP_RING_OFFSET,     RX6600_VRAM_KIB(16)},
    {"sdma ring",      RX6600_SDMA_PROBE_RING,     RX6600_VRAM_KIB(128)},
    {"gart test",      RX6600_GART_VRAM_TEST,      RX6600_VRAM_KIB(64)},
    {"cursor",         RX6600_CUR_VRAM_OFFSET,     RX6600_VRAM_KIB(64)},
    {"pptable",        RX6600_PPTABLE_VRAM_OFFSET, RX6600_VRAM_KIB(64)},
    {"gfxhub scratch", RX6600_GFXHUB_SCRATCH,      RX6600_VRAM_KIB(64)},
    {"psp tmr",        RX6600_TMR_VRAM_OFFSET,     RX6600_TMR_MAX},
    {"dmub",           RX6600_DMUB_VRAM_OFFSET,    RX6600_DMUB_VRAM_SIZE},
};

static void rx6600_vram_lock(void) {
    while (__sync_lock_test_and_set(&rx6600_vram.lock, 1)) {
        __asm__ volatile("pause" ::: "memory");
    }
}

static void rx6600_vram_unlock(void) {
    __sync_lock_release(&rx6600_vram.lock);
}

// Caller holds the lock. Keeps the array sorted by start.
static int rx6600_vram_insert(uint64_t start, uint64_t size, const char *name,
                              uint8_t fixed) {
    if (rx6600_vram.count >= RX6600_VRAM_MAX_RANGES) {
        return -1;
    }
    uint32_t i = rx6600_vram.count;
    while (i > 0 && rx6600_vram.r[i - 1].start > start) {
        rx6600_vram.r[i] = rx6600_vram.r[i - 1];
        i--;
    }
    rx6600_vram.r[i].start = start;
    rx6600_vram.r[i].size = size;
    rx6600_vram.r[i].name = name;
    rx6600_vram.r[i].fixed = fixed;
    rx6600_vram.count++;
    return 0;
}

// Caller holds the lock. Logs, but does not refuse: the hardware layout wins.
static void rx6600_vram_check_overlap(uint64_t start, uint64_t size,
                                      const char *name) {
    for (uint32_t j = 0; j < rx6600_vram.count; j++) {
        const struct rx6600_vram_range *o = &rx6600_vram.r[j];
        if (start < o->start + o->size && o->start < start + size) {
            rx6600_log_string("[RX6600] vram: LAYOUT OVERLAP: ");
            rx6600_log_string(name);
            rx6600_log_string(" / ");
            rx6600_log_string(o->name);
            rx6600_log_string("\n");
        }
    }
}

// vram_bytes: the size reported by CONFIG_MEMSIZE, in bytes.
static void rx6600_vram_init(uint64_t vram_bytes) {
    rx6600_vram_lock();
    rx6600_vram.count = 0;
    rx6600_vram.total = vram_bytes;
    rx6600_vram.heap_end = vram_bytes > RX6600_VRAM_TOP_RESERVE
                               ? vram_bytes - RX6600_VRAM_TOP_RESERVE : 0;
    rx6600_vram.visible = 0;

    for (uint32_t i = 0; i < sizeof(rx6600_vram_fixed_defs) /
                             sizeof(rx6600_vram_fixed_defs[0]); i++) {
        const struct rx6600_vram_fixed_def *d = &rx6600_vram_fixed_defs[i];
        if (d->start + d->size > vram_bytes) {
            rx6600_log_string("[RX6600] vram: fixed range beyond VRAM, skipped: ");
            rx6600_log_string(d->name);
            rx6600_log_string("\n");
            continue;
        }
        rx6600_vram_check_overlap(d->start, d->size, d->name);
        rx6600_vram_insert(d->start, d->size, d->name, 1);
    }
    rx6600_vram.ready = 1;
    rx6600_vram_unlock();
}

// bytes: size of the VRAM BAR, which is how much of VRAM the CPU can map.
static void rx6600_vram_set_visible(uint64_t bytes) {
    rx6600_vram_lock();
    rx6600_vram.visible = bytes;
    rx6600_vram_unlock();
}

// Adds a fixed range after init (what the firmware keeps, from the VBIOS).
static int rx6600_vram_reserve_fixed(uint64_t start, uint64_t size,
                                     const char *name) {
    int rc = -1;
    rx6600_vram_lock();
    if (rx6600_vram.ready && size && start + size <= rx6600_vram.total) {
        rx6600_vram_check_overlap(start, size, name);
        rc = rx6600_vram_insert(start, size, name, 1);
    }
    rx6600_vram_unlock();
    return rc;
}

// Dynamic allocations stay below end.
static void rx6600_vram_set_heap_end(uint64_t end) {
    rx6600_vram_lock();
    if (end <= rx6600_vram.total) {
        rx6600_vram.heap_end = end;
    }
    rx6600_vram_unlock();
}

// First fit. align must be a power of two. Returns the offset from the start
// of VRAM, or RX6600_VRAM_NONE. The GPU address is the FB location base plus
// this offset. name must stay valid (use a string literal).
static uint64_t rx6600_vram_alloc(uint64_t size, uint64_t align, uint32_t flags,
                                  const char *name) {
    if (!rx6600_vram.ready || !size || size > rx6600_vram.total) {
        return RX6600_VRAM_NONE;
    }
    if (align < RX6600_VRAM_GRANULE) {
        align = RX6600_VRAM_GRANULE;
    }
    if (align & (align - 1u)) {
        return RX6600_VRAM_NONE;
    }
    size = (size + RX6600_VRAM_GRANULE - 1u) & ~(uint64_t)(RX6600_VRAM_GRANULE - 1u);

    rx6600_vram_lock();
    uint64_t limit = rx6600_vram.heap_end;
    if (flags & RX6600_VRAM_CPU_VISIBLE) {
        if (rx6600_vram.visible < limit) {
            limit = rx6600_vram.visible;
        }
    }

    uint64_t result = RX6600_VRAM_NONE;
    uint64_t gap_start = 0;
    for (uint32_t i = 0; i <= rx6600_vram.count; i++) {
        uint64_t gap_end = i < rx6600_vram.count ? rx6600_vram.r[i].start : limit;
        if (gap_end > limit) {
            gap_end = limit;
        }
        uint64_t at = (gap_start + align - 1u) & ~(align - 1u);
        if (at >= gap_start && at < gap_end && gap_end - at >= size) {
            result = at;
            break;
        }
        if (i < rx6600_vram.count) {
            uint64_t end = rx6600_vram.r[i].start + rx6600_vram.r[i].size;
            if (end > gap_start) {
                gap_start = end;
            }
        }
        if (gap_start >= limit) {
            break;
        }
    }
    if (result != RX6600_VRAM_NONE &&
        rx6600_vram_insert(result, size, name, 0) != 0) {
        result = RX6600_VRAM_NONE;
    }
    rx6600_vram_unlock();
    return result;
}

// Only dynamic ranges can be freed, and only by the offset alloc returned.
// The caller must be sure the GPU is done with the memory first (wait for the
// fence of the last job that used it).
static int rx6600_vram_free(uint64_t offset) {
    int result = -1;
    rx6600_vram_lock();
    for (uint32_t i = 0; i < rx6600_vram.count; i++) {
        if (rx6600_vram.r[i].start == offset && !rx6600_vram.r[i].fixed) {
            for (uint32_t j = i + 1u; j < rx6600_vram.count; j++) {
                rx6600_vram.r[j - 1u] = rx6600_vram.r[j];
            }
            rx6600_vram.count--;
            result = 0;
            break;
        }
    }
    rx6600_vram_unlock();
    return result;
}

static void rx6600_vram_log(void) {
    rx6600_log_value("vram total bytes: ", rx6600_vram.total);
    rx6600_log_value("vram heap end: ", rx6600_vram.heap_end);
    rx6600_log_value("vram cpu visible bytes: ", rx6600_vram.visible);
    for (uint32_t i = 0; i < rx6600_vram.count; i++) {
        const struct rx6600_vram_range *r = &rx6600_vram.r[i];
        rx6600_log_string("[RX6600] vram range: ");
        rx6600_log_string(r->name);
        rx6600_log_string(r->fixed ? " (fixed)\n" : " (dynamic)\n");
        rx6600_log_value("  start: ", r->start);
        rx6600_log_value("  size: ", r->size);
    }
}
