/*
 * audiod - userland audio daemon.
 *
 * Serves every $/dev/sound/cardN at once, like PulseAudio sinks. Each card is
 * mixed independently at its own native format; each client stream plays on
 * one card, chosen when it is opened (or the default card) and movable at
 * runtime. The kernel only routes PCM, so resampling, channel mapping,
 * volume and mixing all happen here. Clients talk over shared memory, see
 * audiod_ipc.h.
 *
 * Usage: audiod
 */

#include "libc/libc.h"
#include "../include/moduos/drivers/sound/sound.h"
#include "audiod_ipc.h"

#define AUDIOD_MIX_FRAMES      512u
#define AUDIOD_LEAD_US         160000u  /* how far ahead of the hardware we stay (the
                                           drivers' DMA ring holds ~340 ms) */
#define AUDIOD_LOW_US          40000u   /* below this, stop waiting for a slow stream */
#define AUDIOD_MAX_CHUNKS      8        /* chunks mixed per card per loop pass */
#define AUDIOD_PREBUF_FRAMES   4096u    /* a stream starts once this much is queued... */
#define AUDIOD_PREBUF_MS       80u      /* ...or its first data has waited this long */
#define AUDIOD_IDLE_NAP_MS     1u
#define AUDIOD_IDLE_CLOSE_MS   2000u
#define AUDIOD_CARD_RETRY_MS   500u
#define AUDIOD_RESCAN_MS       2000u
#define AUDIOD_REAP_INTERVAL   1000u
#define AUDIOD_WRITE_STALL_MS  1500u   /* card accepts nothing for this long = dead */

/* process_state_t values from the kernel's process_new.h. */

typedef struct {
    int16_t l;
    int16_t r;
} audiod_frame_t;

typedef struct {
    int present;
    int index;
    int fd;
    uint32_t mix_rate;
    uint16_t mix_channels;
    uint32_t master_volume;
    char driver[SOUND_DRIVER_NAME_LEN];
    char name[SOUND_CARD_NAME_LEN];

    uint64_t play_end_us;
    uint64_t play_base_us;   /* play_end_us = base + frames/rate, no per-write rounding drift */
    uint64_t play_frames;
    uint64_t last_audio_ms;
    uint64_t retry_ms;

    /* Mixed PCM the driver has not accepted yet. Writes never block the
     * daemon: whatever the card refuses stays here and is retried next pass. */
    int16_t  pend[AUDIOD_MIX_FRAMES * 2];
    uint32_t pend_frames;
    uint32_t pend_off;
    int      stalled;
    uint64_t stall_since_ms;
} audiod_card_t;

typedef struct {
    int active;
    int card;
    uint32_t id;
    uint32_t owner_pid;
    uint32_t channels;  /* kept locally: the shared header is client-writable */
    uint32_t rate;
    char shm_name[64];
    audiod_stream_t *ring;
    size_t ring_size;

    /* Linear resampler: a/b are the source frames being interpolated, frac
     * is the 16.16 position between them. */
    audiod_frame_t a;
    audiod_frame_t b;
    uint32_t have;
    uint32_t frac;
    uint32_t step;

    /* Prebuffering: don't start (or restart after a dry spell) until a cushion
     * is queued, otherwise a slow producer turns into constant stutter. */
    int      playing;
    uint64_t wait_since_ms;
} audiod_slot_t;

static struct {
    audiod_shm_t *mailbox;
    audiod_card_t cards[AUDIOD_MAX_CARDS];
    audiod_slot_t streams[AUDIOD_MAX_STREAMS];
    uint32_t next_id;
    int default_card;

    uint64_t last_reap_ms;
    uint64_t last_scan_ms;

    /* Scratch for the card currently being mixed. */
    int32_t acc[AUDIOD_MIX_FRAMES * 2];
    uint8_t pkt[sizeof(sound_write_req_t) + AUDIOD_MIX_FRAMES * 2 * sizeof(int16_t)];
} g;

