#include "moduos/kernel/sqrm.h"
#include <stdint.h>
#include <stddef.h>

#include "usbmaster/xhci_hc_api.h"
#include "usbmaster/usb_types.h"
#include "usbmaster/usb_ep_lifecycle.h"

/* Root-port USB device support. Hubs are not exposed by USBMaster. */
SQRM_DEFINE_MODULE_V2(SQRM_TYPE_USB, "xhci", 1, 0, 0, NULL);

#define XHCI_MAX_PORTS 255
#define XHCI_MAX_SLOTS 255 /* xHCI limit */
#define XHCI_MAX_INT_EPS 64
#define XHCI_CMD_TRBS 64
#define XHCI_EVENT_TRBS 128
#define XHCI_RING_TRBS 16
#define XHCI_MAX_SCRATCHPADS 1023
#define XHCI_COMMAND_TIMEOUT_MS 1000u
#define XHCI_CONTROL_TIMEOUT_MS 5000u /* USB 2.0 9.2.6.1 */
#define XHCI_BULK_TIMEOUT_MS 10000u   /* disks may have to spin up */

#define TRB_TYPE(v) ((uint32_t)(v) << 10)
#define TRB_CYCLE (1u << 0)
#define TRB_TC (1u << 1)
#define TRB_CHAIN (1u << 4)
#define TRB_IOC (1u << 5)
#define TRB_IDT (1u << 6)
#define TRB_DIR_IN (1u << 16)
#define TRB_BSR (1u << 9)
#define TRB_TSP (1u << 9) /* Reset Endpoint: keep the data toggle */
#define TRB_SLOT(v) ((uint32_t)(v) << 24)
#define TRB_EP(v) ((uint32_t)(v) << 16)

#define TRB_LINK 6
#define TRB_ENABLE_SLOT 9
#define TRB_ADDRESS_DEVICE 11
#define TRB_CONFIGURE_ENDPOINT 12
#define TRB_EVALUATE_CONTEXT 13
#define TRB_RESET_ENDPOINT 14
#define TRB_STOP_ENDPOINT 15
#define TRB_SET_DEQUEUE 16
#define TRB_DISABLE_SLOT 10
#define TRB_SETUP_STAGE 2
#define TRB_DATA_STAGE 3
#define TRB_STATUS_STAGE 4
#define TRB_NORMAL 1
#define TRB_CMD_COMPLETE 33
#define TRB_TRANSFER_EVENT 32
#define TRB_PORT_STATUS_CHANGE 34
#define XHCI_TRANSFER_ERROR_LIMIT 8

#define PORT_CCS (1u << 0)
#define PORT_PED (1u << 1)
#define PORT_PP (1u << 9)
#define PORT_PR (1u << 4)
#define PORT_PRC (1u << 21)
#define PORT_CSC (1u << 17)
#define PORT_WPR (1u << 31)
#define PORT_WRC (1u << 19)
#define PORT_W1C (0x7Fu << 17)

#define XHCI_CMD_RUN (1u << 0)
#define XHCI_CMD_RESET (1u << 1)
#define XHCI_CMD_INTE (1u << 2)
#define XHCI_STS_HALTED (1u << 0)
#define XHCI_STS_CNR (1u << 11)
#define XHCI_IMAN_IE (1u << 1)
#define XHCI_IMAN_IP (1u << 0)

typedef struct {
    uint64_t parameter;
    uint32_t status;
    uint32_t control;
} xhci_trb_t;

typedef struct {
    dma_buffer_t ring;
    unsigned enqueue;
    unsigned count;
    uint8_t cycle;
} xhci_ring_t;

typedef struct {
    uint8_t active;
    uint8_t failed;
    uint8_t errors;
    uint8_t slot;
    uint8_t endpoint_id;
    uint8_t max_packet;
    volatile uint8_t needs_recovery;
    uint8_t error_code;
    uint16_t generation;
    xhci_ring_t ring;
    dma_buffer_t buffer;
    xhci_interrupt_callback_t callback;
    void *context;
} xhci_interrupt_ep_t;

typedef struct {
    uint8_t active;
    uint16_t max_packet;
    xhci_ring_t ring;
} xhci_bulk_ep_t;

typedef struct {
    uint8_t active;
    uint8_t slot_id;
    uint8_t address;
    uint8_t port;
    uint8_t speed;
    uint16_t ep0_packet;
    uint32_t route;    /* xHCI route string; 0 = directly on a root port */
    uint8_t depth;     /* number of hubs above this device */
    uint8_t tt_slot;   /* high-speed hub translating for a LS/FS device */
    uint8_t tt_port;
    dma_buffer_t device_context;
    dma_buffer_t input_context;
    xhci_ring_t ep0;
} xhci_device_t;

static const sqrm_kernel_api_t *g_api;

typedef struct {
    pci_device_t *pci;
    volatile uint8_t *regs;
    uint64_t regs_size;
    volatile uint32_t *op;
    volatile uint8_t *ports;
    volatile uint32_t *doorbells;
    volatile uint32_t *intr0;
    uint32_t port_count;
    uint8_t port_usb3[XHCI_MAX_PORTS];
    uint32_t max_slots;
    uint32_t context_size;
    uint8_t pending_port;
    uint8_t pending_slot;
    /* Set only while enumerating a device behind a hub. */
    uint8_t pending_speed; /* xHCI speed ID; 0 = read the root PORTSC */
    uint8_t pending_depth;
    uint8_t pending_tt_slot;
    uint8_t pending_tt_port;
    uint32_t pending_route;
    uint8_t irq_ready;
    uint8_t msi;      /* MSI or MSI-X delivery */
    uint8_t ready;
    dma_buffer_t dcbaa;
    dma_buffer_t command_ring;
    dma_buffer_t event_ring;
    dma_buffer_t erst;
    dma_buffer_t scratch_array;
    dma_buffer_t scratchpads[XHCI_MAX_SCRATCHPADS];
    uint32_t scratch_count;
    xhci_ring_t commands;
    uint32_t event_dequeue;
    uint8_t event_cycle;
    xhci_device_t *devices; /* max_slots + 1 entries */
    xhci_interrupt_ep_t interrupt_eps[XHCI_MAX_INT_EPS];
    xhci_bulk_ep_t (*bulk_eps)[32]; /* max_slots + 1 rows */
    volatile uint32_t sync_done;
    uint64_t sync_trb;
    uint8_t sync_code;
    uint8_t sync_slot;
    uint8_t sync_endpoint;
    uint8_t sync_kind;
    uint32_t sync_residual;
    volatile uint32_t event_busy;
    volatile uint32_t transaction_busy;
    volatile uint32_t endpoint_busy;
    unsigned index;
    volatile uint8_t deferred_irq;
    uint8_t legacy_irq; /* delivered on the shared PIC line */
} xhci_controller_state_t;

/* One entry per xHCI PCI function, however many there are. */
static xhci_controller_state_t **g_xhci;
static unsigned g_xhci_count;
static xhci_controller_state_t *g_state;
static volatile uint32_t g_state_busy;

#define g_pci              (g_state->pci)
#define g_regs             (g_state->regs)
#define g_regs_size        (g_state->regs_size)
#define g_op               (g_state->op)
#define g_ports            (g_state->ports)
#define g_doorbells        (g_state->doorbells)
#define g_intr0            (g_state->intr0)
#define g_port_count       (g_state->port_count)
#define g_port_usb3        (g_state->port_usb3)
#define g_max_slots        (g_state->max_slots)
#define g_context_size     (g_state->context_size)
#define g_pending_port     (g_state->pending_port)
#define g_pending_slot     (g_state->pending_slot)
#define g_pending_speed    (g_state->pending_speed)
#define g_pending_depth    (g_state->pending_depth)
#define g_pending_tt_slot  (g_state->pending_tt_slot)
#define g_pending_tt_port  (g_state->pending_tt_port)
#define g_pending_route    (g_state->pending_route)
#define g_irq_ready        (g_state->irq_ready)
#define g_msi              (g_state->msi)
#define g_ready            (g_state->ready)
#define g_dcbaa            (g_state->dcbaa)
#define g_command_ring     (g_state->command_ring)
#define g_event_ring       (g_state->event_ring)
#define g_erst             (g_state->erst)
#define g_scratch_array    (g_state->scratch_array)
#define g_scratchpads      (g_state->scratchpads)
#define g_scratch_count    (g_state->scratch_count)
#define g_commands         (g_state->commands)
#define g_event_dequeue    (g_state->event_dequeue)
#define g_event_cycle      (g_state->event_cycle)
#define g_devices          (g_state->devices)
#define g_interrupt_eps    (g_state->interrupt_eps)
#define g_bulk_eps         (g_state->bulk_eps)
#define g_sync_done        (g_state->sync_done)
#define g_sync_trb         (g_state->sync_trb)
#define g_sync_code        (g_state->sync_code)
#define g_sync_slot        (g_state->sync_slot)
#define g_sync_endpoint    (g_state->sync_endpoint)
#define g_sync_kind        (g_state->sync_kind)
#define g_sync_residual    (g_state->sync_residual)
#define g_event_busy       (g_state->event_busy)
#define g_transaction_busy (g_state->transaction_busy)
#define g_endpoint_busy    (g_state->endpoint_busy)

typedef struct {
    uint64_t address;
    uint32_t size;
    uint32_t reserved;
} xhci_erst_entry_t;

static void xhci_log(const char *text) {
    if (g_api && g_api->com_write_string) {
        g_api->com_write_string(0x3F8, text);
    }
}

static void xhci_log_hex32(uint32_t value) {
    static const char digits[] = "0123456789ABCDEF";
    char text[11] = "0x00000000";
    for (unsigned i = 0; i < 8; i++) {
        text[i + 2] = digits[(value >> ((7u - i) * 4u)) & 0xFu];
    }
    text[10] = '\0';
    xhci_log(text);
}

static volatile uint32_t *xhci_portsc(uint32_t port) {
    return (volatile uint32_t *)(g_ports + (size_t)port * 0x10u);
}

static void xhci_service_deferred(void);

static uint64_t xhci_now_ms(void) {
    return g_api->ticks_to_ms(g_api->get_system_ticks());
}

static int xhci_wait_mask(volatile uint32_t *reg, uint32_t mask,
                          uint32_t value, uint64_t timeout_ms) {
    uint64_t start = xhci_now_ms();
    uint32_t spins = 0;
    while ((*reg & mask) != value) {
        if (xhci_now_ms() - start >= timeout_ms || ++spins > 20000000u) {
            return -etimeout;
        }
    }
    return esuccess;
}

