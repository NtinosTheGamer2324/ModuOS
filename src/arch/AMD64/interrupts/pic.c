#include "moduos/arch/AMD64/interrupts/pic.h"
#include "moduos/kernel/io/io.h"

#define ICW1_INIT  0x10
#define ICW1_ICW4  0x01
#define ICW4_8086  0x01

static int g_pic_enabled = 1;

void pic_remap(int offset1, int offset2)
{
    uint8_t pic1_mask = inb(PIC1_DATA);
    uint8_t pic2_mask = inb(PIC2_DATA);

    outb(PIC1_COMMAND, ICW1_INIT | ICW1_ICW4);
    io_wait();
    outb(PIC2_COMMAND, ICW1_INIT | ICW1_ICW4);
    io_wait();

    outb(PIC1_DATA, offset1);
    io_wait();
    outb(PIC2_DATA, offset2);
    io_wait();

    outb(PIC1_DATA, 0x04);
    io_wait();
    outb(PIC2_DATA, 0x02);
    io_wait();

    outb(PIC1_DATA, ICW4_8086);
    io_wait();
    outb(PIC2_DATA, ICW4_8086);
    io_wait();

    // restore saved masks
    outb(PIC1_DATA, pic1_mask);
    io_wait();
    outb(PIC2_DATA, pic2_mask);
    io_wait();
}

void pic_send_eoi(uint8_t irq)
{
    if (irq >= 8) {
        outb(PIC2_COMMAND, PIC_EOI);
    }
    outb(PIC1_COMMAND, PIC_EOI);
}

void pic_mask_irq(uint8_t irq) {
    if (irq >= 16)
        return;
    uint16_t port;
    uint8_t value;
    if (irq < 8) {
        port = PIC1_DATA;
    } else {
        port = PIC2_DATA;
        irq -= 8;
    }
    value = inb(port) | (1u << irq);
    outb(port, value);
}

void pic_unmask_irq(uint8_t irq) {
    if (irq >= 16)
        return;
    uint16_t port;
    uint8_t value;
    if (irq < 8) {
        port = PIC1_DATA;
    } else {
        port = PIC2_DATA;
        irq -= 8;
        /* Slave lines only reach the CPU through the master's cascade input
         * (IRQ2). Firmware on real machines may leave it masked; QEMU doesn't. */
        outb(PIC1_DATA, inb(PIC1_DATA) & (uint8_t)~(1u << 2));
    }
    value = inb(port) & (uint8_t)~(1u << irq);
    outb(port, value);
}

int pic_register_irq(int irq)
{
    if (!g_pic_enabled || irq < 0 || irq > 15)
        return -1;
    return 0;
}

int pic_is_enabled(void)
{
    return g_pic_enabled;
}

void pic_disable(void)
{
    outb(PIC1_DATA, 0xFF);
    outb(PIC2_DATA, 0xFF);
    g_pic_enabled = 0;
}
