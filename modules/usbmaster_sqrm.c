#include "moduos/kernel/sqrm.h"
#include "usbmaster/usbmaster_api.h"
#include "usbmaster/usbmaster_hc_api.h"
#include "usbmaster/ohci_hc_api.h"
#include "usbmaster/ehci_hc_api.h"
#include "usbmaster/usb_types.h"
#include "usbmaster/usb_ep_lifecycle.h"

static const char *usbmaster_deps[] = { "? uuhci", "? ohci", "? ehci" };

SQRM_DEFINE_MODULE_V2(SQRM_TYPE_USB, "usbmaster", 2, 0, 2,
                      usbmaster_deps);

#define USBMASTER_MAX_DEVICES 32
#define USBMASTER_MAX_ENDPOINTS 128
#define USB_DEVICE_DESCRIPTOR_LENGTH 18
#define USB_CONFIGURATION_BUFFER_SIZE 1024
#define USB_CONFIGURATION_HEADER_LENGTH 9
#define USB_INTERFACE_DESCRIPTOR_LENGTH 9
#define USB_ENDPOINT_DESCRIPTOR_LENGTH 7
#define USB_DESC_CONFIGURATION 2
#define USB_DESC_INTERFACE 4
#define USB_DESC_ENDPOINT 5
#define USBMASTER_LOCK_SPINS 1000000u
#define USBMASTER_SPINS_PER_MS 1000000ULL

/*
 * Enumeration limitations:
 *  - Root-port devices only; hubs are not enumerated.
 *  - Only configuration index 0 is read. Endpoints published to class
 *    drivers are those of alternate setting 0 of each interface, which is
 *    the setting selected by SET_CONFIGURATION; SET_INTERFACE is not used.
 *  - Interrupt endpoints are stopped through the optional "<hc>_ep"
 *    controller services. A controller that does not publish one cannot
 *    stop endpoints; removal then logs it and the endpoint keeps polling.
 *  - Disconnects are not detected automatically (no hotplug monitor);
 *    usbmaster_api_t.device_remove must be called by whoever notices.
 */

static const sqrm_kernel_api_t *g_api;

/*
 * UHCI, OHCI and EHCI expose distinct ABIs; each is wrapped once in this
 * controller-neutral ops table so the enumeration code stays shared.
 */
typedef struct {
    int (*send_control)(uint8_t, int, uint8_t, usb_setup_packet_t, void *,
                        size_t);
    int (*get_port_count)(void);
    int (*get_port_connected)(int);
    int (*get_port_low_speed)(int); /* UHCI/OHCI: 0 = full, 1 = low */
    int (*get_port_speed)(int);     /* EHCI only; takes precedence */
    int (*enable_port)(int);
    int (*interrupt_in_start)(uint8_t, int, uint8_t, uint8_t, uint8_t,
                              usbmaster_interrupt_callback_t, void *,
                              uint32_t *);
    /* Optional ("<hc>_ep" service); NULL if the controller has none. */
    int (*interrupt_in_stop)(uint32_t);
    int (*interrupt_in_bind_port)(uint32_t, uint8_t);
} usbmaster_hc_ops_t;

#define USBMASTER_MAX_CONTROLLERS 3

/* Address states. Addresses are unique across all controllers because the
 * public API addresses devices by address alone. */
enum {
    USBMASTER_ADDR_FREE = 0,
    USBMASTER_ADDR_IN_USE,
    /* Assigned, but the device may still answer to it. Released only when
     * the owning port is reset again, which returns the device to the
     * default address. */
    USBMASTER_ADDR_QUARANTINED
};

static usbmaster_hc_ops_t g_controllers[USBMASTER_MAX_CONTROLLERS];
static const usbmaster_hc_ops_t *g_device_hc[USBMASTER_MAX_DEVICES];
static usbmaster_device_info_t g_devices[USBMASTER_MAX_DEVICES];
static uint8_t g_device_interrupts[USBMASTER_MAX_DEVICES];
static size_t g_device_high_water;
static usbmaster_endpoint_info_t g_endpoints[USBMASTER_MAX_ENDPOINTS];
static size_t g_endpoint_count;

/*
 * Every started interrupt endpoint is tracked here so it can be stopped by
 * handle or when its device is removed. The handle given to class drivers
 * is (record generation, record index); the controller's own handle stays
 * private, so a stale handle can never reach a reused controller slot.
 */
#define USBMASTER_MAX_INT_RECORDS 32

enum {
    USBMASTER_INT_FREE = 0,
    USBMASTER_INT_RESERVED, /* being started */
    USBMASTER_INT_ACTIVE,
    USBMASTER_INT_STOPPING
};

typedef struct {
    uint8_t state;
    uint16_t gen;
    uint8_t address;
    const usbmaster_hc_ops_t *hc;
    uint32_t hc_handle;
} usbmaster_int_record_t;

static usbmaster_int_record_t g_int_records[USBMASTER_MAX_INT_RECORDS];

static uint8_t g_addr_state[128];
static const usbmaster_hc_ops_t *g_addr_hc[128];
static uint8_t g_addr_port[128];
static uint8_t g_addr_cursor = 1;

/* g_enum_lock serializes enumeration against removal; g_table_lock guards
 * the tables for short critical sections. Neither is held across a
 * controller transfer or a client callback. */
static volatile int g_enum_lock;
static volatile int g_table_lock;

