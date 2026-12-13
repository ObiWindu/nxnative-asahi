// Linux microphone capture for the shared dm_audio_input core (audio_input.c): the SDL3 counterpart of
// audio_input_mac.m's AVAudioEngine tap. SDL3 is loaded at run time (the same file libSDL3.so.0 as the PCM
// output backend, nx_audio_sdl.c) and does the device work through PipeWire/ALSA; the default capture device
// is opened as a float32 mono 48 kHz stream and SDL resamples from the hardware rate. Capture is opt-in
// (DM_MIC=1, as on macOS): without it no device is opened and AudioIn stays unavailable, exactly the
// no-microphone path hle_audio_linux.c documents. dm_audio_input_process then runs the capture core's own
// resampling and per-stream fan-out.
#include "audio_input.h"
#include "dualsense_mic.h"   // DS_VID/DS_PID, ds_usb_mic_state_report (dualsense_mic_mac.c, shared with macOS)
#pragma weak ds_usb_mic_state_report   // defined in nxnative_core; platform-only tests link without it (no DualSense then)

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

typedef struct SDL_AudioStream SDL_AudioStream;
typedef uint32_t SDL_AudioDeviceID;
typedef void (*SDL_AudioStreamCallback)(void *, SDL_AudioStream *, int, int);
typedef struct { int format; int channels; int freq; } SDL_AudioSpec;

enum { SDL_AUDIO_FORMAT_F32 = 0x8120, SDL_AUDIO_DEVICE_DEFAULT_CAPTURE = -2 };
#define SDL_INIT_AUDIO 0x10u

static pthread_once_t g_sdl_once = PTHREAD_ONCE_INIT;
static int g_sdl_ready;
static bool (*p_SDL_InitSubSystem)(uint32_t);
static SDL_AudioStream *(*p_SDL_OpenAudioDeviceStream)(SDL_AudioDeviceID, const SDL_AudioSpec *, SDL_AudioStreamCallback, void *);
static int (*p_SDL_GetAudioStreamData)(SDL_AudioStream *, void *, int);
static unsigned (*p_SDL_GetAudioStreamAvailable)(SDL_AudioStream *);
static bool (*p_SDL_ResumeAudioStreamDevice)(SDL_AudioStream *);
static SDL_AudioDeviceID (*p_SDL_GetAudioStreamDevice)(SDL_AudioStream *);
static const char *(*p_SDL_GetAudioDeviceName)(SDL_AudioDeviceID);
static void (*p_SDL_DestroyAudioStream)(SDL_AudioStream *);

