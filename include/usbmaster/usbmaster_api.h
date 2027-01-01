#ifndef USBMASTER_API_H
#define USBMASTER_API_H

#include <stddef.h>
#include <stdint.h>
#include "usbmaster/usbmaster_hc_api.h"

typedef enum {
    USBMASTER_DEV_FREE = 0,      /* table slot unused */
    USBMASTER_DEV_ADDRESSED,     /* SET_ADDRESS done, not configured */
    USBMASTER_DEV_CONFIGURED,    /* SET_CONFIGURATION done, endpoints published */
    USBMASTER_DEV_FAILED,        /* enumeration failed after addressing */
    USBMASTER_DEV_DISCONNECTED   /* removed; address may be quarantined */
} usbmaster_device_state_t;

typedef struct {
    uint8_t address;
    uint8_t port;
    uint8_t low_speed;
    uint8_t endpoint_zero_max_packet;
    uint8_t device_class;
    uint8_t device_subclass;
    uint8_t device_protocol;
    uint16_t vendor_id;
    uint16_t product_id;
    uint8_t speed;  /* USBMASTER_SPEED_* */
    uint8_t state;  /* usbmaster_device_state_t */
} usbmaster_device_info_t;

typedef struct {
    uint8_t device_address;
    uint8_t interface_number;
    uint8_t alternate_setting;
    uint8_t interface_class;
    uint8_t interface_subclass;
    uint8_t interface_protocol;
    uint8_t endpoint_address;
    uint8_t attributes;
    uint16_t max_packet;
    uint8_t interval;
} usbmaster_endpoint_info_t;

typedef void (*usbmaster_interrupt_callback_t)(void *context,
                                                const uint8_t *report,
                                                size_t report_length);

typedef struct {
    size_t (*device_count)(void);
    const usbmaster_device_info_t *(*device_get)(size_t index);
    int (*control_transfer)(uint8_t address, usb_setup_packet_t setup,
                           void *buffer, size_t buffer_length);
    size_t (*endpoint_count)(void);
    const usbmaster_endpoint_info_t *(*endpoint_get)(size_t index);
    int (*interrupt_in_start)(uint8_t address, uint8_t endpoint,
                              uint8_t max_packet, uint8_t interval,
                              usbmaster_interrupt_callback_t callback,
                              void *context, uint32_t *handle);
    /*
     * Marks the device disconnected, unpublishes its endpoints, stops its
     * interrupt transfers (through the controller's optional endpoint-stop
     * service, see usbmaster/usb_ep_lifecycle.h) and quarantines its
     * address until the port is next reset. Returns -ebusy if an endpoint
     * could not be stopped; the controller then keeps its resources.
     */
    int (*device_remove)(uint8_t address);
    int (*bulk_transfer)(uint8_t address, uint8_t endpoint_address,
                         uint16_t max_packet, void *buffer,
                         size_t buffer_length, size_t *transferred);
    /* Clears a halted bulk endpoint on the device and resets the host
     * controller's data toggle for it to match. */
    int (*clear_halt)(uint8_t address, uint8_t endpoint_address);
} usbmaster_api_t;

/* Service "usbmaster_hotplug". Callbacks run in thread context. */
typedef struct {
    /* A device was configured after boot; its endpoints are published. */
    void (*attached)(uint8_t address);
    /* The device is gone; transfers to it now fail with -enotfound. */
    void (*detached)(uint8_t address);
} usbmaster_listener_t;

typedef struct {
    int (*add_listener)(const usbmaster_listener_t *listener);
} usbmaster_hotplug_api_t;

#endif
