#include "moduos/kernel/sqrm.h"
#include <stdint.h>
#include <stddef.h>

#include "usbmaster/ehci_hc_api.h"
#include "usbmaster/usb_types.h"
#include "usbmaster/usb_ep_lifecycle.h"

/*
 * EHCI (USB 2.0) host controller driver.
 * Handles high-speed devices on root ports only. A port that completes
 * reset without enabling (full-speed device, no chirp) is released to the
 * companion controller (OHCI/UHCI), which usbmaster sees through its own
 * service.
 *
 * Periodic schedule: the interrupt endpoint's bInterval is decoded as a
 * high-speed value (2^(bInterval-1) microframes, 1..16). Intervals under
 * 8 microframes poll every frame with an S-mask of 0xFF/0x55/0x11;
 * longer intervals poll in microframe 0 every interval/8 frames (capped at
 * the 1024-entry frame list, which only ever polls more often than the
 * device asked for). Endpoints sit in one list sorted by period
 * (descending); frame N points at the first endpoint whose period divides
 * N and the remaining, shorter-period endpoints follow through each QH's
 * horizontal link. Per-microframe bandwidth is checked against 80%.
 *
 * Endpoints have generation-protected handles and can be stopped
 * ("ehci_hc_ep" service): the QH is unlinked, FRINDEX must advance two
 * frames, and only then is the DMA freed.
 *
 * Known limitations: packet size is limited to 64 bytes (the existing
 * 8-bit max_packet in the public API cannot carry high-bandwidth or
 * larger sizes; they are rejected, not truncated), all endpoints poll in
 * phase 0 of their period, there is no hotplug monitor, and report
 * callbacks still execute in IRQ context (see usb_ep_lifecycle.h)
 * because the SDK has no deferred-work facility.
 */

static const sqrm_kernel_api_t *g_api;

SQRM_DEFINE_MODULE_V2(SQRM_TYPE_USB, "ehci", 1, 0, 0, NULL);

static void kprint(const char *s) { g_api->com_write_string(0x3F8, s); }

/* Operational registers (dword index from CAPLENGTH) */
#define USBCMD          (0x00 / 4)
#define USBSTS          (0x04 / 4)
#define USBINTR         (0x08 / 4)
#define FRINDEX         (0x0C / 4)
#define CTRLDSSEGMENT   (0x10 / 4)
#define PERIODICLISTBASE (0x14 / 4)
#define ASYNCLISTADDR   (0x18 / 4)
#define CONFIGFLAG      (0x40 / 4)
#define PORTSC(n)       ((0x44 / 4) + (n))

#define CMD_RS      (1u << 0)
#define CMD_HCRESET (1u << 1)
#define CMD_PSE     (1u << 4)
#define CMD_ASE     (1u << 5)
#define CMD_IAAD    (1u << 6)
#define CMD_ITC8    (8u << 16)

#define STS_USBINT    (1u << 0)
#define STS_USBERRINT (1u << 1)
#define STS_PCD       (1u << 2)
#define STS_HSE       (1u << 4)
#define STS_IAA       (1u << 5)
#define STS_HALTED    (1u << 12)
#define STS_PSS       (1u << 14)
#define STS_ASS       (1u << 15)

#define PS_CCS (1u << 0)
#define PS_CSC (1u << 1)
#define PS_PE  (1u << 2)
#define PS_PEC (1u << 3)
#define PS_OCC (1u << 5)
#define PS_PR  (1u << 8)
#define PS_PP  (1u << 12)
#define PS_PO  (1u << 13)
#define PS_CHANGE_MASK (PS_CSC | PS_PEC | PS_OCC)
#define PS_LINE_STATUS(ps) (((ps) >> 10) & 3u)
#define PS_LINE_K 1u

#define EHCI_MAX_PORTS 15
#define EHCI_MAX_CONTROL_BYTES 1024
#define EHCI_MAX_INT_EPS 8
#define EHCI_EP_MAX_ERRORS 32
#define EHCI_FRAME_LIST_ENTRIES 1024
/* 80% of a microframe's ~7500 byte times may be periodic traffic. */
#define EHCI_UFRAME_BW_LIMIT 6000u

/* Link pointers */
#define LINK_T       1u
#define LINK_TYPE_QH (1u << 1)

/* qTD token */
#define TOK_ACTIVE  (1u << 7)
#define TOK_HALTED  (1u << 6)
#define TOK_DBERR   (1u << 5)
#define TOK_BABBLE  (1u << 4)
#define TOK_XACT    (1u << 3)
#define TOK_ERRORS  0x78u /* Halted | DataBufErr | Babble | XactErr */
#define TOK_PID_OUT   (0u << 8)
#define TOK_PID_IN    (1u << 8)
#define TOK_PID_SETUP (2u << 8)
#define TOK_CERR3   (3u << 10)
#define TOK_IOC     (1u << 15)
#define TOK_DT      (1u << 31)
#define TOK_BYTES(t) (((t) >> 16) & 0x7FFFu)

/* QH endpoint characteristics / capabilities */
#define QH_ADDR(x)  ((uint32_t)(x) & 0x7Fu)
#define QH_EP(x)    (((uint32_t)(x) & 0xFu) << 8)
#define QH_EPS_HS   (2u << 12)
#define QH_DTC      (1u << 14)
#define QH_HEAD     (1u << 15)
#define QH_MPS(x)   (((uint32_t)(x) & 0x7FFu) << 16)
#define QH_MULT1    (1u << 30)

/* Extension dwords are unused (segment 0) but present for 64-bit HCs. */
typedef struct __attribute__((packed)) {
    volatile uint32_t next, alt, token;
    volatile uint32_t buf[5];
    volatile uint32_t buf_hi[5];
} ehci_qtd_t;

typedef struct __attribute__((packed)) {
    volatile uint32_t horiz, chars, caps, current;
    ehci_qtd_t overlay;
} ehci_qh_t;

typedef struct {
    volatile int state;          /* USB_EP_* */
    uint16_t gen;
    volatile int fail_pending;   /* failure notice not yet delivered */
    uint8_t port;                /* root-hub port of the device */
    volatile uint8_t port_bound; /* port is known (see bind_port) */
    uint16_t period;             /* frames, power of two <= 1024 */
    uint8_t smask;               /* microframes polled within the frame */
    uint16_t cost;               /* estimated byte times per transaction */
    uint8_t max_packet;
    uint8_t toggle;
    unsigned errors;
    dma_buffer_t qh, td, buf;
    ehci_interrupt_callback_t callback;
    void *context;
} ehci_int_ep_t;

/* Everything belonging to one controller. */
typedef struct {
    pci_device_t *dev;
    volatile uint32_t *cap;
    volatile uint32_t *op;
    int ports;
    int companions;
    int irq_ok;
    volatile int ready;           /* IRQ handler/API may touch hardware */
    volatile int unhealthy;       /* fail-stop: no new transfers */
    volatile int ctl_busy;        /* serializes the async ring */
    dma_buffer_t frame_buf, head_buf;
    ehci_int_ep_t int_eps[EHCI_MAX_INT_EPS];
    int order[EHCI_MAX_INT_EPS];  /* slots, period descending */
    int order_n;
    uint32_t uframe_load[8];      /* byte times per microframe */
    usb_rq_t rq;                  /* completed reports */
    volatile int sched_busy;      /* serializes start/stop */
    volatile int in_drain;        /* callbacks are running */
    volatile int irq_active;      /* IRQ handler is inside its body */
    uint8_t port_hs[EHCI_MAX_PORTS];
    uint8_t port_tried[EHCI_MAX_PORTS]; /* probed since last connect */
} ehci_ctrl_t;

