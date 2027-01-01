// ata_sqrm.c - legacy parallel ATA / ATAPI (IDE) driver, SQRM DRIVE module.
//
//  * PCI IDE controllers (class 01:01), compatibility and native mode, and the
//    ISA ports 0x1F0/0x170 on machines without a PCI IDE function.
//  * ATA disks: LBA48, LBA28 and CHS. Read, write, cache flush.
//  * ATAPI: CD/DVD (read-only) with media insert/eject hotplug.
//  * Interrupt driven PIO: IRQ 14/15 in compatibility mode, shared PCI INTx in
//    native mode (IDE has no MSI). A process waiting for the drive sleeps.
//    Boot, idle and IRQ context cannot sleep and poll instead, as does a
//    channel with no usable interrupt. Short waits that raise no interrupt
//    (selection, reset, first write DRQ) are polled. No bus-master DMA.
//
// Include in initmod.tpk to boot from an IDE disk or CD.

#include "moduos/kernel/sqrm.h"

SQRM_DEFINE_MODULE(SQRM_TYPE_DRIVE, "ata");

#define COM1 0x3F8

// Command block registers (offset from channel io base)
#define R_DATA     0
#define R_ERROR    1
#define R_FEATURES 1
#define R_COUNT    2
#define R_LBA0     3
#define R_LBA1     4
#define R_LBA2     5
#define R_DEVSEL   6
#define R_STATUS   7
#define R_COMMAND  7

#define ST_ERR  0x01
#define ST_DRQ  0x08
#define ST_DF   0x20
#define ST_DRDY 0x40
#define ST_BSY  0x80

#define CTL_NIEN 0x02
#define CTL_SRST 0x04

#define CMD_READ          0x20
#define CMD_READ_EXT      0x24
#define CMD_WRITE         0x30
#define CMD_WRITE_EXT     0x34
#define CMD_INIT_PARAMS   0x91
#define CMD_PACKET        0xA0
#define CMD_IDENTIFY_PKT  0xA1
#define CMD_FLUSH         0xE7
#define CMD_FLUSH_EXT     0xEA
#define CMD_IDENTIFY      0xEC

#define MAX_CHANNELS   4
#define MAX_UNITS      (MAX_CHANNELS * 2)
#define MAX_PER_CMD    128u
#define RETRIES        3
#define SLEEP_SLICE_MS 10               // bounds the cost of a lost interrupt
#define MAX_MISSED_IRQS 3
#define ATAPI_BYTE_LIMIT 0x8000u

typedef struct {
    uint16_t io, ctl;
    uint16_t bmis;                  // bus-master status port, 0 if none
    int irq;                        // interrupt line, 0 if unknown
    int native;                     // PCI native mode: shared, level, active low
    int irq_on;
    uint8_t nien;                   // CTL_NIEN while interrupts are not used
    volatile uint32_t irq_count;
    int missed;
    int busy;                       // a command is in flight (it may sleep)
    sqrm_irq_completion_t irq_done;
} channel_t;

typedef struct {
    int present;
    int atapi;
    channel_t *ch;
    uint8_t slave;

    int lba, lba48;
    uint16_t cyls, heads, spt;     // CHS geometry when !lba
    int need_params;               // CHS: resend geometry after a reset
    uint8_t flush_cmd;             // 0 if the drive has no flush command

    uint32_t sector_size;
    uint64_t sectors;
    char model[41];

    // ATAPI
    uint8_t cdb_len;
    uint8_t sense_key, asc;
    int media_changed;
    int registered;
    blockdev_handle_t handle;
} unit_t;

static const sqrm_kernel_api_t *g_api;
static channel_t g_channels[MAX_CHANNELS];
static unit_t g_units[MAX_UNITS];
static int g_nchannels;
static uint16_t g_id[256];          // IDENTIFY scratch (init only)

// ---------------------------------------------------------------- helpers

// Local copies: the module reaches the kernel only through g_api.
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

// Every driver path that touches the ports is serialised on the FS lock: it is
// recursive, yields properly, and is a no-op during single-threaded boot.
static int lock(void) {
    return g_api->fs_lock ? g_api->fs_lock() : 0;
}

