#include "moduos/drivers/input/ps2/mouse.h"
#include "moduos/drivers/input/ps2/ps2.h"
#include "moduos/kernel/io/io.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/arch/AMD64/interrupts/irq.h"
#include "moduos/kernel/events/events.h"
#include "moduos/fs/devfs.h"

#define PS2_DATA_PORT    0x60
#define PS2_STATUS_PORT  0x64
#define PS2_CMD_PORT     0x64

#define PS2_STATUS_OUTPUT_BUFFER (1 << 0)
#define PS2_STATUS_INPUT_BUFFER  (1 << 1)
#define PS2_STATUS_MOUSE_DATA    (1 << 5)

#define PS2_CMD_READ_CONFIG    0x20
#define PS2_CMD_WRITE_CONFIG   0x60
#define PS2_CMD_DISABLE_PORT1  0xAD
#define PS2_CMD_ENABLE_PORT1   0xAE
#define PS2_CMD_ENABLE_PORT2   0xA8
#define PS2_CMD_WRITE_PORT2    0xD4

#define PS2_CFG_IRQ1        (1 << 0)
#define PS2_CFG_IRQ12       (1 << 1)
#define PS2_CFG_CLK1_OFF    (1 << 4)
#define PS2_CFG_CLK2_OFF    (1 << 5)

#define PS2_MOUSE_CMD_RESET        0xFF
#define PS2_MOUSE_CMD_SET_RATE     0xF3
#define PS2_MOUSE_CMD_GET_ID       0xF2
#define PS2_MOUSE_CMD_ENABLE_DATA  0xF4
#define PS2_MOUSE_CMD_DEFAULTS     0xF6

#define PS2_REPLY_ACK     0xFA
#define PS2_REPLY_RESEND  0xFE
#define PS2_REPLY_BAT_OK  0xAA

/*
 * Timeouts are expressed in microseconds, NOT loop iterations. Each poll below
 * includes one io_wait() (a write to port 0x80 = roughly 1 us on real
 * hardware), so the budget is the same on a 4 GHz desktop as on a slow
 * laptop. The old "100000 iterations of inb()" budget was only a few ms on
 * fast real machines, far shorter than a real mouse's reset (BAT) which can
 * take 300-1000+ ms. QEMU answers instantly, which is why it never showed.
 */
#define PS2_CTRL_TIMEOUT_US   50000u     /* controller input/output buffer  */
#define PS2_DEV_TIMEOUT_US    150000u    /* normal device reply (ACK, ID)   */
#define PS2_RESET_TIMEOUT_US  1500000u   /* device self-test after 0xFF     */

static volatile int32_t g_mouse_wheel = 0;
static volatile uint8_t g_mouse_buttons = 0;

static uint8_t pkt[4];
static int pkt_i = 0;
static int has_wheel = 0;

static int ps2_wait_input(uint32_t timeout_us) {
    for (uint32_t i = 0; i < timeout_us; i++) {
        if ((inb(PS2_STATUS_PORT) & PS2_STATUS_INPUT_BUFFER) == 0) return 0;
        io_wait();
    }
    return -1;
}

static int ps2_wait_output(uint8_t *out, uint32_t timeout_us) {
    for (uint32_t i = 0; i < timeout_us; i++) {
        if (inb(PS2_STATUS_PORT) & PS2_STATUS_OUTPUT_BUFFER) {
            uint8_t d = inb(PS2_DATA_PORT);
            if (out) *out = d;
            return 0;
        }
        io_wait();
    }
    return -1;
}

static void ps2_flush_output(void) {
    for (int i = 0; i < 64 && (inb(PS2_STATUS_PORT) & PS2_STATUS_OUTPUT_BUFFER); i++) {
        (void)inb(PS2_DATA_PORT);
        io_wait();
    }
}

static int ps2_ctrl_cmd(uint8_t cmd) {
    if (ps2_wait_input(PS2_CTRL_TIMEOUT_US) != 0) return -1;
    outb(PS2_CMD_PORT, cmd);
    return 0;
}

