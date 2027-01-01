//fd.h - File descriptor management
#ifndef FD_H
#define FD_H

#include <stdint.h>
#include <stddef.h>
typedef int64_t off_t;  // 64-bit signed offset
typedef int64_t ssize_t;

/* Standard file descriptors */
#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

/* Maximum number of file descriptors per process. Each process owns its own
 * table; this must stay in sync with PROCESS_MAX_FDS. */
#define MAX_FDS 1024

/* File descriptor flags */
#define FD_FLAG_READ     0x01
#define FD_FLAG_WRITE    0x02
#define FD_FLAG_APPEND   0x04
#define FD_FLAG_CREATE   0x08
#define FD_FLAG_NONBLOCK 0x10  /* non-blocking I/O (pipe reads return immediately) */

/* fcntl() commands */
#define F_GETFL  3   /* get file status flags */
#define F_SETFL  4   /* set file status flags */

/* Open flags (similar to POSIX) */
#define O_RDONLY  0x0000
#define O_WRONLY  0x0001
#define O_RDWR    0x0002
#define O_CREAT   0x0040
#define O_APPEND  0x0400
#define O_TRUNC    0x0200
#define O_NONBLOCK 0x0800

/* Seek positions */
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

/* FD type tags */
#define FD_TYPE_FILE   0
#define FD_TYPE_DIR    1
#define FD_TYPE_DEVFS  2
#define FD_TYPE_PIPE   3
#define FD_TYPE_USERFS 4
#define FD_TYPE_CONSOLE 5  /* default stdio: kernel console / controlling tty */

/* File descriptor structure */
typedef struct {
    int mount_slot;           /* Which filesystem mount (0-25) */
    char path[256];           /* Full file path */
    size_t position;          /* Current read/write position */
    size_t file_size;         /* Total file size (cached) */
    int flags;                /* FD_FLAG_* flags */
    int in_use;               /* Is this FD active? */
    int pid;                  /* Owner process ID (0 for kernel) */
    int type;                 /* FD_TYPE_* */

    /* Pipe support */
    void *pipe_buf;           /* pipe_buf_t* when type==FD_TYPE_PIPE */
    int   is_read_end;        /* 1=read end, 0=write end of pipe */

    /* FS-specific cache to accelerate repeated writes.
     * For MDFS we cache inode number resolved/created at open() time.
     */
    uint32_t cached_inode;
    uint8_t  cached_type;
    uint8_t  cache_valid;
    uint8_t  _pad_cache;
} file_descriptor_t;

/* Pipe fd operations */
int fd_pipe(int fds[2]);

/* fcntl() — get/set file descriptor flags.
 * cmd: F_GETFL returns current flags; F_SETFL sets flags (O_NONBLOCK supported).
 */
int fd_fcntl(int fd, int cmd, int arg);

/**
 * One-time subsystem init. Descriptor tables themselves live in process_t;
 * stdio is installed lazily on a process's first descriptor operation.
 */
void fd_init(void);

/**
 * Open a file and get a file descriptor
 * @param mount_slot: Filesystem mount slot (0-25)
 * @param path: File path
 * @param flags: O_RDONLY, O_WRONLY, O_RDWR, etc.
 * @param mode: Permissions (unused for now)
 * @return: File descriptor number (>=0) on success, negative on error
 */
int fd_open(int mount_slot, const char* path, int flags, int mode);

// Open a DEVFS character device (e.g. "$\/dev\/kbd0")
int fd_open_devfs(const char *node, int flags);

// Open a USERFS character device (e.g. "$/userland/users/auth")
int fd_open_userfs(const char *node, int flags);

// Open a PROCFS file (e.g. "/pid1" relative to $/proc). Read-only; the
// contents are a snapshot taken at open time.
int fd_open_procfs(const char *rel_path, int flags);

/**
 * Retarget open file/directory descriptions after a successful rename.
 * Any descriptor whose mount slot and path match old_path is switched to
 * new_path so later reads, writes and flushes follow the moved object.
 */
/* Non-zero if any open file or directory refers to this mount slot. */
int fd_mount_slot_busy(int mount_slot);
void fd_rename_path(int mount_slot, const char *old_path, const char *new_path);