static void audiod_hdr_init(sound_hdr_t *h, uint32_t cmd, uint32_t size) {
    h->magic = SOUND_ABI_MAGIC;
    h->abi_version = SOUND_ABI_VERSION;
    h->cmd = cmd;
    h->size_bytes = size;
    h->status = 0;
}

static void audiod_copy_str(char *dst, size_t cap, const char *src) {
    size_t i = 0;
    for (; i + 1 < cap && src[i]; i++) dst[i] = src[i];
    dst[i] = '\0';
}

/* ── Cards ──────────────────────────────────────────────────────────── */

static void audiod_card_path(int index, char *buf, size_t cap) {
    snprintf(buf, cap, "$/dev/sound/card%d", index);
}

static int audiod_card_query(int fd, sound_info_resp_t *info) {
    sound_hdr_t req;
    audiod_hdr_init(&req, SOUND_CMD_GET_INFO, sizeof(req));
    memset(info, 0, sizeof(*info));

    ssize_t r = invoke(fd, &req, sizeof(req), info, sizeof(*info));
    if (r < (ssize_t)sizeof(*info) || info->hdr.magic != SOUND_ABI_MAGIC) return -1;
    return info->hdr.status == SOUND_OK ? 0 : -1;
}

static audiod_card_t *audiod_card_get(int index) {
    if (index < 0 || index >= AUDIOD_MAX_CARDS || !g.cards[index].present) return NULL;
    return &g.cards[index];
}

static uint32_t audiod_card_count(void) {
    uint32_t n = 0;
    for (int i = 0; i < AUDIOD_MAX_CARDS; i++) n += g.cards[i].present ? 1u : 0u;
    return n;
}

static uint32_t audiod_card_stream_count(int index) {
    uint32_t n = 0;
    for (int i = 0; i < AUDIOD_MAX_STREAMS; i++)
        n += (g.streams[i].active && g.streams[i].card == index) ? 1u : 0u;
    return n;
}

/* Reads a card's native format; its mix format follows it. Returns 1 if the
 * card is present and usable. */
static int audiod_card_probe(int index) {
    char path[48];
    audiod_card_path(index, path, sizeof(path));

    int fd = open(path, O_RDWR, 0);
    if (fd < 0) return 0;

    sound_info_resp_t info;
    int rc = audiod_card_query(fd, &info);
    close(fd);
    if (rc != 0 || !(info.format_mask & SOUND_FMT_MASK(SOUND_FMT_S16_LE))) return 0;

    audiod_card_t *c = &g.cards[index];
    memset(c, 0, sizeof(*c));
    c->present = 1;
    c->index = index;
    c->fd = -1;
    c->master_volume = AUDIOD_VOL_UNITY;
    c->mix_rate = info.cur_rate ? info.cur_rate : info.rate_max;
    c->mix_channels = info.cur_channels ? info.cur_channels : 2;
    if (info.max_channels && c->mix_channels > info.max_channels)
        c->mix_channels = info.max_channels;
    if (c->mix_channels > 2) c->mix_channels = 2;

    info.driver[SOUND_DRIVER_NAME_LEN - 1] = '\0';
    info.name[SOUND_CARD_NAME_LEN - 1] = '\0';
    audiod_copy_str(c->driver, sizeof(c->driver), info.driver);
    audiod_copy_str(c->name, sizeof(c->name), info.name);

    printf("audiod: card%d [%s/%s] %u Hz, %u ch\n", index, c->driver, c->name, c->mix_rate,
           c->mix_channels);
    if (g.default_card < 0) g.default_card = index;
    return 1;
}

static void audiod_cards_scan(uint64_t now_ms) {
    if (now_ms - g.last_scan_ms < AUDIOD_RESCAN_MS) return;
    g.last_scan_ms = now_ms;

    /* Every failed open() costs a round trip to the kernel and stalls the
     * mailbox, so only look for the next card after the highest known one
     * (the initial scan in md_main already covered every index). */
    int top = -1;
    for (int i = 0; i < AUDIOD_MAX_CARDS; i++)
        if (g.cards[i].present) top = i;
    if (top + 1 < AUDIOD_MAX_CARDS) audiod_card_probe(top + 1);
}

