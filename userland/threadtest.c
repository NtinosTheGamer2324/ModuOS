/* threadtest.c - exercises ModuOS threads and SMP through the C11 <threads.h> API.
 *
 *   threadtest [threads] [iterations]
 *
 *   threads     worker threads per test (default: 2 x online CPUs, min 4, max 16)
 *   iterations  loop count for the contention tests (default 20000)
 *
 * Every check prints PASS/FAIL; the exit status is the number of failures.
 * "INFO" lines are not checks. The "parallelism" test only fails if the machine
 * has more than one online CPU but all threads ended up on a single one.
 */
#include "libc/libc.h"
#include <stdatomic.h>

#define MAX_THREADS 16

static int g_fail = 0;
static int g_pass = 0;
static int g_nthreads = 4;
static int g_iters = 20000;

static void check(int ok, const char *what) {
    if (ok) { g_pass++; printf("  PASS  %s\n", what); }
    else    { g_fail++; printf("  FAIL  %s\n", what); }
}

static void ms_sleep(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    thrd_sleep(&ts, NULL);
}

/* Spin barrier (threads only; uses atomics + yield). */
typedef struct { atomic_int arrived; int total; } barrier_t;
static void barrier_wait(barrier_t *b) {
    atomic_fetch_add(&b->arrived, 1);
    while (atomic_load(&b->arrived) < b->total)
        thrd_yield();
}

/* Create 'n' threads running fn(args[i]) and join them all. Returns the number
 * of create/join failures; results[i] receives each thread's return value. */
static int run_threads(int n, thrd_start_t fn, void **args, int *results) {
    thrd_t t[MAX_THREADS];
    int errs = 0;
    for (int i = 0; i < n; i++)
        if (thrd_create(&t[i], fn, args ? args[i] : (void *)(intptr_t)i) != thrd_success) {
            errs++; t[i] = 0;
        }
    for (int i = 0; i < n; i++) {
        int r = 0;
        if (t[i] == 0) continue;
        if (thrd_join(t[i], &r) != thrd_success) errs++;
        if (results) results[i] = r;
    }
    return errs;
}

/* ---------------------------------------------------------------- 1: info */

static void test_cpu_info(void) {
    printf("[1] CPU / SMP info\n");
    unsigned cpu = 99, ncpu = 0;
    int rc = md_getcpu(&cpu, &ncpu);
    check(rc == 0, "md_getcpu() succeeds");
    check(ncpu >= 1 && cpu < ncpu, "cpu id is below the online-CPU count");
    check(sysconf(_SC_NPROCESSORS_ONLN) == (long)ncpu, "sysconf(_SC_NPROCESSORS_ONLN) matches");
    printf("  INFO  %u CPU(s) online, main thread on cpu %u, pid %d tid %d\n",
           ncpu, cpu, (int)getpid(), gettid());
    check(gettid() == (int)getpid(), "main thread: tid == pid");
}

/* --------------------------------------------------- 2: create/join/return */

static int sq_fn(void *a) { int i = (int)(intptr_t)a; return i * i + 1; }

static void test_create_join(void) {
    printf("[2] thrd_create / thrd_join / return values\n");
    int res[MAX_THREADS] = {0};
    int errs = run_threads(g_nthreads, sq_fn, NULL, res);
    check(errs == 0, "all threads created and joined");
    int ok = 1;
    for (int i = 0; i < g_nthreads; i++) if (res[i] != i * i + 1) ok = 0;
    check(ok, "each thread's return value reaches thrd_join");

    thrd_t me = thrd_current();
    check(thrd_equal(me, thrd_current()), "thrd_equal(thrd_current(), thrd_current())");
}

/* ----------------------------------------------- 3: mutex + atomic counter */

static mtx_t g_mtx;
static long  g_locked_counter;
static atomic_long g_atomic_counter;
static barrier_t g_bar;

