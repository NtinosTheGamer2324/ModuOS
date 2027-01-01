#ifndef SYSCALL_NUMBERS_H
#define SYSCALL_NUMBERS_H
// This file can be included by both kernel and userspace programs
#define SYS_EXIT        0
#define SYS_FORK        1
#define SYS_READ        2
#define SYS_WRITE       3 
#define SYS_OPEN        4
#define SYS_CLOSE       5
#define SYS_WAIT        6
#define SYS_EXEC        7
#define SYS_WAITX       42 /* waitpid-like: (pid, status*, options) */
#define SYS_EXECVE      43 /* execve(path, argv, envp) */
#define SYS_PUTENV      44 /* putenv("KEY=VALUE") */
#define SYS_GETENV      45 /* getenv(key, buf, buflen) -> len or -errno */
#define SYS_ENVLIST     46 /* envlist(buf, buflen) -> bytes_written or -errno */
#define SYS_ENVLIST2    47 /* envlist2(offset_inout, buf, buflen) -> bytes_written or -errno */
#define SYS_UNSETENV    48 /* unsetenv(key) -> 0 or -errno */
#define SYS_PROCLIST    49 /* procs(buf, buflen) -> count or -errno */
#define SYS_PIDINFO     50 /* md64api_get_pid_info(pid, out, out_size) -> 0 or -errno */
#define SYS_GETPID      8
#define SYS_GETPPID     9
#define SYS_SLEEP       10
#define SYS_YIELD       11
/* SYS_MALLOC/FREE removed - handled by userland libc */
#define SYS_SBRK        14  /* Low-level heap expansion only */
#define SYS_KILL        15
#define SYS_TIME        16
#define SYS_CHDIR       17
#define SYS_GETCWD      18
#define SYS_STAT        19
#define SYS_MKDIR       20
#define SYS_RMDIR       21
#define SYS_UNLINK      22
#define SYS_LSEEK       23
#define SYS_WRITEFILE   24
#define SYS_INPUT       28 // DO NOT USE - Deprecated
#define SYS_SSTATS      29 /* SYS_SSTATS (29) removed — use $/dev/md64api/sysinfo via DevFS instead. */
#define SYS_SSTATS2     38 /* fill user buffer with md64api_sysinfo_data_u  This literrly does not live anywhere, useless shit. - Deprecated - Use MD64API aka $/dev/md64api/sysinfo */
// VFS formatting / mkfs
#define SYS_VFS_MKFS    36
#define SYS_VFS_GETPART 37 /* Deprecated - do not use - vDrive userland IO exists for a reason. */
#define SYS_VFS_MBRINIT 41 /* Deprecated - do not use - vDrive userland IO exists for a reason. */
/* User identity */
#define SYS_GETUID_OF_OTHER_PROCESS 32
#define SYS_GETUID      33
#define SYS_SETUID      34
#define SYS_SETUID_OF_OTHER_PROCESS 35
/* Graphics/VGA - REMOVED: ~~Use $/dev/graphics/video0 instead~~ use $/dev/mvc/mvi0 */
/* Virtual memory mapping (userland dynamic linker support) */
#define SYS_MMAP        39
#define SYS_MUNMAP      40
#define SYS_DEV_MMAP    51
/* Networking - REMOVED: ~~Use $/user/network/* (NetMan service) instead~~ - use the NETD (SHM) mailbox!!!!!! */
/* FS tracing (timing) */
#define SYS_FS_TRACE        55 /* arg1=0/1 set, returns previous state */
#define SYS_OPENDIR         56 /* opendir(path) -> dirfd */
#define SYS_READDIR         57 /* readdir(dirfd, namebuf, bufsz, is_dir*, size*) */
#define SYS_CLOSEDIR        58 /* closedir(dirfd) */
#define SYS_RENAME           59 /* rename(old, new) */

/* Userland USERFS nodes */
#define SYS_USERFS_REGISTER 64

/* Custom IPC / Device control operations (non-POSIX) */
#define SYS_INVOKE      71  /* invoke(fd, in_buf, in_size, out_buf, out_size) */

/* POSIX-ish shared memory. Not routed through fd.c/devfs: shm_open() hands
 * back a small kernel-local handle that is only meaningful as the `fd` arg
 * to mmap(..., MAP_SHARED, handle). See ipc/shm.h. */
#define SYS_SHM_OPEN    76  /* shm_open(name, oflags, mode, size) -> handle or -errno */
#define SYS_SHM_UNLINK  77  /* shm_unlink(name) -> 0 or -errno */

/* Filesystem mount/unmount */
#define SYS_MOUNT       65  /* mount(vdrive_id, partition_lba, fs_type) -> slot or -errno */
#define SYS_UNMOUNT     66  /* unmount(slot) -> 0 or -errno */
#define SYS_MOUNTS      67  /* mounts(buf, buflen) -> count or -errno */

/* Direct Drive I/O, no FS layer. Requires mdman permision (UID0)*/
#define SYS_VDRIVE_WRITE 96
#define SYS_VDRIVE_READ  97
#define SYS_VDRIVE_WRITE_SECTOR 98
#define SYS_VDRIVE_READ_SECTOR 99

/* Dynamic-linker hand-off: dlinfo(dlinfo_t *out) -> 0 or -errno. Only valid
 * for images started through PT_INTERP. See loader/dlinfo.h. */
#define SYS_DLINFO      100


