// userctl_ipc.h - shared-memory IPC between userctl and its clients.
//
// userFS invoke() proved unreliable for this service, so requests travel
// through a single-slot SHM mailbox, the same scheme netd uses.
//
// The mailbox is an SHM_O_AUTH service: every client gets a private segment
// (nobody else can read passwords or forge replies) and userctl learns the
// caller's uid and capabilities from the kernel. Administrative commands need
// CAP_USERADMIN, held by the caller or proven with an admin account's
// password. LOGIN only reports uid/gid/caps; the client applies them itself
// with setcred().
//
// Server (userctl):
//   shm_open(UCTL_IPC_SHM_NAME, SHM_O_AUTH | O_RDWR | SHM_O_CREAT | SHM_O_EXCL)
//   shm_accept() each client, mmap its segment, then answer
//   UCTL_SLOT_REQUEST_PENDING with RESPONSE_READY.
// Client:
//   uctl_attach() once, then uctl_call() per request.

#pragma once
#include "libc/libc.h"
#include "libc/string.h"

#define UCTL_IPC_SHM_NAME         "userctl_ipc"
#define UCTL_IPC_LOCK_TIMEOUT_MS  2000
#define UCTL_IPC_RESPONSE_WAIT_MS 5000

#define UCTL_NAME_MAX   32
#define UCTL_PASS_MAX   64
#define UCTL_GROUPS_MAX 64

typedef enum {
    UCTL_CMD_GETUSERNAME = 1,  /* intarg = uid                  -> name        */
    UCTL_CMD_LOGIN       = 2,  /* arg_user, arg_pass            -> uid, gid, groups */
    UCTL_CMD_SETPASSWORD = 3,  /* arg_user, arg_pass (old), arg_new
                                * or admin_* instead of the old password       */
    UCTL_CMD_CREATEUSER  = 4,  /* arg_user, arg_pass, admin_*   -> uid
                                * (admin_* not needed while no users exist)    */
    UCTL_CMD_DELETEUSER  = 5,  /* arg_user, admin_*                            */
    UCTL_CMD_LIST_USERS  = 6,  /* intarg = index (0-based)      -> name
                                * -ENOENT once index is past the last user.   */
                               /* No credentials: a login screen needs the names
                                * before anyone has authenticated. Returns the
                                * name only, never uid/gid/groups.              */
    UCTL_CMD_GETCAPS     = 7,  /* arg_user                      -> caps        */
    UCTL_CMD_SETCAPS     = 8,  /* arg_user, intarg = caps, [admin_*]           */
} uctl_cmd_t;

typedef struct {
    int      cmd;
    uint64_t intarg;
    char     arg_user[UCTL_NAME_MAX];
    char     arg_pass[UCTL_PASS_MAX];
    char     arg_new[UCTL_PASS_MAX];
    char     admin_user[UCTL_NAME_MAX];
    char     admin_pass[UCTL_PASS_MAX];
} uctl_request_t;

typedef struct {
    int      status;             /* 0 on success, -errno otherwise */
    uint64_t uid;
    uint64_t gid;
    uint64_t caps;               /* LOGIN, GETCAPS */
    char     name[UCTL_NAME_MAX];
    char     groups[UCTL_GROUPS_MAX];
} uctl_response_t;

typedef enum {
    UCTL_SLOT_IDLE            = 0,
    UCTL_SLOT_REQUEST_PENDING = 1,
    UCTL_SLOT_RESPONSE_READY  = 2,
    UCTL_SLOT_PROCESSING      = 3,
    UCTL_SLOT_ABANDONED       = 4,
} uctl_slot_state_t;

typedef struct {
    volatile uint32_t lock;   /* clients only */
    volatile uint32_t state;  /* uctl_slot_state_t */
    uctl_request_t    req;
    uctl_response_t   resp;
} uctl_shm_t;

/* Wipes secrets in a way the optimizer cannot drop. */
static inline void uctl_scrub(void *p, size_t n) {
    volatile unsigned char *v = (volatile unsigned char *)p;
    while (n--) *v++ = 0;
}

static inline int uctl_lock(uctl_shm_t *shm, uint32_t timeout_ms) {
    uint64_t deadline = time_ms() + timeout_ms;
    for (;;) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&shm->lock, &expected, 1, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return 0;
        if (time_ms() >= deadline) return -1;
        yield();
    }
}

static inline void uctl_unlock(uctl_shm_t *shm) {
    __atomic_store_n(&shm->lock, 0, __ATOMIC_RELEASE);
}

