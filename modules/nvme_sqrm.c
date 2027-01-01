// nvme_sqrm.c - NVMe SSD driver, SQRM DRIVE module.
//
//  * PCI NVMe controllers (class 01:08:02), up to 4, 8 namespaces each.
//  * Read, write, flush after each write. DMA straight into the caller's buffer
//    (PRPs), with a large request split over up to 16 commands in flight.
//  * Metadata formats (separate or extended LBA) and end-to-end protection.
//    Misaligned buffers and extended LBAs go through a bounce buffer.
//  * Interrupt driven: MSI-X, else MSI, else shared INTx. A process waiting for
//    the drive sleeps. Boot, idle and IRQ context cannot sleep and poll the
//    completion queue instead. One request at a time per controller.
//  * Hotplug: namespaces added, removed or resized (asynchronous events), and
//    a controller that disappears. Adding a controller needs PCI hotplug.
//  * Shutdown notification on power off and reboot (SDK 2.4).
//
// Include in initmod.tpk to boot from an NVMe drive.

#include "moduos/kernel/sqrm.h"

SQRM_DEFINE_MODULE(SQRM_TYPE_DRIVE, "nvme");

#define COM1 0x3F8

// Controller registers (dword index into BAR0)
#define R_CAP_LO  (0x00 / 4)
#define R_CAP_HI  (0x04 / 4)
#define R_VS      (0x08 / 4)
#define R_INTMS   (0x0C / 4)
#define R_INTMC   (0x10 / 4)
#define R_CC      (0x14 / 4)
#define R_CSTS    (0x1C / 4)
#define R_AQA     (0x24 / 4)
#define R_ASQ     (0x28 / 4)
#define R_ACQ     (0x30 / 4)
#define R_DOORBELL 0x1000

#define CC_EN      (1u << 0)
#define CC_QSIZES  ((6u << 16) | (4u << 20))    // 64 byte SQE, 16 byte CQE
#define CSTS_RDY   (1u << 0)
#define CSTS_CFS   (1u << 1)

#define ADM_CREATE_SQ   0x01
#define ADM_CREATE_CQ   0x05
#define ADM_IDENTIFY    0x06
#define ADM_GET_LOG     0x02
#define ADM_SET_FEATURE 0x09
#define ADM_ASYNC_EVENT 0x0C
#define AER_CID         0xFFFFu
#define CC_SHN_NORMAL   (1u << 14)
#define CSTS_SHST       (3u << 2)
#define CSTS_SHST_DONE  (2u << 2)
#define PRACT           (1u << 29)          // controller handles protection info
#define PRCHK_GUARD     (1u << 28)
#define IO_FLUSH        0x00
#define IO_WRITE        0x01
#define IO_READ         0x02

#define MAX_CONTROLLERS 4
#define MAX_NS          8
#define QDEPTH          64u
#define MAX_INFLIGHT    16u
#define META_SIZE       (64u * 1024u)
#define PAGE            4096u
#define MAX_XFER        (128u * 1024u)
#define BOUNCE_SIZE     (64u * 1024u)
#define BAR_MAP_SIZE    0x4000u
#define RETRIES         3
#define IO_TIMEOUT_MS   30000u
#define SLEEP_SLICE_MS  10              // bounds the cost of a lost interrupt

// Pages within the queue allocation
enum { PG_ASQ, PG_ACQ, PG_IOSQ, PG_IOCQ, PG_ID, PG_PRP, PG_COUNT = PG_PRP + MAX_INFLIGHT };

typedef struct {
    uint32_t opcode_cid, nsid;
    uint32_t reserved[2];
    uint64_t mptr, prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
} sqe_t;

typedef struct {
    uint32_t result, reserved;
    uint32_t sq;
    uint32_t status;                    // cid | phase << 16 | status << 17
} cqe_t;

typedef struct {
    sqe_t *sq;
    volatile cqe_t *cq;
    uint32_t id, tail, head, phase;
} queue_t;

typedef enum { IRQ_NONE = 0, IRQ_MSIX, IRQ_MSI, IRQ_INTX } irq_mode_t;

struct ctrl;

typedef struct {
    struct ctrl *c;
    uint32_t nsid, sector_size;
    uint64_t sectors;
    uint32_t ms;                        // metadata bytes transferred per block
    int extended;                       // metadata interleaved with the data
    uint32_t pi;                        // protection type, 0 if none
    blockdev_handle_t handle;
    int registered;
} ns_t;