static int xhci_dma_alloc(dma_buffer_t *buffer, size_t size, size_t align) {
    if (g_api->dma_alloc(buffer, size, align) != 0 || !buffer->virt) {
        return -eallocfail;
    }
    for (size_t i = 0; i < size; i++) ((uint8_t *)buffer->virt)[i] = 0;
    return esuccess;
}

static void xhci_ring_link(xhci_ring_t *ring) {
    xhci_trb_t *trbs = (xhci_trb_t *)ring->ring.virt;
    xhci_trb_t *link = &trbs[ring->count - 1];
    link->parameter = ring->ring.phys;
    link->status = 0;
    link->control = TRB_TYPE(TRB_LINK) | TRB_TC | ring->cycle;
}

static xhci_trb_t *xhci_ring_put(xhci_ring_t *ring, uint64_t parameter,
                                 uint32_t status, uint32_t control) {
    xhci_trb_t *trbs = (xhci_trb_t *)ring->ring.virt;
    if (ring->enqueue == ring->count - 1) {
        xhci_ring_link(ring);
        __sync_synchronize();
        ring->enqueue = 0;
        ring->cycle ^= 1u;
    }
    xhci_trb_t *trb = &trbs[ring->enqueue++];
    trb->parameter = parameter;
    trb->status = status;
    trb->control = (control & ~TRB_CYCLE) | ring->cycle;
    __sync_synchronize();
    return trb;
}

static int xhci_slot_for_event(uint8_t slot, uint8_t endpoint_id) {
    for (int i = 0; i < XHCI_MAX_INT_EPS; i++) {
        if (g_interrupt_eps[i].active &&
            g_interrupt_eps[i].slot == slot &&
            g_interrupt_eps[i].endpoint_id == endpoint_id) {
            return i;
        }
    }
    return -1;
}

static void xhci_rearm_interrupt(xhci_interrupt_ep_t *ep) {
    xhci_trb_t *trb = xhci_ring_put(&ep->ring, ep->buffer.phys,
                                    ep->max_packet,
                                    TRB_TYPE(TRB_NORMAL) | TRB_IOC);
    (void)trb;
    __sync_synchronize();
    g_doorbells[ep->slot] = ep->endpoint_id;
}

static void xhci_drain_events_once(void) {
    xhci_trb_t *events = (xhci_trb_t *)g_event_ring.virt;
    for (;;) {
        xhci_trb_t event = events[g_event_dequeue];
        uint8_t cycle = (uint8_t)(event.control & TRB_CYCLE);
        if (cycle != g_event_cycle) break;

        uint8_t type = (uint8_t)((event.control >> 10) & 0x3Fu);
        uint8_t code = (uint8_t)(event.status >> 24);
        uint8_t slot = (uint8_t)(event.control >> 24);
        if (type == TRB_CMD_COMPLETE && g_sync_kind == 1 &&
            g_sync_trb == event.parameter) {
            g_sync_code = code;
            g_sync_slot = slot;
            __atomic_store_n(&g_sync_done, 1, __ATOMIC_RELEASE);
        } else if (type == TRB_TRANSFER_EVENT) {
            uint8_t endpoint_id = (uint8_t)((event.control >> 16) & 0x1Fu);
            /* A failed control transfer reports the Setup or Data TRB, not
             * the Status TRB being waited on, so accept any error on EP0. */
            if ((g_sync_kind == 2 || g_sync_kind == 3) &&
                !g_sync_done &&
                (event.parameter == g_sync_trb ||
                 (g_sync_kind == 2 && code != 1 && code != 13)) &&
                slot == g_sync_slot &&
                endpoint_id == g_sync_endpoint) {
                g_sync_code = code;
                g_sync_residual = event.status & 0xFFFFFFu;
                __atomic_store_n(&g_sync_done, 1, __ATOMIC_RELEASE);
            } else {
                int index = xhci_slot_for_event(slot, endpoint_id);
                if (index >= 0) {
                    xhci_interrupt_ep_t *ep = &g_interrupt_eps[index];
                    uint32_t remaining = event.status & 0xFFFFFFu;
                    size_t length = remaining <= ep->max_packet ?
                                    ep->max_packet - remaining : 0;
                    /* 13 = Short Packet: normal when a report is smaller
                     * than the endpoint's max packet size. */
                    int ok = code == 1 || code == 13;
                    /* 26..28: Stopped. Caused by us, not an error. */
                    int stopped = code >= 26 && code <= 28;
                    if (ok) {
                        ep->errors = 0;
                    } else if (!stopped &&
                               ep->errors < XHCI_TRANSFER_ERROR_LIMIT) {
                        ep->errors++;
                    }
                    if (ok && !ep->failed && ep->callback) {
                        ep->callback(ep->context,
                                     (const uint8_t *)ep->buffer.virt,
                                     length);
                    }
                    if (ep->errors >= XHCI_TRANSFER_ERROR_LIMIT &&
                        !ep->failed) {
                        ep->failed = 1;
                        if (ep->callback) ep->callback(ep->context, NULL, 0);
                    }
                    if (ep->active && !ep->failed) {
                        if (ok) {
                            xhci_rearm_interrupt(ep);
                        } else if (!stopped) {
                            /* The endpoint is usually halted now, and a
                             * doorbell will not restart it. Recovery needs
                             * commands, so it runs from xhci_service. */
                            ep->error_code = code;
                            ep->needs_recovery = 1;
                        }
                    }
                }
            }
        } else if (type == TRB_PORT_STATUS_CHANGE) {
            uint8_t port = (uint8_t)(event.parameter >> 24);
            if (port && port <= g_port_count &&
                !(*xhci_portsc(port - 1) & PORT_CCS)) {
                for (int i = 0; i < XHCI_MAX_INT_EPS; i++) {
                    xhci_interrupt_ep_t *ep = &g_interrupt_eps[i];
                    if (!ep->active || ep->failed ||
                        !g_devices[ep->slot].active ||
                        g_devices[ep->slot].port != port) {
                        continue;
                    }
                    ep->failed = 1;
                    if (ep->callback) ep->callback(ep->context, NULL, 0);
                }
            }
        }

        g_event_dequeue++;
        if (g_event_dequeue == XHCI_EVENT_TRBS) {
            g_event_dequeue = 0;
            g_event_cycle ^= 1u;
        }
    }
    uint64_t dequeue = g_event_ring.phys +
                       (uint64_t)g_event_dequeue * sizeof(xhci_trb_t);
    g_intr0[6] = (uint32_t)dequeue | (1u << 3);
    g_intr0[7] = (uint32_t)(dequeue >> 32);
}

static void xhci_drain_events(void) {
    const volatile xhci_trb_t *events =
        (const volatile xhci_trb_t *)g_event_ring.virt;
    do {
        if (__sync_lock_test_and_set(&g_event_busy, 1)) return;
        xhci_drain_events_once();
        __sync_lock_release(&g_event_busy);
        /* An MSI arriving while we were busy is not repeated. */
    } while ((events[g_event_dequeue].control & TRB_CYCLE) == g_event_cycle);
}

static int xhci_irq_active(void) {
    if (!g_ready) return -1;
    uint32_t iman = g_intr0[0];
    if (g_msi || (iman & XHCI_IMAN_IP)) {
        g_intr0[0] = iman | XHCI_IMAN_IP;
        g_op[1] = 1u << 3; /* USBSTS.EINT, write-1-to-clear */
        xhci_drain_events();
        return 0;
    }
    return -1;
}

static void xhci_sync_begin(uint8_t kind, uint64_t trb_phys,
                            uint8_t slot, uint8_t endpoint) {
    g_sync_trb = trb_phys;
    g_sync_slot = slot;
    g_sync_endpoint = endpoint;
    g_sync_kind = kind;
    g_sync_code = 0;
    g_sync_residual = 0;
    __atomic_store_n(&g_sync_done, 0, __ATOMIC_RELEASE);
}

static int xhci_wait_sync(void) {
    uint64_t start = xhci_now_ms();
    uint64_t last = start;
    uint64_t limit = g_sync_kind == 3 ? XHCI_BULK_TIMEOUT_MS :
                     g_sync_kind == 2 ? XHCI_CONTROL_TIMEOUT_MS :
                                        XHCI_COMMAND_TIMEOUT_MS;
    uint32_t spins = 0;
    while (!__atomic_load_n(&g_sync_done, __ATOMIC_ACQUIRE)) {
        xhci_drain_events();
        /* A long transfer must not hold back other controllers' input. */
        xhci_service_deferred();
        uint64_t now = xhci_now_ms();
        if (now != last) {
            last = now;
            spins = 0; /* the spin cap only catches a stalled timer */
        }
        if (now - start > limit || ++spins > 20000000u) {
            uint8_t kind = g_sync_kind;
            g_sync_trb = 0;
            g_sync_kind = 0;
            xhci_log(kind == 1 ? "[XHCI] Command timed out.\n" :
                                "[XHCI] Transfer timed out.\n");
            return -etimeout;
        }
    }
    g_sync_trb = 0;
    uint8_t kind = g_sync_kind;
    g_sync_kind = 0;
    if (g_sync_code != 1 && !(kind == 3 && g_sync_code == 13)) {
        xhci_log(kind == 1 ? "[XHCI] Command completion code=" :
                            "[XHCI] Transfer completion code=");
        xhci_log_hex32(g_sync_code);
        xhci_log("\n");
        return g_sync_code == 6 ? -estall : -exfererr;
    }
    return esuccess;
}

static int xhci_command_locked(uint64_t parameter, uint32_t status,
                               uint32_t control, uint8_t *out_slot) {
    xhci_trb_t *trb = xhci_ring_put(&g_commands, parameter, status, control);
    uint64_t trb_phys = g_command_ring.phys +
                        (uint64_t)(trb - (xhci_trb_t *)g_command_ring.virt) *
                        sizeof(xhci_trb_t);
    xhci_sync_begin(1, trb_phys, 0, 0);
    g_doorbells[0] = 0;
    int rc = xhci_wait_sync();
    if (rc == esuccess && out_slot) *out_slot = g_sync_slot;
    return rc;
}

static int xhci_command(uint64_t parameter, uint32_t status,
                        uint32_t control, uint8_t *out_slot) {
    if (__sync_lock_test_and_set(&g_transaction_busy, 1)) return -ebusy;
    int rc = xhci_command_locked(parameter, status, control, out_slot);
    __sync_lock_release(&g_transaction_busy);
    return rc;
}

