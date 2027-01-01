#ifndef USBMASTER_HC_API_H
#define USBMASTER_HC_API_H

#include <stdint.h>
#include <stddef.h>

#include <stdbool.h>

/* Speed representation shared by every controller ABI and USBMaster. */
#ifndef USBMASTER_SPEED_FULL
#define USBMASTER_SPEED_FULL 0
#define USBMASTER_SPEED_LOW  1
#define USBMASTER_SPEED_HIGH 2
#define USBMASTER_SPEED_SUPER 3
#endif

typedef struct __attribute__((packed)) {
    uint8_t  RequestType;
    uint8_t  Request;
    uint16_t Value;
    uint16_t Index;
    uint16_t Length;
} usb_setup_packet_t;

typedef void (*uuhci_interrupt_callback_t)(void *context,
                                            const uint8_t *report,
                                            size_t report_length);

/*
 * Control transfers return esuccess or a negative err code. A short IN data
 * stage is not an error: only the bytes actually received are copied and the
 * rest of the caller's buffer is zero-filled.
 */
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
                              uuhci_interrupt_callback_t callback,
                              void *context, uint32_t *handle);
} uuhci_hc_api_t;

/* Port states */
typedef enum {
    pconnected = true,
    pdisconnected = false
} port_state;

/*
 * Error status. Existing values keep their numbers; new codes are appended
 * so callers that only test "!= esuccess" are unaffected. Functions return
 * the negated value.
 */
typedef enum {
    esuccess = 0,
    egeneral,
    eallocfail,
    etimeout,
    enotfound,
    ebarnotio,
    estall,        /* endpoint returned STALL */
    eshortpacket,  /* short packet where one was not acceptable */
    exfererr,      /* CRC, bit-stuff, PID or toggle error after retries */
    edatabuf,      /* controller data-buffer over/underrun */
    ebabble,       /* device sent more than the expected data */
    edisconnect,   /* device or controller no longer present */
    ehalted,       /* controller halted / marked unhealthy */
    eunsupported,  /* request not supported by this controller */
    ebusy          /* resource in use; retry later */
} err;

#endif
