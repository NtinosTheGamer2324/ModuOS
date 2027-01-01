#include "moduos/kernel/syscall/syscall.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/fs/mkfs.h"
#include "moduos/fs/part.h"
#include "moduos/drivers/Drive/vDrive.h"
#include "moduos/fs/devfs.h"
#include "moduos/fs/userfs_user_api.h"
#include "moduos/fs/userfs.h"
#include "moduos/fs/procfs.h"
#include "moduos/kernel/syscall/userfs_user.h"
#include "moduos/kernel/syscall/syscall_numbers.h"
#include "moduos/kernel/tty/tty.h"
#include "moduos/kernel/md64api.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/user_identity.h"
#include "moduos/fs/userfs.h"
#include "moduos/kernel/memory/memory.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/memory/phys.h"
#include "moduos/kernel/interrupts/idt.h"
#include "moduos/drivers/graphics/VGA.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/debug.h"
#include "moduos/kernel/macros.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/md64api_user.h"
#include "moduos/kernel/md64api_pidinfo_user.h"
#include "moduos/kernel/process/proclist_user.h"
#include "moduos/fs/fs.h"
#include "moduos/fs/fd.h"
#include "moduos/fs/path.h"
#include "moduos/fs/path_norm.h"
#include "moduos/kernel/exec.h"
#include "moduos/kernel/syscall/execve_impl.h"
#include "moduos/drivers/input/input.h"
#include "moduos/kernel/memory/usercopy.h"
#include "moduos/kernel/errno.h"
#include "moduos/arch/AMD64/syscall/syscall64.h"
#include "moduos/arch/AMD64/interrupts/timer.h"
#include "moduos/kernel/ipc/shm.h"
#include "moduos/kernel/security/cap.h"
static int sys_chmod(const char *path, unsigned int new_mode);
static int sys_chown(const char *path, unsigned int new_uid, unsigned int new_gid);
static int sys_getperm(const char *path, void *out);

/* Threads / SMP (process/thread.c) */
extern long sys_thread_create(uint64_t entry, uint64_t user_sp, uint64_t arg, uint64_t tls_base);
extern int  sys_thread_exit(int retval);
extern long sys_thread_join(uint32_t tid, int *retval_out);
extern long sys_thread_detach(uint32_t tid);
extern long sys_futex(uint64_t uaddr, int op, uint32_t val, uint64_t timeout_ms);
extern long sys_set_tls(uint64_t base);
extern long sys_gettid(void);
extern long sys_getcpu(unsigned *ucpu, unsigned *uncpu);
extern void thread_begin_group_exit(process_t *self, int status);
extern void thread_exit_nonleader(process_t *p, int retval) __attribute__((noreturn));

/* Serializes mm bookkeeping (heap / mmap bump pointers, page-table edits done
 * on behalf of the process) between threads of one process running on
 * different CPUs. Not held across anything that can sleep. */
static spinlock_t g_mm_lock;

/* Forward declarations */
uint64_t sys_signal(int sig, uint64_t handler);
int sys_raise(int sig);
int sys_sigaction(int sig, const signal_action_t *user_action,
                  signal_action_t *user_old_action);
uint64_t sys_rt_sigreturn(void);
int sys_fd_inject(uint32_t pid, int fd, void *arg);
int sys_getenv(const char *user_key, char *user_buf, size_t buflen);

/* Helper: Copy string from userspace to kernel buffer */
static int copy_string_from_user(const char *user_str, char *kernel_buf, size_t max_len) {
    int rc = usercopy_string_from_user(kernel_buf, user_str, max_len);
    if (rc != 0) return -1;

    /* Strip trailing whitespace/newlines (common when userland passes raw tokens) */
    size_t n = strlen(kernel_buf);
    while (n > 0) {
        char c = kernel_buf[n - 1];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            kernel_buf[n - 1] = 0;
            n--;
        } else {
            break;
        }
    }

    return 0;
}

extern void syscall_entry(void);

volatile uint64_t g_last_syscall_num = 0;
volatile uint64_t g_last_syscall_args[6] = {0,0,0,0,0,0};
volatile uint64_t g_syscall_entry_rbp = 0;

/*
 * Frame pointer of the innermost syscall on this CPU.  syscall64_entry
 * stores it in cpu_local->syscall_rbp (GS+72); the global is only a
 * fallback for early entry paths that run before per-CPU state exists.
 */
uint64_t syscall_get_entry_rbp(void) {
    cpu_local_t *pcpu = cpu_local_get();
    if (pcpu && pcpu->syscall_rbp)
        return pcpu->syscall_rbp;
    return g_syscall_entry_rbp;
}

static int sys_vfs_mkfs(const vfs_mkfs_req_t *user_req);
static int sys_vfs_getpart(const vfs_part_req_t *user_req, vfs_part_info_t *user_out);
static int sys_vfs_mbrinit(const vfs_mbrinit_req_t *user_req);
static int sys_pidinfo(uint32_t pid, md64api_pid_info_u *out, size_t out_size);
static int sys_proclist(md_proclist_entry_u *out, size_t out_bytes);
static int sys_mount(int vdrive_id, uint32_t partition_lba, int fs_type);
static int sys_unmount(int slot);
static int sys_mounts(fs_mount_info_t *user_buf, size_t max_entries);

void syscall_init(void) {
    COM_LOG_INFO(COM1_PORT, "Initializing system calls");

    /* AMD64 SYSCALL/SYSRET (faster ~3-10x than INT 0x80) */
    amd64_syscall_init();
    idt_set_entry(0x80, syscall_entry, 0xEF);

    fd_init();
    COM_LOG_OK(COM1_PORT, "System calls initialized (SYSCALL/SYSRET) plus 0x80");
}

static int sys_shm_accept(const char *user_name, shm_peer_t *user_out);
static int sys_shm_peer(uint64_t conn_id, shm_peer_t *user_out);

/* Credentials are per process: keep every thread of the group in step. */
static void cred_for_group(process_t *p, int ids, uint32_t uid, uint32_t gid,
                           uint64_t caps) {
    process_t *leader = process_group_leader(p);
    for (uint32_t i = 1; i < MAX_PROCESSES; i++) {
        process_t *t = process_get_by_pid(i);
        if (!t || process_group_leader(t) != leader) continue;
        if (ids) {
            t->uid = t->euid = t->suid = uid;
            t->gid = t->egid = t->sgid = gid;
        }
        t->caps = caps;
    }
}

static void cred_apply(process_t *p, uint32_t uid, uint32_t gid, uint64_t caps) {
    cred_for_group(p, 1, uid, gid, caps);
}

static void cred_apply_caps(process_t *p, uint64_t caps) {
    cred_for_group(p, 0, 0, 0, caps);
}

/* Forward declaration — defined in signals_new.c */
extern void check_signals(void);