/* A card is only held while it has audio: the driver keeps its stream
 * running until the owning handle closes. */
static int audiod_card_acquire(audiod_card_t *c, uint64_t now_ms) {
    if (c->fd >= 0) return 0;
    if (now_ms < c->retry_ms) return -1;

    char path[48];
    audiod_card_path(c->index, path, sizeof(path));
    c->fd = open(path, O_RDWR, 0);
    if (c->fd < 0) {
        c->retry_ms = now_ms + AUDIOD_CARD_RETRY_MS;
        return -1;
    }
    c->last_audio_ms = now_ms;   /* don't let the idle timer close it right away */
    return 0;
}

static void audiod_card_release(audiod_card_t *c) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->play_end_us = 0;
    c->play_base_us = 0;
    c->play_frames = 0;
    c->pend_frames = 0;
    c->pend_off = 0;
    c->stalled = 0;
}

/* Pushes c->pend to the driver without ever waiting for it. Returns 0 if the
 * card is healthy (pend may still hold a remainder), -1 if it is dead. */
static int audiod_card_flush(audiod_card_t *c) {
    sound_write_req_t *req = (sound_write_req_t *)g.pkt;

    while (c->pend_off < c->pend_frames) {
        uint32_t n = c->pend_frames - c->pend_off;
        size_t nbytes = (size_t)n * c->mix_channels * sizeof(int16_t);
        size_t ntotal = sizeof(*req) + nbytes;

        audiod_hdr_init(&req->hdr, SOUND_CMD_WRITE_SOUND, (uint32_t)ntotal);
        req->rate = c->mix_rate;
        req->channels = c->mix_channels;
        req->format = SOUND_FMT_S16_LE;
        req->frame_count = n;
        memcpy(req->data, c->pend + (size_t)c->pend_off * c->mix_channels, nbytes);

        sound_write_resp_t resp;
        memset(&resp, 0, sizeof(resp));
        ssize_t r = invoke(c->fd, req, ntotal, &resp, sizeof(resp));
        if (r < (ssize_t)sizeof(resp) || resp.hdr.magic != SOUND_ABI_MAGIC ||
            resp.hdr.status != SOUND_OK) return -1;

        uint64_t now_ms = time_ms();
        uint32_t acc = resp.frames_accepted > n ? n : resp.frames_accepted;

        if (acc == 0) {
            if (!c->stalled) {
                c->stalled = 1;
                c->stall_since_ms = now_ms;
            } else if (now_ms - c->stall_since_ms > AUDIOD_WRITE_STALL_MS) {
                return -1;
            }
            return 0;   /* driver buffer full: try again next pass */
        }

        c->stalled = 0;
        c->pend_off += acc;

        /* Track what the hardware has been given, not what we mixed. */
        uint64_t now_us = now_ms * 1000u;
        if (c->play_end_us < now_us) {   /* hardware ran dry: restart the clock */
            c->play_base_us = now_us;
            c->play_frames = 0;
        }
        c->play_frames += acc;
        c->play_end_us = c->play_base_us + c->play_frames * 1000000u / c->mix_rate;
    }

    c->pend_frames = 0;
    c->pend_off = 0;
    return 0;
}

/* ── Streams ────────────────────────────────────────────────────────── */

static uint32_t audiod_ring_avail(const audiod_stream_t *r) {
    return __atomic_load_n(&r->head, __ATOMIC_ACQUIRE) -
           __atomic_load_n(&r->tail, __ATOMIC_RELAXED);
}

