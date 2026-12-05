#include "moduos/kernel/sqrm.h"
#include <stdint.h>
#include <stddef.h>

#include "usbmaster/usbmaster_hc_api.h"
#include "usbmaster/usb_types.h"
#include "usbmaster/usb_ep_lifecycle.h"

/*
 * UHCI (USB 1.1, I/O-port) host controller driver.
 *
 * Schedule layout: interrupt endpoints are kept in one list sorted by
 * period (descending). Frame N starts at the first endpoint whose period
 * divides N and walks the rest of the list, which ends at the permanent
 * control QH. Periods are powers of two <= 128, so the pattern is stable
 * across the 1024-entry frame-list wraparound, and control and interrupt
 * transfers coexist without the frame list ever being overwritten by a
 * control transfer.
 *
 * Endpoints have generation-protected handles and can be stopped
 * ("uuhci_hc_ep" service); stopping unlinks the QH, waits for the frame
 * counter to advance, and only then frees the DMA memory.
 *
 * Known limitations: every endpoint is polled in phase 0 of its period
 * (no phase spreading), the bandwidth check is a conservative estimate,
 * and report callbacks still execute in IRQ context (see
 * usb_ep_lifecycle.h) because the SDK has no deferred-work facility.
 */

/* Globals */
static const sqrm_kernel_api_t *g_api;
static pci_device_t *g_uhci_dev;
static uint16_t g_uhci_io_base;
static uint32_t *g_frame_list;
static int g_uhci_ports;

/* kprint */
static void kprint(const char *string) {
    g_api->com_write_string(0x3F8, string);
}

SQRM_DEFINE_MODULE_V2(SQRM_TYPE_USB, "uuhci", 1, 0, 0, NULL);

/* Structs */
typedef struct __attribute__((packed)) {
    uint32_t ptrHorizontal;
    uint32_t ptrVertical;
} uhci_qh_t;

typedef struct __attribute__((packed)) {
    uint32_t nextDescriptor;
    uint32_t Status;
    uint32_t packetHeader;
    uint32_t bufAddress;
    uint32_t sysuse[4];
} uhci_td_t;

typedef struct {
    volatile int state;          /* USB_EP_* */
    uint16_t gen;
    volatile int fail_pending;   /* failure notice not yet delivered */
    uint8_t period;              /* frames, power of two */
    uint16_t cost;               /* estimated FS byte-times per poll */
    uint8_t device_address;
    uint8_t endpoint;
    uint8_t max_packet;
    uint8_t interval;
    uint8_t data_toggle;
    unsigned errors;
    int low_speed;
    dma_buffer_t qh;
    dma_buffer_t td;
    dma_buffer_t buffer;
    uuhci_interrupt_callback_t callback;
    void *context;
} uhci_interrupt_endpoint_t;

/* I/O Registers */
#define USBCMD   0x00
#define USBSTS   0x02
#define USBINTR  0x04
#define FRNUM    0x06
#define FRBASEADD 0x08
#define SOFMOD 0x0C
#define PORTSC1 0x10
#define PORTSC2 0x12

/* USBSTS */
#define UHCI_STS_HSE    (1u << 3)
#define UHCI_STS_HCPE   (1u << 4)
#define UHCI_STS_HALTED (1u << 5)

/* Link pointers */
#define UHCI_LINK_T     1u
#define UHCI_LINK_QH    (1u << 1)
#define UHCI_LINK_DEPTH (1u << 2)

/* TD status/control */
#define UHCI_TD_ACTIVE (1u << 23)
#define UHCI_TD_IOC    (1u << 24)
#define UHCI_TD_LS     (1u << 26)
#define UHCI_TD_CERR3  (3u << 27)
#define UHCI_TD_SPD    (1u << 29)
/* Stalled | DataBufErr | Babble | CRC/Timeout | BitStuff. NAK (bit 19) is
 * not an error: a NAKed TD stays active and is retried. */
#define UHCI_TD_ERRORS 0x00760000u

/* MISC */
#define UHCI_MAX_PORTS 2
#define UHCI_MAX_CONTROL_BYTES 1024
#define UHCI_MAX_INTERRUPT_ENDPOINTS 8
#define UHCI_EP_MAX_ERRORS 32
#define UHCI_MIN_CONTROL_PACKET 8
#define UHCI_BW_LIMIT 1000u /* FS byte-times/frame for interrupt traffic */

static uhci_interrupt_endpoint_t
    g_interrupt_endpoints[UHCI_MAX_INTERRUPT_ENDPOINTS];
static int g_order[UHCI_MAX_INTERRUPT_ENDPOINTS]; /* slots, period desc */
static int g_order_n;
static uint32_t g_bw_used;              /* sum of endpoint costs */
static usb_rq_t g_rq;                   /* completed reports */
static volatile int g_sched_busy;       /* serializes start/stop */
static volatile int g_in_drain;         /* callbacks are running */
static volatile int g_irq_active;       /* IRQ handler is inside its body */
static int g_irq_ok;
static volatile int g_ready;            /* IRQ handler/API may touch hardware */
static volatile int g_unhealthy;        /* fail-stop: no new transfers */
static volatile int g_ctl_busy;         /* serializes the control QH */
static dma_buffer_t g_frame_buf, g_ctl_qh_buf;
static uhci_qh_t *g_ctl_qh;

/* UHCI Helpers */

    /* 16bit I/O */
static void uhci_write16(uint16_t offset, uint16_t value) {
    g_api->outw(g_uhci_io_base + offset, value);
}

static uint16_t uhci_read16(uint16_t offset) {
    return g_api->inw(g_uhci_io_base + offset);
}

static void uhci_memzero(void *dest, size_t len) {
    volatile unsigned char *p = dest;
    while (len--) {
        *p++ = 0;
    }
}

