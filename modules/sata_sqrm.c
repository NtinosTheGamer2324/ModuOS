// sata_sqrm.c - AHCI SATA / SATAPI driver, SQRM DRIVE module.
//
//  * PCI AHCI controllers (class 01:06:01), up to 4.
//  * SATA disks: LBA48 and LBA28. Read, write, cache flush after each write.
//  * SATAPI: CD/DVD (read-only) with media insert/eject hotplug.
//  * Interrupt driven: MSI, else shared INTx. A process waiting for the disk
//    sleeps. Boot, idle and IRQ context cannot sleep and poll instead, as does
//    a controller with no usable interrupt. One command slot per port.

#include "moduos/kernel/sqrm.h"

SQRM_DEFINE_MODULE(SQRM_TYPE_DRIVE, "sata");

#define COM1 0x3F8

// HBA registers (dword index into ABAR)
#define H_CAP   (0x00 / 4)
#define H_GHC   (0x04 / 4)
#define H_IS    (0x08 / 4)
#define H_PI    (0x0C / 4)
#define H_CAP2  (0x24 / 4)
#define H_BOHC  (0x28 / 4)

#define CAP_SSS   (1u << 27)
#define CAP_S64A  (1u << 31)
#define GHC_HR    (1u << 0)
#define GHC_IE    (1u << 1)
#define GHC_AE    (1u << 31)

// Port registers (dword index into the port block)
#define P_CLB   (0x00 / 4)
#define P_CLBU  (0x04 / 4)
#define P_FB    (0x08 / 4)
#define P_FBU   (0x0C / 4)
#define P_IS    (0x10 / 4)
#define P_IE    (0x14 / 4)
#define P_CMD   (0x18 / 4)
#define P_TFD   (0x20 / 4)
#define P_SIG   (0x24 / 4)
#define P_SSTS  (0x28 / 4)
#define P_SCTL  (0x2C / 4)
#define P_SERR  (0x30 / 4)
#define P_CI    (0x38 / 4)

#define CMD_ST   (1u << 0)
#define CMD_SUD  (1u << 1)
#define CMD_POD  (1u << 2)
#define CMD_FRE  (1u << 4)
#define CMD_FR   (1u << 14)
#define CMD_CR   (1u << 15)

// Interface fatal, host bus data, host bus fatal, task file error
#define IS_ERRORS ((1u << 27) | (1u << 28) | (1u << 29) | (1u << 30))

// D2H register FIS, PIO setup, set device bits, PRD processed, and the errors
#define IE_MASK (IS_ERRORS | (1u << 0) | (1u << 1) | (1u << 3) | (1u << 5))
#define PRD_IRQ (1u << 31)
#define SLEEP_SLICE_MS 10               // bounds the cost of a lost interrupt

#define TFD_ERR 0x01
#define TFD_DRQ 0x08
#define TFD_BSY 0x80

#define SIG_ATAPI 0xEB140101u
#define SIG_SEMB  0xC33C0101u
#define SIG_PM    0x96690101u

#define ATA_READ_DMA       0xC8
#define ATA_WRITE_DMA      0xCA
#define ATA_READ_DMA_EXT   0x25
#define ATA_WRITE_DMA_EXT  0x35
#define ATA_FLUSH          0xE7
#define ATA_FLUSH_EXT      0xEA
#define ATA_IDENTIFY       0xEC
#define ATA_IDENTIFY_PKT   0xA1
#define ATA_PACKET         0xA0

#define MAX_CONTROLLERS 4
#define MAX_PORTS       32
#define MAX_UNITS       (MAX_CONTROLLERS * MAX_PORTS)

#define PRDT_ENTRIES  248u              // command table = 4 KiB
#define MAX_XFER      (512u * 1024u)    // at most 129 PRDs, even if fragmented
#define BOUNCE_SIZE   (64u * 1024u)
#define RETRIES       3
#define PAGE          4096u

typedef struct {
    uint32_t flags;                     // CFL | A | W | PRDTL << 16
    volatile uint32_t prdbc;
    uint32_t ctba, ctbau;
    uint32_t reserved[4];
} cmd_header_t;

typedef struct {
    uint32_t dba, dbau, reserved, dbc;
} prd_t;

typedef struct {
    uint8_t cfis[64];
    uint8_t acmd[16];
    uint8_t reserved[48];
    prd_t prdt[PRDT_ENTRIES];
} cmd_table_t;

typedef struct {
    int present, atapi, dead;
    int ctrl, port;
    int busy;
    volatile uint32_t *regs;
    volatile uint32_t irq_status;       // PxIS bits the handler has acknowledged
    sqrm_irq_completion_t irq_done;
    int s64a;

    dma_buffer_t cmd_mem;               // command list, FIS area, command table
    dma_buffer_t bounce;
    cmd_header_t *header;
    cmd_table_t *table;

    int lba48;
    uint8_t flush_cmd;                  // 0 if the drive has no flush command
    uint32_t sector_size;
    uint64_t sectors;
    char model[41];

    // ATAPI
    uint8_t sense_key, asc;
    int media_changed;
    int registered;
    blockdev_handle_t handle;
} unit_t;

