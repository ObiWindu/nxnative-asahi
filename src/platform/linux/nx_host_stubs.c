// Host-side holes filled while the corresponding Asahi subsystem is staged.
// These are weak so the real NVN/audio/front-end implementations replace them
// without touching the service code. None reports a capability it does not
// have: diagnostics are no-ops, and the shutdown path really exits.
#include "dm.h"
#include "front.h"
#include "platform/linux/nx_platform.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

__attribute__((weak)) int dm_ue_heap_owns(uint64_t a, uint64_t n) { (void)a; (void)n; return 0; }

__attribute__((weak)) void mtl_present_screen(uint32_t w, uint32_t h) { (void)w; (void)h; }



// NVN diagnostics: no instruction/cycle counter and no cheat VM in this build.
int thread_selfcounts(int type, void *buf, size_t nbytes) { (void)type; if (buf && nbytes) memset(buf, 0, nbytes); return 0; }
void *objc_autoreleasePoolPush(void) { return NULL; }
void objc_autoreleasePoolPop(void *p) { (void)p; }

// Camera/chat blank native images: zero-filled host memory, a real blank image.
static pthread_mutex_t g_blank_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { void *p; size_t n; } g_blank[32];

// Linux replacements for Metal-only helpers referenced by the shared host code.
__attribute__((weak)) int mtl_hdr_vi(uint16_t *peak) { if (peak) *peak = 0; return 0; }
__attribute__((weak)) int mtl_hdr_vi_answer(void) { return 0; }
__attribute__((weak)) int mtl_hdr_requested(void) { return 0; }
__attribute__((weak)) int mtl_gpu_done(uint64_t f, uint64_t *t1) { (void)f; if (t1) *t1 = 0; return -1; }
__attribute__((weak)) void dm_gfx_memtrim(void) {}
__attribute__((weak)) void dm_gfx_bufsnap(const char *key, uint64_t a, size_t n, const char *path) { (void)key; (void)a; (void)n; (void)path; }   // no post-dispatch memory hook on this backend yet
__attribute__((weak)) void dm_audio_input_device_changed(void) {}  // SDL follows the default capture device itself (nx_audio_in_sdl.c); no route restart needed