static int uhci_dma_alloc(dma_buffer_t *buffer, size_t size, size_t alignment) {
    buffer->virt = NULL;
    buffer->phys = 0;
    buffer->size = 0;
    int result = g_api->dma_alloc(buffer, size, alignment);
    if (result != esuccess) {
        buffer->virt = NULL;
        buffer->phys = 0;
        buffer->size = 0;
        return result;
    }
    /* UHCI descriptors and frame-list pointers are limited to 32-bit DMA. */
    if (!buffer->virt || !size || buffer->phys > UINT32_MAX ||
        buffer->phys > UINT32_MAX - (size - 1)) {
        if (buffer->virt) {
            g_api->dma_free(buffer);
        }
        buffer->virt = NULL;
        buffer->phys = 0;
        buffer->size = 0;
        return -eallocfail;
    }
    uhci_memzero(buffer->virt, size);
    return esuccess;
}

static void uhci_dma_free(dma_buffer_t *buffer) {
    if (buffer->virt) {
        g_api->dma_free(buffer);
    }
    buffer->virt = NULL;
    buffer->phys = 0;
    buffer->size = 0;
}

    /* 32bit I/O */
static void uhci_write32(uint16_t offset, uint32_t value) {
    g_api->outl(g_uhci_io_base + offset, value);
}

static uint32_t uhci_read32(uint16_t offset) {
    return g_api->inl(g_uhci_io_base + offset);
}

    /* timing */

/*
 * Waits are bounded twice: by elapsed time and by a spin count. The spin
 * count only exists to terminate if the system timer stops advancing.
 */
#define UHCI_SPINS_PER_MS 1000000ULL

typedef struct {
    uint64_t start, limit_ms, spins, max_spins;
} uhci_deadline_t;

static uint64_t uhci_now_ms(void) {
    return g_api->ticks_to_ms(g_api->get_system_ticks());
}

static void uhci_deadline_start(uhci_deadline_t *d, uint64_t ms) {
    d->start = uhci_now_ms();
    d->limit_ms = ms;
    d->spins = 0;
    d->max_spins = (ms + 1) * UHCI_SPINS_PER_MS;
}

/* 0 = still running, 1 = time elapsed, 2 = spin bound hit (timer stalled) */
static int uhci_deadline_check(uhci_deadline_t *d) {
    if (uhci_now_ms() - d->start >= d->limit_ms) {
        return 1;
    }
    if (++d->spins >= d->max_spins) {
        return 2;
    }
    return 0;
}

static int uhci_wait_ms(uint64_t ms) {
    uhci_deadline_t d;
    int r;
    uhci_deadline_start(&d, ms);
    while ((r = uhci_deadline_check(&d)) == 0) { }
    return r == 1 ? esuccess : -etimeout;
}

/* Poll a 16-bit register until (reg & mask) == value. */
static int uhci_wait_reg16(uint16_t reg, uint16_t mask, uint16_t value,
                           uint64_t ms) {
    uhci_deadline_t d;
    uhci_deadline_start(&d, ms);
    for (;;) {
        if ((uhci_read16(reg) & mask) == value) {
            return esuccess;
        }
        if (uhci_deadline_check(&d)) {
            return -etimeout;
        }
    }
}

/* Waits until the frame counter has advanced by at least `frames`. */
static int uhci_wait_frames(unsigned frames) {
    uhci_deadline_t d;
    uhci_deadline_start(&d, frames + 5u);
    uint16_t last = uhci_read16(FRNUM) & 0x7FFu;
    unsigned seen = 0;
    for (;;) {
        uint16_t now = uhci_read16(FRNUM) & 0x7FFu;
        if (now != last) {
            seen += (unsigned)((now - last) & 0x7FFu);
            last = now;
            if (seen >= frames) {
                return esuccess;
            }
        }
        if (uhci_deadline_check(&d)) {
            return -etimeout;
        }
    }
}

static void *memcpy(void *dest, const void *src, size_t len) {
    const unsigned char *s = src;
    unsigned char *d = dest;
    while (len--) {
        *d++ = *s++;
    }
    return dest;
}

/* Stops the controller; once HCHalted reads set it no longer touches DMA. */
static int uhci_hw_halt(void) {
    uhci_write16(USBINTR, 0);
    uhci_write16(USBCMD, 0);
    (void)uhci_read16(USBCMD);
    return uhci_wait_reg16(USBSTS, UHCI_STS_HALTED, UHCI_STS_HALTED, 20);
}

/* TD status -> driver error code. */
static int uhci_td_error(uint32_t status) {
    if (!(status & UHCI_TD_ERRORS)) {
        return esuccess;
    }
    if (status & (1u << 22)) return -estall;
    if (status & (1u << 20)) return -ebabble;
    if (status & (1u << 21)) return -edatabuf;
    if (status & (1u << 18)) return -etimeout;  /* CRC / time-out */
    return -exfererr;                           /* bit stuffing */
}

static size_t uhci_td_actlen(uint32_t status) {
    uint32_t field = status & 0x7FFu;
    return field == 0x7FFu ? 0 : (size_t)field + 1u;
}

/* ---- Schedule ---- */

static uint32_t uhci_control_qh_link(void) {
    return (uint32_t)g_ctl_qh_buf.phys | UHCI_LINK_QH;
}

static uint32_t uhci_ep_link(int slot) {
    return (uint32_t)g_interrupt_endpoints[slot].qh.phys | UHCI_LINK_QH;
}

/* Conservative cost of one poll in full-speed byte times; low speed is
 * eight times slower on the wire. */
static uint16_t uhci_ep_cost(uint8_t max_packet, int low_speed) {
    uint32_t cost = 13u + max_packet;
    if (low_speed) {
        cost *= 8u;
    }
    return (uint16_t)cost;
}