static int usbmaster_lock_take(volatile int *lock) {
    for (uint32_t spin = 0; spin < USBMASTER_LOCK_SPINS; spin++) {
        if (!__sync_lock_test_and_set(lock, 1)) {
            return esuccess;
        }
    }
    return -ebusy;
}

static void usbmaster_lock_release(volatile int *lock) {
    __sync_lock_release(lock);
}

static void usbmaster_log(const char *message) {
    if (g_api && g_api->com_write_string) {
        g_api->com_write_string(0x3F8, message);
    }
}

static void usbmaster_log_hex16(const char *label, uint16_t value) {
    static const char digits[] = "0123456789ABCDEF";
    char text[5];
    text[0] = digits[(value >> 12) & 0x0F];
    text[1] = digits[(value >> 8) & 0x0F];
    text[2] = digits[(value >> 4) & 0x0F];
    text[3] = digits[value & 0x0F];
    text[4] = '\0';
    usbmaster_log(label);
    usbmaster_log(text);
}

/*
 * Bounded busy-wait on the system tick counter. The spin cap exists only
 * to terminate if the timer stops advancing; the elapsed-time test uses
 * unsigned arithmetic and cannot overflow into a false result.
 */
static int usbmaster_wait_ms(uint64_t duration_ms) {
    uint64_t start_ms = g_api->ticks_to_ms(g_api->get_system_ticks());
    uint64_t max_spins = (duration_ms + 1) * USBMASTER_SPINS_PER_MS;
    for (uint64_t spins = 0; spins < max_spins; spins++) {
        if ((g_api->ticks_to_ms(g_api->get_system_ticks()) - start_ms) >=
            duration_ms) {
            return esuccess;
        }
    }
    return -etimeout;
}

/* ---- Address and device table management (callers hold g_table_lock) ---- */

static int usbmaster_address_alloc(uint8_t *address) {
    for (unsigned n = 0; n < 127; n++) {
        uint8_t candidate = (uint8_t)(((g_addr_cursor - 1u + n) % 127u) + 1u);
        if (g_addr_state[candidate] == USBMASTER_ADDR_FREE) {
            g_addr_state[candidate] = USBMASTER_ADDR_IN_USE;
            g_addr_cursor = (uint8_t)((candidate % 127u) + 1u);
            *address = candidate;
            return esuccess;
        }
    }
    return -eallocfail;
}

static void usbmaster_address_quarantine(uint8_t address,
                                         const usbmaster_hc_ops_t *hc,
                                         uint8_t port) {
    if (address == 0 || address > 127) {
        return;
    }
    g_addr_state[address] = USBMASTER_ADDR_QUARANTINED;
    g_addr_hc[address] = hc;
    g_addr_port[address] = port;
}

/*
 * A successful reset of a port returns whatever was attached to it to the
 * default address, so everything quarantined for that port is free again.
 */
static void usbmaster_release_port(const usbmaster_hc_ops_t *hc, uint8_t port) {
    for (unsigned address = 1; address < 128; address++) {
        if (g_addr_state[address] == USBMASTER_ADDR_QUARANTINED &&
            g_addr_hc[address] == hc && g_addr_port[address] == port) {
            g_addr_state[address] = USBMASTER_ADDR_FREE;
            g_addr_hc[address] = NULL;
        }
    }
    for (size_t slot = 0; slot < g_device_high_water; slot++) {
        usbmaster_device_info_t *device = &g_devices[slot];
        if ((device->state == USBMASTER_DEV_FAILED ||
             device->state == USBMASTER_DEV_DISCONNECTED) &&
            g_device_hc[slot] == hc && device->port == port) {
            device->state = USBMASTER_DEV_FREE;
            g_device_hc[slot] = NULL;
            g_device_interrupts[slot] = 0;
        }
    }
}

static int usbmaster_slot_alloc(size_t *slot) {
    for (size_t index = 0; index < USBMASTER_MAX_DEVICES; index++) {
        if (g_devices[index].state == USBMASTER_DEV_FREE) {
            *slot = index;
            return esuccess;
        }
    }
    return -eallocfail;
}

static int usbmaster_slot_find(uint8_t address, size_t *slot) {
    for (size_t index = 0; index < g_device_high_water; index++) {
        const usbmaster_device_info_t *device = &g_devices[index];
        if (device->address == address &&
            (device->state == USBMASTER_DEV_ADDRESSED ||
             device->state == USBMASTER_DEV_CONFIGURED ||
             device->state == USBMASTER_DEV_FAILED)) {
            *slot = index;
            return esuccess;
        }
    }
    return -enotfound;
}

static void usbmaster_endpoints_remove(uint8_t address) {
    size_t out = 0;
    for (size_t index = 0; index < g_endpoint_count; index++) {
        if (g_endpoints[index].device_address != address) {
            g_endpoints[out++] = g_endpoints[index];
        }
    }
    g_endpoint_count = out;
}

/* ---- Public API ---- */

static size_t usbmaster_device_count(void) {
    return g_device_high_water;
}

/* Returns NULL for an unused slot; callers iterating by index must check. */
static const usbmaster_device_info_t *usbmaster_device_get(size_t index) {
    if (index >= g_device_high_water ||
        g_devices[index].state == USBMASTER_DEV_FREE) {
        return NULL;
    }
    return &g_devices[index];
}

static size_t usbmaster_endpoint_count(void) {
    return g_endpoint_count;
}

static const usbmaster_endpoint_info_t *usbmaster_endpoint_get(size_t index) {
    return index < g_endpoint_count ? &g_endpoints[index] : NULL;
}