static ehci_ctrl_t *g_hcs;     /* one slot per matching PCI function */
static int g_hc_slots;   /* slots allocated */
static int g_hc_count;   /* controllers that initialized */

static uint32_t rd(ehci_ctrl_t *hc, int r) { return hc->op[r]; }
static void wr(ehci_ctrl_t *hc, int r, uint32_t v) { hc->op[r] = v; }

static void ehci_copy(void *d, const void *s, size_t n) {
    volatile uint8_t *dd = d;
    const volatile uint8_t *ss = s;
    while (n--) *dd++ = *ss++;
}

static void ehci_zero(void *d, size_t n) {
    volatile uint8_t *p = d;
    while (n--) *p++ = 0;
}

/* ---- Timing ---- */

/*
 * Waits are bounded twice: by elapsed time and by a spin count. The spin
 * count only exists to terminate if the system timer stops advancing.
 */
#define EHCI_SPINS_PER_MS 1000000ULL

typedef struct {
    uint64_t start, limit_ms, spins, max_spins;
} ehci_deadline_t;

static uint64_t now_ms(void) {
    return g_api->ticks_to_ms(g_api->get_system_ticks());
}

static void deadline_start(ehci_deadline_t *d, uint64_t ms) {
    d->start = now_ms();
    d->limit_ms = ms;
    d->spins = 0;
    d->max_spins = (ms + 1) * EHCI_SPINS_PER_MS;
}

/* 0 = still running, 1 = time elapsed, 2 = spin bound hit (timer stalled) */
static int deadline_check(ehci_deadline_t *d) {
    if (now_ms() - d->start >= d->limit_ms) return 1;
    if (++d->spins >= d->max_spins) return 2;
    return 0;
}

static int wait_ms(uint64_t ms) {
    ehci_deadline_t d;
    int r;
    deadline_start(&d, ms);
    while ((r = deadline_check(&d)) == 0) { }
    return r == 1 ? esuccess : -etimeout;
}

/* Poll until (reg & mask) == value; -etimeout after limit_ms. */
static int wait_reg(ehci_ctrl_t *hc, int reg, uint32_t mask, uint32_t value, uint64_t limit_ms) {
    ehci_deadline_t d;
    deadline_start(&d, limit_ms);
    for (;;) {
        if ((rd(hc, reg) & mask) == value) return esuccess;
        if (deadline_check(&d)) return -etimeout;
    }
}

/* ---- DMA ---- */

/*
 * dma_alloc() returns page-granular, physically contiguous memory (see
 * moduos/kernel/dma.h), so a buffer spans consecutive physical pages and
 * the qTD page pointers below can be derived from the first address.
 * x86-64 DMA is cache-coherent; no cache maintenance is required.
 */
static int ehci_dma_alloc(dma_buffer_t *b, size_t size, size_t align) {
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
    /* Segment register is 0: every structure must sit below 4 GiB. */
    if (!b->virt || !size || b->phys > UINT32_MAX ||
        b->phys > UINT32_MAX - (size - 1)) {
        if (b->virt) g_api->dma_free(b);
        b->virt = NULL;
        b->phys = 0;
        b->size = 0;
        return -eallocfail;
    }
    ehci_zero(b->virt, size);
    return esuccess;
}

static void ehci_dma_free(dma_buffer_t *b) {
    if (b->virt) g_api->dma_free(b);
    b->virt = NULL;
    b->phys = 0;
    b->size = 0;
}

/*
 * Fills a qTD. The five buffer pointers cover at most 5 pages starting at
 * the buffer's page offset; transfers that do not fit are rejected rather
 * than silently truncated.
 */
static int qtd_fill(ehci_qtd_t *td, uint32_t token, uint32_t buf_phys,
                    uint32_t len, uint32_t next_phys, uint32_t alt_phys) {
    uint32_t off = buf_phys & 0xFFFu;
    if (len > 5u * 0x1000u - off ||
        (uint64_t)buf_phys + len > 0x100000000ULL) {
        return -egeneral;
    }
    td->next = next_phys;
    td->alt = alt_phys;
    for (int i = 0; i < 5; i++) {
        td->buf[i] = 0;
        td->buf_hi[i] = 0;
    }
    if (len) {
        uint32_t pages = (off + len + 0xFFFu) >> 12;
        td->buf[0] = buf_phys;
        for (uint32_t i = 1; i < pages; i++) {
            td->buf[i] = (buf_phys & ~0xFFFu) + i * 0x1000u;
        }
    }
    __sync_synchronize();
    td->token = token | (len << 16);
    return esuccess;
}

/* qTD token error bits -> driver error codes. */
static int ehci_token_error(uint32_t token) {
    if (!(token & TOK_ERRORS)) return esuccess;
    if (token & TOK_BABBLE) return -ebabble;
    if (token & TOK_DBERR) return -edatabuf;
    if (token & TOK_XACT) return -exfererr;
    return -estall; /* Halted with no other error bit */
}

/* ---- Hardware stop (fail-stop / init rollback) ---- */

/*
 * Halts the controller so it no longer walks either schedule. Once
 * USBSTS.HCHalted reads back set, no qTD/QH memory is referenced by
 * hardware and may be freed.
 */
static int ehci_hw_halt(ehci_ctrl_t *hc) {
    wr(hc, USBINTR, 0);
    wr(hc, USBCMD, rd(hc, USBCMD) & ~(CMD_RS | CMD_ASE | CMD_PSE | CMD_IAAD));
    (void)rd(hc, USBCMD);
    return wait_reg(hc, USBSTS, STS_HALTED, STS_HALTED, 20);
}

/* ---- Interrupt dispatch ---- */

/*
 * Re-queues the endpoint's qTD. The QH is idle here (overlay inactive), so
 * the HC will not advance until overlay.next is written. The qTD is
 * completely written first and overlay.next last, so the HC can only ever
 * observe the old terminated state or the finished qTD.
 */
static int ehci_int_rearm(ehci_int_ep_t *ep) {
    ehci_qtd_t *td = (ehci_qtd_t *)ep->td.virt;
    ehci_qh_t *qh = (ehci_qh_t *)ep->qh.virt;
    if (qh->overlay.token & TOK_ACTIVE) return -ebusy;
    int rc = qtd_fill(td, TOK_ACTIVE | TOK_PID_IN | TOK_CERR3 | TOK_IOC |
                          (ep->toggle ? TOK_DT : 0),
                      (uint32_t)ep->buf.phys, ep->max_packet, LINK_T, LINK_T);
    if (rc != esuccess) return rc;
    /* DTC=1: toggle is taken from the qTD when it is fetched. */
    qh->current = 0;
    qh->overlay.alt = LINK_T;
    qh->overlay.token = 0;
    __sync_synchronize();
    qh->overlay.next = (uint32_t)ep->td.phys;
    __sync_synchronize();
    return esuccess;
}

