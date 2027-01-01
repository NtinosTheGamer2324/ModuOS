// shm.c - shared memory core. Semantics are described in ipc/shm.h.
//
// Two refcounts are composed: each object holds one reference on every frame,
// and every mapping holds another (phys.c). Retiring an object only drops the
// object's references, so existing mappings stay valid.

#include "moduos/kernel/ipc/shm.h"
#include "moduos/kernel/memory/memory.h"
#include "moduos/kernel/memory/phys.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/kernel/errno.h"
#include "moduos/fs/fd.h"   /* O_CREAT / O_EXCL / O_RDONLY / O_RDWR */
#include "moduos/kernel/process/process.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/security/cap.h"

typedef enum { SHM_PLAIN = 0, SHM_SERVICE, SHM_CONN } shm_type_t;

typedef struct {
    int        in_use;
    shm_type_t type;
    uint32_t   gen;                 /* bumped on retire: stale ids fail */
    char       name[SHM_NAME_MAX];  /* empty: not in the namespace */
    uint64_t   size;                /* bytes, page aligned */
    size_t     frame_count;
    uint64_t  *frames;              /* NULL for SHM_SERVICE */
    uint32_t   owner_uid, owner_gid, mode;
    uint32_t   creator_pid;
    /* SHM_CONN only */
    int        service;             /* index of the SHM_SERVICE object */
    uint32_t   peer_pid, peer_uid;
    int        accepted;
} shm_object_t;

typedef struct {
    int      in_use;
    int      object_index;
    int      can_write;
    uint32_t owner_pid;
} shm_handle_t;

static shm_object_t g_obj[SHM_MAX_OBJECTS];
static shm_handle_t g_handle[SHM_MAX_HANDLES];
static spinlock_t   g_shm_lock;
static int          g_shm_inited = 0;

void shm_init(void) {
    memset(g_obj, 0, sizeof(g_obj));
    memset(g_handle, 0, sizeof(g_handle));
    spinlock_init(&g_shm_lock);
    g_shm_inited = 1;
}

static process_t *shm_current(void) {
    process_t *cur = process_get_current();
    return cur ? process_group_leader(cur) : NULL;
}

/* ---- helpers; all _locked functions need g_shm_lock -------------------- */

static int shm_find_locked(const char *name) {
    for (int i = 0; i < SHM_MAX_OBJECTS; i++)
        if (g_obj[i].in_use && g_obj[i].name[0] &&
            strncmp(g_obj[i].name, name, SHM_NAME_MAX) == 0)
            return i;
    return -1;
}

static int shm_alloc_object_locked(void) {
    for (int i = 0; i < SHM_MAX_OBJECTS; i++)
        if (!g_obj[i].in_use) return i;
    return -1;
}

static int shm_alloc_handle_locked(int idx, int can_write, uint32_t pid) {
    for (int i = 0; i < SHM_MAX_HANDLES; i++) {
        if (!g_handle[i].in_use) {
            g_handle[i].in_use       = 1;
            g_handle[i].object_index = idx;
            g_handle[i].can_write    = can_write;
            g_handle[i].owner_pid    = pid;
            return i;
        }
    }
    return -1;
}

static void shm_free_frames(uint64_t *frames, size_t count) {
    if (!frames) return;
    for (size_t i = 0; i < count; i++)
        if (frames[i]) phys_free_frame(frames[i]);
    kfree(frames);
}

/* Remove an object and every pending handle to it. A service takes its
 * connections with it. */
static void shm_retire_locked(int idx) {
    shm_object_t *o = &g_obj[idx];
    if (!o->in_use) return;

    if (o->type == SHM_SERVICE)
        for (int i = 0; i < SHM_MAX_OBJECTS; i++)
            if (g_obj[i].in_use && g_obj[i].type == SHM_CONN &&
                g_obj[i].service == idx)
                shm_retire_locked(i);

    for (int h = 0; h < SHM_MAX_HANDLES; h++)
        if (g_handle[h].in_use && g_handle[h].object_index == idx)
            g_handle[h].in_use = 0;

    shm_free_frames(o->frames, o->frame_count);
    uint32_t gen = o->gen + 1;
    memset(o, 0, sizeof(*o));
    o->gen = gen;
}