static void unlock(int token) {
    if (g_api->fs_unlock) g_api->fs_unlock(token);
}

// PIO data transfers, one word at a time through the kernel API.
// Byte accesses keep this safe for unaligned caller buffers.
static void pio_read(uint16_t port, void *buf, uint32_t words) {
    uint8_t *p = (uint8_t *)buf;
    while (words--) {
        uint16_t w = g_api->inw(port);
        *p++ = (uint8_t)w;
        *p++ = (uint8_t)(w >> 8);
    }
}

static void pio_write(uint16_t port, const void *buf, uint32_t words) {
    const uint8_t *p = (const uint8_t *)buf;
    while (words--) {
        g_api->outw(port, (uint16_t)(p[0] | ((uint16_t)p[1] << 8)));
        p += 2;
    }
}

static uint8_t rd(const channel_t *c, int reg) { return g_api->inb((uint16_t)(c->io + reg)); }
static void wr(const channel_t *c, int reg, uint8_t v) { g_api->outb((uint16_t)(c->io + reg), v); }

// ~400ns: four reads of the alternate status register.
static void delay400(const channel_t *c) {
    for (int i = 0; i < 4; i++) (void)g_api->inb(c->ctl);
}

// Port 0x80 writes take about 1us. sleep_ms() is not used because the tick
// counter does not move when we are called with interrupts masked.
static void delay_us(uint32_t us) {
    while (us--) g_api->outb(0x80, 0);
}

// ---------------------------------------------------------------- interrupts

// Reading the status register drops INTRQ. The bus-master status bit, where
// there is one, says whether this channel raised a shared line.
static int channel_irq(int n) {
    channel_t *c = &g_channels[n];
    uint8_t bm = c->bmis ? g_api->inb(c->bmis) : 0;
    (void)rd(c, R_STATUS);
    if (bm & 0x04)                      // write 1 to clear, keep bits 5 and 6
        g_api->outb(c->bmis, (uint8_t)((bm & 0x60) | 0x04));
    c->irq_count++;
    g_api->irq_completion_signal(&c->irq_done);
    // An ISA line is ours alone. On a PCI line let others look unless claimed.
    return (!c->native || (bm & 0x04)) ? 0 : -1;
}

static int irq_ch0(void) { return channel_irq(0); }
static int irq_ch1(void) { return channel_irq(1); }
static int irq_ch2(void) { return channel_irq(2); }
static int irq_ch3(void) { return channel_irq(3); }
static int (*const g_irq_handlers[MAX_CHANNELS])(void) = { irq_ch0, irq_ch1, irq_ch2, irq_ch3 };

// Wait until (status & mask) == want and BSY is clear. With use_irq the caller
// sleeps until the drive interrupts, if the context allows it.
// Returns 0, -1 on ERR/DF, -2 on timeout or a vanished device.
static int wait_common(channel_t *c, uint8_t mask, uint8_t want, uint32_t ms, int use_irq) {
    uint64_t start = g_api->get_system_ticks();
    uint64_t last = start;
    uint64_t limit = g_api->ms_to_ticks(ms);
    uint64_t frozen = 0;

    // fs_lock() hands out a token only to a real process (not boot or idle),
    // which is exactly when sleeping is allowed.
    int token = (use_irq && c->irq_on) ? lock() : 0;
    int may_sleep = token != 0;
    int slept_out = 0;
    uint32_t irqs = c->irq_count;
    int result = -2;

    for (;;) {
        // Snapshot before looking, so an interrupt in between is not missed.
        uint32_t seq = may_sleep ? g_api->irq_completion_snapshot(&c->irq_done) : 0;
        uint8_t st = g_api->inb(c->ctl);
        if (st == 0xFF) break;
        if (!(st & ST_BSY)) {
            if (st & (ST_ERR | ST_DF)) { result = -1; break; }
            if ((st & mask) == want) { result = 0; break; }
        }
        uint64_t now = g_api->get_system_ticks();
        if (now != last) { last = now; frozen = 0; }
        // Fallback bound for a stopped clock.
        else if (++frozen > (uint64_t)ms * 1000u + 1000000u) break;
        if (now - start > limit) break;

        if (may_sleep) {
            int w = g_api->irq_completion_wait(&c->irq_done, seq, SLEEP_SLICE_MS);
            slept_out = w == 1;
            if (w >= 0) continue;
            may_sleep = 0;              // no scheduler yet, or in an IRQ
        }
        __asm__ volatile("pause" ::: "memory");
    }

    // Finished, but the line stayed silent: after a few of these, poll.
    if (result == 0 && slept_out && c->irq_count == irqs &&
        ++c->missed >= MAX_MISSED_IRQS) {
        c->irq_on = 0;
        c->nien = CTL_NIEN;
        g_api->outb(c->ctl, c->nien);
        log_str("[ATA] interrupts not arriving, polling channel\n");
    }
    unlock(token);
    return result;
}