static int audiod_ring_pop(audiod_slot_t *s, audiod_frame_t *f) {
    audiod_stream_t *r = s->ring;
    uint32_t tail = __atomic_load_n(&r->tail, __ATOMIC_RELAXED);
    uint32_t head = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
    if (tail == head) return 0;

    const int16_t *p = &r->data[(size_t)(tail & (AUDIOD_RING_FRAMES - 1u)) * s->channels];
    f->l = p[0];
    f->r = (s->channels > 1) ? p[1] : p[0];
    __atomic_store_n(&r->tail, tail + 1, __ATOMIC_RELEASE);
    return 1;
}

static int16_t audiod_lerp(int16_t a, int16_t b, uint32_t frac) {
    return (int16_t)(a + ((((int64_t)b - a) * (int64_t)frac) >> 16));
}

/* One resampled output frame, or 0 if the stream has run dry. */
static int audiod_stream_next(audiod_slot_t *s, audiod_frame_t *out) {
    while (s->have < 2) {
        audiod_frame_t f;
        if (!audiod_ring_pop(s, &f)) return 0;
        if (s->have == 0) s->a = f;
        else s->b = f;
        s->have++;
    }
    while (s->frac >= 65536u) {
        audiod_frame_t f;
        if (!audiod_ring_pop(s, &f)) return 0;
        s->a = s->b;
        s->b = f;
        s->frac -= 65536u;
    }
    out->l = audiod_lerp(s->a.l, s->b.l, s->frac);
    out->r = audiod_lerp(s->a.r, s->b.r, s->frac);
    s->frac += s->step;
    return 1;
}

/* Re-targets a stream: the step depends on the card's mix rate, and the old
 * resampler history belongs to the previous card's timeline. */
static void audiod_stream_attach(audiod_slot_t *s, audiod_card_t *c) {
    s->card = c->index;
    s->step = (uint32_t)(((uint64_t)s->rate << 16) / c->mix_rate);
    s->have = 0;
    s->frac = 0;
    s->playing = 0;
    s->wait_since_ms = 0;
}

static audiod_slot_t *audiod_stream_find(uint32_t id) {
    for (int i = 0; i < AUDIOD_MAX_STREAMS; i++)
        if (g.streams[i].active && g.streams[i].id == id) return &g.streams[i];
    return NULL;
}

static void audiod_stream_destroy(audiod_slot_t *s) {
    munmap(s->ring, s->ring_size);
    shm_unlink(s->shm_name);
    memset(s, 0, sizeof(*s));
}

static void audiod_fail(audiod_response_t *resp, const char *msg) {
    audiod_copy_str(resp->message, sizeof(resp->message), msg);
}

static int audiod_stream_create(const audiod_request_t *req, audiod_response_t *resp) {
    if (req->rate < AUDIOD_RATE_MIN || req->rate > AUDIOD_RATE_MAX ||
        req->channels < 1 || req->channels > AUDIOD_RING_MAX_CH) {
        audiod_fail(resp, "unsupported format");
        return -1;
    }

    audiod_card_t *c = audiod_card_get(req->card < 0 ? g.default_card : req->card);
    if (!c) {
        audiod_fail(resp, req->card < 0 ? "no sound card" : "no such card");
        return -1;
    }

    audiod_slot_t *s = NULL;
    for (int i = 0; i < AUDIOD_MAX_STREAMS; i++) {
        if (!g.streams[i].active) {
            s = &g.streams[i];
            break;
        }
    }
    if (!s) {
        audiod_fail(resp, "too many streams");
        return -1;
    }

    memset(s, 0, sizeof(*s));
    s->id = g.next_id++;
    snprintf(s->shm_name, sizeof(s->shm_name), "audiod_s%u", s->id);
    s->ring_size = sizeof(audiod_stream_t);

    int h = shm_open(s->shm_name, O_RDWR | SHM_O_CREAT | SHM_O_EXCL, 0666, s->ring_size);
    if (h < 0) {
        audiod_fail(resp, "shm_open failed");
        return -1;
    }
    void *p = mmap(NULL, s->ring_size, PROT_R | PROT_W, MAP_SHARED, h);
    if (p == MAP_FAILED) {
        shm_unlink(s->shm_name);
        audiod_fail(resp, "mmap failed");
        return -1;
    }

    s->ring = (audiod_stream_t *)p;
    s->ring->magic = AUDIOD_STREAM_MAGIC;
    s->ring->rate = req->rate;
    s->ring->channels = req->channels;
    s->ring->ring_frames = AUDIOD_RING_FRAMES;
    s->ring->volume = AUDIOD_VOL_UNITY;
    s->owner_pid = req->pid;
    s->channels = req->channels;
    s->rate = req->rate;
    audiod_stream_attach(s, c);
    s->active = 1;

    resp->card = c->index;
    resp->stream_id = s->id;
    audiod_copy_str(resp->shm_name, sizeof(resp->shm_name), s->shm_name);
    resp->shm_size = s->ring_size;
    return 0;
}

