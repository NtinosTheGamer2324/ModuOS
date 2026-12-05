// fault.c - CPU Exception Handlers
#include "moduos/kernel/interrupts/fault.h"
#include "moduos/kernel/interrupts/idt.h"
#include "moduos/drivers/graphics/VGA.h"
#include "moduos/kernel/COM/com.h"
// #include "moduos/kernel/process/process.h"  /* process_exit, schedule */  // OLD
#include "moduos/kernel/process/process.h"
#include "moduos/kernel/process/signals.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/macros.h"
#include "moduos/kernel/panic.h"
#include "moduos/kernel/memory/phys.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/percpu.h"
#include "moduos/arch/AMD64/cpu.h"

// Debug: last syscall info (from syscall.c)
extern volatile uint64_t g_last_syscall_num;
extern volatile uint64_t g_last_syscall_args[6];

// Assembly stubs (defined in fault.asm)
extern void fault_stub_0(void);
extern void fault_stub_1(void);
extern void fault_stub_2(void);
extern void fault_stub_3(void);
extern void fault_stub_4(void);
extern void fault_stub_5(void);
extern void fault_stub_6(void);
extern void fault_stub_7(void);
extern void fault_stub_8(void);
extern void fault_stub_10(void);
extern void fault_stub_11(void);
extern void fault_stub_12(void);
extern void fault_stub_13(void);
extern void fault_stub_14(void);
extern void fault_stub_16(void);
extern void fault_stub_17(void);
extern void fault_stub_18(void);
extern void fault_stub_19(void);

static void format_hex64(uint64_t value, char* buffer);

static void fault_terminate_user(interrupt_frame_t *frame, int signal_number) {
    if (!frame || (frame->cs & 3) != 3) return;
    process_t *p = process_get_current();
    if (p) {
        com_write_string(COM1_PORT, "[FAULT] Unhandled user exception in PID ");
        char buf[12];
        itoa((int)p->pid, buf, 10);
        com_write_string(COM1_PORT, buf);
        com_write_string(COM1_PORT, "\n");
    }
    process_exit(128 + signal_number);
    for (;;) __asm__ volatile("hlt");
}

// Store last user-mode page fault details for debugging (COM1 only)
typedef struct {
    int valid;
    uint32_t pid;
    char pname[PROCESS_NAME_MAX];
    uint64_t cr2;
    uint64_t rip;
    uint64_t rsp;
    uint64_t rflags;
    uint64_t cs;
    uint64_t err;
} last_user_pf_t;

static volatile last_user_pf_t g_last_user_pf;

static void record_user_pf(uint64_t cr2, uint64_t err, interrupt_frame_t *frame, uint64_t rsp_now) {
    process_t *p = process_get_current();
    g_last_user_pf.valid = 1;
    g_last_user_pf.pid = p ? p->pid : 0;
    for (int i = 0; i < PROCESS_NAME_MAX; i++) {
        g_last_user_pf.pname[i] = p ? p->name[i] : 0;
        if (!p || p->name[i] == 0) break;
    }
    g_last_user_pf.cr2 = cr2;
    g_last_user_pf.rip = frame ? frame->rip : 0;
    g_last_user_pf.rsp = rsp_now;
    g_last_user_pf.rflags = frame ? frame->rflags : 0;
    g_last_user_pf.cs = frame ? frame->cs : 0;
    g_last_user_pf.err = err;
}

void fault_print_last_user_pf(void) {
    if (!g_last_user_pf.valid) {
        com_write_string(COM1_PORT, "[LASTFAULT] none\n");
        return;
    }

    char h[32];
    com_write_string(COM1_PORT, "[LASTFAULT] pid=");
    char b[16]; itoa((int)g_last_user_pf.pid, b, 10); com_write_string(COM1_PORT, b);
    com_write_string(COM1_PORT, " name=");
    com_write_string(COM1_PORT, (const char *)g_last_user_pf.pname);

    com_write_string(COM1_PORT, " cr2="); format_hex64(g_last_user_pf.cr2, h); com_write_string(COM1_PORT, h);
    com_write_string(COM1_PORT, " rip="); format_hex64(g_last_user_pf.rip, h); com_write_string(COM1_PORT, h);
    com_write_string(COM1_PORT, " rsp="); format_hex64(g_last_user_pf.rsp, h); com_write_string(COM1_PORT, h);
    com_write_string(COM1_PORT, " err="); format_hex64(g_last_user_pf.err, h); com_write_string(COM1_PORT, h);
    com_write_string(COM1_PORT, " cs="); format_hex64(g_last_user_pf.cs, h); com_write_string(COM1_PORT, h);
    com_write_string(COM1_PORT, " rflags="); format_hex64(g_last_user_pf.rflags, h); com_write_string(COM1_PORT, h);
    com_write_string(COM1_PORT, "\n");
}

// Helper: Format hex value to string
static void format_hex64(uint64_t value, char* buffer) {
    const char hex[] = "0123456789ABCDEF";
    buffer[0] = '0';
    buffer[1] = 'x';
    for (int i = 0; i < 16; i++) {
        buffer[2 + i] = hex[(value >> ((15 - i) * 4)) & 0xF];
    }
    buffer[18] = '\0';
}

static void fault_append_text(char *buffer, size_t capacity, size_t *position,
                              const char *text) {
    while (*text && *position + 1 < capacity) {
        buffer[(*position)++] = *text++;
    }
    buffer[*position] = '\0';
}

static void fault_append_hex(char *buffer, size_t capacity, size_t *position,
                             uint64_t value) {
    char value_text[19];
    format_hex64(value, value_text);
    fault_append_text(buffer, capacity, position, value_text);
}

static void fault_append_byte(char *buffer, size_t capacity, size_t *position,
                              uint8_t value) {
    const char hex[] = "0123456789ABCDEF";
    char value_text[3] = {
        hex[(value >> 4) & 0x0F],
        hex[value & 0x0F],
        '\0'
    };
    fault_append_text(buffer, capacity, position, value_text);
}

static void fault_append_u32(char *buffer, size_t capacity, size_t *position,
                             uint32_t value) {
    char digits[11];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (value % 10));
        value /= 10;
    } while (value && count < sizeof(digits));
    while (count && *position + 1 < capacity) {
        buffer[(*position)++] = digits[--count];
    }
    buffer[*position] = '\0';
}

