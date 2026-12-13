// Linux PCM output for the SDK audio renderer (hle_audren.c). SDL3 is loaded at
// run time and uses PipeWire (or ALSA) underneath. If no device can be opened,
// a timed silent sink consumes the same buffers at the same rate, so the game's
// audio clock and buffer lifecycle keep working.
#include "platform/linux/nx_platform.h"

#include <dlfcn.h>
#include <limits.h>
#include <stdbool.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
// nn::audio::AudioOutBuffer (hle.h aout_buf): next, data, capacity, size, offset
typedef struct { void *next; void *ptr; uint64_t cap, size, offset; } aout_buf;

typedef struct SDL_AudioStream SDL_AudioStream;
typedef uint32_t SDL_AudioDeviceID;
typedef void (*SDL_AudioStreamCallback)(void *, SDL_AudioStream *, int, int);
typedef struct { int format; int channels; int freq; } SDL_AudioSpec;

struct pcmout {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    // SDL invokes the callback with its own stream lock held. Keep this
    // notification lock independent of the queue lock used around SDL calls.
    pthread_mutex_t device_mu;
    pthread_cond_t device_cv;
    bool device_ready;
    SDL_AudioStream *stream;
    int ch, rate, silent;
    aout_buf *q[64];       // pending
    uint64_t qend[64];     // cumulative byte end of each pending buffer
    int nq;
    aout_buf *rel[64];     // played, waiting for the renderer
    int nrel;
    uint64_t appended, played;
    pthread_t th;
    int run, started, playing;
};

static pthread_once_t g_sdl_once = PTHREAD_ONCE_INIT;
static bool g_sdl_ready;
static bool (*p_SDL_InitSubSystem)(uint32_t);
static bool (*p_SDL_SetHintWithPriority)(const char *, const char *, int);
static SDL_AudioStream *(*p_SDL_OpenAudioDeviceStream)(SDL_AudioDeviceID, const SDL_AudioSpec *, SDL_AudioStreamCallback, void *);
static bool (*p_SDL_ResumeAudioStreamDevice)(SDL_AudioStream *);
static bool (*p_SDL_PutAudioStreamData)(SDL_AudioStream *, const void *, int);
static int (*p_SDL_GetAudioStreamQueued)(SDL_AudioStream *);
static bool (*p_SDL_ClearAudioStream)(SDL_AudioStream *);
static void (*p_SDL_DestroyAudioStream)(SDL_AudioStream *);

