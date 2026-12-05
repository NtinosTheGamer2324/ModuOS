#include "moduos/kernel/sqrm.h"
#include <stdint.h>
#include <stddef.h>

#include "usbmaster/ohci_hc_api.h"
#include "usbmaster/usb_types.h"
#include "usbmaster/usb_ep_lifecycle.h"

/*
 * OHCI (USB 1.1, memory-mapped) host controller driver.
 * Publishes "ohci_hc" (ohci_hc_api_t), separate from UHCI's "uuhci_hc";
 * usbmaster enumerates both, so both may be active at once.
 *
 * Periodic schedule: endpoints sit in one list sorted by period
 * (descending, powers of two up to 32 frames). HCCA interrupt-table entry
 * i points at the first endpoint whose period divides i; the rest of the
 * list (all smaller powers of two) is followed through each ED's NextED.
 * The table is visited once every 32 frames, so a period-P endpoint is
 * polled every P frames.
 *
 * Endpoints have generation-protected handles and can be stopped
 * ("ohci_hc_ep" service): SKIP, unlink, two observed frame boundaries,
 * then free.
 *
 * Known limitations: all endpoints poll in phase 0 of their period, the
 * bandwidth check is a conservative estimate, and report callbacks still
 * execute in IRQ context (see usb_ep_lifecycle.h) because the SDK has no
 * deferred-work facility.
 */

static const sqrm_kernel_api_t *g_api;
static pci_device_t *g_dev;
static volatile uint32_t *g_regs;
static int g_ports;

SQRM_DEFINE_MODULE_V2(SQRM_TYPE_USB, "ohci", 1, 0, 0, NULL);

static void kprint(const char *s) { g_api->com_write_string(0x3F8, s); }

/* Operational registers (dword index) */
#define HcRevision          (0x00 / 4)
#define HcControl           (0x04 / 4)
#define HcCommandStatus     (0x08 / 4)
#define HcInterruptStatus   (0x0C / 4)
#define HcInterruptEnable   (0x10 / 4)
#define HcInterruptDisable  (0x14 / 4)
#define HcHCCA              (0x18 / 4)
#define HcControlHeadED     (0x20 / 4)
#define HcControlCurrentED  (0x24 / 4)
#define HcBulkHeadED        (0x28 / 4)
#define HcBulkCurrentED     (0x2C / 4)
#define HcDoneHead          (0x30 / 4)
#define HcFmInterval        (0x34 / 4)
#define HcPeriodicStart     (0x40 / 4)
#define HcRhDescriptorA     (0x48 / 4)
#define HcRhStatus          (0x50 / 4)
#define HcRhPortStatus(n)   ((0x54 / 4) + (n))

/* HcControl */
#define CTL_PLE   (1u << 2)
#define CTL_CLE   (1u << 4)
#define CTL_BLE   (1u << 5)
#define CTL_IR    (1u << 8)
#define CTL_HCFS_MASK    (3u << 6)
#define CTL_HCFS_RESET   (0u << 6)
#define CTL_HCFS_OPER    (2u << 6)
#define CTL_HCFS_SUSPEND (3u << 6)
/* HcCommandStatus */
#define CMD_HCR   (1u << 0)
#define CMD_CLF   (1u << 1)
#define CMD_OCR   (1u << 3)
/* Interrupts */
#define INT_WDH   (1u << 1)
#define INT_SF    (1u << 2)
#define INT_UE    (1u << 4)
#define INT_RHSC  (1u << 6)
#define INT_OC    (1u << 30)
#define INT_MIE   (1u << 31)
/* Port status */
#define PS_CCS    (1u << 0)
#define PS_PES    (1u << 1)
#define PS_PRS    (1u << 4)
#define PS_PPS    (1u << 8)
#define PS_LSDA   (1u << 9)
#define PS_CSC    (1u << 16)
#define PS_PRSC   (1u << 20)
#define PS_CHANGE_MASK 0x001F0000u

#define OHCI_MAX_CONTROL_BYTES 1024
#define OHCI_MAX_INT_EPS 8
#define OHCI_BW_LIMIT 1000u /* FS byte-times/frame for interrupt traffic */
#define OHCI_EP_MAX_ERRORS 32
#define OHCI_DONE_WALK_MAX 64
#define TD_CC_NOTACCESSED 0xFu

typedef struct __attribute__((packed)) {
    volatile uint32_t flags, tailp, headp, next;
} ohci_ed_t;

typedef struct __attribute__((packed)) {
    volatile uint32_t flags, cbp, next, be;
} ohci_td_t;

/* 32 interrupt heads + frame number/pad + done head + 120 reserved = 256. */
typedef struct {
    volatile uint32_t int_table[32];
    volatile uint16_t frame_number, pad1;
    volatile uint32_t done_head;
    uint8_t reserved[120];
} ohci_hcca_t;

_Static_assert(sizeof(ohci_hcca_t) == 256, "OHCI HCCA must be 256 bytes");
_Static_assert(offsetof(ohci_hcca_t, done_head) == 0x84,
               "OHCI HCCA done head must be at offset 0x84");

typedef struct {
    volatile int state;          /* USB_EP_* */
    uint16_t gen;
    volatile int fail_pending;   /* failure notice not yet delivered */
    uint8_t port;                /* root-hub port of the device */
    volatile uint8_t port_bound; /* port is known (see bind_port) */
    uint8_t period;              /* frames, power of two <= 32 */
    uint16_t cost;               /* estimated FS byte-times per poll */
    uint8_t max_packet;
    unsigned errors;
    dma_buffer_t ed, td_a, td_b, buf;
    dma_buffer_t *cur, *spare;
    ohci_interrupt_callback_t callback;
    void *context;
} ohci_int_ep_t;

/*
 * Control TDs the done-queue walker may follow. The walker never
 * dereferences a descriptor it cannot find here.
 */
typedef struct {
    uint32_t phys;
    ohci_td_t *volatile td;
} ohci_known_td_t;

