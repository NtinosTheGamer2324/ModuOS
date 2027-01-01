/* racer3d_audio.h -- live-synthesised sound for racer3d, played through audiod.
 *
 * Engine (five gears), nitro roar, tyre squeal, grass and barrier noise,
 * crashes, start lights, lap chime and finish fanfare. One mono stream, topped
 * up once per game frame with the non-blocking audiod_stream_write, so the game
 * never waits for audiod. Without audiod the game is simply silent.
 * Included by racer3d.c only. */
#pragma once
#include "audiod_ipc.h"

#define RA_RATE    48000u           /* the cards' own rate: nothing to resample */
#define RA_TARGET  4800u            /* frames kept queued, 100 ms */
#define RA_BEEPS   4

/* one-pole filter coefficients are written for 22050 Hz; this converts them */
#define RA_K(k)    ((k) * (22050.0f / (float)RA_RATE))

typedef struct {
    float speed;                    /* 0..1, 1 = fastest possible */
    float squeal;                   /* 0..1 tyres sliding */
    int   throttle, boosting;
    int   rumble, scrape;           /* rough ground; against a barrier */
    int   lights;                   /* start lamps lit 1..3, 4 = go */
    int   menu, lap, finished, paused;
    int   hits;                     /* running count of car contacts */
} ra_state_t;

typedef struct { float freq, vol, ph; int wait, left, len; } ra_beep_t;

static audiod_shm_t          *ra_mb;
static audiod_client_stream_t ra_st;
static int                    ra_mute;
static float ra_vol_master = 1, ra_vol_engine = 1, ra_vol_fx = 1;

/* targets set by the game, and the smoothed values the mixer follows */
static float ra_tg_f = 60, ra_tg_engine, ra_tg_throttle, ra_tg_boost, ra_tg_squeal,
             ra_tg_rumble, ra_tg_scrape;
static float ra_f = 60, ra_engine, ra_throttle, ra_boost, ra_squeal, ra_rumble, ra_scrape;
static float ra_ph1, ra_ph2, ra_ph_sq, ra_ph_sq2, ra_ph_thump, ra_ph_shake;
static float ra_lp_engine, ra_lp_engine2, ra_lp_in, ra_lp_a, ra_lp_b, ra_lp_low, ra_lp_low2,
             ra_lp_wobble;
static float ra_sq_lp, ra_sq_bp, ra_jet_lp, ra_jet_bp;
static float ra_whoosh, ra_crash;
static uint32_t ra_seed = 0x9E3779B9u;
static ra_beep_t ra_beeps[RA_BEEPS];
static ra_state_t ra_prev;
static int16_t ra_out[RA_TARGET];

static float ra_noise(void) {
    ra_seed ^= ra_seed << 13;
    ra_seed ^= ra_seed >> 17;
    ra_seed ^= ra_seed << 5;
    return (float)(int32_t)ra_seed * (1.0f / 2147483648.0f);
}

/* advances a 0..1 phase */
static float ra_phase(float *ph, float freq) {
    *ph += freq * (1.0f / RA_RATE);
    *ph -= (float)(int)*ph;
    return *ph;
}

/* sine of a 0..1 phase: corrected parabola, needs no libm (the plain one has
 * an audible third harmonic) */
static float ra_sine(float p) {
    float x = p * 2.0f - 1.0f;
    float y = 4.0f * x * (1.0f - (x < 0 ? -x : x));
    return -(y + 0.225f * (y * (y < 0 ? -y : y) - y));
}

/* saw with its step rounded off (polyBLEP), so it does not alias into a whine */
static float ra_saw(float *ph, float freq) {
    float dt = freq * (1.0f / RA_RATE);
    float p = ra_phase(ph, freq);
    float v = p * 2.0f - 1.0f;
    if (p < dt)             { float t = p / dt;          v -= t + t - t * t - 1.0f; }
    else if (p > 1.0f - dt) { float t = (p - 1.0f) / dt; v -= t * t + t + t + 1.0f; }
    return v;
}

/* resonant band-pass (state variable filter); q is the damping, lower = sharper */
static float ra_band(float *lp, float *bp, float in, float freq, float q) {
    float f = 6.2831853f * freq / (float)RA_RATE;
    *lp += f * *bp;
    float hp = in - *lp - q * *bp;
    *bp += f * hp;
    return *bp;
}