/* Caller holds g_transaction_busy. Brings the endpoint to a state where the
 * controller no longer touches the failed TD, then skips past it. */
static uint32_t xhci_endpoint_state(uint8_t slot, uint8_t endpoint_id) {
    const uint32_t *output =
        (const uint32_t *)g_devices[slot].device_context.virt;
    return output[endpoint_id * (g_context_size / sizeof(uint32_t))] & 7u;
}

static int xhci_recover_ring_locked(uint8_t slot, uint8_t endpoint_id,
                                    xhci_ring_t *ring, int keep_toggle) {
    uint32_t state = xhci_endpoint_state(slot, endpoint_id);
    uint32_t type = state == 2u ? TRB_RESET_ENDPOINT :   /* Halted */
                    state == 1u ? TRB_STOP_ENDPOINT : 0; /* Running */
    if (type) {
        int rc = xhci_command_locked(
            0, 0, TRB_TYPE(type) | TRB_SLOT(slot) | TRB_EP(endpoint_id) |
            (keep_toggle && type == TRB_RESET_ENDPOINT ? TRB_TSP : 0), NULL);
        if (rc != esuccess) return rc;
    }

    uint64_t dequeue = ring->ring.phys +
        (uint64_t)ring->enqueue * sizeof(xhci_trb_t);
    dequeue |= ring->cycle;
    return xhci_command_locked(
        dequeue, 0, TRB_TYPE(TRB_SET_DEQUEUE) | TRB_SLOT(slot) |
        TRB_EP(endpoint_id), NULL);
}

static uint32_t *xhci_context(xhci_device_t *device, unsigned index) {
    return (uint32_t *)((uint8_t *)device->input_context.virt +
                        (size_t)index * g_context_size);
}

static void xhci_copy_context(uint32_t *destination, const uint32_t *source) {
    for (uint32_t i = 0; i < g_context_size / sizeof(uint32_t); i++) {
        destination[i] = source[i];
    }
}

static int xhci_address_device(uint8_t slot, int block) {
    xhci_device_t *device = &g_devices[slot];
    uint32_t *input = (uint32_t *)device->input_context.virt;
    uint32_t *slot_context = xhci_context(device, 1);
    uint32_t *ep0_context = xhci_context(device, 2);
    uint32_t *output = (uint32_t *)device->device_context.virt;

    for (uint32_t i = 0; i < g_context_size / sizeof(uint32_t); i++) {
        slot_context[i] = output[i];
        ep0_context[i] = output[g_context_size / sizeof(uint32_t) + i];
    }
    /* Address Device makes the xHC assign the USB address. The input slot
     * context carries topology and endpoint state; its device-address field
     * is output owned and must not be used for USBMaster's logical address. */
    input[0] = 0;
    input[1] = 0x3u;
    slot_context[3] = 0; /* slot state and address are outputs */
    ep0_context[0] &= ~7u;
    uint64_t dequeue = device->ep0.ring.phys +
        (uint64_t)device->ep0.enqueue * sizeof(xhci_trb_t);
    ep0_context[2] = (uint32_t)dequeue | device->ep0.cycle;
    ep0_context[3] = (uint32_t)(dequeue >> 32);
    __sync_synchronize();
    return xhci_command(device->input_context.phys, 0,
                        TRB_TYPE(TRB_ADDRESS_DEVICE) | TRB_SLOT(slot) |
                        (block ? TRB_BSR : 0), NULL);
}

/* Disable Slot stops every endpoint at once. Stopping them one by one does
 * not work after an unplug: transfer errors leave them halted. */
static void xhci_release_slot(uint8_t slot) {
    if (!slot || slot > g_max_slots || !g_devices[slot].active) return;
    xhci_device_t *device = &g_devices[slot];

    for (int i = 0; i < XHCI_MAX_INT_EPS; i++) {
        if (g_interrupt_eps[i].active && g_interrupt_eps[i].slot == slot) {
            g_interrupt_eps[i].failed = 1; /* no callbacks, no re-arm */
        }
    }
    if (xhci_command(0, 0, TRB_TYPE(TRB_DISABLE_SLOT) | TRB_SLOT(slot),
                     NULL) != esuccess) {
        /* The controller may still own the memory: keep it, but make sure
         * the slot can no longer be found by address. */
        xhci_log("[XHCI] Disable Slot failed.\n");
        device->address = 0;
        return;
    }
    ((uint64_t *)g_dcbaa.virt)[slot] = 0;

    for (int i = 0; i < XHCI_MAX_INT_EPS; i++) {
        xhci_interrupt_ep_t *ep = &g_interrupt_eps[i];
        if (!ep->active || ep->slot != slot) continue;
        ep->active = 0;
        __sync_synchronize();
        g_api->dma_free(&ep->ring.ring);
        g_api->dma_free(&ep->buffer);
        ep->callback = NULL;
        ep->context = NULL;
        ep->generation = usb_generation_next(ep->generation);
    }
    for (unsigned id = 0; id < 32; id++) {
        xhci_bulk_ep_t *ep = &g_bulk_eps[slot][id];
        if (ep->active) g_api->dma_free(&ep->ring.ring);
        *ep = (xhci_bulk_ep_t){0};
    }
    g_api->dma_free(&device->ep0.ring);
    g_api->dma_free(&device->input_context);
    g_api->dma_free(&device->device_context);
    *device = (xhci_device_t){0};
}

static int xhci_create_slot(uint8_t port, uint8_t speed, uint8_t *out_slot) {
    uint8_t slot = 0;
    int rc = xhci_command(0, 0, TRB_TYPE(TRB_ENABLE_SLOT), &slot);
    if (rc != esuccess || slot == 0 || slot > g_max_slots) {
        return rc == esuccess ? -eallocfail : rc;
    }

    xhci_device_t *device = &g_devices[slot];
    if (device->active) return -ebusy;
    if (xhci_dma_alloc(&device->device_context, 4096, 4096) != esuccess ||
        xhci_dma_alloc(&device->input_context, 4096, 4096) != esuccess ||
        xhci_dma_alloc(&device->ep0.ring,
                       XHCI_RING_TRBS * sizeof(xhci_trb_t), 64) != esuccess) {
        if (device->device_context.virt) {
            g_api->dma_free(&device->device_context);
        }
        if (device->input_context.virt) {
            g_api->dma_free(&device->input_context);
        }
        if (device->ep0.ring.virt) {
            g_api->dma_free(&device->ep0.ring);
        }
        *device = (xhci_device_t){0};
        (void)xhci_command(0, 0, TRB_TYPE(TRB_DISABLE_SLOT) |
                           TRB_SLOT(slot), NULL);
        return -eallocfail;
    }
    device->ep0.enqueue = 0;
    device->ep0.count = XHCI_RING_TRBS;
    device->ep0.cycle = 1;
    xhci_ring_link(&device->ep0);
    device->port = port;
    device->speed = speed;
    device->slot_id = slot;
    device->ep0_packet = speed >= 4 ? 512 : (speed == 3 ? 64 : 8);
    device->active = 1;
    ((uint64_t *)g_dcbaa.virt)[slot] = device->device_context.phys;

    uint32_t *input = (uint32_t *)device->input_context.virt;
    uint32_t *slot_context = xhci_context(device, 1);
    uint32_t *ep0_context = xhci_context(device, 2);
    input[1] = 0x3u;
    device->route = g_pending_route;
    device->depth = g_pending_depth;
    device->tt_slot = g_pending_tt_slot;
    device->tt_port = g_pending_tt_port;
    slot_context[0] = device->route | ((uint32_t)speed << 20) | (1u << 27);
    slot_context[1] = (uint32_t)port << 16;
    slot_context[2] = (uint32_t)device->tt_slot |
                      ((uint32_t)device->tt_port << 8);
    ep0_context[1] = (3u << 1) | (4u << 3) |
                     ((uint32_t)device->ep0_packet << 16);
    ep0_context[2] = (uint32_t)device->ep0.ring.phys | 1u;
    ep0_context[4] = 8;
    __sync_synchronize();

    rc = xhci_command(device->input_context.phys, 0,
                      TRB_TYPE(TRB_ADDRESS_DEVICE) | TRB_SLOT(slot) |
                      TRB_BSR, NULL);
    if (rc != esuccess) {
        (void)xhci_command(0, 0, TRB_TYPE(TRB_DISABLE_SLOT) |
                           TRB_SLOT(slot), NULL);
        ((uint64_t *)g_dcbaa.virt)[slot] = 0;
        g_api->dma_free(&device->ep0.ring);
        g_api->dma_free(&device->input_context);
        g_api->dma_free(&device->device_context);
        *device = (xhci_device_t){0};
        return rc;
    }
    *out_slot = slot;
    return esuccess;
}

static int xhci_control_transfer(xhci_device_t *device,
                                 uint8_t max_packet,
                                 usb_setup_packet_t setup,
                                 void *buffer, size_t buffer_length) {
    if (!device || !device->active || buffer_length > 4096 ||
        (setup.Length && !buffer) ||
        setup.Length > buffer_length) return -egeneral;

    dma_buffer_t data = {0};
    if (setup.Length &&
        xhci_dma_alloc(&data, setup.Length, 64) != esuccess) {
        return -eallocfail;
    }
    if (setup.Length && !(setup.RequestType & 0x80)) {
        for (size_t i = 0; i < setup.Length; i++) {
            ((uint8_t *)data.virt)[i] = ((uint8_t *)buffer)[i];
        }
    }

    if (__sync_lock_test_and_set(&g_transaction_busy, 1)) {
        if (data.virt) g_api->dma_free(&data);
        return -ebusy;
    }

    uint64_t setup_value = 0;
    const uint8_t *setup_bytes = (const uint8_t *)&setup;
    for (size_t i = 0; i < sizeof(setup); i++) {
        setup_value |= (uint64_t)setup_bytes[i] << (i * 8);
    }
    uint32_t transfer_type = !setup.Length ? 0u :
                             ((setup.RequestType & 0x80) ? 3u : 2u);
    xhci_ring_t *ring = &device->ep0;
    xhci_ring_put(ring, setup_value, 8,
                  TRB_TYPE(TRB_SETUP_STAGE) | TRB_IDT | (transfer_type << 16));
    if (setup.Length) {
        xhci_ring_put(ring, data.phys, setup.Length,
                      TRB_TYPE(TRB_DATA_STAGE) |
                      ((setup.RequestType & 0x80) ? TRB_DIR_IN : 0));
    }
    xhci_trb_t *status_trb = xhci_ring_put(
        ring, 0, 0, TRB_TYPE(TRB_STATUS_STAGE) | TRB_IOC |
        ((setup.Length && (setup.RequestType & 0x80)) ? 0 : TRB_DIR_IN));
    uint64_t status_phys = ring->ring.phys +
        (uint64_t)(status_trb - (xhci_trb_t *)ring->ring.virt) *
        sizeof(xhci_trb_t);
    xhci_sync_begin(2, status_phys, device->slot_id, 1);
    g_doorbells[device->slot_id] = 1;
    int rc = xhci_wait_sync();
    int keep_data = 0;
    if (rc != esuccess) {
        keep_data = xhci_recover_ring_locked(device->slot_id, 1,
                                             ring, 0) != esuccess;
    }
    if (rc == esuccess && setup.Length &&
        (setup.RequestType & 0x80)) {
        size_t received = setup.Length;
        if (g_sync_residual < received) received -= g_sync_residual;
        else received = 0;
        for (size_t i = 0; i < received; i++) {
            ((uint8_t *)buffer)[i] = ((uint8_t *)data.virt)[i];
        }
    }
    if (data.virt && !keep_data) g_api->dma_free(&data);
    __sync_lock_release(&g_transaction_busy);
    (void)max_packet;
    return rc;
}