static dma_buffer_t g_hcca_buf, g_ctl_ed_buf, g_ctl_tail_buf;
static ohci_int_ep_t g_int_eps[OHCI_MAX_INT_EPS];
static int g_order[OHCI_MAX_INT_EPS]; /* slots, period descending */
static int g_order_n;
static uint32_t g_bw_used;
static usb_rq_t g_rq;                 /* completed reports */
static volatile int g_sched_busy;     /* serializes start/stop */
static volatile int g_in_drain;       /* callbacks are running */
static volatile int g_irq_active;     /* IRQ handler is inside its body */
static int g_irq_ok;
static ohci_known_td_t g_ctl_known[3];
static volatile int g_ready;      /* IRQ handler/API may touch hardware */
static volatile int g_unhealthy;  /* fail-stop: no new transfers */
static volatile int g_ctl_busy;   /* serializes the single control ED */

static uint32_t rd(int r) { return g_regs[r]; }
static void wr(int r, uint32_t v) { g_regs[r] = v; }

static void *memcpy(void *d, const void *s, size_t n) {
    unsigned char *dd = d; const unsigned char *ss = s;
    while (n--) *dd++ = *ss++;
    return d;
}
static void memzero(void *d, size_t n) {
    volatile unsigned char *p = d;
    while (n--) *p++ = 0;
}

/* ---- Timing ---- */

/*
 * Waits are bounded twice: by elapsed time and by a spin count. The spin
 * count only exists to terminate if the system timer stops advancing.
 */
#define OHCI_SPINS_PER_MS 1000000ULL

typedef struct {
    uint64_t start, limit_ms, spins, max_spins;
} ohci_deadline_t;

static uint64_t now_ms(void) {
    return g_api->ticks_to_ms(g_api->get_system_ticks());
}

static void deadline_start(ohci_deadline_t *d, uint64_t ms) {
    d->start = now_ms();
    d->limit_ms = ms;
    d->spins = 0;
    d->max_spins = (ms + 1) * OHCI_SPINS_PER_MS;
}

/* 0 = still running, 1 = time elapsed, 2 = spin bound hit (timer stalled) */
static int deadline_check(ohci_deadline_t *d) {
    if (now_ms() - d->start >= d->limit_ms) return 1;
    if (++d->spins >= d->max_spins) return 2;
    return 0;
}

static int wait_ms(uint64_t ms) {
    ohci_deadline_t d;
    int r;
    deadline_start(&d, ms);
    while ((r = deadline_check(&d)) == 0) { }
    return r == 1 ? esuccess : -etimeout;
}

static int wait_reg(int reg, uint32_t mask, uint32_t value, uint64_t ms) {
    ohci_deadline_t d;
    deadline_start(&d, ms);
    for (;;) {
        if ((rd(reg) & mask) == value) return esuccess;
        if (deadline_check(&d)) return -etimeout;
    }
}

/* ---- DMA ---- */

static int ohci_dma_alloc(dma_buffer_t *b, size_t size, size_t align) {
    b->virt = NULL;
    b->phys = 0;
    b->size = 0;
    int rc = g_api->dma_alloc(b, size, align);
    if (rc != esuccess) {
        b->virt = NULL;
        b->phys = 0;
        b->size = 0;
        return rc;
    }
    /* OHCI pointers are 32-bit */
    if (!b->virt || !size || b->phys > UINT32_MAX ||
        b->phys > UINT32_MAX - (size - 1)) {
        if (b->virt) g_api->dma_free(b);
        b->virt = NULL;
        b->phys = 0;
        b->size = 0;
        return -eallocfail;
    }
    memzero(b->virt, size);
    return esuccess;
}

static void ohci_dma_free(dma_buffer_t *b) {
    if (b->virt) g_api->dma_free(b);
    b->virt = NULL;
    b->phys = 0;
    b->size = 0;
}

/* ---- ED / TD builders ---- */

#define ED_FA(x)   ((uint32_t)(x) & 0x7Fu)
#define ED_EN(x)   (((uint32_t)(x) & 0xFu) << 7)
#define ED_LOW     (1u << 13)
#define ED_SKIP    (1u << 14)
#define ED_MPS(x)  (((uint32_t)(x) & 0x7FFu) << 16)

#define TD_R       (1u << 18)
#define TD_DP_SETUP (0u << 19)
#define TD_DP_OUT   (1u << 19)
#define TD_DP_IN    (2u << 19)
#define TD_DI_NONE  (7u << 21)
#define TD_T_DATA0  (2u << 24)
#define TD_T_DATA1  (3u << 24)
#define TD_CC_INIT  (0xFu << 28)
#define TD_CC(f)    (((f) >> 28) & 0xFu)

static void td_fill(ohci_td_t *td, uint32_t flags, uint32_t buf_phys,
                    uint32_t len, uint32_t next_phys) {
    td->flags = flags | TD_CC_INIT;
    td->cbp = len ? buf_phys : 0;
    td->be = len ? buf_phys + len - 1 : 0;
    td->next = next_phys;
}

/* OHCI completion codes -> driver error codes. */
static int ohci_cc_error(uint32_t cc) {
    switch (cc) {
    case 0:  return esuccess;
    case 1: case 2: case 3: case 6: case 7:
             return -exfererr;
    case 4:  return -estall;
    case 5:  return -etimeout;     /* device not responding */
    case 8:  return -ebabble;      /* data overrun */
    case 9:  return -eshortpacket; /* data underrun (R=0) */
    case 12: case 13:
             return -edatabuf;
    default: return -egeneral;
    }
}

/* ---- Hardware stop (fail-stop / init rollback) ---- */

/*
 * Drops the controller out of USBOPERATIONAL so it no longer walks any
 * list or touches the HCCA. Returns esuccess once the state change is
 * observed and at least one frame has passed.
 */
static int ohci_hw_stop(void) {
    wr(HcInterruptDisable, 0xFFFFFFFFu);
    uint32_t ctl = rd(HcControl);
    ctl &= ~(CTL_PLE | CTL_CLE | CTL_BLE | CTL_HCFS_MASK);
    wr(HcControl, ctl | CTL_HCFS_RESET);
    (void)rd(HcControl);
    if ((rd(HcControl) & CTL_HCFS_MASK) != CTL_HCFS_RESET) {
        return -etimeout;
    }
    return wait_ms(2);
}

/* ---- Interrupt dispatch ---- */