static void ehci_dispatch(ehci_ctrl_t *hc) {
    for (int i = 0; i < EHCI_MAX_INT_EPS; i++) {
        ehci_int_ep_t *ep = &hc->int_eps[i];
        if (ep->state != USB_EP_ACTIVE) continue;
        ehci_qtd_t *td = (ehci_qtd_t *)ep->td.virt;
        ehci_qh_t *qh = (ehci_qh_t *)ep->qh.virt;
        uint32_t token = td->token;
        if ((token & TOK_ACTIVE) || (qh->overlay.token & TOK_ACTIVE)) continue;

        size_t len = 0;
        int ok = (token & TOK_ERRORS) == 0;
        if (ok) {
            uint32_t remaining = TOK_BYTES(token);
            if (remaining > ep->max_packet) {
                ok = 0;
            } else {
                len = ep->max_packet - remaining;
                /* A completed transaction (even zero-length) consumed
                 * a data toggle; failed ones did not. */
                ep->toggle ^= 1u;
                /* Copy out before re-arming: the device may overwrite the
                 * buffer on the next poll. */
                if (len) {
                    (void)usb_rq_push(&hc->rq,
                                      usb_handle_make(ep->gen, (unsigned)i),
                                      (const uint8_t *)ep->buf.virt,
                                      (uint32_t)len);
                }
            }
        }

        if (ok) {
            ep->errors = 0;
        } else if (++ep->errors >= EHCI_EP_MAX_ERRORS) {
            /* QH stays linked and halted; DMA is kept until stopped. */
            ep->fail_pending = 1;
            __sync_synchronize();
            ep->state = USB_EP_FAILED;
            kprint("[EHCI]:  Interrupt endpoint disabled after repeated errors.\n");
            continue;
        }
        if (ehci_int_rearm(ep) != esuccess) {
            ep->fail_pending = 1;
            __sync_synchronize();
            ep->state = USB_EP_FAILED;
            kprint("[EHCI]:  Interrupt endpoint re-arm failed; disabled.\n");
            continue;
        }
    }
}

/*
 * Delivers queued reports with no controller state held. Entries are
 * revalidated against the endpoint generation, so a report for a stopped
 * (and possibly reused) slot is discarded.
 */
static void ehci_drain_reports(ehci_ctrl_t *hc) {
    if (__sync_lock_test_and_set(&hc->in_drain, 1)) return;
    usb_rq_entry_t entry;
    while (usb_rq_pop(&hc->rq, &entry)) {
        int slot = usb_handle_slot(entry.handle, EHCI_MAX_INT_EPS);
        if (slot < 0) continue;
        ehci_int_ep_t *ep = &hc->int_eps[slot];
        if (ep->gen != usb_handle_generation(entry.handle) ||
            (ep->state != USB_EP_ACTIVE && ep->state != USB_EP_FAILED) ||
            !ep->callback) {
            continue;
        }
        ep->callback(ep->context, entry.data, (size_t)entry.length);
    }
    for (int slot = 0; slot < EHCI_MAX_INT_EPS; slot++) {
        ehci_int_ep_t *ep = &hc->int_eps[slot];
        if (ep->state == USB_EP_FAILED && ep->fail_pending) {
            ep->fail_pending = 0;
            if (ep->callback) ep->callback(ep->context, NULL, 0);
        }
    }
    __sync_lock_release(&hc->in_drain);
}

/*
 * A device behind `port` changed state. Interrupt endpoints bound to that
 * port are terminated and the client is told through the normal failure
 * notice (delivered by the drain). The QH stays linked; with the device
 * gone its qTD simply completes with an error and halts. Any connect
 * change counts, so unplug+replug between two looks is also caught.
 */
static void ehci_port_changed(ehci_ctrl_t *hc, int port) {
    for (int i = 0; i < EHCI_MAX_INT_EPS; i++) {
        ehci_int_ep_t *ep = &hc->int_eps[i];
        if (ep->state != USB_EP_ACTIVE || !ep->port_bound ||
            ep->port != (uint8_t)port) {
            continue;
        }
        ep->fail_pending = 1;
        __sync_synchronize();
        ep->state = USB_EP_FAILED;
        kprint("[EHCI]:  Device on root-hub port removed; endpoint terminated.\n");
    }
}

/* Clears only CSC (write-1-to-clear), preserving every other port bit the
 * same way ps_update() does. */
static void ehci_handle_port_changes(ehci_ctrl_t *hc) {
    for (int p = 0; p < hc->ports; p++) {
        uint32_t ps = rd(hc, PORTSC(p));
        if (ps == 0xFFFFFFFFu || !(ps & PS_CSC)) continue;
        wr(hc, PORTSC(p), (ps & ~PS_CHANGE_MASK) | PS_CSC);
        ehci_port_changed(hc, p);
    }
}

static int ehci_interrupt_in_bind_port(ehci_ctrl_t *hc, uint32_t handle, uint8_t port) {
    int slot = usb_handle_slot(handle, EHCI_MAX_INT_EPS);
    if (slot < 0) return -enotfound;
    ehci_int_ep_t *ep = &hc->int_eps[slot];
    if (ep->gen != usb_handle_generation(handle) ||
        ep->state != USB_EP_ACTIVE || port >= hc->ports) {
        return -enotfound;
    }
    ep->port = port;
    __sync_synchronize();
    ep->port_bound = 1;
    __sync_synchronize();
    uint32_t ps = rd(hc, PORTSC(port));
    if (ps != 0xFFFFFFFFu && !(ps & PS_CCS)) return -edisconnect;
    return esuccess;
}

static int ehci_irq_one(ehci_ctrl_t *hc) {
    if (!hc->ready) return -1;
    __sync_fetch_and_add(&hc->irq_active, 1);
    uint32_t st = rd(hc, USBSTS);
    uint32_t mine = STS_USBINT | STS_USBERRINT | STS_HSE | STS_PCD;
    if (st == 0xFFFFFFFFu || !(st & mine)) {
        __sync_fetch_and_sub(&hc->irq_active, 1);
        return -1;
    }
    wr(hc, USBSTS, st & mine);
    if (st & STS_HSE) {
        hc->unhealthy = 1;
        kprint("[EHCI]:  Host system error; controller marked unhealthy.\n");
    }
    if (st & (STS_USBINT | STS_USBERRINT)) {
        ehci_dispatch(hc);
    }
    if (st & STS_PCD) {
        ehci_handle_port_changes(hc);
    }
    if (st & (STS_USBINT | STS_USBERRINT | STS_PCD)) {
        ehci_drain_reports(hc);
    }
    __sync_fetch_and_sub(&hc->irq_active, 1);
    return 0;
}

/* The kernel passes no context and dedups identical handlers, so one handler
 * per driver serves every controller, on whichever lines they use. Slots that
 * are not ready are skipped inside ehci_irq_one(). */
static int ehci_irq(void) {
    int result = -1;
    for (int i = 0; i < g_hc_slots; i++) {
        if (ehci_irq_one(&g_hcs[i]) == 0) result = 0;
    }
    return result;
}

/* ---- Root hub ---- */

static void ps_update(ehci_ctrl_t *hc, int port, uint32_t set, uint32_t clear) {
    /* Change bits are write-1-to-clear; never write them back unintended. */
    uint32_t v = rd(hc, PORTSC(port)) & ~PS_CHANGE_MASK;
    wr(hc, PORTSC(port), (v & ~clear) | set);
}

/*
 * Hands the port to the companion controller. Only valid when a companion
 * exists; otherwise the device would be left with no controller at all.
 */
static void ehci_port_release(ehci_ctrl_t *hc, int port) {
    hc->port_hs[port] = 0;
    if (!hc->companions) {
        kprint("[EHCI]:  No companion controller; device on this port is unserved.\n");
        return;
    }
    ps_update(hc, port, PS_PO, 0);
}

/*
 * esuccess: reset complete, port enabled (high-speed).
 * -eunsupported: reset complete but not enabled (full-speed device).
 * -edisconnect: device gone, or the controller no longer responds.
 * -etimeout: reset or recovery timing failed.
 */
static int ehci_port_reset(ehci_ctrl_t *hc, int port) {
    ps_update(hc, port, PS_PR, PS_PE);
    if (wait_ms(50) != esuccess) return -etimeout;
    ps_update(hc, port, 0, PS_PR);
    if (wait_reg(hc, PORTSC(port), PS_PR, 0, 20) != esuccess) {
        kprint("[EHCI]:  Port reset did not complete.\n");
        return -etimeout;
    }
    if (wait_ms(10) != esuccess) return -etimeout; /* reset recovery */
    uint32_t ps = rd(hc, PORTSC(port));
    if (ps == 0xFFFFFFFFu || !(ps & PS_CCS)) return -edisconnect;
    return (ps & PS_PE) ? esuccess : -eunsupported;
}

