// procfs.c - $/proc: read-only process information (see procfs.h)
#include "moduos/fs/procfs.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/memory/memory.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/arch/AMD64/interrupts/timer.h"

#define PROCFS_SNAPSHOT_MAX 2048

static const char *procfs_state_name(process_state_t s) {
    switch (s) {
        case PROCESS_STATE_UNUSED:   return "unused";
        case PROCESS_STATE_EMBRYO:   return "embryo";
        case PROCESS_STATE_RUNNABLE: return "ready";
        case PROCESS_STATE_RUNNING:  return "running";
        case PROCESS_STATE_SLEEPING: return "sleeping";
        case PROCESS_STATE_ZOMBIE:   return "zombie";
        default:                     return "unknown";
    }
}

/* A process is "kernel parented" when it is PID1, a kernel thread, or its
 * parent is pid 0 / a kernel task. These all report Parent=-1. */
static int procfs_parent_is_kernel(const process_t *p) {
    if (p->pid == 1) return 1;
    if (p->ppid == 0) return 1;
    if (!p->is_user) return 1;
    process_t *parent = process_find(p->ppid);
    if (parent && !parent->is_user) return 1;
    return 0;
}

/* Values are written as "..." strings with no escape support on the reader
 * side, so make them safe: no quotes, backslashes or control characters. */
static void procfs_sanitize(char *s) {
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') *s = '\'';
        else if ((unsigned char)*s < 0x20 || *s == 0x7f) *s = '?';
    }
}

static int procfs_exists_pid(uint32_t pid) {
    if (pid == 0 || pid >= MAX_PROCESSES) return 0;
    process_t *p = process_find(pid);
    return p && p->pid == pid && p->state != PROCESS_STATE_UNUSED;
}

int procfs_is_root(const char *rel_path) {
    if (!rel_path) return 0;
    while (*rel_path == '/') rel_path++;
    return *rel_path == 0;
}

int procfs_parse_pid(const char *rel_path, uint32_t *pid_out) {
    if (!rel_path || !pid_out) return -1;
    while (*rel_path == '/') rel_path++;

    if (rel_path[0] != 'p' || rel_path[1] != 'i' || rel_path[2] != 'd') return -1;
    const char *d = rel_path + 3;
    if (*d < '1' || *d > '9') return -1;          /* needs digits, no leading 0 */

    uint32_t v = 0;
    while (*d >= '0' && *d <= '9') {
        v = v * 10u + (uint32_t)(*d - '0');
        if (v >= MAX_PROCESSES) return -1;
        d++;
    }
    while (*d == '/') d++;                         /* tolerate trailing '/' */
    if (*d != 0) return -1;

    *pid_out = v;
    return 0;
}