// Helper: Log to COM port
static void log_fault(const char *name, interrupt_frame_t *frame) {
    com_write_string(COM1_PORT, "\n[FAULT] ");
    com_write_string(COM1_PORT, name);
    com_write_string(COM1_PORT, "\n");

    /* Dump raw qwords at the provided frame pointer to avoid struct/layout mismatches. */
    const uint64_t *q = (const uint64_t*)frame;
    char h0[19], h1[19], h2[19], h3[19], h4[19];
    format_hex64(q[0], h0);
    format_hex64(q[1], h1);
    format_hex64(q[2], h2);
    format_hex64(q[3], h3);
    format_hex64(q[4], h4);
    com_write_string(COM1_PORT, "[FAULT] raw[0]="); com_write_string(COM1_PORT, h0);
    com_write_string(COM1_PORT, " raw[1]="); com_write_string(COM1_PORT, h1);
    com_write_string(COM1_PORT, " raw[2]="); com_write_string(COM1_PORT, h2);
    com_write_string(COM1_PORT, "\n");
    com_write_string(COM1_PORT, "[FAULT] raw[3]="); com_write_string(COM1_PORT, h3);
    com_write_string(COM1_PORT, " raw[4]="); com_write_string(COM1_PORT, h4);
    com_write_string(COM1_PORT, "\n");

    com_write_string(COM1_PORT, "[FAULT] RIP: 0x");
    for (int i = 15; i >= 0; i--) {
        uint8_t nibble = (frame->rip >> (i * 4)) & 0xF;
        char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
        com_write_byte(COM1_PORT, hex);
    }
    com_write_string(COM1_PORT, "\n");
}

// Helper: Build register info string
static void build_register_info(interrupt_frame_t *frame, char *buffer, int max_len) {
    char rip_str[19], cs_str[19], rflags_str[19];
    format_hex64(frame->rip, rip_str);
    format_hex64(frame->cs, cs_str);
    format_hex64(frame->rflags, rflags_str);
    
    int pos = 0;
    const char *labels[] = {
        "\nRegister State:\n",
        "  RIP:    ", rip_str, "\n",
        "  CS:     ", cs_str, "\n",
        "  RFLAGS: ", rflags_str, NULL
    };
    
    for (int i = 0; labels[i] != NULL && pos < max_len - 1; i++) {
        const char *str = labels[i];
        while (*str && pos < max_len - 1) {
            buffer[pos++] = *str++;
        }
    }
    buffer[pos] = '\0';
}

// Helper: Trigger panic with fault info
static void fault_panic(const char *title, const char *description, interrupt_frame_t *frame, const char *error_code) {
    log_fault(title, frame);
    
    // Build full message with description + register info
    char message[512];
    int pos = 0;
    
    // Add description
    while (*description && pos < 300) {
        message[pos++] = *description++;
    }
    
    // Add register info
    char reg_info[256];
    build_register_info(frame, reg_info, sizeof(reg_info));
    const char *reg_ptr = reg_info;
    while (*reg_ptr && pos < 510) {
        message[pos++] = *reg_ptr++;
    }
    message[pos] = '\0';
    
    // Build tips with process info if available
    char tips[256];
    process_t *proc = process_get_current();
    if (proc) {
        int tip_pos = 0;
        const char *proc_label = "Faulting Process: ";
        while (*proc_label && tip_pos < 100) {
            tips[tip_pos++] = *proc_label++;
        }
        for (int i = 0; proc->name[i] && tip_pos < 200; i++) {
            tips[tip_pos++] = proc->name[i];
        }
        const char *pid_label = " (PID: ";
        while (*pid_label && tip_pos < 220) {
            tips[tip_pos++] = *pid_label++;
        }
        // Simple PID to string conversion
        char pid_str[16];
        int pid_len = 0;
        int pid = proc->pid;
        do {
            pid_str[pid_len++] = '0' + (pid % 10);
            pid /= 10;
        } while (pid > 0 && pid_len < 15);
        for (int i = pid_len - 1; i >= 0; i--) {
            tips[tip_pos++] = pid_str[i];
        }
        tips[tip_pos++] = ')';
        tips[tip_pos] = '\0';
    } else {
        tips[0] = '\0';  // No process info available
    }
    
    // Call your panic system
    panic(title, message, tips[0] ? tips : NULL, "CPU", error_code, 6);
}

// Initialize fault handlers
void fault_init(void) {
    COM_LOG_INFO(COM1_PORT, "Initializing CPU exception handlers");
    
    // Register all fault handlers (interrupt gates, ring 0)
    idt_set_entry(0, fault_stub_0, 0x8E);
    idt_set_entry(1, fault_stub_1, 0x8E);
    idt_set_entry(2, fault_stub_2, 0x8E);
    idt_set_entry(3, fault_stub_3, 0x8E);
    idt_set_entry(4, fault_stub_4, 0x8E);
    idt_set_entry(5, fault_stub_5, 0x8E);
    idt_set_entry(6, fault_stub_6, 0x8E);
    idt_set_entry(7, fault_stub_7, 0x8E);
    idt_set_entry(8, fault_stub_8, 0x8E);
    idt_set_ist(8, 1);   /* #DF runs on its own stack (TSS IST1) */
    idt_set_entry(10, fault_stub_10, 0x8E);
    idt_set_entry(11, fault_stub_11, 0x8E);
    idt_set_entry(12, fault_stub_12, 0x8E);
    idt_set_entry(13, fault_stub_13, 0x8E);
    idt_set_entry(14, fault_stub_14, 0x8E);
    idt_set_entry(16, fault_stub_16, 0x8E);
    idt_set_entry(17, fault_stub_17, 0x8E);
    idt_set_entry(18, fault_stub_18, 0x8E);
    idt_set_entry(19, fault_stub_19, 0x8E);
    
    COM_LOG_OK(COM1_PORT, "CPU exception handlers initialized");
}

// === EXCEPTION HANDLERS ===

void fault_handler_divide_error(interrupt_frame_t *frame) {
    /* If CPL=3, kill user process instead of panicking kernel. */
    if ((frame->cs & 3) == 3) {
        process_t *p = process_get_current();
        if (p) {
            com_write_string(COM1_PORT, "[FAULT] User-mode #DE (divide by zero) in PID ");
            char buf[12];
            itoa((int)p->pid, buf, 10);
            com_write_string(COM1_PORT, buf);
            com_write_string(COM1_PORT, " (killing process)\n");
            process_exit(128 + 8);
        }
        process_exit(128 + 8);
        for (;;) { __asm__ volatile("hlt"); }
    }
    fault_panic("Divide by Zero Exception", 
                "Attempted division by zero operation.", 
                frame, "DIV_BY_ZERO");
}

void fault_handler_debug(interrupt_frame_t *frame) {
    COM_LOG_INFO(COM1_PORT, "Debug exception (ignored)");
}

void fault_handler_nmi(interrupt_frame_t *frame) {
    fault_panic("Non-Maskable Interrupt", 
                "Hardware NMI occurred - possible hardware failure.", 
                frame, "NMI");
}