static int ps2_read_config(uint8_t *cfg) {
    if (ps2_ctrl_cmd(PS2_CMD_READ_CONFIG) != 0) return -1;
    return ps2_wait_output(cfg, PS2_CTRL_TIMEOUT_US);
}

static int ps2_write_config(uint8_t cfg) {
    if (ps2_ctrl_cmd(PS2_CMD_WRITE_CONFIG) != 0) return -1;
    if (ps2_wait_input(PS2_CTRL_TIMEOUT_US) != 0) return -1;
    outb(PS2_DATA_PORT, cfg);
    return 0;
}

/* Send one byte to the mouse (via 0xD4) and wait for its ACK. Real devices
 * answer 0xFE ("resend") now and then, and a late self-test result (0xAA/0x00)
 * can sit in front of the ACK, so retry on 0xFE and skip stray bytes instead
 * of failing on the first byte that isn't 0xFA. */
static int ps2_mouse_send(uint8_t cmd) {
    for (int attempt = 0; attempt < 3; attempt++) {
        if (ps2_wait_input(PS2_CTRL_TIMEOUT_US) != 0) return -1;
        outb(PS2_CMD_PORT, PS2_CMD_WRITE_PORT2);
        if (ps2_wait_input(PS2_CTRL_TIMEOUT_US) != 0) return -1;
        outb(PS2_DATA_PORT, cmd);

        for (int reads = 0; reads < 4; reads++) {
            uint8_t r;
            if (ps2_wait_output(&r, PS2_DEV_TIMEOUT_US) != 0) return -1;
            if (r == PS2_REPLY_ACK) return 0;
            if (r == PS2_REPLY_RESEND) break;   /* resend the command */
            /* anything else: stale byte, keep looking for the ACK */
        }
    }
    return -1;
}

static int ps2_mouse_set_rate(uint8_t rate) {
    if (ps2_mouse_send(PS2_MOUSE_CMD_SET_RATE) != 0) return -1;
    return ps2_mouse_send(rate);
}

/* IntelliMouse negotiation: sample-rate magic 200/100/80 then GETID must
 * report 3 (wheel, 4-byte packets) or 4 (5-button + wheel). The reset
 * response (0xAA, 0x00) must already be drained or the magic sequence
 * shifts out of alignment and the device stays in 3-byte mode. */
static void ps2_mouse_try_enable_wheel(void) {
    if (ps2_mouse_set_rate(200) != 0) return;
    if (ps2_mouse_set_rate(100) != 0) return;
    if (ps2_mouse_set_rate(80) != 0) return;

    if (ps2_mouse_send(PS2_MOUSE_CMD_GET_ID) != 0) return;
    uint8_t id = 0;
    if (ps2_wait_output(&id, PS2_DEV_TIMEOUT_US) != 0) return;
    if (id == 3 || id == 4) has_wheel = 1;
}

