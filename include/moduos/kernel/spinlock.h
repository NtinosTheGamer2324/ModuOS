#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "moduos/kernel/interrupts/irq_lock.h"

/*
 * Production-grade SMP spinlock for ModuOS
 * - Test-and-test-and-set (reduces cache thrashing)
 * - IRQ-safe variants
 * - Cacheline aligned
 * - Optional debug owner tracking
 */

#ifndef CACHELINE_SIZE
#define CACHELINE_SIZE 64
#endif

typedef struct {
    volatile uint32_t v;

#ifdef SPINLOCK_DEBUG
    uint64_t owner_cpu;
#endif

} __attribute__((aligned(CACHELINE_SIZE))) spinlock_t;


/* ===================== */
/* Low-level primitives  */
/* ===================== */

static inline void cpu_relax(void) {
    __asm__ volatile("pause");
}

/*
 * Deadlock diagnostics.  If a lock is still contended after ~2^27 spins
 * (seconds, never a legitimate hold time), print its address and the caller
 * straight to COM1 with raw port I/O (no locks, no allocations) and keep
 * spinning.  Map the address with `nm kernel.elf | sort` to see which lock is
 * wedged.  The raw output is unsynchronised, so lines from two CPUs may mix.
 */
static __attribute__((noinline, cold, unused)) void spin_stuck_report(const void *lock, const void *ra) {
    static const char hex[] = "0123456789abcdef";
    const char *msg = "\n[LOCK-STUCK] lock=0x";
    uint64_t vals[2] = { (uint64_t)(uintptr_t)lock, (uint64_t)(uintptr_t)ra };
    for (int pass = 0; pass < 2; pass++) {
        for (const char *p = msg; *p; p++) {
            uint8_t st;
            do { __asm__ volatile("inb %1, %0" : "=a"(st) : "Nd"((uint16_t)0x3FD)); } while (!(st & 0x20));
            __asm__ volatile("outb %0, %1" :: "a"((uint8_t)*p), "Nd"((uint16_t)0x3F8));
        }
        for (int i = 60; i >= 0; i -= 4) {
            uint8_t st, c = (uint8_t)hex[(vals[pass] >> i) & 0xF];
            do { __asm__ volatile("inb %1, %0" : "=a"(st) : "Nd"((uint16_t)0x3FD)); } while (!(st & 0x20));
            __asm__ volatile("outb %0, %1" :: "a"(c), "Nd"((uint16_t)0x3F8));
        }
        msg = " caller=0x";
        if (pass == 1) break;
    }
    uint8_t st;
    do { __asm__ volatile("inb %1, %0" : "=a"(st) : "Nd"((uint16_t)0x3FD)); } while (!(st & 0x20));
    __asm__ volatile("outb %0, %1" :: "a"((uint8_t)'\n'), "Nd"((uint16_t)0x3F8));
}


/* ===================== */
/* Basic Locking         */
/* ===================== */

static inline void spinlock_init(spinlock_t *l) {
    l->v = 0;
#ifdef SPINLOCK_DEBUG
    l->owner_cpu = (uint64_t)-1;
#endif
}

/*
 * Test-and-test-and-set spinlock.
 * Reduces locked bus traffic under contention.
 */
static inline void spinlock_lock(spinlock_t *l) {
    for (;;) {

        /* Fast path */
        if (!__atomic_test_and_set(&l->v, __ATOMIC_ACQUIRE))
            break;

        /* Contended path (relaxed spin) */
        uint64_t spins = 0;
        while (__atomic_load_n(&l->v, __ATOMIC_RELAXED)) {
            cpu_relax();
            if (__builtin_expect(++spins == (1ULL << 27), 0))
                spin_stuck_report(l, __builtin_return_address(0));
        }
    }

#ifdef SPINLOCK_DEBUG
    extern uint64_t get_cpu_id(void);
    l->owner_cpu = get_cpu_id();
#endif
}

static inline bool spinlock_trylock(spinlock_t *l) {
    if (!__atomic_test_and_set(&l->v, __ATOMIC_ACQUIRE)) {
#ifdef SPINLOCK_DEBUG
        extern uint64_t get_cpu_id(void);
        l->owner_cpu = get_cpu_id();
#endif
        return true;
    }
    return false;
}

static inline void spinlock_unlock(spinlock_t *l) {

#ifdef SPINLOCK_DEBUG
    l->owner_cpu = (uint64_t)-1;
#endif

    __atomic_clear(&l->v, __ATOMIC_RELEASE);
}

static inline void spinlock_lock_irqsave(spinlock_t *l, uint64_t *flags) {
    *flags = irq_save();
    spinlock_lock(l);
}

static inline void spinlock_unlock_irqrestore(spinlock_t *l, uint64_t flags) {
    spinlock_unlock(l);
    irq_restore(flags);
}