uint64_t syscall_handler(uint64_t syscall_num, uint64_t arg1, uint64_t arg2,
                         uint64_t arg3, uint64_t arg4, uint64_t arg5,
                         uint64_t arg6) {
    g_last_syscall_num = syscall_num;
    g_last_syscall_args[0] = arg1;
    g_last_syscall_args[1] = arg2;
    g_last_syscall_args[2] = arg3;
    g_last_syscall_args[3] = arg4;
    g_last_syscall_args[4] = arg5;
    g_last_syscall_args[5] = arg6;
    
    // DEBUG: Check PID 2 before each syscall from PID 4
    extern process_t *process_get_by_pid(uint32_t);
    process_t *cur = process_get_current();
    if (cur && cur->pid == 4) {
        process_t *pid2 = process_get_by_pid(2);
        if (pid2 && pid2->page_table == 0) {
            com_write_string(COM1_PORT, "[SYSCALL] PID 2 corrupted BEFORE syscall ");
            char sbuf[16];
            itoa((int)syscall_num, sbuf, 10);
            com_write_string(COM1_PORT, sbuf);
            com_write_string(COM1_PORT, " from PID 4\n");
            for(;;) __asm__("hlt");
        }
    }
    /* Deliver any pending signals from the previous syscall or IRQ before
     * dispatching the new syscall.  This is the earliest safe point where
     * we have a valid kernel stack and can call do_exit() if needed. */
    if (syscall_num != SYS_EXIT)
        check_signals();

    char buf[32];
    switch (syscall_num) {
        case SYS_EXIT:    
            // com_printf(COM1_PORT, "[EXIT] PID %d exiting with status %d\n", current->pid, (int)arg1);
            return sys_exit((int)arg1);
        case SYS_FORK:    return sys_fork();
        case SYS_GETTID:         return (uint64_t)sys_gettid();
        case SYS_THREAD_CREATE:  return (uint64_t)sys_thread_create(arg1, arg2, arg3, arg4);
        case SYS_THREAD_EXIT:    return (uint64_t)(int64_t)sys_thread_exit((int)arg1);
        case SYS_THREAD_JOIN:    return (uint64_t)sys_thread_join((uint32_t)arg1, (int*)arg2);
        case SYS_THREAD_DETACH:  return (uint64_t)sys_thread_detach((uint32_t)arg1);
        case SYS_FUTEX:          return (uint64_t)sys_futex(arg1, (int)arg2, (uint32_t)arg3, arg4);
        case SYS_SET_TLS:        return (uint64_t)sys_set_tls(arg1);
        case SYS_GETCPU:         return (uint64_t)sys_getcpu((unsigned*)arg1, (unsigned*)arg2);
        case SYS_READ:    return sys_read((int)arg1, (void*)arg2, (size_t)arg3);
        case SYS_WRITEFILE: return sys_writefile((int)arg1, (const char*)arg2, (size_t)arg3);
        case SYS_WRITE:   return sys_write((const char*)arg1);
        case SYS_OPEN:    return sys_open((const char*)arg1, (int)arg2, (int)arg3);
        case SYS_CLOSE:   return sys_close((int)arg1);
        case SYS_WAIT:    return sys_wait((int*)arg1);
        case SYS_GETPID:  return sys_getpid();
        case SYS_SETSID:  return tty_sys_setsid();
        case SYS_SETPGID: return tty_sys_setpgid((int)arg1, (int)arg2);
        case SYS_GETPGID: return tty_sys_getpgid((int)arg1);
        case SYS_GETSID:  return tty_sys_getsid((int)arg1);
        case SYS_GETPPID: return sys_getppid();
        case SYS_GETUID: {
            process_t *p = process_get_current();
            return (long)p->uid;
        }

        case SYS_GETUID_OF_OTHER_PROCESS: {
            process_t *target = process_get_by_pid((uint32_t)arg1);
            if (!capable(CAP_SETUID)) return (uint64_t)-(int64_t)EPERM;
            if (!target) return (uint64_t)-(int64_t)EINVAL;
            return (long)target->uid;
        }

        case SYS_SETUID: {
            process_t *p = process_get_current();
            if (!p) return (uint64_t)-(int64_t)EPERM;
            uint32_t want = (uint32_t)arg1;
            if (uid_is_kernel(want)) return (uint64_t)-(int64_t)EPERM;
            if (capable(CAP_SETUID)) {
                /* Becoming a normal user gives up every capability. Use
                 * SYS_SETCRED to keep a subset. */
                cred_apply(p, want, p->gid, want ? 0 : p->caps);
                return 0;
            }
            /* Unprivileged: may only toggle euid between real and saved. */
            if (want != p->uid && want != p->suid)
                return (uint64_t)-(int64_t)EPERM;
            p->euid = want;
            return 0;
        }

        case SYS_SETUID_OF_OTHER_PROCESS: {
            process_t *self = process_get_current();
            process_t *target = process_get_by_pid((uint32_t)arg1);
            if (!self || !capable(CAP_SETUID)) return (uint64_t)-(int64_t)EPERM;
            if (!target) return (uint64_t)-(int64_t)EINVAL;
            if ((uint32_t)arg2 == KERNEL_UID) return (uint64_t)-(int64_t)EPERM;
            /* Never touch a process more privileged than the caller. */
            if (target->caps & ~self->caps) return (uint64_t)-(int64_t)EPERM;
            cred_apply(target, (uint32_t)arg2, target->gid,
                       (uint32_t)arg2 ? 0 : target->caps);
            return 0;
        }

        case SYS_SETCRED: { /* (uid, gid, caps) */
            process_t *p = process_get_current();
            if (!p || !capable(CAP_SETUID)) return (uint64_t)-(int64_t)EPERM;
            if (uid_is_kernel((uint32_t)arg1)) return (uint64_t)-(int64_t)EPERM;
            if (arg3 & ~p->caps) return (uint64_t)-(int64_t)EPERM;
            cred_apply(p, (uint32_t)arg1, (uint32_t)arg2, arg3);
            return 0;
        }

        case SYS_CAPGET: { /* (pid, 0 = self) */
            process_t *self = process_get_current();
            if (!self) return (uint64_t)-(int64_t)EPERM;
            if (arg1 == 0 || (uint32_t)arg1 == self->pid) return self->caps;
            if (!capable(CAP_SETUID)) return (uint64_t)-(int64_t)EPERM;
            process_t *target = process_get_by_pid((uint32_t)arg1);
            return target ? target->caps : (uint64_t)-(int64_t)EINVAL;
        }

        case SYS_CAPDROP: { /* (keep_mask): can only remove */
            process_t *p = process_get_current();
            if (!p) return (uint64_t)-(int64_t)EPERM;
            cred_apply_caps(p, p->caps & arg1);
            return 0;
        }

        case SYS_SHM_ACCEPT:
            return (uint64_t)(int64_t)sys_shm_accept((const char*)arg1, (shm_peer_t*)arg2);
        case SYS_SHM_PEER:
            return (uint64_t)(int64_t)sys_shm_peer(arg1, (shm_peer_t*)arg2);

        case SYS_SLEEP:   return sys_sleep((unsigned int)arg1);
        case SYS_YIELD:   sys_yield(); return 0;
        case SYS_SBRK:    return (uint64_t)sys_sbrk((intptr_t)arg1);
        case SYS_KILL:    return sys_kill((int)arg1, (int)arg2);
        case SYS_SIGNAL:  return sys_signal((int)arg1, (uint64_t)arg2);
        case SYS_SIGACTION:
            return (uint64_t)sys_sigaction((int)arg1,
                (const signal_action_t *)(uintptr_t)arg2,
                (signal_action_t *)(uintptr_t)arg3);
        case SYS_RT_SIGRETURN: return sys_rt_sigreturn();
        case SYS_RAISE:   return sys_raise((int)arg1);
        case SYS_FD_INJECT: return sys_fd_inject((uint32_t)arg1, (int)arg2, (void*)arg3);
        case SYS_TIME:    return sys_time();
        case SYS_EXEC:    return sys_exec((const char*)arg1);
        case SYS_EXECVE:  
            // com_printf(COM1_PORT, "[SYSCALL] PID %d calling SYS_EXECVE path=%s\n", current->pid, (const char*)arg1);
            return sys_execve_impl((const char*)arg1, (char *const*)arg2, (char *const*)arg3);
        case SYS_CHDIR:   return sys_chdir((const char*)arg1);
        case SYS_GETCWD:  return (uint64_t)sys_getcwd((char*)arg1, (size_t)arg2);
        case SYS_STAT:    return sys_stat((const char*)arg1, (void*)arg2, (size_t)arg3);
        case SYS_LSEEK:   return (uint64_t)sys_lseek((int)arg1, (off_t)arg2, (int)arg3);
        case SYS_MKDIR:   return sys_mkdir((const char*)arg1);
        case SYS_RMDIR:   return sys_rmdir((const char*)arg1);
        case SYS_UNLINK:  return sys_unlink((const char*)arg1);
        case SYS_RENAME:  return sys_rename((const char*)arg1, (const char*)arg2);
        case SYS_OPENDIR: return sys_opendir((const char*)arg1);
        case SYS_CHMOD:   return sys_chmod((const char*)arg1, (uint32_t)arg2);
        case SYS_CHOWN:   return sys_chown((const char*)arg1, (uint32_t)arg2, (uint32_t)arg3);
        case SYS_GETPERM: return sys_getperm((const char*)arg1, (void*)arg2);
        case SYS_READDIR: return sys_readdir((int)arg1, (char*)arg2, (size_t)arg3, (int*)arg4, (uint32_t*)arg5);
        case SYS_CLOSEDIR: return sys_closedir((int)arg1);
        case SYS_FCNTL:   return sys_fcntl((int)arg1, (int)arg2, (void*)arg3);
        /* SYS_INPUT  (28) removed - use $/dev/input/kbd0 or $/dev/input/event0 idk.*/
        /* SYS_SSTATS (29) removed - use $/dev/md64api/sysinfo via DevFS instead. */

        case SYS_MMAP:
            return (uint64_t)sys_mmap((void*)arg1, (size_t)arg2, (int)arg3, (int)arg4, (int)arg5);
        case SYS_MUNMAP:
            return (uint64_t)sys_munmap((void*)arg1, (size_t)arg2);
        case SYS_DLINFO:
            return (uint64_t)(int64_t)sys_dlinfo((void*)arg1);
        case SYS_SHM_OPEN:
            return (uint64_t)(int64_t)sys_shm_open((const char*)arg1, (int)arg2,
                                                    (uint32_t)arg3, (uint64_t)arg4);
        case SYS_SHM_UNLINK:
            return (uint64_t)(int64_t)sys_shm_unlink((const char*)arg1);
        case SYS_VFS_MKFS:
            return (uint64_t)sys_vfs_mkfs((const vfs_mkfs_req_t*)arg1);
        case SYS_VFS_GETPART:
            return (uint64_t)sys_vfs_getpart((const vfs_part_req_t*)arg1, (vfs_part_info_t*)arg2);
        case SYS_VFS_MBRINIT:
            /* DEPRECATED MAN. */
            return -1;
        case SYS_USERFS_REGISTER:
            return (uint64_t)sys_userfs_register((const userfs_user_node_t*)arg1);
        case SYS_INVOKE:
        {
            int fd               = (int)arg1;
            const void *in_buf   = (const void*)arg2;
            size_t in_size       = (size_t)arg3;
            void *out_buf        = (void*)arg4;
            size_t out_size      = (size_t)arg5;

            /* Basic parameter validation */
            if (in_size > 0 && in_buf == NULL) 
                return (uint64_t)(int64_t)-EINVAL;
            if (out_size > 0 && out_buf == NULL) 
                return (uint64_t)(int64_t)-EINVAL;

            /* Reasonable size limit to prevent DoS */
            if (in_size > 0x400000 || out_size > 0x400000) {   // 4 MiB max
                return (uint64_t)(int64_t)-EINVAL;
            }

            return (uint64_t) fd_invoke(fd, in_buf, in_size, out_buf, out_size);
        }
        case SYS_PROCLIST:
            return -ENOSYS;
            // return (uint64_t)sys_proclist((md_proclist_entry_u*)arg1, (size_t)arg2);
        case SYS_PIDINFO:
            return -ENOSYS;
            // return (uint64_t)sys_pidinfo((uint32_t)arg1, (md64api_pid_info_u*)arg2, (size_t)arg3);
        case SYS_MOUNT:
            return (uint64_t)sys_mount((int)arg1, (uint32_t)arg2, (int)arg3);
        case SYS_UNMOUNT:
            return (uint64_t)sys_unmount((int)arg1);
        case SYS_MOUNTS:
            return (uint64_t)sys_mounts((fs_mount_info_t*)arg1, (size_t)arg2);

        case SYS_DUP: {
            extern int fd_dup(int);
            return (uint64_t)fd_dup((int)arg1);
        }

        case SYS_DUP2: {
            extern int fd_dup2(int, int);
            return (uint64_t)fd_dup2((int)arg1, (int)arg2);
        }

        case SYS_PIPE: {
            extern int fd_pipe(int[2]);
            int k_fds[2] = {-1, -1};
            int rc = fd_pipe(k_fds);
            if (rc == 0 && arg1)
                usercopy_to_user((void*)arg1, k_fds, sizeof(k_fds));
            return (uint64_t)(int64_t)rc;
        }

        case SYS_GETGID: {
            process_t *p = process_get_current();
            return p ? p->gid : 0;
        }

        case SYS_SETGID: {
            process_t *p = process_get_current();
            if (!p) return (uint64_t)-(int64_t)EPERM;
            uint32_t want = (uint32_t)arg1;
            if (capable(CAP_SETUID)) {
                cred_apply(p, p->uid, want, p->caps);
                return 0;
            }
            if (want != p->gid && want != p->sgid)
                return (uint64_t)-(int64_t)EPERM;
            p->egid = want;
            return 0;
        }

        case SYS_GETEUID: {
            process_t *p = process_get_current();
            return p ? p->euid : 0;
        }

        case SYS_GETEGID: {
            process_t *p = process_get_current();
            return p ? p->egid : 0;
        }

        case SYS_WAITX: {
            extern int do_waitpid_full(int32_t, int *, int, void *);
            int wstatus = 0;
            pid_t r = do_waitpid_full((int32_t)arg1, &wstatus, (int)arg3,
                                       arg2 ? (void*)arg2 : NULL);
            /* usercopy was already done inside do_waitpid_full — do NOT copy again */
            return (uint64_t)(int64_t)r;
        }
        case 44: {// SYS_PUTENV
            // For now, just return success so the init process doesn't abort
            return 0;
        }
        case SYS_GETENV:
            return (uint64_t)(int64_t)sys_getenv((const char*)arg1,
                                                  (char*)arg2,
                                                  (size_t)arg3);

        case SYS_DEV_MMAP: {
            /*
             * offset is now a real 6th syscall argument (arg6), passed by
             * both entry stubs on the stack and forwarded through
             * syscall_handler like arg1..arg5. See syscall64_entry.asm /
             * syscall_entry.asm for how it is loaded.
             */
            void *va = fd_mmap((int)arg1,       /* fd     */
                               (void*)arg2,     /* hint   */
                               (size_t)arg3,    /* length */
                               (int)arg4,       /* prot   */
                               (int)arg5,       /* flags  */
                               arg6);           /* offset */
            return (uint64_t)(uintptr_t)va;
        }

        //these can brick your filesystem.
        case SYS_VDRIVE_WRITE: {
            process_t *proc = process_get_current();
        
            if (proc && capable(CAP_RAWDISK)) {
                uint8_t  vdrive_id = (uint8_t)(uintptr_t)arg1;
                uint64_t lba       = (uint64_t)(uintptr_t)arg2;
                uint32_t count     = (uint32_t)(uintptr_t)arg3;
                size_t   buf_size  = (size_t)count * 512;
            
                void *kbuf = kmalloc(buf_size);
                if (!kbuf) return -ENOMEM;
            
                if (usercopy_from_user(kbuf, (const void *)(uintptr_t)arg4, buf_size) != 0) {
                    kfree(kbuf);
                    return -EFAULT;
                }
            
                int ret = vdrive_write(vdrive_id, lba, count, kbuf);
                kfree(kbuf);
                return ret;
            } else {
                return -EPERM;
            }
        }

        case SYS_VDRIVE_WRITE_SECTOR: {
            process_t *proc = process_get_current();
            if (proc && capable(CAP_RAWDISK)) {
                uint8_t  vdrive_id = (uint8_t)(uintptr_t)arg1;
                uint64_t lba       = (uint64_t)(uintptr_t)arg2;
            
                void *kbuf = kmalloc(512);
                if (!kbuf) return -ENOMEM;
            
                if (usercopy_from_user(kbuf, (const void *)(uintptr_t)arg3, 512) != 0) {
                    kfree(kbuf);
                    return -EFAULT;
                }
            
                int ret = vdrive_write_sector(vdrive_id, lba, kbuf);
                kfree(kbuf);
                return ret;
            } else {
                return -EPERM;
            }
        }

        case SYS_VDRIVE_READ: {
            process_t *proc = process_get_current();
        
            if (proc && capable(CAP_RAWDISK)) {
                uint8_t  vdrive_id = (uint8_t)(uintptr_t)arg1;
                uint64_t lba       = (uint64_t)(uintptr_t)arg2;
                uint32_t count     = (uint32_t)(uintptr_t)arg3;
                size_t   buf_size  = (size_t)count * 512;
            
                void *kbuf = kmalloc(buf_size);
                if (!kbuf) return -ENOMEM;
            
                int ret = vdrive_read(vdrive_id, lba, count, kbuf);
                if (ret == 0) {
                    if (usercopy_to_user((void *)(uintptr_t)arg4, kbuf, buf_size) != 0) {
                        ret = -EFAULT;
                    }
                }
            
                kfree(kbuf);
                return ret;
            } else {
                return -EPERM;
            }
        }

        case SYS_VDRIVE_READ_SECTOR: {
            process_t *proc = process_get_current();
            if (proc && capable(CAP_RAWDISK)) {
                uint8_t  vdrive_id = (uint8_t)(uintptr_t)arg1;
                uint64_t lba       = (uint64_t)(uintptr_t)arg2;
            
                void *kbuf = kmalloc(512);
                if (!kbuf) return -ENOMEM;
            
                int ret = vdrive_read_sector(vdrive_id, lba, kbuf);
                if (ret == 0) {
                    if (usercopy_to_user((void *)(uintptr_t)arg3, kbuf, 512) != 0) {
                        ret = -EFAULT;
                    }
                }
            
                kfree(kbuf);
                return ret;
            } else {
                return -EPERM;
            }
        }

        default:
            if (kernel_debug_is_med()) {
                com_write_string(COM1_PORT, "[SYSCALL] Unknown syscall: ");
                itoa(syscall_num, buf, 10);
                com_write_string(COM1_PORT, buf);
                com_write_string(COM1_PORT, "\n");
            }
            return (uint64_t)(-(int64_t)ENOSYS);
    }
    
    // NOTE: Code never reaches here - all cases return directly
}

