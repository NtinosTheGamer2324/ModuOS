// audiod_ipc.h - shared-memory protocol between audiod and its clients.
//
// Same shape as netd_ipc.h / wm_protocol.h: audiod creates one control
// mailbox segment (a single spinlock-guarded request/response slot), clients
// attach to it by name. OPEN_STREAM makes audiod create a dedicated segment
// per stream, the way mdw does per window; it holds an SPSC ring of PCM that
// the client writes and audiod mixes into the kernel sound card.
//
// Client side:
//   audiod_shm_t *mb = audiod_connect(3000);
//   audiod_client_stream_t st;
//   audiod_stream_open(mb, 44100, 2, AUDIOD_CARD_DEFAULT, &st); // or a card index
//   audiod_stream_write_all(&st, frames, n);   // interleaved S16_LE
//   audiod_stream_drain(&st, 2000);
//   audiod_stream_close(mb, &st);
//
// audiod serves every $/dev/sound/cardN at once (like PulseAudio sinks): each
// stream plays on one card, picked at open time (or the default card) and
// movable later with AUDIOD_CMD_MOVE_STREAM. Cards are mixed independently.
//
// Lifetime: audiod owns every segment it creates and unlinks them when a
// stream is closed or its client process dies. The kernel also unlinks them
// if audiod itself dies.

#pragma once
#include "libc/libc.h"

#define AUDIOD_IPC_SHM_NAME     "audiod_ipc"
#define AUDIOD_LOCK_TIMEOUT_MS  2000
#define AUDIOD_CALL_TIMEOUT_MS  3000

#define AUDIOD_MAX_STREAMS      16
#define AUDIOD_MAX_CARDS        8
#define AUDIOD_CARD_DEFAULT     (-1)
#define AUDIOD_RATE_MIN         4000u
#define AUDIOD_RATE_MAX         192000u

/* Power of two; free-running head/tail indices rely on it. */
#define AUDIOD_RING_FRAMES      32768u
#define AUDIOD_RING_MAX_CH      2u
#define AUDIOD_STREAM_MAGIC     0x31534441u /* "ADS1" */

#define AUDIOD_VOL_UNITY        256u

#define AUDIOD_CMD_OPEN_STREAM  1
#define AUDIOD_CMD_CLOSE_STREAM 2
#define AUDIOD_CMD_SET_VOLUME   3 /* stream_id != 0: that stream; stream_id 0:
                                     card master (card < 0 = every card) */
#define AUDIOD_CMD_GET_INFO     4 /* daemon summary */
#define AUDIOD_CMD_GET_CARD     5 /* per-card details for req.card */
#define AUDIOD_CMD_SET_DEFAULT  6 /* req.card becomes the default card */
#define AUDIOD_CMD_MOVE_STREAM  7 /* stream_id -> req.card */
#define AUDIOD_CMD_LIST_STREAMS 8 /* returns the active stream with the smallest
                                     id > req.stream_id (0 = start); success = 0
                                     when there are no more. Walk them all:
                                     after = 0; while (found) after = resp.stream_id */

typedef struct {
    int      cmd;
    uint32_t pid;        /* OPEN_STREAM: reported so audiod can reap on death */
    uint32_t rate;       /* OPEN_STREAM */
    uint16_t channels;   /* OPEN_STREAM: 1 or 2 */
    int32_t  card;       /* OPEN_STREAM/MOVE_STREAM/GET_CARD/SET_DEFAULT/SET_VOLUME */
    uint32_t stream_id;  /* CLOSE_STREAM, SET_VOLUME, MOVE_STREAM */
    uint32_t volume;     /* SET_VOLUME: 0..AUDIOD_VOL_UNITY */
} audiod_request_t;

typedef struct {
    int      success;
    char     message[48];

    /* OPEN_STREAM / MOVE_STREAM: the card the stream ended up on */
    int32_t  card;
    uint32_t stream_id;
    char     shm_name[64];
    uint64_t shm_size;

    /* GET_INFO */
    int32_t  default_card;
    uint32_t card_count;     /* cards currently present */
    uint32_t active_streams;

    /* GET_CARD */
    uint32_t mix_rate;
    uint16_t mix_channels;
    uint32_t master_volume;
    uint32_t card_streams;
    char     driver[32];
    char     card_name[32];

    /* LIST_STREAMS (stream_id and card above are filled too) */
    uint32_t stream_pid;
    uint32_t stream_rate;
    uint32_t stream_volume;    /* 0..AUDIOD_VOL_UNITY */
    uint32_t stream_underruns;
    uint16_t stream_channels;
} audiod_response_t;