/* Classify a connected port: high-speed stays here, the rest is handed off. */
static void ehci_port_probe(ehci_ctrl_t *hc, int port) {
    uint32_t ps = rd(hc, PORTSC(port));
    if (ps == 0xFFFFFFFFu || !(ps & PS_CCS) || (ps & PS_PO)) return;
    if (PS_LINE_STATUS(ps) == PS_LINE_K) {
        hc->port_tried[port] = 1;
        ehci_port_release(hc, port); /* low-speed device */
        return;
    }
    hc->port_tried[port] = 1;
    int rc = ehci_port_reset(hc, port);
    if (rc == esuccess) {
        hc->port_hs[port] = 1;
    } else if (rc == -eunsupported) {
        ehci_port_release(hc, port); /* full-speed device: no chirp, no PE */
    } else {
        /* Disconnect or timing failure: not evidence of a full-speed
         * device, so the port stays with EHCI. */
        kprint("[EHCI]:  Port reset failed; port not handed off.\n");
    }
}

static int ehci_get_port_count(ehci_ctrl_t *hc) { return hc->ports; }

/*
 * Also the hotplug entry point: USBMaster polls this, and a connection that
 * appeared after boot is classified here (high-speed stays, anything slower
 * goes to the companion controller).
 */
static int ehci_get_port_connected(ehci_ctrl_t *hc, int port) {
    if (port < 0 || port >= hc->ports || !hc->ready) return pdisconnected;
    uint32_t ps = rd(hc, PORTSC(port));
    if (ps == 0xFFFFFFFFu) return pdisconnected;
    if (!(ps & PS_CCS) || (ps & PS_PO)) {
        /* Empty, or the companion's. On disconnect the controller takes
         * ownership back, so the next connection is probed again. */
        hc->port_hs[port] = 0;
        hc->port_tried[port] = 0;
        return pdisconnected;
    }
    if (!hc->port_hs[port] && !hc->port_tried[port]) {
        if (wait_ms(100) != esuccess) return pdisconnected; /* debounce */
        ehci_port_probe(hc, port);
    }
    if (!hc->port_hs[port]) return pdisconnected;
    ps = rd(hc, PORTSC(port));
    return (ps != 0xFFFFFFFFu && (ps & PS_CCS) && !(ps & PS_PO))
               ? pconnected : pdisconnected;
}

static int ehci_get_port_speed(int port) {
    (void)port;
    return EHCI_SPEED_HIGH;
}

static int ehci_enable_port(ehci_ctrl_t *hc, int port) {
    if (port < 0 || port >= hc->ports || !hc->port_hs[port]) return -enotfound;
    /* Already reset and enabled by the probe. */
    if (rd(hc, PORTSC(port)) & PS_PE) return esuccess;
    int rc = ehci_port_reset(hc, port);
    if (rc == esuccess) return esuccess;
    if (rc == -eunsupported) ehci_port_release(hc, port);
    return rc == -edisconnect ? -enotfound : rc;
}

/* ---- Asynchronous schedule / control transfers ---- */

/* Interrupt-on-async-advance: guarantees the HC dropped its QH reference. */
static int ehci_async_doorbell(ehci_ctrl_t *hc) {
    wr(hc, USBSTS, STS_IAA);
    wr(hc, USBCMD, rd(hc, USBCMD) | CMD_IAAD);
    if (wait_reg(hc, USBSTS, STS_IAA, STS_IAA, 100) != esuccess) {
        return -etimeout;
    }
    wr(hc, USBSTS, STS_IAA);
    return esuccess;
}

static int ehci_control_locked(ehci_ctrl_t *hc, uint8_t addr, uint8_t max_packet,
                               usb_setup_packet_t packet, void *buffer,
                               size_t buffer_len) {
    int result = esuccess;
    int direction_in = (packet.RequestType & USB_DIR_IN) != 0;
    dma_buffer_t buf = {0}, qh_buf = {0}, setup_buf = {0};
    dma_buffer_t data_buf = {0}, status_buf = {0};
    int linked = 0;
    int release = 1; /* free DMA on exit; cleared if the HC may still use it */

    if (ehci_dma_alloc(&buf, 8 + (buffer_len ? buffer_len : 1), 32) ||
        ehci_dma_alloc(&qh_buf, sizeof(ehci_qh_t), 32) ||
        ehci_dma_alloc(&setup_buf, sizeof(ehci_qtd_t), 32) ||
        ehci_dma_alloc(&status_buf, sizeof(ehci_qtd_t), 32) ||
        (buffer_len && ehci_dma_alloc(&data_buf, sizeof(ehci_qtd_t), 32))) {
        result = -eallocfail;
        goto out;
    }

    ehci_copy(buf.virt, &packet, 8);
    if (buffer_len && !direction_in) {
        ehci_copy((uint8_t *)buf.virt + 8, buffer, buffer_len);
    }
    uint32_t bp = (uint32_t)buf.phys;

    ehci_qtd_t *s = (ehci_qtd_t *)setup_buf.virt;
    ehci_qtd_t *d = (ehci_qtd_t *)data_buf.virt;
    ehci_qtd_t *st = (ehci_qtd_t *)status_buf.virt;
    ehci_qh_t *qh = (ehci_qh_t *)qh_buf.virt;
    ehci_qh_t *head = (ehci_qh_t *)hc->head_buf.virt;
    uint32_t status_phys = (uint32_t)status_buf.phys;

    /* Status stage: always DATA1, opposite direction of the data stage. */
    int rc = qtd_fill(st, TOK_ACTIVE | TOK_CERR3 | TOK_DT |
                          ((direction_in && buffer_len) ? TOK_PID_OUT
                                                        : TOK_PID_IN),
                      0, 0, LINK_T, LINK_T);
    if (rc == esuccess && buffer_len) {
        /* Data stage starts with DATA1. On a short IN packet the HC
         * follows the alternate pointer, so it skips straight to status. */
        rc = qtd_fill(d, TOK_ACTIVE | TOK_CERR3 | TOK_DT |
                         (direction_in ? TOK_PID_IN : TOK_PID_OUT),
                      bp + 8, (uint32_t)buffer_len, status_phys,
                      direction_in ? status_phys : LINK_T);
        if (rc == esuccess) {
            rc = qtd_fill(s, TOK_ACTIVE | TOK_CERR3 | TOK_PID_SETUP, bp, 8,
                          (uint32_t)data_buf.phys, LINK_T);
        }
    } else if (rc == esuccess) {
        rc = qtd_fill(s, TOK_ACTIVE | TOK_CERR3 | TOK_PID_SETUP, bp, 8,
                      status_phys, LINK_T);
    }
    if (rc != esuccess) {
        result = rc;
        goto out;
    }

    qh->chars = QH_ADDR(addr) | QH_EP(0) | QH_EPS_HS | QH_DTC |
                QH_MPS(max_packet);
    qh->caps = QH_MULT1;
    qh->current = 0;
    qh->overlay.next = (uint32_t)setup_buf.phys;
    qh->overlay.alt = LINK_T;
    qh->overlay.token = 0;
    qh->horiz = head->horiz;
    __sync_synchronize();
    head->horiz = (uint32_t)qh_buf.phys | LINK_TYPE_QH;
    linked = 1;
    __sync_synchronize();

    int timed_out = 0;
    ehci_deadline_t dl;
    deadline_start(&dl, 500);
    for (;;) {
        if (!(st->token & TOK_ACTIVE)) break;
        if (qh->overlay.token & TOK_HALTED) break;
        if (hc->unhealthy) break;
        if (deadline_check(&dl)) {
            kprint("[EHCI]:  Control transfer TIMEOUT.\n");
            timed_out = 1;
            break;
        }
    }

    /* Unlink first: qTD state is only stable once the HC dropped the QH. */
    head->horiz = qh->horiz;
    __sync_synchronize();
    if (ehci_async_doorbell(hc) != esuccess) {
        kprint("[EHCI]:  Async advance timeout; stopping controller.\n");
        hc->unhealthy = 1;
        hc->ready = 0;
        if (ehci_hw_halt(hc) != esuccess) {
            kprint("[EHCI]:  Controller did not halt; retaining DMA.\n");
            release = 0;
        }
        result = timed_out ? -etimeout : -ehalted;
        goto out;
    }
    linked = 0;

    /* Inspect every stage independently, in transfer order. */
    if (hc->unhealthy) {
        result = -ehalted;
    } else if (s->token & TOK_ACTIVE) {
        result = -etimeout;
    } else if (ehci_token_error(s->token) != esuccess) {
        result = ehci_token_error(s->token);
    } else if (buffer_len && (d->token & TOK_ACTIVE)) {
        result = -etimeout;
    } else if (buffer_len && ehci_token_error(d->token) != esuccess) {
        result = ehci_token_error(d->token);
    } else if (st->token & TOK_ACTIVE) {
        result = -etimeout;
    } else if (ehci_token_error(st->token) != esuccess) {
        result = ehci_token_error(st->token);
    }

    if (result == esuccess && buffer_len && direction_in) {
        /* Bytes remaining in the data qTD give the actual count. */
        uint32_t remaining = TOK_BYTES(d->token);
        if (remaining > buffer_len) {
            result = -edatabuf;
        } else {
            size_t actual = buffer_len - remaining;
            ehci_copy(buffer, (uint8_t *)buf.virt + 8, actual);
            if (actual < buffer_len) {
                ehci_zero((uint8_t *)buffer + actual, buffer_len - actual);
            }
        }
    }

out:
    (void)linked;
    if (release) {
        ehci_dma_free(&buf);
        ehci_dma_free(&qh_buf);
        ehci_dma_free(&setup_buf);
        ehci_dma_free(&data_buf);
        ehci_dma_free(&status_buf);
    }
    return result;
}

