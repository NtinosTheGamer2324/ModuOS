// SPDX-License-Identifier: GPL-2.0-only
//
// com_dev.c - DevFS nodes for the legacy 16550 UART serial ports.
//
//   $/dev/serial/com1   (I/O 0x3F8)
//   $/dev/serial/com2   (I/O 0x2F8)
//   $/dev/serial/com3   (I/O 0x3E8)
//   $/dev/serial/com4   (I/O 0x2E8)
//
// Semantics
//   read   Returns whatever bytes are waiting in the UART (up to `count`).
//          Blocking by default: waits for at least one byte. With O_NONBLOCK
//          it returns 0 when nothing is pending.
//   write  Transmits all `count` bytes. Returns the number actually sent
//          (short count if the transmitter times out).
//   invoke ioctl-style control via SYS_INVOKE with a com_ioc_t (see
//          moduos/kernel/COM/com_abi.h): get/set baud, data bits, stop bits and
//          parity; read line/modem status; drive DTR/RTS; flush FIFOs.
//
// A node is registered for every port so the namespace is stable, but a port
// whose UART is not physically present (or not emulated) fails open-time use
// with -ENODEV on read/write. Presence is probed once at registration via the
// UART scratch register.
//
// NOTE: COM1 is also the kernel log port. Userland writes to com1 interleave
// with kernel log output and are captured in the COM1 panic transcript.

#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/COM/com_abi.h"
#include "moduos/kernel/io/io.h"
#include "moduos/fs/devfs.h"
#include "moduos/fs/fd.h"
#include "moduos/kernel/memory/memory.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/memory/usercopy.h"
#include "moduos/kernel/errno.h"

#define COM_DEV_COUNT 4

typedef struct {
    uint16_t port;
    int      present;
    /* Shadow of the line settings last programmed (boot default 115200 8N1). */
    uint32_t baud;
    uint32_t data_bits;
    uint32_t stop_bits;
    uint32_t parity;
} com_dev_port_t;

typedef struct {
    com_dev_port_t *port;
    int             nonblock;
} com_dev_file_t;

#define COM_DEFAULTS 115200u, 8u, 1u, COM_PARITY_NONE_
static com_dev_port_t     g_com_ports[COM_DEV_COUNT] = {
    { COM1_PORT, 0, COM_DEFAULTS }, { COM2_PORT, 0, COM_DEFAULTS },
    { COM3_PORT, 0, COM_DEFAULTS }, { COM4_PORT, 0, COM_DEFAULTS },
};
static devfs_device_ops_t g_com_ops[COM_DEV_COUNT];
static const char        *g_com_names[COM_DEV_COUNT] = { "com1", "com2", "com3", "com4" };
static const char        *g_com_paths[COM_DEV_COUNT] = {
    "serial/com1", "serial/com2", "serial/com3", "serial/com4",
};

/* Probe for a 16550-compatible UART using the scratch register. An absent
 * port floats the bus and reads back 0xFF (or fails the write/readback). */
static int com_dev_probe(uint16_t port) {
    uint8_t saved = inb(port + COM_SCRATCH_REG);
    outb(port + COM_SCRATCH_REG, 0x5A);
    if (inb(port + COM_SCRATCH_REG) != 0x5A) { return 0; }
    outb(port + COM_SCRATCH_REG, 0xA5);
    if (inb(port + COM_SCRATCH_REG) != 0xA5) { return 0; }
    outb(port + COM_SCRATCH_REG, saved);
    return 1;
}

/* ---- ops ------------------------------------------------------------- */

static void *com_dev_open(void *ctx, int flags) {
    com_dev_port_t *p = (com_dev_port_t *)ctx;
    if (!p) return NULL;
    com_dev_file_t *f = (com_dev_file_t *)kzalloc(sizeof(*f));
    if (!f) return NULL;
    f->port     = p;
    f->nonblock = (flags & O_NONBLOCK) != 0;
    return f;
}

static int com_dev_close(void *ctx) {
    if (ctx) kfree(ctx);
    return 0;
}

static ssize_t com_dev_read(void *ctx, void *buf, size_t count) {
    com_dev_file_t *f = (com_dev_file_t *)ctx;
    if (!f || !f->port || !buf) return -EINVAL;
    if (!f->port->present) return -ENODEV;
    if (count == 0) return 0;

    uint16_t port = f->port->port;

    if (!com_data_available(port)) {
        if (f->nonblock) return 0;
        while (!com_data_available(port))
            process_yield();
    }

    uint8_t *out = (uint8_t *)buf;
    size_t n = 0;
    while (n < count && com_data_available(port)) {
        uint8_t b;
        if (com_read_byte(port, &b) != 1) break;
        out[n++] = b;
    }
    return (ssize_t)n;
}

