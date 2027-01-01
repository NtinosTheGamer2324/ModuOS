//kernel.c
#include <stdint.h>
#include "moduos/kernel/tty/tty.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/drivers/graphics/VGA.h"
#include "moduos/kernel/macros.h"
#include "moduos/kernel/panic.h"
#include "moduos/kernel/interrupts/timer.h"
#include "moduos/arch/AMD64/apic/apic.h"
#include "moduos/kernel/kernel.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/multiboot2.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/bootscreen.h"
#include "moduos/kernel/kthread.h"
#include "moduos/kernel/mdinit.h"
#include "moduos/kernel/debug.h"

int acpi_initialized;
int boot_drive_index = -1;  // Global to store boot drive
int boot_drive_slot = -1;
extern uint64_t multiboot_info_ptr;

// Helpers
static void com_print_hex64(uint64_t v) {
    const char hex[] = "0123456789abcdef";
    char buf[19];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; ++i) {
        buf[2 + i] = hex[(v >> ((15 - i) * 4)) & 0xF];
    }
    buf[18] = 0;
    com_write_string(COM1_PORT, buf);
}

static void com_print_dec64(uint64_t v) {
    char tmp[32];
    int pos = 0;
    if (v == 0) { 
        com_write_string(COM1_PORT, "0"); 
        return; 
    }
    while (v > 0 && pos < 31) {
        tmp[pos++] = '0' + (v % 10);
        v /= 10;
    }
    for (int i = pos - 1; i >= 0; i--) {
        char c[2] = { tmp[i], 0 };
        com_write_string(COM1_PORT, c);
    }
}

int kernel_get_boot_drive(void) {
    return boot_drive_index;
}

int kernel_get_boot_slot(void) {
    return boot_drive_slot;
}

fs_mount_t* kernel_get_boot_mount(void) {
    if (boot_drive_slot < 0) {
        return NULL;
    }
    return fs_get_mount(boot_drive_slot);
}

static int cmdline_has_token(const char *cmdline, const char *token) {
    if (!cmdline || !token || !token[0]) return 0;
    size_t tlen = strlen(token);
    for (size_t i = 0; cmdline[i]; i++) {
        // token must start at beginning or after whitespace
        if (i > 0 && cmdline[i-1] != ' ' && cmdline[i-1] != '\t') continue;
        // match token
        size_t j = 0;
        while (j < tlen && cmdline[i + j] == token[j]) j++;
        if (j != tlen) continue;
        // token must end at end or whitespace
        char end = cmdline[i + j];
        if (end == 0 || end == ' ' || end == '\t') return 1;
    }
    return 0;
}

static uint64_t g_kernel_mb2_ptr = 0;

uint64_t kernel_get_mb2_ptr(void) {
    return g_kernel_mb2_ptr;
}

// Kernel main, main64.asm needs this or else it will go kaput.
void kernel_main(uint64_t mb2_ptr)
{
    // Boot arg selection:
    //  --noapic            - Disables APIC 
    //  --pit_hz=NUM        - Sets the PIT/LAPIC Timer frequency.
    //  --debug=on/med/off  - ON: Full debug (dont use) MED: Limited debug (Default) OFF: NO Debug
    //  --panicserial       - The panic handler will automatically go to the Embeded COM1 Diagnostic Viewer.


    const char *cmdline = NULL;
    struct multiboot_tag *t = multiboot2_find_tag((void*)(uintptr_t)mb2_ptr, MULTIBOOT_TAG_TYPE_CMDLINE);
    if (t) {
        struct multiboot_tag_string *s = (struct multiboot_tag_string*)t;
        cmdline = s->string;
    }

    com_write_string(COM1_PORT, "[BOOT] cmdline: ");
    if (cmdline) {
        // Print cmdline (bounded)
        for (int i = 0; i < 160 && cmdline[i]; i++) {
            char c[2] = { cmdline[i], 0 };
            com_write_string(COM1_PORT, c);
        }

        com_write_string(COM1_PORT, "\n");

        /* Add Debug level arg support */
        if (strstr(cmdline, "--debug=on") != NULL) {
            kernel_debug_set_level(KDBG_ON);
            COM_LOG_INFO(COM1_PORT, "KDBG: ON");
        } else if (strstr(cmdline, "--debug=med") != NULL) {
            kernel_debug_set_level(KDBG_MED);
            COM_LOG_INFO(COM1_PORT, "KDBG: MEDIUM");
        } else {
            kernel_debug_set_level(KDBG_OFF);
            COM_LOG_INFO(COM1_PORT, "KDBG: OFF");
        }

        const char *pithz_arg = strstr(cmdline, "--pithz=");
        if (pithz_arg) {
            pithz_arg += 8; 
            pit_hz = (uint32_t)atoi(pithz_arg);
            if (pit_hz == 0) pit_hz = 100; // safety fallback if parse fails
        }

        if (cmdline_has_token(cmdline, "--noapic")) {
            apic_set_disabled(1);
        }

        kernel_debug_set_panicserial(cmdline_has_token(cmdline, "--panicserial"));
        if (kernel_debug_panicserial_enabled()) {
            COM_LOG_INFO(COM1_PORT, "Panic screen will start in COM1 viewer mode.");
        }

    } else {
        com_write_string(COM1_PORT, "<none>");
        kernel_debug_set_level(KDBG_OFF);
        kernel_debug_set_panicserial(0);
    }

    com_write_string(COM1_PORT, "\n");

    g_kernel_mb2_ptr = mb2_ptr;
    // this is the most crucial line of code in this entire piece of shit file.
    mdinit_run(mb2_ptr);

    /* Release the splash screen lock so userland output reaches the framebuffer. */
    bootscreen_overlay_set_enabled(0);
    VGA_Clear();

    /* Bring up the kernel TTY layer (VT1..VT4, ptys) before PID 1 exists. */
    tty_init(); // this should be in mdinit but ok.

    // Create init process
    com_write_string(COM1_PORT, "[KERNEL] Creating init process (AutoMan)...\n");
    process_t *initp = create_init_process("/ModuOS/System64/automan.sqr");
    if (initp == NULL) {
        panic("FAILED TO CREATE INIT PROCESS",
              "The Initial process (automan) could not be started.\n",
              "", "INIT", "PROC_START_FAIL", 6);
    } else if (initp->pid != 1) {
        panic("INIT PROCESS NOT PID1",
              "The Initial process (automan) was not assigned PID1\n",
              "", "INIT", "PID_ASSIGN_FAIL", 6);
    }

    /* Threads that modules asked for while loading. After init, so that AutoMan keeps PID 1. */
    kthread_start_pending();

    /* Enable interrupts and enter the idle loop. */
    com_write_string(COM1_PORT, "[KERNEL] Entering idle loop...\n");
    __asm__ volatile("sti");
    for (;;) {
        schedule();
        __asm__ volatile("hlt");
    }
}