static void ra_beep(float freq, float seconds, float delay, float vol) {
    for (int i = 0; i < RA_BEEPS; i++) {
        ra_beep_t *b = &ra_beeps[i];
        if (b->left) continue;
        b->freq = freq;
        b->vol = vol;
        b->ph = 0;
        b->wait = (int)(delay * RA_RATE);
        b->len = b->left = (int)(seconds * RA_RATE);
        return;
    }
}

static void ra_open(void) {
    ra_mb = audiod_connect(200);
    if (!ra_mb) { printf("racer3d: audiod is not running, sound is off\n"); return; }
    if (audiod_stream_open(ra_mb, RA_RATE, 1, AUDIOD_CARD_DEFAULT, &ra_st) != 0) {
        printf("racer3d: audiod refused a stream, sound is off\n");
        munmap(ra_mb, sizeof(audiod_shm_t));
        ra_mb = NULL;
    }
}

static void ra_close(void) {
    if (!ra_mb) return;
    audiod_stream_close(ra_mb, &ra_st);
    munmap(ra_mb, sizeof(audiod_shm_t));
    ra_mb = NULL;
}

/* Turns the game's state into mixer targets and one-shot sounds. */
static void ra_control(const ra_state_t *s) {
    if (s->lights != ra_prev.lights) {
        if (s->lights >= 1 && s->lights <= 3) ra_beep(440.0f, 0.22f, 0, 0.35f);
        else if (s->lights == 4 && ra_prev.lights) ra_beep(880.0f, 0.60f, 0, 0.40f);
    }
    if (s->lap > ra_prev.lap && ra_prev.lap) {
        ra_beep(660.0f, 0.12f, 0, 0.30f);
        ra_beep(990.0f, 0.25f, 0.12f, 0.30f);
    }
    if (s->finished && !ra_prev.finished) {
        ra_beep(523.0f, 0.20f, 0.00f, 0.35f);
        ra_beep(659.0f, 0.20f, 0.18f, 0.35f);
        ra_beep(784.0f, 0.20f, 0.36f, 0.35f);
        ra_beep(1047.0f, 0.70f, 0.54f, 0.35f);
    }
    if (s->boosting && !ra_prev.boosting) ra_whoosh = 1.0f;
    if (s->hits != ra_prev.hits && ra_crash < 0.3f) { ra_crash = 1.0f; ra_ph_thump = 0; }
    ra_prev = *s;

    /* revs climb through each gear and drop on the change */
    float g = s->speed * 5.0f;
    int gear = (int)g;
    if (gear > 4) gear = 4;
    float rpm = gear ? 0.45f + 0.55f * (g - (float)gear) : 0.15f + 0.85f * g;
    if (s->lights < 4) rpm = s->throttle ? 0.75f : 0.15f;   /* revving on the grid */

    int on = !s->paused;
    ra_tg_f        = 45.0f + 140.0f * rpm + (s->boosting ? 14.0f : 0.0f);
    ra_tg_engine   = on ? (s->throttle ? 0.34f : 0.22f) : 0.0f;
    ra_tg_throttle = s->throttle ? 1.0f : 0.0f;
    ra_tg_boost    = on && s->boosting ? 1.0f : 0.0f;
    ra_tg_squeal   = on ? s->squeal : 0.0f;
    ra_tg_rumble   = on && s->rumble ? 1.0f : 0.0f;
    ra_tg_scrape   = on && s->scrape ? 1.0f : 0.0f;
    if (!on) ra_whoosh = ra_crash = 0;
}