typedef enum { IRQ_NONE = 0, IRQ_MSI, IRQ_INTX } irq_mode_t;

typedef struct {
    pci_device_t *dev;
    volatile uint32_t *regs;
    irq_mode_t irq;
} hba_t;

static const sqrm_kernel_api_t *g_api;
static unit_t g_units[MAX_UNITS];
static hba_t g_hbas[MAX_CONTROLLERS];
static int g_warned_no_irq;

// ---------------------------------------------------------------- helpers

static void my_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static void my_memset(void *dst, int val, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = (uint8_t)val;
}

static void log_str(const char *s) {
    g_api->com_write_string(COM1, s);
}

static void log_num(uint64_t v) {
    char b[21];
    int i = 20;
    b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    log_str(&b[i]);
}

static void log_unit(const unit_t *u, const char *msg) {
    log_str("[SATA] hba ");
    log_num((uint64_t)u->ctrl);
    log_str(" port ");
    log_num((uint64_t)u->port);
    log_str(": ");
    log_str(msg);
    log_str("\n");
}

// Serialised on the FS lock, like the other DRIVE modules: recursive, yields
// properly, and is a no-op during single-threaded boot.
static int lock(void) {
    return g_api->fs_lock ? g_api->fs_lock() : 0;
}

static void unlock(int token) {
    if (g_api->fs_unlock) g_api->fs_unlock(token);
}

// Port 0x80 writes take about 1us and work even when the tick counter is
// not advancing.
static void delay_us(uint32_t us) {
    while (us--) g_api->outb(0x80, 0);
}

// Wait until (*reg & mask) == want. 0 on success, -1 on timeout.
static int wait_reg(volatile uint32_t *reg, uint32_t mask, uint32_t want, uint32_t ms) {
    uint64_t start = g_api->get_system_ticks();
    uint64_t last = start;
    uint64_t limit = g_api->ms_to_ticks(ms);
    uint64_t frozen = 0;

    for (;;) {
        if ((*reg & mask) == want) return 0;
        uint64_t now = g_api->get_system_ticks();
        if (now != last) { last = now; frozen = 0; }
        // Fallback bound for a stopped clock.
        else if (++frozen > (uint64_t)ms * 1000u + 1000000u) return -1;
        if (now - start > limit) return -1;
        __asm__ volatile("pause" ::: "memory");
    }
}

// ---------------------------------------------------------------- interrupts

// Acknowledge everything pending on one controller and wake the waiters.
// Returns non-zero if the controller had raised the interrupt.
static int hba_service(int c) {
    volatile uint32_t *h = g_hbas[c].regs;
    int claimed = 0;

    // MSI is edge triggered: leave nothing pending, or no new message is sent.
    for (int pass = 0; pass < 8; pass++) {
        uint32_t pending = h[H_IS];
        if (!pending || pending == 0xFFFFFFFFu) break;
        claimed = 1;

        for (int i = 0; i < MAX_PORTS; i++) {
            if (!(pending & (1u << i))) continue;
            volatile uint32_t *p = h + (0x100 + i * 0x80) / 4;
            unit_t *u = &g_units[c * MAX_PORTS + i];
            uint32_t status = p[P_IS];
            // Save before clearing, so the waiter never loses an error bit.
            __atomic_fetch_or(&u->irq_status, status, __ATOMIC_SEQ_CST);
            p[P_IS] = status;
            if (u->present) g_api->irq_completion_signal(&u->irq_done);
        }
        h[H_IS] = pending;              // after the ports (write 1 to clear)
    }
    return claimed;
}

static void msi_handler(void *ctx) {
    (void)hba_service((int)(uintptr_t)ctx);
}

static int intx_handler(void) {
    int claimed = 0;
    for (int c = 0; c < MAX_CONTROLLERS; c++)
        if (g_hbas[c].irq == IRQ_INTX) claimed |= hba_service(c);
    return claimed ? 0 : -1;
}

// ---------------------------------------------------------------- port engine

static int port_stop(volatile uint32_t *p) {
    p[P_CMD] &= ~CMD_ST;
    if (wait_reg(&p[P_CMD], CMD_CR, 0, 500)) return -1;
    p[P_CMD] &= ~CMD_FRE;
    return wait_reg(&p[P_CMD], CMD_FR, 0, 500);
}

static void comreset(volatile uint32_t *p) {
    p[P_SCTL] = (p[P_SCTL] & ~0xFu) | 1u;
    delay_us(1000);
    p[P_SCTL] &= ~0xFu;
    (void)wait_reg(&p[P_SSTS], 0xF, 3, 1000);
    p[P_SERR] = 0xFFFFFFFFu;
}