static void ohci_complete_ep(ohci_int_ep_t *ep, unsigned slot) {
    ohci_ed_t *ed = (ohci_ed_t *)ep->ed.virt;
    ohci_td_t *td = (ohci_td_t *)ep->cur->virt;
    ohci_td_t *sp = (ohci_td_t *)ep->spare->virt;
    uint32_t cc = TD_CC(td->flags);
    if (cc == TD_CC_NOTACCESSED) return;

    size_t len = 0;
    int ok = (cc == 0);
    if (ok) {
        uint32_t cbp = td->cbp;
        len = cbp == 0 ? ep->max_packet :
              (size_t)(cbp - (uint32_t)ep->buf.phys);
        if (len > ep->max_packet) { ok = 0; len = 0; }
    }

    if (ok) {
        ep->errors = 0;
        /* Copy out before the TD is re-armed: the device may overwrite
         * the buffer as soon as the next poll is queued. */
        if (len) {
            (void)usb_rq_push(&g_rq, usb_handle_make(ep->gen, slot),
                              (const uint8_t *)ep->buf.virt, (uint32_t)len);
        }
    } else if (++ep->errors >= OHCI_EP_MAX_ERRORS) {
        /* Persistent failure (typically a removed device): stop polling
         * instead of re-arming into an interrupt storm. DMA is kept until
         * the endpoint is stopped. */
        ed->flags |= ED_SKIP;
        __sync_synchronize();
        ep->fail_pending = 1;
        __sync_synchronize();
        ep->state = USB_EP_FAILED;
        kprint("[OHCI]:  Interrupt endpoint disabled after repeated errors.\n");
        return;
    }

    /* Rebuild the spare TD as the new real TD; the old TD becomes the tail. */
    td_fill(sp, TD_DP_IN | TD_R, (uint32_t)ep->buf.phys,
            ep->max_packet, (uint32_t)ep->cur->phys);
    uint32_t head = ed->headp;
    __sync_synchronize();
    if (head & 1u) {
        /* ED halted by an error: restart at spare, keep toggle carry */
        ed->headp = ((uint32_t)ep->spare->phys & ~0xFu) | (head & 2u);
    }
    ed->tailp = (uint32_t)ep->cur->phys;
    __sync_synchronize();

    dma_buffer_t *t = ep->cur; ep->cur = ep->spare; ep->spare = t;
}

/*
 * Walks the done queue the HC built (LIFO, linked through each retired
 * TD's NextTD). Completed interrupt TDs are processed as they are found.
 * The walk stops at any descriptor it cannot identify (for instance a
 * control TD already released, or the TD of a stopped endpoint, which is
 * never dereferenced); ohci_dispatch() sweeps the remainder by completion
 * code, so no completion is lost.
 */
static void ohci_process_done(uint32_t head) {
    for (int guard = 0; head && guard < OHCI_DONE_WALK_MAX; guard++) {
        ohci_td_t *td = NULL;
        ohci_int_ep_t *hit = NULL;
        unsigned hit_slot = 0;
        for (int i = 0; i < OHCI_MAX_INT_EPS && !td; i++) {
            ohci_int_ep_t *ep = &g_int_eps[i];
            if (ep->state == USB_EP_ACTIVE &&
                (uint32_t)ep->cur->phys == head) {
                td = (ohci_td_t *)ep->cur->virt;
                hit = ep;
                hit_slot = (unsigned)i;
            }
        }
        for (int i = 0; i < 3 && !td; i++) {
            ohci_td_t *known = g_ctl_known[i].td;
            if (known && g_ctl_known[i].phys == head) td = known;
        }
        if (!td) break;
        uint32_t next = td->next & ~0xFu;
        if (hit) ohci_complete_ep(hit, hit_slot);
        head = next;
    }
}

static void ohci_dispatch(void) {
    for (int i = 0; i < OHCI_MAX_INT_EPS; i++) {
        ohci_int_ep_t *ep = &g_int_eps[i];
        if (ep->state == USB_EP_ACTIVE) ohci_complete_ep(ep, (unsigned)i);
    }
}

/*
 * Delivers queued reports with no controller state held. Entries are
 * revalidated against the endpoint generation, so a report for a stopped
 * (and possibly reused) slot is discarded.
 */
static void ohci_drain_reports(void) {
    if (__sync_lock_test_and_set(&g_in_drain, 1)) return;
    usb_rq_entry_t entry;
    while (usb_rq_pop(&g_rq, &entry)) {
        int slot = usb_handle_slot(entry.handle, OHCI_MAX_INT_EPS);
        if (slot < 0) continue;
        ohci_int_ep_t *ep = &g_int_eps[slot];
        if (ep->gen != usb_handle_generation(entry.handle) ||
            (ep->state != USB_EP_ACTIVE && ep->state != USB_EP_FAILED) ||
            !ep->callback) {
            continue;
        }
        ep->callback(ep->context, entry.data, (size_t)entry.length);
    }
    for (int slot = 0; slot < OHCI_MAX_INT_EPS; slot++) {
        ohci_int_ep_t *ep = &g_int_eps[slot];
        if (ep->state == USB_EP_FAILED && ep->fail_pending) {
            ep->fail_pending = 0;
            if (ep->callback) ep->callback(ep->context, NULL, 0);
        }
    }
    __sync_lock_release(&g_in_drain);
}

/*
 * A device behind `port` changed state. Interrupt endpoints bound to that
 * port are terminated: SKIP keeps the controller off the ED, and the
 * client is told through the normal failure notice (delivered by the
 * drain). Any connect change counts, not only a drop to "disconnected":
 * unplug and replug between two looks at the port is still a different
 * device.
 */
static void ohci_port_changed(int port) {
    for (int i = 0; i < OHCI_MAX_INT_EPS; i++) {
        ohci_int_ep_t *ep = &g_int_eps[i];
        if (ep->state != USB_EP_ACTIVE || !ep->port_bound ||
            ep->port != (uint8_t)port) {
            continue;
        }
        ((ohci_ed_t *)ep->ed.virt)->flags |= ED_SKIP;
        __sync_synchronize();
        ep->fail_pending = 1;
        __sync_synchronize();
        ep->state = USB_EP_FAILED;
        kprint("[OHCI]:  Device on root-hub port removed; endpoint terminated.\n");
    }
}

/* Clears only the connect-change bit (write-1-to-clear), so nothing the
 * port-enable/reset code is waiting on is disturbed. */
static void ohci_handle_port_changes(void) {
    for (int p = 0; p < g_ports; p++) {
        uint32_t ps = rd(HcRhPortStatus(p));
        if (ps == 0xFFFFFFFFu || !(ps & PS_CSC)) continue;
        wr(HcRhPortStatus(p), PS_CSC);
        ohci_port_changed(p);
    }
}