static int uhci_ep_precedes(int a, int b) {
    const uhci_interrupt_endpoint_t *ea = &g_interrupt_endpoints[a];
    const uhci_interrupt_endpoint_t *eb = &g_interrupt_endpoints[b];
    if (ea->period != eb->period) {
        return ea->period > eb->period;
    }
    return a < b;
}

/*
 * Frame N points at the first endpoint whose period divides N. Every
 * later list entry has a smaller power-of-two period and therefore also
 * divides N, so the rest of the list can be followed unconditionally.
 * Each store is a single aligned 32-bit write, so the controller sees
 * either the old or the new (equally valid) chain.
 */
static void uhci_refresh_frames(void) {
    for (int frame = 0; frame < 1024; frame++) {
        uint32_t link = uhci_control_qh_link();
        for (int i = 0; i < g_order_n; i++) {
            const uhci_interrupt_endpoint_t *ep =
                &g_interrupt_endpoints[g_order[i]];
            if ((frame % ep->period) == 0) {
                link = uhci_ep_link(g_order[i]);
                break;
            }
        }
        g_frame_list[frame] = link;
    }
    __sync_synchronize();
}

/* The new QH is fully linked to its successor before it is reachable. */
static void uhci_list_insert(int slot) {
    int pos = 0;
    while (pos < g_order_n && uhci_ep_precedes(g_order[pos], slot)) {
        pos++;
    }
    uhci_qh_t *qh = (uhci_qh_t *)g_interrupt_endpoints[slot].qh.virt;
    qh->ptrHorizontal = pos < g_order_n ? uhci_ep_link(g_order[pos])
                                        : uhci_control_qh_link();
    __sync_synchronize();
    for (int i = g_order_n; i > pos; i--) {
        g_order[i] = g_order[i - 1];
    }
    g_order[pos] = slot;
    g_order_n++;
    if (pos > 0) {
        uhci_qh_t *pred = (uhci_qh_t *)
            g_interrupt_endpoints[g_order[pos - 1]].qh.virt;
        pred->ptrHorizontal = uhci_ep_link(slot);
    }
    __sync_synchronize();
    uhci_refresh_frames();
}

/* The removed QH keeps its own forward link so a controller that is
 * already inside it can still finish the walk. */
static void uhci_list_remove(int slot) {
    int pos = -1;
    for (int i = 0; i < g_order_n; i++) {
        if (g_order[i] == slot) {
            pos = i;
            break;
        }
    }
    if (pos < 0) {
        return;
    }
    uhci_qh_t *qh = (uhci_qh_t *)g_interrupt_endpoints[slot].qh.virt;
    if (pos > 0) {
        uhci_qh_t *pred = (uhci_qh_t *)
            g_interrupt_endpoints[g_order[pos - 1]].qh.virt;
        pred->ptrHorizontal = qh->ptrHorizontal;
    }
    for (int i = pos; i < g_order_n - 1; i++) {
        g_order[i] = g_order[i + 1];
    }
    g_order_n--;
    __sync_synchronize();
    uhci_refresh_frames();
}

/* UHCI Functions */

/*
 * Runs in the IRQ handler after the hardware status was acknowledged.
 * Each completed report is copied into the bounded queue BEFORE the TD is
 * re-armed (the device may overwrite the buffer afterwards); delivery to
 * the client happens in uhci_drain_reports().
 */
static void uhci_interrupt_dispatch(void) {
    for (int index = 0; index < UHCI_MAX_INTERRUPT_ENDPOINTS; index++) {
        uhci_interrupt_endpoint_t *endpoint =
            &g_interrupt_endpoints[index];
        if (endpoint->state != USB_EP_ACTIVE) {
            continue;
        }

        uhci_td_t *td = (uhci_td_t *)endpoint->td.virt;
        uint32_t status = td->Status;
        if (status & UHCI_TD_ACTIVE) {
            continue;
        }
        size_t report_length = uhci_td_actlen(status);
        int report_valid = !(status & UHCI_TD_ERRORS) &&
                           report_length <= endpoint->max_packet;
        if (report_valid) {
            endpoint->data_toggle ^= 1u;
            endpoint->errors = 0;
        } else if (++endpoint->errors >= UHCI_EP_MAX_ERRORS) {
            /* Persistent failure (typically a removed device): stop
             * polling instead of re-arming forever. The QH stays linked
             * with an inactive TD (the controller skips it); DMA is kept
             * until the endpoint is stopped. */
            endpoint->fail_pending = 1;
            __sync_synchronize();
            endpoint->state = USB_EP_FAILED;
            kprint("[UHCI]:  Interrupt endpoint disabled after repeated errors.\n");
            continue;
        }
        if (report_valid && report_length) {
            (void)usb_rq_push(&g_rq,
                              usb_handle_make(endpoint->gen, (unsigned)index),
                              (const uint8_t *)endpoint->buffer.virt,
                              (uint32_t)report_length);
        }

        td->packetHeader = 0x69u |
            ((uint32_t)endpoint->device_address << 8) |
            ((uint32_t)endpoint->endpoint << 15) |
            ((uint32_t)endpoint->data_toggle << 19) |
            ((uint32_t)(endpoint->max_packet - 1u) << 21);
        td->Status = UHCI_TD_ACTIVE | UHCI_TD_IOC | UHCI_TD_CERR3 |
                     (endpoint->low_speed ? UHCI_TD_LS : 0);

        uhci_qh_t *qh = (uhci_qh_t *)endpoint->qh.virt;
        qh->ptrVertical = (uint32_t)endpoint->td.phys;
    }
}

/*
 * Delivers queued reports. No controller state is held, and every entry
 * is revalidated against the endpoint generation so a report for a
 * stopped (and possibly reused) slot is discarded, not delivered.
 */