static int counter_fn(void *a) {
    (void)a;
    barrier_wait(&g_bar);                    /* start together to force contention */
    for (int i = 0; i < g_iters; i++) {
        mtx_lock(&g_mtx);
        g_locked_counter++;
        mtx_unlock(&g_mtx);
        atomic_fetch_add(&g_atomic_counter, 1);
    }
    return 0;
}

static void test_counters(void) {
    printf("[3] mutual exclusion and atomics (%d threads x %d)\n", g_nthreads, g_iters);
    mtx_init(&g_mtx, mtx_plain);
    g_locked_counter = 0;
    atomic_store(&g_atomic_counter, 0);
    atomic_store(&g_bar.arrived, 0);
    g_bar.total = g_nthreads;

    uint64_t t0 = time_ms();
    int errs = run_threads(g_nthreads, counter_fn, NULL, NULL);
    uint64_t dt = time_ms() - t0;

    long want = (long)g_nthreads * g_iters;
    check(errs == 0, "workers ran");
    check(g_locked_counter == want, "mutex-protected counter is exact");
    check(atomic_load(&g_atomic_counter) == want, "atomic_fetch_add counter is exact");
    printf("  INFO  %lu ms\n", (unsigned long)dt);
    mtx_destroy(&g_mtx);
}

/* -------------------------------------------------- 4: producer / consumer */

#define QCAP 8
static struct {
    mtx_t m; cnd_t not_full, not_empty;
    int buf[QCAP]; int head, tail, count;
    int done;
} g_q;
static atomic_long g_consumed_sum, g_consumed_n;

#define ITEMS_PER_PRODUCER 500

static int producer_fn(void *a) {
    (void)a;
    for (int i = 1; i <= ITEMS_PER_PRODUCER; i++) {
        mtx_lock(&g_q.m);
        while (g_q.count == QCAP) cnd_wait(&g_q.not_full, &g_q.m);
        g_q.buf[g_q.tail] = i; g_q.tail = (g_q.tail + 1) % QCAP; g_q.count++;
        cnd_signal(&g_q.not_empty);
        mtx_unlock(&g_q.m);
    }
    return 0;
}

static int consumer_fn(void *a) {
    (void)a;
    for (;;) {
        mtx_lock(&g_q.m);
        while (g_q.count == 0 && !g_q.done) cnd_wait(&g_q.not_empty, &g_q.m);
        if (g_q.count == 0 && g_q.done) { mtx_unlock(&g_q.m); return 0; }
        int v = g_q.buf[g_q.head]; g_q.head = (g_q.head + 1) % QCAP; g_q.count--;
        cnd_signal(&g_q.not_full);
        mtx_unlock(&g_q.m);
        atomic_fetch_add(&g_consumed_sum, v);
        atomic_fetch_add(&g_consumed_n, 1);
    }
}

static void test_condvar(void) {
    printf("[4] condition variables (2 producers, 2 consumers, queue of %d)\n", QCAP);
    memset(&g_q, 0, sizeof g_q);
    mtx_init(&g_q.m, mtx_plain);
    cnd_init(&g_q.not_full);
    cnd_init(&g_q.not_empty);
    atomic_store(&g_consumed_sum, 0);
    atomic_store(&g_consumed_n, 0);

    thrd_t p[2], c[2];
    int errs = 0;
    for (int i = 0; i < 2; i++) errs += thrd_create(&c[i], consumer_fn, NULL) != thrd_success;
    for (int i = 0; i < 2; i++) errs += thrd_create(&p[i], producer_fn, NULL) != thrd_success;
    for (int i = 0; i < 2; i++) errs += thrd_join(p[i], NULL) != thrd_success;

    mtx_lock(&g_q.m);
    g_q.done = 1;
    cnd_broadcast(&g_q.not_empty);
    mtx_unlock(&g_q.m);
    for (int i = 0; i < 2; i++) errs += thrd_join(c[i], NULL) != thrd_success;

    long want_n = 2L * ITEMS_PER_PRODUCER;
    long want_sum = 2L * ITEMS_PER_PRODUCER * (ITEMS_PER_PRODUCER + 1) / 2;
    check(errs == 0, "producers and consumers ran");
    check(atomic_load(&g_consumed_n) == want_n, "every item consumed exactly once");
    check(atomic_load(&g_consumed_sum) == want_sum, "sum of consumed items is correct");
    mtx_destroy(&g_q.m); cnd_destroy(&g_q.not_full); cnd_destroy(&g_q.not_empty);
}

