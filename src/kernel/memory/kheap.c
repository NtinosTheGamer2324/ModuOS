// kheap.c - Kernel heap allocator
// SPDX-License-Identifier: GPL-2.0-only

#include "moduos/kernel/memory/phys.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/kernel/debug.h"
#include <stdint.h>
#include <stddef.h>

/* --- CONFIGURATION --- */
#define KHEAP_START      0xFFFF800000000000ULL
/* KHEAP_MAX is now set at runtime in kheap_init() based on available RAM. */
#define KHEAP_PAGE_FLAGS (PFLAG_PRESENT | PFLAG_WRITABLE)

#if defined(FBCON_DEBUG) && (FBCON_DEBUG >= 2)
#  define KHEAP_DEBUG 2
#else
#  define KHEAP_DEBUG 1
#endif

#ifndef PAGE_SIZE
#error "PAGE_SIZE must be defined"
#endif

#define ALLOC_MAGIC   0x4E54534654574152ULL
#define FREED_MAGIC   0x46524545444D4147ULL
#define ALIGNED_MAGIC 0x414C49474E45444DULL
#define MAX_FREE_NODES 256

/*
 * Define KHEAP_PARANOID to re-enable the per-operation free-list cycle check
 * and the post-map page-table verification in kmalloc().  Both are O(n) /
 * page-walk heavy and were running on every single allocation.
 */
#ifdef KHEAP_PARANOID
#  define KHEAP_CYCLE_CHECK() kheap_check_cycle()
#else
#  define KHEAP_CYCLE_CHECK() ((void)0)
#endif

/* Small objects (header + payload <= SLAB_MAX_TOTAL) come from per-size-class
 * free lists carved out of multi-page blocks instead of taking a whole 4 KiB
 * page, a page-table update and a TLB flush each. */
#define SLAB_NCLASSES   6
#define SLAB_MAX_TOTAL  2048u

/* --- STRUCTURES --- */
struct alloc_header {
    uint64_t magic;
    uint64_t size;
    uint64_t pages;
    uint64_t phys_base;
};

struct free_node {
    uint64_t virt;
    uint64_t pages;
    struct free_node *next;
    int used;
};

struct aligned_prefix {
    uint64_t magic;
    void    *raw;
};

static struct free_node  free_nodes_pool[MAX_FREE_NODES];
static struct free_node *free_list = NULL;

static uint64_t heap_alloc_next   = KHEAP_START;
static uint64_t total_allocations = 0;
static uint64_t failed_allocations = 0;
uint64_t kheap_max = 0;

static spinlock_t kheap_spinlock __attribute__((aligned(64)));

/* --- INTERNAL HELPERS --- */

static void uint64_to_dec(uint64_t v, char *buf, size_t buf_len) {
    if (buf_len == 0) return;
    if (v == 0) { if (buf_len >= 2) { buf[0] = '0'; buf[1] = 0; } return; }
    char tmp[32]; int pos = 0;
    while (v > 0 && pos < (int)sizeof(tmp)) { tmp[pos++] = '0' + (v % 10); v /= 10; }
    int out = 0;
    while (pos > 0 && out + 1 < (int)buf_len) buf[out++] = tmp[--pos];
    buf[out] = 0;
}

static void uint64_to_hex(uint64_t v, char *buf, size_t buf_len) {
    if (buf_len < 3) return;
    buf[0] = '0'; buf[1] = 'x';
    int pos = 2;
    for (int i = 15; i >= 0 && pos + 1 < (int)buf_len; i--) {
        uint8_t nibble = (v >> (i * 4)) & 0xF;
        buf[pos++] = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
    }
    buf[pos] = 0;
}

static void log_oom(size_t requested_size, const char *reason) {
    com_write_string(COM1_PORT, "[KHEAP] OUT OF MEMORY: ");
    char buf[32]; uint64_to_dec(requested_size, buf, sizeof(buf));
    com_write_string(COM1_PORT, buf);
    com_write_string(COM1_PORT, " bytes - ");
    com_write_string(COM1_PORT, reason);
    com_write_string(COM1_PORT, "\n");
    failed_allocations++;
}

/* --- FREE LIST MANAGEMENT --- */