static int xhci_update_ep0_packet(xhci_device_t *device, uint8_t packet) {
    if (device->ep0_packet == packet) return esuccess;
    uint32_t *input = (uint32_t *)device->input_context.virt;
    uint32_t *slot_context = xhci_context(device, 1);
    uint32_t *ep0_context = xhci_context(device, 2);
    uint32_t *output = (uint32_t *)device->device_context.virt;
    xhci_copy_context(slot_context, output);
    xhci_copy_context(ep0_context,
                      output + g_context_size / sizeof(uint32_t));
    input[0] = 0;
    input[1] = 0x3u;
    ep0_context[1] = (ep0_context[1] & 0xFFFFu) |
                     ((uint32_t)packet << 16);
    __sync_synchronize();
    int rc = xhci_command(device->input_context.phys, 0,
                          TRB_TYPE(TRB_EVALUATE_CONTEXT) |
                          TRB_SLOT(device->slot_id), NULL);
    if (rc == esuccess) device->ep0_packet = packet;
    return rc;
}

static int xhci_get_port_count_active(void) {
    return g_ready ? (int)g_port_count : 0;
}

static int xhci_get_port_connected_active(int port) {
    if (!g_ready || port < 0 || (uint32_t)port >= g_port_count) {
        return pdisconnected;
    }
    return (*xhci_portsc((uint32_t)port) & PORT_CCS) ?
           pconnected : pdisconnected;
}

static int xhci_get_port_speed_active(int port) {
    if (xhci_get_port_connected_active(port) != pconnected) return -1;
    uint32_t speed = (*xhci_portsc((uint32_t)port) >> 10) & 0xFu;
    if (speed == 1) return USBMASTER_SPEED_FULL;
    if (speed == 2) return USBMASTER_SPEED_LOW;
    if (speed == 3) return USBMASTER_SPEED_HIGH;
    if (speed >= 4 && speed <= 5) return USBMASTER_SPEED_SUPER;
    return -1;
}

static int xhci_enable_port_active(int port) {
    if (!g_ready || port < 0 || (uint32_t)port >= g_port_count ||
        xhci_get_port_connected_active(port) != pconnected) {
        return -enotfound;
    }
    volatile uint32_t *portsc = xhci_portsc((uint32_t)port);
    uint32_t value = *portsc;
    uint32_t speed = (value >> 10) & 0xFu;
    int superspeed = g_port_usb3[port] || speed >= 4;
    *portsc = (value & PORT_PP) | PORT_PRC | PORT_WRC;
    (void)*portsc;
    *portsc = (value & PORT_PP) | PORT_PP |
              (superspeed ? PORT_WPR : PORT_PR);
    (void)*portsc;
    uint64_t start = xhci_now_ms();
    uint32_t spins = 0;
    while (!(*portsc & PORT_PRC)) {
        if (xhci_now_ms() - start > 1000 || ++spins > 20000000u) {
            return -etimeout;
        }
    }
    value = *portsc;
    if (!(value & PORT_PED) || !(value & PORT_PRC)) {
        return -egeneral;
    }
    *portsc = (value & PORT_PP) | PORT_PRC | PORT_WRC;
    (void)*portsc;
    g_pending_port = (uint8_t)(port + 1);
    xhci_release_slot(g_pending_slot); /* left by a failed enumeration */
    g_pending_slot = 0;
    g_pending_speed = 0;
    g_pending_depth = 0;
    g_pending_tt_slot = 0;
    g_pending_tt_port = 0;
    g_pending_route = 0;
    return esuccess;
}

static xhci_device_t *xhci_device_by_address(uint8_t address) {
    for (uint32_t slot = 1; slot <= g_max_slots; slot++) {
        if (g_devices[slot].active && g_devices[slot].address == address) {
            return &g_devices[slot];
        }
    }
    return NULL;
}

static xhci_device_t *xhci_pending_device(void) {
    if (g_pending_slot && g_devices[g_pending_slot].active) {
        return &g_devices[g_pending_slot];
    }
    if (!g_pending_port || g_pending_port > g_port_count) return NULL;
    uint8_t speed = g_pending_speed ? g_pending_speed : (uint8_t)(
        (*xhci_portsc(g_pending_port - 1) >> 10) & 0xFu);
    uint8_t slot = 0;
    if (speed < 1 || speed > 5 ||
        xhci_create_slot(g_pending_port, speed, &slot) != esuccess) {
        return NULL;
    }
    g_pending_slot = slot;
    return &g_devices[slot];
}

static int xhci_send_control_active(uint8_t address, int speed,
                             uint8_t endpoint_zero_max_packet,
                             usb_setup_packet_t packet, void *buffer,
                             size_t buffer_length) {
    xhci_device_t *device;
    if (address == 0) {
        device = xhci_pending_device();
        if (!device) return -enotfound;
        if (packet.Request == SET_ADDRESS &&
            (packet.RequestType & 0x80) == 0) {
            uint8_t new_address = (uint8_t)(packet.Value & 0x7Fu);
            if (!new_address || new_address > 127) return -egeneral;
            int rc = xhci_address_device(device->slot_id, 0);
            if (rc == esuccess) {
                device->address = new_address;
                g_pending_slot = 0;
            }
            return rc;
        }
    } else {
        device = xhci_device_by_address(address);
        if (!device) return -enotfound;
    }

    if (speed == USBMASTER_SPEED_HIGH) device->speed = 3;
    if (speed == USBMASTER_SPEED_SUPER) device->speed = 4;
    if (speed != USBMASTER_SPEED_SUPER &&
        (endpoint_zero_max_packet == 8 || endpoint_zero_max_packet == 16 ||
         endpoint_zero_max_packet == 32 || endpoint_zero_max_packet == 64)) {
        int rc = xhci_update_ep0_packet(device, endpoint_zero_max_packet);
        if (rc != esuccess) return rc;
    }
    return xhci_control_transfer(device, endpoint_zero_max_packet,
                                 packet, buffer, buffer_length);
}

static int xhci_hub_configure_active(uint8_t address, uint8_t port_count,
                                     uint8_t think_time) {
    xhci_device_t *device = xhci_device_by_address(address);
    if (!device) return -enotfound;
    uint32_t *input = (uint32_t *)device->input_context.virt;
    uint32_t *slot_context = xhci_context(device, 1);
    xhci_copy_context(slot_context,
                      (const uint32_t *)device->device_context.virt);
    input[0] = 0;
    input[1] = 1u; /* slot context only */
    slot_context[0] |= 1u << 26; /* Hub */
    slot_context[1] = (slot_context[1] & 0x00FFFFFFu) |
                      ((uint32_t)port_count << 24);
    /* TT think time is defined for high-speed hubs only. */
    if (device->speed == 3) {
        slot_context[2] = (slot_context[2] & ~(3u << 16)) |
                          ((uint32_t)(think_time & 3u) << 16);
    }
    slot_context[3] = 0;
    __sync_synchronize();
    return xhci_command(device->input_context.phys, 0,
                        TRB_TYPE(TRB_CONFIGURE_ENDPOINT) |
                        TRB_SLOT(device->slot_id), NULL);
}

static int xhci_hub_prepare_child_active(uint8_t hub_address,
                                         uint8_t hub_port, int speed) {
    xhci_device_t *hub = xhci_device_by_address(hub_address);
    if (!hub || !hub_port || hub->depth >= 5) return -enotfound;
    g_pending_port = hub->port;
    xhci_release_slot(g_pending_slot);
    g_pending_slot = 0;
    g_pending_depth = (uint8_t)(hub->depth + 1u);
    g_pending_route = hub->route |
        ((uint32_t)(hub_port > 15 ? 15 : hub_port) << (4u * hub->depth));
    g_pending_speed = speed == USBMASTER_SPEED_SUPER ? 4 :
                      speed == USBMASTER_SPEED_HIGH ? 3 :
                      speed == USBMASTER_SPEED_LOW ? 2 : 1;
    g_pending_tt_slot = 0;
    g_pending_tt_port = 0;
    /* Only low and full speed devices go through a translator. */
    if (speed == USBMASTER_SPEED_FULL || speed == USBMASTER_SPEED_LOW) {
        if (hub->speed == 3) { /* this hub does the translating */
            g_pending_tt_slot = hub->slot_id;
            g_pending_tt_port = hub_port;
        } else {               /* inherit from further up */
            g_pending_tt_slot = hub->tt_slot;
            g_pending_tt_port = hub->tt_port;
        }
    }
    return esuccess;
}

static void xhci_device_release_active(uint8_t address) {
    xhci_device_t *device = address ? xhci_device_by_address(address) : NULL;
    if (g_ready && device) xhci_release_slot(device->slot_id);
}

static int xhci_port_changed_active(int port) {
    if (!g_ready || port < 0 || (uint32_t)port >= g_port_count) return 0;
    volatile uint32_t *portsc = xhci_portsc((uint32_t)port);
    uint32_t value = *portsc;
    if (!(value & PORT_CSC)) return 0;
    *portsc = (value & PORT_PP) | PORT_CSC; /* write-1-to-clear */
    (void)*portsc;
    return 1;
}

