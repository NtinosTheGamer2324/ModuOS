/* bowling_audio.h -- live-synthesised sound for bowling, played through audiod.
 *
 * Ball release, lane and gutter rumble, pin clatter, pit thud, pinsetter,
 * strike/spare cheers and menu clicks. One mono stream, topped up once per
 * frame with the non-blocking audiod_stream_write, so the game never waits for
 * audiod. Without audiod the game is simply silent.
 * Included by bowling.c only. */
#pragma once
#include "audiod_ipc.h"

#define BA_RATE    48000u
#define BA_TARGET  4800u            /* frames kept queued, 100 ms */
#define BA_VOICES  48

/* one decaying sine, or one band of noise */
typedef struct {
    float freq, glide, q, vol, env, k, ph, lp, bp;
    int noise, ui, wait, attack, age;
} ba_voice_t;

static audiod_shm_t          *ba_mb;
static audiod_client_stream_t ba_st;
static ba_voice_t             ba_v[BA_VOICES];
static int                    ba_mute;
static float                  ba_world = 1.0f;   /* game volume; menu clicks ignore it */
static float ba_roll_tg, ba_roll, ba_gut_tg, ba_gut;
static float ba_lp1, ba_lp2, ba_wood_lp, ba_wood_bp, ba_gut_lp, ba_gut_bp, ba_spin_ph;
static uint32_t ba_seed = 0x6D2B79F5u;
static int16_t ba_out[BA_TARGET];

static float ba_noise(void) {
    ba_seed ^= ba_seed << 13;
    ba_seed ^= ba_seed >> 17;
    ba_seed ^= ba_seed << 5;
    return (float)(int32_t)ba_seed * (1.0f / 2147483648.0f);
}

/* sine of a 0..1 phase: corrected parabola, needs no libm */
static float ba_sine(float p) {
    float x = p * 2.0f - 1.0f;
    float y = 4.0f * x * (1.0f - (x < 0 ? -x : x));
    return -(y + 0.225f * (y * (y < 0 ? -y : y) - y));
}

/* resonant band-pass (state variable filter); q is the damping, lower = sharper */
static float ba_band(float *lp, float *bp, float in, float freq, float q) {
    float f = 6.2831853f * freq / (float)BA_RATE;
    *lp += f * *bp;
    float hp = in - *lp - q * *bp;
    *bp += f * hp;
    return *bp;
}

/* starts a voice, taking over the quietest one when all are busy.
 * tau: time to fade to about a third. glide: pitch factor per second. */
static ba_voice_t *ba_start(int noise, float freq, float q, float vol, float tau,
                            float delay, float attack, float glide) {
    ba_voice_t *v = &ba_v[0];
    float quietest = 1e9f;
    for (int i = 0; i < BA_VOICES; i++) {
        float loud = ba_v[i].env * ba_v[i].vol;
        if (loud < quietest) { quietest = loud; v = &ba_v[i]; }
    }
    memset(v, 0, sizeof(*v));
    v->noise = noise;
    v->freq = freq;
    v->q = q;
    v->vol = vol;
    v->env = 1.0f;
    v->k = 1.0f - 1.0f / (tau * BA_RATE);
    v->wait = (int)(delay * BA_RATE);
    v->attack = (int)(attack * BA_RATE) + 48;       /* 1 ms at least: no clicks */
    v->glide = 1.0f + (glide - 1.0f) / (float)BA_RATE;
    return v;
}
static void ba_tone(float freq, float vol, float tau, float delay) {
    ba_start(0, freq, 0, vol, tau, delay, 0.003f, 1.0f);
}
static void ba_hiss(float freq, float q, float vol, float tau, float delay) {
    ba_start(1, freq, q, vol, tau, delay, 0, 1.0f);
}

/* wood on wood: two short ringing modes and the click of the contact */
static void ba_clack(float vol, float delay) {
    float r = 1.0f + ba_noise() * 0.18f;
    ba_tone(610.0f * r, 0.26f * vol, 0.035f, delay);
    ba_tone(1470.0f * r, 0.14f * vol, 0.018f, delay);
    ba_hiss(2700.0f * r, 0.6f, 0.45f * vol, 0.009f, delay);
}

/* the ball ploughing into the rack */
static void ba_crash(float vol) {
    ba_start(0, 150.0f, 0, 0.55f * vol, 0.09f, 0, 0, 0.35f);
    ba_hiss(1100.0f, 0.9f, 0.45f * vol, 0.07f, 0);
    for (int i = 0; i < 7; i++)
        ba_clack(vol * (1.0f - (float)i * 0.09f), (float)i * 0.028f + (ba_noise() + 1.0f) * 0.012f);
}

/* something heavy landing: on the lane, in the gutter or in the pit */
static void ba_thud(float vol, float freq) {
    ba_start(0, freq, 0, 0.6f * vol, 0.07f, 0, 0, 0.45f);
    ba_hiss(freq * 4.0f, 0.8f, 0.3f * vol, 0.025f, 0);
}

/* sweep bar coming down, motor, new pins set */
static void ba_sweep(void) {
    ba_start(1, 260.0f, 0.25f, 0.07f, 0.35f, 0, 0.15f, 1.6f);
    ba_start(0, 95.0f, 0, 0.10f, 0.40f, 0, 0.12f, 1.15f);
    ba_tone(180.0f, 0.25f, 0.05f, 0.55f);
    ba_hiss(900.0f, 0.5f, 0.20f, 0.03f, 0.55f);
}