void fault_handler_breakpoint(interrupt_frame_t *frame) {
    COM_LOG_INFO(COM1_PORT, "Breakpoint hit");
    VGA_Write("\\cy[DEBUG] Breakpoint at 0x");
    for (int i = 15; i >= 0; i--) {
        uint8_t nibble = (frame->rip >> (i * 4)) & 0xF;
        char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
        VGA_WriteChar(hex);
    }
    VGA_Write("\\rr\n");
}

void fault_handler_overflow(interrupt_frame_t *frame) {
    /* If CPL=3, kill user process instead of panicking kernel. */
    if ((frame->cs & 3) == 3) {
        process_t *p = process_get_current();
        if (p) {
            com_write_string(COM1_PORT, "[FAULT] User-mode #OF (overflow) in PID ");
            char buf[12];
            itoa((int)p->pid, buf, 10);
            com_write_string(COM1_PORT, buf);
            com_write_string(COM1_PORT, " (killing process)\n");
            process_exit(128 + 4);
        }
        process_exit(128 + 4);
        for (;;) { __asm__ volatile("hlt"); }
    }
    fault_panic("Overflow Exception", 
                "INTO instruction detected overflow condition.", 
                frame, "OVERFLOW");
}

void fault_handler_bound_range(interrupt_frame_t *frame) {
    /* If CPL=3, kill user process instead of panicking kernel. */
    if ((frame->cs & 3) == 3) {
        process_t *p = process_get_current();
        if (p) {
            com_write_string(COM1_PORT, "[FAULT] User-mode #BR (bound range) in PID ");
            char buf[12];
            itoa((int)p->pid, buf, 10);
            com_write_string(COM1_PORT, buf);
            com_write_string(COM1_PORT, " (killing process)\n");
            process_exit(128 + 5);
        }
        process_exit(128 + 5);
        for (;;) { __asm__ volatile("hlt"); }
    }
    fault_panic("BOUND Range Exceeded", 
                "Array index out of bounds (BOUND instruction).", 
                frame, "BOUND_RANGE");
}

/* Dump instruction bytes at RIP to COM1 (best-effort).
 * NOTE: This does not handle the case where RIP itself is unmapped; in that case
 * you may get a page fault while handling #UD.
 */
static void fault_dump_rip_bytes(uint64_t rip) {
    com_write_string(COM1_PORT, "[FAULT] RIP bytes: ");
    const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)rip;
    for (int i = 0; i < 16; i++) {
        uint8_t b = p[i];
        uint8_t hi = (b >> 4) & 0xF;
        uint8_t lo = b & 0xF;
        char h = (hi < 10) ? ('0' + hi) : ('a' + (hi - 10));
        char l = (lo < 10) ? ('0' + lo) : ('a' + (lo - 10));
        com_write_byte(COM1_PORT, h);
        com_write_byte(COM1_PORT, l);
        com_write_byte(COM1_PORT, ' ');
    }
    com_write_string(COM1_PORT, "\n");
}

void fault_handler_invalid_opcode(interrupt_frame_t *frame) {
    /* If CPL=3, treat as user process crash and terminate instead of panicking kernel. */
    if ((frame->cs & 3) == 3) {
        process_t *p = process_get_current();
        if (p) {
            com_write_string(COM1_PORT, "[FAULT] User-mode #UD in PID ");
            char buf[12];
            itoa((int)p->pid, buf, 10);
            com_write_string(COM1_PORT, buf);
            com_write_string(COM1_PORT, " (killing process)\n");
            process_exit(128 + 6);
        }
        process_exit(128 + 6);
        for (;;) { __asm__ volatile("hlt"); }
    }

    fault_dump_rip_bytes(frame->rip);
    fault_panic("Invalid Opcode", 
                "CPU encountered an invalid or unsupported instruction.", 
                frame, "INVALID_OPCODE");
}

void fault_handler_device_not_available(interrupt_frame_t *frame) {
    (void)frame;
    /* Lazy FPU switching: this exception (#NM) is expected when CR0.TS=1.
     * Enable FPU for this process and restore its state.
     */
    fpu_lazy_handle_nm();
}

void fault_handler_double_fault(uint64_t error_code, interrupt_frame_t *frame) {
    /* Debug-safe double fault handler: do not call VGA/panic UI (can triple-fault).
     * Just log minimal info to COM1 and halt.
     */
    log_fault("DOUBLE FAULT", frame);
    com_write_string(COM1_PORT, "[FAULT] Double fault error_code=0x");
    for (int i = 15; i >= 0; i--) {
        uint8_t nibble = (error_code >> (i * 4)) & 0xF;
        char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
        com_write_byte(COM1_PORT, hex);
    }
    com_write_string(COM1_PORT, "\n");
    for (;;) { __asm__ volatile("cli; hlt"); }
}

void fault_handler_invalid_tss(uint64_t error_code, interrupt_frame_t *frame) {
    fault_terminate_user(frame, SIGFAULT_GENERAL);
    fault_panic("Invalid TSS", 
                "Task State Segment reference is invalid.", 
                frame, "INVALID_TSS");
}

void fault_handler_segment_not_present(uint64_t error_code, interrupt_frame_t *frame) {
    fault_terminate_user(frame, SIGFAULT_SEG_NOT_PRESENT);
    char message[256];
    char selector[19];
    format_hex64(error_code & 0xFFFF, selector);
    
    int pos = 0;
    const char *msg = "Referenced segment is not present in memory.\nSegment Selector: ";
    while (*msg && pos < 200) {
        message[pos++] = *msg++;
    }
    for (int i = 0; selector[i] && pos < 250; i++) {
        message[pos++] = selector[i];
    }
    message[pos] = '\0';
    
    fault_panic("Segment Not Present", message, frame, "SEG_NOT_PRESENT");
}

void fault_handler_stack_fault(uint64_t error_code, interrupt_frame_t *frame) {
    fault_terminate_user(frame, SIGFAULT_STACK_SEGMENT);
    fault_panic("Stack Segment Fault", 
                "Stack segment limit exceeded or stack segment not present.", 
                frame, "STACK_FAULT");
}

