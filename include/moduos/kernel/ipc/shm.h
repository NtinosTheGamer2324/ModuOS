// shm.h - POSIX-style shared memory (shm_open + mmap(MAP_SHARED))
//
// Plain segments
//   Owned by the creator's euid/egid; `mode` (rwx-style, e.g. 0600) is
//   enforced on every open of an existing name. CAP_IPC_OWNER bypasses it.
//   Only the owner (or CAP_IPC_OWNER) may unlink.
//
// Authenticated segments (SHM_O_AUTH)
//   For services that must know who is asking.
//     server: shm_open(name, SHM_O_AUTH|O_CREAT|O_EXCL|O_RDWR, mode, size)
//             needs CAP_SERVICE, returns 0, nothing to mmap.
//     client: h = shm_open(name, SHM_O_AUTH|O_RDWR, 0, 0); mmap(h)
//             gets a PRIVATE zeroed segment shared only with the server.
//     server: h = shm_accept(name, &peer); mmap(h)
//             then shm_peer(peer.conn_id, &peer) before trusting a request.
//   The kernel fills `peer`, so it cannot be forged. Passing SHM_O_AUTH also
//   means a client never talks to a plain segment squatting on the name.
//   Connections end when the client exits or execs, or the server exits.
//   Connection mappings are not inherited across fork().
//
// Lifetime: names are tied to their creator and unlinked when it exits.
// A handle is valid for one mmap() by the process that opened it.

#ifndef MODUOS_KERNEL_IPC_SHM_H
#define MODUOS_KERNEL_IPC_SHM_H

#include <stdint.h>
#include <stddef.h>

#define SHM_NAME_MAX        64
#define SHM_MAX_OBJECTS     128
#define SHM_MAX_HANDLES     128
#define SHM_MAX_SIZE        (256ULL * 1024 * 1024)
#define SHM_MAX_CONNS       32   /* live connections per service */
#define SHM_MAX_CONNS_UID   8    /* per service and uid, without CAP_IPC_OWNER */

#ifndef O_EXCL
#define O_EXCL 0x1000
#endif
#define SHM_O_AUTH 0x2000

/* Filled by the kernel. Layout is shared with userland (libc/moduos.h). */
typedef struct {
    uint64_t conn_id;
    uint32_t pid;
    uint32_t uid;
    uint32_t euid;
    uint32_t gid;
    uint64_t caps;
} shm_peer_t;

void shm_init(void);

/* Returns a handle (>=0) or -errno. */
int shm_open(const char *name, int oflags, uint32_t mode, uint64_t size);
int shm_unlink(const char *name);

/* Server side. Both require CAP_SERVICE and being the service's creator.
 * shm_accept: handle for one not-yet-accepted connection, or -EAGAIN.
 * shm_peer:   current credentials of a connection's client, or -ENOENT once
 *             the connection is gone. */
int shm_accept(const char *name, shm_peer_t *out);
int shm_peer(uint64_t conn_id, shm_peer_t *out);

/* Teardown: everything pid owns. shm_drop_connections: only its client side
 * connections (used on exec). */
void shm_process_exit(uint32_t pid);
void shm_drop_connections(uint32_t pid);

/* For sys_mmap() only. Consumes a handle owned by the caller. On success
 * *out_frames is a kmalloc'd array the caller must kfree(), and each frame
 * already carries one reference for the caller's mapping (release it with
 * phys_free_frame() if the frame does not get mapped). */
int shm_handle_take(int handle, uint64_t **out_frames, size_t *out_frame_count,
                    int *out_can_write, int *out_private);

#endif /* MODUOS_KERNEL_IPC_SHM_H */