typedef struct ctrl {
    pci_device_t *dev;
    volatile uint32_t *regs;
    int index, dead, busy;
    irq_mode_t irq;
    sqrm_irq_completion_t irq_done;
    sqrm_irq_completion_t event;        // an admin completion: maybe a hotplug event
    volatile uint32_t irq_count;
    int aer_armed, changed, notices;
    uint32_t version, oaes, ctratt;

    uint32_t stride, depth, ready_ms, max_xfer;
    int has_flush_cache;
    char model[41];

    dma_buffer_t mem, bounce, meta;
    queue_t admin, io;
    uint16_t generation;                // high byte of the command id
    uint32_t pending;                   // slots still in flight
    int status[MAX_INFLIGHT];
    uint16_t cid[MAX_INFLIGHT];
    ns_t ns[MAX_NS];
} ctrl_t;

static const sqrm_kernel_api_t *g_api;
static ctrl_t g_ctrls[MAX_CONTROLLERS];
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

static void log_ctrl(const ctrl_t *c, const char *msg) {
    log_str("[NVMe] controller ");
    log_num((uint64_t)c->index);
    log_str(": ");
    log_str(msg);
    log_str("\n");
}

static int lock(void) {
    return g_api->fs_lock ? g_api->fs_lock() : 0;
}

static void unlock(int token) {
    if (g_api->fs_unlock) g_api->fs_unlock(token);
}

static uint8_t *page_virt(const ctrl_t *c, int pg) { return (uint8_t *)c->mem.virt + pg * PAGE; }
static uint64_t page_phys(const ctrl_t *c, int pg) { return c->mem.phys + pg * PAGE; }

// Wait until CSTS.RDY == ready. 0 on success.
static int wait_ready(ctrl_t *c, uint32_t ready) {
    uint64_t start = g_api->get_system_ticks();
    uint64_t limit = g_api->ms_to_ticks(c->ready_ms);
    uint64_t spins = 0;

    for (;;) {
        uint32_t s = c->regs[R_CSTS];
        if (s == 0xFFFFFFFFu) return -1;
        if ((s & CSTS_RDY) == ready) return 0;
        if (ready && (s & CSTS_CFS)) return -1;
        if (g_api->get_system_ticks() - start > limit) return -1;
        g_api->outb(0x80, 0);                   // ~1us
        if (++spins > (uint64_t)c->ready_ms * 2000u) return -1;   // stopped clock
    }
}

// ---------------------------------------------------------------- interrupts

static int cq_pending(const queue_t *q) {
    return q->cq && ((q->cq[q->head].status >> 16) & 1u) == q->phase;
}

static void signal_ctrl(ctrl_t *c) {
    c->irq_count++;
    g_api->irq_completion_signal(&c->irq_done);
}

// MSI and MSI-X: edge triggered, the waiter consumes the entry.
static void msi_handler(void *ctx) {
    ctrl_t *c = (ctrl_t *)ctx;
    if (cq_pending(&c->admin)) g_api->irq_completion_signal(&c->event);
    signal_ctrl(c);
}

// INTx stays asserted until the CQ head moves, so mask it until the waiter does.
static int intx_handler(void) {
    int claimed = -1;
    for (int i = 0; i < MAX_CONTROLLERS; i++) {
        ctrl_t *c = &g_ctrls[i];
        if (c->irq != IRQ_INTX || (!cq_pending(&c->admin) && !cq_pending(&c->io))) continue;
        c->regs[R_INTMS] = 1;
        msi_handler(c);
        claimed = 0;
    }
    return claimed;
}

static void enable_interrupts(ctrl_t *c) {
    pci_device_t *d = c->dev;
    g_api->irq_completion_init(&c->irq_done);
    g_api->irq_completion_init(&c->event);

    if (g_api->pci_msix_enable && g_api->pci_msix_set_handler && g_api->pci_msix_disable &&
        g_api->pci_msix_enable(d, 1) == 0) {
        if (g_api->pci_msix_set_handler(d, 0, msi_handler, c) == 0) {
            c->irq = IRQ_MSIX;
            log_ctrl(c, "using MSI-X");
            return;
        }
        g_api->pci_msix_disable(d);
    }
    if (g_api->pci_msi_enable && g_api->pci_msi_disable &&
        g_api->pci_msi_enable(d, msi_handler, c) == 0) {
        c->irq = IRQ_MSI;
        log_ctrl(c, "using MSI");
        return;
    }
    if (g_api->register_shared_irq && d->interrupt_line > 0 && d->interrupt_line < 16) {
        uint16_t cmd = g_api->pcie_cfg_read16(0, d->bus, d->device, d->function, 0x04);
        g_api->pcie_cfg_write16(0, d->bus, d->device, d->function, 0x04,
                                (uint16_t)(cmd & ~(1u << 10)));
        c->irq = IRQ_INTX;              // the handler checks this
        if (g_api->register_shared_irq(d->interrupt_line, intx_handler, 0x3) == 0) {
            log_ctrl(c, "using INTx");
            return;
        }
        c->irq = IRQ_NONE;
    }
    log_ctrl(c, "no usable interrupt, polling");
}