// After a failed command the HBA halts the port and leaves CI set. Stopping
// the command engine clears CI and aborts any DMA; a device that stays busy
// also needs a link reset. FIS receive stays enabled throughout.
static void port_recover(unit_t *u) {
    volatile uint32_t *p = u->regs;

    p[P_CMD] &= ~CMD_ST;
    int stuck = wait_reg(&p[P_CMD], CMD_CR, 0, 500);
    p[P_SERR] = 0xFFFFFFFFu;
    p[P_IS] = 0xFFFFFFFFu;

    if (stuck || (p[P_TFD] & (TFD_BSY | TFD_DRQ))) {
        comreset(p);
        (void)wait_reg(&p[P_TFD], TFD_BSY | TFD_DRQ, 0, 5000);
    }
    if (p[P_CMD] & CMD_CR) {
        u->dead = 1;
        log_unit(u, "command engine stuck, port disabled");
        return;
    }
    p[P_IS] = 0xFFFFFFFFu;
    p[P_CMD] |= CMD_ST;
}

// ---------------------------------------------------------------- commands

typedef struct {
    uint8_t command;
    uint64_t lba;
    uint16_t count;
    uint8_t device;
    const uint8_t *cdb;                 // non-NULL: ATAPI packet command
    int write;
    uint32_t timeout_ms;
} request_t;

static void set_prd(cmd_table_t *t, uint32_t i, uint64_t phys, uint32_t len) {
    t->prdt[i].dba = (uint32_t)phys;
    t->prdt[i].dbau = (uint32_t)(phys >> 32);
    t->prdt[i].reserved = 0;
    t->prdt[i].dbc = len - 1;
}

// Describe a virtual buffer page by page, merging physically adjacent pages.
// Returns the PRD count, or -1 if the HBA cannot DMA to this buffer directly.
static int build_prdt(unit_t *u, const uint8_t *buf, uint32_t bytes) {
    if ((uintptr_t)buf & 1) return -1;

    uint32_t n = 0, len = 0;
    uint64_t start = 0;

    while (bytes) {
        uint32_t chunk = PAGE - (uint32_t)((uintptr_t)buf & (PAGE - 1));
        if (chunk > bytes) chunk = bytes;

        uint64_t phys = g_api->virt_to_phys((uint64_t)(uintptr_t)buf);
        if (!phys || (!u->s64a && phys + chunk > 0x100000000ull)) return -1;

        if (len && phys == start + len) {
            len += chunk;
        } else {
            if (len) {
                if (n == PRDT_ENTRIES - 1) return -1;
                set_prd(u->table, n++, start, len);
            }
            start = phys;
            len = chunk;
        }
        buf += chunk;
        bytes -= chunk;
    }
    if (len) set_prd(u->table, n++, start, len);
    return (int)n;
}

// Returns when the command finished, failed or timed out.
static void wait_command(unit_t *u, uint32_t timeout_ms) {
    volatile uint32_t *p = u->regs;
    uint64_t start = g_api->get_system_ticks();
    uint64_t last = start;
    uint64_t limit = g_api->ms_to_ticks(timeout_ms);
    uint64_t frozen = 0;

    // fs_lock() hands out a token only to a real process (not boot or idle),
    // which is exactly when sleeping is allowed.
    int token = lock();
    int may_sleep = token && g_hbas[u->ctrl].irq != IRQ_NONE;
    int slept_out = 0;

    for (;;) {
        // Snapshot before looking, so a completion in between is not missed.
        uint32_t seq = may_sleep ? g_api->irq_completion_snapshot(&u->irq_done) : 0;
        uint32_t status = p[P_IS];
        status |= __atomic_load_n(&u->irq_status, __ATOMIC_SEQ_CST);
        if ((status & IS_ERRORS) || !(p[P_CI] & 1u)) {
            if (slept_out && !g_warned_no_irq &&
                !__atomic_load_n(&u->irq_status, __ATOMIC_SEQ_CST)) {
                g_warned_no_irq = 1;
                log_unit(u, "command finished without an interrupt");
            }
            break;
        }

        uint64_t now = g_api->get_system_ticks();
        if (now != last) { last = now; frozen = 0; }
        else if (++frozen > (uint64_t)timeout_ms * 1000u + 1000000u) break;
        if (now - start > limit) break;

        if (may_sleep) {
            int w = g_api->irq_completion_wait(&u->irq_done, seq, SLEEP_SLICE_MS);
            slept_out = w == 1;
            if (w >= 0) continue;
            may_sleep = 0;              // no scheduler yet, or in an IRQ
        }
        __asm__ volatile("pause" ::: "memory");
    }
    unlock(token);
}