/* ============================================================
   SYSTEM CALL IMPLEMENTATIONS
   ============================================================ */

int sys_exit(int status) {
    process_t* proc = process_get_current();
    if (proc && (proc->group_leader || proc->thread_extra > 0)) {
        /* exit() in a threaded process ends the whole thread group. The
         * final teardown (fds, userfs, tty, address space) is done once by the
         * last thread out, so skip the early per-pid cleanup below. */
        thread_begin_group_exit(proc, status);
        if (proc->group_leader)
            thread_exit_nonleader(proc, status);
        do_exit(status);
    }
    if (proc) {
        /* Clean up userfs nodes by PID — reliable regardless of owner_id.
         * The old owner_id-based path (user_identity_get → "root") only matched
         * nodes registered with owner_id="root", silently missing any node
         * registered with a different name (e.g. "netctl", "calc", etc.),
         * leaving dangling nodes backed by a dead process. */
        userfs_pid_exited(proc->pid);
        fd_close_all(proc->pid);
        tty_proc_exit(proc);
        com_write_string(COM1_PORT, "[SYS_EXIT] pid=");
        char pbuf[12];
        itoa((int)proc->pid, pbuf, 10);
        com_write_string(COM1_PORT, pbuf);
        com_write_string(COM1_PORT, " status=");
        char sbuf[16];
        itoa(status, sbuf, 10);
        com_write_string(COM1_PORT, sbuf);
        com_write_string(COM1_PORT, "\n");
    }

    // Use new POSIX-compliant exit
    do_exit(status);
}

int sys_fork(void) {
    // sys_fork_impl() copies the kernel stack and resumes the child at
    // syscall_entry_return with rax=0 — the correct POSIX fork() semantics.
    extern int sys_fork_impl(void);
    return sys_fork_impl();
}

ssize_t sys_read(int fd, void *buf, size_t count) {
    if (!buf) return -1;
    if (count == 0) return 0;

    /* Read into a kernel buffer, then copy_to_user.
     * This prevents drivers/filesystems from accidentally treating user pointers as kernel pointers.
     */
    size_t tmp_sz = (count > 4096) ? 4096 : count;
    char tmp[4096];

    ssize_t result;
    if (fd == STDIN_FILENO && tty_is_ready() && fd_is_tty_routed(fd)) {
        /* stdin is the caller's controlling TTY (line discipline) unless it
         * has been redirected to a pipe or file. */
        result = tty_proc_read(process_get_current(), tmp, tmp_sz);
    } else {
        result = fd_read(fd, tmp, tmp_sz);
    }
    if (result > 0) {
        if (usercopy_to_user(buf, tmp, (size_t)result) != 0) return -1;
    }
    
    // DEBUG
    if (kernel_debug_is_on()) {
        com_write_string(COM1_PORT, "[SYS_READ] fd=");
        char dbuf[32];
        itoa(fd, dbuf, 10);
        com_write_string(COM1_PORT, dbuf);
        com_write_string(COM1_PORT, " count=");
        itoa(count, dbuf, 10);
        com_write_string(COM1_PORT, dbuf);
        com_write_string(COM1_PORT, " result=");
        itoa(result, dbuf, 10);
        com_write_string(COM1_PORT, dbuf);
        com_write_string(COM1_PORT, "\n");
    }
    
    return result;
}


static void safe_strcpy(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) src = "";
    size_t i = 0;
    for (; i + 1 < dst_sz && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}


ssize_t sys_writefile(int fd, const char *user_buf, size_t count) {
    if (!user_buf) return -1;

    // Write to console: still copy from user, but chunk it.
    // Write to files: MUST use kmalloc() buffer (DMA-safe) and chunked copyin.
    const size_t CHUNK = 4096;
    char *kbuf = (char*)kmalloc(CHUNK);
    if (!kbuf) return -1;

    size_t total = 0;
    while (total < count) {
        size_t n = count - total;
        if (n > CHUNK) n = CHUNK;

        if (n && usercopy_from_user(kbuf, user_buf + total, n) != 0) {
            kfree(kbuf);
            return -1;
        }

        if ((fd == STDOUT_FILENO || fd == STDERR_FILENO) && fd_is_tty_routed(fd)) {
            if (tty_is_ready()) {
                ssize_t tw = tty_proc_write(process_get_current(), kbuf, n);
                if (tw < 0) { kfree(kbuf); return tw; }
                total += (size_t)tw;
                if ((size_t)tw < n) break;
                continue;
            }
            VGA_WriteN(kbuf, n);
            com_write_string(COM3_PORT, kbuf);
            total += n;
            continue;
        }

        ssize_t wr = fd_write(fd, kbuf, n);
        if (wr < 0) {
            kfree(kbuf);
            return wr;
        }
        if ((size_t)wr == 0) break;
        total += (size_t)wr;
        if ((size_t)wr < n) break;
    }

    kfree(kbuf);
    return (ssize_t)total;
}

int sys_write(const char *str) {
    if (!str) {
        if (kernel_debug_is_med()) {
            com_write_string(COM1_PORT, "[SYS_WRITE] NULL pointer!\n");
        }
        return -1;
    }

    /* LEGACY SYSCALL: sys_write(str) is deprecated!
     * New code should use: write(fd, buf, count) via fd_write()
     * This legacy path writes to stdout (FD 1) for backwards compatibility.
     */
    
    char tmp[512];
    if (usercopy_string_from_user(tmp, str, sizeof(tmp)) != 0) return -1;
    
    size_t len = strlen(tmp);
    
    /* Write to stdout (FD 1) using proper FD routing.
     * This will route to $/dev/console, $/dev/graphics/video0, or $/user/ttyman/tty1/stdin
     * depending on what the process has FD 1 pointed to. */
    ssize_t written = fd_write(1, tmp, len);
    
    return (written >= 0) ? 0 : -1;
}

int sys_exec(const char *str) {
    if (!str) return -1;
    
    /* Copy command from userspace */
    char kernel_cmd[256];
    if (copy_string_from_user(str, kernel_cmd, sizeof(kernel_cmd)) != 0) {
        return -1;
    }
    
    exec(kernel_cmd);
    return 0;
}

