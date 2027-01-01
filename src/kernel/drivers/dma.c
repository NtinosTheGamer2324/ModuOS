#include "moduos/kernel/dma.h"
#include "moduos/kernel/memory/phys.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/memory/memory.h" // kmalloc, kfree
#include "moduos/kernel/memory/kheap.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/spinlock.h"

/*
 * v2 implementation.
 *
 * v1 reserved its virtual range with kmalloc_aligned(), which also took
 * pages+2 physical frames that were then remapped away and sat unused until
 * dma_free(): every buffer cost ~2x its size plus two extra pages, and every
 * request - even a 16-byte USB TD - was rounded up to a whole page.
 *
 * Now:
 *  - Large requests (> POOL_MAX or needing more than POOL_MAX alignment) take
 *    exactly ceil(size/4096) contiguous frames, mapped into heap *virtual*
 *    space that has no frames of its own (kheap_va_*).
 *  - Small requests are carved from shared 4 KiB pool pages in power-of-two
 *    classes (32..2048 bytes).  Objects are naturally aligned to their class
 *    size and never straddle a page, so physical contiguity and alignment
 *    guarantees are unchanged.
 *
 * dma_buffer_t.size is the usable size handed out: a multiple of 4096 for
 * page allocations, the class size (< 4096) for pooled ones.  dma_free()
 * relies on that distinction.
 */

#define DMA_PAGE        4096u
#define POOL_MIN        32u
#define POOL_MAX        2048u
#define POOL_NCLASSES   7           /* 32 64 128 256 512 1024 2048 */
#define POOL_MAX_OBJS   (DMA_PAGE / POOL_MIN)

struct dma_pool_page {
    struct dma_pool_page *next;
    void     *virt;
    uint64_t  phys;
    uint32_t  objsz;
    uint32_t  nobj;
    uint32_t  nfree;
    uint64_t  used[POOL_MAX_OBJS / 64];
};

static struct dma_pool_page *g_pool[POOL_NCLASSES];
static spinlock_t g_dma_lock;

static int is_pow2_u64(uint64_t x) { return x && ((x & (x - 1)) == 0); }

/* ---- page-granular path --------------------------------------------------- */

static int dma_pages_alloc(void **virt_out, uint64_t *phys_out, size_t pages, size_t align) {
    uint64_t phys = (align <= DMA_PAGE)
        ? phys_alloc_contiguous(pages)
        : phys_alloc_contiguous_aligned(pages, (uint64_t)align);
    if (!phys) return -2;

    uint64_t va = kheap_va_reserve(pages);
    if (!va) {
        for (size_t i = 0; i < pages; i++) phys_ref_dec(phys + (uint64_t)i * DMA_PAGE);
        return -3;
    }

    if (kheap_va_map(va, phys, pages) != 0) {
        kheap_va_release(va, pages);
        for (size_t i = 0; i < pages; i++) phys_ref_dec(phys + (uint64_t)i * DMA_PAGE);
        return -4;
    }

    *virt_out = (void *)(uintptr_t)va;
    *phys_out = phys;
    return 0;
}

static void dma_pages_free(void *virt, uint64_t phys, size_t pages) {
    uint64_t va = (uint64_t)(uintptr_t)virt;
    kheap_va_unmap(va, pages);
    for (size_t i = 0; i < pages; i++) phys_ref_dec(phys + (uint64_t)i * DMA_PAGE);
    kheap_va_release(va, pages);
}

/* ---- pooled small-object path --------------------------------------------- */

static int pool_class(size_t objsz) {
    int c = 0;
    for (size_t s = POOL_MIN; s < objsz; s <<= 1) c++;
    return c;
}

/* Caller holds g_dma_lock. */
static int pool_take(struct dma_pool_page *pg, void **virt, uint64_t *phys) {
    for (uint32_t w = 0; w < (pg->nobj + 63) / 64; w++) {
        uint64_t free_bits = ~pg->used[w];
        if (w == pg->nobj / 64) {                       /* mask off bits >= nobj */
            uint32_t rem = pg->nobj & 63;
            if (rem) free_bits &= ((1ULL << rem) - 1);
        }
        if (!free_bits) continue;
        uint32_t bit = (uint32_t)__builtin_ctzll(free_bits);
        uint32_t idx = w * 64 + bit;
        pg->used[w] |= 1ULL << bit;
        pg->nfree--;
        *virt = (uint8_t *)pg->virt + (size_t)idx * pg->objsz;
        *phys = pg->phys + (uint64_t)idx * pg->objsz;
        return 1;
    }
    return 0;
}

