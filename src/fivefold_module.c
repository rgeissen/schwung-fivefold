/* fivefold_module.c — Fivefold, a Schwung audio_fx module.
 *
 * Only the host contract: audio_fx v2, stereo interleaved int16 in place at
 * 44100 Hz, stringly set_param/get_param, and a state blob. The wavefolder is
 * dsp/fivefold.c.
 *
 * Every entry point here runs on the audio callback: no allocation past
 * create_instance, no file I/O, no logging.
 *
 * MIT licensed (see LICENSE).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../shared/audio_fx_api_v2.h"
#include "../dsp/fivefold.h"

#define FF_MAX_BLOCK 512

typedef struct {
    fivefold f;
    float buf[FF_MAX_BLOCK * 2];
} ff_t;

/* The ranges module.json declares. Every knob is a number: set_param clamps
 * into range and ignores anything that does not parse. */
typedef struct { const char *key; float lo, hi; } ff_field;
static const ff_field kFields[] = {
    { "in",     FF_IN_MIN,    FF_IN_MAX },
    { "fold",   FF_FOLD_MIN,  FF_FOLD_MAX },
    { "sym",    -FF_SYM_MAX,  FF_SYM_MAX },
    { "tone",   FF_TONE_MIN,  FF_TONE_MAX },
    { "low",    FF_LOW_MIN,   FF_LOW_MAX },
    { "mix",    0.0f,         100.0f },
    { "out",    FF_OUT_MIN,   FF_OUT_MAX },
    { NULL, 0.0f, 0.0f }
};

static float *slot(fivefold_params *p, const char *key) {
    if (!strcmp(key, "in"))    return &p->in;
    if (!strcmp(key, "fold"))  return &p->fold;
    if (!strcmp(key, "sym"))   return &p->sym;
    if (!strcmp(key, "tone"))  return &p->tone;
    if (!strcmp(key, "low"))   return &p->low;
    if (!strcmp(key, "mix"))   return &p->mix;
    if (!strcmp(key, "out"))   return &p->out;
    return NULL;
}

static const ff_field *field(const char *key) {
    for (const ff_field *d = kFields; d->key; d++)
        if (!strcmp(d->key, key)) return d;
    return NULL;
}

static void ff_set(ff_t *I, const char *key, const char *val) {
    const ff_field *d = field(key);
    if (!d) return;
    char *end;
    float v = strtof(val, &end);
    if (end == val || v != v) return;   /* not a number: leave the knob where it is */
    v = v < d->lo ? d->lo : (v > d->hi ? d->hi : v);
    *slot(&I->f.p, key) = v;
}

static int ff_get(ff_t *I, const char *key, char *buf, int n) {
    const float *f = slot(&I->f.p, key);
    if (!f) return -1;
    const int w = snprintf(buf, (size_t)n, "%g", (double)*f);
    return (w > 0 && w < n) ? w : -1;
}

static void *ff_create(const char *dir, const char *cfg) {
    (void)dir; (void)cfg;
    ff_t *I = (ff_t *)malloc(sizeof(ff_t));
    if (!I) return NULL;
    fivefold_init(&I->f);
    return I;
}

static void ff_destroy(void *inst) { free(inst); }

static void ff_process(void *inst, int16_t *audio, int frames) {
    ff_t *I = (ff_t *)inst;
    if (!I || frames <= 0) return;
    for (int off = 0; off < frames; off += FF_MAX_BLOCK) {
        const int n = (frames - off > FF_MAX_BLOCK) ? FF_MAX_BLOCK : (frames - off);
        int16_t *blk = audio + off * 2;
        for (int i = 0; i < n * 2; i++) I->buf[i] = blk[i] / 32768.0f;
        fivefold_process(&I->f, I->buf, n);
        /* Past full scale it clips: OUT is the trim. */
        for (int i = 0; i < n * 2; i++) {
            float v = I->buf[i] * 32768.0f;
            v = v < -32768.0f ? -32768.0f : (v > 32767.0f ? 32767.0f : v);
            blk[i] = (int16_t)lrintf(v);
        }
    }
}

static int ff_write_state(ff_t *I, char *buf, int n) {
    int off = 0;
    for (const ff_field *f = kFields; f->key; f++) {
        char v[32];
        if (ff_get(I, f->key, v, sizeof v) < 0) return -1;
        int w = snprintf(buf + off, (size_t)(n - off), "%s%s=%s", off ? ";" : "", f->key, v);
        if (w < 0 || w >= n - off) return -1;
        off += w;
    }
    return off;
}

static void ff_read_state(ff_t *I, const char *val) {
    const char *s = val;
    while (s && *s) {
        const char *eq = strchr(s, '='), *semi = strchr(s, ';');
        if (!eq || (semi && eq > semi)) { if (!semi) break; s = semi + 1; continue; }
        char key[16], v[32];
        const size_t klen = (size_t)(eq - s);
        const size_t vlen = semi ? (size_t)(semi - eq - 1) : strlen(eq + 1);
        if (klen < sizeof key && vlen < sizeof v) {
            memcpy(key, s, klen); key[klen] = 0;
            memcpy(v, eq + 1, vlen); v[vlen] = 0;
            ff_set(I, key, v);
        }
        if (!semi) break;
        s = semi + 1;
    }
}

static void ff_set_param(void *inst, const char *key, const char *val) {
    ff_t *I = (ff_t *)inst;
    if (!I || !key || !val) return;
    if (!strcmp(key, "state")) { ff_read_state(I, val); return; }
    ff_set(I, key, val);
}

static int ff_get_param(void *inst, const char *key, char *buf, int n) {
    ff_t *I = (ff_t *)inst;
    if (!I || !key || !buf || n <= 0) return -1;
    if (!strcmp(key, "state")) return ff_write_state(I, buf, n);
    /* Read-only, for a screen that draws the fold as it is: the peak the
     * folder is driven by now, linear (1 = full scale), as the level follower
     * holds it (the band above LOW, louder side; 50 ms hold, then its
     * release). Not a knob: no chain_params entry, not in the state. One
     * float read, no lock: a torn frame is one stale picture. */
    if (!strcmp(key, "in_peak")) {
        const float e = I->f.env;
        const int w = snprintf(buf, (size_t)n, "%.4g", (double)e);
        return (w > 0 && w < n) ? w : -1;
    }
    return ff_get(I, key, buf, n);
}

static audio_fx_api_v2_t g_api;

audio_fx_api_v2_t *move_audio_fx_init_v2(const host_api_v1_t *host) {
    (void)host;
    memset(&g_api, 0, sizeof g_api);
    g_api.api_version      = AUDIO_FX_API_VERSION_2;
    g_api.create_instance  = ff_create;
    g_api.destroy_instance = ff_destroy;
    g_api.process_block    = ff_process;
    g_api.set_param        = ff_set_param;
    g_api.get_param        = ff_get_param;
    g_api.on_midi          = NULL;
    return &g_api;
}