/**
 * Close a file descriptor
 * @param fd: File descriptor number
 * @return: 0 on success, -1 on error
 */
int fd_close(int fd);

/**
 * Read from a file descriptor
 * @param fd: File descriptor number
 * @param buffer: Output buffer
 * @param count: Number of bytes to read
 * @return: Number of bytes read, 0 on EOF, -1 on error
 */
ssize_t fd_read(int fd, void* buffer, size_t count);

/**
 * Write to a file descriptor (not implemented yet)
 * @param fd: File descriptor number
 * @param buffer: Data to write
 * @param count: Number of bytes to write
 * @return: Number of bytes written, -1 on error
 */
ssize_t fd_write(int fd, const void* buffer, size_t count);

/**
 * Seek to a position in file
 * @param fd: File descriptor number
 * @param offset: Offset value
 * @param whence: SEEK_SET, SEEK_CUR, or SEEK_END
 * @return: New position on success, -1 on error
 */
off_t fd_lseek(int fd, off_t offset, int whence);

/**
 * Get file descriptor structure (for kernel use)
 * @param fd: File descriptor number
 * @return: Pointer to fd structure, or NULL if invalid
 */
file_descriptor_t* fd_get(int fd);

/**
 * Check if file descriptor is valid
 * @param fd: File descriptor number
 * @return: 1 if valid, 0 if not
 */
int fd_is_valid(int fd);

/**
 * Duplicate a file descriptor (dup)
 */
int fd_dup(int oldfd);

/**
 * Duplicate oldfd into newfd exactly (dup2).
 * Closes newfd first if open.
 * Returns newfd on success, -1 on error.
 */
int fd_dup2(int oldfd, int newfd);

/**
 * Give the child a copy of the parent's table (used by fork). Entries share
 * the underlying open file description, so offsets and pipe ends behave as
 * in POSIX.
 */
void fd_clone_for_fork(int parent_pid, int child_pid);

/**
 * Close all file descriptors for a process
 * @param pid: Process ID (0 for current process)
 */
void fd_close_all(int pid);

/**
 * Install a duplicate of the calling process's src_fd at target_fd in
 * process pid (which must have that slot free). Returns 0 or -errno.
 */
int fd_inject_dup(uint32_t pid, int target_fd, int src_fd);

/**
 * 1 if fd refers to a console stdio entry or a tty-style device node, i.e.
 * something the kernel should route through the controlling tty for
 * fds 0/1/2. Pipes and regular files return 0.
 */
int fd_is_tty_routed(int fd);

/**
 * Get current position in file
 * @param fd: File descriptor number
 * @return: Current position, or -1 on error
 */
off_t fd_tell(int fd);

/**
 * Open directory for reading
 * @param mount_slot: Filesystem mount slot (0-25)
 * @param path: Directory path (NULL or "/" for root)
 * @return: File descriptor number (>=0) on success, negative on error
 */
int fd_opendir(int mount_slot, const char* path);

/**
 * Read next directory entry
 * @param fd: Directory file descriptor
 * @param name_buf: Output buffer for entry name
 * @param buf_size: Size of name buffer
 * @param is_dir: Output - 1 if directory, 0 if file (can be NULL)
 * @param size: Output - file size (can be NULL)
 * @return: 1 on success, 0 at end of directory, -1 on error
 */
int fd_readdir(int fd, char* name_buf, size_t buf_size, int* is_dir, uint32_t* size);

/**
 * Close directory file descriptor
 * @param fd: Directory file descriptor
 * @return: 0 on success, -1 on error
 */
int fd_closedir(int fd);

/* Open DEVVFS pseudo directories (kind: 1=$/mnt, 2=$/dev, 4=$/proc) */
int fd_devvfs_opendir(int kind);
int fd_devvfs_opendir_dev(const char *dev_subdir);
int fd_devvfs_opendir_user(const char *user_subpath);

ssize_t fd_invoke(int fd,
                  const void *in_buf,  size_t in_size,
                  void *out_buf, size_t out_size);

void *fd_mmap(int fd, void *hint, size_t length, int prot, int flags, uint64_t offset);

#endif /* FD_H */