static int ohci_interrupt_in_bind_port(uint32_t handle, uint8_t port) {
    int slot = usb_handle_slot(handle, OHCI_MAX_INT_EPS);
    if (slot < 0) return -enotfound;
    ohci_int_ep_t *ep = &g_int_eps[slot];
    if (ep->gen != usb_handle_generation(handle) ||
        ep->state != USB_EP_ACTIVE || port >= g_ports) {
        return -enotfound;
    }
    ep->port = port;
    __sync_synchronize();
    ep->port_bound = 1;
    __sync_synchronize();
    /* The device may have vanished between enumeration and now. */
    uint32_t ps = rd(HcRhPortStatus(port));
    if (ps != 0xFFFFFFFFu && !(ps & PS_CCS)) return -edisconnect;
    return esuccess;
}

static int ohci_irq(void) {
    if (!g_ready) return -1;
    __sync_fetch_and_add(&g_irq_active, 1);
    uint32_t st = rd(HcInterruptStatus);
    if (st == 0xFFFFFFFFu) {
        __sync_fetch_and_sub(&g_irq_active, 1);
        return -1;
    }
    st &= (INT_WDH | INT_UE | INT_RHSC);
    if (!st) {
        __sync_fetch_and_sub(&g_irq_active, 1);
        return -1;
    }

    uint32_t done = 0;
    if (st & INT_WDH) {
        ohci_hcca_t *hcca = (ohci_hcca_t *)g_hcca_buf.virt;
        done = hcca->done_head;
        hcca->done_head = 0;
    }
    /* The HC may not publish a new done head until WDH is cleared. */
    wr(HcInterruptStatus, st);

    if (st & INT_UE) {
        g_unhealthy = 1;
        kprint("[OHCI]:  Unrecoverable error; controller marked unhealthy.\n");
    }
    if (st & INT_WDH) {
        /* Bit 0 of the done head only reports other pending interrupts. */
        ohci_process_done(done & ~0xFu);
        ohci_dispatch();
    }
    if (st & INT_RHSC) {
        ohci_handle_port_changes();
    }
    if (st & (INT_WDH | INT_RHSC)) {
        ohci_drain_reports();
    }
    __sync_fetch_and_sub(&g_irq_active, 1);
    return 0;
}

/* ---- Root hub ---- */

static int ohci_get_port_count(void) { return g_ports; }

static int ohci_get_port_connected(int port) {
    if (port < 0 || port >= g_ports) return pdisconnected;
    uint32_t ps = rd(HcRhPortStatus(port));
    return (ps != 0xFFFFFFFFu && (ps & PS_CCS)) ? pconnected : pdisconnected;
}

static int ohci_get_port_low_speed(int port) {
    if (port < 0 || port >= g_ports) return 0;
    return (rd(HcRhPortStatus(port)) & PS_LSDA) != 0;
}

static int ohci_enable_port(int port) {
    if (port < 0 || port >= g_ports) return -enotfound;
    uint32_t ps = rd(HcRhPortStatus(port));
    if (ps == 0xFFFFFFFFu || !(ps & PS_CCS)) return -enotfound;

    /* Clear change bits, then reset the port (reset also enables it). */
    wr(HcRhPortStatus(port), PS_CHANGE_MASK);
    wr(HcRhPortStatus(port), PS_PRS);

    ohci_deadline_t dl;
    deadline_start(&dl, 100);
    for (;;) {
        ps = rd(HcRhPortStatus(port));
        if (ps & PS_PRSC) break;
        if (deadline_check(&dl)) {
            kprint("[OHCI]: Port reset timeout.\n");
            return -etimeout;
        }
    }
    wr(HcRhPortStatus(port), PS_PRSC);
    if (wait_ms(10) != esuccess) return -etimeout; /* reset recovery */

    ps = rd(HcRhPortStatus(port));
    if (!(ps & PS_CCS)) return -enotfound;
    if (!(ps & PS_PES)) {
        wr(HcRhPortStatus(port), PS_PES);
        if (wait_ms(2) != esuccess) return -etimeout;
        if (!(rd(HcRhPortStatus(port)) & PS_PES)) {
            kprint("[OHCI]: Port did not enable.\n");
            return -etimeout;
        }
    }
    return esuccess;
}

/* ---- Control transfers ---- */

/*
 * Takes the control ED out of the list and proves the HC is done with it:
 * once SKIP is set, the HC will not start a new transaction on the ED
 * after the next frame boundary (SOF). Only then are head/tail rewritten.
 */
static int ohci_control_quiesce(ohci_ed_t *ed) {
    ed->flags |= ED_SKIP;
    __sync_synchronize();
    wr(HcInterruptStatus, INT_SF);
    (void)rd(HcInterruptStatus);
    if (wait_reg(HcInterruptStatus, INT_SF, INT_SF, 5) != esuccess) {
        return -etimeout;
    }
    wr(HcInterruptStatus, INT_SF);
    ed->headp = ed->tailp;
    __sync_synchronize();
    return esuccess;
}