void fault_handler_general_protection(uint64_t error_code, interrupt_frame_t *frame) {
    // Print error code explicitly first
    char hexbuf[19];
    com_write_string(COM1_PORT, "[GPF] error_code=0x");
    format_hex64(error_code, hexbuf);
    com_write_string(COM1_PORT, hexbuf);
    com_write_string(COM1_PORT, " frame->rip=0x");
    format_hex64(frame->rip, hexbuf);
    com_write_string(COM1_PORT, hexbuf);
    com_write_string(COM1_PORT, " frame->cs=0x");
    format_hex64(frame->cs, hexbuf);
    com_write_string(COM1_PORT, hexbuf);
    com_write_string(COM1_PORT, " frame->rflags=0x");
    format_hex64(frame->rflags, hexbuf);
    com_write_string(COM1_PORT, hexbuf);
    com_write_string(COM1_PORT, "\n");
    
    // Also dump the raw RSP so we can see where the CPU was
    uint64_t rsp_now;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp_now));
    com_write_string(COM1_PORT, "[GPF] handler_rsp=0x");
    format_hex64(rsp_now, hexbuf);
    com_write_string(COM1_PORT, hexbuf);
    com_write_string(COM1_PORT, "\n");
    
    /* If CPL=3, treat as user process crash and terminate instead of panicking kernel. */
    if ((frame->cs & 3) == 3) {
        process_t *p = process_get_current();
        if (p) {
            com_write_string(COM1_PORT, "[FAULT] User-mode #GP in PID ");
            char buf[12];
            itoa((int)p->pid, buf, 10);
            com_write_string(COM1_PORT, buf);
            com_write_string(COM1_PORT, " (killing process)\n");

            /* More diagnostics for ring3 debugging */
            char hexbuf[19];
            com_write_string(COM1_PORT, "[FAULT]  error_code=0x");
            format_hex64(error_code, hexbuf);
            com_write_string(COM1_PORT, hexbuf);
            com_write_string(COM1_PORT, "\n");

            com_write_string(COM1_PORT, "[FAULT]  RIP=0x");
            format_hex64(frame->rip, hexbuf);
            com_write_string(COM1_PORT, hexbuf);
            com_write_string(COM1_PORT, " CS=0x");
            format_hex64(frame->cs, hexbuf);
            com_write_string(COM1_PORT, hexbuf);
            com_write_string(COM1_PORT, " RFLAGS=0x");
            format_hex64(frame->rflags, hexbuf);
            com_write_string(COM1_PORT, hexbuf);
            com_write_string(COM1_PORT, "\n");

            process_exit(128 + 13);
        }
        process_exit(128 + 13);
        for (;;) { __asm__ volatile("hlt"); }
    }

    char message[512];
    // Debug: print last syscall info to COM1
    com_write_string(COM1_PORT, "[GPF] last_syscall=");
    char sbuf[32];
    itoa((int)g_last_syscall_num, sbuf, 10);
    com_write_string(COM1_PORT, sbuf);
    com_write_string(COM1_PORT, " args=");
    for (int ai = 0; ai < 5; ai++) {
        com_write_string(COM1_PORT, "0x");
        format_hex64((uint64_t)g_last_syscall_args[ai], sbuf);
        com_write_string(COM1_PORT, sbuf);
        if (ai != 4) com_write_string(COM1_PORT, " ");
    }
    com_write_string(COM1_PORT, "\n");
    int pos = 0;
    
    const char *base_msg = "Memory protection violation or privilege level error.";
    while (*base_msg && pos < 100) {
        message[pos++] = *base_msg++;
    }
    
    if (error_code != 0) {
        char selector[19];
        format_hex64(error_code & 0xFFFF, selector);
        
        const char *seg_msg = "\n\nSegment Selector: ";
        while (*seg_msg && pos < 200) {
            message[pos++] = *seg_msg++;
        }
        for (int i = 0; selector[i] && pos < 250; i++) {
            message[pos++] = selector[i];
        }
        
        if (error_code & 1) {
            const char *ext = "\nCaused by external event";
            while (*ext && pos < 300) {
                message[pos++] = *ext++;
            }
        }
        if (error_code & 2) {
            const char *idt = "\nIDT table reference";
            while (*idt && pos < 350) {
                message[pos++] = *idt++;
            }
        } else {
            const char *gdt = "\nGDT/LDT table reference";
            while (*gdt && pos < 350) {
                message[pos++] = *gdt++;
            }
        }
    }
    message[pos] = '\0';
    
    fault_panic("General Protection Fault", message, frame, "GPF");
}