// Issue one command in slot 0 and wait for it. The PRD table must already be
// filled in. 0 on success, -1 on a device error, -2 on timeout or dead port.
static int issue_locked(unit_t *u, const request_t *r, int prds) {
    volatile uint32_t *p = u->regs;
    if (u->dead) return -2;

    if (wait_reg(&p[P_TFD], TFD_BSY | TFD_DRQ, 0, 1000)) {
        port_recover(u);
        if (u->dead || (p[P_TFD] & (TFD_BSY | TFD_DRQ))) return -2;
    }

    uint8_t *f = u->table->cfis;
    my_memset(f, 0, sizeof(u->table->cfis) + sizeof(u->table->acmd));
    f[0] = 0x27;                        // register FIS, host to device
    f[1] = 0x80;                        // this is a command
    f[2] = r->command;
    f[4] = (uint8_t)r->lba;
    f[5] = (uint8_t)(r->lba >> 8);
    f[6] = (uint8_t)(r->lba >> 16);
    f[7] = r->device;
    f[8] = (uint8_t)(r->lba >> 24);
    f[9] = (uint8_t)(r->lba >> 32);
    f[10] = (uint8_t)(r->lba >> 40);
    f[12] = (uint8_t)r->count;
    f[13] = (uint8_t)(r->count >> 8);
    if (r->cdb) my_memcpy(u->table->acmd, r->cdb, 12);

    u->header->flags = 5u                               // FIS length, dwords
                     | (r->cdb ? 1u << 5 : 0)
                     | (r->write ? 1u << 6 : 0)
                     | ((uint32_t)prds << 16);
    u->header->prdbc = 0;
    // Raised once the data has landed, which for PIO-in commands is later
    // than the PIO setup interrupt.
    if (prds) u->table->prdt[prds - 1].dbc |= PRD_IRQ;

    p[P_IS] = 0xFFFFFFFFu;
    __atomic_store_n(&u->irq_status, 0, __ATOMIC_SEQ_CST);
    __asm__ volatile("mfence" ::: "memory");
    p[P_CI] = 1u;

    wait_command(u, r->timeout_ms);

    // Hardware first, then the handler's copy: see hba_service().
    uint32_t status = p[P_IS];
    status |= __atomic_load_n(&u->irq_status, __ATOMIC_SEQ_CST);

    if (status & IS_ERRORS) { port_recover(u); return -1; }
    if (p[P_CI] & 1u) { port_recover(u); return -2; }
    if (p[P_TFD] & TFD_ERR) { port_recover(u); return -1; }
    __asm__ volatile("mfence" ::: "memory");
    return 0;
}

static int issue(unit_t *u, const request_t *r, int prds) {
    // A context that cannot take the FS lock must not cut in on a sleeper.
    if (u->busy) return -2;
    u->busy = 1;
    int rc = issue_locked(u, r, prds);
    u->busy = 0;
    return rc;
}

// Command whose data goes through the bounce buffer (or has none).
static int issue_bounce(unit_t *u, const request_t *r, uint32_t bytes) {
    if (bytes > BOUNCE_SIZE) return -1;
    if (bytes) set_prd(u->table, 0, u->bounce.phys, bytes);
    return issue(u, r, bytes ? 1 : 0);
}

// ---------------------------------------------------------------- ATA disks

static int ata_xfer_once(unit_t *u, uint64_t lba, uint32_t sectors, uint8_t *buf, int write) {
    uint32_t bytes = sectors * u->sector_size;
    request_t r;
    my_memset(&r, 0, sizeof(r));
    r.lba = lba;
    r.count = (uint16_t)sectors;
    r.write = write;
    r.timeout_ms = 10000;
    if (u->lba48) {
        r.command = write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT;
        r.device = 1 << 6;
    } else {
        r.command = write ? ATA_WRITE_DMA : ATA_READ_DMA;
        r.device = (uint8_t)((1 << 6) | ((lba >> 24) & 0x0F));
    }

    int prds = build_prdt(u, buf, bytes);
    if (prds > 0) return issue(u, &r, prds);

    // Odd address or unreachable memory: copy through the bounce buffer.
    if (bytes > BOUNCE_SIZE) return -1;
    if (write) my_memcpy(u->bounce.virt, buf, bytes);
    int rc = issue_bounce(u, &r, bytes);
    if (!rc && !write) my_memcpy(buf, u->bounce.virt, bytes);
    return rc;
}

static int ata_flush(unit_t *u) {
    if (!u->flush_cmd) return 0;
    request_t r;
    my_memset(&r, 0, sizeof(r));
    r.command = u->flush_cmd;
    r.device = 1 << 6;
    r.timeout_ms = 30000;               // the standard allows this long
    return issue(u, &r, 0);
}

static int ata_rw(unit_t *u, uint64_t lba, uint32_t count, uint8_t *buf, int write) {
    // Keep every command small enough for the bounce fallback when needed.
    uint32_t max = MAX_XFER / u->sector_size;
    if (((uintptr_t)buf & 1) || !u->s64a) max = BOUNCE_SIZE / u->sector_size;
    if (!u->lba48 && max > 256) max = 256;

    while (count) {
        uint32_t n = count > max ? max : count;
        int tries = 0;
        while (ata_xfer_once(u, lba, n, buf, write)) {
            log_unit(u, write ? "write error" : "read error");
            if (u->dead || ++tries >= RETRIES) return -1;
        }
        lba += n;
        count -= n;
        buf += (size_t)n * u->sector_size;
    }
    if (write && ata_flush(u)) {
        log_unit(u, "cache flush failed");
        return -1;
    }
    return 0;
}

// ---------------------------------------------------------------- ATAPI

