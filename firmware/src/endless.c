/* SPDX-License-Identifier: GPL-3.0-only */
/* ENDLESS MEMORY: a firmware for the M-VAVE FM-1, built on Dinghy (zvenson), Felucca (Leo Kuroshita, Hügelton
 * Instruments) and SLOOP (isod89).
 *
 * The sound: ENDLESS. Every voice is a Shepard tone: eight partials spaced by an interval (ALGORITHM: octaves,
 * fifths, ...) under a bell of brightness. CLIMB moves all partials up or down for ever: the pitch seems to rise or
 * fall without end, because partials fade in at the bottom and out at the top.
 *
 * The sequencer: STAIRCASE. Play a short phrase (2 to 8 notes, REC on). It repeats, and every repeat moves it by
 * MOVE steps of the scale, up or down, so the melody climbs (or falls) for ever, as the sound does.
 *
 * SCALE and the transpose (ROOT) act last, on what you hear: what is recorded stays as it was played.
 *
 * The panel (every button does what its label says; only SEL and HOME have new jobs):
 *   EDIT   the engine: CLIMB, BRIGHT, WIDTH, BLUR        ALGORITHM  the spacing of the partials
 *   ENV    the volume envelope; again: the brightness envelope
 *   LFO    RATE, DEPTH, SHAPE, TO (what it moves)        FX     ECHO, TIME, SPACE, TONE
 *   ARP    arpeggiator on / off and its page             SEQ    the staircase: MOVE, REPEATS, RATE, GATE
 *   GLO    TEMPO, SCALE, ROOT, MIDI channel; here the keys set the root (and transpose everything)
 *   SELECT tempo, everywhere
 *   PLAY   start / stop          REC  record a new phrase on / off (hold 1 s: erase it)
 *   SEL    FREEZE: like a sustain pedal that stays down  HOME   the home page: the filters (HP and LP, freq and res)
 *   SAVE   save the sound and memory (hold SAVE and turn PRESETS: save to another place)
 *   PRESETS  eight sounds, loaded at once                OCT- OCT+  octave
 * Hold a page button and turn a knob: you edit that page and come back when you let go. */
#define APP_NAME "ENDLESS MEMORY"
#define STORE_MAGIC 0x4D454D45u                 /* "EMEM": our own data */
#define CV_MAX (240u * 64u)
static void app_idle(void);
#define LCD_IDLE app_idle
#include "platform.c"
#include "em_tables.h"


#ifdef DINGHY_HOST
static uint32_t em_ticks(void) { return fm1_ms * 24000u; }
#else
static uint32_t em_ticks(void) { return fm1_ticks(); }
#endif

/* ================================================================ the data */
#define NV 6u                                   /* voices */
#define NP 8u                                   /* partials a voice */
#define NPRESET 8u

typedef struct {
    int16_t alg, climb, bright, width, blur;    /* EDIT */
    int16_t a, d, s, r;                         /* ENV (volume) */
    int16_t ta, td, ts, tamt;                   /* ENV (brightness) */
    int16_t lrate, ldepth, lshape, ldest;       /* LFO */
    int16_t echo, etime, space, tone;           /* FX */
    int16_t arp, amode, arate, aoct, agate;     /* ARP */
    int16_t smove, sreps, srate, sgate;         /* SEQ: the staircase */
    int16_t level;
    char name[10];
    int16_t hpf, hpq, lpf, lpq;                 /* the 2-pole filters before echo and space (STAGE page) */
} patch_t;
#define MAXPH 8u                                /* notes in a phrase */
typedef struct { uint32_t ver; patch_t p; uint8_t n, pad[3]; uint8_t note[MAXPH]; } preset_t;
#define PRESET_VER 0x454D0004u

static patch_t P;
static uint8_t ph_note[MAXPH], ph_n;            /* the phrase, as played */

typedef struct { uint32_t ver; int16_t tempo, scale, root, ch, oct, preset; } glob_t;   /* root: transpose -12..12 */
static glob_t G = {2, 96, 0, 0, 0, 0, 0};

/* ================================================================ the sound (audio interrupt) */
static const int16_t SPACING[6] = {768, 448, 320, 384, 256, 800};   /* 1/64 semitone: 12, 7, 5, 6, 4, 12.5 */
static const int8_t DETUNE[NP] = {-29, 17, -8, 31, -21, 5, 24, -13}; /* BLUR's spread of each partial */

static volatile struct {                        /* written by the main loop, read by the interrupt */
    int32_t climb_inc, S, bright, width, blur;
    uint32_t att, dec, sus, rel, tatt, tdec, tsus;
    int32_t tamt, lfo_depth, lfo_shape, lfo_dest, level, bend;
    uint32_t lfo_inc;
    int32_t echo_mix, echo_fb, echo_len, space, rev_fb, lp_k;
    int32_t hp_a1, hp_a2, hp_a3, hp_k, lf_a1, lf_a2, lf_a3;   /* Q24 */
} E;
static int32_t lim_g = 32768;
static volatile int32_t out_lev_pub;            /* the output after the limiter, a slow peak (the sound line's meter) */
static int32_t hpL1, hpL2, hpR1, hpR2, lfL1, lfL2, lfR1, lfR2;   /* the filters' two states, each side */

/* a zero-delay state-variable filter step (2 poles); returns the low-pass, *bp the band-pass.
 * The damping never goes below 0.25, so it rings but never sings by itself. */
static inline int32_t svf(int32_t x, int32_t *s1, int32_t *s2, int32_t a1, int32_t a2, int32_t a3, int32_t *bp)
{
    int32_t v3 = x - *s2;
    int32_t v1 = (int32_t)(((int64_t)a1 * *s1 + (int64_t)a2 * v3) >> 24);
    int32_t v2 = *s2 + (int32_t)(((int64_t)a2 * *s1 + (int64_t)a3 * v3) >> 24);
    *s1 = 2 * v1 - *s1;
    *s2 = 2 * v2 - *s2;
    *bp = v1;
    return v2;
}

typedef struct {
    volatile uint8_t note, vel, gate, trig;
    uint8_t raw;                                /* (main loop) the note as played, before scale and transpose */
    volatile uint8_t stage, tstage;
    volatile int32_t env, tenv;                 /* Q24 */
    uint32_t ph[NP], inc[NP];
    int32_t aL[NP], aR[NP];                     /* Q23: the levels now */
    int32_t tL[NP], tR[NP];                     /* Q15: where they go in this tick */
    uint32_t off_at, age;                       /* (main loop) */
    uint8_t timed;                              /* (main loop) started by the memory or the arp: off_at stops it */
} voice_t;
static voice_t V[NV];

static volatile int32_t climb;                  /* where the partials are: 1/64 semitone << 16, 0 .. S << 16 */
static volatile uint32_t lfo_ph;
static volatile int32_t lfo_now;                /* -32767 .. 32767 */
static uint32_t lfo_rnd = 0x1234567u, lfo_prev, lfo_target;
static volatile uint32_t isr_us;                /* how long the last render took */

static int16_t echo_buf[44100] __attribute__((section(".pool")));
static int16_t cb0[1557] __attribute__((section(".pool")));
static int16_t cb1[1617] __attribute__((section(".pool")));
static int16_t cb2[1491] __attribute__((section(".pool")));
static int16_t cb3[1422] __attribute__((section(".pool")));
static int16_t ap0[225] __attribute__((section(".pool")));
static int16_t ap1[556] __attribute__((section(".pool")));
static int16_t ap2[341] __attribute__((section(".pool")));
static int16_t ap3[441] __attribute__((section(".pool")));
static uint32_t echo_pos, ci0, ci1, ci2, ci3, ai0, ai1, ai2, ai3;
static int32_t cf0, cf1, cf2, cf3, lpL, lpR;

static uint32_t rnd32(uint32_t *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }
static int32_t clip16(int32_t x) { return x > 32767 ? 32767 : x < -32767 ? -32767 : x; }
static int32_t iabs(int32_t x) { return x < 0 ? -x : x; }

static int32_t lfo_shape_at(uint32_t ph, int32_t shape)
{
    int32_t t = (int32_t)(ph >> 16);            /* 0 .. 65535 */
    switch (shape) {
    case 0: return SINE[ph >> 22];
    case 1: return t < 32768 ? t * 2 - 32767 : 32767 - (t - 32768) * 2;
    case 2: return t < 32768 ? 32767 : -32767;
    case 3: return 32767 - t;
    default: return 0;
    }
}

static void lfo_tick(void)
{
    uint32_t old = lfo_ph, ph = old + E.lfo_inc;
    lfo_ph = ph;
    if (E.lfo_shape >= 4) {                     /* random: a new value each cycle; drift: glides to it */
        if (ph < old) { lfo_prev = lfo_target; lfo_target = rnd32(&lfo_rnd) & 0xFFFFu; }
        if (E.lfo_shape == 4) lfo_now = (int32_t)lfo_target - 32768;
        else {
            int32_t a = (int32_t)lfo_prev - 32768, b = (int32_t)lfo_target - 32768, f = (int32_t)(ph >> 17);
            lfo_now = a + (((b - a) * f) >> 15);
        }
    } else
        lfo_now = lfo_shape_at(ph, E.lfo_shape);
}

static void env_tick(voice_t *v)
{
    int32_t e = v->env, t = v->tenv;
    uint8_t st = v->stage, ts = v->tstage;
    if (v->trig) { v->trig = 0; st = 1; ts = 1; }
    if (!v->gate && st && st < 3u) { st = 3; ts = 3; }
    switch (st) {
    case 1:
        e += (int32_t)E.att;
        if (e >= (1 << 24)) { e = 1 << 24; st = 2; }
        break;
    case 2:
        e -= (int32_t)(((int64_t)(e - (int32_t)E.sus) * E.dec) >> 16);   /* (64-bit: the short ends overflowed 32) */
        break;
    case 3:
        e -= (int32_t)(((int64_t)e * E.rel) >> 16);
        if (e < 2048) { e = 0; st = 0; }
        break;
    }
    switch (ts) {
    case 1:
        t += (int32_t)E.tatt;
        if (t >= (1 << 24)) { t = 1 << 24; ts = 2; }
        break;
    case 2:
        t -= (int32_t)(((int64_t)(t - (int32_t)E.tsus) * E.tdec) >> 16);
        break;
    case 3:
        t -= (int32_t)(((int64_t)t * E.rel) >> 16);
        break;
    }
    v->env = e; v->tenv = t; v->stage = st; v->tstage = ts;
}