// Polled: for short waits that the drive does not announce with an interrupt.
static int wait_status(channel_t *c, uint8_t mask, uint8_t want, uint32_t ms) {
    return wait_common(c, mask, want, ms, 0);
}

// For the phases that end with INTRQ.
static int wait_irq(channel_t *c, uint8_t mask, uint8_t want, uint32_t ms) {
    return wait_common(c, mask, want, ms, 1);
}

static int wait_idle(channel_t *c, uint32_t ms) {
    int r = wait_status(c, ST_DRQ, 0, ms);
    return r == -1 ? 0 : r;        // a stale ERR bit does not make it busy
}

static int select_unit(const unit_t *u, uint8_t devsel_bits) {
    channel_t *c = u->ch;
    if (wait_idle(c, 5000)) return -1;
    wr(c, R_DEVSEL, (uint8_t)(0xA0 | (u->slave << 4) | devsel_bits));
    delay400(c);
    return wait_idle(c, 5000);
}

// Software reset. Affects both drives on the channel.
static int channel_reset(channel_t *c) {
    g_api->outb(c->ctl, (uint8_t)(CTL_SRST | c->nien));
    delay_us(10);
    g_api->outb(c->ctl, c->nien);
    delay_us(2000);
    for (int i = 0; i < MAX_UNITS; i++)
        if (g_units[i].present && g_units[i].ch == c && !g_units[i].lba)
            g_units[i].need_params = 1;
    return wait_idle(c, 10000);
}

// ---------------------------------------------------------------- ATA

static int chs_set_params(unit_t *u) {
    if (select_unit(u, (uint8_t)(u->heads - 1))) return -1;
    wr(u->ch, R_COUNT, (uint8_t)u->spt);
    wr(u->ch, R_COMMAND, CMD_INIT_PARAMS);
    delay400(u->ch);
    if (wait_irq(u->ch, 0, 0, 5000)) return -1;
    u->need_params = 0;
    return 0;
}