void fault_handler_page_fault(uint64_t error_code, interrupt_frame_t *frame,
                              fault_user_iret_frame_t *user_frame,
                              fault_saved_regs_t *saved_regs) {
    /* Reentrancy guard: if we fault while handling a page fault, stop immediately.
     * For user-mode faults we can still recover by killing the process.
     */
    static volatile int in_pf = 0;
    if (in_pf) {
        uint64_t fa;
        __asm__ volatile("mov %%cr2, %0" : "=r"(fa));

        if ((frame->cs & 3) == 3) {
            process_t *p = process_get_current();
            if (p) {
                com_write_string(COM1_PORT, "\n[FAULT] Nested user #PF in PID ");
                char buf[12];
                itoa((int)p->pid, buf, 10);
                com_write_string(COM1_PORT, buf);

                com_write_string(COM1_PORT, " RIP=0x");
                for (int i = 15; i >= 0; i--) {
                    uint8_t nibble = (frame->rip >> (i * 4)) & 0xF;
                    char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
                    com_write_byte(COM1_PORT, hex);
                }

                com_write_string(COM1_PORT, " CR2=0x");
                for (int i = 15; i >= 0; i--) {
                    uint8_t nibble = (fa >> (i * 4)) & 0xF;
                    char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
                    com_write_byte(COM1_PORT, hex);
                }
                com_write_string(COM1_PORT, " (killing process)\n");
            }
            in_pf = 0;
            process_exit(128 + 11);
            for (;;) { __asm__ volatile("hlt"); }
        }

        com_write_string(COM1_PORT, "\n[FAULT] DOUBLE PAGE FAULT while handling page fault. CR2=0x");
        for (int i = 15; i >= 0; i--) {
            uint8_t nibble = (fa >> (i * 4)) & 0xF;
            char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
            com_write_byte(COM1_PORT, hex);
        }
        com_write_string(COM1_PORT, "\n");
        for (;;) { __asm__ volatile("cli; hlt"); }
    }
    in_pf = 1;

    // Get faulting address from CR2
    uint64_t faulting_address;
    __asm__ volatile("mov %%cr2, %0" : "=r"(faulting_address));

    /* Handle Copy-On-Write write faults for user processes.
     * Note: This handler runs in CPL0 even for user faults. We must keep it simple.
     */
    if ((frame->cs & 3) == 3) {
        if ((error_code & PF_PRESENT) && (error_code & PF_WRITE)) {
            uint64_t page = faulting_address & ~0xFFFULL;
            uint64_t pte = paging_get_pte(page);
            if ((pte & PFLAG_PRESENT) && (pte & PFLAG_USER) && (pte & PFLAG_COW) && !(pte & PFLAG_WRITABLE)) {
                uint64_t old_phys = pte & 0xFFFFFFFFFFFFF000ULL;
                uint64_t new_phys = phys_alloc_frame();
                if (new_phys) {
                    // Copy page contents using the paging scratch area.
                    uint64_t scratch = paging_get_scratch_base();
                    if (scratch) {
                        uint64_t scratch2 = scratch + 0x1000ULL;
                        if (paging_map_page(scratch, new_phys, PFLAG_PRESENT | PFLAG_WRITABLE) == 0 &&
                            paging_map_page(scratch2, old_phys, PFLAG_PRESENT | PFLAG_WRITABLE) == 0) {
                            memcpy((void*)(uintptr_t)scratch, (void*)(uintptr_t)scratch2, 4096);
                            paging_unmap_page(scratch2);
                            paging_unmap_page(scratch);

                            // Install new PTE: writable, user, present, clear COW.
                            uint64_t new_pte = (new_phys & 0xFFFFFFFFFFFFF000ULL) | (pte & 0xFFFULL);
                            new_pte |= PFLAG_WRITABLE;
                            new_pte &= ~PFLAG_COW;
                            paging_set_pte(page, new_pte);

                            phys_ref_dec(old_phys);
                            in_pf = 0;
                            return;
                        }
                        paging_unmap_page(scratch2);
                        paging_unmap_page(scratch);
                    }
                    phys_free_frame(new_phys);
                }
            }
        }

        // Not a COW fixable fault: continue to stack growth check below
    }

    /* Kernel heap demand paging (fault-handler-safe):
     * For non-present faults in the heap range, allocate a frame and install the missing PTE
     * WITHOUT calling paging_map_page() (which may allocate/zero page tables and fault again).
     */
    {
        const uint64_t KHEAP_START = 0xFFFF800000000000ULL;
        extern uint64_t kheap_max;

        uint64_t page_base = faulting_address & ~0xFFFULL;
        if (!(error_code & PF_PRESENT) && page_base >= KHEAP_START && page_base < kheap_max) {
            uint64_t pa = phys_alloc_frame();
            if (!pa) {
                com_write_string(COM1_PORT, "[PF] OOM: cannot demand-map heap page\n");
                goto after_heap_demand;
            }

            /* Zero the new physical page via kernel physmap. */
            void *kva = phys_to_virt_kernel(pa);
            if (!kva) { phys_free_frame(pa); goto after_heap_demand; }
            memset(kva, 0, 4096);

            /* Walk page tables via CR3, using kernel physmap for table pages. */
            uint64_t cr3;
            __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
            uint64_t pml4_phys = (cr3 & 0xFFFFFFFFFFFFF000ULL);
            uint64_t *pml4v = (uint64_t*)phys_to_virt_kernel(pml4_phys);
            if (!pml4v) { phys_free_frame(pa); goto after_heap_demand; }

            unsigned i4 = (page_base >> 39) & 0x1FF;
            unsigned i3 = (page_base >> 30) & 0x1FF;
            unsigned i2 = (page_base >> 21) & 0x1FF;
            unsigned i1 = (page_base >> 12) & 0x1FF;

            uint64_t e4 = pml4v[i4];
            if (!(e4 & 1ULL)) { phys_free_frame(pa); goto after_heap_demand; }
            uint64_t *pdpt = (uint64_t*)phys_to_virt_kernel(e4 & 0xFFFFFFFFFFFFF000ULL);
            if (!pdpt) { phys_free_frame(pa); goto after_heap_demand; }

            uint64_t e3 = pdpt[i3];
            if (!(e3 & 1ULL) || (e3 & (1ULL<<7))) { phys_free_frame(pa); goto after_heap_demand; }
            uint64_t *pd = (uint64_t*)phys_to_virt_kernel(e3 & 0xFFFFFFFFFFFFF000ULL);
            if (!pd) { phys_free_frame(pa); goto after_heap_demand; }

            uint64_t e2 = pd[i2];
            if (!(e2 & 1ULL) || (e2 & (1ULL<<7))) { phys_free_frame(pa); goto after_heap_demand; }
            uint64_t *pt = (uint64_t*)phys_to_virt_kernel(e2 & 0xFFFFFFFFFFFFF000ULL);
            if (!pt) { phys_free_frame(pa); goto after_heap_demand; }

            /* Install missing PTE */
            pt[i1] = (pa & 0xFFFFFFFFFFFFF000ULL) | PFLAG_PRESENT | PFLAG_WRITABLE;
            __asm__ volatile("invlpg (%0)" :: "r"(page_base) : "memory");

            /* Success: resume execution (no extra logging here; logging during fault handling
             * can itself cascade into further faults on some setups).
             */
            in_pf = 0;
            return;
        }
    }
after_heap_demand: ;

    /* Stack growth: allow user stack to grow on demand, even from CPL0 (e.g., during exec argv copy).
     * Torvalds-style heuristic: fault addr is in user range, within stack window, and close to user RSP.
     */
    {
        process_t *p = process_get_current();
        if (p && p->is_user) {
            const uint64_t addr = faulting_address;
            const uint64_t user_hi = 0x0000800000000000ULL;
            if (addr < user_hi && p->user_stack_top && p->user_stack_low && p->user_stack_limit) {
                uint64_t page = addr & ~0xFFFULL;
                
                char h[32];
                com_write_string(COM1_PORT, "[STACK_CHK] PID=");
                char buf[12];
                itoa((int)p->pid, buf, 10);
                com_write_string(COM1_PORT, buf);
                com_write_string(COM1_PORT, " fault_addr=");
                format_hex64(addr, h);
                com_write_string(COM1_PORT, h);
                com_write_string(COM1_PORT, " page=");
                format_hex64(page, h);
                com_write_string(COM1_PORT, h);
                com_write_string(COM1_PORT, " low=");
                format_hex64(p->user_stack_low, h);
                com_write_string(COM1_PORT, h);
                com_write_string(COM1_PORT, " limit=");
                format_hex64(p->user_stack_limit, h);
                com_write_string(COM1_PORT, h);
                com_write_string(COM1_PORT, " top=");
                format_hex64(p->user_stack_top, h);
                com_write_string(COM1_PORT, h);
                com_write_string(COM1_PORT, "\n");

                /* Simplified stack growth: just check if the fault is within the valid
                 * stack region (between user_stack_limit and user_stack_low).
                 * We don't check proximity to RSP because user_rsp is not reliably
                 * updated during syscalls (it requires parsing the interrupt frame). */
                if (page < p->user_stack_low && page >= p->user_stack_limit) {
                    com_write_string(COM1_PORT, "[STACK_GROW] Attempting to grow stack\n");
                    if (page < p->user_stack_top) {
                        uint64_t pa = phys_alloc_frame();
                        if (pa) {
                            int rc = paging_map_page(page, pa, PFLAG_PRESENT | PFLAG_WRITABLE | PFLAG_USER);
                            com_printf(COM1_PORT, "[STACK_GROW] PID=%u page=0x%016llx pa=0x%016llx rc=%d\n",
                                       p->pid, page, pa, rc);
                            if (rc == 0) {
                                p->user_stack_low = page;
                                /* paging_map_page() already invalidated this VA via invlpg */
                                in_pf = 0;
                                return;
                            }
                            phys_free_frame(pa);
                        } else {
                            com_printf(COM1_PORT, "[STACK_GROW] PID=%u page=0x%016llx alloc failed\n",
                                       p->pid, page);
                        }
                    }
                }

                /* If it's a user-range fault and not handled as stack growth, kill the process. */
                if (addr >= p->user_stack_limit && addr < user_hi) {
                    if (fault_try_deliver_user_signal(14, error_code,
                                                      user_frame, saved_regs)) {
                        in_pf = 0;
                        return;
                    }
                    com_write_string(COM1_PORT, "\n[FAULT] User-range #PF not stack-growth; killing PID ");
                    char buf[12]; itoa((int)p->pid, buf, 10); com_write_string(COM1_PORT, buf);
                    com_write_string(COM1_PORT, "\n");
                    in_pf = 0;
                    process_exit(128 + 11);
                    for (;;) { __asm__ volatile("hlt"); }
                }
            }
        }
    }

    /* Minimal early print of CR2 + RIP before doing any heavier formatting. */
    uint64_t rsp_now;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp_now));

    /* Record for later retrieval */
    if ((frame->cs & 3) == 3) {
        record_user_pf(faulting_address, error_code, frame, rsp_now);
    }

    com_write_string(COM1_PORT, "\n[FAULT] ===== PAGE FAULT =====\n");
    {
        cpu_local_t *lc = cpu_local_get();
        process_t *dp = process_get_current();
        com_printf(COM1_PORT, "[FAULT] cpu=%u cs=0x%x pid=%u\n",
                   lc ? (unsigned)lc->cpu_num : 0xFFFFu,
                   (unsigned)frame->cs, dp ? (unsigned)dp->pid : 0u);
    }
    com_write_string(COM1_PORT, "[FAULT] Faulting address (CR2): 0x");
    char fault_h[32];
    format_hex64(faulting_address, fault_h);
    com_write_string(COM1_PORT, fault_h);
    com_write_string(COM1_PORT, "\n[FAULT] Faulting RIP: 0x");
    format_hex64(frame->rip, fault_h);
    com_write_string(COM1_PORT, fault_h);
    com_write_string(COM1_PORT, "\n[FAULT] Error code: 0x");
    format_hex64(error_code, fault_h);
    com_write_string(COM1_PORT, fault_h);
    com_write_string(COM1_PORT, "\n[FAULT] CR2=0x");
    // Debug: print last syscall info to COM1 (kernel PF diagnostics)
    com_write_string(COM1_PORT, "[PF] last_syscall=");
    char sbuf[32];
    itoa((int)g_last_syscall_num, sbuf, 10);
    com_write_string(COM1_PORT, sbuf);
    com_write_string(COM1_PORT, " args=");
    for (int ai = 0; ai < 5; ai++) {
        com_write_string(COM1_PORT, "0x");
        format_hex64((uint64_t)g_last_syscall_args[ai], sbuf);
        com_write_string(COM1_PORT, sbuf);
        if (ai != 4) com_write_string(COM1_PORT, " ");
    }
    com_write_string(COM1_PORT, "\n");
    for (int i = 15; i >= 0; i--) {
        uint8_t nibble = (faulting_address >> (i * 4)) & 0xF;
        char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
        com_write_byte(COM1_PORT, hex);
    }
    com_write_string(COM1_PORT, " RIP=0x");
    for (int i = 15; i >= 0; i--) {
        uint8_t nibble = (frame->rip >> (i * 4)) & 0xF;
        char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
        com_write_byte(COM1_PORT, hex);
    }
    com_write_string(COM1_PORT, " RSP=0x");
   for (int i = 15; i >= 0; i--) {
       uint8_t nibble = (rsp_now >> (i * 4)) & 0xF;
       char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
       com_write_byte(COM1_PORT, hex);
   }
   com_write_string(COM1_PORT, "\n");

   uint64_t cr3_value;
   uint64_t pt_entries[4] = {0, 0, 0, 0};
   uint8_t pt_levels = 0;
   unsigned pt_indices[4] = {
       (unsigned)((faulting_address >> 39) & 0x1FF),
       (unsigned)((faulting_address >> 30) & 0x1FF),
       (unsigned)((faulting_address >> 21) & 0x1FF),
       (unsigned)((faulting_address >> 12) & 0x1FF)
   };

   /* Retain the walk so the same mapping diagnosis appears on the panic screen. */
   {
       __asm__ volatile("mov %%cr3, %0" : "=r"(cr3_value));
       uint64_t pml4_phys = cr3_value & 0xFFFFFFFFFFFFF000ULL;
       uint64_t *pml4v = (uint64_t*)phys_to_virt_kernel(pml4_phys);

       uint64_t e4 = pml4v ? pml4v[pt_indices[0]] : 0;
       if (pml4v) { pt_entries[0] = e4; pt_levels = 1; }
       com_printf(COM1_PORT, "[FAULT] PTW i4=%u e4=0x%08x%08x\n", pt_indices[0],
                  (uint32_t)(e4 >> 32), (uint32_t)(e4 & 0xFFFFFFFFu));
       if (e4 & 1ULL) {
           uint64_t *pdpt = (uint64_t*)phys_to_virt_kernel(e4 & 0xFFFFFFFFFFFFF000ULL);
           if (!pdpt) goto after_ptw;
           uint64_t e3 = pdpt[pt_indices[1]];
           pt_entries[1] = e3; pt_levels = 2;
           com_printf(COM1_PORT, "[FAULT] PTW i3=%u e3=0x%08x%08x\n", pt_indices[1],
                      (uint32_t)(e3 >> 32), (uint32_t)(e3 & 0xFFFFFFFFu));
           if ((e3 & 1ULL) && !(e3 & (1ULL<<7))) {
               uint64_t *pd = (uint64_t*)phys_to_virt_kernel(e3 & 0xFFFFFFFFFFFFF000ULL);
               if (!pd) goto after_ptw;
               uint64_t e2 = pd[pt_indices[2]];
               pt_entries[2] = e2; pt_levels = 3;
               com_printf(COM1_PORT, "[FAULT] PTW i2=%u e2=0x%08x%08x\n", pt_indices[2],
                          (uint32_t)(e2 >> 32), (uint32_t)(e2 & 0xFFFFFFFFu));
               if ((e2 & 1ULL) && !(e2 & (1ULL<<7))) {
                   uint64_t *pt = (uint64_t*)phys_to_virt_kernel(e2 & 0xFFFFFFFFFFFFF000ULL);
                   if (!pt) goto after_ptw;
                   uint64_t e1 = pt[pt_indices[3]];
                   pt_entries[3] = e1; pt_levels = 4;
                   com_printf(COM1_PORT, "[FAULT] PTW i1=%u e1=0x%08x%08x\n", pt_indices[3],
                              (uint32_t)(e1 >> 32), (uint32_t)(e1 & 0xFFFFFFFFu));
               }
           }
       }
   }