/* POSIX fd operations */
#define SYS_DUP         68  /* dup(oldfd) -> newfd or -errno */
#define SYS_DUP2        69  /* dup2(oldfd, newfd) -> newfd or -errno */
#define SYS_PIPE        70  /* pipe(fds[2]) -> 0 or -errno */

/* POSIX process identity */
#define SYS_GETGID      72  /* getgid() -> gid */
#define SYS_SETGID      73  /* setgid(gid) -> 0 or -errno */
#define SYS_GETEUID     74  /* geteuid() -> euid */
#define SYS_GETEGID     75  /* getegid() -> egid */

/* GPU Core - REMOVED: ~~Use $/dev/graphics/video0 (DevFS) instead~~ USE MVC3 ($/mvc3/mvi0) aka JUST NodGL, If you are planning to make a window than owning the frame buffer use MDW */

/* POSIX Signals */
#define SYS_SIGNAL             87  /* signal(signum, handler) -> old_handler or -errno */
#define SYS_RAISE              88  /* raise(signum) -> 0 or -errno */
#define SYS_SIGACTION          89  /* sigaction(signum, act*, oldact*) -> 0 or -errno */

/* File Descriptor Injection (for TTY manager) */
#define SYS_FD_INJECT          90  /* fd_inject(pid, fd, src_fd) -> 0 or -errno (dup caller src_fd into target) */

/* POSIX Sessions and Process Groups */
#define SYS_SETSID             91  /* setsid() -> new SID or -errno */
#define SYS_SETPGID            92  /* setpgid(pid, pgid) -> 0 or -errno */
#define SYS_GETPGID            93  /* getpgid(pid) -> pgid or -errno */
#define SYS_GETSID             94  /* getsid(pid) -> sid or -errno */
#define SYS_FCNTL              95  /* fcntl(fd, cmd, arg) -> value or -errno */

/* ioctl commands for controlling terminal */
#define TIOCSCTTY              0x540E  /* Set controlling terminal */
#define TIOCNOTTY              0x5422  /* Give up controlling terminal */

/* Signal numbers (POSIX-compatible) */
#define SIGHUP     1   /* Hangup */
#define SIGINT     2   /* Interrupt (Ctrl+C) */
#define SIGQUIT    3   /* Quit */
#define SIGILL     4   /* Illegal instruction */
#define SIGTRAP    5   /* Trace trap */
#define SIGABRT    6   /* Abort */
#define SIGBUS     7   /* Bus error */
#define SIGFPE     8   /* Floating point exception */
#define SIGKILL    9   /* Kill (uncatchable) */
#define SIGUSR1    10  /* User-defined 1 */
#define SIGSEGV    11  /* Segmentation fault */
#define SIGUSR2    12  /* User-defined 2 */
#define SIGPIPE    13  /* Broken pipe */
#define SIGALRM    14  /* Alarm */
#define SIGTERM    15  /* Termination */
#define SIGCHLD    17  /* Child process status */
#define SIGCONT    18  /* Continue */
#define SIGSTOP    19  /* Stop (uncatchable) */
#define SIGTSTP    20  /* Terminal stop (Ctrl+Z) */

/* Signal handler types */
#define SIG_DFL    ((void (*)(int))0)  /* Default action */
#define SIG_IGN    ((void (*)(int))1)  /* Ignore signal */
#define SIG_ERR    ((void (*)(int))-1) /* Error return */
#define SYS_RT_SIGRETURN   25

/* Threads / SMP (see kernel/process/thread.c).
 * A thread is a schedulable entity that shares its creator's address space,
 * heap, mmap area and file descriptors. The thread id (tid) is a pid-table slot;
 * getpid() returns the thread-group id, gettid() the thread's own id. */
#define SYS_GETTID          110 /* gettid() -> tid */
#define SYS_THREAD_CREATE   111 /* (entry, user_sp, arg, tls_base) -> tid or -errno.
                                 * New thread starts at entry(arg) on user_sp (SysV
                                 * entry state: rsp+8 is 16-aligned, i.e. as after CALL). */
#define SYS_THREAD_EXIT     112 /* (retval) -> never returns */
#define SYS_THREAD_JOIN     113 /* (tid, int *retval_out) -> 0 or -errno; blocks */
#define SYS_THREAD_DETACH   114 /* (tid) -> 0 or -errno */
#define SYS_FUTEX           115 /* (uaddr, op, val, timeout_ms) -> 0 or -errno */
#define SYS_SET_TLS         116 /* (base) -> 0; sets this thread's FS base */
#define SYS_CAPGET          118 /* (pid, 0=self) -> capability bits */
#define SYS_CAPDROP         119 /* (keep_mask) -> 0 */
#define SYS_SETCRED         120 /* (uid, gid, caps) -> 0; needs CAP_SETUID */
#define SYS_SHM_ACCEPT      121 /* (name, shm_peer_t *) -> handle or -errno */
#define SYS_SHM_PEER        122 /* (conn_id, shm_peer_t *) -> 0 or -errno */
#define SYS_GETCPU          117 /* (unsigned *cpu, unsigned *ncpus) -> 0 */

#define SYS_CHMOD           123 /* (path, mode) -> 0 or -errno */
#define SYS_CHOWN           124 /* (path, uid, gid) -> 0; needs CAP_FS_OVERRIDE */
#define SYS_GETPERM         125 /* (path, uint32_t out[3] = mode,uid,gid) -> 0 */

#define FUTEX_WAIT 0  /* sleep if *uaddr == val; timeout_ms 0 = forever */
#define FUTEX_WAKE 1  /* wake every waiter on uaddr (val ignored) */

#endif