static int usbmaster_device_control(uint8_t address, usb_setup_packet_t setup,
                                    void *buffer, size_t buffer_length) {
    const usbmaster_hc_ops_t *hc = NULL;
    uint8_t speed = 0;
    uint8_t max_packet = 0;

    if (address == 0 || address > 127) {
        return -egeneral;
    }
    if (usbmaster_lock_take(&g_table_lock) != esuccess) {
        return -ebusy;
    }
    size_t slot;
    int found = usbmaster_slot_find(address, &slot);
    if (found == esuccess) {
        hc = g_device_hc[slot];
        speed = g_devices[slot].speed;
        max_packet = g_devices[slot].endpoint_zero_max_packet;
    }
    usbmaster_lock_release(&g_table_lock);

    if (found != esuccess || !hc) {
        return -enotfound;
    }
    return hc->send_control(address, speed, max_packet, setup, buffer,
                            buffer_length);
}

/* Callers hold g_table_lock. */
static void usbmaster_record_free(size_t index) {
    usbmaster_int_record_t *record = &g_int_records[index];
    for (size_t slot = 0; slot < g_device_high_water; slot++) {
        if (g_devices[slot].address == record->address &&
            g_device_interrupts[slot] > 0 &&
            (g_devices[slot].state == USBMASTER_DEV_ADDRESSED ||
             g_devices[slot].state == USBMASTER_DEV_CONFIGURED ||
             g_devices[slot].state == USBMASTER_DEV_FAILED ||
             g_devices[slot].state == USBMASTER_DEV_DISCONNECTED)) {
            g_device_interrupts[slot]--;
            break;
        }
    }
    record->hc = NULL;
    record->hc_handle = 0;
    record->address = 0;
    record->gen = usb_generation_next(record->gen);
    record->state = USBMASTER_INT_FREE;
}

/*
 * Stops the controller endpoint behind a record already marked STOPPING.
 * Runs without any lock held (the controller waits for hardware). On
 * success or if the controller no longer knows the handle the record is
 * released; on any other failure it returns to ACTIVE so the stop can be
 * retried, and the controller keeps its resources.
 */
static int usbmaster_record_stop(size_t index) {
    const usbmaster_hc_ops_t *hc = g_int_records[index].hc;
    uint32_t hc_handle = g_int_records[index].hc_handle;
    int rc = hc && hc->interrupt_in_stop
                 ? hc->interrupt_in_stop(hc_handle)
                 : -eunsupported;

    if (usbmaster_lock_take(&g_table_lock) != esuccess) {
        /* Cannot update the table; leave the record STOPPING so it is
         * neither reused nor stopped twice, and report the failure. */
        return -ebusy;
    }
    if (rc == esuccess || rc == -enotfound) {
        usbmaster_record_free(index);
        rc = esuccess;
    } else {
        g_int_records[index].state = USBMASTER_INT_ACTIVE;
    }
    usbmaster_lock_release(&g_table_lock);
    return rc;
}

/* Stops one interrupt endpoint by the handle interrupt_in_start returned.
 * Must not be called from a report callback. */
static int usbmaster_interrupt_in_stop(uint32_t handle) {
    int index = usb_handle_slot(handle, USBMASTER_MAX_INT_RECORDS);
    if (index < 0) {
        return -enotfound;
    }
    if (usbmaster_lock_take(&g_table_lock) != esuccess) {
        return -ebusy;
    }
    usbmaster_int_record_t *record = &g_int_records[index];
    int rc = esuccess;
    if (record->gen != usb_handle_generation(handle) ||
        (record->state != USBMASTER_INT_ACTIVE &&
         record->state != USBMASTER_INT_STOPPING)) {
        rc = -enotfound;
    } else if (record->state == USBMASTER_INT_STOPPING) {
        rc = -ebusy;
    } else {
        record->state = USBMASTER_INT_STOPPING;
    }
    usbmaster_lock_release(&g_table_lock);
    if (rc != esuccess) {
        return rc;
    }
    return usbmaster_record_stop((size_t)index);
}

