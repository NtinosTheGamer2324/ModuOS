#ifndef EHCI_HC_API_H
#define EHCI_HC_API_H

#include "usbmaster/usbmaster_hc_api.h"

#define EHCI_SPEED_HIGH USBMASTER_SPEED_HIGH

typedef void (*ehci_interrupt_callback_t)(void *context,
                                          const uint8_t *report,
                                          size_t report_length);

/*
 * One set of services covers every controller of a type. Controllers are
 * selected by index (`hc`, 0 .. controller_count() - 1).
 */
typedef struct {
    int (*controller_count)(void);
    int (*send_control)(int hc, uint8_t device_address, int speed,
                        uint8_t endpoint_max_packet,
                        usb_setup_packet_t packet, void *buffer,
                        size_t buffer_len);
    int (*get_port_count)(int hc);
    int (*get_port_connected)(int hc, int port);
    int (*get_port_speed)(int hc, int port);
    int (*enable_port)(int hc, int port);
    int (*interrupt_in_start)(int hc, uint8_t device_address, int speed,
                              uint8_t endpoint, uint8_t max_packet,
                              uint8_t interval,
                              ehci_interrupt_callback_t callback,
                              void *context, uint32_t *handle);
} ehci_hc_api_t;

#endif