static int ehci_send_control(ehci_ctrl_t *hc, uint8_t addr, int speed, uint8_t max_packet,
                             usb_setup_packet_t packet, void *buffer,
                             size_t buffer_len) {
    if (speed != EHCI_SPEED_HIGH || !max_packet || max_packet > 64 ||
        addr > 127 || buffer_len > EHCI_MAX_CONTROL_BYTES ||
        packet.Length != buffer_len || (buffer_len && !buffer)) {
        return -egeneral;
    }
    if (!hc->ready || hc->unhealthy) return -ehalted;
    if (__sync_lock_test_and_set(&hc->ctl_busy, 1)) return -ebusy;
    int result = ehci_control_locked(hc, addr, max_packet, packet, buffer,
                                     buffer_len);
    __sync_lock_release(&hc->ctl_busy);
    return result;
}

/* ---- Interrupt IN endpoints (periodic schedule) ---- */

/*
 * High-speed bInterval (1..16) -> frame period and S-mask. Anything else
 * is rejected: values 0 and >16 are invalid at high speed, and a
 * full/low-speed millisecond interval must never be interpreted here.
 */
static int ehci_decode_interval(uint8_t b_interval, uint16_t *period,
                                uint8_t *smask) {
    if (b_interval < 1 || b_interval > 16) return -egeneral;
    uint32_t uframes = 1u << (b_interval - 1);
    if (uframes < 8) {
        *period = 1;
        *smask = uframes == 1 ? 0xFFu : (uframes == 2 ? 0x55u : 0x11u);
    } else {
        uint32_t frames = uframes / 8u;
        if (frames > EHCI_FRAME_LIST_ENTRIES) frames = EHCI_FRAME_LIST_ENTRIES;
        *period = (uint16_t)frames;
        *smask = 0x01u;
    }
    return esuccess;
}

static uint16_t ehci_ep_cost(uint8_t max_packet) {
    /* token + data + handshake + inter-packet gaps, with bit stuffing */
    return (uint16_t)(((uint32_t)max_packet + 55u) * 7u / 6u);
}

static int ehci_bw_fits(ehci_ctrl_t *hc, uint8_t smask, uint16_t cost) {
    for (int u = 0; u < 8; u++) {
        if ((smask & (1u << u)) &&
            hc->uframe_load[u] + cost > EHCI_UFRAME_BW_LIMIT) {
            return 0;
        }
    }
    return 1;
}

static void ehci_bw_apply(ehci_ctrl_t *hc, uint8_t smask, uint16_t cost, int add) {
    for (int u = 0; u < 8; u++) {
        if (!(smask & (1u << u))) continue;
        if (add) hc->uframe_load[u] += cost;
        else if (hc->uframe_load[u] >= cost) hc->uframe_load[u] -= cost;
    }
}

static uint32_t ehci_ep_link(ehci_ctrl_t *hc, int slot) {
    return (uint32_t)hc->int_eps[slot].qh.phys | LINK_TYPE_QH;
}

static int ehci_ep_precedes(ehci_ctrl_t *hc, int a, int b) {
    if (hc->int_eps[a].period != hc->int_eps[b].period) {
        return hc->int_eps[a].period > hc->int_eps[b].period;
    }
    return a < b;
}

/*
 * Frame N points at the first endpoint whose period divides N; every
 * later list entry has a smaller power-of-two period and also divides N.
 * Each store is one aligned 32-bit write the HC reads atomically, so it
 * sees an old or new (equally valid) chain.
 */
static void ehci_refresh_frames(ehci_ctrl_t *hc) {
    volatile uint32_t *frames = (volatile uint32_t *)hc->frame_buf.virt;
    for (int f = 0; f < EHCI_FRAME_LIST_ENTRIES; f++) {
        uint32_t link = LINK_T;
        for (int k = 0; k < hc->order_n; k++) {
            if ((f % hc->int_eps[hc->order[k]].period) == 0) {
                link = ehci_ep_link(hc, hc->order[k]);
                break;
            }
        }
        frames[f] = link;
    }
    __sync_synchronize();
}

static void ehci_list_insert(ehci_ctrl_t *hc, int slot) {
    int pos = 0;
    while (pos < hc->order_n && ehci_ep_precedes(hc, hc->order[pos], slot)) pos++;
    ehci_qh_t *qh = (ehci_qh_t *)hc->int_eps[slot].qh.virt;
    qh->horiz = pos < hc->order_n ? ehci_ep_link(hc, hc->order[pos]) : LINK_T;
    __sync_synchronize();
    for (int i = hc->order_n; i > pos; i--) hc->order[i] = hc->order[i - 1];
    hc->order[pos] = slot;
    hc->order_n++;
    if (pos > 0) {
        ((ehci_qh_t *)hc->int_eps[hc->order[pos - 1]].qh.virt)->horiz =
            ehci_ep_link(hc, slot);
    }
    __sync_synchronize();
    ehci_refresh_frames(hc);
}

/* The removed QH keeps its own horizontal link so an HC already inside
 * it can finish the walk. */
static void ehci_list_remove(ehci_ctrl_t *hc, int slot) {
    int pos = -1;
    for (int i = 0; i < hc->order_n; i++) {
        if (hc->order[i] == slot) { pos = i; break; }
    }
    if (pos < 0) return;
    ehci_qh_t *qh = (ehci_qh_t *)hc->int_eps[slot].qh.virt;
    if (pos > 0) {
        ((ehci_qh_t *)hc->int_eps[hc->order[pos - 1]].qh.virt)->horiz = qh->horiz;
    }
    for (int i = pos; i < hc->order_n - 1; i++) hc->order[i] = hc->order[i + 1];
    hc->order_n--;
    __sync_synchronize();
    ehci_refresh_frames(hc);
}

