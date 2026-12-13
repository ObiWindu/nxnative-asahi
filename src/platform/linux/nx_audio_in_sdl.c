// Linux microphone capture for the shared dm_audio_input core (audio_input.c): the SDL3 counterpart of
// audio_input_mac.m's AVAudioEngine tap. SDL3 is loaded at run time (the same file libSDL3.so.0 as the PCM
// output backend, nx_audio_sdl.c) and does the device work through PipeWire/ALSA; the default capture device
// is opened as a float32 mono 48 kHz stream and SDL resamples from the hardware rate. Capture is opt-in
// (DM_MIC=1, as on macOS): without it no device is opened and AudioIn stays unavailable, exactly the
// no-microphone path hle_audio_linux.c documents. dm_audio_input_process then runs the capture core's own
// resampling and per-stream fan-out.
#include "audio_input.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct SDL_AudioStream SDL_AudioStream;
typedef uint32_t SDL_AudioDeviceID;
typedef void (*SDL_AudioStreamCallback)(void *, SDL_AudioStream *, int, int);
typedef struct { int format; int channels; int freq; } SDL_AudioSpec;

enum { SDL_AUDIO_FORMAT_F32 = 0x8120, SDL_AUDIO_DEVICE_DEFAULT_CAPTURE = -2 };
#define SDL_INIT_AUDIO 0x10u

static pthread_once_t g_sdl_once = PTHREAD_ONCE_INIT;
static int g_sdl_ready;
static int (*p_SDL_InitSubSystem)(uint32_t);
static SDL_AudioStream *(*p_SDL_OpenAudioDeviceStream)(SDL_AudioDeviceID, const SDL_AudioSpec *, SDL_AudioStreamCallback, void *);
static int (*p_SDL_GetAudioStreamData)(SDL_AudioStream *, void *, int);
static unsigned (*p_SDL_GetAudioStreamAvailable)(SDL_AudioStream *);
static int (*p_SDL_ResumeAudioStreamDevice)(SDL_AudioStream *);
static void (*p_SDL_DestroyAudioStream)(SDL_AudioStream *);

static void sdl_capture_load(void) {
    void *g_sdl = dlopen("libSDL3.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!g_sdl) g_sdl = dlopen("libSDL3.so", RTLD_NOW | RTLD_LOCAL);
    if (!g_sdl) return;
#define A(n) *(void **)(&p_##n) = dlsym(g_sdl, #n)
    A(SDL_InitSubSystem); A(SDL_OpenAudioDeviceStream); A(SDL_GetAudioStreamData);
    A(SDL_GetAudioStreamAvailable); A(SDL_ResumeAudioStreamDevice);
    A(SDL_DestroyAudioStream);
#undef A
    g_sdl_ready = p_SDL_InitSubSystem && p_SDL_OpenAudioDeviceStream && p_SDL_GetAudioStreamData &&
                  p_SDL_ResumeAudioStreamDevice && p_SDL_DestroyAudioStream &&
                  p_SDL_InitSubSystem(SDL_INIT_AUDIO);
    if (!p_SDL_GetAudioStreamAvailable) p_SDL_GetAudioStreamAvailable = NULL;
}

static SDL_AudioStream *g_stream;
static _Atomic int g_failed;

static void capture_read(void *userdata, SDL_AudioStream *stream, int additional, int total) {
    (void)userdata;
    (void)additional;
    if (!g_stream || stream != g_stream || total <= 0) return;
    int frames = total / (int)sizeof(float);
    if (frames <= 0) return;
    float *buf = malloc((size_t)total);
    if (!buf) return;
    int got = p_SDL_GetAudioStreamData(stream, buf, total);
    if (got > 0) {
        const float *ch[1] = { buf };
        dm_audio_input_process(ch, 1, (uint32_t)(got / (int)sizeof(float)), DM_AUDIO_INPUT_RATE);
    }
    free(buf);
}

static int mic_enabled(void) {
    const char *v = getenv("DM_MIC");
    return v && !strcmp(v, "1");
}

void dm_audio_input_platform_listen(void) {
    pthread_once(&g_sdl_once, sdl_capture_load);   // SDL enumerates capture devices on demand; nothing to observe
}

int dm_audio_input_platform_device_available(void) {
    pthread_once(&g_sdl_once, sdl_capture_load);
    if (!g_sdl_ready || !mic_enabled()) return 0;
    // Opening is the only portable probe: prepare() below caches the stream, so availability costs one open.
    return dm_audio_input_platform_prepare() == 0;
}

int dm_audio_input_platform_prepare(void) {
    pthread_once(&g_sdl_once, sdl_capture_load);
    if (!g_sdl_ready || !mic_enabled()) { atomic_store(&g_failed, 1); return -1; }
    if (g_stream) return 0;
    SDL_AudioSpec spec = { SDL_AUDIO_FORMAT_F32, DM_AUDIO_INPUT_CHANNELS, DM_AUDIO_INPUT_RATE };
    g_stream = p_SDL_OpenAudioDeviceStream((SDL_AudioDeviceID)SDL_AUDIO_DEVICE_DEFAULT_CAPTURE, &spec, capture_read, NULL);
    if (!g_stream) { atomic_store(&g_failed, 1); return -1; }
    atomic_store(&g_failed, 0);
    return 0;
}

int dm_audio_input_platform_start(void) {
    if (!g_stream || !p_SDL_ResumeAudioStreamDevice(g_stream)) { atomic_store(&g_failed, 1); return -1; }
    return 0;
}

void dm_audio_input_platform_close(void) {
    if (g_stream) {
        p_SDL_DestroyAudioStream(g_stream);
        g_stream = NULL;
    }
}

int dm_audio_input_platform_failed(void) { return atomic_load(&g_failed); }

int dm_audio_input_platform_route_changed(void) { return 0; }   // SDL follows the default device itself

void dm_audio_input_platform_info(char name[0x100], char uid[0x100], double *sample_rate, int *channels) {
    snprintf(name, 0x100, "%s", DM_AUDIO_INPUT_DEVICE);
    snprintf(uid, 0x100, "%s", DM_AUDIO_INPUT_DEVICE);
    *sample_rate = DM_AUDIO_INPUT_RATE;
    *channels = DM_AUDIO_INPUT_CHANNELS;
}
