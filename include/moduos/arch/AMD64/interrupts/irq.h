// irq.h
#ifndef IRQ_H
#define IRQ_H

#include <stdint.h>

typedef void (*irq_handler_t)(void);
typedef int (*irq_shared_handler_t)(void);

/* IRQ nesting depth of the calling CPU. schedule() must not run inside one. */
void irq_enter(void);
void irq_exit(void);
int irq_in_handler(void);

/*
 * Handlers are indexed by IRQ line. Lines 0-15 are the legacy ISA numbers
 * (also what PCI interrupt_line reports); on APIC systems they are routed
 * through the MADT interrupt source overrides. Lines 16 and up are treated as
 * GSIs directly. A line always uses vector IRQ_VECTOR_BASE + line.
 */
#define IRQ_MAX_LINES       48
#define IRQ_VECTOR_BASE     0x20
#define IRQ_MAX_SHARED_HANDLERS 8

/* MSI/MSI-X vectors (see drivers/PCI/msi.h); keep in step with isr.asm. */
#define MSI_VECTOR_BASE     0x90
#define MSI_VECTOR_COUNT    64

/*
 * Trigger/polarity of the line. 0 means "ISA default": edge/active-high
 * unless the MADT says otherwise. Anything non-zero is taken literally and
 * only matters when the I/O APIC is in use.
 */
#define IRQ_FLAG_TRIGGER_LEVEL  (1u << 0)
#define IRQ_FLAG_POLARITY_LOW   (1u << 1)
#define IRQ_FLAG_PCI            (IRQ_FLAG_TRIGGER_LEVEL | IRQ_FLAG_POLARITY_LOW)

/*
 * Register a C-level handler. Returns 0 on success, -1 if neither the PIC nor
 * the APIC could take the line. The handler must not send an EOI;
 * irq_dispatch() does that for whichever controller delivered the interrupt.
 */
int irq_install_handler(int irq, irq_handler_t handler);
int irq_install_handler_flags(int irq, irq_handler_t handler, uint32_t flags);
int irq_register_shared_handler(int irq, irq_shared_handler_t handler,
                                uint32_t flags);
void irq_uninstall_handler(int irq);

/* Controller-agnostic mask/unmask. Safe to call before the handler exists. */
int irq_mask_line(int irq);
int irq_unmask_line(int irq);

/*
 * Switches IRQ delivery from the PIC to the APIC and re-routes every handler
 * that is already installed. Returns 0 on success; -1 leaves the PIC active.
 */
int irq_enable_apic_backend(void);

/*
 * No-op kept for the SQRM API slot formerly bound to pic_send_eoi(); modules
 * built before the central-EOI change still call it.
 */
void irq_compat_eoi(uint8_t irq);

// Called from assembly stubs
void irq_dispatch(uint8_t irq);

// Initialize all IRQs (set in IDT)
void irq_init(void);

#endif