static int shm_allowed(const shm_object_t *o, const process_t *p, int want_write) {
    if (p->caps & CAP_IPC_OWNER) return 1;
    uint32_t m = (p->euid == o->owner_uid) ? (o->mode >> 6) & 7
               : (p->egid == o->owner_gid) ? (o->mode >> 3) & 7
               : o->mode & 7;
    return (m & 4) && (!want_write || (m & 2));
}

static uint64_t *shm_alloc_frames(size_t count) {
    uint64_t *frames = (uint64_t *)kmalloc(count * sizeof(uint64_t));
    if (!frames) return NULL;
    memset(frames, 0, count * sizeof(uint64_t));
    for (size_t i = 0; i < count; i++) {
        uint64_t f = phys_alloc_frame();
        if (!f) { shm_free_frames(frames, count); return NULL; }
        void *va = phys_to_virt_kernel(f);
        if (va) memset(va, 0, 0x1000);
        frames[i] = f;
    }
    return frames;
}

/* ---- open -------------------------------------------------------------- */

/* Client opening an authenticated service: give it a private segment. */
static int shm_connect(const char *name, int want_write, uint64_t size,
                       process_t *p) {
    spinlock_lock(&g_shm_lock);
    int svc = shm_find_locked(name);
    if (svc < 0) { spinlock_unlock(&g_shm_lock); return -ENOENT; }
    if (g_obj[svc].type != SHM_SERVICE) {
        spinlock_unlock(&g_shm_lock);
        return -EPERM;
    }
    uint32_t svc_gen  = g_obj[svc].gen;
    uint64_t svc_size = g_obj[svc].size;
    size_t   count    = g_obj[svc].frame_count;
    spinlock_unlock(&g_shm_lock);

    if (size != 0 && size != svc_size) return -EINVAL;

    uint64_t *frames = shm_alloc_frames(count);
    if (!frames) return -ENOMEM;

    int rc = -ENOMEM;
    spinlock_lock(&g_shm_lock);
    if (!g_obj[svc].in_use || g_obj[svc].gen != svc_gen) { rc = -ENOENT; goto out; }
    if (!shm_allowed(&g_obj[svc], p, want_write)) { rc = -EACCES; goto out; }

    /* One connection per process and service; a reconnect replaces it. */
    int total = 0, mine = 0;
    for (int i = 0; i < SHM_MAX_OBJECTS; i++) {
        if (!g_obj[i].in_use || g_obj[i].type != SHM_CONN ||
            g_obj[i].service != svc) continue;
        if (g_obj[i].peer_pid == p->pid) { shm_retire_locked(i); continue; }
        total++;
        if (g_obj[i].peer_uid == p->euid) mine++;
    }
    if (total >= SHM_MAX_CONNS ||
        (mine >= SHM_MAX_CONNS_UID && !(p->caps & CAP_IPC_OWNER))) {
        rc = -EAGAIN;
        goto out;
    }

    int idx = shm_alloc_object_locked();
    if (idx < 0) goto out;
    int h = shm_alloc_handle_locked(idx, want_write, p->pid);
    if (h < 0) goto out;

    shm_object_t *o = &g_obj[idx];
    o->in_use      = 1;
    o->type        = SHM_CONN;
    o->size        = svc_size;
    o->frame_count = count;
    o->frames      = frames;
    o->owner_uid   = g_obj[svc].owner_uid;
    o->owner_gid   = g_obj[svc].owner_gid;
    o->creator_pid = g_obj[svc].creator_pid;
    o->service     = svc;
    o->peer_pid    = p->pid;
    o->peer_uid    = p->euid;
    spinlock_unlock(&g_shm_lock);
    return h;

out:
    spinlock_unlock(&g_shm_lock);
    shm_free_frames(frames, count);
    return rc;
}

/* Handle to an existing plain segment. Caller holds the lock. */
static int shm_open_existing_locked(int idx, int oflags, uint64_t size,
                                    int want_write, process_t *p) {
    if ((oflags & O_CREAT) && (oflags & O_EXCL)) return -EEXIST;
    if (g_obj[idx].type != SHM_PLAIN) return -EPERM; /* needs SHM_O_AUTH */
    if (!shm_allowed(&g_obj[idx], p, want_write)) return -EACCES;
    if (size != 0 && size != g_obj[idx].size) return -EINVAL;
    int h = shm_alloc_handle_locked(idx, want_write, p->pid);
    return h < 0 ? -ENOMEM : h;
}