// ---------------------------------------------------------------- commands

static void ring(ctrl_t *c, uint32_t qid, int is_cq, uint32_t value) {
    c->regs[(R_DOORBELL + (2 * qid + (uint32_t)is_cq) * c->stride) / 4] = value;
}

// Consume everything that has completed, on both queues.
static void reap(ctrl_t *c) {
    queue_t *queues[2] = { &c->admin, &c->io };
    for (int i = 0; i < 2; i++) {
        queue_t *q = queues[i];
        int seen = 0;
        while (cq_pending(q)) {
            __asm__ volatile("lfence" ::: "memory");
            uint32_t status = q->cq[q->head].status;
            if (++q->head == c->depth) { q->head = 0; q->phase ^= 1u; }
            seen = 1;

            uint16_t cid = (uint16_t)status;
            uint32_t slot = cid & 0xFF;
            if (cid == AER_CID) {
                c->aer_armed = 0;
                if (!(status >> 17)) c->changed = 1;
            } else if (slot < MAX_INFLIGHT && (c->pending & (1u << slot)) && c->cid[slot] == cid) {
                c->status[slot] = (int)(status >> 17);
                c->pending &= ~(1u << slot);
            }                                   // else stale
        }
        if (seen) ring(c, q->id, 1, q->head);
    }
    if (c->irq == IRQ_INTX) c->regs[R_INTMC] = 1;
}

static void push(ctrl_t *c, queue_t *q, const sqe_t *cmd) {
    my_memcpy(&q->sq[q->tail], cmd, sizeof(*cmd));
    q->tail = (q->tail + 1) % c->depth;
}

// Submit n commands together and wait for all of them.
// 0 on success, >0 NVMe status (bit 14 = do not retry), -1 on timeout.
static int submit(ctrl_t *c, queue_t *q, sqe_t *cmds, uint32_t n, uint32_t timeout_ms) {
    // fs_lock() hands out a token only to a real process (not boot or idle),
    // which is exactly when sleeping is allowed.
    int token = lock();
    int may_sleep = token && c->irq != IRQ_NONE;
    int slept_out = 0;
    uint32_t irqs = c->irq_count;

    c->generation++;
    c->pending = 0;
    for (uint32_t i = 0; i < n; i++) {
        c->cid[i] = (uint16_t)(((c->generation & 0x7F) << 8) | i);
        cmds[i].opcode_cid = (cmds[i].opcode_cid & 0xFF) | ((uint32_t)c->cid[i] << 16);
        c->status[i] = 0;
        c->pending |= 1u << i;
        push(c, q, &cmds[i]);
    }
    if (c->irq == IRQ_INTX) c->regs[R_INTMC] = 1;
    __asm__ volatile("mfence" ::: "memory");
    ring(c, q->id, 0, q->tail);

    uint64_t start = g_api->get_system_ticks();
    uint64_t last = start;
    uint64_t limit = g_api->ms_to_ticks(timeout_ms);
    uint64_t frozen = 0;

    for (;;) {
        // Snapshot before looking, so a completion in between is not missed.
        uint32_t seq = may_sleep ? g_api->irq_completion_snapshot(&c->irq_done) : 0;

        reap(c);
        if (!c->pending) break;

        if (c->regs[R_CSTS] & CSTS_CFS) break;  // fatal, or device gone
        uint64_t now = g_api->get_system_ticks();
        if (now != last) { last = now; frozen = 0; }
        else if (++frozen > (uint64_t)timeout_ms * 1000u + 1000000u) break;
        if (now - start > limit) break;

        if (may_sleep) {
            int w = g_api->irq_completion_wait(&c->irq_done, seq, SLEEP_SLICE_MS);
            slept_out = w == 1;
            if (w >= 0) continue;
            may_sleep = 0;              // no scheduler yet, or in an IRQ
        }
        __asm__ volatile("pause" ::: "memory");
    }

    int rc = c->pending ? -1 : 0;
    for (uint32_t i = 0; !rc && i < n; i++) rc = c->status[i];
    c->pending = 0;
    if (rc >= 0 && slept_out && c->irq_count == irqs && !g_warned_no_irq) {
        g_warned_no_irq = 1;
        log_ctrl(c, "command finished without an interrupt");
    }
    unlock(token);
    return rc;
}

static int admin(ctrl_t *c, uint8_t op, uint32_t nsid, uint64_t prp1,
                 uint32_t cdw10, uint32_t cdw11) {
    sqe_t cmd;
    my_memset(&cmd, 0, sizeof(cmd));
    cmd.opcode_cid = op;
    cmd.nsid = nsid;
    cmd.prp1 = prp1;
    cmd.cdw10 = cdw10;
    cmd.cdw11 = cdw11;
    return submit(c, &c->admin, &cmd, 1, 5000);
}