int ps2_mouse_init(void) {
    uint8_t config = 0;

    /*
     * IMPORTANT:
     *  - Mask IRQ12 while we program the controller/device; we poll during
     *    init, so no interrupt may race our reads.
     *  - If IRQ12 fires with no handler, irq_dispatch() will EOI but will NOT
     *    drain the PS/2 output buffer, resulting in an interrupt storm.
     */
    irq_mask_line(12);
    irq_install_handler(12, ps2_mouse_irq_handler);

    has_wheel = 0;
    pkt_i = 0;

    /* Silence the keyboard port while we talk to the mouse so keyboard bytes
     * can't land in the middle of the mouse handshake (the controller has one
     * shared output buffer). */
    (void)ps2_ctrl_cmd(PS2_CMD_DISABLE_PORT1);
    ps2_flush_output();

    /* Enable the second port (clears the "port 2 clock disabled" config bit;
     * firmware on real machines often leaves it set). */
    if (ps2_ctrl_cmd(PS2_CMD_ENABLE_PORT2) != 0) {
        com_printf(COM1_PORT, "[PS2-MOUSE] controller not accepting commands\n");
        goto fail_restore_kbd;
    }

    /* Flush BEFORE reading the config byte, otherwise a stale byte in the
     * output buffer is mistaken for the config byte. */
    ps2_flush_output();
    if (ps2_read_config(&config) != 0) {
        /* Never write back a guessed config byte: it would also break the
         * keyboard. Give up instead. */
        com_printf(COM1_PORT, "[PS2-MOUSE] could not read controller config\n");
        goto fail_restore_kbd;
    }
    com_printf(COM1_PORT, "[PS2-MOUSE] config byte = 0x%x\n", (unsigned)config);

    /* Poll-mode while initializing: IRQ12 off, port 2 clock on. */
    config &= ~(PS2_CFG_IRQ12 | PS2_CFG_CLK2_OFF);
    if (ps2_write_config(config) != 0) goto fail_restore_kbd;
    ps2_flush_output();

    /* Reset. Order of replies: ACK (0xFA), self-test (0xAA), device id (0x00).
     * The self-test of a real mouse can take far longer than on an emulator. */
    int present = 0;
    if (ps2_mouse_send(PS2_MOUSE_CMD_RESET) == 0) {
        uint8_t bat = 0, id = 0;
        if (ps2_wait_output(&bat, PS2_RESET_TIMEOUT_US) == 0 && bat == PS2_REPLY_BAT_OK) {
            (void)ps2_wait_output(&id, PS2_DEV_TIMEOUT_US);
            present = 1;
            com_printf(COM1_PORT, "[PS2-MOUSE] reset ok, id=0x%x\n", (unsigned)id);
        } else {
            com_printf(COM1_PORT, "[PS2-MOUSE] reset: no self-test result (got 0x%x)\n",
                       (unsigned)bat);
        }
    } else {
        com_printf(COM1_PORT, "[PS2-MOUSE] reset not acknowledged, trying anyway\n");
    }
    ps2_flush_output();

    /* Defaults are best effort (a reset already does this). */
    (void)ps2_mouse_send(PS2_MOUSE_CMD_DEFAULTS);

    ps2_mouse_try_enable_wheel();

    int enable_rc = ps2_mouse_send(PS2_MOUSE_CMD_ENABLE_DATA);
    if (enable_rc != 0 && !present) {
        com_printf(COM1_PORT, "[PS2-MOUSE] no PS/2 mouse detected\n");
        goto fail_restore_kbd;
    }
    if (enable_rc != 0) {
        com_printf(COM1_PORT, "[PS2-MOUSE] enable-reporting (0xF4) not ACKed, continuing\n");
    }
    ps2_flush_output();

    /* Now turn on IRQ12 in the controller and bring the keyboard port back. */
    config &= ~(PS2_CFG_CLK1_OFF | PS2_CFG_CLK2_OFF);
    config |= (PS2_CFG_IRQ1 | PS2_CFG_IRQ12);
    if (ps2_write_config(config) != 0) goto fail_restore_kbd;
    (void)ps2_ctrl_cmd(PS2_CMD_ENABLE_PORT1);
    ps2_flush_output();

    pkt_i = 0;
    irq_unmask_line(12);
    com_printf(COM1_PORT, "[PS2-MOUSE] ready (%s)\n", has_wheel ? "wheel" : "3-button");
    return 0;

fail_restore_kbd:
    (void)ps2_ctrl_cmd(PS2_CMD_ENABLE_PORT1);
    ps2_flush_output();
    return -1;
}

static void mouse_push_move(int dx, int dy) {
    if (dx == 0 && dy == 0) return;
    Event e;
    e.type = EVENT_MOUSE_MOVE;
    e.timestamp = 0;
    e.data.mouse.delta_x = (int16_t)dx;
    e.data.mouse.delta_y = (int16_t)dy;
    e.data.mouse.buttons = g_mouse_buttons;
    e.data.mouse.wheel = 0;
    input_submit_event(&e);
}