int sys_open(const char *pathname, int flags, int mode) {
    if (!pathname) return -1;

    process_t *proc = process_get_current();
    if (!proc) return -1;

    char kpathname[256];
    if (copy_string_from_user(pathname, kpathname, sizeof(kpathname)) != 0) {
        com_write_string(0x3F8, "[SYS_OPEN] bad user pointer, returning -1\n");  
        return -1;
    }

    /* Resolve relative paths against process CWD (supports both / and $/ namespaces) */
    char full_path[256];
    const char *p = kpathname;
    if (!(p[0] == '/' || (p[0] == '$' && p[1] == '/'))) {
        const char *cwd = (proc->cwd[0] ? proc->cwd : "/");
        strncpy(full_path, cwd, sizeof(full_path) - 1);
        full_path[sizeof(full_path) - 1] = 0;
        size_t len = strlen(full_path);
        if (len == 0 || full_path[len - 1] != '/') {
            strncat(full_path, "/", sizeof(full_path) - strlen(full_path) - 1);
        }
        strncat(full_path, p, sizeof(full_path) - strlen(full_path) - 1);
        p = full_path;
    }

    char norm[256];
    strncpy(norm, p, sizeof(norm) - 1);
    norm[sizeof(norm) - 1] = 0;
    path_normalize_inplace(norm);

    fs_path_resolved_t r;
    if (fs_resolve_path(proc, norm, &r) != 0) return -1;

    /* DEVFS: allow opening $/dev/<node> as character device */
    if (r.route == FS_ROUTE_DEVVFS) {
        if (r.devvfs_kind != 2) return -1;
        const char *node = r.rel_path;
        while (*node == '/') node++;
        if (!*node) return -1;

        return fd_open_devfs(node, flags);
    }

    if (r.route == FS_ROUTE_USERLAND) {
        const char *node = r.rel_path;
        while (*node == '/') node++;
        if (!*node) return -1;

        return fd_open_userfs(node, flags);
    }

    /* PROCFS: $/proc/pid<N> (read-only process info) */
    if (r.route == FS_ROUTE_PROCFS) {
        return fd_open_procfs(r.rel_path, flags);
    }

    int slot = (r.route == FS_ROUTE_MOUNT) ? r.mount_slot : proc->current_slot;
    if (slot < 0) return -1;

    fs_mount_t *mnt = fs_get_mount(slot);
    if (!mnt || !mnt->valid) return -1;
    fs_file_info_t st;
    int existed = fs_stat(mnt, r.rel_path, &st) == 0;
    int want = (flags & 3) == O_WRONLY ? 0 : 4;
    if ((flags & 3) != O_RDONLY || (flags & (O_TRUNC | O_APPEND))) want |= 2;
    int rc = existed ? fs_perm_check(mnt, r.rel_path, want)
           : (want & 2) ? fs_perm_check_entry(mnt, r.rel_path, 0)
           : fs_perm_check(mnt, r.rel_path, 0);
    if (rc != 0) return rc;

    int fd = fd_open(slot, r.rel_path, flags, mode);
    if (fd >= 0 && !existed && (want & 2)) fs_perm_new(mnt, r.rel_path);
    return fd;
}

int sys_close(int fd) { return fd_close(fd); }

int sys_wait(int *status) {
    // Use new POSIX-compliant wait
    int exit_status = 0;
    pid_t child_pid = do_wait(&exit_status);
    if (child_pid > 0 && status) {
        if (usercopy_to_user(status, &exit_status, sizeof(exit_status)) != 0) {
            return -1;
        }
    }
    return child_pid;
}

int sys_getpid(void) {
    process_t *proc = process_get_current();
    if (!proc) return -1;
    return (int)(proc->group_leader ? proc->tgid : proc->pid);
}

int sys_getppid(void) {
    process_t *proc = process_get_current();
    return proc ? (int)proc->parent_pid : -1;
}

int sys_sleep(unsigned int seconds) {
    uint64_t duration_ms = (uint64_t)seconds * 1000ULL;
    process_sleep(ms_to_ticks(duration_ms));
    return 0;
}

void sys_yield(void) {
    /* Request a reschedule after returning to userspace.
     * Avoid context switching on the syscall stack.
     */
    process_yield();
}

#define USER_MIN 0x0000000000001000ULL
/* Top of the canonical lower half: everything above belongs to the kernel. */
#define USER_MAX 0x00007FFFFFFFFFFFULL

static int is_user_range(uint64_t v, uint64_t sz) {
    if (sz == 0) return 0;
    if (v < USER_MIN) return 0;
    if (v + sz < v) return 0;            // overflow
    if (v + sz - 1 > USER_MAX) return 0; // inclusive end
    return 1;
}

static void* sys_sbrk_locked(intptr_t increment) {
    /* mm bookkeeping lives in the thread-group leader */
    process_t *p = process_group_leader(process_get_current());
    if (!p || !p->is_user) return ERR_PTR(EPERM);

    if (increment < 0) return ERR_PTR(EINVAL);
    if (increment == 0) return (void*)(uintptr_t)p->user_heap_end;

    uint64_t old     = p->user_heap_end;
    uint64_t new_end = old + (uint64_t)increment;

    if (new_end < old) return ERR_PTR(EINVAL); /* overflow */

    if (p->user_heap_limit && new_end > p->user_heap_limit)
        return ERR_PTR(ENOMEM);

    if (!is_user_range(old, (uint64_t)increment))
        return ERR_PTR(EACCES);

    /* Floor-align old to find the first page boundary we may need to map.
     * Any page containing bytes below old is already mapped.
     * Ceil-align new_end to find the last page boundary we must cover. */
    uint64_t map_start = (old     + 0xFFFULL) & ~0xFFFULL; /* first NEW page */
    uint64_t map_end   = (new_end + 0xFFFULL) & ~0xFFFULL; /* first page past range */

    if (map_end > map_start) {
        size_t pages = (size_t)((map_end - map_start) / 0x1000ULL);

        uint64_t phys = phys_alloc_contiguous(pages);
        if (!phys) return ERR_PTR(ENOMEM);

        uint64_t proc_cr3  = p->page_table;
        uint64_t *proc_pml4 =
            (uint64_t*)phys_to_virt_kernel(proc_cr3 & 0xFFFFFFFFFFFFF000ULL);

        if (!proc_pml4) {
            for (size_t i = 0; i < pages; i++)
                phys_free_frame(phys + i * 0x1000ULL);
            return ERR_PTR(ENOMEM);
        }

        if (paging_map_range_to_pml4(
                proc_pml4, map_start, phys,
                (uint64_t)pages * 0x1000ULL,
                PFLAG_PRESENT | PFLAG_WRITABLE | PFLAG_USER) != 0) {
            for (size_t i = 0; i < pages; i++)
                phys_free_frame(phys + i * 0x1000ULL);
            return ERR_PTR(ENOMEM);
        }

        /* Zero via the kernel physmap, not the user VA, so this is safe
         * regardless of which CR3 is currently loaded. */
        memset((void*)phys_to_virt_kernel(phys), 0,
               (size_t)(pages * 0x1000ULL));
    }

    p->user_heap_end = new_end;
    return (void*)(uintptr_t)old;
}

void* sys_sbrk(intptr_t increment) {
    spinlock_lock(&g_mm_lock);
    void *r = sys_sbrk_locked(increment);
    spinlock_unlock(&g_mm_lock);
    return r;
}

#define MAP_FIXED  0x1
#define MAP_ANON   0x2
#define MAP_SHARED 0x4   /* fd is a shm_open() handle, not a real fd */
#define PROT_R 0x1
#define PROT_W 0x2
#define PROT_X 0x4

/* Shared-memory path: map every page of a shm_open()'d object into the
 * caller, ref-counting each physical frame. Split out of sys_mmap() so the
 * existing anon/file logic below is untouched. */
static void* sys_mmap_shared(process_t *p, void *addr, size_t size, int prot,
                             int flags, int fd) {
    if (size == 0) return ERR_PTR(EINVAL);

    uint64_t *frames;
    size_t    frame_count;
    int       can_write, private_conn;
    int rc = shm_handle_take(fd, &frames, &frame_count, &can_write,
                             &private_conn);
    if (rc != 0) return ERR_PTR(-rc);

    /* We now hold one reference per frame plus the array itself. */
    int err = 0;

    uint64_t sz = ((uint64_t)size + 0xFFFULL) & ~0xFFFULL;
    uint64_t v = (uint64_t)(uintptr_t)addr;
    int fixed = (flags & MAP_FIXED) != 0;
    size_t mapped = 0;

    if (sz != frame_count * 0x1000ULL) { err = EINVAL; goto fail; } /* whole object */
    if ((prot & PROT_W) && !can_write) { err = EACCES; goto fail; }

    if (fixed) {
        if (v == 0 || (v & 0xFFFULL)) { err = EINVAL; goto fail; }
        if (!is_user_range(v, sz)) { err = EACCES; goto fail; }
        for (uint64_t cur = v; cur < v + sz; cur += PAGE_SIZE)
            if (paging_virt_to_phys(cur) != 0) { err = EEXIST; goto fail; }
    } else {
        v = (p->user_mmap_end + 0xFFFULL) & ~0xFFFULL;
        if (v < p->user_mmap_base) v = p->user_mmap_base;
        if (!is_user_range(v, sz)) { err = ENOMEM; goto fail; }
        if (v + sz > p->user_mmap_limit) { err = ENOMEM; goto fail; }
    }

    uint64_t pflags = PFLAG_PRESENT | PFLAG_USER | PFLAG_SHARED;
    if (prot & PROT_W) pflags |= PFLAG_WRITABLE;
    if (private_conn)  pflags |= PFLAG_NOINHERIT;

    for (mapped = 0; mapped < frame_count; mapped++) {
        if (paging_map_page(v + mapped * PAGE_SIZE, frames[mapped], pflags) != 0) {
            err = ENOMEM;
            goto fail;
        }
    }

    kfree(frames);
    if (!fixed && v + sz > p->user_mmap_end) p->user_mmap_end = v + sz;
    return (void*)(uintptr_t)v;

fail:
    for (size_t j = 0; j < mapped; j++) paging_unmap_page(v + j * PAGE_SIZE);
    for (size_t j = 0; j < frame_count; j++) phys_free_frame(frames[j]);
    kfree(frames);
    return ERR_PTR(err);
}