static int identify(ctrl_t *c, uint32_t nsid, uint32_t cns) {
    my_memset(page_virt(c, PG_ID), 0, PAGE);
    return admin(c, ADM_IDENTIFY, nsid, page_phys(c, PG_ID), cns, 0);
}

// Leave one request outstanding: it completes when something changes.
static void arm_events(ctrl_t *c) {
    if (!c->notices || c->aer_armed || c->dead) return;
    sqe_t cmd;
    my_memset(&cmd, 0, sizeof(cmd));
    cmd.opcode_cid = ADM_ASYNC_EVENT | (AER_CID << 16);
    push(c, &c->admin, &cmd);
    c->aer_armed = 1;
    __asm__ volatile("mfence" ::: "memory");
    ring(c, 0, 0, c->admin.tail);
}

static void queue_reset(ctrl_t *c, queue_t *q, uint32_t id, int sq_page, int cq_page) {
    q->id = id;
    q->tail = q->head = 0;
    q->phase = 1;
    q->sq = (sqe_t *)page_virt(c, sq_page);
    q->cq = (volatile cqe_t *)page_virt(c, cq_page);
}

// Disable the controller. Once this succeeds it no longer does any DMA.
static int ctrl_disable(ctrl_t *c) {
    c->regs[R_CC] &= ~CC_EN;
    return wait_ready(c, 0);
}

// Reset the controller and build both queue pairs. Also the error recovery.
static int ctrl_start(ctrl_t *c) {
    if (ctrl_disable(c)) return -1;

    my_memset(c->mem.virt, 0, PG_ID * PAGE);    // the four queues
    c->aer_armed = 0;
    queue_reset(c, &c->admin, 0, PG_ASQ, PG_ACQ);
    queue_reset(c, &c->io, 1, PG_IOSQ, PG_IOCQ);

    c->regs[R_AQA] = ((c->depth - 1) << 16) | (c->depth - 1);
    c->regs[R_ASQ] = (uint32_t)page_phys(c, PG_ASQ);
    c->regs[R_ASQ + 1] = (uint32_t)(page_phys(c, PG_ASQ) >> 32);
    c->regs[R_ACQ] = (uint32_t)page_phys(c, PG_ACQ);
    c->regs[R_ACQ + 1] = (uint32_t)(page_phys(c, PG_ACQ) >> 32);
    c->regs[R_CC] = CC_QSIZES;
    c->regs[R_CC] = CC_QSIZES | CC_EN;
    if (wait_ready(c, CSTS_RDY)) return -1;

    // One I/O submission and completion queue (counts are zero based).
    if (admin(c, ADM_SET_FEATURE, 0, 0, 0x07, 0)) return -1;

    uint32_t size = ((c->depth - 1) << 16) | 1u;
    uint32_t cq_flags = 1u | (c->irq != IRQ_NONE ? 2u : 0);     // contiguous, IEN, vector 0
    if (admin(c, ADM_CREATE_CQ, 0, page_phys(c, PG_IOCQ), size, cq_flags)) return -1;
    if (admin(c, ADM_CREATE_SQ, 0, page_phys(c, PG_IOSQ), size, 1u | (1u << 16))) return -1;
    // A reset forgets which events were asked for.
    if (c->notices && admin(c, ADM_SET_FEATURE, 0, 0, 0x0B, 1u << 8)) c->notices = 0;
    return 0;
}

// ---------------------------------------------------------------- I/O

// Point the command at a virtual buffer. -1 if it cannot be DMA'd directly.
static int set_prps(ctrl_t *c, uint32_t slot, sqe_t *cmd, const uint8_t *buf, uint32_t bytes) {
    if ((uintptr_t)buf & 3) return -1;
    cmd->prp1 = g_api->virt_to_phys((uint64_t)(uintptr_t)buf);
    cmd->prp2 = 0;
    if (!cmd->prp1) return -1;

    uint32_t first = PAGE - (uint32_t)((uintptr_t)buf & (PAGE - 1));
    if (bytes <= first) return 0;
    buf += first;
    bytes -= first;

    uint64_t *list = (uint64_t *)page_virt(c, PG_PRP + (int)slot);
    uint32_t n = 0;
    for (uint32_t off = 0; off < bytes; off += PAGE) {
        list[n] = g_api->virt_to_phys((uint64_t)(uintptr_t)(buf + off));
        if (!list[n++]) return -1;
    }
    cmd->prp2 = n == 1 ? list[0] : page_phys(c, PG_PRP + (int)slot);
    return 0;
}