// One READ/WRITE SECTORS command, n <= MAX_PER_CMD.
static int ata_xfer_once(unit_t *u, uint64_t lba, uint32_t n, uint8_t *buf, int write) {
    channel_t *c = u->ch;
    uint8_t cmd;

    if (u->lba48 && lba + n > 0x0FFFFFFFull) {
        if (select_unit(u, 0x40)) return -1;
        wr(c, R_COUNT, (uint8_t)(n >> 8));
        wr(c, R_LBA0, (uint8_t)(lba >> 24));
        wr(c, R_LBA1, (uint8_t)(lba >> 32));
        wr(c, R_LBA2, (uint8_t)(lba >> 40));
        wr(c, R_COUNT, (uint8_t)n);
        wr(c, R_LBA0, (uint8_t)lba);
        wr(c, R_LBA1, (uint8_t)(lba >> 8));
        wr(c, R_LBA2, (uint8_t)(lba >> 16));
        cmd = write ? CMD_WRITE_EXT : CMD_READ_EXT;
    } else if (u->lba) {
        if (select_unit(u, (uint8_t)(0x40 | ((lba >> 24) & 0x0F)))) return -1;
        wr(c, R_COUNT, (uint8_t)n);
        wr(c, R_LBA0, (uint8_t)lba);
        wr(c, R_LBA1, (uint8_t)(lba >> 8));
        wr(c, R_LBA2, (uint8_t)(lba >> 16));
        cmd = write ? CMD_WRITE : CMD_READ;
    } else {
        if (u->need_params && chs_set_params(u)) return -1;
        uint32_t l = (uint32_t)lba;
        uint32_t cyl = l / ((uint32_t)u->heads * u->spt);
        uint32_t head = (l / u->spt) % u->heads;
        if (select_unit(u, (uint8_t)head)) return -1;
        wr(c, R_COUNT, (uint8_t)n);
        wr(c, R_LBA0, (uint8_t)(l % u->spt + 1));
        wr(c, R_LBA1, (uint8_t)cyl);
        wr(c, R_LBA2, (uint8_t)(cyl >> 8));
        cmd = write ? CMD_WRITE : CMD_READ;
    }

    wr(c, R_COMMAND, cmd);
    delay400(c);

    for (uint32_t i = 0; i < n; i++) {
        // The first write block is requested without an interrupt.
        if (wait_common(c, ST_DRQ, ST_DRQ, 30000, !write || i)) return -1;
        if (write) pio_write(c->io, buf, u->sector_size / 2);
        else       pio_read(c->io, buf, u->sector_size / 2);
        buf += u->sector_size;
        delay400(c);
    }

    int r = wait_common(c, ST_DRQ, 0, 30000, write);
    (void)rd(c, R_STATUS);
    return r ? -1 : 0;
}

static int ata_flush(unit_t *u) {
    if (!u->flush_cmd) return 0;
    if (select_unit(u, 0x40)) return -1;
    wr(u->ch, R_COMMAND, u->flush_cmd);
    delay400(u->ch);
    int r = wait_irq(u->ch, 0, 0, 30000);
    (void)rd(u->ch, R_STATUS);
    return r ? -1 : 0;
}

static int ata_rw(unit_t *u, uint64_t lba, uint32_t count, uint8_t *buf, int write) {
    while (count) {
        uint32_t n = count > MAX_PER_CMD ? MAX_PER_CMD : count;
        int tries = 0;
        while (ata_xfer_once(u, lba, n, buf, write)) {
            log_str(write ? "[ATA] write error, LBA " : "[ATA] read error, LBA ");
            log_num(lba);
            log_str("\n");
            channel_reset(u->ch);
            if (++tries >= RETRIES) return -1;
        }
        lba += n;
        count -= n;
        buf += (size_t)n * u->sector_size;
    }
    if (write && ata_flush(u)) {
        log_str("[ATA] cache flush failed\n");
        channel_reset(u->ch);
        return -1;
    }
    return 0;
}

// ---------------------------------------------------------------- ATAPI

// Send one packet command with a device-to-host (or no) data phase.
// Returns bytes stored, -1 on CHECK CONDITION, -2 on a protocol failure.
static int atapi_packet(unit_t *u, const uint8_t *cdb, uint8_t *buf, uint32_t len) {
    channel_t *c = u->ch;
    uint16_t pkt[8] = {0};
    my_memcpy(pkt, cdb, 12);

    if (select_unit(u, 0)) return -2;
    wr(c, R_FEATURES, 0);                       // PIO, no overlap
    wr(c, R_LBA1, (uint8_t)ATAPI_BYTE_LIMIT);
    wr(c, R_LBA2, (uint8_t)(ATAPI_BYTE_LIMIT >> 8));
    wr(c, R_COMMAND, CMD_PACKET);
    delay400(c);

    int r = wait_status(c, ST_DRQ, ST_DRQ, 5000);
    if (r) return r;
    pio_write(c->io, pkt, u->cdb_len / 2);

    uint32_t done = 0;
    for (;;) {
        delay400(c);
        r = wait_irq(c, 0, 0, 30000);           // BSY clear
        if (r) return r;
        uint8_t st = rd(c, R_STATUS);
        if (!(st & ST_DRQ)) break;              // command complete

        uint32_t bytes = rd(c, R_LBA1) | ((uint32_t)rd(c, R_LBA2) << 8);
        if (!bytes) return -2;
        uint32_t words = (bytes + 1) / 2;
        uint32_t fit = (len - done) / 2;
        if (fit > words) fit = words;
        if (fit) pio_read(c->io, buf + done, fit);
        done += fit * 2;
        for (uint32_t i = fit; i < words; i++) (void)g_api->inw(c->io);   // drain
    }
    return (int)done;
}