/* the partials' pitches and target levels for one control tick (32 frames) */
static void voice_tick(voice_t *v, int32_t c, int32_t S, int32_t R, uint32_t inv_half, int32_t m_pitch,
                       int32_t m_bright, int32_t m_width, int32_t trem)
{
    uint32_t k, invw;
    int32_t a[NP], sum = 0, f, gain, w, br, keep = 32767 - E.blur * 70;
    br = E.bright + m_bright + (((v->tenv >> 9) * E.tamt) >> 15);
    w = E.width + m_width;
    if (w < 96) w = 96;
    invw = (256u << 16) / (uint32_t)w;
    for (k = 0; k < NP; k++) {
        int32_t x = (int32_t)k * S + c, d, e, b, p;
        uint32_t ie, ib;
        if (x >= R) x -= R;
        d = x - (R >> 1);
        ie = ((uint32_t)iabs(d) * inv_half) >> 16;
        e = ie >= 256u ? 0 : BELL[ie];
        ib = ((uint32_t)iabs(d - br) * invw) >> 16;
        b = ib >= 256u ? 0 : BELL[ib];
        p = (int32_t)v->note * 64 + d + E.bend + m_pitch + ((DETUNE[k] * E.blur) >> 5);
        a[k] = (e * b) >> 15;
        if (p < 30 * 64)                        /* the deepest partials fade out from 46 Hz to 23 Hz: no rumble for small speakers */
            a[k] = p <= 18 * 64 ? 0 : a[k] * (p - 18 * 64) / (12 * 64);
        if (p < 16 * 64 || p >= 131 * 64) { a[k] = 0; p = 60 * 64; }
        v->inc[k] = INC_TOP[(uint32_t)p % 768u] >> (10u - (uint32_t)p / 768u);
        sum += a[k];
    }
    gain = (((v->env >> 9) * (int32_t)v->vel) >> 7) * E.level * 2 >> 9;   /* Q15 (some room before the limiter) */
    gain = (gain * trem) >> 15;
    f = sum < 32768 ? gain : (int32_t)(((uint32_t)gain << 15) / (uint32_t)sum);
    for (k = 0; k < NP; k++) {
        int32_t t = (a[k] * f) >> 15, ts = (t * keep) >> 15;
        v->tL[k] = (k & 1u) ? ts : t;
        v->tR[k] = (k & 1u) ? t : ts;
    }
}

static void render_voice(voice_t *v, int32_t *bl, int32_t *br)
{
    uint32_t k, i;
    for (k = 0; k < NP; k++) {
        int32_t aL = v->aL[k], aR = v->aR[k], dL = ((v->tL[k] << 8) - aL) >> 5, dR = ((v->tR[k] << 8) - aR) >> 5;
        uint32_t ph = v->ph[k], inc = v->inc[k];
        if (!aL && !aR && !dL && !dR) { v->ph[k] = ph + inc * 32u; continue; }
        for (i = 0; i < 32u; i++) {
            int32_t s, s0;
            ph += inc;
            s0 = SINE[ph >> 22];                /* read between the table's points: clean low notes */
            s = s0 + (((SINE[((ph >> 22) + 1u) & 1023u] - s0) * (int32_t)(ph >> 6 & 0xFFFFu)) >> 16);
            aL += dL; aR += dR;
            bl[i] += (s * (aL >> 8)) >> 15;
            br[i] += (s * (aR >> 8)) >> 15;
        }
        v->ph[k] = ph;
        v->aL[k] = v->tL[k] << 8;
        v->aR[k] = v->tR[k] << 8;
    }
}

static int32_t comb(int16_t *buf, uint32_t n, uint32_t *i, int32_t *filt, int32_t in, int32_t fb)
{
    int32_t y = buf[*i];
    *filt = y + (((*filt - y) * 13107) >> 15);  /* damping 0.4 */
    buf[*i] = (int16_t)clip16(in + ((*filt * fb) >> 15));
    if (++*i >= n) *i = 0;
    return y;
}
static int32_t allpass(int16_t *buf, uint32_t n, uint32_t *i, int32_t in)
{
    int32_t b = buf[*i];
    buf[*i] = (int16_t)clip16(in + (b >> 1));
    if (++*i >= n) *i = 0;
    return b - in;
}

static void app_audio(int32_t *out, uint32_t n)
{
    uint32_t t0 = em_ticks(), j, i, vi;
    int32_t S = E.S, R = S * (int32_t)NP, bl[32], br[32];
    uint32_t inv_half;
    if (S < 64) return;                         /* (not set up yet) */
    inv_half = (256u << 16) / (uint32_t)(R >> 1);
    for (j = 0; j + 32u <= n; j += 32u) {
        int32_t c, m_pitch = 0, m_bright = 0, m_width = 0, m_climb = 0, trem = 32767, ld = E.lfo_depth;
        lfo_tick();
        switch (E.lfo_dest) {                   /* what the LFO moves */
        case 0: m_pitch = (lfo_now * ld * 128 / 100) >> 15; break;
        case 1: m_climb = (lfo_now * ld) >> 4; break;
        case 2: m_bright = (lfo_now * ld * 15) >> 15; break;
        case 3: m_width = (lfo_now * ld * 12) >> 15; break;
        case 4: trem = 32767 - ((ld * 327 / 2) * ((lfo_now + 32767) >> 1) >> 14); break;
        }
        c = climb + E.climb_inc + m_climb;
        if (c >= (S << 16) || c < 0) {
            c %= S << 16;
            if (c < 0) c += S << 16;
        }
        climb = c;
        for (i = 0; i < 32u; i++) bl[i] = br[i] = 0;
        for (vi = 0; vi < NV; vi++) {
            voice_t *v = &V[vi];
            env_tick(v);
            if (!v->stage && !v->env) {
                uint32_t k, any = 0;
                for (k = 0; k < NP; k++) { v->tL[k] = v->tR[k] = 0; any |= (uint32_t)(v->aL[k] | v->aR[k]); }
                if (!any) continue;
            } else
                voice_tick(v, c >> 16, S, R, inv_half, m_pitch, m_bright, m_width, trem);
            render_voice(v, bl, br);
        }
        for (i = 0; i < 32u; i++) {             /* the effects: echo and space side by side, both fed by the dry sound */
            int32_t L = bl[i], Rr = br[i], m, oL, oR;
            if (E.lp_k < 65000) {
                lpL += (int32_t)(((int64_t)(L - lpL) * E.lp_k) >> 16);
                lpR += (int32_t)(((int64_t)(Rr - lpR) * E.lp_k) >> 16);
                L = lpL; Rr = lpR;
            }
            {                                   /* high-pass, then low-pass: what echo and space (and the dry sound) hear */
                int32_t b, lo, k = E.hp_k;
                lo = svf(L, &hpL1, &hpL2, E.hp_a1, E.hp_a2, E.hp_a3, &b);
                L = L - (int32_t)(((int64_t)k * b) >> 24) - lo;
                lo = svf(Rr, &hpR1, &hpR2, E.hp_a1, E.hp_a2, E.hp_a3, &b);
                Rr = Rr - (int32_t)(((int64_t)k * b) >> 24) - lo;
                L = svf(L, &lfL1, &lfL2, E.lf_a1, E.lf_a2, E.lf_a3, &b);
                Rr = svf(Rr, &lfR1, &lfR2, E.lf_a1, E.lf_a2, E.lf_a3, &b);
            }
            m = (L + Rr) >> 1;
            oL = L; oR = Rr;
            if (E.echo_mix) {
                uint32_t rp = echo_pos + 44100u - (uint32_t)E.echo_len;
                int32_t e;
                if (rp >= 44100u) rp -= 44100u;
                e = echo_buf[rp];
                echo_buf[echo_pos] = (int16_t)clip16((m >> 1) + ((e * E.echo_fb) >> 15));
                if (++echo_pos >= 44100u) echo_pos = 0;
                oL += (e * E.echo_mix) >> 15;
                oR += (e * E.echo_mix) >> 15;
            }
            if (E.space) {
                int32_t in = m >> 5, fb = E.rev_fb, wl, wr;
                wl = comb(cb0, 1557, &ci0, &cf0, in, fb) + comb(cb2, 1491, &ci2, &cf2, in, fb);
                wr = comb(cb1, 1617, &ci1, &cf1, in, fb) + comb(cb3, 1422, &ci3, &cf3, in, fb);
                wl = allpass(ap1, 556, &ai1, allpass(ap0, 225, &ai0, wl));
                wr = allpass(ap3, 441, &ai3, allpass(ap2, 341, &ai2, wr));
                oL += (wl * E.space) >> 14;
                oR += (wr * E.space) >> 14;
            }
            bl[i] = oL; br[i] = oR;
        }
        {                                       /* a limiter: never clips, never crunches. It drops at once and comes back
                                                 * over most of a second, so it never follows a low note's waveform */
            int32_t pk = 0, g0 = lim_g, g1, dg;
            for (i = 0; i < 32u; i++) { int32_t a = iabs(bl[i]), b = iabs(br[i]); if (a > pk) pk = a; if (b > pk) pk = b; }
            g1 = pk > 26000 ? (int32_t)((26000u << 15) / (uint32_t)pk) : 32768;
            if (g1 > g0) g1 = g0 + ((g1 - g0) >> 10);  /* (lets go slowly: ~0.7 s) */
            else g0 = g1;                       /* (and takes hold at once, from the block's first sample) */
            lim_g = g1;
            {
                int32_t o = (int32_t)(((int64_t)pk * g1) >> 15), l = out_lev_pub;
                out_lev_pub = o > l ? o : l - (l >> 6);
            }
            dg = (g1 - g0) / 32;
            for (i = 0; i < 32u; i++) {
                int32_t g = g0 + dg * (int32_t)i;
                out[2u * (j + i)] += clip16((int32_t)(((int64_t)bl[i] * g) >> 15));
                out[2u * (j + i) + 1u] += clip16((int32_t)(((int64_t)br[i] * g) >> 15));
            }
        }
    }
    isr_us = (em_ticks() - t0) / 24u;
}

/* ================================================================ scales and the transpose (they act last) */
typedef struct { const char *name, *full; uint16_t mask; } scale_t;
#define SC(a, b, c, d, e, f, g, h, i, j, k, l) ((a) | (b) << 1 | (c) << 2 | (d) << 3 | (e) << 4 | (f) << 5 | (g) << 6 | (h) << 7 | (i) << 8 | (j) << 9 | (k) << 10 | (l) << 11)
static const scale_t SCALES[] = {           /* bit n: n semitones above the root */
    {"CHROM", "CHROMATIC", 0xFFF},
    {"MAJOR", "MAJOR", SC(1,0,1,0,1,1,0,1,0,1,0,1)},
    {"MINOR", "MINOR", SC(1,0,1,1,0,1,0,1,1,0,1,0)},
    {"DORIAN", "DORIAN", SC(1,0,1,1,0,1,0,1,0,1,1,0)},
    {"PHRYG", "PHRYGIAN", SC(1,1,0,1,0,1,0,1,1,0,1,0)},
    {"LYDIAN", "LYDIAN", SC(1,0,1,0,1,0,1,1,0,1,0,1)},
    {"MIXO", "MIXOLYDIAN", SC(1,0,1,0,1,1,0,1,0,1,1,0)},
    {"HARMMIN", "HARMONIC MINOR", SC(1,0,1,1,0,1,0,1,1,0,0,1)},
    {"PENTMAJ", "PENTATONIC MAJOR", SC(1,0,1,0,1,0,0,1,0,1,0,0)},
    {"PENTMIN", "PENTATONIC MINOR", SC(1,0,0,1,0,1,0,1,0,0,1,0)},
    {"BLUES", "BLUES", SC(1,0,0,1,0,1,1,1,0,0,1,0)},
    {"WHOLE", "WHOLE TONE", SC(1,0,1,0,1,0,1,0,1,0,1,0)},
    {"DIMIN", "DIMINISHED", SC(1,0,1,1,0,1,1,0,1,1,0,1)},
    {"HIJAZ", "HIJAZ", SC(1,1,0,0,1,1,0,1,1,0,1,0)},
    {"BHAIRAV", "BHAIRAV", SC(1,1,0,0,1,1,0,1,1,0,0,1)},
    {"PERSIAN", "PERSIAN", SC(1,1,0,0,1,1,1,0,1,0,0,1)},
    {"HUNGAR", "HUNGARIAN MINOR", SC(1,0,1,1,0,0,1,1,1,0,0,1)},
    {"HIRAJO", "HIRAJOSHI", SC(1,0,1,1,0,0,0,1,1,0,0,0)},
    {"IN SEN", "IN SEN", SC(1,1,0,0,0,1,0,1,0,0,1,0)},
    {"IWATO", "IWATO", SC(1,1,0,0,0,1,1,0,0,0,1,0)},
    {"KUMOI", "KUMOI", SC(1,0,1,1,0,0,0,1,0,1,0,0)},
    {"PELOG", "PELOG", SC(1,1,0,1,0,0,0,1,1,0,0,0)},
    {"EGYPT", "EGYPTIAN", SC(1,0,1,0,0,1,0,1,0,0,1,0)},
    {"PROMETH", "PROMETHEUS", SC(1,0,1,0,1,0,1,0,0,1,1,0)},
    {"ENIGMA", "ENIGMATIC", SC(1,1,0,0,1,0,1,0,1,0,1,1)},
    {"AUGMENT", "AUGMENTED", SC(1,0,0,1,1,0,0,1,1,0,0,1)},
};
#define NSCALE ((int16_t)(sizeof SCALES / sizeof SCALES[0]))
static const char *SCALE_SHORT[NSCALE];         /* (filled at boot, for the knob's names) */