static void audiod_reap_dead_clients(uint64_t now_ms) {
    if (now_ms - g.last_reap_ms < AUDIOD_REAP_INTERVAL) return;
    g.last_reap_ms = now_ms;

    for (int i = 0; i < AUDIOD_MAX_STREAMS; i++) {
        audiod_slot_t *s = &g.streams[i];
        if (!s->active || s->owner_pid == 0) continue;

        /* Signal 0 only checks existence; zombies count as gone. */
        if (kill((int)s->owner_pid, 0) != 0) {
            printf("audiod: client %u gone, closing stream %u\n", s->owner_pid, s->id);
            audiod_stream_destroy(s);
        }
    }
}

/* ── Mailbox ────────────────────────────────────────────────────────── */

static uint32_t audiod_clamp_volume(uint32_t v) {
    return v > AUDIOD_VOL_UNITY ? AUDIOD_VOL_UNITY : v;
}

static void audiod_handle_set_volume(const audiod_request_t *req, audiod_response_t *resp) {
    uint32_t v = audiod_clamp_volume(req->volume);

    if (req->stream_id != 0) {
        audiod_slot_t *s = audiod_stream_find(req->stream_id);
        if (!s) {
            audiod_fail(resp, "no such stream");
            return;
        }
        __atomic_store_n(&s->ring->volume, v, __ATOMIC_RELEASE);
        resp->success = 1;
        return;
    }

    if (req->card < 0) {
        for (int i = 0; i < AUDIOD_MAX_CARDS; i++) g.cards[i].master_volume = v;
        resp->success = 1;
        return;
    }
    audiod_card_t *c = audiod_card_get(req->card);
    if (!c) {
        audiod_fail(resp, "no such card");
        return;
    }
    c->master_volume = v;
    resp->success = 1;
}

static void audiod_handle_list_streams(const audiod_request_t *req, audiod_response_t *resp) {
    audiod_slot_t *best = NULL;
    for (int i = 0; i < AUDIOD_MAX_STREAMS; i++) {
        audiod_slot_t *s = &g.streams[i];
        if (!s->active || !s->ring || s->id <= req->stream_id) continue;
        if (!best || s->id < best->id) best = s;
    }
    if (!best) {
        audiod_fail(resp, "no more streams");
        return;
    }
    resp->success = 1;
    resp->stream_id = best->id;
    resp->card = best->card;
    resp->stream_pid = best->owner_pid;
    resp->stream_rate = best->rate;
    resp->stream_channels = (uint16_t)best->channels;
    resp->stream_volume = __atomic_load_n(&best->ring->volume, __ATOMIC_ACQUIRE);
    resp->stream_underruns = __atomic_load_n(&best->ring->underruns, __ATOMIC_ACQUIRE);
    for (int i = 0; i < AUDIOD_MAX_STREAMS; i++)
        resp->active_streams += g.streams[i].active ? 1u : 0u;
}