static void atapi_request_sense(unit_t *u) {
    uint8_t cdb[12] = { 0x03, 0, 0, 0, 18 };
    uint8_t s[18] = {0};
    u->sense_key = 0xFF;
    u->asc = 0;
    if (atapi_packet(u, cdb, s, sizeof(s)) >= 14) {
        u->sense_key = s[2] & 0x0F;
        u->asc = s[12];
    }
}

// Packet command with error handling. Returns bytes stored or -1.
static int atapi_command(unit_t *u, const uint8_t *cdb, uint8_t *buf, uint32_t len) {
    for (int tries = 0; tries < 30; tries++) {
        int r = atapi_packet(u, cdb, buf, len);
        if (r >= 0) return r;

        if (r == -2) {
            channel_reset(u->ch);
            if (tries >= RETRIES) return -1;
            continue;
        }

        atapi_request_sense(u);
        if (u->asc == 0x3A) return -1;                  // no medium
        if (u->sense_key == 6) {                        // unit attention
            if (u->asc == 0x28) {                       // disc was swapped
                u->media_changed = 1;
                return -1;
            }
            continue;                                   // e.g. reset: retry
        }
        if (u->sense_key == 2 && u->asc == 0x04) {      // spinning up
            delay_us(100000);
            continue;
        }
        if (tries >= RETRIES) return -1;
    }
    return -1;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int atapi_read_capacity(unit_t *u) {
    uint8_t cdb[12] = { 0x25 };
    uint8_t d[8];
    if (atapi_command(u, cdb, d, sizeof(d)) != 8) return -1;

    uint32_t last = get_be32(d), bs = get_be32(d + 4);
    if (bs < 512 || bs > 4096 || (bs & (bs - 1)) || !last || last == 0xFFFFFFFFu) return -1;
    u->sectors = (uint64_t)last + 1;
    u->sector_size = bs;
    return 0;
}

static int atapi_read(unit_t *u, uint64_t lba, uint32_t count, uint8_t *buf) {
    while (count) {
        uint32_t n = count > 32 ? 32 : count;           // 64 KiB of CD data
        uint8_t cdb[12] = { 0x28 };                     // READ(10)
        put_be32(cdb + 2, (uint32_t)lba);
        cdb[7] = (uint8_t)(n >> 8);
        cdb[8] = (uint8_t)n;
        uint32_t bytes = n * u->sector_size;
        if (atapi_command(u, cdb, buf, bytes) != (int)bytes) return -1;
        lba += n;
        count -= n;
        buf += bytes;
    }
    return 0;
}

// ---------------------------------------------------------------- blockdev

static int ata_get_info(void *ctx, blockdev_info_t *out) {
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

static int ata_read(void *ctx, uint64_t lba, uint32_t count, void *buf, size_t buf_sz) {
    unit_t *u = (unit_t *)ctx;
    int t = lock();
    int r = check_range(u, lba, count, buf, buf_sz);
    // A context that cannot take the FS lock must not cut in on a sleeper.
    if (!r && u->ch->busy) r = -1;
    if (!r) {
        u->ch->busy = 1;
        if (!u->atapi)             r = ata_rw(u, lba, count, buf, 0);
        else if (u->media_changed) r = -1;   // old mount must not see new disc
        else                       r = atapi_read(u, lba, count, buf);
        u->ch->busy = 0;
    }
    unlock(t);
    return r;
}

static int ata_write(void *ctx, uint64_t lba, uint32_t count, const void *buf, size_t buf_sz) {
    unit_t *u = (unit_t *)ctx;
    int t = lock();
    int r = check_range(u, lba, count, buf, buf_sz);
    if (!r && u->ch->busy) r = -1;
    if (!r) {
        u->ch->busy = 1;
        r = u->atapi ? -1 : ata_rw(u, lba, count, (uint8_t *)(uintptr_t)buf, 1);
        u->ch->busy = 0;
    }
    unlock(t);
    return r;
}

static const blockdev_ops_t g_ops = {
    .get_info = ata_get_info,
    .read = ata_read,
    .write = ata_write,
};

static void register_unit(unit_t *u) {
    if (g_api->block_register(&g_ops, u, &u->handle) != 0) {
        log_str("[ATA] block_register failed\n");
        return;
    }
    u->registered = 1;
    log_str(u->atapi ? "[ATAPI] " : "[ATA] ");
    log_str(u->model);
    log_str(": ");
    log_num(u->sectors);
    log_str(" sectors x ");
    log_num(u->sector_size);
    log_str(u->atapi ? "\n" : u->lba48 ? " (LBA48)\n" : u->lba ? " (LBA28)\n" : " (CHS)\n");
}

// ---------------------------------------------------------------- hotplug

static void media_poll(unit_t *u) {
    uint8_t tur[12] = { 0x00 };                         // TEST UNIT READY
    int ready = 0, gone = 0;

    int r = atapi_packet(u, tur, 0, 0);
    if (r >= 0) {
        ready = 1;
    } else if (r == -1) {
        atapi_request_sense(u);
        if (u->asc == 0x3A) gone = 1;
        if (u->sense_key == 6 && u->asc == 0x28) u->media_changed = 1;
    } else {
        channel_reset(u->ch);
    }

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
            if (!g_units[i].present || !g_units[i].atapi) continue;
            int t = lock();
            if (!g_units[i].ch->busy) {
                g_units[i].ch->busy = 1;
                media_poll(&g_units[i]);
                g_units[i].ch->busy = 0;
            }
            unlock(t);
        }
        g_api->kthread_sleep_ms(2000);
    }
}