static float ra_sample(int paused) {
    ra_f        += (ra_tg_f - ra_f) * RA_K(0.0015f);
    ra_engine   += (ra_tg_engine - ra_engine) * RA_K(0.002f);
    ra_throttle += (ra_tg_throttle - ra_throttle) * RA_K(0.002f);
    ra_boost    += (ra_tg_boost - ra_boost) * RA_K(0.0012f);
    ra_squeal   += (ra_tg_squeal - ra_squeal) * RA_K(0.002f);
    ra_rumble   += (ra_tg_rumble - ra_rumble) * RA_K(0.003f);
    ra_scrape   += (ra_tg_scrape - ra_scrape) * RA_K(0.004f);

    float n = ra_noise();
    ra_lp_a += (n - ra_lp_a) * 0.35f;                 /* bright noise ...        */
    ra_lp_b += (n - ra_lp_b) * RA_K(0.12f);           /* ... minus dull = a hiss */
    ra_lp_low += (n - ra_lp_low) * RA_K(0.035f);      /* low roar ...            */
    ra_lp_low2 += (ra_lp_low - ra_lp_low2) * RA_K(0.06f);  /* ... with no fizz   */
    ra_lp_wobble += (n - ra_lp_wobble) * RA_K(0.004f);
    float hiss = ra_lp_a - ra_lp_b;

    /* engine: two slightly detuned saws over a sine an octave down, pulsing at
     * the firing rate, then a low-pass that opens with throttle and revs */
    float fire = ra_sine(ra_phase(&ra_ph2, ra_f * 0.5f));
    float e = ra_saw(&ra_ph1, ra_f) * (0.62f + 0.38f * fire) + fire * 0.55f;
    e += ra_lp_low2 * 1.6f;                           /* combustion roughness */
    e *= 1.0f + 0.5f * ra_throttle;                   /* drive into a soft clip */
    e /= 1.0f + (e < 0 ? -e : e) * 0.6f;
    float open = RA_K(0.07f + 0.10f * ra_throttle) + ra_f * 0.00012f;
    ra_lp_engine  += (e - ra_lp_engine) * open;
    ra_lp_engine2 += (ra_lp_engine - ra_lp_engine2) * open;
    ra_lp_in += (ra_lp_engine2 - ra_lp_in) * 0.004f;  /* strip DC and sub-rumble */
    float motor = (ra_lp_engine2 - ra_lp_in) * ra_engine * 1.45f * ra_vol_engine;
    float out = 0;

    /* nitro: a jet roar that rises in pitch as it builds */
    float jet = ra_band(&ra_jet_lp, &ra_jet_bp, n, 500.0f + 900.0f * ra_boost, 0.55f);
    out += (jet * 0.34f + ra_lp_low2 * 1.1f) * ra_boost;
    out += (hiss * 0.55f + jet * 0.18f) * ra_whoosh * ra_whoosh;
    ra_whoosh *= 0.99993f;

    /* tyres: ringing noise plus two close tones that beat against each other */
    float w = ra_lp_wobble * 900.0f;
    float sq = ra_band(&ra_sq_lp, &ra_sq_bp, n, 1150.0f + w, 0.07f) * 0.13f
             + (ra_sine(ra_phase(&ra_ph_sq, 1080.0f + w))
                + ra_sine(ra_phase(&ra_ph_sq2, 1210.0f + w))) * 0.025f;
    out += sq * ra_squeal;

    float shake = 0.65f + 0.35f * ra_sine(ra_phase(&ra_ph_shake, 19.0f));
    out += ra_lp_low2 * 3.0f * shake * ra_rumble;
    out += (hiss * 0.30f + ra_lp_low2) * shake * ra_scrape;

    if (ra_crash > 0.001f) {
        out += (ra_sine(ra_phase(&ra_ph_thump, 40.0f + 90.0f * ra_crash)) * 0.6f
                + ra_lp_b * 1.2f) * ra_crash * ra_crash;
        ra_crash *= 0.99984f;
    }

    for (int i = 0; i < RA_BEEPS; i++) {
        ra_beep_t *b = &ra_beeps[i];
        if (!b->left || paused) continue;
        if (b->wait) { b->wait--; continue; }
        int age = b->len - b->left;
        float env = 1.0f;
        if (age < 320) env = (float)age / 320.0f;               /* no clicks */
        if (b->left < 2400) env *= (float)b->left / 2400.0f;
        out += ra_sine(ra_phase(&b->ph, b->freq)) * b->vol * env;
        b->left--;
    }
    return motor + out * ra_vol_fx;
}

/* Call once per game frame: keeps about RA_TARGET frames queued. */
static void ra_update(const ra_state_t *s) {
    if (!ra_mb) return;
    ra_control(s);

    audiod_stream_t *r = ra_st.ring;
    uint32_t queued = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE) -
                      __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
    if (queued >= RA_TARGET) return;
    uint32_t n = RA_TARGET - queued;

    for (uint32_t i = 0; i < n; i++) {
        float v = ra_sample(s->paused && !s->menu);    /* menus may beep */
        v /= 1.0f + (v < 0 ? -v : v) * 0.35f;                  /* soft limit */
        v *= ra_mute ? 0.0f : 30000.0f * ra_vol_master;
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        ra_out[i] = (int16_t)v;
    }
    audiod_stream_write(&ra_st, ra_out, n);
}