static int ohci_control_locked(uint8_t addr, int low_speed,
                               uint8_t max_packet, usb_setup_packet_t packet,
                               void *buffer, size_t buffer_len) {
    int result = esuccess;
    int direction_in = (packet.RequestType & USB_DIR_IN) != 0;
    dma_buffer_t buf = {0}, setup_td = {0}, data_td = {0}, status_td = {0};
    ohci_ed_t *ed = (ohci_ed_t *)g_ctl_ed_buf.virt;
    int linked = 0;
    int timed_out = 0;
    int release = 1; /* free DMA on exit; cleared if the HC may still use it */

    if (ohci_dma_alloc(&buf, 8 + (buffer_len ? buffer_len : 1), 16) ||
        ohci_dma_alloc(&setup_td, sizeof(ohci_td_t), 16) ||
        ohci_dma_alloc(&status_td, sizeof(ohci_td_t), 16) ||
        (buffer_len && ohci_dma_alloc(&data_td, sizeof(ohci_td_t), 16))) {
        result = -eallocfail;
        goto out;
    }

    memcpy(buf.virt, &packet, 8);
    if (buffer_len && !direction_in) {
        memcpy((uint8_t *)buf.virt + 8, buffer, buffer_len);
    }
    uint32_t bp = (uint32_t)buf.phys;
    uint32_t tail = (uint32_t)g_ctl_tail_buf.phys;

    ohci_td_t *s = (ohci_td_t *)setup_td.virt;
    ohci_td_t *d = (ohci_td_t *)data_td.virt;
    ohci_td_t *st = (ohci_td_t *)status_td.virt;

    /*
     * One data TD covers the whole stage: the HC splits it into
     * max-packet transactions and alternates the toggle through the ED
     * carry bit. The first packet uses the explicit DATA1 below.
     * dma_alloc is page-granular and contiguous, and the buffer is under
     * one page, so the TD never needs a second physical page window.
     */
    td_fill(st, (direction_in && buffer_len ? TD_DP_OUT : TD_DP_IN) |
                TD_DI_NONE | TD_T_DATA1, 0, 0, tail);
    if (buffer_len) {
        td_fill(d, (direction_in ? TD_DP_IN | TD_R : TD_DP_OUT) |
                   TD_DI_NONE | TD_T_DATA1, bp + 8, (uint32_t)buffer_len,
                (uint32_t)status_td.phys);
        td_fill(s, TD_DP_SETUP | TD_DI_NONE | TD_T_DATA0, bp, 8,
                (uint32_t)data_td.phys);
    } else {
        td_fill(s, TD_DP_SETUP | TD_DI_NONE | TD_T_DATA0, bp, 8,
                (uint32_t)status_td.phys);
    }

    g_ctl_known[0].phys = (uint32_t)setup_td.phys;
    g_ctl_known[0].td = s;
    g_ctl_known[1].phys = buffer_len ? (uint32_t)data_td.phys : 0;
    g_ctl_known[1].td = buffer_len ? d : NULL;
    g_ctl_known[2].phys = (uint32_t)status_td.phys;
    g_ctl_known[2].td = st;

    /* Program the (currently skipped) control ED */
    ed->flags = ED_FA(addr) | ED_EN(0) | (low_speed ? ED_LOW : 0) |
                ED_SKIP | ED_MPS(max_packet);
    ed->tailp = tail;
    ed->headp = (uint32_t)setup_td.phys;
    __sync_synchronize();
    ed->flags &= ~ED_SKIP;
    linked = 1;
    __sync_synchronize();
    wr(HcCommandStatus, CMD_CLF);

    ohci_deadline_t dl;
    deadline_start(&dl, 500);
    for (;;) {
        if (TD_CC(st->flags) != TD_CC_NOTACCESSED) break;
        if (ed->headp & 1u) break; /* halted by an earlier stage's error */
        if (deadline_check(&dl)) {
            kprint("[OHCI]: Control transfer TIMEOUT.\n");
            timed_out = 1;
            break;
        }
    }

    /* TD state is only stable once the HC has left the ED. */
    if (ohci_control_quiesce(ed) != esuccess) {
        kprint("[OHCI]:  Control ED did not quiesce; stopping controller.\n");
        g_unhealthy = 1;
        g_ready = 0;
        if (ohci_hw_stop() != esuccess) {
            kprint("[OHCI]:  Controller did not stop; retaining DMA.\n");
            release = 0;
        }
        result = timed_out ? -etimeout : -ehalted;
        goto out;
    }
    linked = 0;

    /* Inspect every stage independently, in transfer order. */
    uint32_t cs = TD_CC(s->flags);
    uint32_t cd = buffer_len ? TD_CC(d->flags) : 0;
    uint32_t cst = TD_CC(st->flags);
    size_t actual = 0;

    if (cs == TD_CC_NOTACCESSED) {
        result = -etimeout;
    } else if (cs != 0) {
        result = ohci_cc_error(cs);
    } else if (buffer_len && cd == TD_CC_NOTACCESSED) {
        result = -etimeout;
    } else if (buffer_len && cd != 0 && cd != 9) {
        result = ohci_cc_error(cd);
    } else if (cst == TD_CC_NOTACCESSED) {
        result = -etimeout;
    } else if (cst != 0) {
        result = ohci_cc_error(cst);
    }

    if (result == esuccess && buffer_len && direction_in) {
        /* cbp == 0: whole buffer used; otherwise it points at the next
         * byte the HC would have written, so cbp - start is the count. */
        uint32_t start = bp + 8;
        uint32_t cbp = d->cbp;
        if (cbp == 0) {
            actual = buffer_len;
        } else if (cbp < start || cbp - start > buffer_len) {
            result = -edatabuf;
        } else {
            actual = cbp - start;
        }
    }
    if (result == esuccess && buffer_len && direction_in) {
        memcpy(buffer, (uint8_t *)buf.virt + 8, actual);
        if (actual < buffer_len) {
            memzero((uint8_t *)buffer + actual, buffer_len - actual);
        }
    }

out:
    (void)linked;
    if (release) {
        for (int i = 0; i < 3; i++) g_ctl_known[i].td = NULL;
        ohci_dma_free(&buf);
        ohci_dma_free(&setup_td);
        ohci_dma_free(&data_td);
        ohci_dma_free(&status_td);
    }
    return result;
}

static int ohci_send_control(uint8_t addr, int low_speed, uint8_t max_packet,
                             usb_setup_packet_t packet, void *buffer,
                             size_t buffer_len) {
    if (!max_packet || max_packet > 64 || addr > 127 ||
        buffer_len > OHCI_MAX_CONTROL_BYTES || packet.Length != buffer_len ||
        (buffer_len && !buffer)) {
        return -egeneral;
    }
    if (!g_ready || g_unhealthy) return -ehalted;
    if (__sync_lock_test_and_set(&g_ctl_busy, 1)) return -ebusy;
    int result = ohci_control_locked(addr, low_speed, max_packet, packet,
                                     buffer, buffer_len);
    __sync_lock_release(&g_ctl_busy);
    return result;
}

/* ---- Interrupt IN endpoints ---- */

static uint16_t ohci_ep_cost(uint8_t max_packet, int low_speed) {
    uint32_t cost = 13u + max_packet;
    if (low_speed) cost *= 8u;
    return (uint16_t)cost;
}

static int ohci_ep_precedes(int a, int b) {
    if (g_int_eps[a].period != g_int_eps[b].period) {
        return g_int_eps[a].period > g_int_eps[b].period;
    }
    return a < b;
}