// Run I/O commands, resetting the controller if it stops answering. Reads and
// writes may safely be repeated, so a failure retries the whole batch.
static int io_commands(ctrl_t *c, sqe_t *cmds, uint32_t n) {
    for (int tries = 0; tries < RETRIES && !c->dead; tries++) {
        int rc = submit(c, &c->io, cmds, n, IO_TIMEOUT_MS);
        if (rc == 0) return 0;
        log_ctrl(c, rc < 0 ? "command timed out, resetting" : "command failed");
        if (rc < 0) {
            if (ctrl_start(c)) {
                (void)ctrl_disable(c);
                c->dead = 1;
                log_ctrl(c, "reset failed, controller disabled");
            } else {
                arm_events(c);
                c->changed = 1;             // events may have been lost
            }
        }
        if (rc > 0 && (rc & (1 << 14))) break;          // do not retry
    }
    return -1;
}

static void rw_command(const ns_t *ns, sqe_t *cmd, uint64_t lba, uint32_t n, int write) {
    my_memset(cmd, 0, sizeof(*cmd));
    cmd->opcode_cid = write ? IO_WRITE : IO_READ;
    cmd->nsid = ns->nsid;
    cmd->cdw10 = (uint32_t)lba;
    cmd->cdw11 = (uint32_t)(lba >> 32);
    cmd->cdw12 = n - 1;
    if (ns->pi) {
        // The controller generates the guard on writes and checks it on reads.
        cmd->cdw12 |= PRACT | (write ? 0 : PRCHK_GUARD);
        if (ns->pi != 3) cmd->cdw14 = (uint32_t)lba;    // reference tag
    }
}

static int ns_rw(ns_t *ns, uint64_t lba, uint32_t count, uint8_t *buf, int write) {
    ctrl_t *c = ns->c;
    uint32_t ss = ns->sector_size;
    while (count) {
        sqe_t cmds[MAX_INFLIGHT];
        uint32_t batch = 0;

        // Direct DMA: fill as many slots as the request needs. Metadata shares
        // one buffer, so those namespaces go one command at a time.
        uint32_t slots = ns->ms ? 1 : MAX_INFLIGHT;
        if (slots > c->depth - 1) slots = c->depth - 1;
        uint32_t queued = 0;
        while (!ns->extended && batch < slots && queued < count) {
            uint32_t n = c->max_xfer / ss;
            if (n > count - queued) n = count - queued;
            if (ns->ms && n > META_SIZE / ns->ms) n = META_SIZE / ns->ms;
            sqe_t *cmd = &cmds[batch];
            rw_command(ns, cmd, lba + queued, n, write);
            if (set_prps(c, batch, cmd, buf + (size_t)queued * ss, n * ss)) break;
            if (ns->ms) {
                my_memset(c->meta.virt, 0, n * ns->ms);
                cmd->mptr = c->meta.phys;
            }
            queued += n;
            batch++;
        }

        if (!batch) {                       // bounce, one command
            uint32_t stride = ss + (ns->extended ? ns->ms : 0);
            uint32_t n = BOUNCE_SIZE / stride;
            if (n > c->max_xfer / stride) n = c->max_xfer / stride;
            if (ns->ms && n > META_SIZE / ns->ms) n = META_SIZE / ns->ms;
            if (n > count) n = count;
            if (!n) return -1;

            uint8_t *bounce = (uint8_t *)c->bounce.virt;
            rw_command(ns, &cmds[0], lba, n, write);
            if (write) {
                my_memset(bounce, 0, n * stride);
                for (uint32_t i = 0; i < n; i++)
                    my_memcpy(bounce + i * stride, buf + (size_t)i * ss, ss);
            }
            if (set_prps(c, 0, &cmds[0], bounce, n * stride)) return -1;
            if (ns->ms && !ns->extended) {
                my_memset(c->meta.virt, 0, n * ns->ms);
                cmds[0].mptr = c->meta.phys;
            }
            if (io_commands(c, cmds, 1)) return -1;
            if (!write)
                for (uint32_t i = 0; i < n; i++)
                    my_memcpy(buf + (size_t)i * ss, bounce + i * stride, ss);
            queued = n;
        } else if (io_commands(c, cmds, batch)) {
            return -1;
        }

        lba += queued;
        count -= queued;
        buf += (size_t)queued * ss;
    }
    if (write && c->has_flush_cache) {
        sqe_t cmd;
        my_memset(&cmd, 0, sizeof(cmd));
        cmd.opcode_cid = IO_FLUSH;
        cmd.nsid = ns->nsid;
        if (io_commands(c, &cmd, 1)) return -1;
    }
    return 0;
}

// ---------------------------------------------------------------- blockdev

static int nvme_get_info(void *ctx, blockdev_info_t *out) {
    ns_t *ns = (ns_t *)ctx;
    if (!ns || !out) return -1;
    my_memset(out, 0, sizeof(*out));
    out->sector_size = ns->sector_size;
    out->sector_count = ns->sectors;
    my_memcpy(out->model, ns->c->model, sizeof(ns->c->model));
    return 0;
}