after_ptw:

    char message[1024] = {0};
    size_t pos = 0;
    process_t *fault_process = process_get_current();
    cpu_local_t *fault_cpu = cpu_local_get();
    uint64_t rip_entry = paging_get_pte(frame->rip);
    uint8_t rip_bytes[8];
    uint8_t rip_byte_count = 0;
    if (rip_entry & PFLAG_PRESENT) {
        uint64_t bytes_left = PAGE_SIZE - (frame->rip & (PAGE_SIZE - 1));
        rip_byte_count = (bytes_left < sizeof(rip_bytes)) ?
                         (uint8_t)bytes_left : (uint8_t)sizeof(rip_bytes);
        const volatile uint8_t *instruction =
            (const volatile uint8_t*)(uintptr_t)frame->rip;
        for (uint8_t i = 0; i < rip_byte_count; i++) {
            rip_bytes[i] = instruction[i];
        }
    }
    uint64_t fault_rsp = rsp_now;
    if (saved_regs) {
        if (frame->cs & 3) {
            fault_rsp = ((fault_user_iret_frame_t*)frame)->rsp;
        } else {
            fault_rsp = (uint64_t)(uintptr_t)saved_regs +
                        sizeof(*saved_regs) + 32;
        }
    }

    fault_append_text(message, sizeof(message), &pos, "CR2: ");
    fault_append_hex(message, sizeof(message), &pos, faulting_address);
    fault_append_text(message, sizeof(message), &pos, "  RIP: ");
    fault_append_hex(message, sizeof(message), &pos, frame->rip);
    fault_append_text(message, sizeof(message), &pos, "\nFault RSP: ");
    fault_append_hex(message, sizeof(message), &pos, fault_rsp);
    fault_append_text(message, sizeof(message), &pos, "  RFLAGS: ");
    fault_append_hex(message, sizeof(message), &pos, frame->rflags);
    fault_append_text(message, sizeof(message), &pos, "\nCS: ");
    fault_append_hex(message, sizeof(message), &pos, frame->cs);
    fault_append_text(message, sizeof(message), &pos, "  CPU: ");
    fault_append_u32(message, sizeof(message), &pos,
                     fault_cpu ? (uint32_t)fault_cpu->cpu_num : UINT32_MAX);
    fault_append_text(message, sizeof(message), &pos, "  PID: ");
    fault_append_u32(message, sizeof(message), &pos,
                     fault_process ? fault_process->pid : 0);
    fault_append_text(message, sizeof(message), &pos, "\nERR: ");
    fault_append_hex(message, sizeof(message), &pos, error_code);
    fault_append_text(message, sizeof(message), &pos, " [");
    fault_append_text(message, sizeof(message), &pos,
                      (error_code & PF_PRESENT) ? "protection" : "not-present");
    fault_append_text(message, sizeof(message), &pos,
                      (error_code & PF_WRITE) ? ",write" : ",read");
    fault_append_text(message, sizeof(message), &pos,
                      (error_code & PF_USER) ? ",user" : ",kernel");
    if (error_code & PF_RESERVED)
        fault_append_text(message, sizeof(message), &pos, ",reserved-bit");
    if (error_code & PF_INSTRUCTION)
        fault_append_text(message, sizeof(message), &pos, ",instruction-fetch");
    if (error_code & (1ULL << 5))
        fault_append_text(message, sizeof(message), &pos, ",protection-key");
    if (error_code & (1ULL << 6))
        fault_append_text(message, sizeof(message), &pos, ",shadow-stack");
    if (error_code & (1ULL << 15))
        fault_append_text(message, sizeof(message), &pos, ",sgx");
    fault_append_text(message, sizeof(message), &pos, "]\nCR3: ");
    fault_append_hex(message, sizeof(message), &pos, cr3_value);
    fault_append_text(message, sizeof(message), &pos, "  PT indices: ");
    for (int i = 0; i < 4; i++) {
        fault_append_u32(message, sizeof(message), &pos, pt_indices[i]);
        fault_append_text(message, sizeof(message), &pos, i == 3 ? "\n" : "/");
    }
    fault_append_text(message, sizeof(message), &pos, "PML4E: ");
    fault_append_hex(message, sizeof(message), &pos, pt_entries[0]);
    fault_append_text(message, sizeof(message), &pos, "  PDPTE: ");
    fault_append_hex(message, sizeof(message), &pos, pt_entries[1]);
    fault_append_text(message, sizeof(message), &pos, "\nPDE:   ");
    fault_append_hex(message, sizeof(message), &pos, pt_entries[2]);
    fault_append_text(message, sizeof(message), &pos, "  PTE:   ");
    fault_append_hex(message, sizeof(message), &pos, pt_entries[3]);
    fault_append_text(message, sizeof(message), &pos, "\nWalk reached level ");
    fault_append_u32(message, sizeof(message), &pos, pt_levels);
    fault_append_text(message, sizeof(message), &pos, "\nRIP map: ");
    fault_append_hex(message, sizeof(message), &pos, rip_entry);
    fault_append_text(message, sizeof(message), &pos, "  Code:");
    if (rip_byte_count == 0) {
        fault_append_text(message, sizeof(message), &pos, " unmapped");
    } else {
        for (uint8_t i = 0; i < rip_byte_count; i++) {
            fault_append_text(message, sizeof(message), &pos, " ");
            fault_append_byte(message, sizeof(message), &pos, rip_bytes[i]);
        }
    }

    if (saved_regs) {
        fault_append_text(message, sizeof(message), &pos, "\nRAX: ");
        fault_append_hex(message, sizeof(message), &pos, saved_regs->rax);
        fault_append_text(message, sizeof(message), &pos, "  RBX: ");
        fault_append_hex(message, sizeof(message), &pos, saved_regs->rbx);
        fault_append_text(message, sizeof(message), &pos, "\nRCX: ");
        fault_append_hex(message, sizeof(message), &pos, saved_regs->rcx);
        fault_append_text(message, sizeof(message), &pos, "  RDX: ");
        fault_append_hex(message, sizeof(message), &pos, saved_regs->rdx);
        fault_append_text(message, sizeof(message), &pos, "\nRSI: ");
        fault_append_hex(message, sizeof(message), &pos, saved_regs->rsi);
        fault_append_text(message, sizeof(message), &pos, "  RDI: ");
        fault_append_hex(message, sizeof(message), &pos, saved_regs->rdi);
        fault_append_text(message, sizeof(message), &pos, "\nRBP: ");
        fault_append_hex(message, sizeof(message), &pos, saved_regs->rbp);
        fault_append_text(message, sizeof(message), &pos, "  R8:  ");
        fault_append_hex(message, sizeof(message), &pos, saved_regs->r8);
    }

    uint64_t frame_pointer = saved_regs ? saved_regs->rbp : 0;
    if (frame_pointer) {
        fault_append_text(message, sizeof(message), &pos, "\nStack return addresses:");
        for (uint32_t depth = 0; depth < 4; depth++) {
            if ((frame_pointer & 7) != 0 || frame_pointer < fault_rsp ||
                frame_pointer - fault_rsp > 0x10000ULL ||
                !(paging_get_pte(frame_pointer) & PFLAG_PRESENT) ||
                !(paging_get_pte(frame_pointer + sizeof(uint64_t)) & PFLAG_PRESENT)) {
                fault_append_text(message, sizeof(message), &pos, "\n<end>");
                break;
            }

            const volatile uint64_t *frame_words =
                (const volatile uint64_t*)(uintptr_t)frame_pointer;
            uint64_t previous_frame = frame_words[0];
            uint64_t return_address = frame_words[1];
            fault_append_text(message, sizeof(message), &pos, "\n#");
            fault_append_u32(message, sizeof(message), &pos, depth);
            fault_append_text(message, sizeof(message), &pos, " FP:");
            fault_append_hex(message, sizeof(message), &pos, frame_pointer);
            fault_append_text(message, sizeof(message), &pos, " RET:");
            fault_append_hex(message, sizeof(message), &pos, return_address);

            if (previous_frame <= frame_pointer) break;
            frame_pointer = previous_frame;
        }
    }
    
    com_write_string(COM1_PORT, "\n[FAULT] PAGE FAULT at 0x");
    for (int i = 15; i >= 0; i--) {
        uint8_t nibble = (faulting_address >> (i * 4)) & 0xF;
        char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
        com_write_byte(COM1_PORT, hex);
    }
    com_write_string(COM1_PORT, "\n");
    
    /* If CPL=3, treat as user process crash and terminate instead of panicking kernel.
     * IMPORTANT: do not call schedule() here; process_exit() will context-switch away.
     */
    if ((frame->cs & 3) == 3) {
        if (fault_try_deliver_user_signal(14, error_code, user_frame,
                                          saved_regs)) {
            in_pf = 0;
            return;
        }
        process_t *p = process_get_current();
        if (p) {
            com_write_string(COM1_PORT, "[FAULT] User-mode #PF in PID ");
            char buf[12];
            itoa((int)p->pid, buf, 10);
            com_write_string(COM1_PORT, buf);
            com_write_string(COM1_PORT, " (killing process)\n");
        }

        /* Always dump fault details to COM1 for headless debugging. */
        uint64_t rsp_log = p ? p->user_rsp : rsp_now;
        char h[32];
        com_write_string(COM1_PORT, "[FAULT] user_pf cr2=");
        format_hex64(faulting_address, h);
        com_write_string(COM1_PORT, h);
        com_write_string(COM1_PORT, " rip=");
        format_hex64(frame->rip, h);
        com_write_string(COM1_PORT, h);
        com_write_string(COM1_PORT, " rsp=");
        format_hex64(rsp_log, h);
        com_write_string(COM1_PORT, h);
        com_write_string(COM1_PORT, " err=");
        format_hex64(error_code, h);
        com_write_string(COM1_PORT, h);
        com_write_string(COM1_PORT, "\n");

        in_pf = 0;
        process_exit(128 + 11);
        for (;;) { __asm__ volatile("hlt"); }
    }
    
    /* Show the full fault context on-screen; COM1 remains an additional copy. */
    in_pf = 0;
    panic("Page Fault", message, NULL, "CPU", "PAGE_FAULT", 30);
}