/*
 * Table entry i points at the first endpoint whose period divides i; every
 * later list entry has a smaller power-of-two period and also divides i.
 * Each store is one aligned 32-bit write, so the HC sees an old or new
 * (equally valid) chain.
 */
static void ohci_refresh_int_table(void) {
    ohci_hcca_t *hcca = (ohci_hcca_t *)g_hcca_buf.virt;
    for (int i = 0; i < 32; i++) {
        uint32_t link = 0;
        for (int k = 0; k < g_order_n; k++) {
            const ohci_int_ep_t *ep = &g_int_eps[g_order[k]];
            if ((i % ep->period) == 0) {
                link = (uint32_t)ep->ed.phys;
                break;
            }
        }
        hcca->int_table[i] = link;
    }
    __sync_synchronize();
}

static void ohci_list_insert(int slot) {
    int pos = 0;
    while (pos < g_order_n && ohci_ep_precedes(g_order[pos], slot)) pos++;
    ohci_ed_t *ed = (ohci_ed_t *)g_int_eps[slot].ed.virt;
    ed->next = pos < g_order_n ? (uint32_t)g_int_eps[g_order[pos]].ed.phys : 0;
    __sync_synchronize();
    for (int i = g_order_n; i > pos; i--) g_order[i] = g_order[i - 1];
    g_order[pos] = slot;
    g_order_n++;
    if (pos > 0) {
        ((ohci_ed_t *)g_int_eps[g_order[pos - 1]].ed.virt)->next =
            (uint32_t)g_int_eps[slot].ed.phys;
    }
    __sync_synchronize();
    ohci_refresh_int_table();
}

/* The removed ED keeps its own NextED so an HC already inside it can
 * finish the walk. */
static void ohci_list_remove(int slot) {
    int pos = -1;
    for (int i = 0; i < g_order_n; i++) {
        if (g_order[i] == slot) { pos = i; break; }
    }
    if (pos < 0) return;
    ohci_ed_t *ed = (ohci_ed_t *)g_int_eps[slot].ed.virt;
    if (pos > 0) {
        ((ohci_ed_t *)g_int_eps[g_order[pos - 1]].ed.virt)->next = ed->next;
    }
    for (int i = pos; i < g_order_n - 1; i++) g_order[i] = g_order[i + 1];
    g_order_n--;
    __sync_synchronize();
    ohci_refresh_int_table();
}

/* Observes `count` start-of-frame events. */
static int ohci_wait_sof(unsigned count) {
    for (unsigned n = 0; n < count; n++) {
        wr(HcInterruptStatus, INT_SF);
        (void)rd(HcInterruptStatus);
        if (wait_reg(HcInterruptStatus, INT_SF, INT_SF, 5) != esuccess) {
            return -etimeout;
        }
    }
    wr(HcInterruptStatus, INT_SF);
    return esuccess;
}

static int ohci_wait_irq_idle(void) {
    ohci_deadline_t d;
    deadline_start(&d, 10);
    while (g_irq_active || g_in_drain) {
        if (deadline_check(&d)) return -etimeout;
    }
    return esuccess;
}

static int ohci_interrupt_in_start(uint8_t addr, int low_speed,
                                   uint8_t endpoint, uint8_t max_packet,
                                   uint8_t interval,
                                   ohci_interrupt_callback_t cb, void *ctx,
                                   uint32_t *handle) {
    if (!g_regs || !g_ready || g_unhealthy) return -ehalted;
    if (!g_irq_ok || !cb || !handle || addr > 127 || !endpoint ||
        endpoint > 15 || !max_packet || max_packet > 64 ||
        max_packet > USB_RQ_REPORT_MAX || !interval ||
        (low_speed && max_packet > 8)) {
        return -egeneral;
    }
    if (__sync_lock_test_and_set(&g_sched_busy, 1)) return -ebusy;

    int rc = esuccess;
    uint8_t period = (uint8_t)usb_period_floor_pow2(interval, 32);
    uint16_t cost = ohci_ep_cost(max_packet, low_speed);
    int slot = -1;
    for (int i = 0; i < OHCI_MAX_INT_EPS; i++) {
        if (g_int_eps[i].state == USB_EP_FREE) { slot = i; break; }
    }
    if (slot < 0) { rc = -eallocfail; goto out; }
    if (g_bw_used + cost > OHCI_BW_LIMIT) {
        kprint("[OHCI]:  Periodic bandwidth limit reached.\n");
        rc = -eallocfail;
        goto out;
    }

    ohci_int_ep_t *ep = &g_int_eps[slot];
    if (ohci_dma_alloc(&ep->ed, sizeof(ohci_ed_t), 16) ||
        ohci_dma_alloc(&ep->td_a, sizeof(ohci_td_t), 16) ||
        ohci_dma_alloc(&ep->td_b, sizeof(ohci_td_t), 16) ||
        ohci_dma_alloc(&ep->buf, max_packet, 16)) {
        ohci_dma_free(&ep->ed); ohci_dma_free(&ep->td_a);
        ohci_dma_free(&ep->td_b); ohci_dma_free(&ep->buf);
        rc = -eallocfail;
        goto out;
    }
    ep->max_packet = max_packet;
    ep->period = period;
    ep->cost = cost;
    ep->errors = 0;
    ep->fail_pending = 0;
    ep->port = 0;
    ep->port_bound = 0;
    ep->callback = cb;
    ep->context = ctx;
    ep->cur = &ep->td_a;
    ep->spare = &ep->td_b;
    if (!ep->gen) ep->gen = 1;

    td_fill((ohci_td_t *)ep->td_a.virt, TD_DP_IN | TD_R,
            (uint32_t)ep->buf.phys, max_packet, (uint32_t)ep->td_b.phys);
    ((ohci_td_t *)ep->td_b.virt)->next = 0;

    ohci_ed_t *ed = (ohci_ed_t *)ep->ed.virt;
    ed->flags = ED_FA(addr) | ED_EN(endpoint) | (low_speed ? ED_LOW : 0) |
                ED_MPS(max_packet);
    ed->tailp = (uint32_t)ep->td_b.phys;
    ed->headp = (uint32_t)ep->td_a.phys; /* toggle carry = 0 -> DATA0 */
    ed->next = 0;
    __sync_synchronize();

    g_bw_used += cost;
    ep->state = USB_EP_ACTIVE;
    ohci_list_insert(slot);
    *handle = usb_handle_make(ep->gen, (unsigned)slot);

out:
    __sync_lock_release(&g_sched_busy);
    return rc;
}