static inline uctl_slot_state_t uctl_get_state(uctl_shm_t *shm) {
    return (uctl_slot_state_t)__atomic_load_n(&shm->state, __ATOMIC_ACQUIRE);
}

static inline void uctl_set_state(uctl_shm_t *shm, uctl_slot_state_t s) {
    __atomic_store_n(&shm->state, (uint32_t)s, __ATOMIC_RELEASE);
}

static inline int uctl_transition(uctl_shm_t *shm, uctl_slot_state_t from,
                                  uctl_slot_state_t to) {
    uint32_t expected = (uint32_t)from;
    return __atomic_compare_exchange_n(&shm->state, &expected, (uint32_t)to,
                                       0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* Maps the service mailbox. Returns NULL when userctl is not running. */
static inline uctl_shm_t *uctl_attach(void) {
    int h = shm_open(UCTL_IPC_SHM_NAME, O_RDWR | SHM_O_AUTH, 0, 0);
    if (h < 0) return NULL;
    void *m = mmap(NULL, sizeof(uctl_shm_t), PROT_R | PROT_W, MAP_SHARED, h);
    return (m == MAP_FAILED) ? NULL : (uctl_shm_t *)m;
}

/* One round trip. Returns resp->status, or -1 if the mailbox stayed busy or
 * the service never answered. Timed-out requests remain reserved until the
 * service retires its private copy, preventing the next caller overwriting it. */
static inline int uctl_call(uctl_shm_t *shm, const uctl_request_t *req,
                            uctl_response_t *out) {
    if (uctl_lock(shm, UCTL_IPC_LOCK_TIMEOUT_MS) != 0) return -1;

    uint64_t idle_deadline = time_ms() + UCTL_IPC_LOCK_TIMEOUT_MS;
    while (uctl_get_state(shm) != UCTL_SLOT_IDLE) {
        if (time_ms() >= idle_deadline) {
            uctl_unlock(shm);
            return -1;
        }
        yield();
    }

    memcpy(&shm->req, req, sizeof(*req));
    uctl_set_state(shm, UCTL_SLOT_REQUEST_PENDING);

    uint64_t deadline = time_ms() + UCTL_IPC_RESPONSE_WAIT_MS;
    int got = 0;
    while (time_ms() < deadline) {
        if (uctl_get_state(shm) == UCTL_SLOT_RESPONSE_READY) { got = 1; break; }
        yield();
    }

    if (got) {
        memcpy(out, &shm->resp, sizeof(*out));
        uctl_set_state(shm, UCTL_SLOT_IDLE);
    } else {
        for (;;) {
            uctl_slot_state_t state = uctl_get_state(shm);
            if (state == UCTL_SLOT_RESPONSE_READY) {
                memcpy(out, &shm->resp, sizeof(*out));
                uctl_set_state(shm, UCTL_SLOT_IDLE);
                got = 1;
                break;
            }
            if (state == UCTL_SLOT_REQUEST_PENDING &&
                uctl_transition(shm, UCTL_SLOT_REQUEST_PENDING,
                                UCTL_SLOT_IDLE)) {
                uctl_scrub(&shm->req, sizeof(shm->req));
                break;
            }
            if (state == UCTL_SLOT_PROCESSING &&
                uctl_transition(shm, UCTL_SLOT_PROCESSING,
                                UCTL_SLOT_ABANDONED)) break;
            if (state == UCTL_SLOT_ABANDONED || state == UCTL_SLOT_IDLE) break;
        }
    }
    uctl_unlock(shm);

    return got ? out->status : -1;
}

/* uid -> username. Returns 0 on success. */
static inline int uctl_name_of_uid(uctl_shm_t *shm, uint64_t uid,
                                   char *out, size_t out_sz) {
    uctl_request_t req;
    uctl_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = UCTL_CMD_GETUSERNAME;
    req.intarg = uid;
    if (uctl_call(shm, &req, &resp) != 0) return -1;
    strlcpy(out, resp.name, out_sz);
    return 0;
}

/* index-th username (0-based). Returns 0 on success, -ENOENT past the end,
 * other negative values on IPC failure. Loop until non-zero to enumerate. */
static inline int uctl_list_users(uctl_shm_t *shm, uint64_t index,
                                  char *out, size_t out_sz) {
    uctl_request_t req;
    uctl_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = UCTL_CMD_LIST_USERS;
    req.intarg = index;
    int rc = uctl_call(shm, &req, &resp);
    if (rc != 0) return rc;
    strlcpy(out, resp.name, out_sz);
    return 0;
}