static void mouse_push_buttons(uint8_t new_buttons) {
    if (new_buttons == g_mouse_buttons) return;
    g_mouse_buttons = new_buttons;
    Event e;
    e.type = EVENT_MOUSE_BUTTON;
    e.timestamp = 0;
    e.data.mouse.delta_x = 0;
    e.data.mouse.delta_y = 0;
    e.data.mouse.buttons = g_mouse_buttons;
    e.data.mouse.wheel = 0;
    input_submit_event(&e);
}

static void mouse_push_wheel(int wheel) {
    if (wheel == 0) return;
    g_mouse_wheel += wheel;
    Event e;
    e.type = EVENT_MOUSE_WHEEL;
    e.timestamp = 0;
    e.data.mouse.delta_x = 0;
    e.data.mouse.delta_y = 0;
    e.data.mouse.buttons = g_mouse_buttons;
    e.data.mouse.wheel = (int16_t)wheel;
    input_submit_event(&e);
}

/* Feed one byte that the controller flagged as coming from the mouse. */
void ps2_mouse_process_byte(uint8_t data) {
    /* Packet sync: first byte must have bit3 set */
    if (pkt_i == 0 && (data & 0x08) == 0) {
        return;
    }

    pkt[pkt_i++] = data;
    int need = has_wheel ? 4 : 3;
    if (pkt_i < need) {
        return;
    }
    pkt_i = 0;

    uint8_t b0 = pkt[0];
    /* Overflow bits set => the deltas are garbage; drop the movement but still
     * honour the buttons. */
    int overflow = (b0 & 0xC0) != 0;

    /* pkt[1]/pkt[2] are the LOW 8 bits of a 9-bit two's-complement value.
     * Take them unsigned and apply the sign from byte 0. (The previous
     * code sign-extended the byte AND subtracted 256, so every small
     * leftward/downward move came out ~256 counts too far.) */
    int dx = (int)pkt[1];
    int dy = (int)pkt[2];
    if (b0 & 0x10) dx -= 256;
    if (b0 & 0x20) dy -= 256;
    if (overflow) { dx = 0; dy = 0; }

    // Y is typically negative when moving up; convert to screen coords
    uint8_t buttons = 0;
    if (b0 & 0x01) buttons |= 1; // L
    if (b0 & 0x02) buttons |= 2; // R
    if (b0 & 0x04) buttons |= 4; // M

    if (buttons != g_mouse_buttons) {
        mouse_push_buttons(buttons);
    }

    if (dx != 0 || dy != 0) {
        mouse_push_move(dx, -dy);
    }

    if (has_wheel) {
        /* Byte 3 low nibble is a signed 4-bit wheel delta (>0 = up/away);
         * high nibble holds buttons 4/5. */
        int wheel = pkt[3] & 0x0F;
        if (wheel & 0x08) wheel -= 16;
        mouse_push_wheel(wheel);
    }
}

void ps2_mouse_irq_handler(void) {
    /*
     * Drain everything the controller has. The i8042 has ONE output buffer
     * shared by keyboard and mouse; the AUX bit (status bit 5) says who the
     * byte belongs to. Route by that bit in BOTH IRQ handlers so a byte is
     * never eaten by the wrong driver (the old code discarded keyboard bytes
     * here and the keyboard handler swallowed mouse bytes unconditionally).
     */
    for (int safety = 0; safety < 32; safety++) {
        uint8_t status = inb(PS2_STATUS_PORT);
        if (!(status & PS2_STATUS_OUTPUT_BUFFER)) {
            break;
        }
        uint8_t data = inb(PS2_DATA_PORT);
        if (status & PS2_STATUS_MOUSE_DATA) {
            ps2_mouse_process_byte(data);
        } else {
            ps2_kbd_process_byte(data);
        }
    }
}

// Expose state to devfs (implemented in devfs.c)
int32_t devfs_mouse_get_x(void) { return input_pointer_get_x(); }
int32_t devfs_mouse_get_y(void) { return input_pointer_get_y(); }
uint8_t devfs_mouse_get_buttons(void) { return input_pointer_get_buttons(); }
int32_t devfs_mouse_take_wheel(void) { int32_t w = g_mouse_wheel; g_mouse_wheel = 0; return w; }
