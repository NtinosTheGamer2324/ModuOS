/*
 * wavplay - PCM WAV player, plays through audiod.
 *
 * Usage: wavplay <file.wav> [card]
 *
 * Decodes 8/16/24/32-bit integer PCM to interleaved S16_LE (mono stays mono,
 * anything with more channels is played as stereo) and writes it into an
 * audiod stream. audiod does the resampling, mixing and volume, and plays
 * the stream on the default card unless [card] is given. Volume and card can
 * be changed while playing from mdaudmgr.
 */

#include "libc/libc.h"
#include "audiod_ipc.h"

#define WAV_FMT_PCM        1
#define WAV_FMT_EXTENSIBLE 0xFFFE

#define WAV_SRC_FRAMES     4096u   /* fewer, larger disk reads */
#define WAV_DRAIN_MS       5000u

typedef struct __attribute__((packed)) {
    char riff[4];
    uint32_t riff_size;
    char wave[4];
} wav_riff_t;

typedef struct __attribute__((packed)) {
    char id[4];
    uint32_t size;
} wav_chunk_t;

typedef struct __attribute__((packed)) {
    uint16_t audio_format;
    uint16_t num_channels;
    uint32_t sample_rate;
    uint32_t byte_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
} wav_fmt_t;

static uint16_t wav_rd16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t wav_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static long wav_parse_long(const char *s, long dflt) {
    if (!s || !*s) return dflt;
    long v = 0;
    while (*s) {
        if (*s < '0' || *s > '9') return dflt;
        v = v * 10 + (*s - '0');
        s++;
    }
    return v;
}

static int16_t wav_decode_sample(const uint8_t *p, uint32_t bytes) {
    int32_t v;
    switch (bytes) {
    case 1:
        v = ((int32_t)p[0] - 128) << 8;
        break;
    case 2:
        v = (int16_t)wav_rd16(p);
        break;
    case 3:
        v = p[0] | (p[1] << 8) | (p[2] << 16);
        if (v & 0x800000) v |= (int32_t)0xFF000000;
        v >>= 8;
        break;
    default:
        v = (int32_t)wav_rd32(p) >> 16;
        break;
    }
    return (int16_t)v;
}