static int usbmaster_interrupt_in_start(
    uint8_t address, uint8_t endpoint, uint8_t max_packet, uint8_t interval,
    usbmaster_interrupt_callback_t callback, void *context,
    uint32_t *handle) {
    if (!callback || !handle || address == 0 || address > 127) {
        return -egeneral;
    }
    const usbmaster_hc_ops_t *hc = NULL;
    uint8_t speed = 0;
    uint8_t port = 0;
    size_t slot = 0;
    size_t record_index = 0;
    uint32_t hc_handle = 0;
    int rc = esuccess;

    if (usbmaster_lock_take(&g_table_lock) != esuccess) {
        return -ebusy;
    }
    int found = usbmaster_slot_find(address, &slot);
    int have_record = 0;
    if (found == esuccess &&
        g_devices[slot].state == USBMASTER_DEV_CONFIGURED) {
        hc = g_device_hc[slot];
        speed = g_devices[slot].speed;
        port = g_devices[slot].port;
        for (size_t i = 0; i < USBMASTER_MAX_INT_RECORDS; i++) {
            if (g_int_records[i].state == USBMASTER_INT_FREE) {
                g_int_records[i].state = USBMASTER_INT_RESERVED;
                record_index = i;
                have_record = 1;
                break;
            }
        }
    }
    usbmaster_lock_release(&g_table_lock);

    if (!hc) {
        return found == esuccess ? -egeneral : -enotfound;
    }
    if (!have_record) {
        usbmaster_log("[USBMASTER] Interrupt endpoint table full.\n");
        return -eallocfail;
    }
    if (!hc->interrupt_in_start) {
        goto release_record;
    }

    rc = hc->interrupt_in_start(address, speed, endpoint, max_packet,
                                interval, callback, context, &hc_handle);
    if (rc != esuccess) {
        goto release_record_rc;
    }

    /* Let the controller watch the device's root-hub port so unplugging it
     * terminates the endpoint. Controllers that cannot (UHCI) fall back to
     * transfer-error detection; a port that is already empty means the
     * device left during startup, so undo the start. */
    if (hc->interrupt_in_bind_port &&
        hc->interrupt_in_bind_port(hc_handle, port) == -edisconnect) {
        if (hc->interrupt_in_stop) {
            (void)hc->interrupt_in_stop(hc_handle);
        }
        rc = -edisconnect;
        goto release_record_rc;
    }

    if (usbmaster_lock_take(&g_table_lock) != esuccess) {
        /* Cannot record it, so it could never be stopped: undo now. */
        if (hc->interrupt_in_stop) {
            (void)hc->interrupt_in_stop(hc_handle);
        }
        rc = -ebusy;
        goto release_record_rc;
    }
    int still_valid = g_devices[slot].address == address &&
                      g_devices[slot].state == USBMASTER_DEV_CONFIGURED &&
                      g_device_hc[slot] == hc;
    if (still_valid) {
        usbmaster_int_record_t *record = &g_int_records[record_index];
        record->address = address;
        record->hc = hc;
        record->hc_handle = hc_handle;
        record->state = USBMASTER_INT_ACTIVE;
        if (g_device_interrupts[slot] < 255) {
            g_device_interrupts[slot]++;
        }
        *handle = usb_handle_make(record->gen, (unsigned)record_index);
    }
    usbmaster_lock_release(&g_table_lock);
    if (!still_valid) {
        /* The device was removed while the endpoint was being started. */
        if (hc->interrupt_in_stop) {
            (void)hc->interrupt_in_stop(hc_handle);
        }
        rc = -enotfound;
        goto release_record_rc;
    }
    return esuccess;

release_record:
    rc = -eunsupported;
release_record_rc:
    if (usbmaster_lock_take(&g_table_lock) == esuccess) {
        g_int_records[record_index].state = USBMASTER_INT_FREE;
        usbmaster_lock_release(&g_table_lock);
    }
    return rc;
}

/*
 * Removes a device: marks it disconnected (so no new endpoint can start),
 * unpublishes its endpoints, stops every interrupt endpoint it had running
 * (waiting for the controller to release them), and quarantines its
 * address until the port is next reset. If an endpoint cannot be stopped
 * the controller keeps its DMA and the failure is logged and returned.
 */
static int usbmaster_device_remove(uint8_t address) {
    if (address == 0 || address > 127) {
        return -egeneral;
    }
    if (usbmaster_lock_take(&g_enum_lock) != esuccess) {
        return -ebusy;
    }
    int rc = -enotfound;
    size_t to_stop[USBMASTER_MAX_INT_RECORDS];
    size_t stop_count = 0;
    const usbmaster_hc_ops_t *hc = NULL;
    uint8_t port = 0;

    if (usbmaster_lock_take(&g_table_lock) != esuccess) {
        usbmaster_lock_release(&g_enum_lock);
        return -ebusy;
    }
    size_t slot;
    if (usbmaster_slot_find(address, &slot) == esuccess) {
        g_devices[slot].state = USBMASTER_DEV_DISCONNECTED;
        usbmaster_endpoints_remove(address);
        hc = g_device_hc[slot];
        port = g_devices[slot].port;
        for (size_t i = 0; i < USBMASTER_MAX_INT_RECORDS; i++) {
            if (g_int_records[i].state == USBMASTER_INT_ACTIVE &&
                g_int_records[i].address == address) {
                g_int_records[i].state = USBMASTER_INT_STOPPING;
                to_stop[stop_count++] = i;
            }
        }
        rc = esuccess;
    }
    usbmaster_lock_release(&g_table_lock);

    int stop_failed = 0;
    for (size_t i = 0; i < stop_count; i++) {
        if (usbmaster_record_stop(to_stop[i]) != esuccess) {
            stop_failed = 1;
        }
    }
    if (stop_failed) {
        usbmaster_log("[USBMASTER] Could not stop every interrupt endpoint "
                      "of a removed device.\n");
        rc = -ebusy;
    }

    if (hc && usbmaster_lock_take(&g_table_lock) == esuccess) {
        usbmaster_address_quarantine(address, hc, port);
        usbmaster_lock_release(&g_table_lock);
    }
    usbmaster_lock_release(&g_enum_lock);
    return rc;
}

static usbmaster_endpoint_api_t g_usbmaster_ep_api = {
    .interrupt_in_stop = usbmaster_interrupt_in_stop
};

static usbmaster_api_t g_usbmaster_api = {
    .device_count = usbmaster_device_count,
    .device_get = usbmaster_device_get,
    .control_transfer = usbmaster_device_control,
    .endpoint_count = usbmaster_endpoint_count,
    .endpoint_get = usbmaster_endpoint_get,
    .interrupt_in_start = usbmaster_interrupt_in_start,
    .device_remove = usbmaster_device_remove
};