static struct free_node *alloc_free_node(void) {
    for (size_t i = 0; i < MAX_FREE_NODES; ++i) {
        if (!free_nodes_pool[i].used) {
            free_nodes_pool[i].used = 1;
            return &free_nodes_pool[i];
        }
    }
    return NULL;
}

/*
 * Cycle detection on free_list using Floyd's algorithm.
 * Halts with a diagnostic if a cycle is found — this should never happen
 * in correct operation; it indicates a double-free or memory corruption.
 */
static __attribute__((unused)) void kheap_check_cycle(void) {
    struct free_node *slow = free_list;
    struct free_node *fast = free_list;
    while (fast && fast->next) {
        slow = slow->next;
        fast = fast->next->next;
        if (slow == fast) {
            com_write_string(COM1_PORT, "[KHEAP] FATAL: free_list cycle at node=");
            char hb[32]; uint64_to_hex((uint64_t)(uintptr_t)slow, hb, sizeof(hb));
            com_write_string(COM1_PORT, hb);
            com_write_string(COM1_PORT, "\n");
            for (;;) __asm__ volatile("cli; hlt");
        }
    }
}

static void insert_and_coalesce(uint64_t virt, uint64_t pages) {
    KHEAP_CYCLE_CHECK();
    if (pages == 0) return;

    /* Find insertion point (sorted by address). */
    struct free_node *prev = NULL;
    struct free_node *cur  = free_list;
    while (cur && cur->virt < virt) { prev = cur; cur = cur->next; }

    /* Try to merge with predecessor. */
    if (prev && (prev->virt + prev->pages * PAGE_SIZE == virt)) {
        prev->pages += pages;
        /* Try to also merge with successor. */
        if (cur && (prev->virt + prev->pages * PAGE_SIZE == cur->virt)) {
            prev->pages += cur->pages;
            prev->next   = cur->next;
            cur->used    = 0;
        }
        return;
    }

    /* Try to merge with successor only. */
    if (cur && (virt + pages * PAGE_SIZE == cur->virt)) {
        cur->virt   = virt;
        cur->pages += pages;
        return;
    }

    /* No merge possible — allocate a new node. */
    struct free_node *n = alloc_free_node();
    if (!n) { com_write_string(COM1_PORT, "[KHEAP] ERR: free node pool exhausted\n"); return; }
    n->virt  = virt;
    n->pages = pages;
    n->next  = cur;
    if (prev) prev->next = n; else free_list = n;
}

static uint64_t find_and_remove_free_block(uint64_t pages) {
    KHEAP_CYCLE_CHECK();
    struct free_node *prev = NULL;
    struct free_node *cur  = free_list;
    while (cur) {
        if (cur->pages >= pages) {
            uint64_t v = cur->virt;
            if (cur->pages == pages) {
                if (prev) prev->next = cur->next; else free_list = cur->next;
                cur->used = 0;
            } else {
                cur->virt  += pages * PAGE_SIZE;
                cur->pages -= pages;
            }
            return v;
        }
        prev = cur; cur = cur->next;
    }
    return 0;
}

/* --- PUBLIC API --- */

void kheap_init(void) {
    spinlock_init(&kheap_spinlock);

    /* Dynamic heap ceiling: scale with physical RAM, capped at 2 GiB.
     * We query the physical allocator for the total managed frame count.
     * If phys isn't ready yet, fall back to a safe 64 MiB minimum.
     */
    uint64_t total_bytes = phys_total_frames() * (uint64_t)PAGE_SIZE;

    uint64_t heap_size;
    if      (total_bytes < 512ULL * 1024 * 1024)          heap_size =  64ULL * 1024 * 1024;
    else if (total_bytes < 2ULL  * 1024 * 1024 * 1024)    heap_size = 256ULL * 1024 * 1024;
    else if (total_bytes < 8ULL  * 1024 * 1024 * 1024)    heap_size = 512ULL * 1024 * 1024;
    else                                                    heap_size =   2ULL * 1024 * 1024 * 1024;

    /* Never exceed 1/8 of total RAM (keep headroom for process mappings etc.) */
    uint64_t cap = total_bytes / 8;
    if (cap < 64ULL * 1024 * 1024) cap = 64ULL * 1024 * 1024;  /* always at least 64 MiB */
    if (heap_size > cap) heap_size = cap;

    kheap_max = KHEAP_START + heap_size;

    com_write_string(COM1_PORT, "[KHEAP] heap max=");
    char buf[32];
    /* reuse your existing uint64_to_hex helper */
    uint64_to_hex(kheap_max, buf, sizeof(buf));
    com_write_string(COM1_PORT, buf);
    com_write_string(COM1_PORT, "\n");
}