int md_main(long argc, char **argv) {
    if (argc < 2) {
        puts("usage: wavplay <file.wav> [card]");
        return 1;
    }
    const char *path = argv[1];
    long card = (argc >= 3) ? wav_parse_long(argv[2], AUDIOD_CARD_DEFAULT)
                            : AUDIOD_CARD_DEFAULT;

    int wfd = open(path, O_RDONLY, 0);
    if (wfd < 0) {
        printf("wavplay: cannot open %s\n", path);
        return 1;
    }

    wav_riff_t rh;
    if (read(wfd, &rh, sizeof(rh)) != (ssize_t)sizeof(rh) ||
        memcmp(rh.riff, "RIFF", 4) != 0 || memcmp(rh.wave, "WAVE", 4) != 0) {
        puts("wavplay: not a RIFF/WAVE file");
        close(wfd);
        return 1;
    }

    wav_fmt_t fmt;
    memset(&fmt, 0, sizeof(fmt));
    int have_fmt = 0;
    long data_off = -1;
    uint32_t data_size = 0;

    for (;;) {
        wav_chunk_t ch;
        if (read(wfd, &ch, sizeof(ch)) != (ssize_t)sizeof(ch)) break;

        if (memcmp(ch.id, "fmt ", 4) == 0) {
            size_t take = ch.size < sizeof(fmt) ? ch.size : sizeof(fmt);
            if (read(wfd, &fmt, take) != (ssize_t)take) break;
            if (ch.size > take) lseek(wfd, (long)(ch.size - take), SEEK_CUR);
            have_fmt = 1;
        } else if (memcmp(ch.id, "data", 4) == 0) {
            data_off = lseek(wfd, 0, SEEK_CUR);
            data_size = ch.size;
            break;
        } else {
            lseek(wfd, (long)ch.size, SEEK_CUR);
        }
        if (ch.size & 1) lseek(wfd, 1, SEEK_CUR);
    }

    if (!have_fmt || data_off < 0) {
        puts("wavplay: missing fmt or data chunk");
        close(wfd);
        return 1;
    }
    if (fmt.audio_format != WAV_FMT_PCM && fmt.audio_format != WAV_FMT_EXTENSIBLE) {
        puts("wavplay: only integer PCM WAV is supported");
        close(wfd);
        return 1;
    }
    if (fmt.num_channels < 1 || fmt.sample_rate == 0 ||
        (fmt.bits_per_sample != 8 && fmt.bits_per_sample != 16 &&
         fmt.bits_per_sample != 24 && fmt.bits_per_sample != 32)) {
        printf("wavplay: unsupported format (%d ch, %d-bit)\n",
               (int)fmt.num_channels, (int)fmt.bits_per_sample);
        close(wfd);
        return 1;
    }
    if (fmt.sample_rate < AUDIOD_RATE_MIN || fmt.sample_rate > AUDIOD_RATE_MAX) {
        printf("wavplay: %u Hz is outside audiod's range (%u..%u Hz)\n",
               fmt.sample_rate, AUDIOD_RATE_MIN, AUDIOD_RATE_MAX);
        close(wfd);
        return 1;
    }

    /* audiod streams are mono or stereo; audiod resamples to the card. */
    const uint16_t out_ch = (fmt.num_channels == 1) ? 1 : 2;

    audiod_shm_t *mb = audiod_connect(3000);
    if (!mb) {
        puts("wavplay: cannot reach audiod (is it running?)");
        close(wfd);
        return 1;
    }

    audiod_client_stream_t st;
    if (audiod_stream_open(mb, fmt.sample_rate, out_ch, (int32_t)card, &st) != 0) {
        if (card == AUDIOD_CARD_DEFAULT)
            puts("wavplay: audiod refused the stream");
        else
            printf("wavplay: audiod refused the stream (card %ld)\n", card);
        close(wfd);
        return 1;
    }

    printf("wavplay: %s: %u Hz, %u ch, %u-bit, %u bytes -> audiod stream %u (card %d)\n",
           path, fmt.sample_rate, fmt.num_channels, fmt.bits_per_sample, data_size,
           st.id, (int)st.card);

    const uint32_t bps = fmt.bits_per_sample / 8u;
    const uint32_t src_frame_bytes = bps * fmt.num_channels;

    uint8_t *raw = (uint8_t *)malloc((size_t)WAV_SRC_FRAMES * src_frame_bytes);
    int16_t *out = (int16_t *)malloc((size_t)WAV_SRC_FRAMES * out_ch * sizeof(int16_t));
    if (!raw || !out) {
        puts("wavplay: out of memory");
        free(raw);
        free(out);
        audiod_stream_close(mb, &st);
        close(wfd);
        return 1;
    }

    lseek(wfd, data_off, SEEK_SET);

    int failed = 0;
    uint32_t bytes_left = data_size;

    while (bytes_left >= src_frame_bytes && !failed) {
        uint32_t want = WAV_SRC_FRAMES * src_frame_bytes;
        if (want > bytes_left) want = bytes_left - (bytes_left % src_frame_bytes);
        ssize_t got = read(wfd, raw, want);
        if (got < (ssize_t)src_frame_bytes) break;
        uint32_t frames = (uint32_t)got / src_frame_bytes;
        bytes_left -= frames * src_frame_bytes;

        for (uint32_t f = 0; f < frames; f++) {
            const uint8_t *sp = raw + (size_t)f * src_frame_bytes;
            int16_t l = wav_decode_sample(sp, bps);
            if (out_ch == 1) {
                out[f] = l;
            } else {
                out[(size_t)f * 2]     = l;
                out[(size_t)f * 2 + 1] = wav_decode_sample(sp + bps, bps);
            }
        }

        if (audiod_stream_write_all(&st, out, frames) != 0) failed = 1;
    }

    if (!failed && audiod_stream_drain(&st, WAV_DRAIN_MS) != 0) failed = 1;

    puts(failed ? "wavplay: playback failed" : "wavplay: done");

    free(raw);
    free(out);
    audiod_stream_close(mb, &st);
    close(wfd);
    return failed ? 1 : 0;
}