#include "moduos/arch/AMD64/syscall/syscall64_stack.h"
#include "moduos/arch/AMD64/gdt.h"
#include "moduos/arch/AMD64/cpu.h"
#include "moduos/kernel/percpu.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/debug.h"
#include <stdint.h>

/*
 * Two consumers need the kernel stack top:
 *   - The TSS RSP0 field, used by hardware on interrupt/exception entry.
 *   - cpu_local->syscall_rsp0 (GS+24), loaded by syscall64_entry after
 *     swapgs.  A global would race across CPUs: another CPU's context
 *     switch can update it between switch_to() and SYSCALL entry.
 *
 * g_syscall_rsp0 remains only as a diagnostic mirror for
 * amd64_syscall_get_kernel_stack(); nothing loads it for a transition.
 */

static uint64_t g_syscall_rsp0;

void amd64_syscall_set_kernel_stack(uint64_t rsp0) {
    if ((rsp0 >> 48) != 0xFFFF || rsp0 < 0xFFFF800000000000ULL)
        return;

    g_syscall_rsp0 = rsp0;

    /* TSS RSP0 - hardware interrupt/exception entry. */
    amd64_tss_set_rsp0(rsp0);

    /* GS slot - SYSCALL entry on this CPU. */
    cpu_local_t *local = cpu_local_get();
    if (local)
        local->syscall_rsp0 = rsp0;

    if (kernel_debug_is_on()) {
        com_write_string(COM1_PORT, "[TSS] Set RSP0=0x");
        char buf[17];
        /* Print as a single 16-digit hex value. */
        static const char hex[] = "0123456789abcdef";
        uint64_t v = rsp0;
        for (int i = 15; i >= 0; i--) {
            buf[i] = hex[v & 0xF];
            v >>= 4;
        }
        buf[16] = '\0';
        com_write_string(COM1_PORT, buf);
        com_write_string(COM1_PORT, "\n");
    }
}

uint64_t amd64_syscall_get_kernel_stack(void) {
    return g_syscall_rsp0;
}