int shm_open(const char *name, int oflags, uint32_t mode, uint64_t size) {
    if (!g_shm_inited) return -ENOSYS;
    if (!name || !name[0] || strlen(name) >= SHM_NAME_MAX) return -EINVAL;
    process_t *p = shm_current();
    if (!p) return -EPERM;

    int want_write = ((oflags & O_RDWR) != 0);
    int auth       = ((oflags & SHM_O_AUTH) != 0);

    if (auth && !(oflags & O_CREAT))
        return shm_connect(name, want_write, size, p);
    if (auth && (!(oflags & O_EXCL) || !(p->caps & CAP_SERVICE)))
        return -EPERM;

    spinlock_lock(&g_shm_lock);
    int idx = shm_find_locked(name);
    if (idx >= 0) {
        int r = shm_open_existing_locked(idx, oflags, size, want_write, p);
        spinlock_unlock(&g_shm_lock);
        return r;
    }
    spinlock_unlock(&g_shm_lock);

    if (!(oflags & O_CREAT)) return -ENOENT;
    if (size == 0 || size > SHM_MAX_SIZE) return -EINVAL;

    uint64_t rounded = (size + 0xFFFULL) & ~0xFFFULL;
    size_t   count   = (size_t)(rounded / 0x1000ULL);

    /* Allocate before publishing the name, so nobody sees a half-built
     * object. A service itself owns no memory. */
    uint64_t *frames = NULL;
    if (!auth && !(frames = shm_alloc_frames(count))) return -ENOMEM;

    int rc = -ENOMEM;
    spinlock_lock(&g_shm_lock);
    idx = shm_find_locked(name);
    if (idx >= 0) { /* lost the race */
        rc = shm_open_existing_locked(idx, oflags, size, want_write, p);
        goto out;
    }
    idx = shm_alloc_object_locked();
    if (idx < 0) goto out;
    int h = 0;
    if (!auth && (h = shm_alloc_handle_locked(idx, want_write, p->pid)) < 0)
        goto out;

    shm_object_t *o = &g_obj[idx];
    o->in_use      = 1;
    o->type        = auth ? SHM_SERVICE : SHM_PLAIN;
    strncpy(o->name, name, SHM_NAME_MAX - 1);
    o->size        = rounded;
    o->frame_count = count;
    o->frames      = frames;
    o->owner_uid   = p->euid;
    o->owner_gid   = p->egid;
    o->mode        = mode & 0777;
    o->creator_pid = p->pid;
    spinlock_unlock(&g_shm_lock);
    return h;

out:
    spinlock_unlock(&g_shm_lock);
    shm_free_frames(frames, count);
    return rc;
}

int shm_unlink(const char *name) {
    if (!name || !name[0]) return -EINVAL;
    process_t *p = shm_current();
    if (!p) return -EPERM;

    spinlock_lock(&g_shm_lock);
    int idx = shm_find_locked(name);
    int rc = 0;
    if (idx < 0)
        rc = -ENOENT;
    else if (p->euid != g_obj[idx].owner_uid && !(p->caps & CAP_IPC_OWNER))
        rc = -EPERM;
    else
        shm_retire_locked(idx);
    spinlock_unlock(&g_shm_lock);
    return rc;
}

/* ---- server side ------------------------------------------------------- */

static uint64_t shm_conn_id(int idx) {
    return ((uint64_t)g_obj[idx].gen << 16) | (uint64_t)idx;
}

static int shm_fill_peer(int idx, shm_peer_t *out) {
    process_t *c = process_find(g_obj[idx].peer_pid);
    if (!c) return -ENOENT;
    memset(out, 0, sizeof(*out));
    out->conn_id = shm_conn_id(idx);
    out->pid     = c->pid;
    out->uid     = c->uid;
    out->euid    = c->euid;
    out->gid     = c->egid;
    out->caps    = c->caps;
    return 0;
}