// ---------------------------------------------------------------- probe

static void copy_model(char *out) {
    for (int i = 0; i < 20; i++) {                      // words 27..46, byte swapped
        out[i * 2] = (char)(g_id[27 + i] >> 8);
        out[i * 2 + 1] = (char)g_id[27 + i];
    }
    int n = 40;
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == 0)) n--;
    out[n] = 0;
    for (int i = 0; i < n; i++)
        if (out[i] < 0x20 || out[i] > 0x7E || out[i] == '/') out[i] = '_';
}

static int identify(unit_t *u, uint8_t cmd) {
    channel_t *c = u->ch;
    if (select_unit(u, 0)) return -1;
    wr(c, R_COUNT, 0);
    wr(c, R_LBA0, 0);
    wr(c, R_LBA1, 0);
    wr(c, R_LBA2, 0);
    wr(c, R_COMMAND, cmd);
    delay400(c);
    if (rd(c, R_STATUS) == 0) return -1;                // nothing there
    if (wait_irq(c, ST_DRQ, ST_DRQ, 5000)) return -1;
    pio_read(c->io, g_id, 256);
    (void)rd(c, R_STATUS);
    return 0;
}

static int setup_ata(unit_t *u) {
    if (g_id[0] & 0x8000) return -1;
    u->sector_size = 512;
    // Word 106: logical sectors longer than 256 words (4Kn drives).
    if ((g_id[106] & 0xD000) == 0x5000) {
        uint32_t bytes = (g_id[117] | ((uint32_t)g_id[118] << 16)) * 2;
        if (bytes < 512 || bytes > 4096 || (bytes & (bytes - 1))) return -1;
        u->sector_size = bytes;
    }

    u->lba = (g_id[49] & (1u << 9)) != 0;
    int sets_valid = (g_id[83] & 0xC000) == 0x4000;

    if (u->lba) {
        u->sectors = g_id[60] | ((uint32_t)g_id[61] << 16);
        if (sets_valid && (g_id[83] & (1u << 10))) {
            uint64_t n = (uint64_t)g_id[100] | ((uint64_t)g_id[101] << 16) |
                         ((uint64_t)g_id[102] << 32) | ((uint64_t)g_id[103] << 48);
            if (n) { u->lba48 = 1; u->sectors = n; }
        }
    } else {
        // Prefer the current translation, else the factory geometry.
        int cur = (g_id[53] & 1) && g_id[54] && g_id[55] && g_id[56];
        u->cyls  = g_id[cur ? 54 : 1];
        u->heads = g_id[cur ? 55 : 3];
        u->spt   = g_id[cur ? 56 : 6];
        if (!u->cyls || !u->heads || u->heads > 16 || !u->spt || u->spt > 255) return -1;
        u->sectors = (uint64_t)u->cyls * u->heads * u->spt;
        u->need_params = 1;
    }

    if (sets_valid) {
        if (u->lba48 && (g_id[83] & (1u << 13)))  u->flush_cmd = CMD_FLUSH_EXT;
        else if (g_id[83] & (1u << 12))           u->flush_cmd = CMD_FLUSH;
    }
    return u->sectors ? 0 : -1;
}