static void audiod_handle_request(const audiod_request_t *req, audiod_response_t *resp) {
    switch (req->cmd) {
    case AUDIOD_CMD_OPEN_STREAM:
        resp->success = (audiod_stream_create(req, resp) == 0);
        break;

    case AUDIOD_CMD_CLOSE_STREAM: {
        audiod_slot_t *s = audiod_stream_find(req->stream_id);
        if (!s) {
            audiod_fail(resp, "no such stream");
            break;
        }
        audiod_stream_destroy(s);
        resp->success = 1;
        break;
    }

    case AUDIOD_CMD_SET_VOLUME:
        audiod_handle_set_volume(req, resp);
        break;

    case AUDIOD_CMD_GET_INFO:
        resp->success = 1;
        resp->default_card = g.default_card;
        resp->card_count = audiod_card_count();
        for (int i = 0; i < AUDIOD_MAX_STREAMS; i++)
            resp->active_streams += g.streams[i].active ? 1u : 0u;
        break;

    case AUDIOD_CMD_GET_CARD: {
        audiod_card_t *c = audiod_card_get(req->card);
        if (!c) {
            audiod_fail(resp, "no such card");
            break;
        }
        resp->success = 1;
        resp->card = c->index;
        resp->mix_rate = c->mix_rate;
        resp->mix_channels = c->mix_channels;
        resp->master_volume = c->master_volume;
        resp->card_streams = audiod_card_stream_count(c->index);
        audiod_copy_str(resp->driver, sizeof(resp->driver), c->driver);
        audiod_copy_str(resp->card_name, sizeof(resp->card_name), c->name);
        break;
    }

    case AUDIOD_CMD_SET_DEFAULT:
        if (!audiod_card_get(req->card)) {
            audiod_fail(resp, "no such card");
            break;
        }
        g.default_card = req->card;
        resp->success = 1;
        break;

    case AUDIOD_CMD_MOVE_STREAM: {
        audiod_slot_t *s = audiod_stream_find(req->stream_id);
        audiod_card_t *c = audiod_card_get(req->card < 0 ? g.default_card : req->card);
        if (!s || !c) {
            audiod_fail(resp, !s ? "no such stream" : "no such card");
            break;
        }
        audiod_stream_attach(s, c);
        resp->card = c->index;
        resp->success = 1;
        break;
    }

    case AUDIOD_CMD_LIST_STREAMS:
        audiod_handle_list_streams(req, resp);
        break;

    default:
        audiod_fail(resp, "unknown command");
        break;
    }
}

static void audiod_service_mailbox(void) {
    audiod_shm_t *mb = g.mailbox;
    if (!audiod_transition(mb, AUDIOD_SLOT_REQUEST_PENDING, AUDIOD_SLOT_PROCESSING)) return;

    audiod_request_t req;
    audiod_response_t resp;
    memcpy(&req, &mb->req, sizeof(req));
    memset(&mb->req, 0, sizeof(mb->req));
    memset(&resp, 0, sizeof(resp));
    audiod_handle_request(&req, &resp);
    memcpy(&mb->resp, &resp, sizeof(resp));

    if (!audiod_transition(mb, AUDIOD_SLOT_PROCESSING, AUDIOD_SLOT_RESPONSE_READY)) {
        memset(&mb->resp, 0, sizeof(mb->resp));
        audiod_transition(mb, AUDIOD_SLOT_ABANDONED, AUDIOD_SLOT_IDLE);
    }
}

/* ── Mixer ──────────────────────────────────────────────────────────── */

/* Cheap check: is there anything queued for this card at all? */
static int audiod_card_has_data(const audiod_card_t *c) {
    for (int i = 0; i < AUDIOD_MAX_STREAMS; i++) {
        const audiod_slot_t *s = &g.streams[i];
        if (s->active && s->card == c->index && audiod_ring_avail(s->ring)) return 1;
    }
    return 0;
}

/* Prebuffer gate. A stream only plays once a cushion is queued (or its first
 * data has waited long enough, so short sounds and file tails still play). */