static uint8_t xhci_endpoint_interval(int speed, uint8_t interval) {
    if (!interval) return 0;
    if (speed == USBMASTER_SPEED_HIGH || speed == USBMASTER_SPEED_SUPER) {
        return (uint8_t)(interval - 1);
    }
    uint8_t log = 3;
    uint32_t period = 8;
    uint32_t target = (uint32_t)interval * 8u;
    while (period < target && log < 10) {
        period <<= 1;
        log++;
    }
    return log;
}

static int xhci_interrupt_in_start_active(uint8_t address, int speed,
                                   uint8_t endpoint, uint8_t max_packet,
                                   uint8_t interval,
                                   xhci_interrupt_callback_t callback,
                                   void *context, uint32_t *handle) {
    if (!g_ready || !g_irq_ready || !callback || !handle ||
        !endpoint || endpoint > 15 || !max_packet || max_packet > 64 ||
        !interval || max_packet > USB_RQ_REPORT_MAX ||
        speed < USBMASTER_SPEED_FULL || speed > USBMASTER_SPEED_SUPER ||
        ((speed == USBMASTER_SPEED_HIGH ||
          speed == USBMASTER_SPEED_SUPER) && interval > 16)) {
        return -eunsupported;
    }
    xhci_device_t *device = xhci_device_by_address(address);
    if (!device) return -enotfound;
    if (__sync_lock_test_and_set(&g_endpoint_busy, 1)) return -ebusy;

    int index = -1;
    for (int i = 0; i < XHCI_MAX_INT_EPS; i++) {
        if (!g_interrupt_eps[i].active) { index = i; break; }
    }
    if (index < 0) {
        __sync_lock_release(&g_endpoint_busy);
        return -eallocfail;
    }

    xhci_interrupt_ep_t *ep = &g_interrupt_eps[index];
    if (xhci_dma_alloc(&ep->ring.ring,
                       XHCI_RING_TRBS * sizeof(xhci_trb_t), 64) != esuccess ||
        xhci_dma_alloc(&ep->buffer, max_packet, 64) != esuccess) {
        if (ep->ring.ring.virt) g_api->dma_free(&ep->ring.ring);
        if (ep->buffer.virt) g_api->dma_free(&ep->buffer);
        __sync_lock_release(&g_endpoint_busy);
        return -eallocfail;
    }
    ep->ring.count = XHCI_RING_TRBS;
    ep->ring.enqueue = 0;
    ep->ring.cycle = 1;
    xhci_ring_link(&ep->ring);
    ep->slot = device->slot_id;
    ep->endpoint_id = (uint8_t)(endpoint * 2u + 1u);
    ep->max_packet = max_packet;
    ep->failed = 0;
    ep->errors = 0;
    ep->needs_recovery = 0;
    ep->callback = callback;
    ep->context = context;
    if (!ep->generation) ep->generation = 1;

    uint32_t *input = (uint32_t *)device->input_context.virt;
    uint32_t *slot_context = xhci_context(device, 1);
    uint32_t *output = (uint32_t *)device->device_context.virt;
    xhci_copy_context(slot_context, output);
    uint32_t entries = (slot_context[0] >> 27) & 0x1Fu;
    if (entries < ep->endpoint_id) {
        slot_context[0] = (slot_context[0] & ~(0x1Fu << 27)) |
                          ((uint32_t)ep->endpoint_id << 27);
    }
    input[0] = 0;
    input[1] = 1u | (1u << ep->endpoint_id);
    uint32_t *endpoint_context = xhci_context(
        device, (unsigned)ep->endpoint_id + 1u);
    for (uint32_t i = 0; i < g_context_size / sizeof(uint32_t); i++) {
        endpoint_context[i] = 0;
    }
    endpoint_context[0] =
        (uint32_t)xhci_endpoint_interval(speed, interval) << 16;
    endpoint_context[1] = (3u << 1) | (7u << 3) |
                          ((uint32_t)max_packet << 16);
    endpoint_context[2] = (uint32_t)ep->ring.ring.phys | 1u;
    /* Average TRB length, and Max ESIT Payload (needed for periodic
     * bandwidth scheduling). */
    endpoint_context[4] = max_packet | ((uint32_t)max_packet << 16);
    __sync_synchronize();
    int rc = xhci_command(device->input_context.phys, 0,
                          TRB_TYPE(TRB_CONFIGURE_ENDPOINT) |
                          TRB_SLOT(device->slot_id), NULL);
    if (rc != esuccess) {
        ep->generation = usb_generation_next(ep->generation);
        g_api->dma_free(&ep->ring.ring);
        g_api->dma_free(&ep->buffer);
        ep->callback = NULL;
        ep->context = NULL;
        __sync_lock_release(&g_endpoint_busy);
        return rc;
    }
    ep->active = 1;
    xhci_rearm_interrupt(ep);
    *handle = usb_handle_make(ep->generation, (unsigned)index);
    __sync_lock_release(&g_endpoint_busy);
    return esuccess;
}

/* Fills the input context for a Configure Endpoint that drops one endpoint.
 * The slot context must be valid and flagged as added (xHCI 4.6.6). */
static void xhci_prepare_drop(xhci_device_t *device, uint8_t endpoint_id) {
    uint32_t *input = (uint32_t *)device->input_context.virt;
    uint32_t *slot_context = xhci_context(device, 1);
    xhci_copy_context(slot_context,
                      (const uint32_t *)device->device_context.virt);
    uint32_t last = 1; /* EP0 */
    for (int i = 0; i < XHCI_MAX_INT_EPS; i++) {
        const xhci_interrupt_ep_t *ep = &g_interrupt_eps[i];
        if (ep->active && ep->slot == device->slot_id &&
            ep->endpoint_id != endpoint_id && ep->endpoint_id > last) {
            last = ep->endpoint_id;
        }
    }
    for (uint32_t id = 2; id < 32; id++) {
        if (g_bulk_eps[device->slot_id][id].active && id != endpoint_id &&
            id > last) {
            last = id;
        }
    }
    slot_context[0] = (slot_context[0] & ~(0x1Fu << 27)) | (last << 27);
    slot_context[3] = 0;
    input[0] = 1u << endpoint_id;
    input[1] = 1u;
    __sync_synchronize();
}

static int xhci_interrupt_in_stop_active(uint32_t handle) {
    int index = usb_handle_slot(handle, XHCI_MAX_INT_EPS);
    if (index < 0) return -enotfound;
    if (__sync_lock_test_and_set(&g_endpoint_busy, 1)) return -ebusy;
    xhci_interrupt_ep_t *ep = &g_interrupt_eps[index];
    if (!ep->active || ep->generation != usb_handle_generation(handle)) {
        __sync_lock_release(&g_endpoint_busy);
        return -enotfound;
    }
    xhci_device_t *device = &g_devices[ep->slot];
    uint32_t state = xhci_endpoint_state(ep->slot, ep->endpoint_id);
    uint32_t type = state == 2u ? TRB_RESET_ENDPOINT :   /* Halted */
                    state == 1u ? TRB_STOP_ENDPOINT : 0; /* Running */
    int rc = esuccess;
    if (type) {
        rc = xhci_command(0, 0, TRB_TYPE(type) | TRB_SLOT(ep->slot) |
                          TRB_EP(ep->endpoint_id), NULL);
    }
    if (rc != esuccess) {
        __sync_lock_release(&g_endpoint_busy);
        return rc;
    }
    xhci_prepare_drop(device, ep->endpoint_id);
    rc = xhci_command(device->input_context.phys, 0,
                      TRB_TYPE(TRB_CONFIGURE_ENDPOINT) |
                      TRB_SLOT(ep->slot), NULL);
    if (rc == esuccess) {
        ep->active = 0;
        __sync_synchronize();
        g_api->dma_free(&ep->ring.ring);
        g_api->dma_free(&ep->buffer);
        ep->callback = NULL;
        ep->context = NULL;
        ep->generation = usb_generation_next(ep->generation);
    }
    __sync_lock_release(&g_endpoint_busy);
    return rc;
}

static int xhci_interrupt_in_bind_port_active(uint32_t handle, uint8_t port) {
    int index = usb_handle_slot(handle, XHCI_MAX_INT_EPS);
    if (index < 0 || port >= g_port_count) return -enotfound;
    xhci_interrupt_ep_t *ep = &g_interrupt_eps[index];
    if (!ep->active || ep->generation != usb_handle_generation(handle) ||
        !g_devices[ep->slot].active ||
        g_devices[ep->slot].port != (uint8_t)(port + 1u)) {
        return -enotfound;
    }
    return (*xhci_portsc(port) & PORT_CCS) ? esuccess : -edisconnect;
}

static int xhci_bulk_endpoint_prepare(xhci_device_t *device,
                                      uint8_t endpoint_address,
                                      uint16_t max_packet,
                                      xhci_bulk_ep_t **out_ep,
                                      uint8_t *out_endpoint_id) {
    uint8_t endpoint_number = endpoint_address & 0x0Fu;
    uint8_t endpoint_id = (uint8_t)(endpoint_number * 2u +
                                    ((endpoint_address >> 7) & 1u));
    if (!device || !endpoint_number || endpoint_id > 31 || !max_packet) {
        return -eunsupported;
    }
    if (__sync_lock_test_and_set(&g_endpoint_busy, 1)) return -ebusy;
    xhci_bulk_ep_t *ep = &g_bulk_eps[device->slot_id][endpoint_id];
    if (!ep->active) {
        if (xhci_dma_alloc(&ep->ring.ring,
                           XHCI_RING_TRBS * sizeof(xhci_trb_t), 64) !=
            esuccess) {
            __sync_lock_release(&g_endpoint_busy);
            return -eallocfail;
        }
        ep->ring.count = XHCI_RING_TRBS;
        ep->ring.enqueue = 0;
        ep->ring.cycle = 1;
        xhci_ring_link(&ep->ring);

        uint32_t *input = (uint32_t *)device->input_context.virt;
        uint32_t *slot_context = xhci_context(device, 1);
        uint32_t *output = (uint32_t *)device->device_context.virt;
        xhci_copy_context(slot_context, output);
        uint32_t entries = (slot_context[0] >> 27) & 0x1Fu;
        if (entries < endpoint_id) {
            slot_context[0] = (slot_context[0] & ~(0x1Fu << 27)) |
                             ((uint32_t)endpoint_id << 27);
        }
        input[0] = 0;
        input[1] = 1u | (1u << endpoint_id);
        uint32_t *endpoint_context = xhci_context(
            device, (unsigned)endpoint_id + 1u);
        for (uint32_t i = 0; i < g_context_size / sizeof(uint32_t); i++) {
            endpoint_context[i] = 0;
        }
        uint32_t endpoint_type = (endpoint_address & 0x80u) ? 6u : 2u;
        endpoint_context[1] = (3u << 1) | (endpoint_type << 3) |
                              ((uint32_t)max_packet << 16);
        endpoint_context[2] = (uint32_t)ep->ring.ring.phys | 1u;
        endpoint_context[4] = max_packet;
        __sync_synchronize();
        int rc = xhci_command(device->input_context.phys, 0,
                              TRB_TYPE(TRB_CONFIGURE_ENDPOINT) |
                              TRB_SLOT(device->slot_id), NULL);
        if (rc != esuccess) {
            g_api->dma_free(&ep->ring.ring);
            *ep = (xhci_bulk_ep_t){0};
            __sync_lock_release(&g_endpoint_busy);
            return rc;
        }
        ep->max_packet = max_packet;
        ep->active = 1;
    } else if (ep->max_packet != max_packet) {
        __sync_lock_release(&g_endpoint_busy);
        return -eunsupported;
    }
    __sync_lock_release(&g_endpoint_busy);
    *out_ep = ep;
    *out_endpoint_id = endpoint_id;
    return esuccess;
}

