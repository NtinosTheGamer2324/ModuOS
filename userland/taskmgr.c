// taskmgr.c - Task Manager (guitk), reads process data from $/proc
//
// Process list with CPU%, memory, state and name; sortable; End Task
// (SIGTERM) / Force Kill (SIGKILL); a details pane for the selected process;
// and system RAM / CPU activity / uptime at the top. Process data comes from
// $/proc and time_ms(); total RAM comes from $/dev/md64api/ram/{lower,upper}.
//
// $/proc/pid<N> is an INI-style file, read with lib_cfg ([Process],
// [Identity], [Scheduling], [Memory]).
#include "libc/libc.h"
#include "libc/string.h"
#include "lib_guitk.h"
#include "lib_cfg.h"

#define MAX_PROCS        256
#define REFRESH_MS       1000u

typedef struct {
    int  pid, parent, tgid, threads;
    int  uid, gid;
    int  priority, nice, cpu;
    bool kernel;
    char name[64];
    char state[16];
    char cwd[256];
    unsigned long long ms, delta;       /* CPU time; ms since last refresh */
    unsigned long long mem_kb, image_kb, heap_kb, mmap_kb, stack_kb;
    int  cpu_pm;                    /* CPU usage in 1/10 percent */
} pinfo_t;

typedef enum { SORT_PID = 0, SORT_CPU, SORT_MEM, SORT_NAME } sort_t;

typedef struct {
    tk_ui_t     *ui;
    tk_widget_t *list;
    tk_widget_t *sort_dd;
    tk_widget_t *ram_label, *ram_bar;
    tk_widget_t *cpu_label, *cpu_bar;
    tk_widget_t *uptime_label;
    tk_widget_t *det1, *det2, *det3, *det4;

    pinfo_t procs[MAX_PROCS];
    int     count;
    int     list_pids[MAX_PROCS];   /* pid shown at each list row */
    int     list_count;

    unsigned long long prev_ms[MAX_PROCS];
    unsigned char      prev_valid[MAX_PROCS];
    uint64_t last_ms;               /* 0 = refresh on next frame */

    unsigned long long ram_total_kb;   /* 0 = unknown */

    sort_t  sort;
    int     selected_pid;           /* survives list rebuilds, -1 = none */
} tm_t;

static tm_t g_tm;                    /* large; keep it off the stack */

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

    p->uid = cfg_int(&f, "Identity", "UID", 0);
    p->gid = cfg_int(&f, "Identity", "GID", 0);

    p->priority = cfg_int(&f, "Scheduling", "Priority", 0);
    p->nice     = cfg_int(&f, "Scheduling", "Nice", 0);
    p->cpu      = cfg_int(&f, "Scheduling", "Cpu", 0);
    p->ms       = cfg_u64(&f, "Scheduling", "ms");

    p->mem_kb   = cfg_u64(&f, "Memory", "TotalKB");
    p->image_kb = cfg_u64(&f, "Memory", "ImageKB");
    p->heap_kb  = cfg_u64(&f, "Memory", "HeapKB");
    p->mmap_kb  = cfg_u64(&f, "Memory", "MmapKB");
    p->stack_kb = cfg_u64(&f, "Memory", "StackKB");

    CloseFile(&f);
    return 0;
}

static int load_all(tm_t *st) {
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
        if (load_proc(pid, &st->procs[n]) == 0) n++;
    }
    closedir(dir);
    st->count = n;
    return n;
}

/* ---- sorting ----------------------------------------------------------- */

static sort_t g_sort_key = SORT_PID;

