#ifndef MSI_H
#define MSI_H

/*
 * Message Signalled Interrupts (MSI and MSI-X).
 *
 * Messages are delivered edge-triggered to one CPU's local APIC (the BSP unless
 * retargeted with pci_msi*_set_cpu()) on a vector
 * range separate from the IRQ lines, so they need no I/O APIC routing and are
 * never shared. All enable functions fail while the PIC is in use; drivers
 * fall back to INTx in that case.
 *
 * Handlers run in IRQ context and must not send an EOI. A handler retargeted to
 * an AP runs concurrently with the rest of the driver, so masking interrupts
 * locally no longer protects shared state; use a spinlock.
 */

#include <stdint.h>
#include "moduos/drivers/PCI/pci.h"

typedef void (*msi_handler_t)(void *ctx);

/*
 * Single-vector MSI. The handler is live on return, so the device's own
 * interrupt sources should be enabled only afterwards. Sets bus mastering and
 * disables INTx. Returns 0, or -1 if unavailable.
 */
int  pci_msi_enable(pci_device_t *dev, msi_handler_t handler, void *ctx);
/* Waits for a handler running on another CPU, unless called from IRQ context.
 * Do not hold a lock the handler takes. Same for pci_msix_disable(). */
void pci_msi_disable(pci_device_t *dev);
/*
 * Retargets the interrupt. `cpu` is the logical CPU number (0 = BSP). Returns
 * -1 if that CPU is not running; APs come up after boot-time module loading.
 */
int  pci_msi_set_cpu(pci_device_t *dev, uint32_t cpu);

/* Number of MSI-X table entries the device implements, 0 if no MSI-X. */
int  pci_msix_table_size(pci_device_t *dev);

/*
 * Allocates `nvec` vectors for table entries 0..nvec-1, all or nothing. Every
 * entry starts masked; pci_msix_set_handler() unmasks it.
 */
int  pci_msix_enable(pci_device_t *dev, int nvec);
/* A live handler cannot be replaced; disable and enable again. */
int  pci_msix_set_handler(pci_device_t *dev, int entry, msi_handler_t handler,
                          void *ctx);
/* Unmasking an entry without a handler is refused. */
int  pci_msix_set_masked(pci_device_t *dev, int entry, int masked);
int  pci_msix_set_cpu(pci_device_t *dev, int entry, uint32_t cpu);
void pci_msix_disable(pci_device_t *dev);

/* Entered from the IDT stubs, not for general use. */
void msi_dispatch(uint32_t index);

#endif // MSI_H