/*
 * Stops an interrupt endpoint: SKIP the ED, unlink it, observe two frame
 * boundaries so the HC cannot still be inside it, then free. If that
 * cannot be shown, the controller is stopped; if even that fails the DMA
 * is retained and the slot is never reused. Must not be called from a
 * report callback.
 */
static int ohci_interrupt_in_stop(uint32_t handle) {
    if (g_in_drain) return -ebusy;
    int slot = usb_handle_slot(handle, OHCI_MAX_INT_EPS);
    if (slot < 0) return -enotfound;
    if (__sync_lock_test_and_set(&g_sched_busy, 1)) return -ebusy;
    /* The SOF status bit is also used by control-transfer quiesce. */
    if (__sync_lock_test_and_set(&g_ctl_busy, 1)) {
        __sync_lock_release(&g_sched_busy);
        return -ebusy;
    }

    int rc = esuccess;
    ohci_int_ep_t *ep = &g_int_eps[slot];
    if (ep->gen != usb_handle_generation(handle) ||
        (ep->state != USB_EP_ACTIVE && ep->state != USB_EP_FAILED)) {
        rc = -enotfound;
        goto out;
    }

    ep->state = USB_EP_STOPPING; /* IRQ path now ignores it */
    __sync_synchronize();

    ohci_ed_t *ed = (ohci_ed_t *)ep->ed.virt;
    if (g_ready && !g_unhealthy) {
        ed->flags |= ED_SKIP;
        __sync_synchronize();
        ohci_list_remove(slot);
        if (ohci_wait_sof(2) != esuccess) {
            kprint("[OHCI]:  No frame boundary while stopping endpoint.\n");
            g_unhealthy = 1;
            g_ready = 0;
            if (ohci_hw_stop() != esuccess) {
                kprint("[OHCI]:  Controller did not stop; retaining endpoint DMA.\n");
                rc = -ehalted;
                goto out;
            }
        }
    } else if (ohci_hw_stop() != esuccess) {
        kprint("[OHCI]:  Controller did not stop; retaining endpoint DMA.\n");
        rc = -ehalted;
        goto out;
    }
    if (ohci_wait_irq_idle() != esuccess) {
        kprint("[OHCI]:  IRQ handler still busy; retaining endpoint DMA.\n");
        rc = -ebusy;
        goto out;
    }

    ohci_dma_free(&ep->ed);
    ohci_dma_free(&ep->td_a);
    ohci_dma_free(&ep->td_b);
    ohci_dma_free(&ep->buf);
    ep->cur = NULL;
    ep->spare = NULL;
    if (g_bw_used >= ep->cost) g_bw_used -= ep->cost;
    ep->callback = NULL;
    ep->context = NULL;
    ep->fail_pending = 0;
    ep->gen = usb_generation_next(ep->gen);
    __sync_synchronize();
    ep->state = USB_EP_FREE;

out:
    __sync_lock_release(&g_ctl_busy);
    __sync_lock_release(&g_sched_busy);
    return rc;
}

/* ---- Entry ---- */

static void ohci_free_core_dma(void) {
    ohci_dma_free(&g_hcca_buf);
    ohci_dma_free(&g_ctl_ed_buf);
    ohci_dma_free(&g_ctl_tail_buf);
}

