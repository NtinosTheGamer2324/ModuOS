// proc.c - process viewer built on $/proc (a la Linux ps/top)
//
//   proc                 list all processes
//   proc <pid>           details of one process (also: proc pid3)
//   proc -s <key>        sort the list: pid (default), time, mem, name
//   proc -t              live view, refreshed every second (top-like)
//        -d <secs>       refresh delay for -t (default 1)
//        -n <count>      stop after <count> refreshes (default: run until killed)
//        -C              do not clear the screen between refreshes
//
// Data comes from $/proc/pid<N>, an INI-style file read with lib_cfg:
//   [Process] [Identity] [Scheduling] [Memory]
// System RAM comes from $/dev/md64api/ram/lower and ram/upper.
#include "libc/libc.h"
#include "libc/string.h"
#include "lib_cfg.h"

#define MAX_PROCS 256

typedef struct {
    int  pid, parent, tgid, threads;
    int  uid, gid, euid, egid, pgid, sid;
    int  priority, nice, cpu;
    bool kernel;
    char name[64];
    char state[16];
    char cwd[256];
    unsigned long long ms;
    unsigned long long mem_kb, image_kb, heap_kb, mmap_kb, stack_kb;
    unsigned long long delta;       /* ms since previous refresh (-t) */
} pinfo_t;

static pinfo_t g_procs[MAX_PROCS];
static unsigned long long g_prev_ms[MAX_PROCS];
static unsigned char g_prev_valid[MAX_PROCS];

/* ---- system RAM from $/dev/md64api/ram/{lower,upper} -------------------- */

/* Both nodes return a decimal KB count as text. Total RAM (KB) is
 * lower + upper + 1024 (the 1 MB hole between them). Returns 0 if neither
 * node can be read. Note: this is the multiboot boot map, so it is fixed at
 * boot and describes the first contiguous block above 1 MB. */
static int read_ram_node(const char *path, unsigned long long *out) {
    int fd = open(path, 0, 0);
    if (fd < 0) return 0;
    char buf[32];
    long n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    *out = strtoull(buf, NULL, 10);
    return 1;
}

static unsigned long long system_ram_kb(void) {
    unsigned long long lo = 0, up = 0;
    int a = read_ram_node("$/dev/md64api/ram/lower", &lo);
    int b = read_ram_node("$/dev/md64api/ram/upper", &up);
    return (a || b) ? lo + up + 1024ULL : 0;
}

/* ---- reading $/proc ---------------------------------------------------- */

static int cfg_int(config_file_t *f, const char *sec, const char *key, int def) {
    int v;
    return (GetIntValue(sec, key, f, &v) == 0) ? v : def;
}

/* Values like ms can exceed int, so read them as text and parse wide. */
static unsigned long long cfg_u64(config_file_t *f, const char *sec, const char *key) {
    char tmp[32];
    if (GetStringValue(sec, key, f, tmp, sizeof(tmp)) != 0) return 0;
    return strtoull(tmp, NULL, 10);
}

static int load_proc(int pid, pinfo_t *p) {
    char path[32];
    snprintf(path, sizeof(path), "$/proc/pid%d", pid);

    config_file_t f;
    if (OpenFile(path, &f) != 0) return -1;

    memset(p, 0, sizeof(*p));
    if (GetIntValue("Process", "Pid", &f, &p->pid) != 0) {
        CloseFile(&f);
        return -1;
    }

    GetStringValue("Process", "Name",  &f, p->name,  sizeof(p->name));
    GetStringValue("Process", "State", &f, p->state, sizeof(p->state));
    GetStringValue("Process", "Cwd",   &f, p->cwd,   sizeof(p->cwd));
    p->parent  = cfg_int(&f, "Process", "Parent", -1);   /* -1 = kernel */
    p->tgid    = cfg_int(&f, "Process", "Tgid", p->pid);
    p->threads = cfg_int(&f, "Process", "Threads", 1);
    GetBoolValue("Process", "Kernel", &f, &p->kernel);

    p->uid  = cfg_int(&f, "Identity", "UID", 0);
    p->gid  = cfg_int(&f, "Identity", "GID", 0);
    p->euid = cfg_int(&f, "Identity", "EUID", 0);
    p->egid = cfg_int(&f, "Identity", "EGID", 0);
    p->pgid = cfg_int(&f, "Identity", "PGID", 0);
    p->sid  = cfg_int(&f, "Identity", "SID", 0);

    p->priority = cfg_int(&f, "Scheduling", "Priority", 0);
    p->nice     = cfg_int(&f, "Scheduling", "Nice", 0);
    p->cpu      = cfg_int(&f, "Scheduling", "Cpu", 0);
    p->ms    = cfg_u64(&f, "Scheduling", "ms");

    p->mem_kb   = cfg_u64(&f, "Memory", "TotalKB");
    p->image_kb = cfg_u64(&f, "Memory", "ImageKB");
    p->heap_kb  = cfg_u64(&f, "Memory", "HeapKB");
    p->mmap_kb  = cfg_u64(&f, "Memory", "MmapKB");
    p->stack_kb = cfg_u64(&f, "Memory", "StackKB");

    CloseFile(&f);
    return 0;
}