// One packet command, data (if any) left in the bounce buffer.
// Returns bytes transferred, -1 on CHECK CONDITION, -2 on protocol failure.
static int atapi_packet(unit_t *u, const uint8_t *cdb, uint32_t len) {
    uint32_t limit = len > 0x8000u ? 0x8000u : len;     // bytes per DRQ block
    request_t r;
    my_memset(&r, 0, sizeof(r));
    r.command = ATA_PACKET;
    r.lba = (uint64_t)limit << 8;       // byte count goes in LBA mid/high
    r.cdb = cdb;
    r.timeout_ms = 10000;

    int rc = issue_bounce(u, &r, len);
    if (rc) return rc;
    return (int)u->header->prdbc;
}

static void atapi_request_sense(unit_t *u) {
    uint8_t cdb[12] = { 0x03, 0, 0, 0, 18 };
    u->sense_key = u->asc = 0;
    my_memset(u->bounce.virt, 0, 18);
    if (atapi_packet(u, cdb, 18) >= 14) {
        const uint8_t *s = (const uint8_t *)u->bounce.virt;
        u->sense_key = s[2] & 0x0F;
        u->asc = s[12];
    }
}

// Packet command that collects sense data on failure.
static int atapi_command(unit_t *u, const uint8_t *cdb, uint32_t len) {
    int r = atapi_packet(u, cdb, len);
    if (r == -1) {
        atapi_request_sense(u);
        if (u->sense_key == 6 && u->asc == 0x28) u->media_changed = 1;
    }
    return r;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int atapi_read_capacity(unit_t *u) {
    uint8_t cdb[12] = { 0x25 };
    int r = -1;
    for (int i = 0; i < RETRIES && r != 8; i++) r = atapi_command(u, cdb, 8);
    if (r != 8) return -1;

    const uint8_t *d = (const uint8_t *)u->bounce.virt;
    uint32_t last = get_be32(d);
    uint32_t size = get_be32(d + 4);
    if (!size) size = 2048;             // some emulators report 0
    if (size != 2048 || !last) return -1;
    u->sector_size = size;
    u->sectors = (uint64_t)last + 1;
    return 0;
}

// Wait for a disc already in the tray to spin up. 0 = ready.
static int atapi_wait_ready(unit_t *u) {
    uint8_t tur[12] = { 0x00 };
    for (int i = 0; i < 50; i++) {
        int r = atapi_command(u, tur, 0);
        if (r >= 0) return 0;
        if (r == -2 || u->asc == 0x3A) return -1;       // no medium
        delay_us(100000);
    }
    return -1;
}

static int atapi_read(unit_t *u, uint64_t lba, uint32_t count, uint8_t *buf) {
    while (count) {
        uint32_t n = count > BOUNCE_SIZE / 2048 ? BOUNCE_SIZE / 2048 : count;
        uint32_t bytes = n * 2048;
        uint8_t cdb[12] = { 0x28 };                     // READ(10)
        put_be32(cdb + 2, (uint32_t)lba);
        cdb[7] = (uint8_t)(n >> 8);
        cdb[8] = (uint8_t)n;

        int tries = 0;
        while (atapi_command(u, cdb, bytes) != (int)bytes) {
            if (u->dead || u->media_changed || u->asc == 0x3A || ++tries >= RETRIES) {
                log_unit(u, "disc read error");
                return -1;
            }
            delay_us(100000);
        }
        my_memcpy(buf, u->bounce.virt, bytes);
        lba += n;
        count -= n;
        buf += bytes;
    }
    return 0;
}

// ---------------------------------------------------------------- blockdev

static int sata_get_info(void *ctx, blockdev_info_t *out) {
    unit_t *u = (unit_t *)ctx;
    if (!u || !out) return -1;
    my_memset(out, 0, sizeof(*out));
    out->sector_size = u->sector_size;
    out->sector_count = u->sectors;
    out->flags = u->atapi ? (BLOCKDEV_F_READONLY | BLOCKDEV_F_REMOVABLE) : 0;
    my_memcpy(out->model, u->model, sizeof(u->model));
    return 0;
}

static int check_range(const unit_t *u, uint64_t lba, uint32_t count, const void *buf, size_t buf_sz) {
    if (!u || !buf || !count) return -1;
    if (lba >= u->sectors || count > u->sectors - lba) return -1;
    if (buf_sz / u->sector_size < count) return -1;
    return 0;
}

static int sata_read(void *ctx, uint64_t lba, uint32_t count, void *buf, size_t buf_sz) {
    unit_t *u = (unit_t *)ctx;
    int t = lock();
    int r = check_range(u, lba, count, buf, buf_sz);
    if (!r) {
        if (!u->atapi)             r = ata_rw(u, lba, count, (uint8_t *)buf, 0);
        else if (u->media_changed) r = -1;   // old mount must not see new disc
        else                       r = atapi_read(u, lba, count, (uint8_t *)buf);
    }
    unlock(t);
    return r;
}

static int sata_write(void *ctx, uint64_t lba, uint32_t count, const void *buf, size_t buf_sz) {
    unit_t *u = (unit_t *)ctx;
    int t = lock();
    int r = check_range(u, lba, count, buf, buf_sz);
    if (!r) r = u->atapi ? -1 : ata_rw(u, lba, count, (uint8_t *)(uintptr_t)buf, 1);
    unlock(t);
    return r;
}

static const blockdev_ops_t g_ops = {
    .get_info = sata_get_info,
    .read = sata_read,
    .write = sata_write,
};

static void register_unit(unit_t *u) {
    if (g_api->block_register(&g_ops, u, &u->handle) != 0) {
        log_unit(u, "block_register failed");
        return;
    }
    u->registered = 1;
    log_str(u->atapi ? "[SATAPI] " : "[SATA] ");
    log_str(u->model);
    log_str(": ");
    log_num(u->sectors);
    log_str(" sectors x ");
    log_num(u->sector_size);
    log_str("\n");
}

// ---------------------------------------------------------------- hotplug

static void media_poll(unit_t *u) {
    uint8_t tur[12] = { 0x00 };                         // TEST UNIT READY
    int r = atapi_command(u, tur, 0);
    int ready = r >= 0;
    int gone = r == -1 && u->asc == 0x3A;

    if (u->registered && (gone || u->media_changed)) {
        if (g_api->block_unregister(u->handle) == 0) u->registered = 0;
    }
    if (!u->registered && ready) {
        u->media_changed = 0;
        if (atapi_read_capacity(u) == 0) register_unit(u);
    }
}

static void media_thread(void *arg) {
    (void)arg;
    for (;;) {
        for (int i = 0; i < MAX_UNITS; i++) {
            unit_t *u = &g_units[i];
            if (!u->present || !u->atapi || u->dead) continue;
            int t = lock();
            media_poll(u);
            unlock(t);
        }
        g_api->kthread_sleep_ms(2000);
    }
}

// ---------------------------------------------------------------- probe

// IDENTIFY strings are byte-swapped and space padded. The model ends up in a
// devfs node name, so keep it printable and free of '/'.
static void copy_model(char *out, const uint16_t *id) {
    for (int i = 0; i < 20; i++) {
        out[i * 2] = (char)(id[27 + i] >> 8);
        out[i * 2 + 1] = (char)id[27 + i];
    }
    int n = 40;
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == 0)) n--;
    out[n] = 0;
    for (int i = 0; i < n; i++)
        if (out[i] < 0x20 || out[i] > 0x7E || out[i] == '/') out[i] = '_';
}