/*
 * Waits until FRINDEX has advanced by `uframes` microframes. A halted
 * controller walks nothing, so that counts as quiescent immediately.
 */
static int ehci_wait_uframes(ehci_ctrl_t *hc, uint32_t uframes) {
    if (rd(hc, USBSTS) & STS_HALTED) return esuccess;
    ehci_deadline_t d;
    deadline_start(&d, uframes / 8u + 5u);
    uint32_t last = rd(hc, FRINDEX) & 0x3FFFu;
    uint32_t seen = 0;
    for (;;) {
        uint32_t now = rd(hc, FRINDEX) & 0x3FFFu;
        if (now != last) {
            seen += (now - last) & 0x3FFFu;
            last = now;
            if (seen >= uframes) return esuccess;
        }
        if (deadline_check(&d)) return -etimeout;
    }
}

static int ehci_wait_irq_idle(ehci_ctrl_t *hc) {
    ehci_deadline_t d;
    deadline_start(&d, 10);
    while (hc->irq_active || hc->in_drain) {
        if (deadline_check(&d)) return -etimeout;
    }
    return esuccess;
}

static int ehci_interrupt_in_start(ehci_ctrl_t *hc, uint8_t addr, int speed, uint8_t endpoint,
                                   uint8_t max_packet, uint8_t interval,
                                   ehci_interrupt_callback_t cb, void *ctx,
                                   uint32_t *handle) {
    if (!hc->op || !hc->ready || hc->unhealthy) return -ehalted;
    if (!hc->irq_ok || !cb || !handle || speed != EHCI_SPEED_HIGH ||
        addr > 127 || !endpoint || endpoint > 15 || !max_packet ||
        max_packet > 64 || max_packet > USB_RQ_REPORT_MAX) {
        return -egeneral;
    }
    uint16_t period = 0;
    uint8_t smask = 0;
    if (ehci_decode_interval(interval, &period, &smask) != esuccess) {
        kprint("[EHCI]:  Unsupported high-speed bInterval.\n");
        return -egeneral;
    }
    if (__sync_lock_test_and_set(&hc->sched_busy, 1)) return -ebusy;

    int rc = esuccess;
    uint16_t cost = ehci_ep_cost(max_packet);
    int slot = -1;
    for (int i = 0; i < EHCI_MAX_INT_EPS; i++) {
        if (hc->int_eps[i].state == USB_EP_FREE) { slot = i; break; }
    }
    if (slot < 0) { rc = -eallocfail; goto out; }
    if (!ehci_bw_fits(hc, smask, cost)) {
        kprint("[EHCI]:  Periodic bandwidth limit reached.\n");
        rc = -eallocfail;
        goto out;
    }

    ehci_int_ep_t *ep = &hc->int_eps[slot];
    if (ehci_dma_alloc(&ep->qh, sizeof(ehci_qh_t), 32) ||
        ehci_dma_alloc(&ep->td, sizeof(ehci_qtd_t), 32) ||
        ehci_dma_alloc(&ep->buf, max_packet, 32)) {
        ehci_dma_free(&ep->qh);
        ehci_dma_free(&ep->td);
        ehci_dma_free(&ep->buf);
        rc = -eallocfail;
        goto out;
    }
    ep->max_packet = max_packet;
    ep->period = period;
    ep->smask = smask;
    ep->cost = cost;
    ep->toggle = 0;
    ep->errors = 0;
    ep->fail_pending = 0;
    ep->port = 0;
    ep->port_bound = 0;
    ep->callback = cb;
    ep->context = ctx;
    if (!ep->gen) ep->gen = 1;

    ehci_qh_t *qh = (ehci_qh_t *)ep->qh.virt;
    qh->horiz = LINK_T;
    qh->chars = QH_ADDR(addr) | QH_EP(endpoint) | QH_EPS_HS | QH_DTC |
                QH_MPS(max_packet);
    qh->caps = QH_MULT1 | smask;
    if (ehci_int_rearm(ep) != esuccess) {
        ehci_dma_free(&ep->qh);
        ehci_dma_free(&ep->td);
        ehci_dma_free(&ep->buf);
        rc = -egeneral;
        goto out;
    }

    /* Fully built before it becomes reachable. */
    ehci_bw_apply(hc, smask, cost, 1);
    ep->state = USB_EP_ACTIVE;
    ehci_list_insert(hc, slot);
    *handle = usb_handle_make(ep->gen, (unsigned)slot);

out:
    __sync_lock_release(&hc->sched_busy);
    return rc;
}

/*
 * Stops an interrupt endpoint: unlink the QH, require FRINDEX to advance
 * two frames so the HC cannot still hold it, then free. If that cannot be
 * shown the controller is halted; if even that fails the DMA is retained
 * and the slot is never reused. Must not be called from a report callback.
 */
static int ehci_interrupt_in_stop(ehci_ctrl_t *hc, uint32_t handle) {
    if (hc->in_drain) return -ebusy;
    int slot = usb_handle_slot(handle, EHCI_MAX_INT_EPS);
    if (slot < 0) return -enotfound;
    if (__sync_lock_test_and_set(&hc->sched_busy, 1)) return -ebusy;

    int rc = esuccess;
    ehci_int_ep_t *ep = &hc->int_eps[slot];
    if (ep->gen != usb_handle_generation(handle) ||
        (ep->state != USB_EP_ACTIVE && ep->state != USB_EP_FAILED)) {
        rc = -enotfound;
        goto out;
    }

    ep->state = USB_EP_STOPPING; /* IRQ path now ignores it */
    __sync_synchronize();

    if (hc->ready && !hc->unhealthy) {
        ehci_list_remove(hc, slot);
        if (ehci_wait_uframes(hc, 16) != esuccess) {
            kprint("[EHCI]:  Frame index stalled while stopping endpoint.\n");
            hc->unhealthy = 1;
            hc->ready = 0;
            if (ehci_hw_halt(hc) != esuccess) {
                kprint("[EHCI]:  Controller did not halt; retaining endpoint DMA.\n");
                rc = -ehalted;
                goto out;
            }
        }
    } else if (ehci_hw_halt(hc) != esuccess) {
        kprint("[EHCI]:  Controller did not halt; retaining endpoint DMA.\n");
        rc = -ehalted;
        goto out;
    }
    if (ehci_wait_irq_idle(hc) != esuccess) {
        kprint("[EHCI]:  IRQ handler still busy; retaining endpoint DMA.\n");
        rc = -ebusy;
        goto out;
    }

    ehci_dma_free(&ep->qh);
    ehci_dma_free(&ep->td);
    ehci_dma_free(&ep->buf);
    ehci_bw_apply(hc, ep->smask, ep->cost, 0);
    ep->callback = NULL;
    ep->context = NULL;
    ep->fail_pending = 0;
    ep->gen = usb_generation_next(ep->gen);
    __sync_synchronize();
    ep->state = USB_EP_FREE;

out:
    __sync_lock_release(&hc->sched_busy);
    return rc;
}

/* ---- Entry ---- */

/*
 * The BIOS may own the controller through the legacy support capability.
 * Returns esuccess only when the OS owns the controller and the SMI
 * sources are verifiably disabled (or no legacy capability exists).
 */