/* ---- page-level mapping helpers ------------------------------------------ */

/*
 * The heap lives in one high-half PML4 slot.  When the running CR3 already
 * points at the same PDPT as the master CR3 for that slot, every table below
 * it is shared, so mapping/unmapping through the live CR3 is equivalent to
 * doing it through the master - no CR3 switch (and thus no TLB flush) needed.
 * paging_map_page()/paging_unmap_page() already invlpg each page.
 */
static int kheap_slot_shared(uint64_t virt, uint64_t *cur_cr3_out, uint64_t *master_cr3_out) {
    uint64_t cur_cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cur_cr3));
    cur_cr3 &= 0xFFFFFFFFFFFFF000ULL;
    uint64_t master_cr3 = paging_get_master_cr3() & 0xFFFFFFFFFFFFF000ULL;
    *cur_cr3_out = cur_cr3;
    *master_cr3_out = master_cr3;

    if (!master_cr3 || cur_cr3 == master_cr3) return 1;

    uint64_t *master_pml4 = (uint64_t *)phys_to_virt_kernel(master_cr3);
    uint64_t *cur_pml4    = (uint64_t *)phys_to_virt_kernel(cur_cr3);
    if (!master_pml4 || !cur_pml4) return 0;

    unsigned i4 = (unsigned)((virt >> 39) & 0x1FF);
    return (master_pml4[i4] & PFLAG_PRESENT) && cur_pml4[i4] == master_pml4[i4];
}

static void kheap_resync_current(uint64_t cur_cr3, uint64_t master_cr3) {
    __asm__ volatile("mov %0, %%cr3" :: "r"(cur_cr3) : "memory");
    uint64_t *master_pml4 = (uint64_t *)phys_to_virt_kernel(master_cr3);
    uint64_t *cur_pml4    = (uint64_t *)phys_to_virt_kernel(cur_cr3);
    if (master_pml4 && cur_pml4) {
        for (int i = 256; i < 512; i++) cur_pml4[i] = master_pml4[i];
        __asm__ volatile("mov %0, %%cr3" :: "r"(cur_cr3) : "memory");
    }
}

static int kheap_map_range(uint64_t virt, uint64_t phys, uint64_t pages) {
    uint64_t cur_cr3, master_cr3;
    if (kheap_slot_shared(virt, &cur_cr3, &master_cr3))
        return paging_map_range(virt, phys, pages * PAGE_SIZE, KHEAP_PAGE_FLAGS);

    /* Slow path: heap slot not yet shared with this CR3 - map through the
     * master tables and mirror the high half back. */
    __asm__ volatile("mov %0, %%cr3" :: "r"(master_cr3) : "memory");
    int rc = paging_map_range(virt, phys, pages * PAGE_SIZE, KHEAP_PAGE_FLAGS);
    kheap_resync_current(cur_cr3, master_cr3);
    return rc;
}

static void kheap_unmap_range(uint64_t virt, uint64_t pages) {
    uint64_t cur_cr3, master_cr3;
    if (kheap_slot_shared(virt, &cur_cr3, &master_cr3)) {
        for (uint64_t i = 0; i < pages; i++)
            paging_unmap_page(virt + i * PAGE_SIZE);
        return;
    }

    __asm__ volatile("mov %0, %%cr3" :: "r"(master_cr3) : "memory");
    for (uint64_t i = 0; i < pages; i++)
        paging_unmap_page(virt + i * PAGE_SIZE);
    kheap_resync_current(cur_cr3, master_cr3);
}

/*
 * Get `pages` physically contiguous, freshly mapped heap pages.
 * Caller holds kheap_spinlock.  Returns the virtual base (0 on failure) and
 * the physical base via *phys_out.
 */