static int xhci_bulk_transfer_active(uint8_t address, int speed,
                              uint8_t endpoint_address,
                              uint16_t max_packet, void *buffer,
                              size_t buffer_length, size_t *transferred) {
    if (!g_ready || !buffer || !buffer_length ||
        buffer_length > 0x10000u ||
        speed < USBMASTER_SPEED_FULL || speed > USBMASTER_SPEED_SUPER ||
        !(endpoint_address & 0x0Fu) || !max_packet || max_packet > 1024) {
        return -eunsupported;
    }
    xhci_device_t *device = xhci_device_by_address(address);
    if (!device) return -enotfound;
    xhci_bulk_ep_t *ep = NULL;
    uint8_t endpoint_id = 0;
    int rc = xhci_bulk_endpoint_prepare(device, endpoint_address,
                                        max_packet, &ep, &endpoint_id);
    if (rc != esuccess) return rc;
    if (__sync_lock_test_and_set(&g_transaction_busy, 1)) return -ebusy;

    dma_buffer_t data = {0};
    /* A TRB buffer must not cross a 64 KiB boundary. Aligning to the next
     * power of two at or above the length guarantees that up to 64 KiB. */
    size_t align = 64;
    while (align < buffer_length) align <<= 1;
    if (xhci_dma_alloc(&data, buffer_length, align) != esuccess) {
        __sync_lock_release(&g_transaction_busy);
        return -eallocfail;
    }
    if (!(endpoint_address & 0x80u)) {
        for (size_t i = 0; i < buffer_length; i++) {
            ((uint8_t *)data.virt)[i] = ((const uint8_t *)buffer)[i];
        }
    }
    xhci_trb_t *trb = xhci_ring_put(
        &ep->ring, data.phys, (uint32_t)buffer_length,
        TRB_TYPE(TRB_NORMAL) | TRB_IOC);
    uint64_t trb_phys = ep->ring.ring.phys +
        (uint64_t)(trb - (xhci_trb_t *)ep->ring.ring.virt) *
        sizeof(xhci_trb_t);
    xhci_sync_begin(3, trb_phys, device->slot_id, endpoint_id);
    g_doorbells[device->slot_id] = endpoint_id;
    rc = xhci_wait_sync();
    size_t actual = buffer_length;
    if (rc != -etimeout && g_sync_residual <= buffer_length) {
        actual -= g_sync_residual;
    } else {
        actual = 0;
    }
    if (rc == esuccess && (endpoint_address & 0x80u)) {
        for (size_t i = 0; i < actual; i++) {
            ((uint8_t *)buffer)[i] = ((const uint8_t *)data.virt)[i];
        }
    }
    if (transferred) *transferred = actual;
    int keep_data = 0;
    if (rc != esuccess) {
        keep_data = xhci_recover_ring_locked(device->slot_id, endpoint_id,
                                             &ep->ring, 0) != esuccess;
    }
    if (!keep_data) g_api->dma_free(&data);
    __sync_lock_release(&g_transaction_busy);
    return rc;
}

static int xhci_endpoint_reset_active(uint8_t address,
                                      uint8_t endpoint_address) {
    xhci_device_t *device = xhci_device_by_address(address);
    if (!g_ready || !device) return -enotfound;
    uint8_t number = endpoint_address & 0x0Fu;
    uint8_t endpoint_id = (uint8_t)(number * 2u +
                                    ((endpoint_address >> 7) & 1u));
    if (!number) return -eunsupported;
    if (__sync_lock_test_and_set(&g_endpoint_busy, 1)) return -ebusy;
    xhci_bulk_ep_t *ep = &g_bulk_eps[device->slot_id][endpoint_id];
    int rc = esuccess;
    if (ep->active) {
        /* Drop it; the next transfer adds it again with a fresh ring and
         * sequence number 0. */
        xhci_prepare_drop(device, endpoint_id);
        rc = xhci_command(device->input_context.phys, 0,
                          TRB_TYPE(TRB_CONFIGURE_ENDPOINT) |
                          TRB_SLOT(device->slot_id), NULL);
        if (rc == esuccess) {
            g_api->dma_free(&ep->ring.ring);
            *ep = (xhci_bulk_ep_t){0};
        }
    }
    __sync_lock_release(&g_endpoint_busy);
    return rc;
}

/* Thread context only: restarts interrupt endpoints after transfer errors. */
static void xhci_service_active(void) {
    if (!g_ready) return;
    xhci_drain_events();
    if (__sync_lock_test_and_set(&g_endpoint_busy, 1)) return;
    for (int i = 0; i < XHCI_MAX_INT_EPS; i++) {
        xhci_interrupt_ep_t *ep = &g_interrupt_eps[i];
        if (!ep->active || ep->failed || !ep->needs_recovery ||
            !g_devices[ep->slot].active) {
            continue;
        }
        if (__sync_lock_test_and_set(&g_transaction_busy, 1)) continue;
        /* 4 = USB Transaction Error: retry with the toggle preserved. */
        int transaction_error = ep->error_code == 4;
        int rc = xhci_recover_ring_locked(ep->slot, ep->endpoint_id,
                                          &ep->ring, transaction_error);
        __sync_lock_release(&g_transaction_busy);
        if (rc == esuccess && !transaction_error) {
            /* The host toggle is now 0, so the device's must be too. */
            usb_setup_packet_t clear = {
                .RequestType = 0x02,
                .Request = CLEAR_FEATURE,
                .Value = 0, /* ENDPOINT_HALT */
                .Index = (uint16_t)((ep->endpoint_id >> 1) | 0x80u),
                .Length = 0
            };
            rc = xhci_control_transfer(&g_devices[ep->slot], 0, clear,
                                       NULL, 0);
        }
        if (rc == esuccess) {
            ep->needs_recovery = 0;
            xhci_rearm_interrupt(ep);
        } else if (++ep->errors >= XHCI_TRANSFER_ERROR_LIMIT) {
            ep->failed = 1;
            if (ep->callback) ep->callback(ep->context, NULL, 0);
        }
    }
    __sync_lock_release(&g_endpoint_busy);
}

static int xhci_bios_handoff(uint32_t hccparams1) {
    uint32_t offset = (hccparams1 >> 16) & 0xFFFFu;
    if (!offset) return esuccess;
    for (unsigned count = 0; count < 64 && offset; count++) {
        volatile uint32_t *cap = (volatile uint32_t *)(g_regs + offset * 4u);
        uint32_t header = *cap;
        if ((header & 0xFFu) == 1) {
            uint32_t ownership = header | (1u << 24);
            *cap = ownership;
            (void)*cap;
            uint64_t start = xhci_now_ms();
            uint32_t spins = 0;
            while (*cap & (1u << 16)) {
                if (xhci_now_ms() - start > 1000 ||
                    ++spins > 20000000u) return -etimeout;
            }
            volatile uint32_t *control = cap + 1;
            *control &= ~0xFFFFu;
            (void)*control;
            return esuccess;
        }
        uint32_t next = (header >> 8) & 0xFFu;
        if (!next) return esuccess;
        offset += next;
    }
    return -egeneral;
}

static void xhci_read_port_protocols(uint32_t hccparams1) {
    uint32_t offset = (hccparams1 >> 16) & 0xFFFFu;
    for (unsigned count = 0; count < 64 && offset; count++) {
        uint64_t address = (uint64_t)offset * 4u;
        if (address + 12u > g_regs_size) return;
        volatile uint32_t *cap = (volatile uint32_t *)(g_regs + address);
        uint32_t header = cap[0];
        if ((header & 0xFFu) == 2u) {
            uint32_t revision = header >> 24;
            uint32_t ports = cap[2];
            uint32_t first = ports & 0xFFu;
            uint32_t number = (ports >> 8) & 0xFFu;
            if (revision >= 3 && first && number &&
                first <= g_port_count && number <= g_port_count - first + 1u) {
                for (uint32_t port = first - 1u;
                     port < first - 1u + number; port++) {
                    g_port_usb3[port] = 1;
                }
            }
        }
        uint32_t next = (header >> 8) & 0xFFu;
        if (!next) return;
        offset += next;
    }
}

static int xhci_setup_dma(uint32_t hcsparams2) {
    if (xhci_dma_alloc(&g_dcbaa, 4096, 4096) != esuccess ||
        xhci_dma_alloc(&g_command_ring,
                       XHCI_CMD_TRBS * sizeof(xhci_trb_t), 64) != esuccess ||
        xhci_dma_alloc(&g_event_ring,
                       XHCI_EVENT_TRBS * sizeof(xhci_trb_t), 64) != esuccess ||
        xhci_dma_alloc(&g_erst, sizeof(xhci_erst_entry_t), 64) != esuccess) {
        return -eallocfail;
    }
    g_commands.ring = g_command_ring;
    g_commands.count = XHCI_CMD_TRBS;
    g_commands.enqueue = 0;
    g_commands.cycle = 1;
    xhci_ring_link(&g_commands);
    g_event_dequeue = 0;
    g_event_cycle = 1;

    uint32_t scratch_hi = (hcsparams2 >> 21) & 0x1Fu;
    uint32_t scratch_lo = (hcsparams2 >> 27) & 0x1Fu;
    g_scratch_count = (scratch_hi << 5) | scratch_lo;
    if (g_scratch_count > XHCI_MAX_SCRATCHPADS) return -eunsupported;
    if (g_scratch_count) {
        if (xhci_dma_alloc(&g_scratch_array,
                           (size_t)g_scratch_count * sizeof(uint64_t),
                           64) != esuccess) return -eallocfail;
        uint64_t *pointers = (uint64_t *)g_scratch_array.virt;
        for (uint32_t i = 0; i < g_scratch_count; i++) {
            if (xhci_dma_alloc(&g_scratchpads[i], 4096, 4096) != esuccess) {
                return -eallocfail;
            }
            pointers[i] = g_scratchpads[i].phys;
        }
        ((uint64_t *)g_dcbaa.virt)[0] = g_scratch_array.phys;
    }

    xhci_erst_entry_t *entry = (xhci_erst_entry_t *)g_erst.virt;
    entry->address = g_event_ring.phys;
    entry->size = XHCI_EVENT_TRBS;
    entry->reserved = 0;
    __sync_synchronize();
    return esuccess;
}

