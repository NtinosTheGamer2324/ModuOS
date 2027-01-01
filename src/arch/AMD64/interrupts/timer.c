#include "moduos/arch/AMD64/interrupts/timer.h"
#include "moduos/arch/AMD64/interrupts/irq.h"
#include "moduos/arch/AMD64/interrupts/pic.h"
#include "moduos/arch/AMD64/apic/apic.h"
#include "moduos/kernel/interrupts/irq_lock.h"
#include "moduos/kernel/io/io.h"
// #include "moduos/kernel/process/process.h"  // OLD - temporarily disabled
#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/events/events.h"
#define PIT_CHANNEL0 0x40
#define PIT_COMMAND  0x43
#define PIT_CMD_CH0_ONESHOT 0x30

static volatile uint64_t system_ticks = 0;
static volatile int in_timer_handler = 0;
volatile uint32_t pit_hz = 100;
static volatile int apic_tick_enabled = 0;

uint32_t get_pit_frequency(void) {
    return pit_hz;
}

uint64_t ticks_to_ms(uint64_t ticks) {
    uint32_t hz = pit_hz ? pit_hz : 100;
    return (ticks * 1000ULL) / (uint64_t)hz;
}

uint64_t ms_to_ticks(uint64_t ms) {
    uint32_t hz = pit_hz ? pit_hz : 100;
    return (ms * (uint64_t)hz + 999ULL) / 1000ULL;
}

void pit_init(uint32_t frequency)
{
    if (frequency == 0) frequency = 100;
    pit_hz = frequency;
    uint32_t divisor = 1193182 / frequency;
    outb(PIT_COMMAND, 0x36);
    outb(PIT_CHANNEL0, divisor & 0xFF);
    outb(PIT_CHANNEL0, (divisor >> 8) & 0xFF);
    irq_install_handler(0, timer_irq_handler);
}

void timer_irq_handler(void) {
    static uint64_t handler_count = 0;
    handler_count++;
    
    if (in_timer_handler) {
        // EOI is handled by irq_dispatch() (PIC or LAPIC depending on mode).
        return;
    }

    in_timer_handler = 1;
    if (!apic_tick_enabled) {
        __atomic_fetch_add(&system_ticks, 1, __ATOMIC_RELAXED);
        input_repeat_tick();
    }

    // EOI is handled by irq_dispatch(); do not send PIC EOI here (breaks IOAPIC mode).
    in_timer_handler = 0;

    // Use new scheduler
    scheduler_tick();
}

uint64_t get_system_ticks(void) {
    return system_ticks;
}

void timer_set_apic_enabled(int enabled) {
    apic_tick_enabled = enabled ? 1 : 0;
}

void timer_tick_from_apic(void) {
    /* Every CPU's LAPIC raises this vector, but system_ticks is the wall
     * clock (ticks_to_ms() assumes pit_hz ticks per second), so only the BSP
     * may advance it. Counting on every CPU made time_ms() run N times too
     * fast on an N-CPU machine. Per-CPU scheduling ticks are unaffected. */
    cpu_local_t *tc = cpu_local_get();
    if (!tc || tc->cpu_num == 0) {
        __atomic_fetch_add(&system_ticks, 1, __ATOMIC_RELAXED);
        input_repeat_tick();
    }
    scheduler_tick();
}

/*
 * Mode 0 without a reload value: channel 0 counts down once and then stays
 * quiet, so the PIT cannot raise IRQ0 again after the LAPIC timer took over.
 */
static void pit_stop(void)
{
    outb(PIT_COMMAND, PIT_CMD_CH0_ONESHOT);
    outb(PIT_CHANNEL0, 0xFF);
    outb(PIT_CHANNEL0, 0xFF);
}

int timer_apic_init(void)
{
    if (!apic_is_enabled()) {
        return -1;
    }

    uint32_t hz = pit_hz ? pit_hz : 100;

    /* Both tick sources must never be live at once: the PIT handler also
     * calls scheduler_tick(), so a double tick would halve every timeslice. */
    uint64_t flags = irq_save();

    if (apic_timer_start(hz) != 0) {
        irq_restore(flags);
        return -1;
    }

    irq_uninstall_handler(0);
    pit_stop();
    timer_set_apic_enabled(1);

    irq_restore(flags);
    return 0;
}

int timer_is_apic(void)
{
    return apic_tick_enabled;
}
