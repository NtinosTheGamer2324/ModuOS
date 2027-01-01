#ifndef XHCI_HC_API_H
#define XHCI_HC_API_H

#include "usbmaster/usbmaster_hc_api.h"

typedef void (*xhci_interrupt_callback_t)(void *context,
                                          const uint8_t *report,
                                          size_t report_length);

/*
 * One set of services covers every xHCI controller. Neither USB nor PCI puts
 * a small limit on how many host controllers a machine has, so controllers
 * are selected by index (`hc`, 0 .. controller_count() - 1) instead of having
 * one service name each.
 */
typedef struct {
    int (*controller_count)(void);
    int (*send_control)(int hc, uint8_t device_address, int speed,
                        uint8_t endpoint_zero_max_packet,
                        usb_setup_packet_t packet, void *buffer,
                        size_t buffer_length);
    int (*get_port_count)(int hc);
    int (*get_port_connected)(int hc, int port);
    int (*get_port_speed)(int hc, int port);
    int (*enable_port)(int hc, int port);
    int (*interrupt_in_start)(int hc, uint8_t device_address, int speed,
                              uint8_t endpoint, uint8_t max_packet,
                              uint8_t interval,
                              xhci_interrupt_callback_t callback,
                              void *context, uint32_t *handle);
    int (*bulk_transfer)(int hc, uint8_t device_address, int speed,
                         uint8_t endpoint_address, uint16_t max_packet,
                         void *buffer, size_t buffer_length,
                         size_t *transferred);
    /* Restarts a bulk endpoint at data toggle / sequence number 0. Call
     * after CLEAR_FEATURE(ENDPOINT_HALT) has reset the device's side. */
    int (*endpoint_reset)(int hc, uint8_t device_address,
                          uint8_t endpoint_address);
} xhci_hc_api_t;

/* "xhci_hc_ep" */
typedef struct {
    int (*interrupt_in_stop)(int hc, uint32_t handle);
    int (*interrupt_in_bind_port)(int hc, uint32_t handle, uint8_t port);
} xhci_endpoint_api_t;

/* Optional hub support, published as "xhci_hc_hub". */
typedef struct {
    /* Tells the controller that the device at `address` is a hub. */
    int (*hub_configure)(int hc, uint8_t address, uint8_t port_count,
                         uint8_t think_time);
    /* Call after resetting a hub port and before talking to address 0 there.
     * `speed` is one of USBMASTER_SPEED_*. */
    int (*hub_prepare_child)(int hc, uint8_t hub_address, uint8_t hub_port,
                             int speed);
} xhci_hub_api_t;

/* Hotplug support, published as "xhci_hc_dev". */
typedef struct {
    void (*device_release)(int hc, uint8_t address);
    int (*port_changed)(int hc, int port);
    /* Call periodically from thread context: recovers interrupt endpoints
     * that halted after a transfer error. */
    void (*service)(int hc);
} xhci_hotplug_api_t;

#endif