static uint64_t kheap_map_new_pages(uint64_t pages, uint64_t *phys_out,
                                    size_t reqsize, int quiet) {
    uint64_t virt      = find_and_remove_free_block(pages);
    int      used_bump = 0;

    if (!virt) {
        if (heap_alloc_next + pages * PAGE_SIZE > kheap_max) {
            if (!quiet) log_oom(reqsize, "virtual address space exhausted");
            return 0;
        }
        virt             = heap_alloc_next;
        heap_alloc_next += pages * PAGE_SIZE;
        used_bump        = 1;
    }

    if (phys_count_free_frames() < pages) {
        if (used_bump) heap_alloc_next -= pages * PAGE_SIZE;
        else           insert_and_coalesce(virt, pages);
        if (!quiet) log_oom(reqsize, "insufficient physical frames");
        return 0;
    }

    uint64_t phys = phys_alloc_contiguous(pages);
    if (!phys) {
        if (used_bump) heap_alloc_next -= pages * PAGE_SIZE;
        else           insert_and_coalesce(virt, pages);
        if (!quiet) log_oom(reqsize, "physical allocator fragmentation");
        return 0;
    }

    if (kheap_map_range(virt, phys, pages) != 0) {
        for (uint64_t i = 0; i < pages; i++) phys_ref_dec(phys + i * PAGE_SIZE);
        if (used_bump) heap_alloc_next -= pages * PAGE_SIZE;
        else           insert_and_coalesce(virt, pages);
        if (!quiet) log_oom(reqsize, "paging_map_range failed");
        return 0;
    }

#ifdef KHEAP_PARANOID
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t vaddr    = virt + i * PAGE_SIZE;
        uint64_t expected = phys + i * PAGE_SIZE;
        uint64_t pa       = paging_virt_to_phys(vaddr);
        if (pa == 0 || (pa & ~0xFFFULL) != (expected & ~0xFFFULL)) {
            char hb[32];
            com_write_string(COM1_PORT,
                pa == 0 ? "[KHEAP] FATAL: mapped page not present vaddr="
                        : "[KHEAP] FATAL: mapped page phys mismatch vaddr=");
            uint64_to_hex(vaddr, hb, sizeof(hb));
            com_write_string(COM1_PORT, hb);
            com_write_string(COM1_PORT, "\n");
            for (;;) __asm__ volatile("cli; hlt");
        }
    }
#endif

    *phys_out = phys;
    return virt;
}

/* ---- small-object classes -------------------------------------------------- */

struct slab_free { struct slab_free *next; };      /* lives in the payload */

/* Class sizes are total bytes including the 32-byte alloc_header.  All are
 * powers of two <= PAGE_SIZE and blocks are page aligned, so an object never
 * straddles a page (same guarantee small kmalloc()s had before). */
static const uint32_t slab_class_size[SLAB_NCLASSES] = { 64, 128, 256, 512, 1024, 2048 };
static struct slab_free *slab_free_list[SLAB_NCLASSES];

static int slab_class_for(size_t total) {
    for (int c = 0; c < SLAB_NCLASSES; c++)
        if (total <= slab_class_size[c]) return c;
    return -1;
}

/* Caller holds kheap_spinlock.  Returns 1 if the class free list is non-empty. */
static int slab_refill(int c) {
    static const uint32_t try_pages[] = { 16, 4, 1 };
    uint32_t osz = slab_class_size[c];

    for (unsigned t = 0; t < sizeof(try_pages) / sizeof(try_pages[0]); t++) {
        uint64_t pages = try_pages[t];
        uint64_t phys  = 0;
        uint64_t virt  = kheap_map_new_pages(pages, &phys, osz, t + 1 < 3);
        if (!virt) continue;

        uint64_t n = pages * PAGE_SIZE / osz;
        for (uint64_t k = n; k-- > 0; ) {           /* lowest address ends up first */
            uint8_t *obj = (uint8_t *)(uintptr_t)(virt + k * osz);
            struct alloc_header *h = (struct alloc_header *)obj;
            h->magic     = FREED_MAGIC;
            h->size      = 0;
            h->pages     = 0;                       /* 0 pages == slab object */
            h->phys_base = (uint64_t)c;
            struct slab_free *node = (struct slab_free *)(obj + sizeof(struct alloc_header));
            node->next = slab_free_list[c];
            slab_free_list[c] = node;
        }
        return 1;
    }
    return 0;
}

