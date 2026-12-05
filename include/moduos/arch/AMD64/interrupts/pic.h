#ifndef PIC_H
#define PIC_H

#include <stdint.h>

#define PIC1_COMMAND 0x20
#define PIC1_DATA    0x21
#define PIC2_COMMAND 0xA0
#define PIC2_DATA    0xA1

#define PIC_EOI      0x20

void pic_remap(int offset1, int offset2);
void pic_send_eoi(uint8_t irq);
void pic_mask_irq(uint8_t irq);
void pic_unmask_irq(uint8_t irq);

/*
 * Returns 0 if the PIC can deliver this IRQ, -1 if the caller has to use the
 * APIC (PIC disabled, or the line does not exist on a 8259 pair). Does not
 * touch the mask: drivers that want a line masked keep control of that.
 */
int pic_register_irq(int irq);

int pic_is_enabled(void);

/* Masks every line and makes pic_register_irq() fail from now on. */
void pic_disable(void);

#endif