static int dma_pool_alloc(dma_buffer_t *out, size_t objsz) {
    int c = pool_class(objsz);
    void *virt = NULL; uint64_t phys = 0;

    spinlock_lock(&g_dma_lock);
    for (struct dma_pool_page *pg = g_pool[c]; pg; pg = pg->next) {
        if (pg->nfree && pool_take(pg, &virt, &phys)) goto done;
    }
    spinlock_unlock(&g_dma_lock);

    /* No room: add a pool page (outside the lock - it allocates). */
    struct dma_pool_page *np = kzalloc(sizeof(*np));
    if (!np) return -5;
    void *pv; uint64_t pp;
    if (dma_pages_alloc(&pv, &pp, 1, DMA_PAGE) != 0) { kfree(np); return -2; }
    np->virt = pv; np->phys = pp; np->objsz = (uint32_t)objsz;
    np->nobj = DMA_PAGE / (uint32_t)objsz; np->nfree = np->nobj;

    spinlock_lock(&g_dma_lock);
    np->next = g_pool[c]; g_pool[c] = np;
    pool_take(np, &virt, &phys);
done:
    spinlock_unlock(&g_dma_lock);

    out->virt = virt; out->phys = phys; out->size = objsz;
    memset(virt, 0, objsz);
    return 0;
}

static void dma_pool_free(dma_buffer_t *buf) {
    int c = pool_class(buf->size);
    struct dma_pool_page *dead = NULL;

    spinlock_lock(&g_dma_lock);
    struct dma_pool_page *prev = NULL;
    for (struct dma_pool_page *pg = g_pool[c]; pg; prev = pg, pg = pg->next) {
        if (buf->phys < pg->phys || buf->phys >= pg->phys + DMA_PAGE) continue;
        uint32_t idx = (uint32_t)((buf->phys - pg->phys) / pg->objsz);
        uint64_t bit = 1ULL << (idx & 63);
        if (!(pg->used[idx / 64] & bit)) break;         /* double free: ignore */
        pg->used[idx / 64] &= ~bit;
        pg->nfree++;
        /* Return fully idle pages, but keep one per class to avoid thrash. */
        if (pg->nfree == pg->nobj && (prev || pg->next)) {
            if (prev) prev->next = pg->next; else g_pool[c] = pg->next;
            dead = pg;
        }
        break;
    }
    spinlock_unlock(&g_dma_lock);

    if (dead) {
        dma_pages_free(dead->virt, dead->phys, 1);
        kfree(dead);
    }
}

/* ---- public API ------------------------------------------------------------ */

int dma_alloc(dma_buffer_t *out, size_t size, size_t align) {
    if (!out || size == 0) return -1;
    if (align == 0) align = DMA_PAGE;
    if (!is_pow2_u64(align)) return -1;

    /* Small request that fits a pool class (size and alignment both). */
    size_t objsz = POOL_MIN;
    while (objsz < size || objsz < align) {
        objsz <<= 1;
        if (objsz > POOL_MAX) break;
    }
    /* align == 0 used to mean "page"; callers that really need a whole page
     * of alignment (4096) fall through to the page path below. */
    if (objsz <= POOL_MAX)
        return dma_pool_alloc(out, objsz);

    size_t pages = (size + DMA_PAGE - 1) / DMA_PAGE;
    void *virt; uint64_t phys;
    int rc = dma_pages_alloc(&virt, &phys, pages, align);
    if (rc != 0) return rc;

    out->virt = virt;
    out->phys = phys;
    out->size = pages * DMA_PAGE;
    memset(out->virt, 0, out->size);
    return 0;
}

void dma_free(dma_buffer_t *buf) {
    if (!buf || !buf->virt || !buf->phys || !buf->size) return;

    if (buf->size < DMA_PAGE) dma_pool_free(buf);
    else dma_pages_free(buf->virt, buf->phys, buf->size / DMA_PAGE);

    buf->virt = NULL;
    buf->phys = 0;
    buf->size = 0;
}
