#ifndef OHCI_HC_API_H
#define OHCI_HC_API_H

#include "usbmaster/usbmaster_hc_api.h"

/* Signature is identical to the other controllers so USBMaster can share it. */
typedef void (*ohci_interrupt_callback_t)(void *context,
                                          const uint8_t *report,
                                          size_t report_length);

/*
 * One set of services covers every controller of a type. Controllers are
 * selected by index (`hc`, 0 .. controller_count() - 1).
 */
typedef struct {
    int (*controller_count)(void);
    int (*send_control)(int hc, uint8_t device_address, int low_speed,
                        uint8_t endpoint_max_packet,
                        usb_setup_packet_t packet, void *buffer,
                        size_t buffer_len);
    int (*get_port_count)(int hc);
    int (*get_port_connected)(int hc, int port);
    int (*get_port_low_speed)(int hc, int port);
    int (*enable_port)(int hc, int port);
    int (*interrupt_in_start)(int hc, uint8_t device_address, int low_speed,
                              uint8_t endpoint, uint8_t max_packet,
                              uint8_t interval,
                              ohci_interrupt_callback_t callback,
                              void *context, uint32_t *handle);
} ohci_hc_api_t;

#endif