static void* sys_mmap_locked(void *addr, size_t size, int prot, int flags, int fd) {
    process_t *p = process_group_leader(process_get_current());
    if (!p || !p->is_user) return ERR_PTR(EPERM);
    if (size == 0) return ERR_PTR(EINVAL);

    if (flags & MAP_SHARED) return sys_mmap_shared(p, addr, size, prot, flags, fd);

    uint64_t sz = ((uint64_t)size + 0xFFFULL) & ~0xFFFULL;
    uint64_t v  = (uint64_t)(uintptr_t)addr;
    int fixed = (flags & MAP_FIXED) != 0;
    int anon  = (flags & MAP_ANON) != 0;

    if (!anon) {
        if (!fd_is_valid(fd)) return ERR_PTR(EBADF);
        file_descriptor_t *file = fd_get(fd);
        if (!file) return ERR_PTR(EBADF);
    }

    if (fixed) {
        if (v == 0 || (v & 0xFFFULL)) return ERR_PTR(EINVAL);
        if (!is_user_range(v, sz)) return ERR_PTR(EACCES);
        for (uint64_t cur = v; cur < v + sz; cur += PAGE_SIZE)
            if (paging_virt_to_phys(cur) != 0) return ERR_PTR(EEXIST);
    } else {
        v = (p->user_mmap_end + 0xFFFULL) & ~0xFFFULL;
        if (v < p->user_mmap_base) v = p->user_mmap_base;
        if (!is_user_range(v, sz)) return ERR_PTR(ENOMEM);
        if (v + sz > p->user_mmap_limit) return ERR_PTR(ENOMEM);
    }

    size_t pages = (size_t)(sz / PAGE_SIZE);
    uint64_t phys = phys_alloc_contiguous(pages);
    if (!phys) return ERR_PTR(ENOMEM);

    uint64_t pflags = PFLAG_PRESENT | PFLAG_USER;
    if (prot & PROT_W) pflags |= PFLAG_WRITABLE;
    /* PROT_X ignored -- paging.h has no NX bit; everything present executes */

    if (paging_map_range(v, phys, sz, pflags) != 0) {
        for (size_t i = 0; i < pages; i++) phys_free_frame(phys + i * PAGE_SIZE);
        return ERR_PTR(ENOMEM);
    }
    memset((void*)(uintptr_t)v, 0, (size_t)sz);

    if (!anon) {
        /* Map from the fd's *current* position, like a normal file-backed mmap
         * call following an open()+lseek(). We don't own an offset arg in this
         * 5-arg ABI, so the caller (ld-moduos) is expected to lseek() first. */
        off_t saved_pos = fd_tell(fd);
        ssize_t got = fd_read(fd, (void*)(uintptr_t)v, size);
        if (saved_pos >= 0) fd_lseek(fd, saved_pos, SEEK_SET);
        (void)got; /* short/zero reads leave the zero-fill from memset in place */
    }

    if (!fixed && v + sz > p->user_mmap_end) p->user_mmap_end = v + sz;
    return (void*)(uintptr_t)v;
}

void* sys_mmap(void *addr, size_t size, int prot, int flags, int fd) {
    /* File-backed mappings read from the fd (may sleep), so only the
     * anonymous / shared paths, which never block, run under the lock. */
    int lock = (flags & (MAP_ANON | MAP_SHARED)) != 0;
    if (lock) spinlock_lock(&g_mm_lock);
    void *r = sys_mmap_locked(addr, size, prot, flags, fd);
    if (lock) spinlock_unlock(&g_mm_lock);
    return r;
}

int sys_munmap(void *addr, size_t size) {
    process_t *p = process_get_current();
    if (!p || !p->is_user) return -EPERM;
    if (!addr || size == 0) return -EINVAL;

    uint64_t v = (uint64_t)(uintptr_t)addr;
    if (v & 0xFFFULL) return -EINVAL;
    uint64_t sz = ((uint64_t)size + 0xFFFULL) & ~0xFFFULL;
    if (!is_user_range(v, sz)) return -EACCES;

    spinlock_lock(&g_mm_lock);
    for (uint64_t cur = v; cur < v + sz; cur += PAGE_SIZE) {
        uint64_t phys = paging_virt_to_phys(cur);
        if (phys != 0) {
            paging_unmap_page(cur);
            phys_free_frame(phys);
        }
    }
    spinlock_unlock(&g_mm_lock);
    return 0;
}

int sys_dlinfo(void *out_user) {
    process_t *p = process_get_current();
    if (!p || !p->is_user) return -EPERM;
    if (!out_user) return -EFAULT;
    if (p->dl_info.version != DLINFO_VERSION) return -ENOENT;
    if (usercopy_to_user(out_user, &p->dl_info, sizeof(p->dl_info)) != 0) return -EFAULT;
    return 0;
}

static int shm_user_name(char *kname, const char *user_name) {
    process_t *p = process_get_current();
    if (!p || !p->is_user) return -EPERM;
    if (!user_name) return -EINVAL;
    if (usercopy_string_from_user(kname, user_name, SHM_NAME_MAX) != 0)
        return -EFAULT;
    kname[SHM_NAME_MAX - 1] = 0;
    return 0;
}

int sys_shm_open(const char *name, int oflags, uint32_t mode, uint64_t size) {
    char kname[SHM_NAME_MAX];
    int rc = shm_user_name(kname, name);
    return rc ? rc : shm_open(kname, oflags, mode, size);
}

int sys_shm_unlink(const char *name) {
    char kname[SHM_NAME_MAX];
    int rc = shm_user_name(kname, name);
    return rc ? rc : shm_unlink(kname);
}

static int sys_shm_accept(const char *user_name, shm_peer_t *user_out) {
    char kname[SHM_NAME_MAX];
    int rc = shm_user_name(kname, user_name);
    if (rc) return rc;
    shm_peer_t peer;
    int h = shm_accept(kname, &peer);
    if (h < 0) return h;
    if (usercopy_to_user(user_out, &peer, sizeof(peer)) != 0) return -EFAULT;
    return h;
}

static int sys_shm_peer(uint64_t conn_id, shm_peer_t *user_out) {
    shm_peer_t peer;
    int rc = shm_peer(conn_id, &peer);
    if (rc != 0) return rc;
    return usercopy_to_user(user_out, &peer, sizeof(peer)) ? -EFAULT : 0;
}

int sys_kill(int pid, int sig) {
    if (pid <= 0) return -EINVAL;
    if (sig < 0 || sig >= 64) return -EINVAL;

    /* Without CAP_KILL: only processes of the same user that are no more
     * privileged than the sender. */
    process_t *self = process_get_current();
    process_t *target = process_get_by_pid((uint32_t)pid);
    if (self && target && target != self && !capable(CAP_KILL)) {
        int same_user = self->euid == target->uid || self->uid == target->uid;
        if (!same_user || (target->caps & ~self->caps)) return -EPERM;
    }
    return send_signal((uint32_t)pid, sig);
}

// Time API: milliseconds since boot (PIT ticks). PIT runs at 100Hz by default.
uint64_t sys_time(void) {
    const uint64_t ticks = get_system_ticks();
    return ticks_to_ms(ticks);
}

int sys_stat(const char *path, void *out_info, size_t out_size) {
    if (!path || !out_info || out_size < sizeof(fs_file_info_t)) return -1;

    process_t *proc = process_get_current();
    if (!proc) return -1;

    char kpath[256];
    if (copy_string_from_user(path, kpath, sizeof(kpath)) != 0) return -1;

    // Resolve relative paths against CWD
    const char *p = kpath;
    char full_path[256];
    if (!(p[0] == '/' || (p[0] == '$' && p[1] == '/'))) {
        const char *cwd = (proc->cwd[0] ? proc->cwd : "/");
        strncpy(full_path, cwd, sizeof(full_path) - 1);
        full_path[sizeof(full_path) - 1] = 0;
        size_t len = strlen(full_path);
        if (len == 0 || full_path[len - 1] != '/') {
            strncat(full_path, "/", sizeof(full_path) - strlen(full_path) - 1);
        }
        strncat(full_path, p, sizeof(full_path) - strlen(full_path) - 1);
        p = full_path;
    }

    fs_path_resolved_t r;
    if (fs_resolve_path(proc, p, &r) != 0) return -1;
    if (r.route == FS_ROUTE_DEVVFS) {
        return -1;
    }

    if (r.route == FS_ROUTE_PROCFS) {
        fs_file_info_t pinfo;
        if (procfs_stat(r.rel_path, &pinfo) != 0) return -1;
        if (usercopy_to_user(out_info, &pinfo, sizeof(pinfo)) != 0) return -1;
        return 0;
    }

    int slot = (r.route == FS_ROUTE_MOUNT) ? r.mount_slot : proc->current_slot;
    if (slot < 0) return -1;

    fs_mount_t *mount = fs_get_mount(slot);
    if (!mount || !mount->valid) return -1;

    if (fs_perm_check(mount, r.rel_path, 0) != 0) return -EACCES;

    fs_file_info_t info;
    int rc = fs_stat(mount, r.rel_path, &info);
    if (rc != 0) return -1;

    if (usercopy_to_user(out_info, &info, sizeof(info)) != 0) return -1;
    return 0;
}

off_t sys_lseek(int fd, off_t offset, int whence) {
    return fd_lseek(fd, offset, whence);
}

int sys_mkdir(const char *path) {
    if (!path) return -1;

    process_t *proc = process_get_current();
    if (!proc) return -1;

    char kpath[256];
    if (copy_string_from_user(path, kpath, sizeof(kpath)) != 0) return -1;

    // Resolve relative paths against CWD (supports both / and $/ namespaces)
    const char *p = kpath;
    char full_path[256];
    if (!(p[0] == '/' || (p[0] == '$' && p[1] == '/'))) {
        const char *cwd = (proc->cwd[0] ? proc->cwd : "/");
        strncpy(full_path, cwd, sizeof(full_path) - 1);
        full_path[sizeof(full_path) - 1] = 0;
        size_t len = strlen(full_path);
        if (len == 0 || full_path[len - 1] != '/') {
            strncat(full_path, "/", sizeof(full_path) - strlen(full_path) - 1);
        }
        strncat(full_path, p, sizeof(full_path) - strlen(full_path) - 1);
        p = full_path;
    }

    // Normalize for stable behavior.
    char norm[256];
    strncpy(norm, p, sizeof(norm) - 1);
    norm[sizeof(norm) - 1] = 0;
    path_normalize_inplace(norm);
    p = norm;

    fs_path_resolved_t r;
    if (fs_resolve_path(proc, p, &r) != 0) return -1;

    // RULE: userland must not create DEVFS directories
    if (r.route == FS_ROUTE_DEVVFS) {
        return -1;
    }

    if (r.route == FS_ROUTE_USERLAND) {
        return -30; // userfs has no mkdir support
    }

    if (r.route == FS_ROUTE_PROCFS) {
        return -EROFS; // procfs is read-only
    }

    int slot = (r.route == FS_ROUTE_MOUNT) ? r.mount_slot : proc->current_slot;
    if (slot < 0) return -1;

    fs_mount_t *mount = fs_get_mount(slot);
    if (!mount || !mount->valid) return -1;

    fs_file_info_t st;
    int existed = fs_stat(mount, r.rel_path, &st) == 0;
    int rc = existed ? fs_perm_check(mount, r.rel_path, 0)
                     : fs_perm_check_entry(mount, r.rel_path, 0);
    if (rc != 0) return rc;
    rc = fs_mkdir(mount, r.rel_path);
    if (rc == 0 && !existed) fs_perm_new(mount, r.rel_path);
    return rc;
}

