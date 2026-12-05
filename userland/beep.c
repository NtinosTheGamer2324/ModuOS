/*
 * beep - kernel sound bridge test tone.
 *
 * Usage: beep [freq_hz] [duration_sec] [card]
 *
 * Plays a square wave straight through $/dev/sound/cardN using only
 * GET_INFO and WRITE_SOUND. No pacing here: the driver blocks in
 * WRITE_SOUND when its buffer is full.
 */

#include "libc/libc.h"
#include "../include/moduos/drivers/sound/sound.h"

#define BEEP_DEFAULT_RATE  48000u
#define BEEP_CHUNK_FRAMES  1024u
#define BEEP_AMPLITUDE     10000
#define BEEP_MAX_STALLS    1000

static long beep_parse_long(const char *s, long dflt) {
    if (!s || !*s) return dflt;
    long v = 0;
    while (*s) {
        if (*s < '0' || *s > '9') return dflt;
        v = v * 10 + (*s - '0');
        s++;
    }
    return v;
}

static void beep_hdr_init(sound_hdr_t *h, uint32_t cmd, uint32_t size) {
    h->magic = SOUND_ABI_MAGIC;
    h->abi_version = SOUND_ABI_VERSION;
    h->cmd = cmd;
    h->size_bytes = size;
    h->status = 0;
}

static int beep_sound_get_info(int fd, sound_info_resp_t *info) {
    sound_hdr_t req;
    beep_hdr_init(&req, SOUND_CMD_GET_INFO, sizeof(req));
    memset(info, 0, sizeof(*info));

    ssize_t r = invoke(fd, &req, sizeof(req), info, sizeof(*info));
    if (r < (ssize_t)sizeof(*info)) return -1;
    if (info->hdr.magic != SOUND_ABI_MAGIC) return -1;
    return info->hdr.status == SOUND_OK ? 0 : -1;
}

/* Returns frames accepted by the driver, or -1. */
static long beep_sound_write(int fd, sound_write_req_t *req, const int16_t *pcm,
                             uint32_t rate, uint16_t channels, uint32_t frames) {
    size_t bytes = (size_t)frames * channels * sizeof(int16_t);
    size_t total = sizeof(*req) + bytes;

    beep_hdr_init(&req->hdr, SOUND_CMD_WRITE_SOUND, (uint32_t)total);
    req->rate = rate;
    req->channels = channels;
    req->format = SOUND_FMT_S16_LE;
    req->frame_count = frames;
    memcpy(req->data, pcm, bytes);

    sound_write_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    ssize_t r = invoke(fd, req, total, &resp, sizeof(resp));
    if (r < (ssize_t)sizeof(resp)) return -1;
    if (resp.hdr.magic != SOUND_ABI_MAGIC || resp.hdr.status != SOUND_OK) return -1;
    return (long)resp.frames_accepted;
}

int md_main(long argc, char **argv) {
    long freq_hz = (argc >= 2) ? beep_parse_long(argv[1], 1000) : 1000;
    long seconds = (argc >= 3) ? beep_parse_long(argv[2], 2) : 2;
    long card = (argc >= 4) ? beep_parse_long(argv[3], 0) : 0;

    if (freq_hz < 20 || freq_hz > 20000) {
        printf("beep: %ld Hz is outside 20-20000, using 1000\n", freq_hz);
        freq_hz = 1000;
    }
    if (seconds <= 0) seconds = 2;

    char path[48];
    snprintf(path, sizeof(path), "$/dev/sound/card%ld", card);

    int fd = open(path, O_RDWR, 0);
    if (fd < 0) {
        printf("beep: cannot open %s\n", path);
        return 1;
    }

    sound_info_resp_t info;
    if (beep_sound_get_info(fd, &info) != 0) {
        printf("beep: GET_INFO failed on %s\n", path);
        close(fd);
        return 1;
    }
    info.driver[SOUND_DRIVER_NAME_LEN - 1] = '\0';
    info.name[SOUND_CARD_NAME_LEN - 1] = '\0';

    if (!(info.format_mask & SOUND_FMT_MASK(SOUND_FMT_S16_LE))) {
        printf("beep: %s does not accept S16_LE\n", path);
        close(fd);
        return 1;
    }

    uint32_t rate = info.cur_rate ? info.cur_rate : BEEP_DEFAULT_RATE;
    uint16_t channels = info.cur_channels ? info.cur_channels : 2;
    if (info.max_channels && channels > info.max_channels) channels = info.max_channels;

    printf("beep: %s [%s/%s] %u Hz, %u ch, tone %ld Hz for %lds\n", path,
           info.driver, info.name, rate, channels, freq_hz, seconds);

    size_t pcm_bytes = (size_t)BEEP_CHUNK_FRAMES * channels * sizeof(int16_t);
    int16_t *pcm = (int16_t *)malloc(pcm_bytes);
    sound_write_req_t *req = (sound_write_req_t *)malloc(sizeof(*req) + pcm_bytes);
    if (!pcm || !req) {
        puts("beep: out of memory");
        free(pcm);
        free(req);
        close(fd);
        return 1;
    }

    uint64_t half_period = rate / ((uint32_t)freq_hz * 2u);
    if (half_period == 0) half_period = 1;

    uint64_t total_frames = (uint64_t)seconds * rate;
    uint64_t sent = 0;
    int rc = 0;

    while (sent < total_frames && rc == 0) {
        uint32_t n = BEEP_CHUNK_FRAMES;
        if (total_frames - sent < n) n = (uint32_t)(total_frames - sent);

        /* Phase derives from the absolute frame index so chunk edges stay click-free. */
        for (uint32_t f = 0; f < n; f++) {
            int16_t v = (((sent + f) / half_period) & 1u) ? -BEEP_AMPLITUDE : BEEP_AMPLITUDE;
            for (uint16_t c = 0; c < channels; c++)
                pcm[(size_t)f * channels + c] = v;
        }

        uint32_t off = 0;
        int stalls = 0;
        while (off < n) {
            long took = beep_sound_write(fd, req, pcm + (size_t)off * channels,
                                         rate, channels, n - off);
            if (took < 0) {
                puts("beep: WRITE_SOUND failed");
                rc = 1;
                break;
            }
            if (took == 0) {
                if (++stalls > BEEP_MAX_STALLS) {
                    puts("beep: driver stopped accepting frames");
                    rc = 1;
                    break;
                }
                yield();
                continue;
            }
            stalls = 0;
            off += (uint32_t)took;
        }
        sent += n;
    }

    free(pcm);
    free(req);
    close(fd);
    if (rc == 0) puts("beep: done");
    return rc;
}
