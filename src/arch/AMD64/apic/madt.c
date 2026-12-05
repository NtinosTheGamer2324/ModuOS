#include "moduos/arch/AMD64/apic/madt.h"
#include "moduos/drivers/power/ACPI.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/macros.h"
#include "moduos/kernel/memory/string.h"

static madt_info_t g_madt_info;
static int g_madt_valid;

static void madt_add_cpu(uint32_t uid, uint32_t apic_id, uint32_t flags)
{
    if (g_madt_info.cpu_count >= MADT_MAX_CPUS)
        return;

    madt_cpu_t *cpu = &g_madt_info.cpus[g_madt_info.cpu_count++];
    cpu->uid = uid;
    cpu->apic_id = apic_id;
    cpu->enabled = (flags & (MADT_LAPIC_ENABLED | MADT_LAPIC_ONLINE_CAPABLE))
                       ? 1
                       : 0;
}

int madt_parse(void)
{
    madt_t *madt = acpi_get_madt();
    if (!madt)
        return -1;

    memset(&g_madt_info, 0, sizeof(g_madt_info));
    g_madt_valid = 0;

    g_madt_info.lapic_phys = madt->local_apic_address;
    g_madt_info.pcat_compat = (madt->flags & MADT_FLAG_PCAT_COMPAT) ? 1 : 0;

    const uint8_t *ptr = madt->entries;
    const uint8_t *end = (const uint8_t *)madt + madt->header.length;

    while (ptr + sizeof(madt_entry_header_t) <= end) {
        const madt_entry_header_t *hdr = (const madt_entry_header_t *)ptr;

        /* A zero or overrunning length would loop forever or read past the
         * table; firmware bugs here are not unheard of. */
        if (hdr->length < sizeof(madt_entry_header_t) ||
            ptr + hdr->length > end)
            break;

        switch (hdr->type) {
        case MADT_ENTRY_LOCAL_APIC: {
            if (hdr->length < sizeof(madt_local_apic_t))
                break;
            const madt_local_apic_t *e = (const madt_local_apic_t *)ptr;
            madt_add_cpu(e->processor_id, e->apic_id, e->flags);
            break;
        }
        case MADT_ENTRY_LOCAL_X2APIC: {
            if (hdr->length < sizeof(madt_local_x2apic_t))
                break;
            const madt_local_x2apic_t *e = (const madt_local_x2apic_t *)ptr;
            madt_add_cpu(e->processor_uid, e->x2apic_id, e->flags);
            break;
        }
        case MADT_ENTRY_IOAPIC: {
            if (hdr->length < sizeof(madt_ioapic_t) ||
                g_madt_info.ioapic_count >= MADT_MAX_IOAPICS)
                break;
            const madt_ioapic_t *e = (const madt_ioapic_t *)ptr;
            madt_ioapic_info_t *io =
                &g_madt_info.ioapics[g_madt_info.ioapic_count++];
            io->id = e->ioapic_id;
            io->phys_addr = e->ioapic_address;
            io->gsi_base = e->global_system_interrupt_base;
            break;
        }
        case MADT_ENTRY_INT_OVERRIDE: {
            if (hdr->length < sizeof(madt_interrupt_override_t) ||
                g_madt_info.override_count >= MADT_MAX_OVERRIDES)
                break;
            const madt_interrupt_override_t *e =
                (const madt_interrupt_override_t *)ptr;
            madt_override_t *ov =
                &g_madt_info.overrides[g_madt_info.override_count++];
            ov->source_irq = e->irq_source;
            ov->gsi = e->global_system_interrupt;
            ov->flags = e->flags;
            break;
        }
        case MADT_ENTRY_LOCAL_APIC_NMI: {
            if (hdr->length < sizeof(madt_local_apic_nmi_t) ||
                g_madt_info.nmi_count >= MADT_MAX_NMIS)
                break;
            const madt_local_apic_nmi_t *e =
                (const madt_local_apic_nmi_t *)ptr;
            madt_nmi_t *nmi = &g_madt_info.nmis[g_madt_info.nmi_count++];
            nmi->uid = (e->processor_id == 0xFF) ? MADT_UID_ALL
                                                  : e->processor_id;
            nmi->lint = e->lint;
            nmi->flags = e->flags;
            break;
        }
        case MADT_ENTRY_LOCAL_APIC_OVERRIDE: {
            if (hdr->length < sizeof(madt_local_apic_override_t))
                break;
            const madt_local_apic_override_t *e =
                (const madt_local_apic_override_t *)ptr;
            g_madt_info.lapic_phys = e->local_apic_address;
            break;
        }
        default:
            break;
        }

        ptr += hdr->length;
    }

    g_madt_valid = 1;

    com_printf(COM1_PORT,
               "[MADT] lapic=0x%x cpus=%u ioapics=%u overrides=%u nmis=%u "
               "pcat_compat=%d\n",
               (uint32_t)g_madt_info.lapic_phys, g_madt_info.cpu_count,
               g_madt_info.ioapic_count, g_madt_info.override_count,
               g_madt_info.nmi_count, g_madt_info.pcat_compat);

    for (uint32_t i = 0; i < g_madt_info.ioapic_count; i++) {
        const madt_ioapic_info_t *io = &g_madt_info.ioapics[i];
        com_printf(COM1_PORT, "[MADT] ioapic id=%d addr=0x%x gsi_base=%u\n",
                   io->id, io->phys_addr, io->gsi_base);
    }

    for (uint32_t i = 0; i < g_madt_info.override_count; i++) {
        const madt_override_t *ov = &g_madt_info.overrides[i];
        com_printf(COM1_PORT,
                   "[MADT] override irq=%d -> gsi=%u flags=0x%x\n",
                   ov->source_irq, ov->gsi, ov->flags);
    }

    return 0;
}

const madt_info_t *madt_get_info(void)
{
    return g_madt_valid ? &g_madt_info : NULL;
}

void madt_resolve_isa_irq(uint8_t irq, uint32_t *gsi, uint16_t *inti_flags)
{
    *gsi = irq;
    *inti_flags = 0;

    if (!g_madt_valid)
        return;

    for (uint32_t i = 0; i < g_madt_info.override_count; i++) {
        const madt_override_t *ov = &g_madt_info.overrides[i];
        if (ov->source_irq == irq) {
            *gsi = ov->gsi;
            *inti_flags = ov->flags;
            return;
        }
    }
}