static void sdl_capture_load(void) {
    void *g_sdl = dlopen("libSDL3.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!g_sdl) g_sdl = dlopen("libSDL3.so", RTLD_NOW | RTLD_LOCAL);
    if (!g_sdl) return;
#define A(n) *(void **)(&p_##n) = dlsym(g_sdl, #n)
    A(SDL_InitSubSystem); A(SDL_OpenAudioDeviceStream); A(SDL_GetAudioStreamData);
    A(SDL_GetAudioStreamAvailable); A(SDL_ResumeAudioStreamDevice);
    A(SDL_GetAudioStreamDevice); A(SDL_GetAudioDeviceName);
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
    float buf[2048];
    int rem = total;
    while (rem > 0) {
        int want = rem < (int)sizeof buf ? rem : (int)sizeof buf;
        int got = p_SDL_GetAudioStreamData(stream, buf, want);
        if (got <= 0) break;
        const float *ch[1] = { buf };
        dm_audio_input_process(ch, 1, (uint32_t)(got / (int)sizeof(float)), DM_AUDIO_INPUT_RATE);
        rem -= got;
    }
}

static int mic_enabled(void) {
    const char *v = getenv("DM_MIC");
    return v && !strcmp(v, "1");
}

// ---------------------------------------------------------------- DualSense USB microphone enable
// The Linux counterpart of audio_input_dualsense_mac.m's dm_ds_usb_mic_enable: a DualSense over USB is a USB
// audio device whose built-in mic stays muted until output report 0x02 selects it. macOS correlates the
// CoreAudio device to its IOHID device by USB location/serial (ds_match_usb_hid, fail-closed); SDL exposes
// neither for the capture device, so the correlation here is: the opened capture device's name must say
// DualSense, and exactly one DualSense USB HID device must be present -- or the SDL device name must carry
// exactly one candidate's sysfs serial. Ambiguity sends nothing (the mic may stay muted, as an unmatched one
// does on macOS); capture proceeds regardless, as upstream.
static int ds_read_file(const char *path, char *buf, size_t n) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t r = fread(buf, 1, n - 1, f);
    fclose(f);
    buf[r] = 0;
    while (r && (buf[r - 1] == '\n' || buf[r - 1] == '\r')) buf[--r] = 0;
    return r > 0;
}
typedef struct { char node[64], name[128], serial[128]; int vid, pid; } ds_linux_hid;
static void ds_mic_enable_for_stream(void) {
    if (!p_SDL_GetAudioStreamDevice || !p_SDL_GetAudioDeviceName || !g_stream) return;
    SDL_AudioDeviceID dev = p_SDL_GetAudioStreamDevice(g_stream);
    const char *sdl_name = dev ? p_SDL_GetAudioDeviceName(dev) : NULL;
    if (!sdl_name || !strcasestr(sdl_name, "DualSense")) return;
    ds_linux_hid cand[32];
    int ncand = 0;
    DIR *dir = opendir("/sys/class/hidraw");
    if (!dir) return;
    struct dirent *e;
    while ((e = readdir(dir)) != NULL && ncand < (int)(sizeof cand / sizeof cand[0])) {
        if (strncmp(e->d_name, "hidraw", 6)) continue;
        char base[160], path[512];
        snprintf(base, sizeof base, "/sys/class/hidraw/%s/device", e->d_name);
        ds_linux_hid *c = &cand[ncand];
        c->vid = c->pid = 0;
        c->name[0] = c->serial[0] = 0;
        snprintf(c->node, sizeof c->node, "/dev/%s", e->d_name);
        snprintf(path, sizeof path, "%s/uevent", base);
        char uevent[512];
        if (!ds_read_file(path, uevent, sizeof uevent)) continue;
        char *saveptr = NULL;
        for (char *line = strtok_r(uevent, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
            if (!strncmp(line, "HID_ID=", 7)) {
                const char *colon = strrchr(line, ':');
                // HID_ID=0003:0000054C:00000CE6 (bus:vid:pid, hex)
                if (colon && colon[1]) {
                    c->pid = (int)strtol(colon + 1, NULL, 16);
                    const char *prev = colon - 1;
                    while (prev > line && prev[-1] != ':') prev--;
                    c->vid = (int)strtol(prev, NULL, 16);
                }
            } else if (!strncmp(line, "HID_NAME=", 9)) snprintf(c->name, sizeof c->name, "%s", line + 9);
        }
        if (!ds_is_dualsense_vid_pid(c->vid, c->pid) || !strcasestr(c->name, "DualSense")) continue;
        // USB candidates only: the HID device's grandparent is the USB device (idVendor/serial live there)
        snprintf(path, sizeof path, "%s/../../idVendor", base);
        char vendor[32];
        if (!ds_read_file(path, vendor, sizeof vendor)) continue;
        snprintf(path, sizeof path, "%s/../../serial", base);
        ds_read_file(path, c->serial, sizeof c->serial);
        cand[ncand].vid = c->vid;
        ncand++;
    }
    closedir(dir);
    ds_linux_hid *pick = NULL;
    if (ncand == 1) pick = &cand[0];
    else {
        for (int i = 0; i < ncand; i++) {
            if (!cand[i].serial[0] || !strstr(sdl_name, cand[i].serial)) continue;
            if (pick) { pick = NULL; break; }   // two serials named: ambiguous
            pick = &cand[i];
        }
    }
    if (!pick) {
        fprintf(stderr, "[dm] audio input: DualSense over USB (\"%s\"): no unique matching USB HID device (%d candidates)\n", sdl_name, ncand);
        return;
    }
    uint8_t report[DS_USB_STATE_LEN];
    if (!ds_usb_mic_state_report) return;
    ds_usb_mic_state_report(report);
    int fd = open(pick->node, O_RDWR);
    ssize_t w = fd >= 0 ? write(fd, report, sizeof report) : -1;
    int err = errno;
    if (fd >= 0) close(fd);
    if (w == (ssize_t)sizeof report)
        fprintf(stderr, "[dm] audio input: DualSense over USB (\"%s\"): built-in mic selected and unmuted\n", sdl_name);
    else
        fprintf(stderr, "[dm] audio input: DualSense over USB (\"%s\"): mic enable failed (%s)\n", sdl_name, fd < 0 ? strerror(err) : "short write");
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
    ds_mic_enable_for_stream();   // a DualSense's built-in mic over USB starts muted until report 0x02 (best effort)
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
