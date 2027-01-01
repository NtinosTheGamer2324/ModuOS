#include "moduos/kernel/debug.h"

/* Default debug level (can be changed later or made boot-arg controlled) */
static volatile kernel_debug_level_t g_kernel_debug_level = KDBG_MED;
static volatile int g_kernel_panicserial;

void kernel_debug_set_level(kernel_debug_level_t lvl) {
    if (lvl < KDBG_OFF) lvl = KDBG_OFF;
    if (lvl > KDBG_ON)  lvl = KDBG_ON;
    g_kernel_debug_level = lvl;
}

kernel_debug_level_t kernel_debug_get_level(void) {
    return g_kernel_debug_level;
}

void kernel_debug_set_panicserial(int enabled) {
    g_kernel_panicserial = enabled != 0;
}

int kernel_debug_panicserial_enabled(void) {
    return g_kernel_panicserial;
}