static ssize_t com_dev_write(void *ctx, const void *buf, size_t count) {
    com_dev_file_t *f = (com_dev_file_t *)ctx;
    if (!f || !f->port || !buf) return -EINVAL;
    if (!f->port->present) return -ENODEV;

    const uint8_t *in = (const uint8_t *)buf;
    size_t n = 0;
    while (n < count) {
        if (com_write_byte(f->port->port, in[n]) != 0) break;
        n++;
    }
    if (n == 0 && count > 0) return -EIO;
    return (ssize_t)n;
}

/* ---- invoke (ioctl) -------------------------------------------------- */

static int com_dev_apply_config(com_dev_port_t *p, uint32_t baud, uint32_t data_bits,
                                uint32_t stop_bits, uint32_t parity) {
    if (baud < COM_BAUD_MIN || baud > COM_BAUD_MAX) return -EINVAL;
    if (data_bits < 5 || data_bits > 8)             return -EINVAL;
    if (stop_bits != 1 && stop_bits != 2)           return -EINVAL;

    uint8_t lcr = (uint8_t)(data_bits - 5);          /* COM_DATA_5..8_BITS */
    if (stop_bits == 2) lcr |= COM_STOP_2_BITS;
    switch (parity) {
        case COM_PARITY_NONE_:  lcr |= COM_PARITY_NONE;  break;
        case COM_PARITY_ODD_:   lcr |= COM_PARITY_ODD;   break;
        case COM_PARITY_EVEN_:  lcr |= COM_PARITY_EVEN;  break;
        case COM_PARITY_MARK_:  lcr |= COM_PARITY_MARK;  break;
        case COM_PARITY_SPACE_: lcr |= COM_PARITY_SPACE; break;
        default: return -EINVAL;
    }

    /* Nearest divisor of the 115200 Hz base clock; report the real rate back. */
    uint32_t div = (COM_BAUD_MAX + baud / 2) / baud;
    if (div < 1) div = 1;
    if (div > 0xFFFF) return -EINVAL;

    if (com_set_line(p->port, (uint16_t)div, lcr) != 0) return -EIO;

    p->baud      = COM_BAUD_MAX / div;
    p->data_bits = data_bits;
    p->stop_bits = stop_bits;
    p->parity    = parity;
    return 0;
}

static void com_dev_fill_state(com_dev_port_t *p, com_ioc_t *io) {
    uint8_t lsr = com_get_line_status(p->port);
    io->baud      = p->baud;
    io->data_bits = p->data_bits;
    io->stop_bits = p->stop_bits;
    io->parity    = p->parity;
    io->lsr       = lsr;
    io->msr       = com_get_modem_status(p->port);
    io->port      = p->port;
}