static int identify(unit_t *u) {
    request_t r;
    my_memset(&r, 0, sizeof(r));
    r.command = u->atapi ? ATA_IDENTIFY_PKT : ATA_IDENTIFY;
    r.timeout_ms = 5000;
    my_memset(u->bounce.virt, 0, 512);
    if (issue_bounce(u, &r, 512)) return -1;

    const uint16_t *id = (const uint16_t *)u->bounce.virt;
    copy_model(u->model, id);

    if (u->atapi) {
        uint8_t type = (id[0] >> 8) & 0x1F;
        u->sector_size = 2048;
        return (type == 0 || type == 5 || type == 7) ? 0 : -1;   // no tapes etc.
    }

    u->sector_size = 512;
    // Word 106: logical sectors longer than 256 words (4Kn drives).
    if ((id[106] & 0xD000) == 0x5000) {
        uint32_t bytes = (id[117] | ((uint32_t)id[118] << 16)) * 2;
        if (bytes < 512 || bytes > 4096 || (bytes & (bytes - 1))) return -1;
        u->sector_size = bytes;
    }

    int sets_valid = (id[83] & 0xC000) == 0x4000;
    u->sectors = id[60] | ((uint32_t)id[61] << 16);
    if (id[83] & (1u << 10)) {
        uint64_t n = (uint64_t)id[100] | ((uint64_t)id[101] << 16) |
                     ((uint64_t)id[102] << 32) | ((uint64_t)id[103] << 48);
        if (n) { u->lba48 = 1; u->sectors = n; }
    }
    if (sets_valid) {
        if (u->lba48 && (id[83] & (1u << 13)))  u->flush_cmd = ATA_FLUSH_EXT;
        else if (id[83] & (1u << 12))           u->flush_cmd = ATA_FLUSH;
    }
    return u->sectors ? 0 : -1;
}

static void port_release(unit_t *u) {
    u->regs[P_IE] = 0;
    if (port_stop(u->regs) == 0) {
        // Only hand memory back once the HBA can no longer write to it.
        g_api->dma_free(&u->cmd_mem);
        g_api->dma_free(&u->bounce);
    }
    u->present = 0;
}

