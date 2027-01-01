#ifndef MODUOS_FS_PROCFS_H
#define MODUOS_FS_PROCFS_H

/*
 * ProcFS - read-only view of the process table, mounted at $/proc.
 *
 *   $/proc            directory, one entry per live process
 *   $/proc/pid<N>     INI-style text file (readable with the config_file_t
 *                     Get*Value() helpers)
 *
 * Example ($/proc/pid1):
 *
 *   [Process]
 *   Name="init"
 *   Pid=1
 *   Parent=-1            (-1 = the kernel; used for PID1 and kernel threads)
 *   Tgid=1
 *   Threads=1
 *   Kernel=false
 *   State="sleeping"
 *   Cwd="/"
 *
 *   [Identity]           UID GID EUID EGID PGID SID
 *   [Scheduling]         Priority Nice Cpu ms (CPU time)
 *   [Memory]             TotalKB ImageKB HeapKB MmapKB StackKB
 *
 * Strings are double-quoted (quotes/backslashes/control chars are replaced),
 * ints are bare (Parent is a plain pid number, or -1 for the kernel), bools are true/false.
 *
 * A file's contents are a snapshot taken at open() time, so a reader always
 * sees one consistent set of values and lseek() works normally.
 */

#include <stdint.h>
#include <stddef.h>
#include "moduos/fs/fs.h"

/* Value of Parent when the parent is the kernel itself. */
#define PROCFS_KERNEL_PARENT (-1)

/* 1 if rel_path ("/" or "") names the $/proc directory itself. */
int procfs_is_root(const char *rel_path);

/* Parse "/pid12" or "pid12" -> 12. Returns 0 on success, -1 if the name is
 * not a well-formed pid<N> (N in 1..MAX_PROCESSES-1, no leading zeros). */
int procfs_parse_pid(const char *rel_path, uint32_t *pid_out);

/* Render pid into a freshly kmalloc'd, NUL-terminated buffer. The caller owns
 * it (kfree). *len_out receives the text length (without the NUL). Returns
 * NULL if the process does not exist or memory is short. */
char *procfs_snapshot(uint32_t pid, size_t *len_out);

/* stat() for "/" and "/pid<N>". Returns 0, or -1 if it does not exist. */
int procfs_stat(const char *rel_path, fs_file_info_t *info);

/* Directory iteration. *cookie starts at 0. Returns 1 and fills name_buf
 * (is_dir is always 0: entries are files), 0 at the end. */
int procfs_list_dir_next(int *cookie, char *name_buf, size_t buf_size, int *is_dir);

#endif /* MODUOS_FS_PROCFS_H */
