/* threads.h - ISO C11 <threads.h> for ModuOS (SMP-capable).
 *
 * Threads are real kernel threads (SYS_THREAD_CREATE): they share the address
 * space, heap and file descriptors of the creating process and run in parallel
 * on every online CPU. Mutexes and condition variables are futex based, so
 * contended waiters sleep instead of spinning.
 *
 * Supported: thrd_*, mtx_* (plain / recursive / timed), cnd_*, call_once, tss_*.
 * Use <stdatomic.h> (supplied by the compiler) for atomics.
 *
 * Differences from a full C11 implementation:
 *   - _Thread_local / thread_local are NOT supported (that needs ELF TLS support
 *     in ld-moduos). Use tss_create()/tss_get()/tss_set() instead. errno itself
 *     is per-thread.
 *   - cnd_signal() wakes every waiter (allowed: wake-ups may be spurious, so
 *     always wait in a loop that re-checks the predicate).
 *   - Thread stacks have no guard page: default 128 KiB, see thrd_create_ex().
 *   - Not thread-safe: input streams (getchar/fgets...), strtok, rand,
 *     localtime/gmtime/asctime, input(), getenv-returned pointers.
 *     Output streams, malloc/free and errno are.
 *   - execve()/fork() from a multi-threaded process are not supported.
 */
#ifndef _THREADS_H
#define _THREADS_H

#include <stddef.h>
#include <stdint.h>
#include "time.h"

enum {
    thrd_success  = 0,
    thrd_busy     = 1,
    thrd_error    = 2,
    thrd_nomem    = 3,
    thrd_timedout = 4,
};

enum { mtx_plain = 0, mtx_recursive = 1, mtx_timed = 2 };

#define TSS_DTOR_ITERATIONS 4
#define TSS_KEYS            64

typedef unsigned long thrd_t;                 /* opaque thread handle        */
typedef int  (*thrd_start_t)(void *);
typedef void (*tss_dtor_t)(void *);
typedef unsigned tss_t;

typedef struct { int v; int type; int owner; unsigned count; } mtx_t;
typedef struct { unsigned seq; } cnd_t;
typedef struct { int v; } once_flag;

#define ONCE_FLAG_INIT { 0 }

/* ---- threads ---- */
int            thrd_create(thrd_t *thr, thrd_start_t fn, void *arg);
int            thrd_equal(thrd_t a, thrd_t b);
thrd_t         thrd_current(void);
int            thrd_sleep(const struct timespec *duration, struct timespec *remaining);
void           thrd_yield(void);
__attribute__((noreturn)) void thrd_exit(int res);
int            thrd_detach(thrd_t thr);
int            thrd_join(thrd_t thr, int *res);

/* ModuOS extension: thrd_create with an explicit stack size in bytes
 * (0 = default 128 KiB, minimum 16 KiB, rounded up to 4 KiB). */
int            thrd_create_ex(thrd_t *thr, thrd_start_t fn, void *arg, size_t stack_size);

/* ---- mutexes ---- */
int            mtx_init(mtx_t *m, int type);
int            mtx_lock(mtx_t *m);
int            mtx_timedlock(mtx_t *m, const struct timespec *abs_time);
int            mtx_trylock(mtx_t *m);
int            mtx_unlock(mtx_t *m);
void           mtx_destroy(mtx_t *m);

/* ---- condition variables ---- */
int            cnd_init(cnd_t *c);
int            cnd_signal(cnd_t *c);
int            cnd_broadcast(cnd_t *c);
int            cnd_wait(cnd_t *c, mtx_t *m);
int            cnd_timedwait(cnd_t *c, mtx_t *m, const struct timespec *abs_time);
void           cnd_destroy(cnd_t *c);

/* ---- call once ---- */
void           call_once(once_flag *flag, void (*func)(void));

/* ---- thread-specific storage ---- */
int            tss_create(tss_t *key, tss_dtor_t dtor);
void          *tss_get(tss_t key);
int            tss_set(tss_t key, void *val);
void           tss_delete(tss_t key);

#endif /* _THREADS_H */