static int ehci_bios_handoff(ehci_ctrl_t *hc, const sqrm_kernel_api_t *api, uint32_t hcc) {
    uint8_t b = hc->dev->bus, d = hc->dev->device, f = hc->dev->function;
    uint32_t eecp = (hcc >> 8) & 0xFFu;
    if (eecp == 0) return esuccess;

    for (int guard = 0; guard < 16; guard++) {
        /* Capability pointers must be dword aligned and outside the
         * standard 64-byte PCI header. */
        if (eecp < 0x40 || eecp > 0xFC || (eecp & 3u)) {
            kprint("[EHCI]:  Invalid extended capability pointer.\n");
            return -egeneral;
        }
        uint32_t cap = api->pci_cfg_read32(b, d, f, (uint8_t)eecp);
        if ((cap & 0xFFu) == 1) {
            /* EHCI 5.1: the OS requests ownership by setting its semaphore
             * bit whether or not firmware currently holds the controller;
             * firmware then clears its own bit if it had it. */
            if (!(cap & (1u << 24))) {
                api->pci_cfg_write32(b, d, f, (uint8_t)eecp,
                                     cap | (1u << 24));
            }
            ehci_deadline_t dl;
            deadline_start(&dl, 1000);
            for (;;) {
                cap = api->pci_cfg_read32(b, d, f, (uint8_t)eecp);
                if ((cap & (1u << 24)) && !(cap & (1u << 16))) break;
                if (deadline_check(&dl)) {
                    if (cap & (1u << 16)) {
                        kprint("[EHCI]:  Firmware did not release the controller.\n");
                        return -etimeout;
                    }
                    kprint("[EHCI]:  OS ownership bit not set after handoff.\n");
                    return -egeneral;
                }
            }
            /* Disable SMI sources and ack pending status. */
            api->pci_cfg_write32(b, d, f, (uint8_t)(eecp + 4), 0xE0000000u);
            uint32_t ctl = api->pci_cfg_read32(b, d, f, (uint8_t)(eecp + 4));
            if (ctl & 0xFFFFu) {
                kprint("[EHCI]:  SMI enable bits could not be cleared.\n");
        return -egeneral;
            }
            return esuccess;
        }
        eecp = (cap >> 8) & 0xFFu;
        if (eecp == 0) return esuccess; /* end of chain: no legacy support */
    }
    kprint("[EHCI]:  Extended capability chain too long.\n");
    return -egeneral;
}

static void ehci_free_core_dma(ehci_ctrl_t *hc) {
    ehci_dma_free(&hc->frame_buf);
    ehci_dma_free(&hc->head_buf);
}

/* ---- Service front ends (controller index -> context) ---- */

static ehci_ctrl_t *ehci_get(int index) {
    return (index >= 0 && index < g_hc_count) ? &g_hcs[index] : NULL;
}

static int api_controller_count(void) { return g_hc_count; }

static int api_send_control(int index, uint8_t address, int speed,
                            uint8_t max_packet, usb_setup_packet_t packet,
                            void *buffer, size_t buffer_len) {
    ehci_ctrl_t *hc = ehci_get(index);
    return hc ? ehci_send_control(hc, address, speed, max_packet, packet,
                       buffer, buffer_len)
              : -enotfound;
}

static int api_get_port_count(int index) {
    ehci_ctrl_t *hc = ehci_get(index);
    return hc ? ehci_get_port_count(hc) : 0;
}

static int api_get_port_connected(int index, int port) {
    ehci_ctrl_t *hc = ehci_get(index);
    return hc ? ehci_get_port_connected(hc, port) : pdisconnected;
}

static int api_get_port_speed(int index, int port) {
    ehci_ctrl_t *hc = ehci_get(index);
    return hc ? ehci_get_port_speed(port) : 0;
}

static int api_enable_port(int index, int port) {
    ehci_ctrl_t *hc = ehci_get(index);
    return hc ? ehci_enable_port(hc, port) : -enotfound;
}

static int api_interrupt_in_start(int index, uint8_t address, int speed,
                                  uint8_t endpoint, uint8_t max_packet,
                                  uint8_t interval, ehci_interrupt_callback_t callback,
                                  void *context, uint32_t *handle) {
    ehci_ctrl_t *hc = ehci_get(index);
    return hc ? ehci_interrupt_in_start(hc, address, speed, endpoint, max_packet,
                        interval, callback, context, handle)
              : -enotfound;
}

static int api_interrupt_in_stop(int index, uint32_t handle) {
    ehci_ctrl_t *hc = ehci_get(index);
    return hc ? ehci_interrupt_in_stop(hc, handle) : -enotfound;
}

static int api_interrupt_in_bind_port(int index, uint32_t handle,
                                      uint8_t port) {
    ehci_ctrl_t *hc = ehci_get(index);
    return hc ? ehci_interrupt_in_bind_port(hc, handle, port) : -enotfound;
}