static int audiod_stream_ready(audiod_slot_t *s, uint64_t now_ms) {
    uint32_t avail = audiod_ring_avail(s->ring);
    if (s->playing) {
        if (avail != 0) return 1;
        s->playing = 0;          /* ran out exactly on a chunk boundary */
    }

    if (avail == 0) {
        s->wait_since_ms = 0;
        return 0;
    }
    if (s->wait_since_ms == 0) s->wait_since_ms = now_ms ? now_ms : 1;
    if (avail >= AUDIOD_PREBUF_FRAMES || now_ms - s->wait_since_ms >= AUDIOD_PREBUF_MS) {
        s->playing = 1;
        return 1;
    }
    return 0;
}

/* Is a playing stream still short of a whole chunk? Mixing it now would put
 * silence in the middle of its audio, although the client may be about to
 * write more (games top up once per frame). */
static int audiod_card_waiting(const audiod_card_t *c) {
    for (int i = 0; i < AUDIOD_MAX_STREAMS; i++) {
        const audiod_slot_t *s = &g.streams[i];
        if (!s->active || s->card != c->index || !s->playing) continue;

        /* source frames the resampler will pop for one chunk */
        uint64_t need = (s->frac + (uint64_t)s->step * (AUDIOD_MIX_FRAMES - 1u)) >> 16;
        need += 2u - s->have;
        if (audiod_ring_avail(s->ring) < need) return 1;
    }
    return 0;
}

static int32_t audiod_clamp16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return v;
}

static void audiod_card_fail(audiod_card_t *c, uint64_t now_ms) {
    printf("audiod: card%d write failed, releasing it\n", c->index);
    audiod_card_release(c);
    c->retry_ms = now_ms + AUDIOD_CARD_RETRY_MS;
}

/* Keeps this card topped up to AUDIOD_LEAD_US ahead of the hardware, a few
 * chunks per pass. An open card with nothing to play gets silence, up to
 * AUDIOD_LOW_US ahead: the drivers clean up played DMA segments on write, so
 * going quiet on them can leave the last sound looping until the card is
 * closed. Returns 1 if it mixed any audio. */
static int audiod_mix_card(audiod_card_t *c) {
    int worked = 0;

    for (int chunk = 0; chunk < AUDIOD_MAX_CHUNKS; chunk++) {
        uint64_t now_ms = time_ms();
        uint64_t now_us = now_ms * 1000u;

        if (c->fd >= 0 && c->pend_frames) {
            if (audiod_card_flush(c) != 0) {
                audiod_card_fail(c, now_ms);
                return worked;
            }
            if (c->pend_frames) break;   /* driver is full, come back later */
        }

        uint64_t lead_us = c->play_end_us > now_us ? c->play_end_us - now_us : 0;
        if (lead_us > AUDIOD_LEAD_US) break;
        if (c->fd < 0 && (!audiod_card_has_data(c) || audiod_card_acquire(c, now_ms) != 0))
            break;
        if (lead_us > AUDIOD_LOW_US && audiod_card_waiting(c)) break;

        memset(g.acc, 0, sizeof(g.acc));
        uint32_t produced = 0;

        for (int i = 0; i < AUDIOD_MAX_STREAMS; i++) {
            audiod_slot_t *s = &g.streams[i];
            if (!s->active || s->card != c->index) continue;
            if (!audiod_stream_ready(s, now_ms)) continue;

            uint32_t vol = audiod_clamp_volume(__atomic_load_n(&s->ring->volume, __ATOMIC_ACQUIRE));
            uint32_t n = 0;
            audiod_frame_t f;
            while (n < AUDIOD_MIX_FRAMES && audiod_stream_next(s, &f)) {
                g.acc[n * 2] += ((int32_t)f.l * (int32_t)vol) >> 8;
                g.acc[n * 2 + 1] += ((int32_t)f.r * (int32_t)vol) >> 8;
                n++;
            }
            if (n < AUDIOD_MIX_FRAMES) {
                /* Ran dry: rebuffer before playing it again. */
                if (n > 0) s->ring->underruns++;
                s->playing = 0;
                s->wait_since_ms = 0;
            }
            if (n > produced) produced = n;
        }
        int silent = produced == 0;
        if (silent && lead_us >= AUDIOD_LOW_US) break;

        /* Always hand the driver whole chunks. A short chunk leaves a partly
         * filled DMA segment that is never played until more data arrives:
         * the hardware loops over it (the tail repeating after a stream ends)
         * and every later write lands out of step. Pad with silence (acc is
         * already zeroed past `produced`). */
        produced = AUDIOD_MIX_FRAMES;

        for (uint32_t i = 0; i < produced; i++) {
            int32_t l = audiod_clamp16((g.acc[i * 2] * (int32_t)c->master_volume) >> 8);
            int32_t r = audiod_clamp16((g.acc[i * 2 + 1] * (int32_t)c->master_volume) >> 8);
            if (c->mix_channels == 1) {
                c->pend[i] = (int16_t)((l + r) / 2);
            } else {
                c->pend[i * 2] = (int16_t)l;
                c->pend[i * 2 + 1] = (int16_t)r;
            }
        }
        c->pend_frames = produced;
        c->pend_off = 0;
        if (!silent) {
            c->last_audio_ms = now_ms;   /* silence must not hold the card open */
            worked = 1;
        }

        if (audiod_card_flush(c) != 0) {
            audiod_card_fail(c, now_ms);
            return worked;
        }
        if (c->pend_frames) break;
    }
    return worked;
}