static uint32_t in_scale(uint32_t note)
{
    uint32_t root = (uint32_t)(G.root + 24) % 12u;
    return SCALES[G.scale % NSCALE].mask >> ((note + 12u - root) % 12u) & 1u;
}
static uint32_t out_note(uint32_t raw)          /* what you hear: transposed, then the nearest note of the scale */
{
    int32_t n = (int32_t)raw + G.root, d;
    if (n < 0) n = 0;
    if (n > 127) n = 127;
    for (d = 0; d < 7; d++) {
        if (n - d >= 0 && in_scale((uint32_t)(n - d))) return (uint32_t)(n - d);
        if (n + d <= 127 && in_scale((uint32_t)(n + d))) return (uint32_t)(n + d);
    }
    return (uint32_t)n;
}
static uint32_t scale_move(uint32_t note, int32_t dir)   /* the next note of the scale up (1) or down (-1) */
{
    uint32_t i;
    for (i = 0; i < 12u; i++) {
        note = (uint32_t)((int32_t)note + dir);
        if (note < 12u || note > 115u) return note < 12u ? 12u : 115u;
        if (in_scale(note)) return note;
    }
    return note;
}

/* ================================================================ notes */
static uint32_t ages, last_out = 255;
static void voice_on(uint32_t raw, uint32_t vel, uint32_t timed_ms)
{
    uint32_t v, pick = 0, best = 0xFFFFFFFFu, note = out_note(raw);
    if (raw > 127u || !vel) return;
    for (v = 0; v < NV; v++) {                  /* the same note, else a quiet voice, else the oldest */
        uint32_t score = V[v].note == note && (V[v].gate || V[v].stage) ? 0u
                       : V[v].gate ? 0x80000000u + V[v].age : 1u + ((uint32_t)V[v].env >> 10);
        if (score < best) { best = score; pick = v; }
    }
    V[pick].note = (uint8_t)note;
    V[pick].raw = (uint8_t)raw;
    V[pick].vel = (uint8_t)(vel > 127u ? 127u : vel);
    V[pick].age = ++ages;
    V[pick].timed = timed_ms != 0;
    V[pick].off_at = fm1_ms + timed_ms;
    V[pick].gate = 1;
    V[pick].trig = 1;
    last_out = note;
}
static void voice_off(uint32_t raw)             /* the voices a key (or MIDI) started */
{
    uint32_t v;
    for (v = 0; v < NV; v++)
        if (V[v].raw == raw && !V[v].timed) V[v].gate = 0;
}
static void voices_all_off(void)
{
    uint32_t v;
    for (v = 0; v < NV; v++) V[v].gate = 0;
}
static int quiet(void)
{
    uint32_t v;
    for (v = 0; v < NV; v++)
        if (V[v].gate || V[v].stage) return 0;
    return 1;
}