/* Reads back the PCI command register to confirm the enables took effect. */
static int ohci_pci_verify(const sqrm_kernel_api_t *api) {
    uint32_t cmd = api->pci_cfg_read32(g_dev->bus, g_dev->device,
                                       g_dev->function, 0x04) & 0xFFFFu;
    return ((cmd & 0x6u) == 0x6u) ? esuccess : -egeneral;
}

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || !api->pci_get_device_count || !api->pci_get_device ||
        !api->pci_enable_memory_space || !api->pci_enable_bus_mastering ||
        !api->pci_cfg_read32 ||
        !api->ioremap || !api->dma_alloc || !api->dma_free ||
        !api->sqrm_service_register || !api->sqrm_service_get ||
        !api->get_system_ticks || !api->ticks_to_ms ||
        !api->register_shared_irq) {
        return -egeneral;
    }
    g_api = api;
    kprint("[OHCI]:  Start.\n");

    int max = api->pci_get_device_count();
    for (int i = 0; i < max; i++) {
        pci_device_t *d = api->pci_get_device(i);
        if (!d) break;
        if (d->class_code == 0x0C && d->subclass == 0x03 &&
            d->prog_if == 0x10) {
            g_dev = d;
            break;
        }
    }
    if (!g_dev) {
        kprint("[OHCI]:  No OHCI controller found.\n");
        return -enotfound;
    }
    kprint("[OHCI]:  Found OHCI controller.\n");

    if (g_dev->bar_type[0] != 0 || !(g_dev->bar[0] & ~0xFu)) {
        kprint("[OHCI]:  BAR0 is not memory space?!\n");
        g_dev = NULL;
        return -ebarnotio;
    }
    api->pci_enable_memory_space(g_dev);
    api->pci_enable_bus_mastering(g_dev);
    if (ohci_pci_verify(api) != esuccess) {
        kprint("[OHCI]:  PCI memory space/bus mastering not enabled.\n");
        g_dev = NULL;
        return -egeneral;
    }

    g_regs = (volatile uint32_t *)api->ioremap(
        (uint64_t)(g_dev->bar[0] & ~0xFu), 0x1000);
    if (!g_regs) {
        kprint("[OHCI]:  ioremap failed.\n");
        g_dev = NULL;
        return -egeneral;
    }
    uint32_t revision = rd(HcRevision);
    if (revision == 0xFFFFFFFFu || (revision & 0xFFu) != 0x10u) {
        kprint("[OHCI]:  Unexpected HcRevision; not an OHCI 1.0 controller.\n");
        g_regs = NULL;
        g_dev = NULL;
        return -egeneral;
    }

    int rc = esuccess;

    if (ohci_dma_alloc(&g_hcca_buf, sizeof(ohci_hcca_t), 256) ||
        ohci_dma_alloc(&g_ctl_ed_buf, sizeof(ohci_ed_t), 16) ||
        ohci_dma_alloc(&g_ctl_tail_buf, sizeof(ohci_td_t), 16)) {
        kprint("[OHCI]:  DMA allocation failed.\n");
        rc = -eallocfail;
        goto fail_dma;
    }
    ohci_ed_t *ced = (ohci_ed_t *)g_ctl_ed_buf.virt;
    ced->flags = ED_SKIP;
    ced->tailp = (uint32_t)g_ctl_tail_buf.phys;
    ced->headp = (uint32_t)g_ctl_tail_buf.phys;
    ced->next = 0;

    /* Take ownership from SMM/BIOS if it has the controller. Continuing
     * while firmware still owns the HC would race it for the schedules. */
    if (rd(HcControl) & CTL_IR) {
        wr(HcInterruptEnable, INT_OC);
        wr(HcCommandStatus, CMD_OCR);
        if (wait_reg(HcControl, CTL_IR, 0, 500) != esuccess) {
            kprint("[OHCI]:  Firmware did not release the controller.\n");
            wr(HcInterruptDisable, INT_OC);
            rc = -etimeout;
            goto fail_dma; /* firmware still owns the HC: leave it alone */
        }
    }
    wr(HcInterruptDisable, 0xFFFFFFFFu);

    /* Software reset, preserving FrameInterval */
    uint32_t fminterval = rd(HcFmInterval);
    wr(HcCommandStatus, CMD_HCR);
    if (wait_reg(HcCommandStatus, CMD_HCR, 0, 50) != esuccess) {
        kprint("[OHCI]:  HCR timed out.\n");
        rc = -etimeout;
        goto fail_hw;
    }
    /* Now in USBSUSPEND; must reach USBOPERATIONAL within 2 ms, so no
     * allocation or logging between here and the HcControl write. */
    if ((rd(HcControl) & CTL_HCFS_MASK) != CTL_HCFS_SUSPEND) {
        rc = -egeneral;
        goto fail_hw;
    }

    wr(HcHCCA, (uint32_t)g_hcca_buf.phys);
    wr(HcControlHeadED, (uint32_t)g_ctl_ed_buf.phys);
    wr(HcBulkHeadED, 0);

    uint32_t fi = 0x2EDF;
    uint32_t fit = (fminterval & 0x80000000u) ^ 0x80000000u;
    wr(HcFmInterval, fi | (((fi - 210) * 6 / 7) << 16) | fit);
    wr(HcPeriodicStart, (fi * 9) / 10);

    wr(HcInterruptStatus, 0xFFFFFFFFu);

    ohci_hcca_t *hcca = (ohci_hcca_t *)g_hcca_buf.virt;
    for (int i = 0; i < 32; i++) hcca->int_table[i] = 0;

    wr(HcControl, CTL_HCFS_OPER | CTL_PLE | CTL_CLE | 3u /* CBSR 4:1 */);
    (void)rd(HcControl);
    if ((rd(HcControl) & CTL_HCFS_MASK) != CTL_HCFS_OPER) {
        kprint("[OHCI]:  Controller did not enter USBOPERATIONAL.\n");
        rc = -egeneral;
        goto fail_hw;
    }

    /* Handler must be installed before the controller may interrupt. */
    int irq_ok = 0;
    if (g_dev->interrupt_line < 16 &&
        api->register_shared_irq(g_dev->interrupt_line, ohci_irq, 0x3u) == 0) {
        irq_ok = 1;
    } else {
        kprint("[OHCI]:  IRQ registration failed; interrupt endpoints disabled.\n");
    }
    g_irq_ok = irq_ok;
    g_ready = 1;
    if (irq_ok) {
        wr(HcInterruptStatus, 0xFFFFFFFFu);
        (void)rd(HcInterruptStatus);
        wr(HcInterruptEnable, INT_WDH | INT_UE | INT_RHSC | INT_MIE);
        (void)rd(HcInterruptEnable);
    }

    /* Root hub: power all ports */
    uint32_t rha = rd(HcRhDescriptorA);
    g_ports = (int)(rha & 0xFFu);
    if (g_ports > 15) g_ports = 15;
    wr(HcRhStatus, 1u << 16); /* LPSC: set global power */
    for (int p = 0; p < g_ports; p++) wr(HcRhPortStatus(p), PS_PPS);
    uint32_t potpgt = (rha >> 24) & 0xFFu;
    if (wait_ms(potpgt * 2 + 20) != esuccess) {
        kprint("[OHCI]:  Timer stalled during port power-up.\n");
        rc = -etimeout;
        goto fail_hw;
    }

    static ohci_hc_api_t ohci_api;
    ohci_api.enable_port = ohci_enable_port;
    ohci_api.send_control = ohci_send_control;
    ohci_api.get_port_count = ohci_get_port_count;
    ohci_api.get_port_connected = ohci_get_port_connected;
    ohci_api.get_port_low_speed = ohci_get_port_low_speed;
    ohci_api.interrupt_in_start = ohci_interrupt_in_start;

    if (api->sqrm_service_register("ohci_hc", &ohci_api,
                                   sizeof(ohci_api)) != 0) {
        kprint("[OHCI]:  Could not publish host controller service.\n");
        rc = -egeneral;
        goto fail_hw;
    }

    /* Optional endpoint-lifecycle service; USBMaster works without it. */
    static usb_hc_endpoint_api_t ohci_ep_api;
    ohci_ep_api.interrupt_in_stop = ohci_interrupt_in_stop;
    ohci_ep_api.interrupt_in_bind_port = ohci_interrupt_in_bind_port;
    if (api->sqrm_service_register("ohci_hc_ep", &ohci_ep_api,
                                   sizeof(ohci_ep_api)) != 0) {
        kprint("[OHCI]:  Endpoint lifecycle service not published.\n");
    }
    kprint("[OHCI]:  Ready.\n");
    return esuccess;

fail_hw:
    /* The shared IRQ line cannot be unregistered; g_ready gates the
     * handler so it stays inert once the HC and DMA are torn down. */
    g_ready = 0;
    if (ohci_hw_stop() != esuccess) {
        kprint("[OHCI]:  Controller did not stop; retaining DMA.\n");
        return rc;
    }
fail_dma:
    ohci_free_core_dma();
    g_regs = NULL;
    g_dev = NULL;
    return rc;
}