int shm_accept(const char *name, shm_peer_t *out) {
    process_t *p = shm_current();
    if (!p || !(p->caps & CAP_SERVICE)) return -EPERM;
    if (!name || !out) return -EINVAL;

    spinlock_lock(&g_shm_lock);
    int svc = shm_find_locked(name);
    int rc = -EAGAIN;
    if (svc < 0 || g_obj[svc].type != SHM_SERVICE) {
        rc = -ENOENT;
    } else if (g_obj[svc].creator_pid != p->pid) {
        rc = -EPERM;
    } else {
        for (int i = 0; i < SHM_MAX_OBJECTS; i++) {
            if (!g_obj[i].in_use || g_obj[i].type != SHM_CONN ||
                g_obj[i].service != svc || g_obj[i].accepted) continue;
            if (shm_fill_peer(i, out) != 0) { shm_retire_locked(i); continue; }
            int h = shm_alloc_handle_locked(i, 1, p->pid);
            if (h < 0) { rc = -ENOMEM; break; }
            g_obj[i].accepted = 1;
            rc = h;
            break;
        }
    }
    spinlock_unlock(&g_shm_lock);
    return rc;
}

int shm_peer(uint64_t conn_id, shm_peer_t *out) {
    process_t *p = shm_current();
    if (!p || !(p->caps & CAP_SERVICE)) return -EPERM;
    if (!out) return -EINVAL;
    uint64_t idx = conn_id & 0xFFFF;
    if (idx >= SHM_MAX_OBJECTS) return -ENOENT;

    spinlock_lock(&g_shm_lock);
    int rc = -ENOENT;
    if (g_obj[idx].in_use && g_obj[idx].type == SHM_CONN &&
        shm_conn_id((int)idx) == conn_id && g_obj[idx].creator_pid == p->pid)
        rc = shm_fill_peer((int)idx, out);
    spinlock_unlock(&g_shm_lock);
    return rc;
}

/* ---- mmap -------------------------------------------------------------- */

int shm_handle_take(int handle, uint64_t **out_frames, size_t *out_frame_count,
                    int *out_can_write, int *out_private) {
    if (handle < 0 || handle >= SHM_MAX_HANDLES) return -EBADF;
    process_t *p = shm_current();
    if (!p) return -EBADF;

    spinlock_lock(&g_shm_lock);
    int rc = -EBADF;
    if (g_handle[handle].in_use && g_handle[handle].owner_pid == p->pid) {
        shm_object_t *o = &g_obj[g_handle[handle].object_index];
        uint64_t *copy = (uint64_t *)kmalloc(o->frame_count * sizeof(uint64_t));
        g_handle[handle].in_use = 0;
        if (!copy) {
            rc = -ENOMEM;
        } else {
            for (size_t i = 0; i < o->frame_count; i++) {
                copy[i] = o->frames[i];
                phys_ref_inc(copy[i]);
            }
            *out_frames      = copy;
            *out_frame_count = o->frame_count;
            *out_can_write   = g_handle[handle].can_write;
            *out_private     = (o->type == SHM_CONN);
            rc = 0;
        }
    }
    spinlock_unlock(&g_shm_lock);
    return rc;
}

/* ---- teardown ---------------------------------------------------------- */

static void shm_drop_connections_locked(uint32_t pid) {
    for (int i = 0; i < SHM_MAX_OBJECTS; i++)
        if (g_obj[i].in_use && g_obj[i].type == SHM_CONN &&
            g_obj[i].peer_pid == pid)
            shm_retire_locked(i);
}

static void shm_drop_handles_locked(uint32_t pid) {
    for (int h = 0; h < SHM_MAX_HANDLES; h++)
        if (g_handle[h].in_use && g_handle[h].owner_pid == pid)
            g_handle[h].in_use = 0;
}

void shm_drop_connections(uint32_t pid) {
    if (!g_shm_inited || pid == 0) return;
    spinlock_lock(&g_shm_lock);
    shm_drop_handles_locked(pid);
    shm_drop_connections_locked(pid);
    spinlock_unlock(&g_shm_lock);
}

void shm_process_exit(uint32_t pid) {
    if (!g_shm_inited || pid == 0) return;
    spinlock_lock(&g_shm_lock);
    shm_drop_handles_locked(pid);
    shm_drop_connections_locked(pid);
    for (int i = 0; i < SHM_MAX_OBJECTS; i++)
        if (g_obj[i].in_use && g_obj[i].name[0] && g_obj[i].creator_pid == pid)
            shm_retire_locked(i);
    spinlock_unlock(&g_shm_lock);
}