static void xhci_free_dma(void) {
    for (uint32_t i = 0; i < g_scratch_count &&
         i < XHCI_MAX_SCRATCHPADS; i++) {
        if (g_scratchpads[i].virt) g_api->dma_free(&g_scratchpads[i]);
    }
    if (g_scratch_array.virt) g_api->dma_free(&g_scratch_array);
    if (g_erst.virt) g_api->dma_free(&g_erst);
    if (g_event_ring.virt) g_api->dma_free(&g_event_ring);
    if (g_command_ring.virt) g_api->dma_free(&g_command_ring);
    if (g_dcbaa.virt) g_api->dma_free(&g_dcbaa);
}

static int xhci_stop_controller(void) {
    g_ready = 0;
    g_intr0[0] = 0;
    g_op[0] &= ~(XHCI_CMD_RUN | XHCI_CMD_INTE);
    (void)g_op[0];
    return xhci_wait_mask(&g_op[1], XHCI_STS_HALTED,
                          XHCI_STS_HALTED, 1000);
}

static xhci_controller_state_t *xhci_state_enter(unsigned index) {
    while (__sync_lock_test_and_set(&g_state_busy, 1)) {
        while (g_state_busy) __asm__ volatile("pause");
    }
    xhci_controller_state_t *previous = g_state;
    g_state = g_xhci[index];
    return previous;
}

/* Caller holds g_state_busy. Handles interrupts that arrived for a
 * controller other than the one selected at the time. */
static void xhci_service_deferred(void) {
    for (unsigned i = 0; i < g_xhci_count; i++) {
        xhci_controller_state_t *state = g_xhci[i];
        if (!state->deferred_irq || !state->ready) continue;
        state->deferred_irq = 0;
        xhci_controller_state_t *active = g_state;
        g_state = state;
        xhci_drain_events();
        g_state = active;
    }
}

static int xhci_any_deferred(void) {
    for (unsigned i = 0; i < g_xhci_count; i++) {
        if (g_xhci[i]->deferred_irq && g_xhci[i]->ready) return 1;
    }
    return 0;
}

static void xhci_state_leave(xhci_controller_state_t *previous) {
    for (;;) {
        xhci_service_deferred();
        g_state = previous;
        __sync_lock_release(&g_state_busy);
        if (!xhci_any_deferred()) return;
        if (__sync_lock_test_and_set(&g_state_busy, 1)) return;
    }
}

static int xhci_irq_instance(xhci_controller_state_t *state) {
    if (!state->ready) return -1;
    if (g_state_busy) {
        if (g_state == state) return xhci_irq_active();
        if (!state->msi && !(state->intr0[0] & XHCI_IMAN_IP)) return -1;
        state->deferred_irq = 1;
        state->intr0[0] = XHCI_IMAN_IP | XHCI_IMAN_IE;
        (void)state->intr0[0];
        return 1;
    }
    xhci_controller_state_t *previous = xhci_state_enter(state->index);
    int rc = xhci_irq_active();
    xhci_state_leave(previous);
    return rc;
}

/* The PIC handler has no context argument, so it asks every controller that
 * fell back to a legacy line. */
static int xhci_irq_legacy(void) {
    int result = -1;
    for (unsigned i = 0; i < g_xhci_count; i++) {
        if (!g_xhci[i]->legacy_irq) continue;
        int rc = xhci_irq_instance(g_xhci[i]);
        if (rc != -1) result = rc;
    }
    return result;
}

static int xhci_controller_count(void) {
    return (int)g_xhci_count;
}

static int xhci_hc_valid(int hc) {
    return hc >= 0 && (unsigned)hc < g_xhci_count;
}

static int xhci_get_port_count(int hc) {
    if (!xhci_hc_valid(hc)) return 0;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_get_port_count_active();
    xhci_state_leave(previous);
    return rc;
}

static int xhci_get_port_connected(int hc, int port) {
    if (!xhci_hc_valid(hc)) return pdisconnected;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_get_port_connected_active(port);
    xhci_state_leave(previous);
    return rc;
}

static int xhci_get_port_speed(int hc, int port) {
    if (!xhci_hc_valid(hc)) return -1;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_get_port_speed_active(port);
    xhci_state_leave(previous);
    return rc;
}

static int xhci_enable_port(int hc, int port) {
    if (!xhci_hc_valid(hc)) return -enotfound;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_enable_port_active(port);
    xhci_state_leave(previous);
    return rc;
}

static int xhci_send_control(int hc, uint8_t address, int speed, uint8_t max_packet,
                             usb_setup_packet_t packet, void *buffer,
                             size_t buffer_length) {
    if (!xhci_hc_valid(hc)) return -enotfound;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_send_control_active(address, speed, max_packet, packet, buffer,
                                      buffer_length);
    xhci_state_leave(previous);
    return rc;
}

static int xhci_interrupt_in_start(int hc, uint8_t address, int speed,
        uint8_t endpoint, uint8_t max_packet, uint8_t interval,
        xhci_interrupt_callback_t callback, void *context, uint32_t *handle) {
    if (!xhci_hc_valid(hc)) return -enotfound;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_interrupt_in_start_active(address, speed, endpoint,
        max_packet, interval, callback, context, handle);
    xhci_state_leave(previous);
    return rc;
}

static int xhci_interrupt_in_stop(int hc, uint32_t handle) {
    if (!xhci_hc_valid(hc)) return -enotfound;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_interrupt_in_stop_active(handle);
    xhci_state_leave(previous);
    return rc;
}

static int xhci_interrupt_in_bind_port(int hc, uint32_t handle, uint8_t port) {
    if (!xhci_hc_valid(hc)) return -enotfound;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_interrupt_in_bind_port_active(handle, port);
    xhci_state_leave(previous);
    return rc;
}

static int xhci_bulk_transfer(int hc, uint8_t address, int speed,
        uint8_t endpoint_address, uint16_t max_packet, void *buffer,
        size_t buffer_length, size_t *transferred) {
    if (!xhci_hc_valid(hc)) return -enotfound;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_bulk_transfer_active(address, speed, endpoint_address,
        max_packet, buffer, buffer_length, transferred);
    xhci_state_leave(previous);
    return rc;
}

static int xhci_endpoint_reset(int hc, uint8_t address, uint8_t endpoint_address) {
    if (!xhci_hc_valid(hc)) return -enotfound;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_endpoint_reset_active(address, endpoint_address);
    xhci_state_leave(previous);
    return rc;
}

static int xhci_hub_configure(int hc, uint8_t address, uint8_t port_count,
                              uint8_t think_time) {
    if (!xhci_hc_valid(hc)) return -enotfound;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_hub_configure_active(address, port_count, think_time);
    xhci_state_leave(previous);
    return rc;
}

static int xhci_hub_prepare_child(int hc, uint8_t address, uint8_t port, int speed) {
    if (!xhci_hc_valid(hc)) return -enotfound;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_hub_prepare_child_active(address, port, speed);
    xhci_state_leave(previous);
    return rc;
}

static void xhci_device_release(int hc, uint8_t address) {
    if (!xhci_hc_valid(hc)) return;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    xhci_device_release_active(address);
    xhci_state_leave(previous);
}

static int xhci_port_changed(int hc, int port) {
    if (!xhci_hc_valid(hc)) return 0;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    int rc = xhci_port_changed_active(port);
    xhci_state_leave(previous);
    return rc;
}

static void xhci_service(int hc) {
    if (!xhci_hc_valid(hc)) return;
    xhci_controller_state_t *previous = xhci_state_enter((unsigned)hc);
    xhci_service_active();
    xhci_state_leave(previous);
}

static void xhci_msi(void *ctx) {
    (void)xhci_irq_instance((xhci_controller_state_t *)ctx);
}

/* PCI interrupt_line is a legacy PIC number and generally does not match the
 * I/O APIC input on real boards, so prefer message-signalled interrupts. */
static void xhci_setup_irq(const sqrm_kernel_api_t *api) {
    g_msi = 1;
    g_irq_ready = 1;
    if (api->pci_msix_enable && api->pci_msix_set_handler &&
        api->pci_msix_enable(g_pci, 1) == 0) {
        if (api->pci_msix_set_handler(g_pci, 0, xhci_msi, g_state) == 0) {
            xhci_log("[XHCI] Using MSI-X.\n");
            return;
        }
        if (api->pci_msix_disable) api->pci_msix_disable(g_pci);
    }
    if (api->pci_msi_enable &&
        api->pci_msi_enable(g_pci, xhci_msi, g_state) == 0) {
        xhci_log("[XHCI] Using MSI.\n");
        return;
    }
    g_msi = 0;
    if (g_pci->interrupt_line < 16 &&
        api->register_shared_irq(g_pci->interrupt_line, xhci_irq_legacy,
                                 0x3u) == 0) {
        g_state->legacy_irq = 1;
        xhci_log("[XHCI] No MSI; using the legacy IRQ line.\n");
        return;
    }
    g_irq_ready = 0;
    xhci_log("[XHCI] IRQ unavailable; interrupt endpoints disabled.\n");
}

static void *xhci_kzalloc(size_t size) {
    void *memory = g_api->kmalloc(size);
    if (memory) {
        volatile uint8_t *bytes = (volatile uint8_t *)memory;
        for (size_t i = 0; i < size; i++) bytes[i] = 0;
    }
    return memory;
}