static void probe_port(int ctrl, int port, volatile uint32_t *regs, int s64a) {
    unit_t *u = &g_units[ctrl * MAX_PORTS + port];
    u->ctrl = ctrl;
    u->port = port;
    u->regs = regs;
    u->s64a = s64a;

    if (port_stop(regs)) { log_unit(u, "port will not stop"); return; }

    if (g_api->dma_alloc(&u->cmd_mem, 2 * PAGE, PAGE)) return;
    if (g_api->dma_alloc(&u->bounce, BOUNCE_SIZE, PAGE)) {
        g_api->dma_free(&u->cmd_mem);
        return;
    }
    if (!s64a && (u->cmd_mem.phys + u->cmd_mem.size > 0x100000000ull ||
                  u->bounce.phys + u->bounce.size > 0x100000000ull)) {
        log_unit(u, "no DMA memory below 4 GiB");
        g_api->dma_free(&u->cmd_mem);
        g_api->dma_free(&u->bounce);
        return;
    }

    my_memset(u->cmd_mem.virt, 0, 2 * PAGE);
    u->header = (cmd_header_t *)u->cmd_mem.virt;        // slot 0
    u->table = (cmd_table_t *)((uint8_t *)u->cmd_mem.virt + PAGE);
    uint64_t list = u->cmd_mem.phys;
    uint64_t fis = list + 1024;
    uint64_t table = list + PAGE;
    u->header->ctba = (uint32_t)table;
    u->header->ctbau = (uint32_t)(table >> 32);
    regs[P_CLB] = (uint32_t)list;
    regs[P_CLBU] = (uint32_t)(list >> 32);
    regs[P_FB] = (uint32_t)fis;
    regs[P_FBU] = (uint32_t)(fis >> 32);

    g_api->irq_completion_init(&u->irq_done);
    regs[P_IE] = 0;
    regs[P_SERR] = 0xFFFFFFFFu;
    regs[P_IS] = 0xFFFFFFFFu;

    // FIS receive must be on before the device can deliver its signature.
    regs[P_CMD] |= CMD_FRE;
    if (wait_reg(&regs[P_TFD], TFD_BSY | TFD_DRQ, 0, 10000)) {
        log_unit(u, "device stayed busy");
        port_release(u);
        return;
    }
    regs[P_CMD] |= CMD_ST;

    uint32_t sig = regs[P_SIG];
    if (sig == SIG_SEMB || sig == SIG_PM) {             // unsupported
        port_release(u);
        return;
    }
    u->atapi = sig == SIG_ATAPI;

    if (identify(u)) {
        log_unit(u, "IDENTIFY failed");
        port_release(u);
        return;
    }
    u->present = 1;
}

static void init_controller(pci_device_t *d, int index) {
    uint64_t phys = g_api->pci_get_bar_phys(d, 5);
    if (!phys) { log_str("[SATA] controller has no ABAR\n"); return; }

    g_api->pci_enable_memory_space(d);
    volatile uint32_t *h = (volatile uint32_t *)g_api->ioremap(phys, 0x4000);
    if (!h || h[H_CAP] == 0 || h[H_CAP] == 0xFFFFFFFFu) {
        log_str("[SATA] cannot access ABAR\n");
        return;
    }

    // BIOS/OS handoff, if the controller implements it.
    if (h[H_CAP2] & 1u) {
        h[H_BOHC] |= 1u << 1;                           // OS owned
        if (wait_reg(&h[H_BOHC], 1u << 0, 0, 25))       // BIOS owned
            log_str("[SATA] BIOS handoff timeout\n");
        else
            (void)wait_reg(&h[H_BOHC], 1u << 4, 0, 2000);   // BIOS busy
    }

    h[H_GHC] |= GHC_AE;
    h[H_GHC] |= GHC_HR;
    if (wait_reg(&h[H_GHC], GHC_HR, 0, 1000)) {
        log_str("[SATA] HBA reset timeout\n");
        return;
    }
    h[H_GHC] |= GHC_AE;
    h[H_GHC] &= ~GHC_IE;

    g_hbas[index].dev = d;
    g_hbas[index].regs = h;

    // Bus mastering only now that firmware DMA addresses are gone.
    g_api->pci_enable_bus_mastering(d);

    uint32_t cap = h[H_CAP];
    uint32_t implemented = h[H_PI];

    for (int i = 0; i < MAX_PORTS; i++) {
        if (!(implemented & (1u << i))) continue;
        volatile uint32_t *p = h + (0x100 + i * 0x80) / 4;
        if (cap & CAP_SSS) p[P_CMD] |= CMD_SUD;         // staggered spin-up
        p[P_CMD] |= CMD_POD;
    }

    // Links come back up in parallel after the reset: one shared settle time
    // covers every port, so empty ports cost nothing extra.
    for (int ms = 0; ms < 100; ms++) delay_us(1000);

    for (int i = 0; i < MAX_PORTS; i++) {
        if (!(implemented & (1u << i))) continue;
        volatile uint32_t *p = h + (0x100 + i * 0x80) / 4;
        // DET 1: a device is there but the link is still negotiating.
        if ((p[P_SSTS] & 0xF) == 1) (void)wait_reg(&p[P_SSTS], 0xF, 3, 1000);
        uint32_t ssts = p[P_SSTS];
        if ((ssts & 0xF) != 3 || ((ssts >> 8) & 0xF) != 1) continue;
        probe_port(index, i, p, (cap & CAP_S64A) != 0);
    }
    h[H_IS] = 0xFFFFFFFFu;
}

