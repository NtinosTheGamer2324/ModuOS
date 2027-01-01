#ifndef USBMASTER_USB_EP_LIFECYCLE_H
#define USBMASTER_USB_EP_LIFECYCLE_H

#include <stdint.h>
#include <stddef.h>

/*
 * Endpoint lifecycle support shared by UHCI, OHCI, EHCI and USBMaster.
 *
 * This header is additive: it does not change any existing *_hc_api_t or
 * usbmaster_api_t layout. The stop operation is published as separate,
 * optional services so older consumers keep working:
 *
 *   "uuhci_hc_ep" / "ohci_hc_ep" / "ehci_hc_ep"
 *       -> usb_hc_endpoint_api_t
 *   "xhci_hc_ep"                                 -> xhci_endpoint_api_t
 *   "usbmaster_ep"                               -> usbmaster_endpoint_api_t
 *
 * Handles
 * -------
 * An interrupt-endpoint handle is (generation << 8) | (slot + 1). The
 * generation is never 0 and is bumped every time a slot is released, so a
 * handle that outlives its endpoint is rejected instead of being applied to
 * whatever now occupies the slot.
 *
 * Report callbacks
 * ----------------
 * callback(context, report, length):
 *   - length > 0: a report received from the device. The buffer is only
 *     valid for the duration of the call.
 *   - report == NULL, length == 0: the controller gave up on the endpoint
 *     after repeated errors (typically the device was unplugged). It is
 *     delivered at most once per endpoint; the endpoint keeps its resources
 *     until it is stopped.
 *
 * Callback context
 * ----------------
 * The SDK exposes no workqueue, bottom-half or thread facility to modules.
 * Controllers therefore copy each completed report into a bounded queue
 * inside the IRQ handler (after hardware status has been acknowledged and
 * the endpoint re-armed) and run the callbacks from usb_rq drain code at the
 * very end of the handler, with no controller state held. Moving that single
 * drain call to a real deferred context is a one-line change per controller
 * once the kernel offers one. Until then callbacks DO still execute in IRQ
 * context and must not block, and interrupt_in_stop() must not be called
 * from a callback (it returns -ebusy).
 */

typedef struct {
    int (*interrupt_in_stop)(int hc, uint32_t handle);
    /*
     * Tells the controller which root-hub port the endpoint's device sits
     * behind, so a port connect-change interrupt can terminate the
     * endpoint (delivered as callback(ctx, NULL, 0)). This is the only
     * disconnect signal some controllers/emulators give: QEMU's OHCI, for
     * one, never completes a transfer to a removed device. Returns
     * -edisconnect if the port is already empty (the caller should stop
     * the endpoint) and -eunsupported if the controller cannot watch
     * ports (UHCI has no port-change interrupt).
     */
    int (*interrupt_in_bind_port)(int hc, uint32_t handle, uint8_t port);
} usb_hc_endpoint_api_t;

typedef struct {
    int (*interrupt_in_stop)(uint32_t handle);
} usbmaster_endpoint_api_t;

/* Optional per-controller hotplug support, published as "<hc>_dev<n>". */
typedef struct {
    /* The device at `address` is gone: drop every resource held for it,
     * including its interrupt endpoints. */
    void (*device_release)(uint8_t address);
    /* Returns 1 once if the root port's connect state changed since the last
     * call (catches an unplug and replug between two polls). */
    int (*port_changed)(int port);
} usb_hc_hotplug_api_t;

/* ---- handles ---- */

static inline uint32_t usb_handle_make(uint16_t generation, unsigned slot) {
    return ((uint32_t)generation << 8) | ((uint32_t)(slot + 1u) & 0xFFu);
}

/* Returns the slot index, or -1 if the handle cannot name a slot. */
static inline int usb_handle_slot(uint32_t handle, unsigned slot_count) {
    unsigned slot = handle & 0xFFu;
    if (slot == 0 || slot > slot_count) {
        return -1;
    }
    return (int)(slot - 1u);
}

static inline uint16_t usb_handle_generation(uint32_t handle) {
    return (uint16_t)(handle >> 8);
}

/* Next generation value; skips 0 so a zero handle is never valid. */
static inline uint16_t usb_generation_next(uint16_t generation) {
    generation++;
    return generation ? generation : 1u;
}

/* ---- bounded report queue (IRQ producer, single drain consumer) ---- */

#define USB_RQ_SLOTS 16u /* power of two */
#define USB_RQ_REPORT_MAX 64u

typedef struct {
    uint32_t handle;
    uint32_t length;
    uint8_t data[USB_RQ_REPORT_MAX];
} usb_rq_entry_t;

typedef struct {
    volatile uint32_t head;    /* written by the producer only */
    volatile uint32_t tail;    /* written by the consumer only */
    volatile uint32_t dropped; /* reports lost to overflow */
    usb_rq_entry_t entry[USB_RQ_SLOTS];
} usb_rq_t;

/* Returns 0 on success, -1 if the report is oversized or the queue is full
 * (the report is dropped and counted). */
static inline int usb_rq_push(usb_rq_t *queue, uint32_t handle,
                              const uint8_t *data, uint32_t length) {
    if (length > USB_RQ_REPORT_MAX) {
        queue->dropped++;
        return -1;
    }
    uint32_t head = queue->head;
    if ((uint32_t)(head - queue->tail) >= USB_RQ_SLOTS) {
        queue->dropped++;
        return -1;
    }
    usb_rq_entry_t *entry = &queue->entry[head & (USB_RQ_SLOTS - 1u)];
    entry->handle = handle;
    entry->length = length;
    for (uint32_t i = 0; i < length; i++) {
        entry->data[i] = data[i];
    }
    __sync_synchronize();
    queue->head = head + 1u;
    return 0;
}

/* Copies the oldest entry into *out and removes it. Returns 1 if an entry
 * was returned, 0 if the queue is empty. */
static inline int usb_rq_pop(usb_rq_t *queue, usb_rq_entry_t *out) {
    uint32_t tail = queue->tail;
    if (tail == queue->head) {
        return 0;
    }
    __sync_synchronize();
    const usb_rq_entry_t *entry = &queue->entry[tail & (USB_RQ_SLOTS - 1u)];
    out->handle = entry->handle;
    out->length = entry->length;
    for (uint32_t i = 0; i < entry->length && i < USB_RQ_REPORT_MAX; i++) {
        out->data[i] = entry->data[i];
    }
    __sync_synchronize();
    queue->tail = tail + 1u;
    return 1;
}

/* ---- endpoint slot states (controller-private tables) ---- */

enum {
    USB_EP_FREE = 0,
    USB_EP_ACTIVE,   /* linked and polled */
    USB_EP_FAILED,   /* disabled after repeated errors; still linked, DMA kept */
    USB_EP_STOPPING  /* stop in progress; ignored by the IRQ path */
};

/* ---- high-level periodic-scheduling helpers ---- */

/* Largest power of two <= value, clamped to [1, max_period]. 0 -> 0. */
static inline uint16_t usb_period_floor_pow2(uint32_t value,
                                             uint16_t max_period) {
    if (value == 0) {
        return 0;
    }
    uint32_t period = 1;
    while (period < max_period && (period << 1) <= value) {
        period <<= 1;
    }
    return (uint16_t)period;
}

#endif /* USBMASTER_USB_EP_LIFECYCLE_H */