static int cmp_procs(const void *a, const void *b) {
    const pinfo_t *x = (const pinfo_t *)a;
    const pinfo_t *y = (const pinfo_t *)b;
    switch (g_sort_key) {
    case SORT_CPU:
        if (x->cpu_pm != y->cpu_pm) return (x->cpu_pm < y->cpu_pm) ? 1 : -1;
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

/* ---- helpers ----------------------------------------------------------- */

static pinfo_t *find_proc(tm_t *st, int pid) {
    for (int i = 0; i < st->count; i++)
        if (st->procs[i].pid == pid) return &st->procs[i];
    return NULL;
}

static void update_details(tm_t *st) {
    pinfo_t *p = (st->selected_pid > 0) ? find_proc(st, st->selected_pid) : NULL;
    char b[192];

    if (!p) {
        tk_set_text(st->det1, "Select a process to see details.");
        tk_set_text(st->det2, "");
        tk_set_text(st->det3, "");
        tk_set_text(st->det4, "");
        return;
    }

    char par[16];
    if (p->parent < 0) snprintf(par, sizeof(par), "kernel");
    else               snprintf(par, sizeof(par), "%d", p->parent);

    snprintf(b, sizeof(b), "%s  (PID %d, parent %s, %s)",
             p->name, p->pid, par, p->kernel ? "kernel" : "user");
    tk_set_text(st->det1, b);

    snprintf(b, sizeof(b), "UID %d  GID %d  Threads %d  Priority %d  Nice %d  CPU %d",
             p->uid, p->gid, p->threads, p->priority, p->nice, p->cpu);
    tk_set_text(st->det2, b);

    snprintf(b, sizeof(b), "Memory %llu KB: image %llu, heap %llu, mmap %llu, stack %llu",
             p->mem_kb, p->image_kb, p->heap_kb, p->mmap_kb, p->stack_kb);
    tk_set_text(st->det3, b);

    snprintf(b, sizeof(b), "Cwd: %s", p->cwd);
    tk_set_text(st->det4, b);
}

static void fmt_uptime(char *out, size_t n, uint64_t secs) {
    uint64_t s = secs % 60, m = (secs / 60) % 60, h = secs / 3600;
    snprintf(out, n, "Uptime: %llu:%02llu:%02llu",
             (unsigned long long)h, (unsigned long long)m, (unsigned long long)s);
}

/* ---- refresh ----------------------------------------------------------- */

static void refresh(tm_t *st, uint64_t now) {
    uint64_t elapsed = st->last_ms ? now - st->last_ms : 0;
    st->last_ms = now;

    if (load_all(st) < 0) {
        tk_list_clear(st->list);
        tk_list_add(st->list, "Cannot open $/proc (kernel built without procfs?)");
        st->list_count = 0;
        return;
    }

    /* CPU usage = CPU ms used since the last refresh / wall-clock ms elapsed. */
    unsigned long long avail = elapsed;
    unsigned ncpu = md_cpu_count();
    if (ncpu == 0) ncpu = 1;
    unsigned long long busy = 0;

    for (int i = 0; i < st->count; i++) {
        pinfo_t *p = &st->procs[i];
        p->delta = (st->prev_valid[p->pid] && p->ms >= st->prev_ms[p->pid])
                   ? p->ms - st->prev_ms[p->pid] : 0;
        p->cpu_pm = avail ? (int)((p->delta * 1000ULL) / avail) : 0;
        if (p->cpu_pm > 1000) p->cpu_pm = 1000;
        busy += p->delta;
    }
    for (int i = 0; i < st->count; i++) {
        st->prev_ms[st->procs[i].pid] = st->procs[i].ms;
        st->prev_valid[st->procs[i].pid] = 1;
    }

    g_sort_key = st->sort;
    qsort(st->procs, (size_t)st->count, sizeof(pinfo_t), cmp_procs);

    /* process list */
    tk_list_clear(st->list);
    st->list_count = 0;
    int sel_row = -1;
    unsigned long long tracked_kb = 0;
    for (int i = 0; i < st->count; i++) {
        pinfo_t *p = &st->procs[i];
        char row[160];
        snprintf(row, sizeof(row), "%4d  %3d.%d  %8llu  %-9s %s%s",
                 p->pid, p->cpu_pm / 10, p->cpu_pm % 10, p->mem_kb,
                 p->state, p->name, p->kernel ? " [k]" : "");
        tk_list_add(st->list, row);
        st->list_pids[st->list_count++] = p->pid;
        if (p->pid == st->selected_pid) sel_row = i;
        tracked_kb += p->mem_kb;
    }
    if (sel_row >= 0) tk_list_select(st->list, sel_row);
    else              st->selected_pid = -1;

    /* system RAM: total from md64api ram/lower+upper, "used" = what the
     * processes in $/proc hold */
    char b[112];
    if (st->ram_total_kb) {
        unsigned long long pm = (tracked_kb * 1000ULL) / st->ram_total_kb;
        if (pm > 1000) pm = 1000;
        snprintf(b, sizeof(b), "RAM: %llu MB total, processes hold %llu MB (%llu.%llu%%)",
                 st->ram_total_kb / 1024ULL, tracked_kb / 1024ULL, pm / 10, pm % 10);
        tk_set_value(st->ram_bar, (int)(pm / 10));
    } else {
        snprintf(b, sizeof(b), "RAM: total unavailable; processes hold %llu MB",
                 tracked_kb / 1024ULL);
        tk_set_value(st->ram_bar, 0);
    }
    tk_set_text(st->ram_label, b);

    int cpu_pct = 0;
    if (avail) {
        unsigned long long cap = avail * ncpu;
        cpu_pct = (int)((busy * 100ULL) / cap);
        if (cpu_pct > 100) cpu_pct = 100;
    }
    tk_set_value(st->cpu_bar, cpu_pct);
    snprintf(b, sizeof(b), "CPU activity: %d%% (%u CPU%s, %d processes)",
             cpu_pct, ncpu, ncpu == 1 ? "" : "s", st->count);
    tk_set_text(st->cpu_label, b);

    fmt_uptime(b, sizeof(b), now / 1000u);          /* time_ms() = ms since boot */
    tk_set_text(st->uptime_label, b);

    update_details(st);
}

static void tm_idle(tk_ui_t *ui, void *user) {
    (void)ui;
    tm_t *st = (tm_t *)user;
    uint64_t now = time_ms();
    if (st->last_ms == 0 || now - st->last_ms >= REFRESH_MS)
        refresh(st, now);
}

/* ---- callbacks --------------------------------------------------------- */

static void on_select(tk_widget_t *w, void *user) {
    (void)w;
    tm_t *st = (tm_t *)user;
    int row = tk_list_selected(st->list);
    st->selected_pid = (row >= 0 && row < st->list_count) ? st->list_pids[row] : -1;
    update_details(st);
}

static void on_sort(tk_widget_t *w, void *user) {
    tm_t *st = (tm_t *)user;
    int i = tk_dropdown_selected(w);
    st->sort = (i >= 0 && i <= SORT_NAME) ? (sort_t)i : SORT_PID;
    st->last_ms = 0;                         /* re-sort on the next frame */
}

static void on_refresh(tk_widget_t *w, void *user) {
    (void)w;
    ((tm_t *)user)->last_ms = 0;
}

static void kill_selected(tm_t *st, int sig, const char *verb) {
    if (st->selected_pid <= 0) {
        tk_msgbox(st->ui, "Task Manager", "Select a process first.", TK_MB_OK | TK_MB_ICONINFO);
        return;
    }
    pinfo_t *p = find_proc(st, st->selected_pid);
    if (!p) {
        tk_msgbox(st->ui, "Task Manager", "That process has already exited.", TK_MB_OK | TK_MB_ICONWARNING);
        st->last_ms = 0;
        return;
    }
    if (p->pid == 1 || p->kernel) {
        tk_msgbox(st->ui, "Access Denied",
                  "System and kernel processes cannot be terminated.", TK_MB_OK | TK_MB_ICONWARNING);
        return;
    }

    char msg[128];
    snprintf(msg, sizeof(msg), "%s \"%s\" (PID %d)?", verb, p->name, p->pid);
    if (!tk_confirm(st->ui, "Task Manager", msg)) return;

    if (kill(p->pid, sig) != 0)
        tk_msgbox(st->ui, "Task Manager", "The process could not be signalled.", TK_MB_OK | TK_MB_ICONERROR);
    st->last_ms = 0;                         /* show the result promptly */
}

static void on_end_task(tk_widget_t *w, void *user) {
    (void)w;
    kill_selected((tm_t *)user, SIGTERM, "End task");
}

static void on_force_kill(tk_widget_t *w, void *user) {
    (void)w;
    kill_selected((tm_t *)user, SIGKILL, "Force kill");
}

/* ---- main -------------------------------------------------------------- */

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    tm_t *st = &g_tm;
    memset(st, 0, sizeof(*st));
    st->selected_pid = -1;
    st->ram_total_kb = system_ram_kb();      /* fixed at boot, read once */

    tk_ui_t *ui = tk_ui_create_window("Task Manager", 600, 520);
    if (!ui) return 1;
    st->ui = ui;

    tk_widget_t *root = tk_ui_root(ui);
    tk_set_layout(root, TK_LAYOUT_VBOX, 10, 8);

    /* actions */
    tk_widget_t *tb = tk_toolbar(root);
    tk_toolbar_button(tb, "End Task",   on_end_task,   st);
    tk_toolbar_button(tb, "Force Kill", on_force_kill, st);
    tk_toolbar_separator(tb);
    tk_toolbar_button(tb, "Refresh",    on_refresh,    st);

    /* system performance */
    tk_widget_t *perf = tk_panel(root, TK_LAYOUT_VBOX);
    tk_panel_set_border(perf, 1);
    tk_set_text(perf, "System Performance");
    st->ram_label    = tk_label(perf, "RAM: ...");
    st->ram_bar      = tk_progress(perf, 0, 100, 0);
    st->cpu_label    = tk_label(perf, "CPU activity: ...");
    st->cpu_bar      = tk_progress(perf, 0, 100, 0);
    st->uptime_label = tk_label(perf, "Uptime: ...");

    /* sort selector */
    tk_widget_t *sortrow = tk_panel(root, TK_LAYOUT_HBOX);
    tk_set_layout(sortrow, TK_LAYOUT_HBOX, 0, 8);
    tk_label(sortrow, "Sort by:");
    st->sort_dd = tk_dropdown(sortrow, on_sort, st);
    tk_dropdown_add(st->sort_dd, "PID");
    tk_dropdown_add(st->sort_dd, "CPU");
    tk_dropdown_add(st->sort_dd, "Memory");
    tk_dropdown_add(st->sort_dd, "Name");
    tk_dropdown_select(st->sort_dd, 0);

    /* process list */
    tk_label(root, " PID    CPU%   MEM(KB)  STATE     NAME");
    st->list = tk_list(root, on_select, st);
    tk_set_weight(st->list, 1);

    /* details of the selected process */
    tk_widget_t *det = tk_panel(root, TK_LAYOUT_VBOX);
    tk_panel_set_border(det, 1);
    tk_set_text(det, "Details");
    st->det1 = tk_label(det, "");
    st->det2 = tk_label(det, "");
    st->det3 = tk_label(det, "");
    st->det4 = tk_label(det, "");

    tk_ui_set_idle(ui, tm_idle, st);
    tk_ui_run(ui);
    tk_ui_destroy(ui);
    return 0;
}