static void uhci_drain_reports(void) {
    if (__sync_lock_test_and_set(&g_in_drain, 1)) {
        return;
    }
    usb_rq_entry_t entry;
    while (usb_rq_pop(&g_rq, &entry)) {
        int slot = usb_handle_slot(entry.handle,
                                   UHCI_MAX_INTERRUPT_ENDPOINTS);
        if (slot < 0) {
            continue;
        }
        uhci_interrupt_endpoint_t *endpoint = &g_interrupt_endpoints[slot];
        if (endpoint->gen != usb_handle_generation(entry.handle) ||
            (endpoint->state != USB_EP_ACTIVE &&
             endpoint->state != USB_EP_FAILED) ||
            !endpoint->callback) {
            continue;
        }
        endpoint->callback(endpoint->context, entry.data,
                           (size_t)entry.length);
    }
    for (int slot = 0; slot < UHCI_MAX_INTERRUPT_ENDPOINTS; slot++) {
        uhci_interrupt_endpoint_t *endpoint = &g_interrupt_endpoints[slot];
        if (endpoint->state == USB_EP_FAILED && endpoint->fail_pending) {
            endpoint->fail_pending = 0;
            if (endpoint->callback) {
                endpoint->callback(endpoint->context, NULL, 0);
            }
        }
    }
    __sync_lock_release(&g_in_drain);
}

static int uhci_irq(void) {
    if (!g_ready) {
        return -1;
    }
    __sync_fetch_and_add(&g_irq_active, 1);
    uint16_t status = uhci_read16(USBSTS);

    /* Shared IRQs may have come from another device. */
    if (status == 0xFFFF || (status & 0x001F) == 0) {
        __sync_fetch_and_sub(&g_irq_active, 1);
        return -1;
    }
    uhci_write16(USBSTS, status & 0x001F);
    if (status & (UHCI_STS_HSE | UHCI_STS_HCPE)) {
        g_unhealthy = 1;
        kprint("[UHCI]:  Host controller error; marked unhealthy.\n");
    }
    if (status & ((1u << 0) | (1u << 1))) {
        uhci_interrupt_dispatch();
        uhci_drain_reports();
    }
    __sync_fetch_and_sub(&g_irq_active, 1);
    return 0;
}

/* UHCI has no port-change interrupt, so a removed device is only noticed
 * through transfer errors (see UHCI_EP_MAX_ERRORS). */
static int uhci_interrupt_in_bind_port(uint32_t handle, uint8_t port) {
    (void)handle;
    (void)port;
    return -eunsupported;
}

/* Waits until no CPU is inside the IRQ handler or a client callback. */
static int uhci_wait_irq_idle(void) {
    uhci_deadline_t d;
    uhci_deadline_start(&d, 10);
    while (g_irq_active || g_in_drain) {
        if (uhci_deadline_check(&d)) {
            return -etimeout;
        }
    }
    return esuccess;
}

static int uhci_interrupt_in_start(
    uint8_t device_address, int low_speed, uint8_t endpoint_number,
    uint8_t max_packet, uint8_t interval,
    uuhci_interrupt_callback_t callback, void *context, uint32_t *handle) {
    if (!g_ready || g_unhealthy) {
        return -ehalted;
    }
    if (!g_frame_list || !g_irq_ok || !callback || !handle ||
        device_address > 127 || !endpoint_number || endpoint_number > 15 ||
        !max_packet || max_packet > 64 || max_packet > USB_RQ_REPORT_MAX ||
        !interval || (low_speed && max_packet > 8)) {
        return -egeneral;
    }
    if (__sync_lock_test_and_set(&g_sched_busy, 1)) {
        return -ebusy;
    }

    int rc = esuccess;
    uint8_t period = (uint8_t)usb_period_floor_pow2(interval, 128);
    uint16_t cost = uhci_ep_cost(max_packet, low_speed);
    int slot = -1;
    for (int i = 0; i < UHCI_MAX_INTERRUPT_ENDPOINTS; i++) {
        if (g_interrupt_endpoints[i].state == USB_EP_FREE) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        rc = -eallocfail;
        goto out;
    }
    /* Frame 0 is polled by every endpoint, so it is the worst case. */
    if (g_bw_used + cost > UHCI_BW_LIMIT) {
        kprint("[UHCI]:  Periodic bandwidth limit reached.\n");
        rc = -eallocfail;
        goto out;
    }

    uhci_interrupt_endpoint_t *endpoint = &g_interrupt_endpoints[slot];
    if (uhci_dma_alloc(&endpoint->qh, sizeof(uhci_qh_t), 16) != esuccess ||
        uhci_dma_alloc(&endpoint->td, sizeof(uhci_td_t), 16) != esuccess ||
        uhci_dma_alloc(&endpoint->buffer, max_packet, 16) != esuccess) {
        uhci_dma_free(&endpoint->qh);
        uhci_dma_free(&endpoint->td);
        uhci_dma_free(&endpoint->buffer);
        rc = -eallocfail;
        goto out;
    }

    endpoint->device_address = device_address;
    endpoint->endpoint = endpoint_number;
    endpoint->max_packet = max_packet;
    endpoint->interval = interval;
    endpoint->period = period;
    endpoint->cost = cost;
    endpoint->data_toggle = 0;
    endpoint->errors = 0;
    endpoint->fail_pending = 0;
    endpoint->low_speed = low_speed != 0;
    endpoint->callback = callback;
    endpoint->context = context;
    if (!endpoint->gen) {
        endpoint->gen = 1;
    }

    uhci_td_t *td = (uhci_td_t *)endpoint->td.virt;
    td->nextDescriptor = UHCI_LINK_T;
    td->bufAddress = (uint32_t)endpoint->buffer.phys;
    td->packetHeader = 0x69u | ((uint32_t)device_address << 8) |
                       ((uint32_t)endpoint_number << 15) |
                       ((uint32_t)(max_packet - 1u) << 21);
    td->Status = UHCI_TD_ACTIVE | UHCI_TD_IOC | UHCI_TD_CERR3 |
                 (endpoint->low_speed ? UHCI_TD_LS : 0);

    uhci_qh_t *qh = (uhci_qh_t *)endpoint->qh.virt;
    qh->ptrVertical = (uint32_t)endpoint->td.phys;
    __sync_synchronize();

    /* Publish the slot to the IRQ path only once it is fully built, then
     * make it reachable from the schedule. */
    g_bw_used += cost;
    endpoint->state = USB_EP_ACTIVE;
    uhci_list_insert(slot);
    *handle = usb_handle_make(endpoint->gen, (unsigned)slot);

out:
    __sync_lock_release(&g_sched_busy);
    return rc;
}

