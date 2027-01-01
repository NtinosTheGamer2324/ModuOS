// cap.h - per-process capabilities.
//
// Privilege is decided by these bits only; uid 0 by itself grants nothing.
// A uid is just an identity (ownership of SHM objects, who may signal whom).
//
// Rules: the init process gets CAP_ALL. fork/exec/threads inherit. A process
// can only ever remove its own capabilities. setuid() to a non-zero uid
// removes all of them; SYS_SETCRED sets uid, gid and a subset atomically.
//
// Keep the values in sync with userland/libc/moduos.h.
#ifndef MODUOS_KERNEL_SECURITY_CAP_H
#define MODUOS_KERNEL_SECURITY_CAP_H

#include <stdint.h>

#define CAP_SETUID     (1ULL << 0)  /* change uid/gid, own or others' */
#define CAP_KILL       (1ULL << 1)  /* signal any process */
#define CAP_RAWDISK    (1ULL << 2)  /* raw sector access, mkfs, partitioning */
#define CAP_MOUNT      (1ULL << 3)  /* mount / unmount */
#define CAP_POWER      (1ULL << 4)  /* shutdown / reboot */
#define CAP_SERVICE    (1ULL << 5)  /* authenticated SHM services, userfs nodes */
#define CAP_IPC_OWNER  (1ULL << 6)  /* bypass SHM owner/mode checks */
#define CAP_NET_RAW    (1ULL << 7)  /* raw network device */
#define CAP_USERADMIN  (1ULL << 8)  /* manage accounts (enforced by userctl) */
#define CAP_FD_INJECT  (1ULL << 9)  /* put descriptors into another process */
#define CAP_FS_OVERRIDE (1ULL << 10) /* bypass file permissions, chown */
#define CAP_ALL        ((1ULL << 11) - 1)

/* 1 if the calling process holds every bit in `cap`. No process means no. */
int capable(uint64_t cap);

#endif