/* Reads every process into g_procs. Returns the count, or -1 if $/proc
 * cannot be opened. */
static int load_all(void) {
    int dir = opendir("$/proc");
    if (dir < 0) return -1;

    int n = 0;
    char name[64];
    int is_dir = 0;
    unsigned int size = 0;

    while (n < MAX_PROCS) {
        int rc = readdir(dir, name, sizeof(name), &is_dir, &size);
        if (rc <= 0) break;
        if (strncmp(name, "pid", 3) != 0) continue;
        int pid = atoi(name + 3);
        if (pid <= 0 || pid >= MAX_PROCS) continue;
        if (load_proc(pid, &g_procs[n]) == 0) n++;   /* it may have exited */
    }
    closedir(dir);
    return n;
}

/* ---- sorting ----------------------------------------------------------- */

typedef enum { SORT_PID, SORT_TIME, SORT_MEM, SORT_NAME } sort_t;
static sort_t g_sort = SORT_PID;

static int cmp_procs(const void *a, const void *b) {
    const pinfo_t *x = (const pinfo_t *)a;
    const pinfo_t *y = (const pinfo_t *)b;
    switch (g_sort) {
    case SORT_TIME:
        if (x->delta != y->delta) return (x->delta < y->delta) ? 1 : -1;
        if (x->ms != y->ms) return (x->ms < y->ms) ? 1 : -1;
        break;
    case SORT_MEM:
        if (x->mem_kb != y->mem_kb) return (x->mem_kb < y->mem_kb) ? 1 : -1;
        break;
    case SORT_NAME: {
        int c = strcmp(x->name, y->name);
        if (c) return c;
        break;
    }
    default:
        break;
    }
    return x->pid - y->pid;
}

/* ---- output ------------------------------------------------------------ */

static void fmt_parent(const pinfo_t *p, char *out, size_t n) {
    if (p->parent < 0) snprintf(out, n, "k");
    else               snprintf(out, n, "%d", p->parent);
}

static void print_header(int with_share) {
    if (with_share)
        printf("%5s %5s %5s %-9s %6s %10s %9s  %s\n",
               "PID", "PPID", "UID", "STATE", "%CPU", "TIME(ms)", "MEM(KB)", "NAME");
    else
        printf("%5s %5s %5s %-9s %10s %9s  %s\n",
               "PID", "PPID", "UID", "STATE", "TIME(ms)", "MEM(KB)", "NAME");
}

static void print_row(const pinfo_t *p, int with_share, unsigned long long total_delta) {
    char par[12];
    fmt_parent(p, par, sizeof(par));

    if (with_share) {
        unsigned long long pm = total_delta ? (p->delta * 1000ULL) / total_delta : 0;
        printf("%5d %5s %5d %-9s %3llu.%llu %10llu %9llu  %s%s\n",
               p->pid, par, p->uid, p->state, pm / 10, pm % 10,
               p->ms, p->mem_kb, p->name, p->kernel ? " [k]" : "");
    } else {
        printf("%5d %5s %5d %-9s %10llu %9llu  %s%s\n",
               p->pid, par, p->uid, p->state,
               p->ms, p->mem_kb, p->name, p->kernel ? " [k]" : "");
    }
}

/* "RAM: 512 MB total, processes hold 38 MB (7.4%)" */
static void print_ram_line(unsigned long long proc_kb) {
    unsigned long long total = system_ram_kb();
    if (!total) {
        printf("RAM: unavailable ($/dev/md64api/ram/*)\n");
        return;
    }
    unsigned long long pm = (proc_kb * 1000ULL) / total;
    printf("RAM: %llu MB total (%llu KB), processes hold %llu MB (%llu.%llu%%)\n",
           total / 1024ULL, total, proc_kb / 1024ULL, pm / 10, pm % 10);
}

static int cmd_list(void) {
    int n = load_all();
    if (n < 0) {
        printf("proc: cannot open $/proc (kernel built without procfs?)\n");
        return 1;
    }
    qsort(g_procs, (size_t)n, sizeof(pinfo_t), cmp_procs);

    print_header(0);
    unsigned long long mem = 0;
    for (int i = 0; i < n; i++) {
        print_row(&g_procs[i], 0, 0);
        mem += g_procs[i].mem_kb;
    }
    printf("%d processes, %llu KB tracked memory\n", n, mem);
    print_ram_line(mem);
    return 0;
}