/*
 * Stops an interrupt endpoint: unlink, prove the controller has moved
 * past it, then free. If that cannot be proven the controller is halted;
 * if even that fails the DMA is retained and the slot is never reused.
 * Must not be called from a report callback.
 */
static int uhci_interrupt_in_stop(uint32_t handle) {
    if (g_in_drain) {
        return -ebusy;
    }
    int slot = usb_handle_slot(handle, UHCI_MAX_INTERRUPT_ENDPOINTS);
    if (slot < 0) {
        return -enotfound;
    }
    if (__sync_lock_test_and_set(&g_sched_busy, 1)) {
        return -ebusy;
    }

    int rc = esuccess;
    uhci_interrupt_endpoint_t *endpoint = &g_interrupt_endpoints[slot];
    if (endpoint->gen != usb_handle_generation(handle) ||
        (endpoint->state != USB_EP_ACTIVE &&
         endpoint->state != USB_EP_FAILED)) {
        rc = -enotfound;
        goto out;
    }

    endpoint->state = USB_EP_STOPPING; /* IRQ path now ignores it */
    __sync_synchronize();

    if (g_ready && !g_unhealthy) {
        uhci_list_remove(slot);
        if (uhci_wait_frames(3) != esuccess) {
            kprint("[UHCI]:  Frame counter stalled while stopping endpoint.\n");
            g_unhealthy = 1;
            g_ready = 0;
            if (uhci_hw_halt() != esuccess) {
                kprint("[UHCI]:  Controller did not halt; retaining endpoint DMA.\n");
                rc = -ehalted;
                goto out;
            }
        }
    } else if (uhci_hw_halt() != esuccess) {
        /* Controller is in an unknown state: cannot free anything. */
        kprint("[UHCI]:  Controller did not halt; retaining endpoint DMA.\n");
        rc = -ehalted;
        goto out;
    }
    if (uhci_wait_irq_idle() != esuccess) {
        kprint("[UHCI]:  IRQ handler still busy; retaining endpoint DMA.\n");
        rc = -ebusy;
        goto out;
    }

    uhci_dma_free(&endpoint->qh);
    uhci_dma_free(&endpoint->td);
    uhci_dma_free(&endpoint->buffer);
    if (g_bw_used >= endpoint->cost) {
        g_bw_used -= endpoint->cost;
    }
    endpoint->callback = NULL;
    endpoint->context = NULL;
    endpoint->fail_pending = 0;
    endpoint->gen = usb_generation_next(endpoint->gen);
    __sync_synchronize();
    endpoint->state = USB_EP_FREE;

out:
    __sync_lock_release(&g_sched_busy);
    return rc;
}

static int uhci_enable_port(int port) {
    if (port < 0 || port >= g_uhci_ports) {
        return -enotfound;
    }

    uint16_t reg = PORTSC1 + (uint16_t)(port * 2);
    uint16_t portsc = uhci_read16(reg);
    if (portsc == 0xFFFF || !(portsc & 0x0001)) {
        return -enotfound;
    }

    /* UHCI port change bits are write-one-to-clear. */
    uhci_write16(reg, (uint16_t)(0x0200 | (portsc & 0x0002) |
                                 (portsc & 0x0008)));
    if (uhci_wait_ms(50) != esuccess) {
        return -etimeout;
    }
    uhci_write16(reg, (uint16_t)(0x0002 | 0x0008));
    if (uhci_wait_ms(10) != esuccess) {
        return -etimeout;
    }

    portsc = uhci_read16(reg);
    if (portsc == 0xFFFF || !(portsc & 0x0001)) {
        return -enotfound;
    }
    uhci_write16(reg, 0x0004 | 0x0002 | 0x0008);
    (void)uhci_read16(reg);

    /* Poll until Device Enable bit reads back as set */
    if (uhci_wait_reg16(reg, 1u << 2, 1u << 2, 100) != esuccess) {
        kprint("[UHCI]: Device Timeout.\n");
        kprint("[UHCI]:  Is the UHCI Device faulty?\n");
        return -etimeout;
    }
    return esuccess;
}

static int uhci_get_port_low_speed(int port) {
    if (port < 0 || port >= g_uhci_ports) {
        return 0;
    }
    return (uhci_read16(PORTSC1 + (uint16_t)(port * 2)) & (1u << 8)) != 0;
}

#define UHCI_TD_PHYS(base, i) \
    ((uint32_t)(base) + (uint32_t)(i) * (uint32_t)sizeof(uhci_td_t))

/*
 * Control transfer through the permanent control QH.
 * TD pool layout: [0] setup, [1..n] data, [n+1] status. All stages are
 * inspected individually; IN data TDs set SPD so a short packet stops the
 * queue, and software then moves the QH on to the status TD.
 */