void fault_handler_x87_fpu(interrupt_frame_t *frame) {
    /* If CPL=3, kill user process instead of panicking kernel. */
    if ((frame->cs & 3) == 3) {
        process_t *p = process_get_current();
        if (p) {
            com_write_string(COM1_PORT, "[FAULT] User-mode #MF (x87 FPU) in PID ");
            char buf[12];
            itoa((int)p->pid, buf, 10);
            com_write_string(COM1_PORT, buf);
            com_write_string(COM1_PORT, " (killing process)\n");
            process_exit(128 + 16);
        }
        process_exit(128 + 16);
        for (;;) { __asm__ volatile("hlt"); }
    }
    fault_panic("x87 FPU Exception", 
                "Floating point unit encountered an error.", 
                frame, "FPU_ERROR");
}

void fault_handler_alignment_check(uint64_t error_code, interrupt_frame_t *frame) {
    /* If CPL=3, kill user process instead of panicking kernel. */
    if ((frame->cs & 3) == 3) {
        process_t *p = process_get_current();
        if (p) {
            com_write_string(COM1_PORT, "[FAULT] User-mode #AC (alignment check) in PID ");
            char buf[12];
            itoa((int)p->pid, buf, 10);
            com_write_string(COM1_PORT, buf);
            com_write_string(COM1_PORT, " (killing process)\n");
            process_exit(128 + 17);
        }
        process_exit(128 + 17);
        for (;;) { __asm__ volatile("hlt"); }
    }
    fault_panic("Alignment Check Exception", 
                "Unaligned memory access detected with AC flag set.", 
                frame, "ALIGNMENT");
}

void fault_handler_machine_check(interrupt_frame_t *frame) {
    fault_panic("Machine Check Exception", 
                "Hardware error detected by CPU - possible hardware failure.", 
                frame, "MACHINE_CHECK");
}

void fault_handler_simd_exception(interrupt_frame_t *frame) {
    /* If CPL=3, kill user process instead of panicking kernel. */
    if ((frame->cs & 3) == 3) {
        process_t *p = process_get_current();
        if (p) {
            com_write_string(COM1_PORT, "[FAULT] User-mode #XF (SIMD FP) in PID ");
            char buf[12];
            itoa((int)p->pid, buf, 10);
            com_write_string(COM1_PORT, buf);
            com_write_string(COM1_PORT, " (killing process)\n");
            process_exit(128 + 19);
        }
        process_exit(128 + 19);
        for (;;) { __asm__ volatile("hlt"); }
    }
    fault_panic("SIMD Floating Point Exception", 
                "SSE/AVX instruction caused a floating point exception.", 
                frame, "SIMD_FP");
}