int md_main(long argc, char **argv) {
    (void)argc;
    (void)argv;

    g.next_id = 1;
    g.default_card = -1;
    for (int i = 0; i < AUDIOD_MAX_CARDS; i++) g.cards[i].fd = -1;

    for (int i = 0; i < AUDIOD_MAX_CARDS; i++) audiod_card_probe(i);
    if (audiod_card_count() == 0) puts("audiod: no sound cards yet, will keep scanning");

    /* O_EXCL: a second daemon must not take over the first one's clients. */
    int h = shm_open(AUDIOD_IPC_SHM_NAME, O_RDWR | SHM_O_CREAT | SHM_O_EXCL, 0666,
                     sizeof(audiod_shm_t));
    if (h < 0) {
        printf("audiod: shm_open(%s) failed (errno=%d), already running?\n",
               AUDIOD_IPC_SHM_NAME, -h);
        return 1;
    }
    void *mb = mmap(NULL, sizeof(audiod_shm_t), PROT_R | PROT_W, MAP_SHARED, h);
    if (mb == MAP_FAILED) {
        puts("audiod: mmap of mailbox failed");
        shm_unlink(AUDIOD_IPC_SHM_NAME);
        return 1;
    }
    g.mailbox = (audiod_shm_t *)mb;

    printf("audiod: mailbox '%s' ready, %u card(s)\n", AUDIOD_IPC_SHM_NAME, audiod_card_count());

    for (;;) {
        uint64_t now = time_ms();

        audiod_service_mailbox();
        audiod_reap_dead_clients(now);
        audiod_cards_scan(now);

        int any_work = 0;
        for (int i = 0; i < AUDIOD_MAX_CARDS; i++) {
            audiod_card_t *c = &g.cards[i];
            if (!c->present) continue;

            int worked = audiod_mix_card(c);
            any_work |= worked;
            if (!worked && c->fd >= 0 && c->pend_frames == 0 &&
                time_ms() - c->last_audio_ms > AUDIOD_IDLE_CLOSE_MS)
                audiod_card_release(c);
        }

        /* Nothing to do until the hardware has drained some of its lead: sleep
         * instead of spinning, so clients (and the sound driver) get the CPU. */
        if (any_work) {
            yield();
        } else {
            struct timespec nap = { 0, (long)AUDIOD_IDLE_NAP_MS * 1000000L };
            thrd_sleep(&nap, NULL);
        }
    }
}