/* Brings up the controller in hc->dev. */
static int ehci_init_controller(ehci_ctrl_t *hc, const sqrm_kernel_api_t *api) {
    if (hc->dev->bar_type[0] != 0 || !(hc->dev->bar[0] & ~0xFu)) {
        kprint("[EHCI]:  BAR0 is not memory space?!\n");
        return -ebarnotio;
    }
    api->pci_enable_memory_space(hc->dev);
    api->pci_enable_bus_mastering(hc->dev);
    uint32_t pci_cmd = api->pci_cfg_read32(hc->dev->bus, hc->dev->device,
                                           hc->dev->function, 0x04) & 0xFFFFu;
    if ((pci_cmd & 0x6u) != 0x6u) {
        kprint("[EHCI]:  PCI memory space/bus mastering not enabled.\n");
        return -egeneral;
    }

    hc->cap = (volatile uint32_t *)api->ioremap(
        (uint64_t)(hc->dev->bar[0] & ~0xFu), 0x1000);
    if (!hc->cap) {
        kprint("[EHCI]:  ioremap failed.\n");
        return -egeneral;
    }
    uint32_t cap0 = hc->cap[0];
    uint32_t hcs = hc->cap[1];
    uint32_t hcc = hc->cap[2];
    uint32_t caplength = cap0 & 0xFFu;
    if (cap0 == 0xFFFFFFFFu || caplength < 0x10 || (caplength & 3u)) {
        kprint("[EHCI]:  Bad CAPLENGTH.\n");
        hc->cap = NULL;
        return -egeneral;
    }
    hc->op = (volatile uint32_t *)((volatile uint8_t *)hc->cap + caplength);
    hc->ports = (int)(hcs & 0xFu);
    hc->companions = (int)((hcs >> 12) & 0xFu);
    if (hc->ports == 0) {
        kprint("[EHCI]:  Controller reports no root ports.\n");
        hc->cap = NULL;
        hc->op = NULL;
        return -egeneral;
    }
    if (hc->ports > EHCI_MAX_PORTS) hc->ports = EHCI_MAX_PORTS;

    int rc = esuccess;

    if (ehci_dma_alloc(&hc->frame_buf, EHCI_FRAME_LIST_ENTRIES * 4, 4096) ||
        ehci_dma_alloc(&hc->head_buf, sizeof(ehci_qh_t), 32)) {
        kprint("[EHCI]:  DMA allocation failed.\n");
        rc = -eallocfail;
        goto fail_dma;
    }
    /* The frame list base must be 4 KiB aligned. */
    if (hc->frame_buf.phys & 0xFFFu) {
        kprint("[EHCI]:  Frame list is not 4 KiB aligned.\n");
        rc = -eallocfail;
        goto fail_dma;
    }
    uint32_t *frames = (uint32_t *)hc->frame_buf.virt;
    for (int i = 0; i < EHCI_FRAME_LIST_ENTRIES; i++) frames[i] = LINK_T;

    /* Head of the async ring: self-linked, halted, never executes. */
    ehci_qh_t *head = (ehci_qh_t *)hc->head_buf.virt;
    head->horiz = (uint32_t)hc->head_buf.phys | LINK_TYPE_QH;
    head->chars = QH_HEAD | QH_EPS_HS | QH_MPS(64);
    head->caps = QH_MULT1;
    head->overlay.next = LINK_T;
    head->overlay.alt = LINK_T;
    head->overlay.token = TOK_HALTED;

    /* Firmware must release the HC before we touch its schedules. Our
     * lists are not yet programmed, so freeing them here is safe. */
    rc = ehci_bios_handoff(hc, api, hcc);
    if (rc != esuccess) goto fail_dma;

    wr(hc, USBINTR, 0);
    wr(hc, USBCMD, rd(hc, USBCMD) & ~CMD_RS);
    if (wait_reg(hc, USBSTS, STS_HALTED, STS_HALTED, 20) != esuccess) {
        kprint("[EHCI]:  Controller did not halt.\n");
        rc = -etimeout;
        goto fail_dma;
    }
    wr(hc, USBCMD, CMD_HCRESET);
    if (wait_reg(hc, USBCMD, CMD_HCRESET, 0, 250) != esuccess) {
        kprint("[EHCI]:  HCRESET timed out.\n");
        rc = -etimeout;
        goto fail_dma;
    }

    if (hcc & 1u) wr(hc, CTRLDSSEGMENT, 0);
    wr(hc, PERIODICLISTBASE, (uint32_t)hc->frame_buf.phys);
    wr(hc, ASYNCLISTADDR, (uint32_t)hc->head_buf.phys);
    wr(hc, USBSTS, 0x3Fu);
    (void)rd(hc, USBSTS);

    /* Handler must be installed before the controller may interrupt. */
    if (hc->dev->interrupt_line < 16 &&
        api->register_shared_irq(hc->dev->interrupt_line, ehci_irq, 0x3u) == 0) {
        hc->irq_ok = 1;
    } else {
        kprint("[EHCI]:  IRQ registration failed; interrupt endpoints disabled.\n");
    }
    hc->ready = 1;
    if (hc->irq_ok) {
        wr(hc, USBSTS, 0x3Fu);
        (void)rd(hc, USBSTS);
        wr(hc, USBINTR, STS_USBINT | STS_USBERRINT | STS_HSE | STS_PCD);
        (void)rd(hc, USBINTR);
    }

    wr(hc, USBCMD, CMD_ITC8 | CMD_ASE | CMD_PSE | CMD_RS);
    (void)rd(hc, USBCMD);
    if (wait_reg(hc, USBSTS, STS_HALTED, 0, 20) != esuccess ||
        wait_reg(hc, USBSTS, STS_ASS | STS_PSS, STS_ASS | STS_PSS, 20) !=
            esuccess) {
        kprint("[EHCI]:  Controller did not start.\n");
        rc = -etimeout;
        goto fail_hw;
    }

    /* Route all ports to EHCI; non-high-speed ports are released below. */
    wr(hc, CONFIGFLAG, 1);
    (void)rd(hc, CONFIGFLAG);
    for (int p = 0; p < hc->ports; p++) ps_update(hc, p, PS_PP, 0);
    if (wait_ms(100) != esuccess) { /* power-good and connect debounce */
        kprint("[EHCI]:  Timer stalled during port power-up.\n");
        rc = -etimeout;
        goto fail_hw;
    }

    for (int p = 0; p < hc->ports; p++) ehci_port_probe(hc, p);

    return esuccess;

fail_hw:
    /* The shared IRQ line cannot be unregistered; hc->ready gates the
     * handler so it stays inert once the HC and DMA are torn down. */
    hc->ready = 0;
    wr(hc, CONFIGFLAG, 0); /* give any claimed ports back to the companions */
    if (ehci_hw_halt(hc) != esuccess) {
        kprint("[EHCI]:  Controller did not halt; retaining DMA.\n");
        return rc;
    }
fail_dma:
    ehci_free_core_dma(hc);
    hc->cap = NULL;
    hc->op = NULL;
        return rc;
}

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || !api->pci_get_device_count || !api->pci_get_device ||
        !api->pci_enable_memory_space || !api->pci_enable_bus_mastering ||
        !api->pci_cfg_read32 || !api->pci_cfg_write32 ||
        !api->ioremap || !api->dma_alloc || !api->dma_free ||
        !api->sqrm_service_register || !api->get_system_ticks ||
        !api->ticks_to_ms || !api->kmalloc || !api->register_shared_irq) {
        return -egeneral;
    }

    g_api = api;
    kprint("[EHCI]:  Start.\n");

    /* Every matching PCI function gets a slot. */
    int max = api->pci_get_device_count();
    int found = 0;
    for (int i = 0; i < max; i++) {
        pci_device_t *d = api->pci_get_device(i);
        if (d && d->class_code == 0x0C && d->subclass == 0x03 &&
            d->prog_if == 0x20) {
            found++;
        }
    }
    if (!found) {
        kprint("[EHCI]:  No EHCI controller found.\n");
        return -enotfound;
    }
    g_hcs = (ehci_ctrl_t *)api->kmalloc((size_t)found * sizeof(*g_hcs));
    if (!g_hcs) {
        kprint("[EHCI]:  Out of memory.\n");
        return -eallocfail;
    }
    {
        volatile uint8_t *bytes = (volatile uint8_t *)g_hcs;
        for (size_t i = 0; i < (size_t)found * sizeof(*g_hcs); i++) bytes[i] = 0;
    }
    g_hc_slots = found;
    __sync_synchronize();

    /* A controller that fails is skipped; its slot goes to the next one. */
    int last_error = -enotfound;
    for (int i = 0; i < max && g_hc_count < g_hc_slots; i++) {
        pci_device_t *d = api->pci_get_device(i);
        if (!d || d->class_code != 0x0C || d->subclass != 0x03 ||
            d->prog_if != 0x20) {
            continue;
        }
        ehci_ctrl_t *hc = &g_hcs[g_hc_count];
        {
            volatile uint8_t *bytes = (volatile uint8_t *)hc;
            for (size_t b = 0; b < sizeof(*hc); b++) bytes[b] = 0;
        }
        hc->dev = d;
        kprint("[EHCI]:  Found EHCI controller.\n");
        int rc = ehci_init_controller(hc, api);
        if (rc == esuccess) {
            g_hc_count++;
        } else {
            last_error = rc;
            kprint("[EHCI]:  Controller failed to initialize; skipped.\n");
        }
    }
    if (!g_hc_count) return last_error;

    static ehci_hc_api_t service_api;
    service_api.controller_count = api_controller_count;
    service_api.send_control = api_send_control;
    service_api.get_port_count = api_get_port_count;
    service_api.get_port_connected = api_get_port_connected;
    service_api.get_port_speed = api_get_port_speed;
    service_api.enable_port = api_enable_port;
    service_api.interrupt_in_start = api_interrupt_in_start;

    if (api->sqrm_service_register("ehci_hc", &service_api,
                                   sizeof(service_api)) != 0) {
        kprint("[EHCI]:  Could not publish host controller service.\n");
        for (int i = 0; i < g_hc_count; i++) {
            g_hcs[i].ready = 0;
            wr(&g_hcs[i], CONFIGFLAG, 0); /* ports back to companions */
            (void)ehci_hw_halt(&g_hcs[i]);
        }
        return -egeneral;
    }

    /* Optional endpoint-lifecycle service; USBMaster works without it. */
    static usb_hc_endpoint_api_t ep_api;
    ep_api.interrupt_in_stop = api_interrupt_in_stop;
    ep_api.interrupt_in_bind_port = api_interrupt_in_bind_port;
    if (api->sqrm_service_register("ehci_hc_ep", &ep_api,
                                   sizeof(ep_api)) != 0) {
        kprint("[EHCI]:  Endpoint lifecycle service not published.\n");
    }
    kprint("[EHCI]:  Ready.\n");
    return esuccess;
}