static void enable_interrupts(int c) {
    hba_t *hba = &g_hbas[c];
    int used = 0;
    for (int i = 0; i < MAX_PORTS; i++) used |= g_units[c * MAX_PORTS + i].present;
    if (!used) return;

    pci_device_t *d = hba->dev;
    if (g_api->sdk_version >= SQRM_SDK_VERSION_MAKE(1, 2) && g_api->pci_msi_enable &&
        g_api->pci_msi_disable &&
        g_api->pci_msi_enable(d, msi_handler, (void *)(uintptr_t)c) == 0) {
        hba->irq = IRQ_MSI;
    } else if (g_api->register_shared_irq && d->interrupt_line > 0 &&
               d->interrupt_line < 16) {
        // Clear "INTx disable" in case the firmware left it set.
        uint16_t cmd = g_api->pcie_cfg_read16(0, d->bus, d->device, d->function, 0x04);
        g_api->pcie_cfg_write16(0, d->bus, d->device, d->function, 0x04,
                                (uint16_t)(cmd & ~(1u << 10)));
        hba->irq = IRQ_INTX;            // the handler checks this
        if (g_api->register_shared_irq(d->interrupt_line, intx_handler, 0x3) != 0)
            hba->irq = IRQ_NONE;
    }
    if (hba->irq == IRQ_NONE) {
        log_str("[SATA] no usable interrupt, polling\n");
        return;
    }
    log_str(hba->irq == IRQ_MSI ? "[SATA] using MSI\n" : "[SATA] using INTx\n");

    for (int i = 0; i < MAX_PORTS; i++) {
        unit_t *u = &g_units[c * MAX_PORTS + i];
        if (!u->present) continue;
        u->regs[P_IS] = 0xFFFFFFFFu;
        u->regs[P_IE] = IE_MASK;
    }
    hba->regs[H_IS] = 0xFFFFFFFFu;
    hba->regs[H_GHC] |= GHC_IE;
}

static int is_ahci(const pci_device_t *d) {
    return d && d->class_code == 0x01 && d->subclass == 0x06 && d->prog_if == 0x01;
}

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || api->abi_version != 1 ||
        api->sdk_version < SQRM_SDK_VERSION_MAKE(1, 1) ||
        !api->pci_get_device_count || !api->pci_get_device ||
        !api->pci_enable_memory_space || !api->pci_enable_bus_mastering ||
        !api->pcie_cfg_read16 || !api->pcie_cfg_write16 || !api->pci_get_bar_phys ||
        !api->ioremap || !api->virt_to_phys || !api->dma_alloc || !api->dma_free ||
        !api->irq_completion_init || !api->irq_completion_snapshot ||
        !api->irq_completion_signal || !api->irq_completion_wait ||
        !api->outb || !api->get_system_ticks || !api->ms_to_ticks || !api->block_register)
        return -1;
    g_api = api;

    int n = api->pci_get_device_count();

    // Quiesce every HBA first: later ones must not keep doing firmware DMA
    // while earlier ones are being probed. (0x04 = command, bit 2 = master.)
    for (int i = 0; i < n; i++) {
        pci_device_t *d = api->pci_get_device(i);
        if (!is_ahci(d)) continue;
        uint16_t cmd = api->pcie_cfg_read16(0, d->bus, d->device, d->function, 0x04);
        api->pcie_cfg_write16(0, d->bus, d->device, d->function, 0x04,
                              (uint16_t)(cmd & ~(1u << 2)));
    }

    int controllers = 0;
    for (int i = 0; i < n && controllers < MAX_CONTROLLERS; i++) {
        pci_device_t *d = api->pci_get_device(i);
        if (is_ahci(d)) init_controller(d, controllers++);
    }

    for (int c = 0; c < controllers; c++) enable_interrupts(c);

    int optical = 0;
    for (int i = 0; i < MAX_UNITS; i++) {
        unit_t *u = &g_units[i];
        if (!u->present) continue;
        if (!u->atapi) {
            register_unit(u);
        } else {
            optical++;
            // Discs already in the tray must be there for boot detection.
            if (atapi_wait_ready(u) == 0 && atapi_read_capacity(u) == 0) {
                u->media_changed = 0;
                register_unit(u);
            }
        }
    }

    // SDK 2.1+: watch for insert/eject.
    int watching = 0;
    if (optical && api->sdk_version >= SQRM_SDK_VERSION_MAKE(2, 1) &&
        api->kthread_create && api->kthread_sleep_ms && api->block_unregister)
        watching = api->kthread_create("sata-media", media_thread, 0) == 0;

    for (int i = 0; i < MAX_UNITS; i++)
        if (g_units[i].registered) return 0;

    // A non-zero return unloads the image, so stay loaded if the thread exists.
    if (watching) return 0;

    log_str("[SATA] no usable drives\n");
    for (int i = 0; i < MAX_UNITS; i++)
        if (g_units[i].present) port_release(&g_units[i]);

    // A shared INTx handler cannot be removed, so the image has to stay.
    int keep = 0;
    for (int c = 0; c < controllers; c++) {
        if (g_hbas[c].irq == IRQ_NONE) continue;
        g_hbas[c].regs[H_GHC] &= ~GHC_IE;
        if (g_hbas[c].irq == IRQ_MSI) g_api->pci_msi_disable(g_hbas[c].dev);
        else keep = 1;
    }
    return keep ? 0 : -1;
}