/* --------------------------------------------------------------- 5: once */

static once_flag g_once = ONCE_FLAG_INIT;
static atomic_int g_once_runs;
static void once_fn(void) { ms_sleep(5); atomic_fetch_add(&g_once_runs, 1); }
static int once_thread(void *a) { (void)a; call_once(&g_once, once_fn); return 0; }

static void test_once(void) {
    printf("[5] call_once\n");
    atomic_store(&g_once_runs, 0);
    int errs = run_threads(g_nthreads, once_thread, NULL, NULL);
    check(errs == 0, "threads ran");
    check(atomic_load(&g_once_runs) == 1, "initializer ran exactly once");
}

/* ------------------------------------------------- 6: thread-specific data */

static tss_t g_key;
static atomic_int g_dtor_calls;
static atomic_int g_tss_bad;
static void tss_dtor(void *p) { free(p); atomic_fetch_add(&g_dtor_calls, 1); }

static int tss_thread(void *a) {
    int id = (int)(intptr_t)a;
    int *mine = malloc(sizeof *mine);
    *mine = id * 100 + 7;
    tss_set(g_key, mine);
    ms_sleep(5);
    thrd_yield();
    int *got = tss_get(g_key);
    if (got != mine || *got != id * 100 + 7) atomic_fetch_add(&g_tss_bad, 1);
    return 0;
}

static void test_tss(void) {
    printf("[6] thread-specific storage (tss_*)\n");
    atomic_store(&g_dtor_calls, 0);
    atomic_store(&g_tss_bad, 0);
    check(tss_create(&g_key, tss_dtor) == thrd_success, "tss_create");
    int errs = run_threads(g_nthreads, tss_thread, NULL, NULL);
    check(errs == 0, "threads ran");
    check(atomic_load(&g_tss_bad) == 0, "each thread sees only its own value");
    check(atomic_load(&g_dtor_calls) == g_nthreads, "destructor ran once per thread");
    tss_delete(g_key);
}

/* ----------------------------------------------------------- 7: errno */

static atomic_int g_errno_bad;
static int errno_thread(void *a) {
    int id = (int)(intptr_t)a;
    errno = 1000 + id;
    for (int i = 0; i < 50; i++) {
        thrd_yield();
        if (i % 10 == 0) ms_sleep(1);
        if (errno != 1000 + id) { atomic_fetch_add(&g_errno_bad, 1); break; }
    }
    return 0;
}

static void test_errno(void) {
    printf("[7] per-thread errno\n");
    atomic_store(&g_errno_bad, 0);
    errno = 7;
    int errs = run_threads(g_nthreads, errno_thread, NULL, NULL);
    check(errs == 0, "threads ran");
    check(atomic_load(&g_errno_bad) == 0, "threads do not clobber each other's errno");
    check(errno == 7, "main thread's errno is untouched");
}

/* ----------------------------------------------------- 8: SMP parallelism */

static atomic_int g_go;
static atomic_ulong g_cpu_mask;     /* bit per CPU a worker was seen on */
static atomic_int g_ready;