/* ================================================================ names on the screen */
static const char *const ALG_NAME[6] = {"OCTAVES", "FIFTHS", "FOURTHS", "TRITONES", "THIRDS", "STRETCHED"};
static const char *const SHAPE_NAME[6] = {"SINE", "TRI", "SQUARE", "SAW", "RANDOM", "DRIFT"};
static const char *const DEST_NAME[5] = {"PITCH", "CLIMB", "BRIGHT", "WIDTH", "VOLUME"};
static const char *const AMODE_NAME[6] = {"UP", "DOWN", "UPDOWN", "RANDOM", "PLAYED", "CHORD"};
static const char *const RATE_NAME[6] = {"1/4", "1/8", "1/8T", "1/16", "1/16T", "1/32"};
static const uint8_t RATE_T[6] = {24, 12, 8, 6, 4, 3};
static const char *const ETIME_NAME[7] = {"1/16", "1/8T", "1/8", "3/16", "1/4", "3/8", "1/2"};
static const uint8_t ETIME_T[7] = {6, 8, 12, 18, 24, 36, 48};
static const char *const NOTE_NAME[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
static const char *const CH_NAME[17] = {"OMNI", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13",
                                        "14", "15", "16"};
#define REPS_ENDLESS 17

/* ================================================================ the factory sounds */
static const patch_t FACTORY[NPRESET] = {
    /* alg climb bright width blur | a d s r | ta td ts tamt | lrate depth shape dest | echo etime space tone |
       arp mode rate oct gate | move repeats rate gate | level name */
    {0, 18, 0, 55, 12, 35, 60, 80, 62, 40, 60, 30, 10, 20, 0, 0, 2, 22, 4, 45, 85, 0, 0, 3, 1, 60, 1, REPS_ENDLESS, 1, 70, 90, "ENDLESS", 0, 0, 100, 0},
    {0, -30, 6, 45, 20, 20, 55, 70, 58, 30, 55, 20, 12, 25, 10, 5, 2, 30, 3, 40, 80, 0, 0, 3, 1, 60, -1, REPS_ENDLESS, 1, 80, 90, "DESCENT", 0, 0, 100, 0},
    {0, 0, -6, 70, 6, 15, 40, 100, 45, 30, 50, 40, 0, 45, 6, 0, 0, 0, 2, 25, 70, 0, 0, 3, 1, 60, 2, 4, 0, 90, 95, "ORGAN", 0, 0, 100, 0},
    {1, 10, 12, 50, 30, 45, 65, 75, 70, 60, 70, 20, 8, 15, 30, 5, 2, 25, 4, 60, 75, 0, 0, 3, 1, 60, 1, 8, 1, 60, 90, "FIFTHS", 0, 0, 100, 0},
    {3, -55, 0, 35, 45, 5, 50, 30, 50, 5, 45, 0, 24, 55, 40, 2, 2, 35, 3, 30, 65, 1, 2, 3, 2, 50, -2, REPS_ENDLESS, 3, 50, 85, "TRITONE", 0, 0, 100, 0},
    {5, 6, 24, 22, 15, 2, 45, 0, 60, 2, 40, 0, -18, 30, 20, 0, 0, 30, 5, 55, 95, 0, 0, 3, 1, 60, 3, 6, 3, 40, 90, "GLASS", 0, 0, 100, 0},
    {0, 25, 10, 50, 10, 2, 35, 40, 40, 2, 30, 10, 20, 62, 85, 2, 4, 20, 2, 30, 80, 1, 0, 3, 2, 45, 1, REPS_ENDLESS, 3, 35, 90, "PULSE", 0, 0, 100, 0},
    {4, 3, -10, 60, 85, 60, 70, 85, 80, 70, 80, 40, 0, 10, 60, 5, 2, 15, 6, 80, 60, 0, 0, 3, 1, 60, -1, 12, 0, 100, 90, "DUST", 0, 0, 100, 0},
};
static const uint8_t FACTORY_PH[NPRESET][MAXPH + 1] = {     /* n, notes: a phrase for every sound */
    {4, 57, 60, 64, 67}, {4, 69, 67, 64, 60}, {3, 48, 55, 60}, {5, 60, 62, 67, 69, 72},
    {3, 60, 66, 63}, {6, 72, 76, 79, 83, 79, 76}, {4, 60, 60, 67, 63}, {2, 57, 64},
};

/* ================================================================ the clock, the staircase, the arp */
static uint32_t ext_last_ms, ext_seen;          /* an external MIDI clock */
static uint32_t clk_acc, clk_last;              /* the internal one (24 a quarter) */
static uint32_t t24, beat_ms;                   /* free ticks (the arp) */
static uint32_t running, rec, rec_fresh;
static uint32_t st_t, st_idx, st_rep;           /* the staircase: its own ticks, the note, the repeat */
static int32_t st_off;                          /* how far it has climbed, in semitones (wraps at an octave) */
static uint32_t st_lit_ms, st_last = 255;
static uint32_t rnd_s = 0x9E3779B9u;

static uint32_t step_ms(void) { return 15000u / (uint32_t)(G.tempo < 20 ? 20 : G.tempo); }

static void stair_step(void)
{
    uint32_t gate;
    if (!ph_n) return;
    if (st_idx >= ph_n) st_idx = 0;
    gate = step_ms() * RATE_T[P.srate % 6] / 6u * (uint32_t)P.sgate / 100u;
    if (gate < 10u) gate = 10u;
    st_last = (uint32_t)((int32_t)ph_note[st_idx] + st_off);
    if (st_last <= 127u) voice_on(st_last, 100, gate);
    st_lit_ms = fm1_ms;
    if (++st_idx >= ph_n) {                     /* the phrase is done: the next repeat, a step higher (or lower) */
        st_idx = 0;
        st_rep++;
        if (P.sreps != REPS_ENDLESS && st_rep >= (uint32_t)P.sreps) { st_rep = 0; st_off = 0; }
        else if (P.smove) {
            uint32_t n = (uint32_t)((int32_t)ph_note[0] + st_off), k;
            for (k = 0; k < (uint32_t)iabs(P.smove); k++) n = scale_move(n, P.smove > 0 ? 1 : -1);
            st_off = (int32_t)n - ph_note[0];
            if (st_off >= 12) st_off -= 12;     /* (an octave on: the endless sound hides the jump) */
            if (st_off <= -12) st_off += 12;
        }
    }
}

/* the notes held (keys, MIDI) and frozen: what the arp plays */
static uint8_t held[16], held_n, frozen[16], frozen_n, freeze;
static uint32_t arp_i, arp_dir = 1;
static uint8_t arp_notes[64];

static uint32_t arp_build(void)
{
    uint32_t n = 0, i, j, o, base_n = 0;
    uint8_t base[32];
    for (i = 0; i < held_n; i++) base[base_n++] = held[i];
    for (i = 0; i < frozen_n; i++) {
        for (j = 0; j < base_n && base[j] != frozen[i]; j++) {}
        if (j == base_n && base_n < 32u) base[base_n++] = frozen[i];
    }
    if (P.amode != 4)                           /* (PLAYED keeps the order) */
        for (i = 1; i < base_n; i++)
            for (j = i; j && base[j - 1u] > base[j]; j--) { uint8_t t = base[j]; base[j] = base[j - 1u]; base[j - 1u] = t; }
    for (o = 0; o < (uint32_t)P.aoct && o < 4u; o++)
        for (i = 0; i < base_n && n < 64u; i++)
            if (base[i] + 12u * o < 128u) arp_notes[n++] = (uint8_t)(base[i] + 12u * o);
    return n;
}

static void arp_step(void)
{
    uint32_t n = arp_build(), gate = step_ms() * RATE_T[P.arate % 6] / 6u * (uint32_t)P.agate / 100u, i;
    if (!n) { arp_i = 0; return; }
    if (gate < 8u) gate = 8u;
    switch (P.amode) {
    case 1: arp_i = arp_i ? arp_i - 1u : n - 1u; if (arp_i >= n) arp_i = n - 1u; break;
    case 2:
        if (n == 1u) { arp_i = 0; break; }
        if (arp_dir) { if (++arp_i >= n - 1u) { arp_i = n - 1u; arp_dir = 0; } }
        else if (arp_i == 0u || --arp_i == 0u) { arp_i = 0; arp_dir = 1; }
        break;
    case 3: arp_i = rnd32(&rnd_s) % n; break;
    case 5: for (i = 0; i < n && i < NV; i++) voice_on(arp_notes[i], 100, gate); return;
    default: if (++arp_i >= n) arp_i = 0; break;
    }
    voice_on(arp_notes[arp_i % n], 100, gate);
}

static void on_tick(void)                       /* 24 a quarter note, from the internal or a MIDI clock */
{
    t24++;
    if (P.arp && t24 % RATE_T[P.arate % 6] == 0u) arp_step();
    if (t24 % 24u == 0u) beat_ms = fm1_ms;
    if (!running) return;
    if (st_t % RATE_T[P.srate % 6] == 0u) stair_step();
    st_t++;
}

static void clock_service(void)                 /* from the main loop and while the screen draws */
{
    uint32_t now = em_ticks(), el = now - clk_last, per;
    clk_last = now;
    if (ext_seen && fm1_ms - ext_last_ms < 400u) return;   /* a MIDI clock leads */
    ext_seen = 0;
    per = (2500000u / (uint32_t)(G.tempo < 20 ? 20 : G.tempo)) * 24u;   /* ticks of 24 MHz a clock */
    clk_acc += el;
    if (clk_acc > per * 8u) clk_acc = per;      /* (after a long stall: do not race) */
    while (clk_acc >= per) { clk_acc -= per; on_tick(); }
}

static void transport(uint32_t on)
{
    if (on && !running) { st_t = 0; st_idx = 0; st_rep = 0; st_off = 0; running = 1; clk_acc = 0; on_tick(); }
    else if (!on && running) {
        uint32_t v;
        running = 0;
        for (v = 0; v < NV; v++) if (V[v].timed) V[v].gate = 0;
    }
}

/* playing a note: live (or into the arp), and into the phrase while REC is on */
static void note_in(uint32_t note, uint32_t vel)
{
    uint32_t i;
    if (note > 127u) return;
    if (held_n < 16u) { for (i = 0; i < held_n && held[i] != note; i++) {} if (i == held_n) held[held_n++] = (uint8_t)note; }
    if (!P.arp) voice_on(note, vel, 0);
    if (rec) {
        if (rec_fresh) { ph_n = 0; rec_fresh = 0; st_idx = 0; st_rep = 0; st_off = 0; }
        if (ph_n < MAXPH) ph_note[ph_n++] = (uint8_t)note;
        if (ph_n >= MAXPH) rec = 0;             /* full */
    }
}
static void note_out(uint32_t note)
{
    uint32_t i;
    if (note > 127u) return;
    for (i = 0; i < held_n; i++)
        if (held[i] == note) { held[i] = held[--held_n]; break; }
    if (freeze) {
        for (i = 0; i < frozen_n && frozen[i] != note; i++) {}
        if (i == frozen_n && frozen_n < 16u) frozen[frozen_n++] = (uint8_t)note;
    } else if (!P.arp)
        voice_off(note);
}
static void freeze_set(uint32_t on)
{
    uint32_t i, j;
    freeze = (uint8_t)on;
    if (on) {
        for (i = 0; i < held_n && frozen_n < 16u; i++) frozen[frozen_n++] = held[i];
        return;
    }
    for (i = 0; i < frozen_n; i++) {            /* let go of what is not held */
        for (j = 0; j < held_n && held[j] != frozen[i]; j++) {}
        if (j == held_n && !P.arp) voice_off(frozen[i]);
    }
    frozen_n = 0;
}

/* ================================================================ the patch into the engine */
/* the filter's coefficients (Q24) from frequency 0..100 and resonance 0..100: Q 0.7 .. 4, returns the damping k */
static int32_t svf_coef(int32_t f, int32_t res, int32_t *a1, int32_t *a2, int32_t *a3)
{
    int32_t g = SVF_G[(uint32_t)f % 101u];
    int32_t k = (1414 - (res < 0 ? 0 : res > 100 ? 100 : res) * 1164 / 100) * 16777;   /* 1.414 .. 0.25 */
    int64_t den = (1LL << 24) + (((int64_t)g * (g + k)) >> 24);
    *a1 = (int32_t)(((1u << 31) / (uint32_t)(den >> 8)) << 9);
    *a2 = (int32_t)(((int64_t)g * *a1) >> 24);
    *a3 = (int32_t)(((int64_t)g * *a2) >> 24);
    return k;
}
static void engine_set(void)
{
    int32_t c = P.climb;
    E.S = SPACING[P.alg % 6];
    E.climb_inc = c * iabs(c) * 73 / 10;        /* 100: 2 octaves a second */
    E.bright = P.bright * 64;
    E.width = 128 + P.width * 40;               /* 2 .. 64 semitones */
    E.blur = P.blur;
    E.att = ATT_INC[P.a % 101]; E.dec = EXP_COEF[P.d % 101]; E.sus = (uint32_t)P.s * 167772u; E.rel = EXP_COEF[P.r % 101];
    E.tatt = ATT_INC[P.ta % 101]; E.tdec = EXP_COEF[P.td % 101]; E.tsus = (uint32_t)P.ts * 167772u;
    E.tamt = P.tamt * 64;
    E.lfo_inc = LFO_INC[P.lrate % 101]; E.lfo_depth = P.ldepth; E.lfo_shape = P.lshape; E.lfo_dest = P.ldest;
    E.echo_mix = P.echo * 200;
    E.echo_fb = P.echo * 220;
    {
        uint32_t fr = 2500u * ETIME_T[P.etime % 7] / (uint32_t)(G.tempo < 20 ? 20 : G.tempo) * 441u / 10u;
        E.echo_len = (int32_t)(fr > 44000u ? 44000u : fr < 64u ? 64u : fr);
    }
    E.rev_fb = 25000 + P.space * 55;
    E.space = P.space * 260;
    E.lp_k = LP_COEF[P.tone % 101];
    {
        int32_t a1, a2, a3, k;
        k = svf_coef(P.hpf, P.hpq, &a1, &a2, &a3);
        E.hp_a1 = a1; E.hp_a2 = a2; E.hp_a3 = a3; E.hp_k = k;
        svf_coef(P.lpf, P.lpq, &a1, &a2, &a3);
        E.lf_a1 = a1; E.lf_a2 = a2; E.lf_a3 = a3;
    }
    E.level = P.level;
}

/* ================================================================ storage */
static preset_t pbuf;
static void preset_factory(uint32_t i)
{
    uint32_t k;
    P = FACTORY[i % NPRESET];
    ph_n = FACTORY_PH[i % NPRESET][0];
    for (k = 0; k < ph_n; k++) ph_note[k] = FACTORY_PH[i % NPRESET][k + 1u];
}
static void preset_load(uint32_t i)
{
    uint32_t k;
    if (!blob_load(i, &pbuf, sizeof pbuf) && pbuf.ver == PRESET_VER && pbuf.n <= MAXPH) {
        P = pbuf.p;
        ph_n = pbuf.n;
        for (k = 0; k < ph_n; k++) ph_note[k] = pbuf.note[k];
    } else
        preset_factory(i);
    st_idx = 0; st_rep = 0; st_off = 0;
    engine_set();
}
static void preset_save(uint32_t i)
{
    uint32_t k;
    pbuf.ver = PRESET_VER;
    pbuf.p = P;
    pbuf.n = ph_n;
    for (k = 0; k < MAXPH; k++) pbuf.note[k] = k < ph_n ? ph_note[k] : 0;
    blob_save(i, &pbuf, sizeof pbuf);
}

/* ================================================================ the pages */
enum { F_NUM, F_BI, F_NAMES, F_TIME, F_PCT, F_SEMI, F_HZ, F_TEMPO, F_ROOT, F_REPS, F_MOVE, F_CUT };
typedef struct { const char *label; int16_t *v; int16_t lo, hi; uint8_t fmt; const char *const *names; } param_t;
typedef struct { const char *title; uint8_t icon; param_t k[4]; } page_t;
enum { PG_ENGINE, PG_AMP, PG_TONE, PG_LFO, PG_FX, PG_ARP, PG_SEQ, PG_GLO, PG_STAGE, NPAGE };
enum { IC_ENGINE, IC_AMP, IC_TONE, IC_LFO, IC_FX, IC_ARP, IC_SEQ, IC_GLO, IC_STAGE, IC_PLAY, IC_REC, IC_FREEZE };

static const page_t PAGES[NPAGE] = {
    {"ENGINE", IC_ENGINE, {{"CLIMB", &P.climb, -100, 100, F_BI, 0}, {"BRIGHT", &P.bright, -36, 36, F_SEMI, 0},
                           {"WIDTH", &P.width, 0, 100, F_NUM, 0}, {"BLUR", &P.blur, 0, 100, F_NUM, 0}}},
    {"VOLUME ENVELOPE", IC_AMP, {{"ATTACK", &P.a, 0, 100, F_TIME, 0}, {"DECAY", &P.d, 0, 100, F_TIME, 0},
                                 {"SUSTAIN", &P.s, 0, 100, F_PCT, 0}, {"RELEASE", &P.r, 0, 100, F_TIME, 0}}},
    {"BRIGHT ENVELOPE", IC_TONE, {{"ATTACK", &P.ta, 0, 100, F_TIME, 0}, {"DECAY", &P.td, 0, 100, F_TIME, 0},
                                  {"SUSTAIN", &P.ts, 0, 100, F_PCT, 0}, {"AMOUNT", &P.tamt, -36, 36, F_SEMI, 0}}},
    {"LFO", IC_LFO, {{"RATE", &P.lrate, 0, 100, F_HZ, 0}, {"DEPTH", &P.ldepth, 0, 100, F_NUM, 0},
                     {"SHAPE", &P.lshape, 0, 5, F_NAMES, SHAPE_NAME}, {"MOVES", &P.ldest, 0, 4, F_NAMES, DEST_NAME}}},
    {"EFFECTS", IC_FX, {{"ECHO", &P.echo, 0, 100, F_NUM, 0}, {"ECHO TIME", &P.etime, 0, 6, F_NAMES, ETIME_NAME},
                        {"SPACE", &P.space, 0, 100, F_NUM, 0}, {"TONE", &P.tone, 0, 100, F_NUM, 0}}},
    {"ARPEGGIO", IC_ARP, {{"MODE", &P.amode, 0, 5, F_NAMES, AMODE_NAME}, {"RATE", &P.arate, 0, 5, F_NAMES, RATE_NAME},
                          {"OCTAVES", &P.aoct, 1, 4, F_NUM, 0}, {"GATE", &P.agate, 5, 100, F_PCT, 0}}},
    {"STAIRCASE", IC_SEQ, {{"MOVE", &P.smove, -7, 7, F_MOVE, 0}, {"REPEATS", &P.sreps, 1, REPS_ENDLESS, F_REPS, 0},
                           {"RATE", &P.srate, 0, 5, F_NAMES, RATE_NAME}, {"GATE", &P.sgate, 5, 100, F_PCT, 0}}},
    {"GLOBAL", IC_GLO, {{"TEMPO", &G.tempo, 40, 240, F_TEMPO, 0}, {"SCALE", &G.scale, 0, NSCALE - 1, F_NAMES, SCALE_SHORT},
                        {"ROOT", &G.root, -12, 12, F_ROOT, 0}, {"MIDI CHANNEL", &G.ch, 0, 16, F_NAMES, CH_NAME}}},
    {"HOME", IC_STAGE, {{"HP FREQ", &P.hpf, 0, 100, F_CUT, 0}, {"HP RES", &P.hpq, 0, 100, F_NUM, 0},
                         {"LP FREQ", &P.lpf, 0, 100, F_CUT, 0}, {"LP RES", &P.lpq, 0, 100, F_NUM, 0}}},
};

static char *put(char *p, const char *s) { while (*s) *p++ = *s++; *p = 0; return p; }
static char *put_int(char *p, int32_t v, int sign)
{
    char d[8];
    uint32_t a = (uint32_t)(v < 0 ? -v : v), n = 0;
    if (sign && v) *p++ = v < 0 ? '-' : '+';
    else if (v < 0) *p++ = '-';
    do { d[n++] = (char)('0' + a % 10u); a /= 10u; } while (a);
    while (n) *p++ = d[--n];
    *p = 0;
    return p;
}
static void fmt_value(const param_t *p, char *s)
{
    int32_t v = *p->v;
    uint32_t u;
    char *q = s;
    *q = 0;
    switch (p->fmt) {
    case F_NAMES: put(q, p->names[v - p->lo]); break;
    case F_TIME:
        u = ENV_MS[v % 101];
        if (u < 1000u) { q = put_int(q, (int32_t)u, 0); put(q, " MS"); }
        else { u = (u + 50u) / 100u; q = put_int(q, (int32_t)(u / 10u), 0); *q++ = '.'; q = put_int(q, (int32_t)(u % 10u), 0); put(q, " S"); }
        break;
    case F_HZ:
        u = LFO_CHZ[v % 101];
        q = put_int(q, (int32_t)(u / 100u), 0); *q++ = '.';
        *q++ = (char)('0' + u / 10u % 10u); *q++ = (char)('0' + u % 10u); put(q, " HZ");
        break;
    case F_CUT:
        u = CUT_HZ[v % 101];
        if (u < 1000u) { q = put_int(q, (int32_t)u, 0); put(q, " HZ"); }
        else { u = (u + 50u) / 100u; q = put_int(q, (int32_t)(u / 10u), 0); *q++ = '.'; q = put_int(q, (int32_t)(u % 10u), 0); put(q, " KHZ"); }
        break;
    case F_ROOT: q = put(q, NOTE_NAME[(v + 24) % 12]); if (v) { *q++ = ' '; put_int(q, v, 1); } break;
    case F_REPS: if (v >= REPS_ENDLESS) put(q, "ENDLESS"); else put_int(q, v, 0); break;
    case F_MOVE: if (!v) put(q, "STAY"); else { q = put_int(q, v, 1); put(q, v > 0 ? " UP" : " DOWN"); } break;
    case F_PCT: q = put_int(q, v, 0); put(q, "%"); break;
    case F_SEMI: q = put_int(q, v, 1); if (v) put(q, " ST"); break;
    case F_BI: put_int(q, v, 1); break;
    default: put_int(q, v, 0); break;
    }
}

/* ================================================================ the screen
 * As TELLTALE, SWELL, SEQOSC, LARSEN, SKIRL: IBM Plex Mono, the title and the battery on top, the SOUND LINE under
 * it on every page, a picture, the four knobs numbered underneath, a hint at the bottom. ENDLESS MEMORY's colours:
 * orange (ember) for the climb and the notes, a pale violet (mist) for the partials and what is remembered. */
#include "ui_font.h"
#include "em_boot_logo.h"

#define C_BG RGB(14, 19, 27)
#define C_INK RGB(232, 234, 228)
#define C_INK_DIM RGB(112, 118, 124)
#define C_EMBER RGB(255, 92, 40)
#define C_EMBER_DIM RGB(108, 46, 28)
#define C_MIST RGB(178, 164, 246)
#define C_MIST_DIM RGB(70, 66, 108)
#define C_STAR RGB(96, 214, 150)
#define C_STAR_DIM RGB(36, 84, 62)
#define C_RED RGB(255, 92, 72)
#define C_OFF RGB(132, 140, 156)
#define C_RULE RGB(38, 46, 62)
#define C_GRAPH RGB(26, 33, 46)
#define UI_LEFT 15
#define UI_WIDTH 210
#define UI_FOOTER_Y 218
#define UI_BATTERY_WIDTH 27
#define LINE_Y 46
#define PIC_Y 66
#define PIC_H 64
#define ROW_Y 136
#define ROW_H 19
#define BOOT_LOGO_MS 1800u

static uint16_t mix565(uint16_t a, uint16_t b, uint32_t t)   /* a .. b, t 0..256 */
{
    uint32_t ra = a >> 11, ga = (a >> 5) & 63u, ba = a & 31u, rb = b >> 11, gb = (b >> 5) & 63u, bb = b & 31u;
    uint32_t r = (ra * (256u - t) + rb * t) >> 8, g = (ga * (256u - t) + gb * t) >> 8, bl = (ba * (256u - t) + bb * t) >> 8;
    return (uint16_t)(r << 11 | g << 5 | bl);
}

static int32_t tx(int32_t x, int32_t y, const felucca_font_t *f, const char *s, uint16_t c)   /* onto C_BG */
{
    uint16_t ramp[16];
    uint32_t a;
    for (a = 0; a < 16u; a++) ramp[a] = mix565(C_BG, c, a * 256u / 15u);
    for (; *s; s++) {
        uint32_t gi = glyph(f, (uint8_t)*s), gx, gy, w = f->bw[gi], bpr = (w + 1u) / 2u;
        const uint8_t *gd = f->data + f->off[gi];
        for (gy = 0; gy < f->h; gy++)
            for (gx = 0; gx < w; gx++) {
                uint32_t v = gd[gy * bpr + gx / 2u];
                v = (gx & 1u) ? (v & 15u) : (v >> 4);
                if (v) cv_pset(x - f->pad + (int32_t)gx, y + (int32_t)gy, ramp[v]);
            }
        x += f->adv[gi];
    }
    return x;
}
static void tx_c(int32_t cx, int32_t y, const felucca_font_t *f, const char *s, uint16_t c) { tx(cx - text_w(f, s) / 2, y, f, s, c); }
static void tx_r(int32_t rx, int32_t y, const felucca_font_t *f, const char *s, uint16_t c) { tx(rx - text_w(f, s), y, f, s, c); }

/* 12 x 12 icons, drawn in one colour (bit 11 = left): the sound line's PLAY, REC and FREEZE */
static const uint16_t ICON[3][12] = {
    {0x000, 0x000, 0x100, 0x1C0, 0x1F0, 0x1FC, 0x1F0, 0x1C0, 0x100, 0x000, 0x000, 0x000},   /* PLAY */
    {0x000, 0x000, 0x0F0, 0x1F8, 0x3FC, 0x3FC, 0x3FC, 0x3FC, 0x1F8, 0x0F0, 0x000, 0x000},   /* REC */
    {0x040, 0x0E0, 0x444, 0x248, 0x150, 0xFFE, 0x150, 0x248, 0x444, 0x0E0, 0x040, 0x000},   /* FREEZE */
};
static void icon(int32_t x, int32_t y, uint32_t i, uint16_t c)
{
    uint32_t r, b;
    for (r = 0; r < 12u; r++)
        for (b = 0; b < 12u; b++)
            if (ICON[i - IC_PLAY][r] >> (11u - b) & 1u) cv_pset(x + (int32_t)b, y + (int32_t)r, c);
}

static int32_t isin(uint32_t a) { return SINE[a & 1023u]; }
static int32_t icos(uint32_t a) { return SINE[(a + 256u) & 1023u]; }
static void disc(int32_t cx, int32_t cy, int32_t r, uint16_t c)
{
    int32_t x, y;
    for (y = -r; y <= r; y++)
        for (x = -r; x <= r; x++)
            if (x * x + y * y <= r * r + r) cv_pset(cx + x, cy + y, c);
}
static void circle(int32_t cx, int32_t cy, int32_t r, uint16_t c)
{
    uint32_t a;
    for (a = 0; a < 1024u; a += 2u) cv_pset(cx + (isin(a) * r >> 15), cy - (icos(a) * r >> 15), c);
}

static uint32_t page = PG_STAGE, page_env = PG_AMP;
static char toast[32];
static uint32_t toast_ms;
#define TOAST_MS 1400u

static void say(const char *s)
{
    uint32_t i;
    for (i = 0; s[i] && i < 31u; i++) toast[i] = s[i];
    toast[i] = 0;
    toast_ms = fm1_ms;
}
static int toasting(void) { return toast[0] && fm1_ms - toast_ms < TOAST_MS; }

static void ui_divider(uint32_t y, uint16_t c) { lcd_fill(UI_LEFT, y, UI_WIDTH, 1, c); }

/* ---- the title: the page's button, then what it shows, in the page's colour */
static const char *page_title(void)
{
    switch (page) {
    case PG_ENGINE: return "EDIT  ENGINE";
    case PG_AMP: return "ENV  VOLUME";
    case PG_TONE: return "ENV  BRIGHT";
    case PG_LFO: return "LFO";
    case PG_FX: return "FX  ECHO SPACE";
    case PG_ARP: return "ARP";
    case PG_SEQ: return "SEQ  STAIRCASE";
    case PG_GLO: return "GLO";
    default: return "ENDLESS MEMORY";
    }
}
static uint16_t page_colour(void)               /* the title's colour and the values' */
{
    switch (page) {
    case PG_ENGINE: case PG_TONE: case PG_FX: return C_MIST;
    case PG_LFO: case PG_GLO: return C_INK;
    case PG_SEQ: return rec ? C_RED : C_EMBER;
    case PG_ARP: return P.arp ? C_EMBER : C_OFF;
    default: return C_EMBER;
    }
}
static void draw_title(void)
{
    cv_begin(UI_WIDTH - UI_BATTERY_WIDTH - 4, UI_LARGE.h, C_BG);
    tx(0, 0, &UI_LARGE, page_title(), page_colour());
    cv_blit(UI_LEFT, 13);
}

#if !BOARD_SMK37
static uint8_t read_battery_level(uint32_t now)
{
    static uint32_t last_read;
    static int32_t average;
    static uint8_t level = 0xFFu;
    if (now - last_read >= 250u) {
        int32_t raw;
        last_read = now;
        raw = fm1_adc_read(FM1_ADC_BATT);
        if (raw > 0) {
            average = average ? average + (raw * 16 - average) / 4 : raw * 16;
            level = average >= 591 * 16 ? 3 : average >= 561 * 16 ? 2 : average >= 531 * 16 ? 1 : 0;
        }
    }
    return level;
}

static void draw_battery(uint8_t level)
{
    uint16_t outline = level == 0xFFu ? C_RULE : C_OFF;
    uint32_t i;
    cv_begin(UI_BATTERY_WIDTH, 12, C_BG);
    cv_rect(0, 0, 24, 12, outline);
    cv_rect(1, 1, 22, 10, C_BG);
    cv_rect(24, 4, 3, 4, outline);
    if (level != 0xFFu)
        for (i = 0; i < level; i++) cv_rect(3 + (int32_t)i * 6, 3, 5, 6, level == 1 ? C_RED : C_STAR);
    cv_blit(UI_LEFT + UI_WIDTH - UI_BATTERY_WIDTH, 17);
}
#endif

static void note_text(char *p, uint32_t n)
{
    p = put(p, NOTE_NAME[n % 12u]);
    put_int(p, (int32_t)(n / 12u) - 1, 0);
}

/* ---- the SOUND LINE, on every page: the preset and its name, the last note, what runs, the output level */
static void draw_sound_line(void)
{
    char s[24], *q = s;
    int32_t x, w = 44, x0 = UI_WIDTH - w, lv;
    cv_begin(UI_WIDTH, 16, C_BG);
    *q++ = 'P'; *q++ = (char)('1' + G.preset); *q++ = ' '; put(q, P.name);
    x = tx(0, 1, &UI_SMALL, s, C_INK);
    if (last_out < 128u) { note_text(s, last_out); tx(x + 8, 1, &UI_SMALL, s, C_MIST); }
    x = x0 - 8;                                 /* what runs, right to left: FREEZE, REC, PLAY, ARP */
    if (freeze) { icon(x - 12, 2, IC_FREEZE, C_MIST); x -= 16; }
    if (rec) { icon(x - 12, 2, IC_REC, C_RED); x -= 16; }
    if (running) { icon(x - 12, 2, IC_PLAY, C_EMBER); x -= 16; }
    if (P.arp) tx_r(x, 1, &UI_SMALL, "ARP", C_EMBER);
    lv = out_lev_pub * w / 26000;
    if (lv > w) lv = w;
    if (lv < 0) lv = 0;
    cv_rect(x0, 6, w, 5, C_GRAPH);
    cv_rect(x0, 6, lv, 5, lim_g < 30000 ? C_RED : C_STAR_DIM);
    cv_rect(x0 + 20000 * w / 26000, 3, 1, 11, C_OFF);
    cv_blit(UI_LEFT, LINE_Y);
}

/* ---- the four knobs, numbered as on the panel */
static void draw_rows(void)
{
    const page_t *pg = &PAGES[page];
    uint32_t i;
    uint16_t vc = page_colour();
    for (i = 0; i < 4u; i++) {
        const param_t *p = &pg->k[i];
        char s[16], n[3] = {(char)('1' + i), ' ', 0};
        int32_t x;
        cv_begin(UI_WIDTH, UI_BODY.h, C_BG);
        x = tx(0, 0, &UI_BODY, n, C_OFF);
        tx(x, 0, &UI_BODY, p->label, C_INK);
        fmt_value(p, s);
        tx_r(UI_WIDTH, 0, &UI_BODY, s, vc);
        cv_blit(UI_LEFT, ROW_Y + i * ROW_H);
    }
}

/* ---- the hint at the bottom (or a message, for a moment) */
static void draw_footer(void)
{
    const char *h;
    uint16_t c = C_OFF;
    if (toasting()) { h = toast; c = C_INK; }
    else switch (page) {
    case PG_ENGINE: h = "ALGORITHM: THE SPACING"; break;
    case PG_AMP: case PG_TONE: h = "ENV: VOLUME  BRIGHT"; break;
    case PG_LFO: h = "DEPTH 0: THE LFO RESTS"; break;
    case PG_FX: h = "ECHO AND SPACE, SIDE BY SIDE"; break;
    case PG_ARP: h = P.arp ? "ARP: OFF" : "ARP: ON"; break;
    case PG_SEQ:
        if (rec) { h = "REC: DONE   HOLD REC: ERASE"; c = C_RED; }
        else h = ph_n ? "PLAY: START  STOP" : "REC: PLAY A PHRASE";
        break;
    case PG_GLO: h = "KEYS: THE ROOT"; break;
    default: h = freeze ? "SEL: LET GO" : "SEL: FREEZE   REC: A PHRASE"; break;
    }
    cv_begin(UI_WIDTH, UI_SMALL.h, C_BG);
    tx_c(UI_WIDTH / 2, 0, &UI_SMALL, h, c);
    cv_blit(UI_LEFT, UI_FOOTER_Y);
}

/* ---- the pictures (a canvas of 210 x 64): drawn once, redrawn when something changes */
#define PW UI_WIDTH
static int32_t level_at(int32_t x, int32_t R)   /* a partial's level at x (no envelope) */
{
    int32_t d = x - R / 2, e, b, ie, ib;
    ie = iabs(d) * 256 / (R / 2);
    e = ie >= 256 ? 0 : BELL[ie];
    ib = iabs(d - E.bright) * 256 / E.width;
    b = ib >= 256 ? 0 : BELL[ib];
    return (e * b) >> 15;
}

static void pic_engine(void)                    /* the eight partials under their bell, where they are now */
{
    int32_t S = E.S, R = S * (int32_t)NP, c = climb >> 16, k, x, h, base = 62;
    tx(0, 0, &UI_SMALL, ALG_NAME[P.alg % 6], C_MIST);
    tx_r(PW, 0, &UI_SMALL, P.climb > 0 ? "RISING" : P.climb < 0 ? "FALLING" : "STILL", C_INK_DIM);
    for (x = 0; x < PW; x += 3) {               /* the bell: where the sound is bright */
        h = level_at(x * R / PW, R) * 44 >> 15;
        cv_pset(x, base - h, C_MIST_DIM);
    }
    cv_rect(0, base + 1, PW, 1, C_RULE);
    for (k = 0; k < (int32_t)NP; k++) {
        x = k * S + c;
        if (x >= R) x -= R;
        h = level_at(x, R) * 44 >> 15;
        if (h > 0) cv_rect(x * PW / R, base - h, 2, h, C_MIST);
    }
}

static void pic_env(int tone)
{
    int32_t a = tone ? P.ta : P.a, d = tone ? P.td : P.d, s = tone ? P.ts : P.s, r = P.r;
    int32_t top = 6, bot = 62, h = bot - top, xa, xd, xs, xr, ys;
    uint16_t c = tone ? C_MIST : C_EMBER;
    xa = 4 + a * 48 / 100;
    xd = xa + 4 + d * 48 / 100;
    xs = xd + 34;
    xr = xs + 4 + r * 48 / 100;
    if (xr > PW - 1) xr = PW - 1;
    ys = bot - s * h / 100;
    cv_rect(0, bot + 1, PW, 1, C_RULE);
    cv_line(0, bot, xa, top, c);
    cv_line(xa, top, xd, ys, c);
    cv_line(xd, ys, xs, ys, c);
    cv_line(xs, ys, xr, bot, c);
    if (tone) tx_r(PW, 0, &UI_SMALL, P.tamt >= 0 ? "OPENS UP" : "CLOSES DOWN", C_INK_DIM);
    else tx_r(PW, 0, &UI_SMALL, "EVERY NOTE", C_INK_DIM);
}

static void pic_lfo(void)
{
    int32_t x, y, py = 0, mid = 38, amp = 4 + P.ldepth * 20 / 100;
    for (x = 0; x < PW; x++) {
        uint32_t ph = (uint32_t)x * (0xFFFFFFFFu / 105u);
        int32_t v = P.lshape >= 4 ? (int32_t)(((uint32_t)x / 21u * 2654435761u) >> 16 & 0xFFFFu) - 32768 : lfo_shape_at(ph, P.lshape);
        if (P.lshape == 5 && x % 21) {          /* drift: glide between the random points */
            int32_t a = (int32_t)(((uint32_t)x / 21u * 2654435761u) >> 16 & 0xFFFFu) - 32768;
            int32_t b = (int32_t)(((uint32_t)(x / 21 + 1) * 2654435761u) >> 16 & 0xFFFFu) - 32768;
            v = a + (b - a) * (x % 21) / 21;
        }
        y = mid - (v * amp >> 15);
        if (x) cv_line(x - 1, py, x, y, P.ldepth ? C_INK : C_INK_DIM);
        py = y;
    }
    cv_rect(0, mid, PW, 1, C_RULE);
    {
        int32_t xx = tx(0, 0, &UI_SMALL, "MOVES ", C_INK_DIM);
        tx(xx, 0, &UI_SMALL, DEST_NAME[P.ldest % 5], C_EMBER);
    }
}

static void pic_fx(void)                        /* the sound splits: echo and space side by side, then together */
{
    int32_t y1 = 22, y2 = 50, w;
    cv_rect(0, 36, 20, 1, C_INK_DIM);
    cv_rect(20, y1, 1, y2 - y1 + 1, C_INK_DIM);
    cv_rect(PW - 21, y1, 1, y2 - y1 + 1, C_INK_DIM);
    cv_rect(PW - 21, 36, 20, 1, C_INK_DIM);
    tx(30, y1 - 16, &UI_SMALL, "ECHO", C_INK);
    tx(30, y2 - 16, &UI_SMALL, "SPACE", C_INK);
    tx_r(PW - 30, y1 - 16, &UI_SMALL, ETIME_NAME[P.etime % 7], C_INK_DIM);
    tx_r(PW - 30, y2 - 16, &UI_SMALL, P.tone >= 95 ? "OPEN" : P.tone >= 60 ? "SOFT" : "DARK", C_INK_DIM);
    cv_rect(20, y1, PW - 40, 1, C_RULE);
    cv_rect(20, y2, PW - 40, 1, C_RULE);
    w = P.echo * (PW - 40) / 100; if (w) cv_rect(20, y1 - 1, w, 3, C_MIST);
    w = P.space * (PW - 40) / 100; if (w) cv_rect(20, y2 - 1, w, 3, C_MIST);
}

static void pic_arp(void)
{
    uint32_t n = arp_build(), i;
    if (!P.arp) { tx_c(PW / 2, 14, &UI_LARGE, "OFF", C_INK_DIM); tx_c(PW / 2, 44, &UI_SMALL, "PRESS ARP TO START", C_INK_DIM); return; }
    if (!n) { tx_c(PW / 2, 24, &UI_SMALL, "HOLD SOME KEYS", C_INK_DIM); return; }
    {
        uint32_t lo = 127, hi = 0, w = (uint32_t)PW / n;
        if (w > 24u) w = 24u;
        for (i = 0; i < n; i++) { if (arp_notes[i] < lo) lo = arp_notes[i]; if (arp_notes[i] > hi) hi = arp_notes[i]; }
        for (i = 0; i < n; i++) {
            int32_t y = hi > lo ? 56 - (int32_t)(arp_notes[i] - lo) * 50 / (int32_t)(hi - lo) : 30;
            cv_rect((int32_t)(i * w), y, (int32_t)w - 4, 4, C_EMBER);
        }
    }
}

static void pic_stairs(void)                    /* the phrase as a step, its repeats as a staircase */
{
    uint32_t i, reps = P.sreps >= REPS_ENDLESS ? 6u : (uint32_t)P.sreps, cur;
    int32_t bw, dir = P.smove > 0 ? 1 : P.smove < 0 ? -1 : 0, rise;
    char s[48], *q = s;
    if (!ph_n) {
        tx_c(PW / 2, 8, &UI_SMALL, "NO PHRASE YET", C_INK);
        tx_c(PW / 2, 28, &UI_SMALL, "PRESS REC, PLAY 2 TO 8 NOTES,", C_INK_DIM);
        tx_c(PW / 2, 44, &UI_SMALL, "THEN PRESS PLAY", C_INK_DIM);
        return;
    }
    if (reps > 6u) reps = 6u;
    if (reps < 1u) reps = 1u;
    bw = PW / (int32_t)reps;
    rise = dir ? 34 / (int32_t)reps : 0;
    cur = running ? st_rep % reps : 99u;
    for (i = 0; i < ph_n; i++) { note_text(q, ph_note[i]); while (*q) q++; *q++ = ' '; *q = 0; }
    tx(0, 0, &UI_SMALL, s, C_MIST);
    if (P.sreps >= REPS_ENDLESS) tx_r(PW, 0, &UI_SMALL, "...", C_INK_DIM);
    for (i = 0; i < reps; i++) {
        int32_t y = dir >= 0 ? 56 - (int32_t)i * rise : 22 + (int32_t)i * rise;
        uint32_t k;
        uint16_t c = i == cur ? C_EMBER : mix565(C_INK_DIM, C_INK, i * 256u / reps);
        for (k = 0; k < ph_n; k++) {            /* the phrase, small, in each step */
            int32_t nw = (bw - 6) / (int32_t)ph_n - 1;
            int32_t nx = (int32_t)i * bw + 2 + (int32_t)k * (bw - 6) / (int32_t)ph_n;
            int32_t ny = y - 2 - ((int32_t)ph_note[k] % 12) / 2;
            cv_rect(nx, ny, nw > 1 ? nw : 1, 2, i == cur ? C_EMBER : C_MIST_DIM);
        }
        cv_rect((int32_t)i * bw, y + 4, bw - 2, 1, c);
    }
}

static void pic_glo(void)
{
    char s[24], *q;
    int32_t x;
    put_int(s, G.tempo, 0);
    x = tx(0, 4, &UI_LARGE, s, C_INK);
    tx(x + 6, 10, &UI_SMALL, ext_seen ? "BPM, MIDI CLOCK" : "BPM", C_INK_DIM);
    q = put(s, NOTE_NAME[(G.root + 24) % 12]);
    q = put(q, "  ");
    put(q, SCALES[G.scale % NSCALE].full);
    tx(0, 40, &UI_BODY, s, C_MIST);
}

static void pic_filters(void)                   /* HOME: the high-pass and the low-pass, as the sound meets them */
{
    int32_t x, y, py = 0, base = 52, cx = 31, cy = 32, r = 27, S = E.S;
    int32_t hx, lx, hq = P.hpq, lq = P.lpq, x0 = 74, w = PW - x0;
    uint32_t ang = (uint32_t)((climb >> 16) * 1024 / (S ? S : 1));
    char s[8];
    circle(cx, cy, r, C_RULE);                  /* the climb: a dot going round */
    disc(cx + (isin(ang) * r >> 15), cy - (icos(ang) * r >> 15), 2, C_MIST);
    if (running && ph_n) {                      /* the staircase's note: a dot going round outside */
        uint32_t a2 = st_idx * 1024u / ph_n;
        disc(cx + (isin(a2) * (r + 1) >> 15), cy - (icos(a2) * (r + 1) >> 15), 3, C_EMBER);
    }
    if (last_out < 128u) { note_text(s, last_out); tx_c(cx, cy - 8, &UI_BODY, s, C_INK); }
    hx = P.hpf * w / 100;
    lx = P.lpf * w / 100;
    for (x = 0; x < w; x++) {                   /* the response: steep below HP, steep above LP, a peak at each */
        int32_t lev = 0, d;
        if (x < hx) lev -= (hx - x) * 3;
        if (x > lx) lev -= (x - lx) * 3;
        d = iabs(x - hx); if (d < 10) lev += hq * (10 - d) / 70;
        d = iabs(x - lx); if (d < 10) lev += lq * (10 - d) / 70;
        y = base - 26 - lev;
        if (y < 2) y = 2;
        if (y > base) y = base;
        cv_rect(x0 + x, y + 1, 1, base - y, C_GRAPH);
        if (x) cv_line(x0 + x - 1, py, x0 + x, y, C_MIST);
        py = y;
    }
    cv_rect(x0, base + 1, w, 1, C_RULE);
    cv_rect(x0 + (hx < w ? hx : w - 1), base + 3, 1, 5, C_EMBER);
    cv_rect(x0 + (lx < w ? lx : w - 1), base + 3, 1, 5, C_EMBER);
    tx(x0, 0, &UI_SMALL, "HP", C_INK_DIM);
    tx_r(PW, 0, &UI_SMALL, "LP", C_INK_DIM);
}

static void draw_main(void)
{
    cv_begin(PW, PIC_H, C_BG);
    switch (page) {
    case PG_ENGINE: pic_engine(); break;
    case PG_AMP: pic_env(0); break;
    case PG_TONE: pic_env(1); break;
    case PG_LFO: pic_lfo(); break;
    case PG_FX: pic_fx(); break;
    case PG_ARP: pic_arp(); break;
    case PG_SEQ: pic_stairs(); break;
    case PG_GLO: pic_glo(); break;
    default: pic_filters(); break;
    }
    cv_blit(UI_LEFT, PIC_Y);
}

static void draw_page_frame(void)               /* a new page: the rules, the title, everything */
{
    lcd_fill(0, 0, 240, 240, C_BG);
    ui_divider(40, C_RULE);
    ui_divider(211, C_RULE);
    draw_title();
}

/* ---- the boot logo (tools/gen_boot_logo.py): a staircase fading in and out */
static void draw_boot(void)
{
    uint32_t run = 0, remaining = 0, y;
    uint16_t color = 0;
    lcd_fill(0, 0, 240, 240, C_BG);
    for (y = 0; y < BOOT_LOGO_HEIGHT; y += cv_h) {
        uint16_t *pixel;
        uint32_t pixels;
        cv_begin(BOOT_LOGO_WIDTH, BOOT_LOGO_HEIGHT - y, C_BG);
        pixel = cv_px;
        pixels = cv_w * cv_h;
        while (pixels) {
            uint32_t count;
            if (!remaining) {
                remaining = boot_logo_runs[run++];
                color = swap16(boot_logo_runs[run++]);
            }
            count = remaining < pixels ? remaining : pixels;
            remaining -= count;
            pixels -= count;
            while (count--) *pixel++ = color;
        }
        cv_blit(BOOT_LOGO_X, BOOT_LOGO_Y + y);
    }
    cv_begin(UI_WIDTH, UI_SMALL.h, C_BG);
    tx_c(UI_WIDTH / 2, 0, &UI_SMALL, "v" APP_VER, C_OFF);
    cv_blit(UI_LEFT, 222);
}

/* ================================================================ MIDI */
static uint32_t idle_ok;
static void midi_in(void)
{
    uint8_t st, d1, d2;
    while (midi_get(&st, &d1, &d2)) {
        uint32_t ty = st & 0xF0u;
        if (st == 0xF8u) { ext_last_ms = fm1_ms; ext_seen = 1; on_tick(); continue; }
        if (st == 0xFAu) { transport(0); transport(1); continue; }
        if (st == 0xFBu) { transport(1); continue; }
        if (st == 0xFCu) { transport(0); continue; }
        if (G.ch && (st & 15u) != (uint32_t)G.ch - 1u) continue;
        if (ty == 0x90u && d2) note_in(d1, d2);
        else if (ty == 0x80u || ty == 0x90u) note_out(d1);
        else if (ty == 0xE0u) E.bend = ((int32_t)((uint32_t)d2 << 7 | d1) - 8192) * 128 / 8192;   /* +-2 semitones */
        else if (ty == 0xB0u && d1 == 64u) freeze_set(d2 >= 64u);   /* a sustain pedal is FREEZE */
    }
}
static void app_idle(void)
{
    if (!idle_ok) return;
    idle_ok = 0;                                /* (never inside itself) */
    midi_in();
    clock_service();
    idle_ok = 1;
}

/* ================================================================ the main loop */
static void app_main(void)
{
    uint32_t prev = 0, k, t_glob = 0, glob_dirty = 0, main_ms = 0, foot_dirty = 1, head_dirty = 1, main_dirty = 1;
    uint32_t hold_btn = 0xFFu, hold_used = 0, hold_from = 0, save_held = 0, save_to = 0, rec_down_ms = 0, rec_down = 0;
    uint32_t sig = 0, last_sig = 1, head_sig = 0, last_head = 1, drawn_page = 0xFFu, title_sig = ~0u, foot_sig = ~0u, line_ms = 0;
#if !BOARD_SMK37
    uint8_t battery_drawn = 0xFEu;
#endif
    uint8_t keynote[27] = {0}, keyplays[27] = {0};
    uint32_t led_lit[27];
    for (k = 0; k < 27u; k++) led_lit[k] = 9;
    for (k = 0; k < (uint32_t)NSCALE; k++) SCALE_SHORT[k] = SCALES[k].name;

    if (settings_load(&G, sizeof G) || G.ver != 2u || G.tempo < 40 || G.tempo > 240 || G.preset < 0 || G.preset > 7 ||
        G.scale < 0 || G.scale >= NSCALE || G.root < -12 || G.root > 12) {
        G.ver = 2; G.tempo = 96; G.scale = 0; G.root = 0; G.ch = 0; G.oct = 0; G.preset = 0;
    }
    preset_load((uint32_t)G.preset);
    draw_boot();
    {
        uint32_t t0 = fm1_ms;
        while (fm1_ms - t0 < BOOT_LOGO_MS) platform_poll();
    }
    clk_last = em_ticks();

    for (;;) {
        uint32_t keys, down, up, b, rel, out_ch = G.ch ? (uint32_t)G.ch - 1u : 0u, base;
        int32_t e;
        platform_poll();
        idle_ok = 0;
        midi_in();
        clock_service();

        /* ---- the keys (on the GLOBAL page they set the root) */
        base = (uint32_t)(53 + 12 * G.oct);
        keys = fm1_in.notes;
        down = (keys & ~prev) | fm1_input_note_edges();
        up = prev & ~keys;
        prev = keys;
        for (k = 0; k < 27u; k++) {
            if (down >> k & 1u) {
                keynote[k] = (uint8_t)(base + k);
                if (page == PG_GLO) {
                    int32_t r = (int32_t)keynote[k] - 60;
                    while (r > 12) r -= 12;
                    while (r < -12) r += 12;
                    G.root = (int16_t)r; glob_dirty = 1; t_glob = fm1_ms; foot_dirty = main_dirty = 1;
                    keyplays[k] = 0;
                } else {
                    keyplays[k] = 1;
                    note_in(keynote[k], 100);
                    midi_send(0x90u | out_ch, out_note(keynote[k]), 100);
                }
            }
            if (up >> k & 1u && keyplays[k]) { keyplays[k] = 0; note_out(keynote[k]); midi_send(0x80u | out_ch, out_note(keynote[k]), 0); }
        }
        for (k = 0; k < NV; k++)                /* notes from the staircase and the arp end by themselves */
            if (V[k].timed && V[k].gate && (int32_t)(fm1_ms - V[k].off_at) >= 0) V[k].gate = 0;

        /* ---- the buttons */
        b = fm1_input_edges(&rel);
        if (b) foot_dirty = head_dirty = main_dirty = 1;
        {
            static const uint8_t PAGE_OF[14] = {0xFF, 0xFF, PG_FX, 0xFF, PG_AMP, PG_LFO, PG_ENGINE, PG_GLO, PG_STAGE,
                                                0xFF, PG_ARP, PG_SEQ, 0xFF, 0xFF};
            uint32_t id;
            for (id = 0; id < 14u; id++) {
                uint32_t pg = PAGE_OF[id];
                if (!(b >> id & 1u) || pg == 0xFFu) continue;
                hold_btn = id; hold_used = 0; hold_from = page;
                if (id == BTN_ENV) pg = page == PG_AMP ? PG_TONE : page == PG_TONE ? PG_AMP : page_env;
                if (id == BTN_ARP) { P.arp = !P.arp; say(P.arp ? "ARP ON" : "ARP OFF"); if (!P.arp) voices_all_off(); }
                page = pg;
                if (pg == PG_AMP || pg == PG_TONE) page_env = pg;
            }
            if (hold_btn != 0xFFu && (rel >> hold_btn & 1u)) {   /* let go: back where we were, if a knob was turned */
                if (hold_used && hold_btn != BTN_ARP) page = hold_from;
                hold_btn = 0xFFu;
            }
        }
        if ((b & (1u << BTN_OCT_DOWN) && G.oct > -2) || (b & (1u << BTN_OCT_UP) && G.oct < 2)) {
            static const char *const OCT_NAME[5] = {"OCTAVE -2", "OCTAVE -1", "OCTAVE 0", "OCTAVE +1", "OCTAVE +2"};
            G.oct = (int16_t)(G.oct + (b & (1u << BTN_OCT_UP) ? 1 : -1));
            glob_dirty = 1; t_glob = fm1_ms;
            say(OCT_NAME[G.oct + 2]);
        }
        if (b & (1u << BTN_SEL)) { freeze_set(!freeze); say(freeze ? "FREEZE" : "FREEZE OFF"); }
        if (b & (1u << BTN_PLAY)) { transport(!running); say(running ? "PLAY" : "STOP"); }
        if (b & (1u << BTN_REC)) { rec_down = 1; rec_down_ms = fm1_ms; }
        if (rec_down && (fm1_in.buttons >> BTN_REC & 1u) && fm1_ms - rec_down_ms > 1000u) {
            ph_n = 0; rec = 0; rec_down = 0; st_idx = 0; say("PHRASE ERASED"); main_dirty = head_dirty = 1;
        }
        if (rec_down && (rel >> BTN_REC & 1u)) {
            rec_down = 0;
            rec = !rec;
            rec_fresh = rec;
            say(rec ? "PLAY A NEW PHRASE" : "REC OFF");
        }
        if (b & (1u << BTN_SAVE)) { save_held = 1; save_to = (uint32_t)G.preset; say("SAVE TO P1"); toast[9] = (char)('1' + save_to); }
        if (save_held && (rel >> BTN_SAVE & 1u)) {
            save_held = 0;
            voices_all_off();
            preset_save(save_to);
            G.preset = (int16_t)save_to; glob_dirty = 1; t_glob = fm1_ms;
            say("SAVED TO P1"); toast[10] = (char)('1' + save_to);
        }

        /* ---- the knobs */
        for (k = 0; k < 4u; k++)
            if ((e = fm1_enc_take(ENC_KNOB1 + k)) != 0) {
                const param_t *p = &PAGES[page].k[k];
                int32_t v = *p->v + (iabs(e) > 1 && p->hi - p->lo > 20 ? e * 2 : e);
                *p->v = (int16_t)(v < p->lo ? p->lo : v > p->hi ? p->hi : v);
                if (p->v == &G.tempo || p->v == &G.scale || p->v == &G.root || p->v == &G.ch) { glob_dirty = 1; t_glob = fm1_ms; }
                engine_set();
                foot_dirty = main_dirty = 1;
                hold_used = 1;
            }
        if ((e = fm1_enc_take(ENC_SELECT)) != 0) {   /* the tempo, everywhere */
            int32_t v = G.tempo + e;
            char t[16];
            G.tempo = (int16_t)(v < 40 ? 40 : v > 240 ? 240 : v);
            engine_set(); glob_dirty = 1; t_glob = fm1_ms; foot_dirty = main_dirty = 1;
            if (page != PG_GLO) { put_int(put(t, "TEMPO "), G.tempo, 0); say(t); }
        }
        if ((e = fm1_enc_take(ENC_ALGORITHM)) != 0) {
            int32_t v = P.alg + e;
            P.alg = (int16_t)(v < 0 ? 0 : v > 5 ? 5 : v);
            engine_set();
            say(ALG_NAME[P.alg]);
            main_dirty = 1;
        }
        if ((e = fm1_enc_take(ENC_PRESETS)) != 0) {
            int32_t v = (save_held ? (int32_t)save_to : G.preset) + e;
            v = v < 0 ? 0 : v > 7 ? 7 : v;
            if (save_held) { save_to = (uint32_t)v; say("SAVE TO P1"); toast[9] = (char)('1' + v); }
            else if (v != G.preset) {
                char t[20];
                G.preset = (int16_t)v;
                preset_load((uint32_t)v);
                glob_dirty = 1; t_glob = fm1_ms;
                t[0] = 'P'; t[1] = (char)('1' + v); t[2] = ' '; t[3] = ' '; put(t + 4, P.name);
                say(t);
            }
            foot_dirty = head_dirty = main_dirty = 1;
        }

        /* ---- the LEDs */
        {
            uint32_t lit = 0, glow = 0, v;
            for (v = 0; v < NV; v++)
                if (V[v].gate && V[v].raw >= base && V[v].raw < base + 27u) lit |= 1u << (V[v].raw - base);
            if (page == PG_GLO) {               /* the root's key */
                int32_t r = 60 + G.root - (int32_t)base;
                if (r >= 0 && r < 27) glow |= 1u << r;
            } else
                for (v = 0; v < ph_n; v++)      /* the phrase glows on the keys */
                    if (ph_note[v] >= base && ph_note[v] < base + 27u) glow |= 1u << (ph_note[v] - base);
            for (k = 0; k < 27u; k++) {
                uint32_t want = lit >> k & 1u ? 2u : glow >> k & 1u ? 1u : 0u;
                if (led_lit[k] != want) {
                    led_lit[k] = want;
                    if (want == 2u) fm1_led_key(KEY_LED(k), 1);
                    else { fm1_led_key(KEY_LED(k), 0); fm1_led_key_glow(KEY_LED(k), want == 1u); }
                }
            }
            fm1_led_key(BTN_OCT_DOWN, G.oct < 0);
            fm1_led_key(BTN_OCT_UP, G.oct > 0);
            fm1_led_key(BTN_SEL, freeze);
            fm1_led_key(BTN_HOME, page == PG_STAGE);
            fm1_led_key(BTN_EDIT, page == PG_ENGINE);
            fm1_led_key(BTN_ENV, page == PG_AMP || page == PG_TONE);
            fm1_led_key(BTN_LFO, page == PG_LFO);
            fm1_led_key(BTN_FX, page == PG_FX);
            fm1_led_key(BTN_ARP, P.arp);
            fm1_led_key(BTN_SEQ, page == PG_SEQ);
            fm1_led_key(BTN_GLO, page == PG_GLO);
            fm1_led_key(BTN_SAVE, save_held);
            fm1_led_key(BTN_PLAY, running);
            fm1_led_key(BTN_REC, rec);
        }

        /* ---- the screen: only what changed; a few pictures follow the sound, at most 6 times a second */
        idle_ok = 1;
        if (page != drawn_page) {               /* a new page: everything */
            drawn_page = page;
            draw_page_frame();
            title_sig = (uint32_t)page_colour();
            head_dirty = main_dirty = foot_dirty = 1;
#if !BOARD_SMK37
            battery_drawn = 0xFEu;
#endif
        }
        if ((uint32_t)page_colour() != title_sig) { title_sig = (uint32_t)page_colour(); draw_title(); foot_dirty = 1; }
        head_sig = (uint32_t)running | rec << 1 | (uint32_t)freeze << 2 | (uint32_t)P.arp << 3 | (uint32_t)G.preset << 4 |
                   last_out << 8 | (uint32_t)(out_lev_pub >> 10) << 16 | (uint32_t)(lim_g < 30000) << 26;
        if (head_dirty || (head_sig != last_head && fm1_ms - line_ms >= 60u)) {
            head_dirty = 0; last_head = head_sig; line_ms = fm1_ms;
            draw_sound_line();
        }
        if (page == PG_STAGE) sig = (uint32_t)(climb >> 22) ^ last_out << 10 ^ st_idx << 18 ^ running << 24;
        else if (page == PG_ENGINE) sig = (uint32_t)(climb >> 20);
        else if (page == PG_SEQ) sig = st_rep << 4 ^ ph_n ^ running << 12;
        else if (page == PG_ARP) sig = held_n | (uint32_t)frozen_n << 5;
        else if (page == PG_GLO) sig = ext_seen;
        else sig = 0;
        if (main_dirty || (sig != last_sig && fm1_ms - main_ms >= 160u)) {
            main_dirty = 0; last_sig = sig; main_ms = fm1_ms;
            draw_main();
        }
        {
            uint32_t fs = (uint32_t)toasting() ^ (uint32_t)toast_ms << 1 ^ (uint32_t)page << 24 ^ rec << 28 ^
                          (uint32_t)P.arp << 29 ^ (uint32_t)(ph_n != 0) << 30 ^ (uint32_t)freeze << 31;
            if (foot_dirty) draw_rows();
            if (foot_dirty || fs != foot_sig) { foot_sig = fs; draw_footer(); }
            foot_dirty = 0;
        }
#if !BOARD_SMK37
        {
            uint8_t lv = read_battery_level(fm1_ms);
            if (lv != battery_drawn) { draw_battery(lv); battery_drawn = lv; }
        }
#endif
        idle_ok = 0;

        if (glob_dirty && quiet() && fm1_ms - t_glob > 3000u) {   /* the global settings, when silent */
            settings_save(&G, sizeof G);
            glob_dirty = 0;
        }
    }
}
