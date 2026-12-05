// SPDX-License-Identifier: GPL-2.0-only
//
// com_abi.h - ABI for $/dev/serial/com1..com4, shared by kernel and userland.
//
// Pure data definitions (no kernel includes) so libc and apps can include it.
//
// ioctl transport
// ---------------
// Like the TTY devices, serial nodes expose SYS_INVOKE. Pass a com_ioc_t as
// both the in and out buffer:
//
//     com_ioc_t io = { .cmd = COM_IOC_SETCONFIG,
//                      .baud = 9600, .data_bits = 8, .stop_bits = 1,
//                      .parity = COM_PARITY_NONE_ };
//     int fd = open("$/dev/serial/com2", O_RDWR);
//     invoke(fd, &io, sizeof io, &io, sizeof io);   // returns 0 or -errno
//     // io.baud now holds the baud rate actually programmed.
//
// Every command fills in the full config/status fields on return, so a
// SETCONFIG reply doubles as a GETCONFIG.

#ifndef MODUOS_KERNEL_COM_COM_ABI_H
#define MODUOS_KERNEL_COM_COM_ABI_H

#include <stdint.h>

/* Commands */
#define COM_IOC_GETCONFIG  0x4301  /* -> baud, data_bits, stop_bits, parity       */
#define COM_IOC_SETCONFIG  0x4302  /* <- baud, data_bits, stop_bits, parity       */
#define COM_IOC_GETSTATUS  0x4303  /* -> lsr, msr, value = COM_ST_* bits          */
#define COM_IOC_SETMODEM   0x4304  /* <- value = COM_MCR_DTR | COM_MCR_RTS        */
#define COM_IOC_GETMODEM   0x4305  /* -> value = current COM_MCR_* output lines   */
#define COM_IOC_FLUSH      0x4306  /* <- value = COM_FLUSH_RX | COM_FLUSH_TX      */
#define COM_IOC_GETINFO    0x4307  /* -> port (I/O base), value = 1 if present    */

/* parity values for com_ioc_t.parity */
#define COM_PARITY_NONE_   0
#define COM_PARITY_ODD_    1
#define COM_PARITY_EVEN_   2
#define COM_PARITY_MARK_   3
#define COM_PARITY_SPACE_  4

/* Modem control output lines (SETMODEM / GETMODEM) */
#define COM_MCR_DTR        0x01
#define COM_MCR_RTS        0x02

/* Modem status input lines (com_ioc_t.msr) */
#define COM_MSR_CTS        0x10
#define COM_MSR_DSR        0x20
#define COM_MSR_RI         0x40
#define COM_MSR_DCD        0x80

/* GETSTATUS summary bits (com_ioc_t.value) */
#define COM_ST_RX_READY    0x01   /* at least one byte waiting to be read */
#define COM_ST_TX_READY    0x02   /* transmit holding register empty      */
#define COM_ST_ERROR       0x04   /* overrun/parity/framing/break pending */

/* FLUSH selectors */
#define COM_FLUSH_RX       0x01
#define COM_FLUSH_TX       0x02

/* Limits */
#define COM_BAUD_MAX       115200u
#define COM_BAUD_MIN       2u      /* divisor must fit in 16 bits */

typedef struct com_ioc {
    uint32_t cmd;        /* in:  COM_IOC_*                                  */
    int32_t  result;     /* out: 0 or -errno (also the invoke return value) */
    uint32_t baud;       /* 2..115200; on SET, rounded to nearest divisor   */
    uint32_t data_bits;  /* 5..8                                            */
    uint32_t stop_bits;  /* 1 or 2 (2 with 5 data bits = 1.5 stop bits)     */
    uint32_t parity;     /* COM_PARITY_*_                                   */
    uint32_t value;      /* command-specific bitmask, see above             */
    uint32_t lsr;        /* raw Line Status Register                        */
    uint32_t msr;        /* raw Modem Status Register                       */
    uint32_t port;       /* I/O base address                                */
} com_ioc_t;

#endif /* MODUOS_KERNEL_COM_COM_ABI_H */