int sys_rmdir(const char *path) {
    if (!path) return -1;

    process_t *proc = process_get_current();
    if (!proc) return -1;

    char kpath[256];
    if (copy_string_from_user(path, kpath, sizeof(kpath)) != 0) return -1;

    // Resolve relative paths against CWD (supports both / and $/ namespaces)
    const char *p = kpath;
    char full_path[256];
    if (!(p[0] == '/' || (p[0] == '$' && p[1] == '/'))) {
        const char *cwd = (proc->cwd[0] ? proc->cwd : "/");
        strncpy(full_path, cwd, sizeof(full_path) - 1);
        full_path[sizeof(full_path) - 1] = 0;
        size_t len = strlen(full_path);
        if (len == 0 || full_path[len - 1] != '/') {
            strncat(full_path, "/", sizeof(full_path) - strlen(full_path) - 1);
        }
        strncat(full_path, p, sizeof(full_path) - strlen(full_path) - 1);
        p = full_path;
    }

    // Normalize for stable behavior.
    char norm[256];
    strncpy(norm, p, sizeof(norm) - 1);
    norm[sizeof(norm) - 1] = 0;
    path_normalize_inplace(norm);
    p = norm;

    fs_path_resolved_t r;
    if (fs_resolve_path(proc, p, &r) != 0) return -1;

    // RULE: userland must not remove DEVFS directories
    if (r.route == FS_ROUTE_DEVVFS) {
        return -1;
    }

    if (r.route == FS_ROUTE_PROCFS) {
        return -EROFS; // procfs is read-only
    }

    int slot = (r.route == FS_ROUTE_MOUNT) ? r.mount_slot : proc->current_slot;
    if (slot < 0) return -1;

    fs_mount_t *mount = fs_get_mount(slot);
    if (!mount || !mount->valid) return -1;

    int rc = fs_perm_check_entry(mount, r.rel_path, 1);
    if (rc != 0) return rc;
    return fs_rmdir(mount, r.rel_path);
}

int sys_unlink(const char *path) {
    if (!path) return -1;

    process_t *proc = process_get_current();
    if (!proc) return -1;

    char kpath[256];
    if (copy_string_from_user(path, kpath, sizeof(kpath)) != 0) return -1;

    // Resolve relative paths against CWD (supports both / and $/ namespaces)
    const char *p = kpath;
    char full_path[256];
    if (!(p[0] == '/' || (p[0] == '$' && p[1] == '/'))) {
        const char *cwd = (proc->cwd[0] ? proc->cwd : "/");
        strncpy(full_path, cwd, sizeof(full_path) - 1);
        full_path[sizeof(full_path) - 1] = 0;
        size_t len = strlen(full_path);
        if (len == 0 || full_path[len - 1] != '/') {
            strncat(full_path, "/", sizeof(full_path) - strlen(full_path) - 1);
        }
        strncat(full_path, p, sizeof(full_path) - strlen(full_path) - 1);
        p = full_path;
    }

    // Normalize for stable behavior.
    char norm[256];
    strncpy(norm, p, sizeof(norm) - 1);
    norm[sizeof(norm) - 1] = 0;
    path_normalize_inplace(norm);
    p = norm;

    fs_path_resolved_t r;
    if (fs_resolve_path(proc, p, &r) != 0) return -1;

    // RULE: userland must not delete DEVFS entries
    if (r.route == FS_ROUTE_DEVVFS) {
        return -1;
    }

    if (r.route == FS_ROUTE_PROCFS) {
        return -EROFS; // procfs is read-only
    }

    int slot = (r.route == FS_ROUTE_MOUNT) ? r.mount_slot : proc->current_slot;
    if (slot < 0) return -1;

    fs_mount_t *mount = fs_get_mount(slot);
    if (!mount || !mount->valid) return -1;

    int rc = fs_perm_check_entry(mount, r.rel_path, 1);
    if (rc != 0) return rc;
    return fs_unlink(mount, r.rel_path);
}

/* Resolve a user path the same way the other FS syscalls do: copy it in,
 * anchor it at the CWD when relative, then normalize before handing it to
 * fs_resolve_path(). */
static int syscall_resolve_fs_path(process_t *proc, const char *user_path,
                                   fs_path_resolved_t *r) {
    if (!proc || !user_path || !r) return -EINVAL;

    char kpath[256];
    if (copy_string_from_user(user_path, kpath, sizeof(kpath)) != 0)
        return -EFAULT;

    const char *p = kpath;
    char full_path[256];
    if (!(p[0] == '/' || (p[0] == '$' && p[1] == '/'))) {
        const char *cwd = (proc->cwd[0] ? proc->cwd : "/");
        strncpy(full_path, cwd, sizeof(full_path) - 1);
        full_path[sizeof(full_path) - 1] = 0;
        size_t len = strlen(full_path);
        if (len == 0 || full_path[len - 1] != '/') {
            strncat(full_path, "/", sizeof(full_path) - strlen(full_path) - 1);
        }
        strncat(full_path, p, sizeof(full_path) - strlen(full_path) - 1);
        p = full_path;
    }

    char norm[256];
    strncpy(norm, p, sizeof(norm) - 1);
    norm[sizeof(norm) - 1] = 0;
    path_normalize_inplace(norm);

    if (fs_resolve_path(proc, norm, r) != 0) return -ENOENT;
    return 0;
}

/* 1 when `child` names something below directory `parent`. Both paths are
 * mount-relative and normalized, so a component-boundary prefix test is
 * sufficient. */
static int syscall_path_is_descendant(const char *parent, const char *child) {
    if (!parent || !child) return 0;
    size_t n = strlen(parent);
    if (n == 0) return 0;
    if (strncmp(parent, child, n) != 0) return 0;
    if (parent[n - 1] == '/') return child[n] != 0;
    return child[n] == '/';
}

int sys_rename(const char *old_path, const char *new_path) {
    if (!old_path || !new_path) return -EINVAL;

    process_t *proc = process_get_current();
    if (!proc) return -EINVAL;

    fs_path_resolved_t old_r;
    fs_path_resolved_t new_r;
    int rc = syscall_resolve_fs_path(proc, old_path, &old_r);
    if (rc != 0) return rc;
    rc = syscall_resolve_fs_path(proc, new_path, &new_r);
    if (rc != 0) return rc;

    if (old_r.route == FS_ROUTE_DEVVFS || new_r.route == FS_ROUTE_DEVVFS)
        return -EINVAL;
    if (old_r.route == FS_ROUTE_USERLAND || new_r.route == FS_ROUTE_USERLAND)
        return -EINVAL;
    if (old_r.route == FS_ROUTE_PROCFS || new_r.route == FS_ROUTE_PROCFS)
        return -EROFS;

    int old_slot = (old_r.route == FS_ROUTE_MOUNT) ? old_r.mount_slot
                                                   : proc->current_slot;
    int new_slot = (new_r.route == FS_ROUTE_MOUNT) ? new_r.mount_slot
                                                   : proc->current_slot;
    if (old_slot < 0 || new_slot < 0) return -ENOENT;
    if (old_slot != new_slot) return -EXDEV;

    if (strcmp(old_r.rel_path, new_r.rel_path) == 0) return 0;
    if (strcmp(old_r.rel_path, "/") == 0 || strcmp(new_r.rel_path, "/") == 0)
        return -EINVAL;
    if (syscall_path_is_descendant(old_r.rel_path, new_r.rel_path))
        return -EINVAL;

    fs_mount_t *mount = fs_get_mount(old_slot);
    if (!mount || !mount->valid) return -ENOENT;

    fs_file_info_t st;
    rc = fs_perm_check_entry(mount, old_r.rel_path, 1);
    if (rc == 0)
        rc = fs_perm_check_entry(mount, new_r.rel_path,
                                 fs_stat(mount, new_r.rel_path, &st) == 0);
    if (rc != 0) return rc;

    rc = fs_rename(mount, old_r.rel_path, new_r.rel_path);
    if (rc == 0) fd_rename_path(old_slot, old_r.rel_path, new_r.rel_path);
    return rc;
}

/* Shared front end of chmod/chown/getperm: resolve, check search, read. */
static int syscall_perm_lookup(const char *path, fs_mount_t **mount, fs_path_resolved_t *r,
                               uint32_t *mode, uint32_t *uid, uint32_t *gid) {
    process_t *proc = process_get_current();
    if (!proc || !path) return -EINVAL;
    int rc = syscall_resolve_fs_path(proc, path, r);
    if (rc != 0) return rc;
    if (r->route == FS_ROUTE_DEVVFS || r->route == FS_ROUTE_USERLAND ||
        r->route == FS_ROUTE_PROCFS) return -EINVAL;
    int slot = (r->route == FS_ROUTE_MOUNT) ? r->mount_slot : proc->current_slot;
    *mount = slot < 0 ? NULL : fs_get_mount(slot);
    if (!*mount || !(*mount)->valid) return -ENOENT;
    rc = fs_perm_check(*mount, r->rel_path, 0);
    if (rc != 0) return rc;
    rc = fs_perm_get(*mount, r->rel_path, mode, uid, gid);
    return rc == 1 ? -ENOSYS : rc;
}

static int sys_chmod(const char *path, uint32_t new_mode) {
    fs_mount_t *m;
    fs_path_resolved_t r;
    uint32_t mode, uid, gid;
    int rc = syscall_perm_lookup(path, &m, &r, &mode, &uid, &gid);
    if (rc != 0) return rc;
    if (process_get_current()->euid != uid && !capable(CAP_FS_OVERRIDE)) return -EPERM;
    return fs_perm_set(m, r.rel_path, new_mode & 01777, uid, gid);
}

static int sys_chown(const char *path, uint32_t new_uid, uint32_t new_gid) {
    fs_mount_t *m;
    fs_path_resolved_t r;
    uint32_t mode, uid, gid;
    if (!capable(CAP_FS_OVERRIDE)) return -EPERM;
    int rc = syscall_perm_lookup(path, &m, &r, &mode, &uid, &gid);
    if (rc != 0) return rc;
    return fs_perm_set(m, r.rel_path, mode, new_uid, new_gid);
}

