// reg_ipc.h - shared-memory IPC between regsvc and programs that edit the registry.
//
// Same scheme as userctl_ipc.h: an SHM_O_AUTH service, one private segment per
// client, one request slot per segment. Writes need CAP_USERADMIN,
// except below Software/, which any user may change.
//
// The kernel frees a connection only when the client exits and allows 8 per
// user per service, so use this for writing and browsing only. Programs that
// just read settings use reg_open() (reg.h).

#pragma once
#include "libc/libc.h"
#include "libc/string.h"

#define REG_IPC_SHM_NAME         "registry_ipc"
#define REG_IPC_LOCK_TIMEOUT_MS  2000
#define REG_IPC_RESPONSE_WAIT_MS 5000

#define REG_PATH_MAX   64   /* "Session/Autostart/App1"; "" is the root key */
#define REG_NAME_MAX   64
#define REG_VALUE_MAX  512

#define REG_E_NOSERVICE (-1000)  /* regsvc not running or not answering */

typedef enum {
    REG_CMD_RELOAD       = 1,  /* re-read the file from disk                  */
    REG_CMD_KEY_EXISTS   = 2,  /* path                  -> 0 or -ENOENT       */
    REG_CMD_ENUM_KEYS    = 3,  /* path, index           -> name (subkey)      */
    REG_CMD_ENUM_VALUES  = 4,  /* path, index           -> name, value        */
    REG_CMD_GET          = 5,  /* path, name            -> value              */
    REG_CMD_SET          = 6,  /* path, name, value     (creates the key)     */
    REG_CMD_DELETE_VALUE = 7,  /* path, name                                  */
    REG_CMD_CREATE_KEY   = 8,  /* path                                        */
    REG_CMD_DELETE_KEY   = 9,  /* path                  (and all its subkeys) */
} reg_cmd_t;

typedef struct {
    int      cmd;
    uint32_t index;
    char     path[REG_PATH_MAX];
    char     name[REG_NAME_MAX];
    char     value[REG_VALUE_MAX];
} reg_request_t;

typedef struct {
    int  status;                 /* 0 on success, -errno otherwise */
    char name[REG_NAME_MAX];
    char value[REG_VALUE_MAX];
} reg_response_t;

typedef enum {
    REG_SLOT_IDLE            = 0,
    REG_SLOT_REQUEST_PENDING = 1,
    REG_SLOT_RESPONSE_READY  = 2,
    REG_SLOT_PROCESSING      = 3,
    REG_SLOT_ABANDONED       = 4,
} reg_slot_state_t;

typedef struct {
    volatile uint32_t lock;   /* clients only */
    volatile uint32_t state;  /* reg_slot_state_t */
    reg_request_t     req;
    reg_response_t    resp;
} reg_shm_t;

static inline uint32_t reg_get_state(reg_shm_t *shm) {
    return __atomic_load_n(&shm->state, __ATOMIC_ACQUIRE);
}

static inline void reg_set_state(reg_shm_t *shm, uint32_t s) {
    __atomic_store_n(&shm->state, s, __ATOMIC_RELEASE);
}

static inline int reg_transition(reg_shm_t *shm, uint32_t from, uint32_t to) {
    uint32_t expected = from;
    return __atomic_compare_exchange_n(&shm->state, &expected, to,
                                       0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* Maps the service mailbox. Returns NULL when regsvc is not running.
 * Attach once per process and keep the pointer. */
static inline reg_shm_t *reg_attach(void) {
    int h = shm_open(REG_IPC_SHM_NAME, O_RDWR | SHM_O_AUTH, 0, 0);
    if (h < 0) return NULL;
    void *m = mmap(NULL, sizeof(reg_shm_t), PROT_R | PROT_W, MAP_SHARED, h);
    return (m == MAP_FAILED) ? NULL : (reg_shm_t *)m;
}

/* One round trip. Returns resp->status, or REG_E_NOSERVICE. */
static inline int reg_call(reg_shm_t *shm, const reg_request_t *req,
                           reg_response_t *out) {
    if (!shm) return REG_E_NOSERVICE;

    uint64_t deadline = time_ms() + REG_IPC_LOCK_TIMEOUT_MS;
    for (;;) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&shm->lock, &expected, 1, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            break;
        if (time_ms() >= deadline) return REG_E_NOSERVICE;
        yield();
    }

    int got = 0;
    deadline = time_ms() + REG_IPC_LOCK_TIMEOUT_MS;
    while (reg_get_state(shm) != REG_SLOT_IDLE && time_ms() < deadline) yield();

    if (reg_get_state(shm) == REG_SLOT_IDLE) {
        memcpy(&shm->req, req, sizeof(*req));
        reg_set_state(shm, REG_SLOT_REQUEST_PENDING);

        deadline = time_ms() + REG_IPC_RESPONSE_WAIT_MS;
        for (;;) {
            uint32_t state = reg_get_state(shm);
            if (state == REG_SLOT_RESPONSE_READY) {
                memcpy(out, &shm->resp, sizeof(*out));
                reg_set_state(shm, REG_SLOT_IDLE);
                got = 1;
                break;
            }
            if (time_ms() >= deadline) {
                /* Give the slot up without letting the next call overwrite a
                 * request the service is still working on. */
                if (reg_transition(shm, REG_SLOT_REQUEST_PENDING, REG_SLOT_IDLE) ||
                    reg_transition(shm, REG_SLOT_PROCESSING, REG_SLOT_ABANDONED))
                    break;
                if (reg_get_state(shm) != REG_SLOT_RESPONSE_READY) break;
            }
            yield();
        }
    }
    __atomic_store_n(&shm->lock, 0, __ATOMIC_RELEASE);

    return got ? out->status : REG_E_NOSERVICE;
}

/* Convenience wrapper; path / name / value may be NULL. */
static inline int reg_request(reg_shm_t *shm, int cmd, const char *path,
                              const char *name, const char *value,
                              uint32_t index, reg_response_t *out) {
    reg_request_t req;
    memset(&req, 0, sizeof(req));
    req.cmd = cmd;
    req.index = index;
    if (path)  strlcpy(req.path, path, sizeof(req.path));
    if (name)  strlcpy(req.name, name, sizeof(req.name));
    if (value) strlcpy(req.value, value, sizeof(req.value));
    memset(out, 0, sizeof(*out));
    return reg_call(shm, &req, out);
}

static inline int reg_set_value(reg_shm_t *shm, const char *path,
                                const char *name, const char *value) {
    reg_response_t resp;
    return reg_request(shm, REG_CMD_SET, path, name, value, 0, &resp);
}
