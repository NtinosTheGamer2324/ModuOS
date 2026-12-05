/*
 * abeep - audiod client test tone.
 *
 * Usage: abeep [freq_hz] [duration_sec] [rate_hz] [card]
 *
 * Streams a square wave through audiod's shared-memory ring. A rate other
 * than the card's native one exercises audiod's resampler. Without a card
 * argument the stream plays on audiod's default card.
 */

#include "libc/libc.h"
#include "audiod_ipc.h"

#define ABEEP_CHUNK_FRAMES 1024u
#define ABEEP_AMPLITUDE    9000

static long abeep_parse_long(const char *s, long dflt) {
    if (!s || !*s) return dflt;
    long v = 0;
    while (*s) {
        if (*s < '0' || *s > '9') return dflt;
        v = v * 10 + (*s - '0');
        s++;
    }
    return v;
}

int md_main(long argc, char **argv) {
    long freq = (argc >= 2) ? abeep_parse_long(argv[1], 1000) : 1000;
    long seconds = (argc >= 3) ? abeep_parse_long(argv[2], 2) : 2;
    long rate = (argc >= 4) ? abeep_parse_long(argv[3], 48000) : 48000;
    long card = (argc >= 5) ? abeep_parse_long(argv[4], AUDIOD_CARD_DEFAULT) : AUDIOD_CARD_DEFAULT;

    if (freq < 20 || freq > 20000) freq = 1000;
    if (seconds <= 0) seconds = 2;
    if (rate < (long)AUDIOD_RATE_MIN || rate > (long)AUDIOD_RATE_MAX) rate = 48000;

    audiod_shm_t *mb = audiod_connect(3000);
    if (!mb) {
        puts("abeep: audiod is not running");
        return 1;
    }

    audiod_client_stream_t st;
    if (audiod_stream_open(mb, (uint32_t)rate, 2, (int32_t)card, &st) != 0) {
        puts("abeep: cannot open a stream");
        return 1;
    }
    printf("abeep: stream %u on card%d, %ld Hz tone, %ld s at %ld Hz\n", st.id, (int)st.card,
           freq, seconds, rate);

    uint64_t half = (uint64_t)rate / ((uint64_t)freq * 2u);
    if (half == 0) half = 1;

    int16_t buf[ABEEP_CHUNK_FRAMES * 2];
    uint64_t total = (uint64_t)seconds * (uint64_t)rate;
    uint64_t sent = 0;
    int rc = 0;

    while (sent < total) {
        uint32_t n = ABEEP_CHUNK_FRAMES;
        if (total - sent < n) n = (uint32_t)(total - sent);

        for (uint32_t i = 0; i < n; i++) {
            int16_t v = (((sent + i) / half) & 1u) ? -ABEEP_AMPLITUDE : ABEEP_AMPLITUDE;
            buf[i * 2] = v;
            buf[i * 2 + 1] = v;
        }
        if (audiod_stream_write_all(&st, buf, n) != 0) {
            puts("abeep: audiod stopped consuming");
            rc = 1;
            break;
        }
        sent += n;
    }

    audiod_stream_drain(&st, 2000);
    audiod_stream_close(mb, &st);
    if (rc == 0) puts("abeep: done");
    return rc;
}