static int cmd_show(int pid) {
    pinfo_t p;
    if (load_proc(pid, &p) != 0) {
        printf("proc: no such process: %d\n", pid);
        return 1;
    }
    char par[12];
    fmt_parent(&p, par, sizeof(par));

    printf("Name:     %s\n", p.name);
    printf("Pid:      %d\n", p.pid);
    printf("Parent:   %s%s\n", par, p.parent < 0 ? " (kernel)" : "");
    printf("Type:     %s\n", p.kernel ? "kernel" : "user");
    printf("State:    %s\n", p.state);
    printf("Tgid:     %d   Threads: %d\n", p.tgid, p.threads);
    printf("PGID/SID: %d / %d\n", p.pgid, p.sid);
    printf("UID/GID:  %d / %d   (effective %d / %d)\n", p.uid, p.gid, p.euid, p.egid);
    printf("Priority: %d   Nice: %d   Cpu: %d\n", p.priority, p.nice, p.cpu);
    printf("CPU time: %llu ms\n", p.ms);
    printf("Memory:   %llu KB\n", p.mem_kb);
    printf("  image   %llu KB\n", p.image_kb);
    printf("  heap    %llu KB\n", p.heap_kb);
    printf("  mmap    %llu KB\n", p.mmap_kb);
    printf("  stack   %llu KB\n", p.stack_kb);
    printf("Cwd:      %s\n", p.cwd);
    return 0;
}

static void wait_ms(unsigned ms) {
    uint64_t end = time_ms() + ms;
    while (time_ms() < end) yield();   /* yield: do not burn the CPU */
}

static int cmd_top(unsigned delay_ms, int count, int clear) {
    for (int iter = 0; count <= 0 || iter < count; iter++) {
        int n = load_all();
        if (n < 0) {
            printf("proc: cannot open $/proc (kernel built without procfs?)\n");
            return 1;
        }

        unsigned long long total_delta = 0, mem = 0;
        for (int i = 0; i < n; i++) {
            pinfo_t *p = &g_procs[i];
            p->delta = g_prev_valid[p->pid] && p->ms >= g_prev_ms[p->pid]
                       ? p->ms - g_prev_ms[p->pid] : 0;
            total_delta += p->delta;
            mem += p->mem_kb;
        }
        for (int i = 0; i < n; i++) {
            g_prev_ms[g_procs[i].pid] = g_procs[i].ms;
            g_prev_valid[g_procs[i].pid] = 1;
        }

        g_sort = SORT_TIME;              /* busiest first, like top */
        qsort(g_procs, (size_t)n, sizeof(pinfo_t), cmp_procs);

        if (clear) printf("\x1b[2J\x1b[H");
        printf("proc - %d processes, %llu KB tracked memory, refresh %us\n",
               n, mem, delay_ms / 1000);
        print_ram_line(mem);
        printf("\n");
        print_header(1);
        for (int i = 0; i < n; i++) print_row(&g_procs[i], 1, total_delta);
        if (!clear) printf("\n");

        wait_ms(delay_ms);
    }
    return 0;
}

static void usage(const char *argv0) {
    printf("Usage: %s [options] [pid]\n", argv0);
    printf("  (none)       list all processes\n");
    printf("  <pid>        show details of one process (e.g. 1 or pid1)\n");
    printf("  -s <key>     sort list by: pid, time, mem, name\n");
    printf("  -t           live view (top-like), sorted by activity\n");
    printf("  -d <secs>    refresh delay for -t (default 1)\n");
    printf("  -n <count>   number of refreshes for -t (default: forever)\n");
    printf("  -C           do not clear the screen in -t mode\n");
    printf("  -h           this help\n");
}

int md_main(long argc, char **argv) {
    int top = 0, clear = 1, count = 0, show_pid = -1;
    unsigned delay_ms = 1000;

    for (long i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!a) continue;

        if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(argv[0]); return 0; }
        else if (!strcmp(a, "-t")) top = 1;
        else if (!strcmp(a, "-C")) clear = 0;
        else if (!strcmp(a, "-s") && i + 1 < argc) {
            const char *k = argv[++i];
            if      (!strcmp(k, "pid"))   g_sort = SORT_PID;
            else if (!strcmp(k, "time")) g_sort = SORT_TIME;
            else if (!strcmp(k, "mem"))   g_sort = SORT_MEM;
            else if (!strcmp(k, "name"))  g_sort = SORT_NAME;
            else { printf("proc: unknown sort key '%s'\n", k); return 1; }
        }
        else if (!strcmp(a, "-d") && i + 1 < argc) {
            long s = strtol(argv[++i], NULL, 10);
            if (s < 1) s = 1;
            delay_ms = (unsigned)s * 1000u;
        }
        else if (!strcmp(a, "-n") && i + 1 < argc) {
            count = (int)strtol(argv[++i], NULL, 10);
        }
        else if (a[0] != '-') {
            const char *num = (!strncmp(a, "pid", 3)) ? a + 3 : a;
            show_pid = atoi(num);
            if (show_pid <= 0) { printf("proc: bad pid '%s'\n", a); return 1; }
        }
        else { usage(argv[0]); return 1; }
    }

    if (show_pid > 0) return cmd_show(show_pid);
    if (top)          return cmd_top(delay_ms, count, clear);
    return cmd_list();
}