static int spin_thread(void *a) {
    (void)a;
    atomic_fetch_add(&g_ready, 1);
    while (!atomic_load(&g_go)) thrd_yield();
    unsigned long mine = 0;
    uint64_t end = time_ms() + 300;
    volatile unsigned long sink = 0;
    while (time_ms() < end) {               /* pure user-mode work */
        for (int i = 0; i < 2000; i++) sink += (unsigned long)i;
        int c = sched_getcpu();
        if (c >= 0 && c < 64) mine |= 1UL << c;
    }
    atomic_fetch_or(&g_cpu_mask, mine);
    (void)sink;
    return 0;
}

static void test_parallelism(void) {
    unsigned ncpu = md_cpu_count();
    int n = (int)(ncpu * 2); if (n < 2) n = 2; if (n > MAX_THREADS) n = MAX_THREADS;
    printf("[8] parallelism across CPUs (%d spinning threads, %u CPU(s) online)\n", n, ncpu);
    atomic_store(&g_go, 0); atomic_store(&g_ready, 0); atomic_store(&g_cpu_mask, 0);

    thrd_t t[MAX_THREADS];
    int errs = 0;
    for (int i = 0; i < n; i++) errs += thrd_create(&t[i], spin_thread, NULL) != thrd_success;
    while (atomic_load(&g_ready) < n - errs) thrd_yield();
    atomic_store(&g_go, 1);
    for (int i = 0; i < n; i++) if (t[i]) thrd_join(t[i], NULL);

    unsigned long m = atomic_load(&g_cpu_mask);
    int distinct = 0;
    for (int b = 0; b < 64; b++) if (m & (1UL << b)) distinct++;
    printf("  INFO  workers were observed on %d distinct CPU(s), mask 0x%lx\n", distinct, m);
    check(errs == 0, "threads ran");
    if (ncpu > 1) check(distinct >= 2, "threads of one process ran on more than one CPU");
    else          check(distinct == 1, "single CPU: all threads on cpu 0");
}

/* ------------------------------------------------------- 9: malloc stress */

static atomic_int g_heap_bad;
static int heap_thread(void *a) {
    int id = (int)(intptr_t)a;
    void *blk[32] = {0};
    for (int round = 0; round < 200; round++) {
        for (int i = 0; i < 32; i++) {
            size_t sz = 16 + (size_t)((id * 31 + i * 17 + round * 7) % 200);
            unsigned char *p = malloc(sz);
            if (!p) { atomic_fetch_add(&g_heap_bad, 1); continue; }
            memset(p, (unsigned char)(id * 16 + i), sz);
            blk[i] = p;
        }
        for (int i = 0; i < 32; i++) {
            unsigned char *p = blk[i];
            if (!p) continue;
            size_t sz = 16 + (size_t)((id * 31 + i * 17 + round * 7) % 200);
            for (size_t k = 0; k < sz; k++)
                if (p[k] != (unsigned char)(id * 16 + i)) { atomic_fetch_add(&g_heap_bad, 1); break; }
            free(p);
            blk[i] = NULL;
        }
    }
    return 0;
}

static void test_malloc(void) {
    printf("[9] malloc/free from all threads at once\n");
    atomic_store(&g_heap_bad, 0);
    int errs = run_threads(g_nthreads, heap_thread, NULL, NULL);
    check(errs == 0, "threads ran");
    check(atomic_load(&g_heap_bad) == 0, "no block was corrupted or lost");
}

/* ------------------------------------------- 10: detach, sleep, timeouts */

static atomic_int g_det_done;
static int detached_thread(void *a) { (void)a; ms_sleep(20); atomic_fetch_add(&g_det_done, 1); return 0; }