static int uhci_control_locked(uint8_t device_address, int low_speed,
                               uint8_t mps, usb_setup_packet_t packet,
                               void *buffer, size_t buffer_len) {
    int result = esuccess;
    int direction_in = (packet.RequestType & USB_DIR_IN) != 0;
    int data_count = (int)((buffer_len + mps - 1) / mps);
    dma_buffer_t pool = {0};
    dma_buffer_t buf = {0};
    int release = 1; /* free DMA on exit; cleared if the HC may still use it */
    int linked = 0;

    if (uhci_dma_alloc(&pool, (size_t)(data_count + 2) * sizeof(uhci_td_t),
                       16) != esuccess ||
        uhci_dma_alloc(&buf, 8 + (buffer_len ? buffer_len : 1), 16) !=
            esuccess) {
        result = -eallocfail;
        goto out;
    }

    uhci_td_t *tds = (uhci_td_t *)pool.virt;
    uint32_t pool_phys = (uint32_t)pool.phys;
    uint32_t buf_phys = (uint32_t)buf.phys;
    uhci_td_t *setup_td = &tds[0];
    uhci_td_t *status_td = &tds[data_count + 1];
    uint32_t base_status = UHCI_TD_ACTIVE | UHCI_TD_CERR3 |
                           (low_speed ? UHCI_TD_LS : 0);

    memcpy(buf.virt, &packet, sizeof(packet));
    if (buffer_len && !direction_in) {
        memcpy((uint8_t *)buf.virt + 8, buffer, buffer_len);
    }

    /* SETUP: always DATA0, 8 bytes. */
    setup_td->bufAddress = buf_phys;
    setup_td->packetHeader = 0x2Du | ((uint32_t)device_address << 8) |
                             (7u << 21);
    setup_td->Status = base_status;
    setup_td->nextDescriptor = UHCI_TD_PHYS(pool_phys, 1) | UHCI_LINK_DEPTH;

    /* DATA: first packet DATA1, then alternating. */
    for (int i = 0; i < data_count; i++) {
        size_t remaining = buffer_len - (size_t)i * mps;
        size_t this_len = remaining > mps ? mps : remaining;
        uint32_t toggle = (i % 2) == 0 ? 1u : 0u;
        uhci_td_t *td = &tds[1 + i];
        td->bufAddress = buf_phys + 8u + (uint32_t)i * mps;
        td->packetHeader = (direction_in ? 0x69u : 0xE1u) |
                           ((uint32_t)device_address << 8) |
                           (toggle << 19) |
                           ((uint32_t)(this_len - 1) << 21);
        td->Status = base_status | (direction_in ? UHCI_TD_SPD : 0);
        td->nextDescriptor = UHCI_TD_PHYS(pool_phys, i + 2) |
                             UHCI_LINK_DEPTH;
    }

    /* STATUS: opposite direction of the data stage (IN when there is none),
     * zero length, always DATA1. */
    uint32_t status_pid = (data_count > 0 && direction_in) ? 0xE1u : 0x69u;
    status_td->bufAddress = 0;
    status_td->packetHeader = status_pid |
                              ((uint32_t)device_address << 8) |
                              (1u << 19) | (0x7FFu << 21);
    status_td->Status = base_status;
    status_td->nextDescriptor = UHCI_LINK_T;

    __sync_synchronize();
    g_ctl_qh->ptrVertical = UHCI_TD_PHYS(pool_phys, 0);
    linked = 1;

    int timed_out = 0;
    int short_fixed = 0;
    uhci_deadline_t dl;
    uhci_deadline_start(&dl, 500);
    for (;;) {
        if (!(status_td->Status & UHCI_TD_ACTIVE)) {
            break;
        }
        int stop = 0;
        uint32_t ss = setup_td->Status;
        if (!(ss & UHCI_TD_ACTIVE) && (ss & UHCI_TD_ERRORS)) {
            stop = 1;
        }
        for (int i = 0; i < data_count && !stop; i++) {
            uint32_t v = tds[1 + i].Status;
            if (v & UHCI_TD_ACTIVE) {
                break;
            }
            if (v & UHCI_TD_ERRORS) {
                stop = 1;
                break;
            }
            if (direction_in && !short_fixed) {
                size_t remaining = buffer_len - (size_t)i * mps;
                size_t expected = remaining > mps ? mps : remaining;
                if (uhci_td_actlen(v) < expected) {
                    /* Short packet: the HC parked the queue on this TD.
                     * Skip the remaining data TDs and run the status stage. */
                    g_ctl_qh->ptrVertical =
                        UHCI_TD_PHYS(pool_phys, data_count + 1);
                    short_fixed = 1;
                    break;
                }
            }
        }
        if (stop || g_unhealthy) {
            break;
        }
        if (uhci_deadline_check(&dl)) {
            kprint("[UHCI]: Transfer TIMEOUT.\n");
            timed_out = 1;
            break;
        }
    }

    /*
     * Detach the TD chain and wait for the HC to cross frame boundaries
     * so it cannot still be executing it. The controller keeps running,
     * so interrupt polling is not disturbed.
     */
    g_ctl_qh->ptrVertical = UHCI_LINK_T;
    __sync_synchronize();
    if (uhci_wait_frames(2) != esuccess) {
        kprint("[UHCI]:  Frame counter stalled; stopping controller.\n");
        g_unhealthy = 1;
        g_ready = 0;
        if (uhci_hw_halt() != esuccess) {
            kprint("[UHCI]:  Controller did not halt; retaining DMA.\n");
            release = 0;
        }
        result = timed_out ? -etimeout : -ehalted;
        goto out;
    }
    linked = 0;

    /* Inspect every stage independently, in transfer order. */
    size_t total = 0;
    if (g_unhealthy) {
        result = -ehalted;
    } else {
        uint32_t v = setup_td->Status;
        if (v & UHCI_TD_ACTIVE) {
            result = -etimeout;
        } else if (v & UHCI_TD_ERRORS) {
            result = uhci_td_error(v);
        }
        for (int i = 0; result == esuccess && i < data_count; i++) {
            size_t remaining = buffer_len - (size_t)i * mps;
            size_t expected = remaining > mps ? mps : remaining;
            v = tds[1 + i].Status;
            if (v & UHCI_TD_ACTIVE) {
                result = -etimeout;
            } else if (v & UHCI_TD_ERRORS) {
                result = uhci_td_error(v);
            } else if (direction_in) {
                size_t act = uhci_td_actlen(v);
                total += act;
                if (act < expected) {
                    break; /* short packet ends the data stage */
                }
            } else {
                total += expected;
            }
        }
        if (result == esuccess) {
            v = status_td->Status;
            if (v & UHCI_TD_ACTIVE) {
                result = -etimeout;
            } else if (v & UHCI_TD_ERRORS) {
                result = uhci_td_error(v);
            }
        }
    }

    if (result == esuccess && buffer_len && direction_in) {
        /* Only bytes the controller actually received are copied. */
        memcpy(buffer, (uint8_t *)buf.virt + 8, total);
        if (total < buffer_len) {
            uhci_memzero((uint8_t *)buffer + total, buffer_len - total);
        }
    }

out:
    (void)linked;
    if (release) {
        uhci_dma_free(&pool);
        uhci_dma_free(&buf);
    }
    return result;
}