static int transfer(ns_t *ns, uint64_t lba, uint32_t count, void *buf, size_t buf_sz, int write) {
    if (!ns || !buf || !count) return -1;
    if (lba >= ns->sectors || count > ns->sectors - lba) return -1;
    if (buf_sz / ns->sector_size < count) return -1;

    int t = lock();
    int r = -1;
    // A context that cannot take the FS lock must not cut in on a sleeper.
    if (ns->registered && !ns->c->busy && !ns->c->dead) {
        ns->c->busy = 1;
        r = ns_rw(ns, lba, count, (uint8_t *)buf, write);
        ns->c->busy = 0;
    }
    unlock(t);
    return r;
}

static int nvme_read(void *ctx, uint64_t lba, uint32_t count, void *buf, size_t buf_sz) {
    return transfer((ns_t *)ctx, lba, count, buf, buf_sz, 0);
}

static int nvme_write(void *ctx, uint64_t lba, uint32_t count, const void *buf, size_t buf_sz) {
    return transfer((ns_t *)ctx, lba, count, (void *)(uintptr_t)buf, buf_sz, 1);
}

static const blockdev_ops_t g_ops = {
    .get_info = nvme_get_info,
    .read = nvme_read,
    .write = nvme_write,
};

// ---------------------------------------------------------------- namespaces

// Fill in geometry and format. -1 if inactive or unusable.
static int query_namespace(ctrl_t *c, uint32_t nsid, ns_t *ns) {
    if (identify(c, nsid, 0)) return -1;
    const uint8_t *id = page_virt(c, PG_ID);
    ns->c = c;
    ns->nsid = nsid;
    ns->sectors = *(const uint64_t *)id;                        // NSZE
    if (!ns->sectors) return -1;

    // FLBAS picks one of the LBA formats: metadata size, then log2(sector).
    uint32_t fmt = (id[26] & 0x0F) | (id[25] >= 16 ? (id[26] & 0x60) >> 1 : 0);
    const uint8_t *lbaf = id + 128 + fmt * 4;
    uint32_t ms = lbaf[0] | ((uint32_t)lbaf[1] << 8);
    if (lbaf[2] < 9 || lbaf[2] > 12 || ms > 4096) return -1;
    ns->sector_size = 1u << lbaf[2];
    ns->pi = id[29] & 7;
    // Wide-guard protection formats (extended LBA formats) are not handled.
    if (ns->pi && ms >= 16 && (c->ctratt & (1u << 15))) return -1;
    if (ns->pi && ms == 8) ms = 0;      // inserted and stripped by the controller
    ns->ms = ms;
    ns->extended = ms && (id[26] & 0x10);
    return 0;
}

static void drop_namespace(ns_t *ns) {
    if (!ns->registered) return;
    // Unmounting may flush through us, so the controller must not look busy.
    int busy = ns->c->busy;
    ns->c->busy = 0;
    if (g_api->block_unregister(ns->handle) == 0) {
        ns->registered = 0;
        log_ctrl(ns->c, "namespace removed");
    }
    ns->c->busy = busy;
}

static void publish(ctrl_t *c, const ns_t *found) {
    ns_t *slot = 0;
    for (int i = 0; i < MAX_NS; i++) {
        ns_t *ns = &c->ns[i];
        if (ns->registered && ns->nsid == found->nsid) return;
        if (!ns->registered && !slot) slot = ns;
    }
    if (!slot) return;
    *slot = *found;
    slot->registered = 1;               // mounting reads from it during register
    // Registering mounts the drive, which calls straight back into transfer().
    int busy = c->busy;
    c->busy = 0;
    int rc = g_api->block_register(&g_ops, slot, &slot->handle);
    c->busy = busy;
    if (rc != 0) {
        slot->registered = 0;
        log_ctrl(c, "block_register failed");
        return;
    }
    log_str("[NVMe] ");
    log_str(c->model);
    log_str(": ");
    log_num(slot->sectors);
    log_str(" sectors x ");
    log_num(slot->sector_size);
    log_str("\n");
}