static int sys_getperm(const char *path, void *out) {
    fs_mount_t *m;
    fs_path_resolved_t r;
    uint32_t v[3];
    int rc = syscall_perm_lookup(path, &m, &r, &v[0], &v[1], &v[2]);
    if (rc != 0) return rc;
    return usercopy_to_user(out, v, sizeof(v)) != 0 ? -EFAULT : 0;
}

/* A directory "exists" if the driver says so, or -- since not every FS driver
 * implements directory_exists -- if opendir on it succeeds (that is what ls uses). */
static int chdir_dir_ok(fs_mount_t *mount, int slot, const char *rel) {
    if (fs_perm_check(mount, rel, 1) != 0) return 0;
    if (fs_directory_exists(mount, rel)) return 1;
    int dfd = fd_opendir(slot, rel);
    if (dfd < 0) return 0;
    fd_closedir(dfd);
    return 1;
}

int sys_chdir(const char *path) {
    if (!path) return -1;

    process_t *proc = process_get_current();
    if (!proc) return -1;

    char kpath[256];
    if (copy_string_from_user(path, kpath, sizeof(kpath)) != 0) return -1;

    // Resolve relative paths against CWD — identical to sys_open
    const char *p = kpath;
    char full_path[256];
    if (!(p[0] == '/' || (p[0] == '$' && p[1] == '/'))) {
        const char *cwd = (proc->cwd[0] ? proc->cwd : "/");
        strncpy(full_path, cwd, sizeof(full_path) - 1);
        full_path[sizeof(full_path) - 1] = 0;
        size_t len = strlen(full_path);
        if (len == 0 || full_path[len - 1] != '/') {
            strncat(full_path, "/", sizeof(full_path) - strlen(full_path) - 1);
        }
        strncat(full_path, p, sizeof(full_path) - strlen(full_path) - 1);
        p = full_path;
    }

    // Collapse "." / ".." / duplicate slashes so "cd .." works and the stored
    // cwd never contains dot components (same as sys_opendir).
    char norm[256];
    strncpy(norm, p, sizeof(norm) - 1);
    norm[sizeof(norm) - 1] = 0;
    path_normalize_inplace(norm);
    p = norm;

    fs_path_resolved_t r;
    if (fs_resolve_path(proc, p, &r) != 0) return -1;

    com_printf(COM1_PORT, "[chdir] p='%s' route=%d rel='%s' slot=%d\n",
               p, r.route, r.rel_path, r.mount_slot);

    // Plain "/..." paths on the boot drive resolve to FS_ROUTE_CURRENT. This
    // route used to fall through to "return -1", so every absolute cd failed.
    if (r.route == FS_ROUTE_CURRENT) {
        fs_mount_t *mount = fs_get_mount(r.mount_slot);
        if (!mount || !mount->valid) return -1;
        if (!chdir_dir_ok(mount, r.mount_slot, r.rel_path)) return -1;
        strncpy(proc->cwd, p, sizeof(proc->cwd) - 1);
        proc->cwd[sizeof(proc->cwd) - 1] = 0;
        return 0;
    }

    if (r.route == FS_ROUTE_DEVVFS) {
        if (r.devvfs_kind == 0 || r.devvfs_kind == 1) {
            strncpy(proc->cwd, p, sizeof(proc->cwd) - 1);
            proc->cwd[sizeof(proc->cwd) - 1] = 0;
            return 0;
        }
        return -1;
    }

    if (r.route == FS_ROUTE_USERLAND) {
        const char *node = r.rel_path;
        while (*node == '/') node++;
        if (!userfs_directory_exists(node)) return -1;
        strncpy(proc->cwd, p, sizeof(proc->cwd) - 1);
        proc->cwd[sizeof(proc->cwd) - 1] = 0;
        return 0;
    }

    if (r.route == FS_ROUTE_PROCFS) {
        // only $/proc itself is a directory
        if (!procfs_is_root(r.rel_path)) return -1;
        strncpy(proc->cwd, p, sizeof(proc->cwd) - 1);
        proc->cwd[sizeof(proc->cwd) - 1] = 0;
        return 0;
    }

    if (r.route == FS_ROUTE_MOUNT) {
        fs_mount_t *mount = fs_get_mount(r.mount_slot);
        if (!mount || !mount->valid) return -1;
        if (!chdir_dir_ok(mount, r.mount_slot, r.rel_path)) return -1;
        strncpy(proc->cwd, p, sizeof(proc->cwd) - 1);
        proc->cwd[sizeof(proc->cwd) - 1] = 0;
        // current_slot is NOT updated here. It stays pinned to the boot
        // drive for the lifetime of the process -- it's what bare "/" and
        // relative paths resolve against in fs_resolve_path(). cwd already
        // encodes which drive we're in (the "$/mnt/vDriveN-Px/" prefix), so
        // relative lookups re-derive the right mount slot from cwd on every
        // call instead of relying on a cached slot number here.
        return 0;
    }

    return -1;
}