static int uhci_send_setup_packet(uint8_t device_address,
                                  int low_speed,
                                  uint8_t endpoint_max_packet,
                                  usb_setup_packet_t packet, void *buffer,
                                  size_t buffer_len) {
    if (device_address > 127 ||
        endpoint_max_packet < UHCI_MIN_CONTROL_PACKET ||
        endpoint_max_packet > 64 ||
        buffer_len > UHCI_MAX_CONTROL_BYTES ||
        (buffer_len && !buffer) ||
        packet.Length != buffer_len) {
        return -egeneral;
    }
    if (!g_ready || g_unhealthy) {
        return -ehalted;
    }
    if (__sync_lock_test_and_set(&g_ctl_busy, 1)) {
        return -ebusy;
    }
    int result = uhci_control_locked(device_address, low_speed,
                                     endpoint_max_packet, packet, buffer,
                                     buffer_len);
    __sync_lock_release(&g_ctl_busy);
    return result;
}

static int uhci_get_port_count(void) {
    return g_uhci_ports;
}

static int uhci_get_port_connected(int port) {
    if (port < 0 || port >= g_uhci_ports) {
        return pdisconnected;
    }
    uint16_t portsc1 = uhci_read16(PORTSC1 + (port * 2));

    if (portsc1 != 0xFFFF && (portsc1 & 0x01)) {
        return pconnected;
    }

    return pdisconnected;
}