// Bring the registered drives in line with the controller's namespaces.
static void scan_namespaces(ctrl_t *c) {
    uint32_t list[MAX_NS] = {0};
    if (c->version >= 0x00010100u && identify(c, 0, 2) == 0) {  // active NSID list
        my_memcpy(list, page_virt(c, PG_ID), sizeof(list));
    } else {
        if (identify(c, 0, 1)) return;
        uint32_t total = *(const uint32_t *)(page_virt(c, PG_ID) + 516);
        for (uint32_t i = 0; i < MAX_NS && i < total; i++) list[i] = i + 1;
    }

    ns_t found[MAX_NS];
    my_memset(found, 0, sizeof(found));
    int ok[MAX_NS] = {0};
    for (int i = 0; i < MAX_NS; i++)
        if (list[i]) ok[i] = query_namespace(c, list[i], &found[i]) == 0;

    // Removed, resized and reformatted ones first.
    for (int k = 0; k < MAX_NS; k++) {
        ns_t *ns = &c->ns[k];
        if (!ns->registered) continue;
        int same = 0;
        for (int i = 0; i < MAX_NS; i++)
            if (ok[i] && found[i].nsid == ns->nsid && found[i].sectors == ns->sectors &&
                found[i].sector_size == ns->sector_size && found[i].ms == ns->ms &&
                found[i].pi == ns->pi)
                same = 1;
        if (!same) drop_namespace(ns);
    }
    for (int i = 0; i < MAX_NS; i++)
        if (ok[i]) publish(c, &found[i]);
}

// ---------------------------------------------------------------- hotplug

static void service_controller(ctrl_t *c) {
    if (c->regs[R_CSTS] == 0xFFFFFFFFu) {       // surprise removal
        c->dead = 1;
        log_ctrl(c, "controller removed");
        for (int i = 0; i < MAX_NS; i++) drop_namespace(&c->ns[i]);
        return;
    }
    reap(c);
    if (c->changed) {
        c->changed = 0;
        // Reading the changed-namespace log re-enables the notice.
        if (c->notices)
            (void)admin(c, ADM_GET_LOG, 0xFFFFFFFFu, page_phys(c, PG_ID),
                        0x04 | (1023u << 16), 0);
        scan_namespaces(c);
    }
    arm_events(c);
}

// One thread per controller, woken by the event interrupt. The timeout only
// notices a removed controller, or covers one without an interrupt.
static void event_thread(void *arg) {
    ctrl_t *c = (ctrl_t *)arg;
    while (!c->dead) {
        uint32_t seq = g_api->irq_completion_snapshot(&c->event);
        int t = lock();
        if (!c->busy && !c->dead) {
            c->busy = 1;
            service_controller(c);
            c->busy = 0;
        }
        unlock(t);
        if (c->irq == IRQ_NONE || g_api->irq_completion_wait(&c->event, seq, 2000) < 0)
            g_api->kthread_sleep_ms(2000);
    }
}

// ---------------------------------------------------------------- shutdown

// Lets the drive commit its caches and metadata before power goes away.
static void nvme_shutdown(void) {
    for (int i = 0; i < MAX_CONTROLLERS; i++) {
        ctrl_t *c = &g_ctrls[i];
        if (!c->mem.virt || c->dead) continue;
        int t = lock();
        c->dead = 1;                            // no more commands
        c->regs[R_CC] = (c->regs[R_CC] & ~(3u << 14)) | CC_SHN_NORMAL;
        uint64_t start = g_api->get_system_ticks();
        uint64_t limit = g_api->ms_to_ticks(10000);
        for (uint32_t spins = 0; spins < 10000000u; spins++) {
            if ((c->regs[R_CSTS] & CSTS_SHST) == CSTS_SHST_DONE) break;
            if (g_api->get_system_ticks() - start > limit) break;
            g_api->outb(0x80, 0);
        }
        log_ctrl(c, (c->regs[R_CSTS] & CSTS_SHST) == CSTS_SHST_DONE
                        ? "shut down" : "shutdown timed out");
        unlock(t);
    }
}

// ---------------------------------------------------------------- probe

static int read_controller(ctrl_t *c) {
    if (identify(c, 0, 1)) return -1;
    const uint8_t *id = page_virt(c, PG_ID);

    my_memcpy(c->model, id + 24, 40);
    int n = 40;
    while (n > 0 && (c->model[n - 1] == ' ' || c->model[n - 1] == 0)) n--;
    c->model[n] = 0;
    for (int i = 0; i < n; i++)
        if (c->model[i] < 0x20 || c->model[i] > 0x7E || c->model[i] == '/') c->model[i] = '_';

    uint8_t mdts = id[77];                                      // in pages, log2
    c->max_xfer = (mdts && mdts < 5) ? PAGE << mdts : MAX_XFER;
    c->has_flush_cache = id[525] & 1;
    c->oaes = *(const uint32_t *)(id + 92);
    c->ctratt = *(const uint32_t *)(id + 96);

    // Ask for namespace attribute notices, where the controller has them.
    c->notices = (c->oaes & (1u << 8)) &&
                 admin(c, ADM_SET_FEATURE, 0, 0, 0x0B, 1u << 8) == 0;
    return 0;
}

