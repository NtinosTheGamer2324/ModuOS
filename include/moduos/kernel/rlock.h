#pragma once
#include <stdint.h>
#include "moduos/kernel/spinlock.h"
#include "moduos/kernel/percpu.h"
#include "moduos/arch/AMD64/cpu.h"

/*
 * Recursive, IRQ-safe lock.  IRQs stay disabled while held, so the owner
 * is identified by CPU number (nothing else can run on this CPU meanwhile).
 */
typedef struct {
    spinlock_t lock;
    volatile int64_t owner;   /* -1 = free */
    uint32_t depth;
} rlock_t;

#define RLOCK_INIT { {0}, -1, 0 }

static inline int64_t rlock_cpu_id(void) {
    cpu_local_t *c = cpu_local_get();
    return c ? (int64_t)c->cpu_num : 0;
}

static inline uint64_t rlock_acquire(rlock_t *l) {
    uint64_t flags = irq_save();
    int64_t me = rlock_cpu_id();
    if (l->owner == me) {
        l->depth++;
        return flags;
    }
    spinlock_lock(&l->lock);
    l->owner = me;
    l->depth = 1;
    return flags;
}

static inline void rlock_release(rlock_t *l, uint64_t flags) {
    if (--l->depth == 0) {
        l->owner = -1;
        spinlock_unlock(&l->lock);
    }
    irq_restore(flags);
}