char *procfs_snapshot(uint32_t pid, size_t *len_out) {
    if (!procfs_exists_pid(pid)) return NULL;
    process_t *p = process_find(pid);
    if (!p) return NULL;

    /* Same accounting as sys_pidinfo(): tracked ranges, in bytes. */
    uint64_t m_image = 0, m_heap = 0, m_mmap = 0, m_stack = 0;
    if (p->user_image_end > p->user_image_base)
        m_image = p->user_image_end - p->user_image_base;
    if (p->dl_info.version == DLINFO_VERSION &&
        p->user_interp_end > p->dl_info.interp_base)
        m_image += p->user_interp_end - p->dl_info.interp_base;
    if (p->user_heap_end > p->user_heap_base)
        m_heap = p->user_heap_end - p->user_heap_base;
    if (p->user_mmap_end > p->user_mmap_base)
        m_mmap = p->user_mmap_end - p->user_mmap_base;
    if (p->user_stack_top > p->user_stack_low)
        m_stack = p->user_stack_top - p->user_stack_low;
    uint64_t m_total = m_image + m_heap + m_mmap + m_stack;

    /* Copy what we print so the text is self-consistent even if the process
     * changes underneath us. */
    char name[PROCESS_NAME_MAX];
    char cwd[PROCESS_MAX_PATH];
    strncpy(name, p->name, sizeof(name) - 1);   name[sizeof(name) - 1] = 0;
    strncpy(cwd,  p->cwd,  sizeof(cwd)  - 1);   cwd[sizeof(cwd) - 1]   = 0;

    procfs_sanitize(name);
    procfs_sanitize(cwd);

    /* -1 = the kernel (PID1, kernel threads, kernel-parented tasks). */
    int parent = procfs_parent_is_kernel(p) ? PROCFS_KERNEL_PARENT : (int)p->ppid;

    process_t *leader = process_group_leader(p);
    uint32_t tgid    = p->group_leader ? p->tgid : p->pid;
    int      threads = 1 + (leader ? leader->thread_extra : 0);

    char *buf = (char *)kmalloc(PROCFS_SNAPSHOT_MAX);
    if (!buf) return NULL;

    snprintf(buf, PROCFS_SNAPSHOT_MAX,
        "[Process]\n"
        "Name=\"%s\"\n"
        "Pid=%u\n"
        "Parent=%d\n"
        "Tgid=%u\n"
        "Threads=%d\n"
        "Kernel=%s\n"
        "State=\"%s\"\n"
        "Cwd=\"%s\"\n"
        "\n"
        "[Identity]\n"
        "UID=%u\n"
        "GID=%u\n"
        "EUID=%u\n"
        "EGID=%u\n"
        "PGID=%u\n"
        "SID=%u\n"
        "\n"
        "[Scheduling]\n"
        "Priority=%d\n"
        "Nice=%d\n"
        "Cpu=%d\n"
        "ms=%llu\n"
        "\n"
        "[Memory]\n"
        "TotalKB=%llu\n"
        "ImageKB=%llu\n"
        "HeapKB=%llu\n"
        "MmapKB=%llu\n"
        "StackKB=%llu\n",
        name,
        (unsigned)p->pid,
        parent,
        (unsigned)tgid,
        threads,
        p->is_user ? "false" : "true",
        procfs_state_name(p->state),
        cwd,
        (unsigned)p->uid, (unsigned)p->gid,
        (unsigned)p->euid, (unsigned)p->egid,
        (unsigned)p->pgid, (unsigned)p->sid,
        p->priority, p->nice, p->cpu,
        (unsigned long long)ticks_to_ms(p->total_time),
        (unsigned long long)(m_total >> 10),
        (unsigned long long)(m_image >> 10),
        (unsigned long long)(m_heap  >> 10),
        (unsigned long long)(m_mmap  >> 10),
        (unsigned long long)(m_stack >> 10));

    if (len_out) *len_out = strlen(buf);
    return buf;
}

int procfs_stat(const char *rel_path, fs_file_info_t *info) {
    if (!rel_path || !info) return -1;
    memset(info, 0, sizeof(*info));

    if (procfs_is_root(rel_path)) {
        strncpy(info->name, "proc", sizeof(info->name) - 1);
        info->is_directory = 1;
        return 0;
    }

    uint32_t pid;
    if (procfs_parse_pid(rel_path, &pid) != 0) return -1;

    size_t len = 0;
    char *snap = procfs_snapshot(pid, &len);
    if (!snap) return -1;
    kfree(snap);

    snprintf(info->name, sizeof(info->name), "pid%u", (unsigned)pid);
    info->size = (uint32_t)len;
    info->is_directory = 0;
    return 0;
}

int procfs_list_dir_next(int *cookie, char *name_buf, size_t buf_size, int *is_dir) {
    if (!cookie || !name_buf || buf_size == 0) return -1;

    for (int i = (*cookie < 1 ? 1 : *cookie); i < MAX_PROCESSES; i++) {
        if (!procfs_exists_pid((uint32_t)i)) continue;
        snprintf(name_buf, buf_size, "pid%u", (unsigned)i);
        if (is_dir) *is_dir = 0;
        *cookie = i + 1;
        return 1;
    }
    *cookie = MAX_PROCESSES;
    return 0;
}