void *kmalloc(size_t size) {
    if (size == 0) return NULL;

    size_t total_size = size + sizeof(struct alloc_header);

    spinlock_lock(&kheap_spinlock);

    /* Fast path: small object from its size class. */
    if (total_size <= SLAB_MAX_TOTAL) {
        int c = slab_class_for(total_size);
        struct slab_free *n = slab_free_list[c];
        if (!n && slab_refill(c)) n = slab_free_list[c];
        if (!n) {
            log_oom(size, "small-object refill failed");
            spinlock_unlock(&kheap_spinlock);
            return NULL;
        }
        slab_free_list[c] = n->next;

        struct alloc_header *hdr =
            (struct alloc_header *)((uintptr_t)n - sizeof(struct alloc_header));
        hdr->magic     = ALLOC_MAGIC;
        hdr->size      = size;
        hdr->pages     = 0;
        hdr->phys_base = (uint64_t)c;

        total_allocations++;
        spinlock_unlock(&kheap_spinlock);
        return (void *)n;
    }

    /* Large allocation: whole pages. */
    uint64_t pages = (total_size + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t phys  = 0;
    uint64_t virt  = kheap_map_new_pages(pages, &phys, size, 0);
    if (!virt) {
        spinlock_unlock(&kheap_spinlock);
        return NULL;
    }

    struct alloc_header *hdr = (struct alloc_header *)(uintptr_t)virt;
    hdr->magic     = ALLOC_MAGIC;
    hdr->size      = size;
    hdr->pages     = pages;
    hdr->phys_base = phys;

    total_allocations++;
    spinlock_unlock(&kheap_spinlock);
    return (void *)((uintptr_t)virt + sizeof(struct alloc_header));
}

/* ---- VA-only API (used by dma.c) ------------------------------------------- */

uint64_t kheap_va_reserve(uint64_t pages) {
    if (!pages) return 0;
    spinlock_lock(&kheap_spinlock);
    uint64_t virt = find_and_remove_free_block(pages);
    if (!virt) {
        if (heap_alloc_next + pages * PAGE_SIZE > kheap_max) {
            spinlock_unlock(&kheap_spinlock);
            return 0;
        }
        virt = heap_alloc_next;
        heap_alloc_next += pages * PAGE_SIZE;
    }
    spinlock_unlock(&kheap_spinlock);
    return virt;
}

void kheap_va_release(uint64_t virt, uint64_t pages) {
    if (!virt || !pages) return;
    spinlock_lock(&kheap_spinlock);
    insert_and_coalesce(virt, pages);
    spinlock_unlock(&kheap_spinlock);
}

int kheap_va_map(uint64_t virt, uint64_t phys, uint64_t pages) {
    spinlock_lock(&kheap_spinlock);
    int rc = kheap_map_range(virt, phys, pages);
    spinlock_unlock(&kheap_spinlock);
    return rc;
}

void kheap_va_unmap(uint64_t virt, uint64_t pages) {
    spinlock_lock(&kheap_spinlock);
    kheap_unmap_range(virt, pages);
    spinlock_unlock(&kheap_spinlock);
}

void kfree(void *ptr) {
    if (!ptr) return;

    uint64_t p = (uint64_t)(uintptr_t)ptr;

    if (p < KHEAP_START || p >= kheap_max) {
        com_write_string(COM1_PORT, "[KHEAP] WARNING: kfree on non-heap pointer=");
        char pb[32]; uint64_to_hex(p, pb, sizeof(pb));
        com_write_string(COM1_PORT, pb);
        com_write_string(COM1_PORT, "\n");
        return;
    }

    /*
     * Check for aligned_prefix BEFORE checking the alloc_header.
     * The prefix sits immediately before the aligned pointer; the header
     * sits before the raw pointer stored inside the prefix.
     *
     * Guard: only inspect the prefix if the address is within the heap
     * and the page is mapped.
     */
    {
        uint64_t prefix_addr = p - sizeof(struct aligned_prefix);
        if (prefix_addr >= KHEAP_START && paging_virt_to_phys(prefix_addr) != 0) {
            struct aligned_prefix *ap =
                (struct aligned_prefix *)(uintptr_t)prefix_addr;
            if (ap->magic == ALIGNED_MAGIC && ap->raw != NULL) {
                void *raw = ap->raw;
                /* Poison the prefix so a double-free is detectable. */
                ap->magic = 0;
                ap->raw   = NULL;
                kfree(raw);   /* recurses once to free the underlying allocation */
                return;
            }
        }
    }

    uint64_t hdr_addr = p - sizeof(struct alloc_header);
    if (hdr_addr < KHEAP_START) {
        com_write_string(COM1_PORT, "[KHEAP] WARNING: kfree pointer underflow\n");
        return;
    }

    if (paging_virt_to_phys(hdr_addr) == 0) {
        com_write_string(COM1_PORT, "[KHEAP] WARNING: kfree on unmapped header (double free?)\n");
        return;
    }

    struct alloc_header *hdr = (struct alloc_header *)(uintptr_t)hdr_addr;

    if (hdr->magic == FREED_MAGIC) {
        com_write_string(COM1_PORT, "[KHEAP] WARNING: double free detected ptr=");
        char pb[32]; uint64_to_hex(p, pb, sizeof(pb));
        com_write_string(COM1_PORT, pb);
        com_write_string(COM1_PORT, "\n");
        return;
    }

    if (hdr->magic != ALLOC_MAGIC) {
        com_write_string(COM1_PORT, "[KHEAP] WARNING: corrupt/invalid free magic=");
        char mb[32]; uint64_to_hex(hdr->magic, mb, sizeof(mb));
        com_write_string(COM1_PORT, mb);
        com_write_string(COM1_PORT, "\n");
        return;
    }

    spinlock_lock(&kheap_spinlock);

    /* Small object: push back on its size-class list; memory stays mapped. */
    if (hdr->pages == 0) {
        uint64_t c = hdr->phys_base;
        if (c >= SLAB_NCLASSES || hdr->magic != ALLOC_MAGIC) {
            spinlock_unlock(&kheap_spinlock);
            com_write_string(COM1_PORT, "[KHEAP] WARNING: bad small-object free\n");
            return;
        }
        hdr->magic = FREED_MAGIC;
        struct slab_free *node = (struct slab_free *)(uintptr_t)p;
        node->next = slab_free_list[c];
        slab_free_list[c] = node;
        spinlock_unlock(&kheap_spinlock);
        return;
    }

    uint64_t phys_base = hdr->phys_base;
    uint64_t pages     = hdr->pages;
    uint64_t virt      = (uint64_t)(uintptr_t)hdr;

    /* Poison the header so use-after-free is detectable. */
    hdr->magic = FREED_MAGIC;

    for (uint64_t i = 0; i < pages; i++) phys_ref_dec(phys_base + i * PAGE_SIZE);

    kheap_unmap_range(virt, pages);

    insert_and_coalesce(virt, pages);
    spinlock_unlock(&kheap_spinlock);
}

void *kmalloc_aligned(size_t size, size_t alignment) {
    if (size == 0)                        return NULL;
    if (alignment < sizeof(void *))       alignment = sizeof(void *);
    if (alignment & (alignment - 1)) {
        /* Round up to next power of two. */
        size_t a = sizeof(void *);
        while (a < alignment) a <<= 1;
        alignment = a;
    }

    size_t extra = (alignment - 1) + sizeof(struct aligned_prefix);
    void  *raw   = kmalloc(size + extra);
    if (!raw) return NULL;

    uintptr_t base    = (uintptr_t)raw;
    uintptr_t aligned = (base + sizeof(struct aligned_prefix) + (alignment - 1))
                        & ~(uintptr_t)(alignment - 1);

    struct aligned_prefix *ap =
        (struct aligned_prefix *)(aligned - sizeof(struct aligned_prefix));
    ap->magic = ALIGNED_MAGIC;
    ap->raw   = raw;

    return (void *)aligned;
}

void *kzalloc(size_t size) {
    void *p = kmalloc(size);
    if (p) memset(p, 0, size);
    return p;
}

void kheap_stats(void) {
    char buf[32];
    com_write_string(COM1_PORT, "\n--- KHEAP STATS ---\n");
    com_write_string(COM1_PORT, "Allocs: ");
    uint64_to_dec(total_allocations, buf, sizeof(buf));
    com_write_string(COM1_PORT, buf);
    com_write_string(COM1_PORT, " | OOM: ");
    uint64_to_dec(failed_allocations, buf, sizeof(buf));
    com_write_string(COM1_PORT, buf);
    com_write_string(COM1_PORT, "\n--------------------\n");
}