static int xhci_init_controller(const sqrm_kernel_api_t *api,
                                pci_device_t *controller) {
    g_pci = controller;
    xhci_log("[XHCI] Initializing controller ");
    xhci_log_hex32(((uint32_t)g_pci->bus << 16) |
                   ((uint32_t)g_pci->device << 8) | g_pci->function);
    xhci_log("\n");

    uint64_t bar = api->pci_get_bar_phys(g_pci, 0);
    uint64_t bar_size = api->pci_get_bar_size64(g_pci, 0);
    if (!bar || bar_size < 0x1000) return -ebarnotio;
    api->pci_enable_memory_space(g_pci);
    api->pci_enable_bus_mastering(g_pci);
    g_regs_size = bar_size;
    g_regs = (volatile uint8_t *)api->ioremap(bar, (size_t)bar_size);
    if (!g_regs) return -ebarnotio;

    uint32_t cap_header = *(volatile uint32_t *)g_regs;
    uint32_t caplength = cap_header & 0xFFu;
    uint32_t version = cap_header >> 16;
    uint32_t hcsparams1 = *(volatile uint32_t *)(g_regs + 4);
    uint32_t hcsparams2 = *(volatile uint32_t *)(g_regs + 8);
    uint32_t hccparams1 = *(volatile uint32_t *)(g_regs + 16);
    uint32_t dboff = *(volatile uint32_t *)(g_regs + 20) & ~3u;
    uint32_t rtsoff = *(volatile uint32_t *)(g_regs + 24) & ~0x1Fu;
    if (caplength < 0x20 || version < 0x0090 ||
        caplength >= bar_size ||
        (uint64_t)dboff +
            ((uint64_t)(hcsparams1 & 0xFFu) + 1u) * 4u > bar_size ||
        rtsoff + 0x40u > bar_size ||
        (uint64_t)caplength + 0x400u +
            (uint64_t)((hcsparams1 >> 24) & 0xFFu) * 0x10u > bar_size) {
        return -egeneral;
    }
    g_op = (volatile uint32_t *)(g_regs + caplength);
    g_doorbells = (volatile uint32_t *)(g_regs + dboff);
    g_intr0 = (volatile uint32_t *)(g_regs + rtsoff + 0x20);
    g_ports = (volatile uint8_t *)g_op + 0x400;
    g_port_count = (hcsparams1 >> 24) & 0xFFu;
    g_max_slots = hcsparams1 & 0xFFu;
    if (g_port_count > XHCI_MAX_PORTS) g_port_count = XHCI_MAX_PORTS;
    if (g_max_slots > XHCI_MAX_SLOTS) g_max_slots = XHCI_MAX_SLOTS;
    if (!g_port_count || !g_max_slots) return -egeneral;
    g_devices = (xhci_device_t *)xhci_kzalloc(
        (g_max_slots + 1u) * sizeof(*g_devices));
    g_bulk_eps = (xhci_bulk_ep_t (*)[32])xhci_kzalloc(
        (g_max_slots + 1u) * sizeof(*g_bulk_eps));
    if (!g_devices || !g_bulk_eps) return -eallocfail;
    g_context_size = (hccparams1 & (1u << 2)) ? 64 : 32;
    xhci_read_port_protocols(hccparams1);

    xhci_log("[XHCI] PCI controller found; handing off from firmware.\n");
    int rc = xhci_bios_handoff(hccparams1);
    if (rc != esuccess) return rc;
    g_op[1] = 0xFFFFFFFFu;
    g_intr0[0] = XHCI_IMAN_IP;
    (void)g_intr0[0];
    g_intr0[2] = 0;
    uint32_t command = g_op[0] & ~(XHCI_CMD_RUN | XHCI_CMD_INTE);
    g_op[0] = command;
    rc = xhci_wait_mask(&g_op[1], XHCI_STS_HALTED, XHCI_STS_HALTED, 1000);
    if (rc != esuccess) return rc;
    g_op[0] |= XHCI_CMD_RESET;
    rc = xhci_wait_mask(&g_op[0], XHCI_CMD_RESET, 0, 1000);
    if (rc != esuccess) return rc;
    rc = xhci_wait_mask(&g_op[1], XHCI_STS_CNR, 0, 1000);
    if (rc != esuccess) return rc;
    if (!(g_op[2] & 1u)) return -eunsupported;

    rc = xhci_setup_dma(hcsparams2);
    if (rc != esuccess) {
        xhci_free_dma();
        return rc;
    }
    g_op[0x38 / 4] = g_max_slots;
    uint64_t *dcbaa = (uint64_t *)g_dcbaa.virt;
    g_op[0x30 / 4] = (uint32_t)g_dcbaa.phys;
    g_op[0x34 / 4] = (uint32_t)(g_dcbaa.phys >> 32);
    g_op[0x18 / 4] = (uint32_t)g_command_ring.phys | 1u;
    g_op[0x1C / 4] = (uint32_t)(g_command_ring.phys >> 32);
    (void)dcbaa;

    g_intr0[1] = 0;
    g_intr0[2] = 1;
    g_intr0[4] = (uint32_t)g_erst.phys;
    g_intr0[5] = (uint32_t)(g_erst.phys >> 32);
    uint64_t event_dequeue = g_event_ring.phys;
    g_intr0[6] = (uint32_t)event_dequeue;
    g_intr0[7] = (uint32_t)(event_dequeue >> 32);
    (void)g_intr0[7];
    __sync_synchronize();

    xhci_setup_irq(api);
    g_ready = 1;
    g_intr0[0] = XHCI_IMAN_IP;
    g_op[1] = 0xFFFFFFFFu;
    (void)g_intr0[0];
    (void)g_op[1];
    if (g_irq_ready) g_intr0[0] = XHCI_IMAN_IE;
    g_op[0] = XHCI_CMD_RUN | (g_irq_ready ? XHCI_CMD_INTE : 0);
    rc = xhci_wait_mask(&g_op[1], XHCI_STS_HALTED, 0, 1000);
    if (rc != esuccess) {
        if (xhci_stop_controller() == esuccess) xhci_free_dma();
        return rc;
    }

    for (uint32_t port = 0; port < g_port_count; port++) {
        uint32_t portsc = *xhci_portsc(port);
        xhci_log("[XHCI] Controller ");
        xhci_log_hex32(g_state->index);
        xhci_log(" root port ");
        xhci_log_hex32(port + 1u);
        xhci_log(" PORTSC=");
        xhci_log_hex32(portsc);
        xhci_log("\n");
    }

    return esuccess;
}

static int xhci_publish(const sqrm_kernel_api_t *api) {
    static const xhci_hc_api_t hc_api = {
        .controller_count = xhci_controller_count,
        .send_control = xhci_send_control,
        .get_port_count = xhci_get_port_count,
        .get_port_connected = xhci_get_port_connected,
        .get_port_speed = xhci_get_port_speed,
        .enable_port = xhci_enable_port,
        .interrupt_in_start = xhci_interrupt_in_start,
        .bulk_transfer = xhci_bulk_transfer,
        .endpoint_reset = xhci_endpoint_reset
    };
    static const xhci_endpoint_api_t endpoint_api = {
        xhci_interrupt_in_stop, xhci_interrupt_in_bind_port
    };
    static const xhci_hub_api_t hub_api = {
        xhci_hub_configure, xhci_hub_prepare_child
    };
    static const xhci_hotplug_api_t hotplug_api = {
        xhci_device_release, xhci_port_changed, xhci_service
    };
    if (api->sqrm_service_register("xhci_hc_ep", &endpoint_api,
                                   sizeof(endpoint_api)) != 0 ||
        api->sqrm_service_register("xhci_hc", &hc_api,
                                   sizeof(hc_api)) != 0) {
        return -egeneral;
    }
    if (api->sqrm_service_register("xhci_hc_hub", &hub_api,
                                   sizeof(hub_api)) != 0) {
        xhci_log("[XHCI] Hub service not published.\n");
    }
    if (api->sqrm_service_register("xhci_hc_dev", &hotplug_api,
                                   sizeof(hotplug_api)) != 0) {
        xhci_log("[XHCI] Hotplug service not published.\n");
    }
    xhci_log("[XHCI] Root-port service ready.\n");
    return esuccess;
}

static int xhci_is_controller(const pci_device_t *device) {
    return device && device->class_code == 0x0C &&
           device->subclass == 0x03 && device->prog_if == 0x30;
}

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || !api->pci_get_device_count || !api->pci_get_device ||
        !api->pci_enable_memory_space || !api->pci_enable_bus_mastering ||
        !api->pci_get_bar_phys || !api->pci_get_bar_size64 ||
        !api->ioremap || !api->dma_alloc || !api->dma_free ||
        !api->kmalloc || !api->kfree ||
        !api->sqrm_service_register || !api->get_system_ticks ||
        !api->ticks_to_ms || !api->register_shared_irq) {
        return -egeneral;
    }
    g_api = api;

    int devices = api->pci_get_device_count();
    unsigned count = 0;
    for (int i = 0; i < devices; i++) {
        if (xhci_is_controller(api->pci_get_device(i))) count++;
    }
    if (!count) return -enotfound;
    g_xhci = (xhci_controller_state_t **)xhci_kzalloc(count * sizeof(*g_xhci));
    if (!g_xhci) return -eallocfail;

    unsigned initialized = 0;
    int last_error = -egeneral;
    for (int i = 0; i < devices && g_xhci_count < count; i++) {
        pci_device_t *device = api->pci_get_device(i);
        if (!xhci_is_controller(device)) continue;
        xhci_controller_state_t *state =
            (xhci_controller_state_t *)xhci_kzalloc(sizeof(*state));
        if (!state) {
            xhci_log("[XHCI] Out of memory for controller state.\n");
            last_error = -eallocfail;
            break;
        }
        /* A controller that fails to initialize stays in the table with
         * ready = 0 and no ports, so indices never move. */
        state->index = g_xhci_count;
        g_xhci[g_xhci_count++] = state;
        xhci_controller_state_t *previous = xhci_state_enter(state->index);
        int rc = xhci_init_controller(api, device);
        xhci_state_leave(previous);
        if (rc == esuccess) {
            initialized++;
        } else {
            last_error = rc;
            xhci_log("[XHCI] Controller initialization failed.\n");
        }
    }
    if (!initialized) return last_error;

    int rc = xhci_publish(api);
    if (rc != esuccess) {
        for (unsigned i = 0; i < g_xhci_count; i++) {
            xhci_controller_state_t *previous = xhci_state_enter(i);
            if (g_ready && xhci_stop_controller() == esuccess) xhci_free_dma();
            xhci_state_leave(previous);
        }
    }
    return rc;
}