/* ---- Enumeration ---- */

static int usbmaster_control(const usbmaster_hc_ops_t *hc, uint8_t address,
                             int speed, uint8_t max_packet,
                             usb_setup_packet_t setup, void *data,
                             size_t data_length) {
    return hc->send_control(address, speed, max_packet, setup, data,
                            data_length);
}

static int usbmaster_get_device_descriptor(const usbmaster_hc_ops_t *hc,
                                           uint8_t address, int speed,
                                           uint8_t max_packet,
                                           uint8_t *descriptor,
                                           uint16_t length) {
    usb_setup_packet_t setup = {
        .RequestType = USB_DIR_IN,
        .Request = GET_DESCRIPTOR,
        .Value = (uint16_t)(USB_DESC_TYPE_DEVICE << 8),
        .Index = 0,
        .Length = length
    };

    return usbmaster_control(hc, address, speed, max_packet, setup,
                             descriptor, length);
}

static int usbmaster_set_address(const usbmaster_hc_ops_t *hc,
                                 uint8_t address, int speed) {
    usb_setup_packet_t setup = {
        .RequestType = USB_DIR_OUT,
        .Request = SET_ADDRESS,
        .Value = address,
        .Index = 0,
        .Length = 0
    };

    int result = usbmaster_control(
        hc, 0, speed, speed == USBMASTER_SPEED_HIGH ? 64 : 8, setup, NULL, 0);
    if (result == esuccess) {
        /* SET_ADDRESS recovery interval (USB 2.0 9.2.6.3). */
        result = usbmaster_wait_ms(2);
    }
    return result;
}

static int usbmaster_get_configuration(const usbmaster_hc_ops_t *hc,
                                       uint8_t address, int speed,
                                       uint8_t max_packet, uint8_t *buffer,
                                       uint16_t length) {
    usb_setup_packet_t setup = {
        .RequestType = USB_DIR_IN,
        .Request = GET_DESCRIPTOR,
        .Value = (uint16_t)(USB_DESC_CONFIGURATION << 8),
        .Index = 0,
        .Length = length
    };
    return usbmaster_control(hc, address, speed, max_packet, setup,
                             buffer, length);
}

static int usbmaster_set_configuration(const usbmaster_hc_ops_t *hc,
                                       uint8_t address, int speed,
                                       uint8_t max_packet,
                                       uint8_t configuration) {
    usb_setup_packet_t setup = {
        .RequestType = USB_DIR_OUT,
        .Request = SET_CONFIGURATION,
        .Value = configuration,
        .Index = 0,
        .Length = 0
    };
    return usbmaster_control(hc, address, speed, max_packet, setup, NULL, 0);
}

/*
 * Walks a configuration descriptor and collects the endpoints of every
 * alternate-setting-0 interface. Any malformed descriptor rejects the whole
 * configuration; nothing is attributed to a previous interface and nothing
 * is silently truncated.
 */
static int usbmaster_parse_configuration(
    const usbmaster_device_info_t *device, const uint8_t *configuration,
    uint16_t total_length, usbmaster_endpoint_info_t *parsed,
    size_t *parsed_count) {
    uint8_t interface_number = 0;
    uint8_t alternate_setting = 0;
    uint8_t interface_class = 0;
    uint8_t interface_subclass = 0;
    uint8_t interface_protocol = 0;
    int have_interface = 0;
    int interface_active = 0;
    size_t count = 0;

    if (total_length < USB_CONFIGURATION_HEADER_LENGTH ||
        configuration[0] < USB_CONFIGURATION_HEADER_LENGTH ||
        configuration[1] != USB_DESC_CONFIGURATION ||
        (uint16_t)(configuration[2] | (configuration[3] << 8)) !=
            total_length ||
        configuration[4] == 0 || configuration[5] == 0) {
        return -egeneral;
    }

    for (size_t offset = 0; offset < total_length;) {
        if (total_length - offset < 2) {
            return -egeneral; /* trailing partial descriptor */
        }
        uint8_t descriptor_length = configuration[offset];
        uint8_t descriptor_type = configuration[offset + 1];
        if (descriptor_length < 2 ||
            descriptor_length > total_length - offset) {
            return -egeneral;
        }

        if (descriptor_type == USB_DESC_INTERFACE) {
            if (descriptor_length < USB_INTERFACE_DESCRIPTOR_LENGTH) {
                return -egeneral;
            }
            interface_number = configuration[offset + 2];
            alternate_setting = configuration[offset + 3];
            interface_class = configuration[offset + 5];
            interface_subclass = configuration[offset + 6];
            interface_protocol = configuration[offset + 7];
            have_interface = 1;
            interface_active = alternate_setting == 0;
        } else if (descriptor_type == USB_DESC_ENDPOINT) {
            if (descriptor_length < USB_ENDPOINT_DESCRIPTOR_LENGTH ||
                !have_interface ||
                (configuration[offset + 2] & 0x70u) != 0 ||
                (configuration[offset + 2] & 0x0Fu) == 0) {
                return -egeneral;
            }
            if (interface_active) {
                if (count >= USBMASTER_MAX_ENDPOINTS) {
                    return -eallocfail;
                }
                uint16_t max_packet = (uint16_t)(configuration[offset + 4] |
                                        (configuration[offset + 5] << 8));
                usbmaster_endpoint_info_t *endpoint = &parsed[count++];
                endpoint->device_address = device->address;
                endpoint->interface_number = interface_number;
                endpoint->alternate_setting = alternate_setting;
                endpoint->interface_class = interface_class;
                endpoint->interface_subclass = interface_subclass;
                endpoint->interface_protocol = interface_protocol;
                endpoint->endpoint_address = configuration[offset + 2];
                endpoint->attributes = configuration[offset + 3];
                /* High-bandwidth multiplier bits (12:11) are not exposed;
                 * class drivers get the 11-bit packet size only. */
                endpoint->max_packet = max_packet & 0x07FFu;
                endpoint->interval = configuration[offset + 6];
            }
        }

        offset += descriptor_length;
    }

    *parsed_count = count;
    return esuccess;
}