static void sdl_audio_load(void) {
    void *g_sdl = dlopen("libSDL3.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!g_sdl) g_sdl = dlopen("libSDL3.so", RTLD_NOW | RTLD_LOCAL);
    if (!g_sdl) return;
#define A(n) *(void **)(&p_##n) = dlsym(g_sdl, #n)
    A(SDL_InitSubSystem); A(SDL_SetHintWithPriority);
    A(SDL_OpenAudioDeviceStream); A(SDL_ResumeAudioStreamDevice);
    A(SDL_PutAudioStreamData); A(SDL_GetAudioStreamQueued);
    A(SDL_DestroyAudioStream); A(SDL_ClearAudioStream);
#undef A
    // SDK renderers commonly queue four 240-frame blocks at 48 kHz. SDL's
    // default 1024-frame request cannot be filled even by that entire queue.
    if (p_SDL_SetHintWithPriority)
        p_SDL_SetHintWithPriority("SDL_AUDIO_DEVICE_SAMPLE_FRAMES", "256", 0 /* SDL_HINT_DEFAULT */);
    g_sdl_ready = p_SDL_InitSubSystem && p_SDL_OpenAudioDeviceStream &&
                  p_SDL_ResumeAudioStreamDevice && p_SDL_PutAudioStreamData &&
                  p_SDL_GetAudioStreamQueued && p_SDL_DestroyAudioStream &&
                  p_SDL_InitSubSystem(0x10 /* SDL_INIT_AUDIO */);
}

static void device_read(void *arg, SDL_AudioStream *stream, int additional, int total) {
    (void)stream;
    (void)additional;
    if (total <= 0) return;
    struct pcmout *o = arg;
    pthread_mutex_lock(&o->device_mu);
    o->device_ready = true;
    pthread_cond_signal(&o->device_cv);
    pthread_mutex_unlock(&o->device_mu);
}

static void *silent_thread(void *arg) {
    struct pcmout *o = arg;
    for (;;) {
        aout_buf *b = NULL;
        pthread_mutex_lock(&o->mu);
        while (o->run && (!o->started || !o->nq)) pthread_cond_wait(&o->cv, &o->mu);
        if (o->run) {
            b = o->q[0];
            o->playing = 1;
            memmove(o->q, o->q + 1, (size_t)(--o->nq) * sizeof o->q[0]);
        }
        uint64_t bytes = b ? b->size : 0;
        pthread_mutex_unlock(&o->mu);
        if (!b) break;
        uint64_t ns = bytes * 1000000000ull / (uint64_t)(o->rate * o->ch * 2);
        struct timespec ts = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
        nanosleep(&ts, NULL);
        pthread_mutex_lock(&o->mu);
        o->playing = 0;
        if (o->nrel < 64) o->rel[o->nrel++] = b;
        o->played += bytes;
        pthread_cond_broadcast(&o->cv);
        pthread_mutex_unlock(&o->mu);
    }
    return NULL;
}

void dm_pcmout_close(void *k);

void *dm_pcmout_open(int ch) {
    struct pcmout *o = calloc(1, sizeof *o);
    if (!o) return NULL;
    pthread_mutex_init(&o->mu, NULL); pthread_cond_init(&o->cv, NULL);
    pthread_mutex_init(&o->device_mu, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&o->device_cv, &attr);
    pthread_condattr_destroy(&attr);
    o->ch = ch > 0 ? ch : 2; o->rate = 48000;
    SDL_AudioSpec spec = {0x8010 /* SDL_AUDIO_S16LE */, o->ch, o->rate};
    pthread_once(&g_sdl_once, sdl_audio_load);
    if (g_sdl_ready)
        o->stream = p_SDL_OpenAudioDeviceStream(0xFFFFFFFFu /* default playback */, &spec, device_read, o);
    if (!o->stream) {
        o->run = 1;
        if (pthread_create(&o->th, NULL, silent_thread, o)) {
            dm_pcmout_close(o);
            return NULL;
        }
        o->silent = 1;
        NX_LOGW("audio: no SDL audio device; timed silent sink (%d ch, %d Hz)", o->ch, o->rate);
    }
    else NX_LOGI("audio: SDL3 PCM output %d ch, %d Hz", o->ch, o->rate);
    return o;
}

void dm_pcmout_start(void *k) {
    struct pcmout *o = k; if (!o) return;
    pthread_mutex_lock(&o->mu);
    o->started = 1;
    pthread_cond_broadcast(&o->cv);
    pthread_mutex_unlock(&o->mu);
    if (o->stream) p_SDL_ResumeAudioStreamDevice(o->stream);
}
void dm_pcmout_close(void *k) {
    struct pcmout *o = k; if (!o) return;
    if (o->silent) {
        pthread_mutex_lock(&o->mu);
        o->run = 0;
        pthread_cond_broadcast(&o->cv);
        pthread_mutex_unlock(&o->mu);
        pthread_join(o->th, NULL);
    }
    if (o->stream) p_SDL_DestroyAudioStream(o->stream);
    pthread_cond_destroy(&o->device_cv);
    pthread_mutex_destroy(&o->device_mu);
    pthread_mutex_destroy(&o->mu); pthread_cond_destroy(&o->cv); free(o);
}
int dm_pcmout_append(void *k, void *b) {
    struct pcmout *o = k; aout_buf *buf = b;
    if (!o || !buf || buf->size > INT_MAX || buf->offset > buf->cap ||
        buf->size > buf->cap - buf->offset || (buf->size && !buf->ptr)) return 0;
    pthread_mutex_lock(&o->mu);
    if (o->nq + o->nrel + o->playing >= (int)(sizeof o->q / sizeof o->q[0])) {
        pthread_mutex_unlock(&o->mu);
        return 0;
    }
    if (o->stream && buf->size) {
        const uint8_t *data = (const uint8_t *)buf->ptr + buf->offset;
        if (!p_SDL_PutAudioStreamData(o->stream, data, (int)buf->size)) {
            pthread_mutex_unlock(&o->mu);
            return 0;
        }
    }
    o->appended += buf->size;
    o->qend[o->nq] = o->appended;
    o->q[o->nq++] = buf;
    if (o->silent) pthread_cond_broadcast(&o->cv);
    pthread_mutex_unlock(&o->mu);
    return 1;
}
void *dm_pcmout_released(void *k) {
    struct pcmout *o = k; if (!o) return NULL;
    pthread_mutex_lock(&o->mu);
    if (o->stream) {
        int q = p_SDL_GetAudioStreamQueued(o->stream);
        uint64_t played = q >= 0 && o->appended >= (uint64_t)q ? o->appended - (uint64_t)q : 0;
        if (played > o->played) o->played = played;
        while (o->nq > 0 && o->qend[0] <= o->played) {
            if (o->nrel < (int)(sizeof o->rel / sizeof o->rel[0])) o->rel[o->nrel++] = o->q[0];
            memmove(o->q, o->q + 1, (size_t)(--o->nq) * sizeof o->q[0]);
            memmove(o->qend, o->qend + 1, (size_t)o->nq * sizeof o->qend[0]);
        }
    }
    aout_buf *b = o->nrel ? o->rel[0] : NULL;
    if (b) { memmove(o->rel, o->rel + 1, (size_t)(--o->nrel) * sizeof o->rel[0]); }
    pthread_mutex_unlock(&o->mu);
    return b;
}
void dm_pcmout_wait(void *k, int ms) {
    struct pcmout *o = k; if (!o) return;
    struct timespec ts; clock_gettime(o->stream ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000; ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    if (o->stream) {
        pthread_mutex_lock(&o->device_mu);
        while (!o->device_ready && !pthread_cond_timedwait(&o->device_cv, &o->device_mu, &ts)) {}
        o->device_ready = false;
        pthread_mutex_unlock(&o->device_mu);
        return;
    }
    pthread_mutex_lock(&o->mu);
    if (!o->nrel) pthread_cond_timedwait(&o->cv, &o->mu, &ts);
    pthread_mutex_unlock(&o->mu);
}

// Drop everything the device has not played yet and give every queued buffer
// back to its producer. Used by StopAudioOut, where the guest expects its blocks
// released promptly instead of hearing up to one sink lead of stale audio.
void dm_pcmout_purge(void *k) {
    struct pcmout *o = k;
    if (!o) return;
    pthread_mutex_lock(&o->mu);
    if (o->stream && p_SDL_ClearAudioStream) p_SDL_ClearAudioStream(o->stream);
    for (int i = 0; i < o->nq; i++)
        if (o->nrel < (int)(sizeof o->rel / sizeof o->rel[0])) o->rel[o->nrel++] = o->q[i];
    o->nq = 0;
    o->played = o->appended;
    pthread_cond_broadcast(&o->cv);
    pthread_mutex_unlock(&o->mu);
}