char* sys_getcwd(char *buf, size_t size) {
    process_t *proc = process_get_current();
    if (!proc) return NULL;

    /* Never return a kernel pointer to userland.
     * With proper ring3, user code cannot dereference kernel addresses.
     */
    if (!buf || size == 0) return NULL;

    /* Copy into kernel temporary then into user buffer safely. */
    char tmp[256];
    strncpy(tmp, proc->cwd, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = 0;

    size_t n = strlen(tmp);
    if (n + 1 > size) n = size - 1;
    tmp[n] = 0;

    if (usercopy_to_user(buf, tmp, n + 1) != 0) return NULL;
    return buf;
}
int sys_opendir(const char *path) {
    if (!path) return -1;

    /* Copy path from userspace */
    char kernel_path[256];
    if (copy_string_from_user(path, kernel_path, sizeof(kernel_path)) != 0) {
        return -1;
    }

    process_t *proc = process_get_current();
    if (!proc) return -1;

    // Resolve relative paths against CWD
    const char *p = kernel_path;
    char full_path[256];
    if (!(p[0] == '/' || (p[0] == '$' && p[1] == '/'))) {
        const char *cwd = (proc->cwd[0] ? proc->cwd : "/");
        strncpy(full_path, cwd, sizeof(full_path) - 1);
        full_path[sizeof(full_path) - 1] = 0;
        size_t len = strlen(full_path);
        if (len == 0 || full_path[len - 1] != '/') {
            strncat(full_path, "/", sizeof(full_path) - strlen(full_path) - 1);
        }
        strncat(full_path, p, sizeof(full_path) - strlen(full_path) - 1);
        p = full_path;
    }

    // Normalize both / and $/ paths so opendir(".") works reliably.
    char norm[256];
    if ((p[0] == '/') || (p[0] == '$' && p[1] == '/')) {
        strncpy(norm, p, sizeof(norm) - 1);
        norm[sizeof(norm) - 1] = 0;
        path_normalize_inplace(norm);
        p = norm;
    }

    fs_path_resolved_t r;
    if (fs_resolve_path(proc, p, &r) != 0) return -1;
    if (r.route == FS_ROUTE_DEVVFS) {
        if (r.devvfs_kind == 0 || r.devvfs_kind == 1) {
            return fd_devvfs_opendir(r.devvfs_kind);
        }
        if (r.devvfs_kind == 2) {
            const char *sub = r.rel_path;
            while (*sub == '/') sub++;
            return fd_devvfs_opendir_dev(sub);
        }
        return -1;
    }

    if (r.route == FS_ROUTE_USERLAND) {
        return fd_devvfs_opendir_user(r.rel_path);
    }

    if (r.route == FS_ROUTE_PROCFS) {
        if (!procfs_is_root(r.rel_path)) return -1;   // pid<N> is a file
        return fd_devvfs_opendir(4);
    }

    int slot = (r.route == FS_ROUTE_MOUNT) ? r.mount_slot : proc->current_slot;
    if (slot < 0) return -1;

    int rc = fs_perm_check(fs_get_mount(slot), r.rel_path, 4);
    if (rc != 0) return rc;
    return fd_opendir(slot, r.rel_path);
}

int sys_readdir(int fd, char *name_buf, size_t buf_size, int *is_dir, uint32_t *size) {
    if (!name_buf || buf_size == 0) return -1;

    if (buf_size > 256) buf_size = 256;
    char kname[256];
    int k_is_dir = 0;
    uint32_t k_size = 0;

    int rc = fd_readdir(fd, kname, buf_size, &k_is_dir, &k_size);
    if (rc <= 0) {
        return rc; /* 0=end of dir, <0=error */
    }

    if (usercopy_to_user(name_buf, kname, buf_size) != 0) return -1;
    if (is_dir && usercopy_to_user(is_dir, &k_is_dir, sizeof(k_is_dir)) != 0) return -1;
    if (size && usercopy_to_user(size, &k_size, sizeof(k_size)) != 0) return -1;
    return 1;
}


static int sys_vfs_mkfs(const vfs_mkfs_req_t *user_req) {
    // this is the shitiest code on earth.
    if (!capable(CAP_RAWDISK)) return -EPERM;
    if (!user_req) return -1;

    vfs_mkfs_req_t req;
    if (usercopy_from_user(&req, user_req, sizeof(req)) != 0) return -1;
    req.fs_name[sizeof(req.fs_name) - 1] = 0;
    req.label[sizeof(req.label) - 1] = 0;

    if (req.vdrive_id < 0) return -2;
    if (req.sectors == 0) return -3;

    const char *label = req.label[0] ? req.label : NULL;

    int rc = 0;
    uint8_t mbr_type = 0;

    if (strcmp(req.fs_name, "fat32") == 0) {
        // Match Windows' typical FAT32 formatter limit (~32GiB): refuse unless forced.
        if (req.sectors > 67108864u && (req.flags & VFS_MKFS_FLAG_FORCE) == 0) {
            return -10;
        }

        // Cluster size is derived from the volume size inside the FS module.
        rc = fs_format(req.vdrive_id, req.start_lba, req.sectors, label, 0);
        if (rc == 0) mbr_type = 0x0C; // FAT32 LBA
    } else if (strcmp(req.fs_name, "mdfs") == 0) {
        rc = fs_ext_mkfs("mdfs", req.vdrive_id, req.start_lba, req.sectors, label);
        if (rc == 0) mbr_type = 0xE1; // ModularFS
    } else {
        rc = fs_ext_mkfs(req.fs_name, req.vdrive_id, req.start_lba, req.sectors, label);
        if (rc == 0 && strcmp(req.fs_name, "ext2") == 0) mbr_type = 0x83; // Linux
    }

    // Best-effort MBR type update: if the formatted region starts at an MBR partition,
    // update the partition type to match the filesystem.
    if (rc == 0 && mbr_type) {
        (void)fs_mbr_set_type_for_lba(req.vdrive_id, req.start_lba, mbr_type);
    }
    return rc;
}

static int sys_vfs_getpart(const vfs_part_req_t *user_req, vfs_part_info_t *user_out) {
    if (!user_req || !user_out) return -1;

    vfs_part_req_t req;
    if (usercopy_from_user(&req, user_req, sizeof(req)) != 0) return -1;

    if (req.vdrive_id < 0) return -2;
    if (req.part_no < 1 || req.part_no > 4) return -3;

    vfs_part_info_t out;
    memset(&out, 0, sizeof(out));

    uint32_t lba = 0, secs = 0;
    uint8_t type = 0;
    int rc = fs_mbr_get_partition(req.vdrive_id, req.part_no, &lba, &secs, &type);
    if (rc != 0) return -4;

    out.start_lba = lba;
    out.sectors = secs;
    out.type = type;

    if (usercopy_to_user(user_out, &out, sizeof(out)) != 0) return -1;
    return 0;
}

static void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static int sys_vfs_mbrinit(const vfs_mbrinit_req_t *user_req) {
    if (!capable(CAP_RAWDISK)) return -EPERM;
    if (!user_req) return -1;

    vfs_mbrinit_req_t req;
    if (usercopy_from_user(&req, user_req, sizeof(req)) != 0) return -1;

    if (req.vdrive_id < 0) return -2;

    vdrive_t *d = vdrive_get((uint8_t)req.vdrive_id);
    if (!d || !d->present) return -3;
    if (d->read_only) return -4;
    if (d->sector_size != 512) return -5;

    uint8_t *mbr = (uint8_t*)kmalloc(512);
    if (!mbr) return -6;

    memset(mbr, 0, 512);

    int force = (req.flags & 1) != 0;
    if (!force) {
        if (vdrive_read_sector((uint8_t)req.vdrive_id, 0, mbr) == VDRIVE_SUCCESS) {
            if (mbr[510] == 0x55 && mbr[511] == 0xAA) {
                kfree(mbr);
                return -7;
            }
        }
        memset(mbr, 0, 512);
    }

    uint32_t start_lba = req.start_lba;
    uint32_t sectors = req.sectors;
    if (sectors == 0) {
        uint64_t total_sectors = d->total_sectors;
        if (total_sectors > start_lba) {
            uint64_t avail = total_sectors - (uint64_t)start_lba;
            sectors = (avail > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)avail;
        } else {
            kfree(mbr);
            return -8;
        }
    }

    uint8_t type = req.type ? req.type : 0x83;
    uint8_t bootable = req.bootable ? 0x80 : 0x00;

    uint8_t *ent = mbr + 0x1BE;
    ent[0] = bootable;
    ent[1] = 0x00;
    ent[2] = 0x02;
    ent[3] = 0x00;
    ent[4] = type;
    ent[5] = 0xFF;
    ent[6] = 0xFF;
    ent[7] = 0xFF;
    write_le32(ent + 8, start_lba);
    write_le32(ent + 12, sectors);

    mbr[510] = 0x55;
    mbr[511] = 0xAA;

    int rc = 0;
    if (vdrive_write_sector((uint8_t)req.vdrive_id, 0, mbr) != VDRIVE_SUCCESS) {
        rc = -9;
    }

    kfree(mbr);
    return rc;
}

int sys_fcntl(int fd, int cmd, uint64_t arg) {
    return fd_fcntl(fd, cmd, arg);
}

int sys_closedir(int fd) {
    return fd_closedir(fd);
}

// Signal syscalls
extern uint64_t do_signal(int sig, uint64_t handler);

uint64_t sys_signal(int sig, uint64_t handler) {
    return do_signal(sig, handler);
}

int sys_raise(int sig) {
    process_t *p = process_get_current();
    if (!p) return -1;
    return sys_kill((int)p->pid, sig);
}

/* Install a duplicate of the caller's src_fd into process pid's table at
 * slot fd. Needs CAP_FD_INJECT and at least the target's capabilities; the target slot must be free. The third argument is a
 * descriptor number in the caller, not a pointer. */
int sys_fd_inject(uint32_t pid, int fd, void *src_fd) {
    process_t *p = process_get_current();
    if (!p || !capable(CAP_FD_INJECT)) return -EPERM;
    process_t *target = process_get_by_pid(pid);
    if (target && (target->caps & ~p->caps)) return -EPERM;
    return fd_inject_dup(pid, fd, (int)(intptr_t)src_fd);
}

int sys_userfs_register(const userfs_user_node_t *user_node) {
    if (!user_node) return -1;

    process_t *p = process_get_current();
    if (!p) return -1;
    if (!capable(CAP_SERVICE)) return -2;

    userfs_user_node_t req;
    if (usercopy_from_user(&req, user_node, sizeof(req)) != 0) return -1;

    if (!req.path || !req.owner_id) return -1;

    char kpath[128];
    char kowner[64];

    if (usercopy_string_from_user(kpath, req.path, sizeof(kpath)) != 0) return -1;
    if (usercopy_string_from_user(kowner, req.owner_id, sizeof(kowner)) != 0) return -1;

    /* HARD STOP safety */
    kpath[sizeof(kpath) - 1] = '\0';
    kowner[sizeof(kowner) - 1] = '\0';

    int rc = userfs_register_user_path(kpath, kowner, req.perms);
    if (rc == 0) {
        rc = userfs_set_ops(kpath, &req.ops, req.ctx);
    }

    return rc;
}

static int sys_proclist(md_proclist_entry_u *out, size_t out_bytes) {
    if (!out || out_bytes == 0) return -1;

    size_t max_entries = out_bytes / sizeof(md_proclist_entry_u);
    if (max_entries == 0) return -1;
    if (max_entries > MAX_PROCESSES) max_entries = MAX_PROCESSES;

    md_proclist_entry_u *kbuf = (md_proclist_entry_u*)kmalloc(max_entries * sizeof(md_proclist_entry_u));
    if (!kbuf) return -1;

    size_t count = 0;
    for (size_t i = 0; i < MAX_PROCESSES && count < max_entries; i++) {
        process_t *p = process_get_by_pid((uint32_t)i);
        if (!p || p->pid == 0) continue;
        md_proclist_entry_u e;
        memset(&e, 0, sizeof(e));
        e.pid = p->pid;
        e.ppid = p->parent_pid;
        e.state = (uint32_t)p->state;
        e.total_time = p->total_time;
        safe_strcpy(e.name, sizeof(e.name), p->name);
        kbuf[count++] = e;
    }

    size_t out_size = count * sizeof(md_proclist_entry_u);
    int rc = usercopy_to_user(out, kbuf, out_size);
    kfree(kbuf);
    if (rc != 0) return -1;
    return (int)count;
}

static int sys_pidinfo(uint32_t pid, md64api_pid_info_u *out, size_t out_size) {
    if (!out || out_size < sizeof(md64api_pid_info_u)) return -1;
    if (pid >= MAX_PROCESSES) return -1;

    process_t *p = process_get_by_pid(pid);
    if (!p || p->pid == 0) return -1;

    md64api_pid_info_u info;
    memset(&info, 0, sizeof(info));
    info.pid = p->pid;
    info.ppid = p->parent_pid;
    info.uid = p->uid;
    info.gid = p->gid;
    info.state = (uint32_t)p->state;
    info.priority = (uint32_t)p->priority;
    info.total_time = p->total_time;
    info.user_rip = p->user_rip;
    info.user_rsp = p->user_rsp;
    info.is_user = (uint8_t)(p->is_user ? 1 : 0);

    if (p->user_image_end > p->user_image_base) {
        info.mem_image_bytes = p->user_image_end - p->user_image_base;
    }
    if (p->dl_info.version == DLINFO_VERSION &&
        p->user_interp_end > p->dl_info.interp_base) {
        info.mem_image_bytes += p->user_interp_end - p->dl_info.interp_base;
    }
    if (p->user_heap_end > p->user_heap_base) {
        info.mem_heap_bytes = p->user_heap_end - p->user_heap_base;
    }
    if (p->user_mmap_end > p->user_mmap_base) {
        info.mem_mmap_bytes = p->user_mmap_end - p->user_mmap_base;
    }
    if (p->user_stack_top > p->user_stack_low) {
        info.mem_stack_bytes = p->user_stack_top - p->user_stack_low;
    }
    info.mem_total_bytes = info.mem_image_bytes + info.mem_heap_bytes + info.mem_mmap_bytes + info.mem_stack_bytes;

    safe_strcpy(info.name, sizeof(info.name), p->name);
    safe_strcpy(info.cwd, sizeof(info.cwd), p->cwd);

    if (usercopy_to_user(out, &info, sizeof(info)) != 0) return -1;
    return 0;
}

/* Mount a filesystem on a drive/partition */
static int sys_mount(int vdrive_id, uint32_t partition_lba, int fs_type) {
    if (!capable(CAP_MOUNT)) return -EPERM;
    /* Basic validation */
    if (vdrive_id < 0 || vdrive_id >= 16) return -1;
    if (fs_type < 0 || fs_type > 10) return -1;
    
    /* Call kernel fs_mount_drive */
    int slot = fs_mount_drive(vdrive_id, partition_lba, (fs_type_t)fs_type);
    return slot;
}

/* Unmount a filesystem slot */
static int sys_unmount(int slot) {
    if (!capable(CAP_MOUNT)) return -EPERM;
    if (slot < 0) return -1;
    return fs_unmount_slot(slot);
}

/* List mounted filesystems */
static int sys_mounts(fs_mount_info_t *user_buf, size_t max_entries) {
    if (!user_buf || max_entries == 0) return -1;

    int count = 0;
    for (int slot = 0; slot < MAX_MOUNTS; slot++) {
        int vdrive_id = -1;
        uint32_t partition_lba = 0;
        fs_type_t type = FS_TYPE_UNKNOWN;
        if (fs_get_mount_info(slot, &vdrive_id, &partition_lba, &type) != 0) continue;

        fs_mount_info_t info;
        info.slot = slot;
        info.vdrive_id = vdrive_id;
        info.partition_lba = partition_lba;
        info.type = type;
        if (fs_get_mount_label(slot, info.label, sizeof(info.label)) != 0) {
            info.label[0] = '\0';
        }

        if (count < (int)max_entries) {
            if (usercopy_to_user(&user_buf[count], &info, sizeof(info)) != 0) return -1;
        }
        count++;
    }

    return count;
}