static int usbmaster_configure_device(const usbmaster_hc_ops_t *hc,
                                      const usbmaster_device_info_t *device) {
    uint8_t header[USB_CONFIGURATION_HEADER_LENGTH] = {0};
    uint8_t configuration[USB_CONFIGURATION_BUFFER_SIZE] = {0};
    usbmaster_endpoint_info_t parsed[USBMASTER_MAX_ENDPOINTS];
    size_t parsed_count = 0;

    int rc = usbmaster_get_configuration(
        hc, device->address, device->speed, device->endpoint_zero_max_packet,
        header, sizeof(header));
    if (rc != esuccess) {
        return rc;
    }
    if (header[0] < USB_CONFIGURATION_HEADER_LENGTH ||
        header[1] != USB_DESC_CONFIGURATION || header[5] == 0) {
        return -egeneral;
    }

    uint16_t total_length = (uint16_t)(header[2] | (header[3] << 8));
    if (total_length < USB_CONFIGURATION_HEADER_LENGTH ||
        total_length > sizeof(configuration)) {
        return -egeneral;
    }
    rc = usbmaster_get_configuration(
        hc, device->address, device->speed, device->endpoint_zero_max_packet,
        configuration, total_length);
    if (rc != esuccess) {
        return rc;
    }

    rc = usbmaster_parse_configuration(device, configuration, total_length,
                                       parsed, &parsed_count);
    if (rc != esuccess) {
        return rc;
    }

    /* Check table capacity before touching the device. */
    if (usbmaster_lock_take(&g_table_lock) != esuccess) {
        return -ebusy;
    }
    int has_room = parsed_count <= USBMASTER_MAX_ENDPOINTS - g_endpoint_count;
    usbmaster_lock_release(&g_table_lock);
    if (!has_room) {
        usbmaster_log("[USBMASTER] Endpoint table full.\n");
        return -eallocfail;
    }

    rc = usbmaster_set_configuration(
        hc, device->address, device->speed, device->endpoint_zero_max_packet,
        header[5]);
    if (rc != esuccess) {
        return rc;
    }

    if (usbmaster_lock_take(&g_table_lock) != esuccess) {
        return -ebusy;
    }
    if (parsed_count > USBMASTER_MAX_ENDPOINTS - g_endpoint_count) {
        usbmaster_lock_release(&g_table_lock);
        return -eallocfail;
    }
    for (size_t index = 0; index < parsed_count; index++) {
        g_endpoints[g_endpoint_count++] = parsed[index];
    }
    usbmaster_lock_release(&g_table_lock);
    return esuccess;
}