typedef enum {
    AUDIOD_SLOT_IDLE            = 0,
    AUDIOD_SLOT_REQUEST_PENDING = 1,
    AUDIOD_SLOT_RESPONSE_READY  = 2,
    AUDIOD_SLOT_PROCESSING      = 3,
    AUDIOD_SLOT_ABANDONED       = 4,
} audiod_slot_state_t;

typedef struct {
    volatile uint32_t lock;
    volatile uint32_t state;
    audiod_request_t  req;
    audiod_response_t resp;
} audiod_shm_t;

/* One per stream. The client is the only writer of head and data, audiod the
 * only writer of tail and underruns; volume may be written by either. */
typedef struct {
    uint32_t magic;
    uint32_t rate;
    uint32_t channels;
    uint32_t ring_frames;
    volatile uint32_t head;      /* frames written, free-running */
    volatile uint32_t tail;      /* frames consumed, free-running */
    volatile uint32_t volume;
    volatile uint32_t underruns; /* audiod ran dry while the stream was open */
    int16_t data[AUDIOD_RING_FRAMES * AUDIOD_RING_MAX_CH];
} audiod_stream_t;

// ── Mailbox helpers (identical discipline to netd_ipc.h) ──────────────

static inline int audiod_lock_try(audiod_shm_t *shm) {
    uint32_t expected = 0;
    return __atomic_compare_exchange_n(&shm->lock, &expected, 1, 0,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static inline int audiod_lock(audiod_shm_t *shm, uint32_t timeout_ms) {
    uint64_t deadline = time_ms() + timeout_ms;
    while (!audiod_lock_try(shm)) {
        if (time_ms() >= deadline) return -1;
        yield();
    }
    return 0;
}

static inline void audiod_unlock(audiod_shm_t *shm) {
    __atomic_store_n(&shm->lock, 0, __ATOMIC_RELEASE);
}

static inline audiod_slot_state_t audiod_get_state(audiod_shm_t *shm) {
    return (audiod_slot_state_t)__atomic_load_n(&shm->state, __ATOMIC_ACQUIRE);
}

static inline void audiod_set_state(audiod_shm_t *shm, audiod_slot_state_t s) {
    __atomic_store_n(&shm->state, (uint32_t)s, __ATOMIC_RELEASE);
}

static inline int audiod_transition(audiod_shm_t *shm, audiod_slot_state_t from,
                                    audiod_slot_state_t to) {
    uint32_t expected = (uint32_t)from;
    return __atomic_compare_exchange_n(&shm->state, &expected, (uint32_t)to, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static inline audiod_shm_t *audiod_connect(uint32_t timeout_ms) {
    uint64_t deadline = time_ms() + timeout_ms;
    for (;;) {
        int h = shm_open(AUDIOD_IPC_SHM_NAME, O_RDWR, 0, 0);
        if (h >= 0) {
            void *p = mmap(NULL, sizeof(audiod_shm_t), PROT_R | PROT_W, MAP_SHARED, h);
            return p == MAP_FAILED ? NULL : (audiod_shm_t *)p;
        }
        if (time_ms() >= deadline) return NULL;
        yield();
    }
}

/* 0 on success (*out filled), -1 on timeout. */
static inline int audiod_call(audiod_shm_t *shm, const audiod_request_t *req,
                              audiod_response_t *out, uint32_t wait_ms) {
    if (audiod_lock(shm, AUDIOD_LOCK_TIMEOUT_MS) != 0) return -1;

    uint64_t idle_deadline = time_ms() + AUDIOD_LOCK_TIMEOUT_MS;
    while (audiod_get_state(shm) != AUDIOD_SLOT_IDLE) {
        if (time_ms() >= idle_deadline) {
            audiod_unlock(shm);
            return -1;
        }
        yield();
    }

    memcpy(&shm->req, req, sizeof(*req));
    audiod_set_state(shm, AUDIOD_SLOT_REQUEST_PENDING);

    uint64_t deadline = time_ms() + wait_ms;
    int got = 0;
    while (time_ms() < deadline) {
        if (audiod_get_state(shm) == AUDIOD_SLOT_RESPONSE_READY) {
            got = 1;
            break;
        }
        yield();
    }

    if (got) {
        memcpy(out, &shm->resp, sizeof(*out));
        audiod_set_state(shm, AUDIOD_SLOT_IDLE);
    } else {
        for (;;) {
            audiod_slot_state_t st = audiod_get_state(shm);
            if (st == AUDIOD_SLOT_RESPONSE_READY) {
                memcpy(out, &shm->resp, sizeof(*out));
                audiod_set_state(shm, AUDIOD_SLOT_IDLE);
                got = 1;
                break;
            }
            if (st == AUDIOD_SLOT_REQUEST_PENDING &&
                audiod_transition(shm, AUDIOD_SLOT_REQUEST_PENDING, AUDIOD_SLOT_IDLE)) break;
            if (st == AUDIOD_SLOT_PROCESSING &&
                audiod_transition(shm, AUDIOD_SLOT_PROCESSING, AUDIOD_SLOT_ABANDONED)) break;
            if (st == AUDIOD_SLOT_ABANDONED || st == AUDIOD_SLOT_IDLE) break;
        }
    }
    audiod_unlock(shm);
    return got ? 0 : -1;
}

// ── Stream ring (client side) ─────────────────────────────────────────

typedef struct {
    audiod_stream_t *ring;
    uint32_t id;
    uint32_t channels;
    int32_t card;
} audiod_client_stream_t;

/* card: a card index, or AUDIOD_CARD_DEFAULT. 0 on success. */
static inline int audiod_stream_open(audiod_shm_t *mb, uint32_t rate, uint16_t channels,
                                     int32_t card, audiod_client_stream_t *out) {
    audiod_request_t req;
    audiod_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = AUDIOD_CMD_OPEN_STREAM;
    req.pid = (uint32_t)getpid();
    req.rate = rate;
    req.channels = channels;
    req.card = card;

    if (audiod_call(mb, &req, &resp, AUDIOD_CALL_TIMEOUT_MS) != 0 || !resp.success) return -1;

    int h = shm_open(resp.shm_name, O_RDWR, 0, 0);
    if (h < 0) return -1;
    void *p = mmap(NULL, (size_t)resp.shm_size, PROT_R | PROT_W, MAP_SHARED, h);
    if (p == MAP_FAILED) return -1;

    out->ring = (audiod_stream_t *)p;
    out->id = resp.stream_id;
    out->channels = channels;
    out->card = resp.card;
    return 0;
}

/* Non-blocking: returns frames accepted (may be fewer than offered). */
static inline uint32_t audiod_stream_write(audiod_client_stream_t *st, const int16_t *frames,
                                           uint32_t count) {
    audiod_stream_t *r = st->ring;
    uint32_t head = __atomic_load_n(&r->head, __ATOMIC_RELAXED);
    uint32_t tail = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
    uint32_t space = r->ring_frames - (head - tail);
    if (count > space) count = space;

    for (uint32_t i = 0; i < count; i++) {
        uint32_t slot = (head + i) & (r->ring_frames - 1u);
        for (uint32_t c = 0; c < st->channels; c++)
            r->data[(size_t)slot * st->channels + c] = frames[(size_t)i * st->channels + c];
    }
    __atomic_store_n(&r->head, head + count, __ATOMIC_RELEASE);
    return count;
}

/* Sleeps instead of spin-yielding: a client that busy-waits for ring space
 * steals CPU from audiod and the sound driver, which is what makes playback
 * stutter. */
static inline void audiod_nap_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = (long)ms * 1000000L;
    thrd_sleep(&ts, NULL);
}

/* Blocks until everything is queued; -1 if audiod stops draining for 2 s. */
static inline int audiod_stream_write_all(audiod_client_stream_t *st, const int16_t *frames,
                                          uint32_t count) {
    uint32_t done = 0;
    uint64_t last_progress = time_ms();
    while (done < count) {
        uint32_t n = audiod_stream_write(st, frames + (size_t)done * st->channels, count - done);
        if (n) {
            done += n;
            last_progress = time_ms();
        } else {
            if (time_ms() - last_progress > 2000) return -1;
            audiod_nap_ms(2);
        }
    }
    return 0;
}

/* Waits until audiod has consumed everything written so far. */
static inline int audiod_stream_drain(audiod_client_stream_t *st, uint32_t timeout_ms) {
    uint64_t deadline = time_ms() + timeout_ms;
    while (time_ms() < deadline) {
        if (__atomic_load_n(&st->ring->tail, __ATOMIC_ACQUIRE) ==
            __atomic_load_n(&st->ring->head, __ATOMIC_ACQUIRE)) return 0;
        audiod_nap_ms(2);
    }
    return -1;
}

static inline void audiod_stream_close(audiod_shm_t *mb, audiod_client_stream_t *st) {
    audiod_request_t req;
    audiod_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = AUDIOD_CMD_CLOSE_STREAM;
    req.stream_id = st->id;
    audiod_call(mb, &req, &resp, AUDIOD_CALL_TIMEOUT_MS);
    munmap(st->ring, sizeof(audiod_stream_t));
    st->ring = NULL;
}

/* Moves a live stream to another card without reopening it. 0 on success. */
static inline int audiod_stream_move(audiod_shm_t *mb, audiod_client_stream_t *st, int32_t card) {
    audiod_request_t req;
    audiod_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = AUDIOD_CMD_MOVE_STREAM;
    req.stream_id = st->id;
    req.card = card;
    if (audiod_call(mb, &req, &resp, AUDIOD_CALL_TIMEOUT_MS) != 0 || !resp.success) return -1;
    st->card = resp.card;
    return 0;
}

static inline int audiod_set_default_card(audiod_shm_t *mb, int32_t card) {
    audiod_request_t req;
    audiod_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = AUDIOD_CMD_SET_DEFAULT;
    req.card = card;
    return (audiod_call(mb, &req, &resp, AUDIOD_CALL_TIMEOUT_MS) == 0 && resp.success) ? 0 : -1;
}

/* Fills *out with GET_INFO (card < 0) or GET_CARD (card >= 0). 0 on success. */
static inline int audiod_query(audiod_shm_t *mb, int32_t card, audiod_response_t *out) {
    audiod_request_t req;
    memset(&req, 0, sizeof(req));
    req.cmd = card < 0 ? AUDIOD_CMD_GET_INFO : AUDIOD_CMD_GET_CARD;
    req.card = card;
    return (audiod_call(mb, &req, out, AUDIOD_CALL_TIMEOUT_MS) == 0 && out->success) ? 0 : -1;
}

/* SET_VOLUME: stream_id != 0 sets that stream; stream_id 0 sets a card master
 * (card < 0 = every card). 0 on success. */
static inline int audiod_set_volume(audiod_shm_t *mb, uint32_t stream_id, int32_t card,
                                    uint32_t volume) {
    audiod_request_t req;
    audiod_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = AUDIOD_CMD_SET_VOLUME;
    req.stream_id = stream_id;
    req.card = card;
    req.volume = volume;
    return (audiod_call(mb, &req, &resp, AUDIOD_CALL_TIMEOUT_MS) == 0 && resp.success) ? 0 : -1;
}

/* Moves any stream (not only your own) to another card. 0 on success. */
static inline int audiod_move_stream_id(audiod_shm_t *mb, uint32_t stream_id, int32_t card) {
    audiod_request_t req;
    audiod_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = AUDIOD_CMD_MOVE_STREAM;
    req.stream_id = stream_id;
    req.card = card;
    return (audiod_call(mb, &req, &resp, AUDIOD_CALL_TIMEOUT_MS) == 0 && resp.success) ? 0 : -1;
}

/* LIST_STREAMS: 0 = *out holds the next stream after after_id (0 = first),
 * 1 = no more streams, -1 = audiod did not answer. */
static inline int audiod_list_next(audiod_shm_t *mb, uint32_t after_id, audiod_response_t *out) {
    audiod_request_t req;
    memset(&req, 0, sizeof(req));
    req.cmd = AUDIOD_CMD_LIST_STREAMS;
    req.stream_id = after_id;
    if (audiod_call(mb, &req, out, AUDIOD_CALL_TIMEOUT_MS) != 0) return -1;
    return out->success ? 0 : 1;
}