/* Entry */
int sqrm_module_init(const sqrm_kernel_api_t *api) {

    if (!api || !api->pci_get_device_count || !api->pci_get_device ||
        !api->pci_enable_io_space || !api->pci_enable_bus_mastering ||
        !api->pci_cfg_read32 || !api->pci_cfg_write32 ||
        !api->inw || !api->inl || !api->outw || !api->outl ||
        !api->dma_alloc || !api->dma_free || !api->sqrm_service_register ||
        !api->get_system_ticks || !api->ticks_to_ms ||
        !api->register_shared_irq) {
        return -egeneral;
    }

    g_api = api;

    kprint("[UHCI]:  Start.\n");

    /* find the UHCI PCI device */

    int index = 0;
    int max = 0;

    max = api->pci_get_device_count();

    while (index < max) {
        pci_device_t *randdev = api->pci_get_device(index);

        if (!randdev) {
            kprint("[UHCI]:  pci_get_device returned NULL.in this index\n");
            break;
        }
        
        if (randdev->class_code == 0x0C && randdev->subclass == 0x03 && randdev->prog_if == 0x00) {
            kprint("[UHCI]:  Found UHCI controller.\n");
            g_uhci_dev = randdev;
            break;
        }
        index++;
    }

    if (!g_uhci_dev) {
        kprint("[UHCI]:  No UHCI controller found.\n");
        return -enotfound;
    }

    /* allow I/O access and bus mastering, then confirm both took effect */
    api->pci_enable_io_space(g_uhci_dev);
    api->pci_enable_bus_mastering(g_uhci_dev);
    uint32_t pci_cmd = api->pci_cfg_read32(
        g_uhci_dev->bus, g_uhci_dev->device, g_uhci_dev->function, 0x04) &
        0xFFFFu;
    if ((pci_cmd & 0x5u) != 0x5u) {
        kprint("[UHCI]:  PCI I/O space/bus mastering not enabled.\n");
        g_uhci_dev = NULL;
        return -egeneral;
    }

    if (g_uhci_dev->bar_type[4] != 1) {
        kprint("[UHCI]:  BAR4 is not I/O space?!\n");
        g_uhci_dev = NULL;
        return -ebarnotio;
    }
    g_uhci_io_base = (uint16_t)(g_uhci_dev->bar[4] & 0xFFFCu);
    if (!g_uhci_io_base) {
        kprint("[UHCI]:  BAR4 is empty.\n");
        g_uhci_dev = NULL;
        return -ebarnotio;
    }

    int rc = esuccess;

    uhci_write16(USBINTR, 0);
    (void)uhci_read16(USBINTR);
    uhci_write16(USBSTS, 0x001F);

    uint32_t legacy = api->pci_cfg_read32(
        g_uhci_dev->bus, g_uhci_dev->device,
        g_uhci_dev->function, 0xC0);
    api->pci_cfg_write32(g_uhci_dev->bus, g_uhci_dev->device,
                         g_uhci_dev->function, 0xC0,
                         (legacy & 0xFFFF0000u) | 0x2000u);
    (void)api->pci_cfg_read32(g_uhci_dev->bus, g_uhci_dev->device,
                              g_uhci_dev->function, 0xC0);

    uhci_write16(USBCMD, 0x02); 
    if (uhci_wait_reg16(USBCMD, 1u << 1, 0, 100) != esuccess) {
        kprint("[UHCI]:  HCRESET timed out.\n");
        g_uhci_dev = NULL;
        return -etimeout;
    }
    kprint("[UHCI]:  HCRESET done! \n");

    uhci_write16(USBCMD, 0x04);
    /* Global reset must be asserted for at least 10 ms. sleep_ms is not
     * used here: it has been unreliable at this point of boot. */
    if (uhci_wait_ms(10) != esuccess) {
        kprint("[UHCI]:  Timer stalled during GRESET.\n");
        uhci_write16(USBCMD, 0x00);
        g_uhci_dev = NULL;
        return -etimeout;
    }
    uhci_write16(USBCMD, 0x00);
    kprint("[UHCI]:  GRESET done! \n");

    /* Frame list and the permanent control QH */
    if (uhci_dma_alloc(&g_frame_buf, 1024 * sizeof(uint32_t), 4096) !=
            esuccess ||
        uhci_dma_alloc(&g_ctl_qh_buf, sizeof(uhci_qh_t), 16) != esuccess) {
        kprint("[UHCI]:  Failed to allocate schedule memory.\n");
        rc = -eallocfail;
        goto fail_dma;
    }
    if (g_frame_buf.phys & 0xFFFu) {
        kprint("[UHCI]:  Frame list is not 4 KiB aligned.\n");
        rc = -eallocfail;
        goto fail_dma;
    }

    g_frame_list = (uint32_t *)g_frame_buf.virt;
    g_ctl_qh = (uhci_qh_t *)g_ctl_qh_buf.virt;
    g_ctl_qh->ptrHorizontal = UHCI_LINK_T;
    g_ctl_qh->ptrVertical = UHCI_LINK_T;
    g_order_n = 0;
    uhci_refresh_frames();

    uhci_write32(FRBASEADD, (uint32_t)g_frame_buf.phys);
    (void)uhci_read32(FRBASEADD);

    /* Quiesce and acknowledge the controller before routing its shared IRQ. */
    uhci_write16(USBINTR, 0);
    (void)uhci_read16(USBINTR);
    uhci_write16(USBSTS, 0x001F);
    if (g_uhci_dev->interrupt_line < 16) {
        int irq_rc = api->register_shared_irq(
            g_uhci_dev->interrupt_line, uhci_irq, 0x3u);
        if (irq_rc != 0) {
            kprint("[UHCI]:  IRQ registration failed; interrupt endpoints disabled.\n");
        } else {
            g_irq_ok = 1;
        }
    }
    g_ready = 1;
    if (g_irq_ok) {
        uhci_write16(USBSTS, 0x001F);
        (void)uhci_read16(USBSTS);
        uhci_write16(USBINTR, (1u << 0) | (1u << 1) |
                               (1u << 2) | (1u << 3));
        (void)uhci_read16(USBINTR);
    }

    /* Set Frame Number to 0 */
    uhci_write16(FRNUM, (uint16_t)0);

    /* Start UHCI Controller */
    uhci_write16(USBCMD, (1 << 0) | (1 << 7));
    (void)uhci_read16(USBCMD);
    if (uhci_wait_reg16(USBSTS, UHCI_STS_HALTED, 0, 20) != esuccess) {
        kprint("[UHCI]:  Controller did not start.\n");
        rc = -etimeout;
        goto fail_hw;
    }

    /* Find ports */
    g_uhci_ports = 0;
    for (int n = 0; n < UHCI_MAX_PORTS; n++) {
        if (uhci_read16(PORTSC1 + (n * 2)) == 0xFFFF) {
            break;
        }
        g_uhci_ports++;
    }

    static uuhci_hc_api_t uhci_api;

    /* Providing UHCI functions to the API struct */
    uhci_api.enable_port = uhci_enable_port;
    uhci_api.send_control = uhci_send_setup_packet;
    uhci_api.get_port_count = uhci_get_port_count;
    uhci_api.get_port_connected = uhci_get_port_connected;
    uhci_api.get_port_low_speed = uhci_get_port_low_speed;
    uhci_api.interrupt_in_start = uhci_interrupt_in_start;

    /* Register the UHCI Hardware Controller API */
    if (api->sqrm_service_register("uuhci_hc", &uhci_api,
                                   sizeof(uhci_api)) != 0) {
        kprint("[UHCI]:  Could not publish host controller service.\n");
        rc = -egeneral;
        goto fail_hw;
    }

    /* Optional endpoint-lifecycle service; USBMaster works without it. */
    static usb_hc_endpoint_api_t uhci_ep_api;
    uhci_ep_api.interrupt_in_stop = uhci_interrupt_in_stop;
    uhci_ep_api.interrupt_in_bind_port = uhci_interrupt_in_bind_port;
    if (api->sqrm_service_register("uuhci_hc_ep", &uhci_ep_api,
                                   sizeof(uhci_ep_api)) != 0) {
        kprint("[UHCI]:  Endpoint lifecycle service not published.\n");
    }

    /* From now on, UHCI driver is done, the USBMASTER will handle all USB specific stuff */

    return esuccess;

fail_hw:
    /* The shared IRQ line cannot be unregistered; g_ready gates the
     * handler so it stays inert once the HC and DMA are torn down. */
    g_ready = 0;
    if (uhci_hw_halt() != esuccess) {
        kprint("[UHCI]:  Controller did not halt; retaining DMA.\n");
        return rc;
    }
fail_dma:
    uhci_dma_free(&g_frame_buf);
    uhci_dma_free(&g_ctl_qh_buf);
    g_frame_list = NULL;
    g_ctl_qh = NULL;
    g_uhci_dev = NULL;
    return rc;
}