static void usbmaster_enumerate_port(const usbmaster_hc_ops_t *hc, int port) {
    uint8_t first_descriptor[8] = {0};
    uint8_t descriptor[USB_DEVICE_DESCRIPTOR_LENGTH] = {0};
    int speed = hc->get_port_speed ? hc->get_port_speed(port)
                                   : hc->get_port_low_speed(port);

    if (speed != USBMASTER_SPEED_FULL && speed != USBMASTER_SPEED_LOW &&
        speed != USBMASTER_SPEED_HIGH) {
        usbmaster_log("[USBMASTER] Unknown port speed.\n");
        return;
    }
    if (usbmaster_wait_ms(100) != esuccess) {
        usbmaster_log("[USBMASTER] Timer stalled during port debounce.\n");
        return;
    }
    if (hc->enable_port(port) != esuccess) {
        usbmaster_log("[USBMASTER] Port reset/enable failed.\n");
        return;
    }

    /* The port was just reset, so earlier devices on it are back at the
     * default address and their quarantined addresses can be reused. */
    if (usbmaster_lock_take(&g_table_lock) != esuccess) {
        usbmaster_log("[USBMASTER] Device table busy.\n");
        return;
    }
    usbmaster_release_port(hc, (uint8_t)port);
    usbmaster_lock_release(&g_table_lock);

    uint8_t initial_packet = speed == USBMASTER_SPEED_HIGH ? 64 : 8;
    if (usbmaster_get_device_descriptor(hc, 0, speed, initial_packet,
                                        first_descriptor,
                                        sizeof(first_descriptor)) != esuccess ||
        (size_t)first_descriptor[0] < sizeof(first_descriptor) ||
        first_descriptor[1] != USB_DESC_TYPE_DEVICE) {
        usbmaster_log("[USBMASTER] Device descriptor header failed.\n");
        return;
    }

    uint8_t max_packet = first_descriptor[7];
    if (speed == USBMASTER_SPEED_LOW) {
        max_packet = 8;
    } else if (speed == USBMASTER_SPEED_HIGH) {
        max_packet = 64;
    }
    if (max_packet != 8 && max_packet != 16 &&
        max_packet != 32 && max_packet != 64) {
        usbmaster_log("[USBMASTER] Invalid endpoint-zero packet size.\n");
        return;
    }

    /* Reserve a table slot and an address; nothing is published yet. */
    uint8_t address = 0;
    size_t slot = 0;
    if (usbmaster_lock_take(&g_table_lock) != esuccess) {
        usbmaster_log("[USBMASTER] Device table busy.\n");
        return;
    }
    int slot_rc = usbmaster_slot_alloc(&slot);
    int addr_rc = slot_rc == esuccess ? usbmaster_address_alloc(&address)
                                      : slot_rc;
    usbmaster_lock_release(&g_table_lock);
    if (addr_rc != esuccess) {
        usbmaster_log("[USBMASTER] Device/address table is full.\n");
        return;
    }

    if (usbmaster_set_address(hc, address, speed) != esuccess) {
        usbmaster_log("[USBMASTER] SET_ADDRESS failed.\n");
        /* The status stage may have been lost after the device accepted the
         * address, so it must not be reused until this port is reset. */
        if (usbmaster_lock_take(&g_table_lock) == esuccess) {
            usbmaster_address_quarantine(address, hc, (uint8_t)port);
            usbmaster_lock_release(&g_table_lock);
        }
        return;
    }

    /* The device now answers to `address`: publish it as ADDRESSED. */
    if (usbmaster_lock_take(&g_table_lock) != esuccess) {
        usbmaster_log("[USBMASTER] Device table busy.\n");
        usbmaster_address_quarantine(address, hc, (uint8_t)port);
        return;
    }
    usbmaster_device_info_t *device = &g_devices[slot];
    *device = (usbmaster_device_info_t){0};
    device->address = address;
    device->port = (uint8_t)port;
    device->speed = (uint8_t)speed;
    device->low_speed = speed == USBMASTER_SPEED_LOW;
    device->endpoint_zero_max_packet = max_packet;
    device->state = USBMASTER_DEV_ADDRESSED;
    g_device_hc[slot] = hc;
    g_device_interrupts[slot] = 0;
    if (slot >= g_device_high_water) {
        g_device_high_water = slot + 1;
    }
    usbmaster_lock_release(&g_table_lock);

    if (usbmaster_get_device_descriptor(hc, address, speed, max_packet,
                                        descriptor,
                                        sizeof(descriptor)) != esuccess ||
        descriptor[0] < USB_DEVICE_DESCRIPTOR_LENGTH ||
        descriptor[1] != USB_DESC_TYPE_DEVICE ||
        descriptor[17] == 0) {
        usbmaster_log("[USBMASTER] Full device descriptor failed.\n");
        goto failed;
    }

    device->device_class = descriptor[4];
    device->device_subclass = descriptor[5];
    device->device_protocol = descriptor[6];
    device->vendor_id = (uint16_t)(descriptor[8] | (descriptor[9] << 8));
    device->product_id = (uint16_t)(descriptor[10] | (descriptor[11] << 8));

    usbmaster_log("[USBMASTER] Enumerated");
    usbmaster_log_hex16(" address=0x", address);
    usbmaster_log_hex16(" VID=0x", device->vendor_id);
    usbmaster_log_hex16(" PID=0x", device->product_id);
    usbmaster_log("\n");

    if (usbmaster_configure_device(hc, device) != esuccess) {
        usbmaster_log("[USBMASTER] Configuration selection failed.\n");
        goto failed;
    }

    if (usbmaster_lock_take(&g_table_lock) == esuccess) {
        device->state = USBMASTER_DEV_CONFIGURED;
        usbmaster_lock_release(&g_table_lock);
    } else {
        usbmaster_log("[USBMASTER] Device table busy; device left unconfigured.\n");
    }
    return;

failed:
    /* Keep the device record (VID/PID if known) but expose the failure and
     * keep its address reserved until the port is reset again. */
    if (usbmaster_lock_take(&g_table_lock) == esuccess) {
        device->state = USBMASTER_DEV_FAILED;
        usbmaster_address_quarantine(address, hc, (uint8_t)port);
        usbmaster_lock_release(&g_table_lock);
    }
}

static int usbmaster_add_controller(size_t *count,
                                    const usbmaster_hc_ops_t *ops,
                                    const char *name) {
    if (*count >= USBMASTER_MAX_CONTROLLERS) {
        return -eallocfail;
    }
    g_controllers[(*count)++] = *ops;
    usbmaster_log("[USBMASTER] Using host controller: ");
    usbmaster_log(name);
    usbmaster_log("\n");
    return esuccess;
}

/* Optional endpoint-lifecycle service of a controller. Returns NULL if it
 * is absent or if its size/pointers do not match this build. */