static ssize_t com_dev_invoke(void *ctx, const void *in_buf, size_t in_size,
                              void *out_buf, size_t out_size) {
    com_dev_file_t *f = (com_dev_file_t *)ctx;
    if (!f || !f->port) return -EBADF;
    if (!in_buf || in_size < 8) return -EINVAL;   /* at least cmd + result */

    com_dev_port_t *p = f->port;
    com_ioc_t io;
    size_t cp = in_size < sizeof(io) ? in_size : sizeof(io);
    memset(&io, 0, sizeof(io));
    if (usercopy_from_user(&io, in_buf, cp) != 0) return -EFAULT;

    int rc = 0;
    io.result = 0;

    if (!p->present && io.cmd != COM_IOC_GETINFO) {
        rc = -ENODEV;
    } else {
        switch (io.cmd) {
        case COM_IOC_GETCONFIG:
            break;

        case COM_IOC_SETCONFIG:
            rc = com_dev_apply_config(p, io.baud, io.data_bits,
                                      io.stop_bits, io.parity);
            break;

        case COM_IOC_GETSTATUS: {
            uint8_t lsr = com_get_line_status(p->port);
            io.value = 0;
            if (lsr & COM_LSR_DATA_READY)       io.value |= COM_ST_RX_READY;
            if (lsr & COM_LSR_TX_HOLDING_EMPTY) io.value |= COM_ST_TX_READY;
            if (lsr & (COM_LSR_OVERRUN_ERROR | COM_LSR_PARITY_ERROR |
                       COM_LSR_FRAMING_ERROR | COM_LSR_BREAK_INDICATOR))
                io.value |= COM_ST_ERROR;
            break;
        }

        case COM_IOC_SETMODEM:
            rc = com_set_modem_lines(p->port,
                                     (io.value & COM_MCR_DTR) != 0,
                                     (io.value & COM_MCR_RTS) != 0);
            if (rc) rc = -EIO;
            break;

        case COM_IOC_GETMODEM:
            io.value = com_get_modem_ctrl(p->port) & (COM_MCR_DTR | COM_MCR_RTS);
            break;

        case COM_IOC_FLUSH:
            if (io.value & ~(uint32_t)(COM_FLUSH_RX | COM_FLUSH_TX)) { rc = -EINVAL; break; }
            rc = com_flush_fifo(p->port,
                                (io.value & COM_FLUSH_RX) != 0,
                                (io.value & COM_FLUSH_TX) != 0);
            if (rc) rc = -EIO;
            break;

        case COM_IOC_GETINFO:
            io.value = (uint32_t)p->present;
            break;

        default:
            rc = -EINVAL;
            break;
        }
    }

    if (rc == 0 && p->present) com_dev_fill_state(p, &io);
    else if (rc == 0)          io.port = p->port;   /* GETINFO on an absent port */
    io.result = rc;

    /* Always copy the reply back so callers can read io.result too. */
    if (out_buf && out_size) {
        size_t oc = out_size < sizeof(io) ? out_size : sizeof(io);
        if (usercopy_to_user(out_buf, &io, oc) != 0) return -EFAULT;
    }
    return rc;
}

/* ---- $/dev/serial1: kernel log (temporary debugging aid) ------------- */

/* Each open takes its own snapshot of the in-memory COM1 transcript, so a
 * reader reaches EOF even if the log keeps growing while it is printed. */
typedef struct {
    uint32_t size;
    uint32_t pos;
    char     data[];
} klog_file_t;

static void *klog_open(void *ctx, int flags) {
    (void)ctx; (void)flags;
    uint32_t size = com1_log_count();
    klog_file_t *f = (klog_file_t *)kmalloc(sizeof(*f) + size);
    if (!f) return NULL;
    for (uint32_t i = 0; i < size; i++) f->data[i] = com1_log_get(i);
    f->size = size;
    f->pos  = 0;
    return f;
}

static ssize_t klog_read(void *ctx, void *buf, size_t count) {
    klog_file_t *f = (klog_file_t *)ctx;
    if (!f || !buf) return -EINVAL;
    size_t left = f->size - f->pos;
    if (count > left) count = left;
    memcpy(buf, f->data + f->pos, count);
    f->pos += (uint32_t)count;
    return (ssize_t)count; /* 0 = end of file */
}

static const devfs_device_ops_t g_klog_ops = {
    .name  = "serial1",
    .open  = klog_open,
    .read  = klog_read,
    .close = com_dev_close,
};

/* ---- registration ---------------------------------------------------- */

int com_devfs_init(void) {
    devfs_owner_t owner = { .kind = DEVFS_OWNER_KERNEL, .id = "serial" };
    int rc = 0;

    devfs_mkdir_p("serial", owner);
    if (devfs_register_path("serial1", &g_klog_ops, NULL, owner) != 0) rc = -1;

    for (int i = 0; i < COM_DEV_COUNT; i++) {
        com_dev_port_t *p = &g_com_ports[i];
        p->present = com_is_initialized(p->port) ? 1 : com_dev_probe(p->port);
        if (p->present && !com_is_initialized(p->port))
            com_early_init(p->port);

        g_com_ops[i] = (devfs_device_ops_t){
            .name  = g_com_names[i],
            .open  = com_dev_open,
            .read  = com_dev_read,
            .write = com_dev_write,
            .close = com_dev_close,
            .invoke = com_dev_invoke,
        };
        int r = devfs_register_path(g_com_paths[i], &g_com_ops[i], p, owner);
        if (r != 0 && rc == 0) rc = r;

        com_write_string(COM1_PORT, "[DEVFS] $/dev/serial/");
        com_write_string(COM1_PORT, g_com_names[i]);
        com_write_string(COM1_PORT, p->present ? " (present)\n" : " (no UART detected)\n");
    }
    return rc;
}