static void ba_cheer(float vol, float seconds) {
    ba_start(1, 800.0f, 0.55f, 0.11f * vol, seconds, 0.10f, 0.25f, 1.15f);
    ba_start(1, 1500.0f, 0.45f, 0.07f * vol, seconds, 0.16f, 0.30f, 1.08f);
    for (int i = 0; i < 18; i++)        /* scattered hand claps */
        ba_hiss(1800.0f + ba_noise() * 500.0f, 0.7f, 0.22f * vol, 0.012f,
                0.25f + (float)i * seconds * 0.09f + (ba_noise() + 1.0f) * 0.02f);
}

enum { BA_STRIKE, BA_SPARE, BA_GUTTERBALL, BA_MISS, BA_NICE, BA_GAMEOVER };
static void ba_result(int what) {
    static const float note[4] = { 523.25f, 659.25f, 783.99f, 1046.5f };
    if (what == BA_STRIKE || what == BA_GAMEOVER) {
        for (int i = 0; i < 4; i++) ba_tone(note[i], 0.20f, i == 3 ? 0.45f : 0.14f, (float)i * 0.11f);
        ba_cheer(1.0f, 0.8f);
    } else if (what == BA_SPARE) {
        ba_tone(note[1], 0.20f, 0.14f, 0);
        ba_tone(note[3], 0.20f, 0.35f, 0.12f);
        ba_cheer(0.6f, 0.5f);
    } else if (what == BA_GUTTERBALL || what == BA_MISS) {
        ba_tone(311.13f, 0.22f, 0.16f, 0);
        ba_start(0, 233.08f, 0, 0.22f, 0.30f, 0.20f, 0.01f, 0.80f);
    } else ba_tone(note[2], 0.14f, 0.12f, 0);
}

static void ba_tick(void) { ba_start(0, 1200.0f, 0, 0.12f, 0.012f, 0, 0, 1.0f)->ui = 1; }
static void ba_select(void) {
    ba_start(0, 660.0f, 0, 0.16f, 0.03f, 0, 0, 1.0f)->ui = 1;
    ba_start(0, 990.0f, 0, 0.14f, 0.05f, 0.05f, 0, 1.0f)->ui = 1;
}

static void ba_open(void) {
    ba_mb = audiod_connect(200);
    if (!ba_mb) { printf("bowling: audiod is not running, sound is off\n"); return; }
    if (audiod_stream_open(ba_mb, BA_RATE, 1, AUDIOD_CARD_DEFAULT, &ba_st) != 0) {
        printf("bowling: audiod refused a stream, sound is off\n");
        munmap(ba_mb, sizeof(audiod_shm_t));
        ba_mb = NULL;
    }
}

static void ba_close(void) {
    if (!ba_mb) return;
    audiod_stream_close(ba_mb, &ba_st);
    munmap(ba_mb, sizeof(audiod_shm_t));
    ba_mb = NULL;
}

static float ba_sample(void) {
    float n = ba_noise();
    ba_roll += (ba_roll_tg - ba_roll) * 0.0015f;
    ba_gut  += (ba_gut_tg - ba_gut) * 0.003f;

    /* rolling: a low rumble that pulses as the finger holes come round */
    ba_lp1 += (n - ba_lp1) * 0.03f;
    ba_lp2 += (ba_lp1 - ba_lp2) * 0.03f;
    ba_spin_ph += (4.0f + 10.0f * ba_roll) * (1.0f / BA_RATE);
    ba_spin_ph -= (float)(int)ba_spin_ph;
    float lump = 0.75f + 0.25f * ba_sine(ba_spin_ph);
    float wood = ba_band(&ba_wood_lp, &ba_wood_bp, n, 420.0f, 0.5f);
    float hollow = ba_band(&ba_gut_lp, &ba_gut_bp, n, 185.0f, 0.12f);
    float out = (ba_lp2 * 4.5f + wood * 0.06f) * lump * ba_roll * (1.0f - 0.6f * ba_gut)
              + hollow * 1.1f * lump * ba_roll * ba_gut;
    out *= ba_world;

    for (int i = 0; i < BA_VOICES; i++) {
        ba_voice_t *v = &ba_v[i];
        if (v->env <= 0.0f) continue;
        if (v->wait) { v->wait--; continue; }
        float s;
        v->freq *= v->glide;
        if (v->noise) s = ba_band(&v->lp, &v->bp, n, v->freq, v->q);
        else {
            v->ph += v->freq * (1.0f / BA_RATE);
            v->ph -= (float)(int)v->ph;
            s = ba_sine(v->ph);
        }
        float gain = v->env * v->vol;
        if (v->age < v->attack) gain *= (float)v->age++ / (float)v->attack;
        else if ((v->env *= v->k) < 0.002f) v->env = 0.0f;
        out += s * gain * (v->ui ? 1.0f : ba_world);
    }
    return out;
}

/* Call once per frame. roll: 0..1 ball speed (0 = not rolling). Keeps about
 * BA_TARGET frames queued. */
static void ba_update(float roll, int gutter) {
    if (!ba_mb) return;
    ba_roll_tg = roll;
    ba_gut_tg = gutter ? 1.0f : 0.0f;

    audiod_stream_t *r = ba_st.ring;
    uint32_t queued = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE) -
                      __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
    if (queued >= BA_TARGET) return;
    uint32_t n = BA_TARGET - queued;

    for (uint32_t i = 0; i < n; i++) {
        float v = ba_sample();
        v /= 1.0f + (v < 0 ? -v : v) * 0.35f;                  /* soft limit */
        v *= ba_mute ? 0.0f : 30000.0f;
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        ba_out[i] = (int16_t)v;
    }
    audiod_stream_write(&ba_st, ba_out, n);
}