static const usb_hc_endpoint_api_t *usbmaster_lookup_ep(
    const sqrm_kernel_api_t *api, const char *service) {
    size_t size = 0;
    const usb_hc_endpoint_api_t *ep =
        (const usb_hc_endpoint_api_t *)api->sqrm_service_get(service, &size);
    if (!ep || size != sizeof(*ep) || !ep->interrupt_in_stop) {
        usbmaster_log("[USBMASTER] Controller has no endpoint-stop service: ");
        usbmaster_log(service);
        usbmaster_log("\n");
        return NULL;
    }
    return ep;
}

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || !api->sqrm_service_get || !api->sqrm_service_register ||
        !api->get_system_ticks || !api->ticks_to_ms) {
        return -egeneral;
    }

    g_api = api;

    size_t hc_size = 0;
    size_t controller_count = 0;

    hc_size = 0;
    const uuhci_hc_api_t *uhci = (const uuhci_hc_api_t *)
        api->sqrm_service_get("uuhci_hc", &hc_size);
    if (uhci) {
        if (hc_size != sizeof(*uhci) || !uhci->send_control ||
            !uhci->get_port_count || !uhci->get_port_connected ||
            !uhci->get_port_low_speed || !uhci->enable_port ||
            !uhci->interrupt_in_start) {
            usbmaster_log("[USBMASTER] UHCI service ABI mismatch.\n");
        } else {
            const usb_hc_endpoint_api_t *uhci_ep =
                usbmaster_lookup_ep(api, "uuhci_hc_ep");
            usbmaster_hc_ops_t ops = {
                .send_control = uhci->send_control,
                .get_port_count = uhci->get_port_count,
                .get_port_connected = uhci->get_port_connected,
                .get_port_low_speed = uhci->get_port_low_speed,
                .enable_port = uhci->enable_port,
                .interrupt_in_start = uhci->interrupt_in_start,
                .interrupt_in_stop = uhci_ep ? uhci_ep->interrupt_in_stop : NULL,
                .interrupt_in_bind_port =
                    uhci_ep ? uhci_ep->interrupt_in_bind_port : NULL
            };
            usbmaster_add_controller(&controller_count, &ops, "uuhci_hc");
        }
    }

    hc_size = 0;
    const ohci_hc_api_t *ohci = (const ohci_hc_api_t *)
        api->sqrm_service_get("ohci_hc", &hc_size);
    if (ohci) {
        if (hc_size != sizeof(*ohci) || !ohci->send_control ||
            !ohci->get_port_count || !ohci->get_port_connected ||
            !ohci->get_port_low_speed || !ohci->enable_port ||
            !ohci->interrupt_in_start) {
            usbmaster_log("[USBMASTER] OHCI service ABI mismatch.\n");
        } else {
            const usb_hc_endpoint_api_t *ohci_ep =
                usbmaster_lookup_ep(api, "ohci_hc_ep");
            usbmaster_hc_ops_t ops = {
                .send_control = ohci->send_control,
                .get_port_count = ohci->get_port_count,
                .get_port_connected = ohci->get_port_connected,
                .get_port_low_speed = ohci->get_port_low_speed,
                .enable_port = ohci->enable_port,
                .interrupt_in_start = ohci->interrupt_in_start,
                .interrupt_in_stop = ohci_ep ? ohci_ep->interrupt_in_stop : NULL,
                .interrupt_in_bind_port =
                    ohci_ep ? ohci_ep->interrupt_in_bind_port : NULL
            };
            usbmaster_add_controller(&controller_count, &ops, "ohci_hc");
        }
    }

    hc_size = 0;
    const ehci_hc_api_t *ehci = (const ehci_hc_api_t *)
        api->sqrm_service_get("ehci_hc", &hc_size);
    if (ehci) {
        if (hc_size != sizeof(*ehci) || !ehci->send_control ||
            !ehci->get_port_count || !ehci->get_port_connected ||
            !ehci->get_port_speed || !ehci->enable_port ||
            !ehci->interrupt_in_start) {
            usbmaster_log("[USBMASTER] EHCI service ABI mismatch.\n");
        } else {
            const usb_hc_endpoint_api_t *ehci_ep =
                usbmaster_lookup_ep(api, "ehci_hc_ep");
            usbmaster_hc_ops_t ops = {
                .send_control = ehci->send_control,
                .get_port_count = ehci->get_port_count,
                .get_port_connected = ehci->get_port_connected,
                .get_port_speed = ehci->get_port_speed,
                .enable_port = ehci->enable_port,
                .interrupt_in_start = ehci->interrupt_in_start,
                .interrupt_in_stop = ehci_ep ? ehci_ep->interrupt_in_stop : NULL,
                .interrupt_in_bind_port =
                    ehci_ep ? ehci_ep->interrupt_in_bind_port : NULL
            };
            usbmaster_add_controller(&controller_count, &ops, "ehci_hc");
        }
    }

    if (!controller_count) {
        usbmaster_log("[USBMASTER] No host controller service is active.\n");
    }

    /* Each device keeps the controller it was enumerated on; the loop
     * variable is passed explicitly rather than through shared state. */
    if (usbmaster_lock_take(&g_enum_lock) != esuccess) {
        return -ebusy;
    }
    for (size_t c = 0; c < controller_count; c++) {
        const usbmaster_hc_ops_t *hc = &g_controllers[c];
        int port_count = hc->get_port_count();
        for (int port = 0; port < port_count; port++) {
            if (hc->get_port_connected(port) == pconnected) {
                usbmaster_enumerate_port(hc, port);
            }
        }
    }
    usbmaster_lock_release(&g_enum_lock);

    /* Published last so class drivers only ever see a populated table, and
     * initialization fails if the service cannot be published. */
    if (api->sqrm_service_register("usbmaster", &g_usbmaster_api,
                                   sizeof(g_usbmaster_api)) != 0) {
        usbmaster_log("[USBMASTER] Could not publish device service.\n");
        return -egeneral;
    }
    if (api->sqrm_service_register("usbmaster_ep", &g_usbmaster_ep_api,
                                   sizeof(g_usbmaster_ep_api)) != 0) {
        usbmaster_log("[USBMASTER] Endpoint-stop service not published.\n");
    }

    return esuccess;
}
