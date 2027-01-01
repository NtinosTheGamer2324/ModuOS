#include "moduos/kernel/kthread.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/interrupts/irq_lock.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/arch/AMD64/interrupts/timer.h"

#define KTHREAD_MAX      16
#define KTHREAD_PRIORITY 10

typedef struct {
    volatile int used;
    char name[32];
    void (*fn)(void *);
    void *arg;
    process_t *volatile proc;
} kthread_t;

static kthread_t g_kthreads[KTHREAD_MAX];
static int g_started;

static kthread_t *kthread_self(void) {
    process_t *me = process_get_current();
    for (int i = 0; me && i < KTHREAD_MAX; i++) {
        if (g_kthreads[i].used && g_kthreads[i].proc == me) return &g_kthreads[i];
    }
    return NULL;
}

/* process_create() takes no argument, so each thread looks itself up. */
static void kthread_entry(void) {
    __asm__ volatile("sti");
    kthread_t *t;
    /* Another CPU may run us before the creator has stored the pointer. */
    while (!(t = kthread_self())) schedule();

    t->fn(t->arg);

    t->proc = NULL;
    __atomic_store_n(&t->used, 0, __ATOMIC_RELEASE);
    process_exit(0);
}

static int kthread_spawn(kthread_t *t) {
    process_t *p = process_create(t->name, kthread_entry, KTHREAD_PRIORITY);
    if (!p) {
        com_write_string(COM1_PORT, "[KTHREAD] failed to create thread\n");
        __atomic_store_n(&t->used, 0, __ATOMIC_RELEASE);
        return -1;
    }
    t->proc = p;
    return 0;
}

int kthread_create(const char *name, void (*fn)(void *arg), void *arg) {
    if (!name || !fn) return -1;
    for (int i = 0; i < KTHREAD_MAX; i++) {
        kthread_t *t = &g_kthreads[i];
        int expected = 0;
        if (!__atomic_compare_exchange_n(&t->used, &expected, 1, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            continue;
        strncpy(t->name, name, sizeof(t->name) - 1);
        t->name[sizeof(t->name) - 1] = 0;
        t->fn = fn;
        t->arg = arg;
        t->proc = NULL;
        return g_started ? kthread_spawn(t) : 0;
    }
    return -1;
}

void kthread_start_pending(void) {
    if (g_started) return;
    g_started = 1;
    for (int i = 0; i < KTHREAD_MAX; i++) {
        if (g_kthreads[i].used && !g_kthreads[i].proc) {
            (void)kthread_spawn(&g_kthreads[i]);
        }
    }
}

int kthread_started(void) {
    return g_started;
}

void kthread_sleep_ms(uint64_t ms) {
    uint64_t ticks = ms_to_ticks(ms);
    if (!ticks) ticks = 1;

    kthread_t *t = kthread_self();
    if (!t) {
        uint64_t start = get_system_ticks();
        while (get_system_ticks() - start < ticks) {
            __asm__ volatile("pause");
        }
        return;
    }

    process_t *me = t->proc;
    uint64_t flags = irq_save();
    me->sleep_ticks = ticks;
    scheduler_sleep_prepare(t);
    irq_restore(flags);
    schedule();
    me->sleep_ticks = 0;
}