static void probe_unit(channel_t *c, int slave) {
    unit_t *u = &g_units[(c - g_channels) * 2 + slave];
    u->ch = c;
    u->slave = (uint8_t)slave;

    if (select_unit(u, 0)) return;
    uint8_t mid = rd(c, R_LBA1), hi = rd(c, R_LBA2);    // post-reset signature
    int atapi = (mid == 0x14 && hi == 0xEB) || (mid == 0x69 && hi == 0x96);

    if (!atapi && identify(u, CMD_IDENTIFY) != 0) {
        // Some devices only reveal the packet signature after aborting.
        mid = rd(c, R_LBA1);
        hi = rd(c, R_LBA2);
        if (!((mid == 0x14 && hi == 0xEB) || (mid == 0x69 && hi == 0x96))) return;
        atapi = 1;
    }

    if (atapi) {
        if (identify(u, CMD_IDENTIFY_PKT) != 0) return;
        uint8_t type = (g_id[0] >> 8) & 0x1F;
        if (type != 0 && type != 5 && type != 7) return;    // no tapes etc.
        u->atapi = 1;
        u->cdb_len = (g_id[0] & 3) == 1 ? 16 : 12;
        u->sector_size = 2048;
    } else if (setup_ata(u) != 0) {
        return;
    }

    copy_model(u->model);
    u->present = 1;
}

static void add_channel(uint16_t io, uint16_t ctl, int irq, int native, uint16_t bmis) {
    if (g_nchannels >= MAX_CHANNELS || !io || !ctl) return;
    channel_t *c = &g_channels[g_nchannels];
    c->io = io;
    c->ctl = ctl;
    c->irq = irq;
    c->native = native;
    c->bmis = bmis;
    c->nien = CTL_NIEN;             // quiet until a handler is installed

    if (g_api->inb(ctl) == 0xFF) return;                // floating bus
    wr(c, R_DEVSEL, 0xA0);
    delay400(c);
    if (channel_reset(c)) return;
    g_nchannels++;

    probe_unit(c, 0);
    probe_unit(c, 1);
}

static void find_channels(void) {
    int found_pci = 0;
    int n = g_api->pci_get_device_count ? g_api->pci_get_device_count() : 0;

    for (int i = 0; i < n; i++) {
        pci_device_t *d = g_api->pci_get_device(i);
        if (!d || d->class_code != 0x01 || d->subclass != 0x01) continue;
        found_pci = 1;
        g_api->pci_enable_io_space(d);

        // BAR4: bus-master registers, used only for their interrupt status.
        uint16_t bm = (d->bar[4] & 1u) ? (uint16_t)(d->bar[4] & ~3u) : 0;

        for (int ch = 0; ch < 2; ch++) {
            uint16_t bmis = bm ? (uint16_t)(bm + ch * 8 + 2) : 0;
            if (d->prog_if & (1u << (ch * 2))) {        // native mode: BARs
                uint16_t io  = (uint16_t)(d->bar[ch * 2] & ~3u);
                uint16_t ctl = (uint16_t)(d->bar[ch * 2 + 1] & ~3u);
                if (io && ctl) {
                    int line = (d->interrupt_line < 16) ? d->interrupt_line : 0;
                    add_channel(io, (uint16_t)(ctl + 2), line, 1, bmis);
                }
            } else {                                    // compatibility mode
                add_channel(ch ? 0x170 : 0x1F0, ch ? 0x376 : 0x3F6,
                            ch ? 15 : 14, 0, bmis);
            }
        }
    }

    if (!found_pci) {                                   // ISA-only machine
        add_channel(0x1F0, 0x3F6, 14, 0, 0);
        add_channel(0x170, 0x376, 15, 0, 0);
    }
}