static void test_detach_sleep(void) {
    printf("[10] detach, thrd_sleep\n");
    atomic_store(&g_det_done, 0);
    int n = 4, errs = 0;
    for (int i = 0; i < n; i++) {
        thrd_t t;
        if (thrd_create(&t, detached_thread, NULL) != thrd_success) { errs++; continue; }
        if (thrd_detach(t) != thrd_success) errs++;
    }
    check(errs == 0, "detached threads created");
    uint64_t deadline = time_ms() + 2000;
    while (atomic_load(&g_det_done) < n && time_ms() < deadline) ms_sleep(5);
    check(atomic_load(&g_det_done) == n, "all detached threads ran to completion");

    uint64_t t0 = time_ms();
    ms_sleep(50);
    uint64_t dt = time_ms() - t0;
    printf("  INFO  thrd_sleep(50ms) took %lu ms\n", (unsigned long)dt);
    check(dt >= 45 && dt < 400, "thrd_sleep(50ms) sleeps about 50 ms");

    /* Reuse: a lot of short-lived threads must not run out of address space/ids. */
    int churn_err = 0;
    for (int i = 0; i < 100; i++) {
        thrd_t t; int r = 0;
        int v = i % 10;
        if (thrd_create(&t, sq_fn, (void *)(intptr_t)v) != thrd_success) { churn_err++; break; }
        if (thrd_join(t, &r) != thrd_success || r != v * v + 1) { churn_err++; break; }
    }
    check(churn_err == 0, "100 sequential create/join cycles");
}

/* ------------------------------------------- 11: recursive + timed mutex */

static mtx_t g_tm;
static int g_timed_rc, g_try_rc;
static int timed_thread(void *a) {
    (void)a;
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    long long ns = ts.tv_nsec + 30LL * 1000000LL;
    ts.tv_sec += (time_t)(ns / 1000000000LL);
    ts.tv_nsec = (long)(ns % 1000000000LL);
    g_try_rc   = mtx_trylock(&g_tm);
    g_timed_rc = mtx_timedlock(&g_tm, &ts);
    if (g_timed_rc == thrd_success) mtx_unlock(&g_tm);
    return 0;
}

static void test_mutex_kinds(void) {
    printf("[11] recursive and timed mutexes\n");
    mtx_t r;
    mtx_init(&r, mtx_recursive);
    int ok = mtx_lock(&r) == thrd_success && mtx_lock(&r) == thrd_success &&
             mtx_unlock(&r) == thrd_success && mtx_unlock(&r) == thrd_success;
    check(ok, "recursive mutex can be re-locked by its owner");
    mtx_destroy(&r);

    mtx_init(&g_tm, mtx_timed);
    mtx_lock(&g_tm);
    thrd_t t;
    int errs = thrd_create(&t, timed_thread, NULL) != thrd_success;
    if (!errs) errs += thrd_join(t, NULL) != thrd_success;
    mtx_unlock(&g_tm);
    check(errs == 0, "helper thread ran");
    check(g_try_rc == thrd_busy, "mtx_trylock on a held mutex returns thrd_busy");
    check(g_timed_rc == thrd_timedout, "mtx_timedlock on a held mutex times out");
    check(mtx_trylock(&g_tm) == thrd_success, "mutex is free again after the owner unlocks");
    mtx_unlock(&g_tm);
    mtx_destroy(&g_tm);
}

/* ------------------------------------------------------------------ main */

int md_main(long argc, char **argv) {
    unsigned ncpu = md_cpu_count();
    g_nthreads = (int)(ncpu * 2);
    if (g_nthreads < 4) g_nthreads = 4;
    if (g_nthreads > MAX_THREADS) g_nthreads = MAX_THREADS;
    if (argc > 1) { long v = strtol(argv[1], NULL, 10); if (v >= 1 && v <= MAX_THREADS) g_nthreads = (int)v; }
    if (argc > 2) { long v = strtol(argv[2], NULL, 10); if (v >= 1) g_iters = (int)v; }

    printf("ModuOS threads/SMP test: %d worker thread(s), %d iteration(s), %u CPU(s)\n\n",
           g_nthreads, g_iters, ncpu);

    test_cpu_info();
    test_create_join();
    test_counters();
    test_condvar();
    test_once();
    test_tss();
    test_errno();
    test_parallelism();
    test_malloc();
    test_detach_sleep();
    test_mutex_kinds();

    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail;
}