static void ctrl_release(ctrl_t *c) {
    int stopped = ctrl_disable(c) == 0;
    if (c->irq == IRQ_MSIX) { g_api->pci_msix_disable(c->dev); c->irq = IRQ_NONE; }
    if (c->irq == IRQ_MSI)  { g_api->pci_msi_disable(c->dev);  c->irq = IRQ_NONE; }
    c->dead = 1;
    if (stopped) {                  // never free memory it may still write to
        g_api->dma_free(&c->mem);
        g_api->dma_free(&c->bounce);
        g_api->dma_free(&c->meta);
        c->admin.cq = c->io.cq = 0;
    }
}

static void init_controller(pci_device_t *d, int index) {
    ctrl_t *c = &g_ctrls[index];
    c->dev = d;
    c->index = index;

    uint64_t phys = g_api->pci_get_bar_phys(d, 0);
    if (!phys) { log_ctrl(c, "no BAR0"); return; }
    g_api->pci_enable_memory_space(d);
    c->regs = (volatile uint32_t *)g_api->ioremap(phys, BAR_MAP_SIZE);
    if (!c->regs || c->regs[R_CSTS] == 0xFFFFFFFFu) { log_ctrl(c, "cannot access BAR0"); return; }

    uint32_t cap_lo = c->regs[R_CAP_LO], cap_hi = c->regs[R_CAP_HI];
    uint32_t mqes = (cap_lo & 0xFFFF) + 1;
    c->depth = mqes < QDEPTH ? mqes : QDEPTH;
    c->ready_ms = (((cap_lo >> 24) & 0xFF) + 1) * 500;
    c->stride = 4u << (cap_hi & 0xF);
    if ((cap_hi >> 16) & 0xF) { log_ctrl(c, "4 KiB pages not supported"); return; }
    if (R_DOORBELL + 4 * c->stride > BAR_MAP_SIZE) { log_ctrl(c, "doorbell stride too large"); return; }

    // Stop whatever the firmware left running before allowing DMA again.
    if (ctrl_disable(c)) { log_ctrl(c, "will not disable"); return; }
    g_api->pci_enable_bus_mastering(d);

    if (g_api->dma_alloc(&c->mem, PG_COUNT * PAGE, PAGE)) return;
    if (g_api->dma_alloc(&c->bounce, BOUNCE_SIZE, PAGE)) { g_api->dma_free(&c->mem); return; }
    if (g_api->dma_alloc(&c->meta, META_SIZE, PAGE)) {
        g_api->dma_free(&c->mem);
        g_api->dma_free(&c->bounce);
        return;
    }

    c->version = c->regs[R_VS];
    enable_interrupts(c);
    if (ctrl_start(c) || read_controller(c)) {
        log_ctrl(c, "init failed");
        ctrl_release(c);
    }
}

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || api->abi_version != 1 ||
        api->sdk_version < SQRM_SDK_VERSION_MAKE(2, 3) ||
        !api->pci_get_device_count || !api->pci_get_device ||
        !api->pci_enable_memory_space || !api->pci_enable_bus_mastering ||
        !api->pcie_cfg_read16 || !api->pcie_cfg_write16 || !api->pci_get_bar_phys ||
        !api->ioremap || !api->virt_to_phys || !api->dma_alloc || !api->dma_free ||
        !api->irq_completion_init || !api->irq_completion_snapshot ||
        !api->irq_completion_signal || !api->irq_completion_wait ||
        !api->outb || !api->get_system_ticks || !api->ms_to_ticks || !api->block_register ||
        !api->block_unregister || !api->kthread_create || !api->kthread_sleep_ms)
        return -1;
    g_api = api;

    int n = api->pci_get_device_count();
    int count = 0;
    for (int i = 0; i < n && count < MAX_CONTROLLERS; i++) {
        pci_device_t *d = api->pci_get_device(i);
        if (d && d->class_code == 0x01 && d->subclass == 0x08 && d->prog_if == 0x02)
            init_controller(d, count++);
    }

    int keep = 0;
    for (int i = 0; i < count; i++) {
        ctrl_t *c = &g_ctrls[i];
        if (c->irq == IRQ_INTX) keep = 1;       // a shared handler cannot be removed
        if (c->dead || !c->mem.virt) continue;
        scan_namespaces(c);
        arm_events(c);
        // The thread and the shutdown hook both need the image to stay.
        if (api->kthread_create("nvme-events", event_thread, c) == 0) keep = 1;
        for (int k = 0; k < MAX_NS; k++)
            if (c->ns[k].registered) keep = 1;
    }
    if (keep) {
        if (api->sdk_version >= SQRM_SDK_VERSION_MAKE(2, 4) && api->register_shutdown_hook)
            (void)api->register_shutdown_hook(nvme_shutdown);
        return 0;
    }

    for (int i = 0; i < count; i++)
        if (!g_ctrls[i].dead && g_ctrls[i].mem.virt) ctrl_release(&g_ctrls[i]);
    return -1;
}