// PCI "INTx disable" may have been left set by firmware.
static void enable_intx(void) {
    if (g_api->sdk_version < SQRM_SDK_VERSION_MAKE(1, 1) || !g_api->pci_get_device_count ||
        !g_api->pcie_cfg_read16 || !g_api->pcie_cfg_write16) return;
    int n = g_api->pci_get_device_count();
    for (int i = 0; i < n; i++) {
        pci_device_t *d = g_api->pci_get_device(i);
        if (!d || d->class_code != 0x01 || d->subclass != 0x01) continue;
        uint16_t cmd = g_api->pcie_cfg_read16(0, d->bus, d->device, d->function, 0x04);
        g_api->pcie_cfg_write16(0, d->bus, d->device, d->function, 0x04,
                                (uint16_t)(cmd & ~(1u << 10)));
    }
}

// Returns non-zero if any handler was installed (it cannot be removed).
static int enable_interrupts(void) {
    int installed = 0;
    if (g_api->sdk_version < SQRM_SDK_VERSION_MAKE(2, 3) || !g_api->register_shared_irq ||
        !g_api->irq_completion_init || !g_api->irq_completion_snapshot ||
        !g_api->irq_completion_signal || !g_api->irq_completion_wait) {
        log_str("[ATA] kernel has no IRQ completions, polling\n");
        return 0;
    }
    enable_intx();

    for (int n = 0; n < g_nchannels; n++) {
        channel_t *c = &g_channels[n];
        if (!g_units[n * 2].present && !g_units[n * 2 + 1].present) continue;
        if (!c->irq) continue;

        g_api->irq_completion_init(&c->irq_done);
        (void)rd(c, R_STATUS);                  // drop anything stale
        if (g_api->register_shared_irq(c->irq, g_irq_handlers[n],
                                       c->native ? 0x3 : 0) != 0) continue;
        installed = 1;
        c->irq_on = 1;
        c->nien = 0;
        g_api->outb(c->ctl, c->nien);
        log_str("[ATA] channel using IRQ ");
        log_num((uint64_t)c->irq);
        log_str("\n");
    }
    return installed;
}

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || api->abi_version != 1 || !api->inb || !api->inw || !api->outb || !api->outw ||
        !api->get_system_ticks || !api->ms_to_ticks || !api->block_register)
        return -1;
    g_api = api;

    find_channels();
    int handlers = enable_interrupts();

    int disks = 0, packet = 0;
    for (int i = 0; i < MAX_UNITS; i++) {
        unit_t *u = &g_units[i];
        if (!u->present) continue;
        if (!u->atapi) {
            register_unit(u);
            disks += u->registered;
        } else {
            packet++;
            // Discs already in the tray must be there for boot detection.
            if (atapi_read_capacity(u) == 0) register_unit(u);
        }
    }

    // SDK 2.1+: watch for insert/eject.
    int watching = 0;
    if (packet && api->sdk_version >= SQRM_SDK_VERSION_MAKE(2, 1) &&
        api->kthread_create && api->kthread_sleep_ms && api->block_unregister)
        watching = api->kthread_create("ata-media", media_thread, 0) == 0;

    for (int i = 0; i < MAX_UNITS; i++)
        if (g_units[i].registered) return 0;

    // A non-zero return unloads the image, so stay loaded if the thread exists.
    if (watching) return 0;
    log_str(disks || packet ? "[ATA] no usable media\n" : "[ATA] no drives found\n");
    if (handlers) return 0;         // the image must stay: the IRQ points into it
    return -1;
}