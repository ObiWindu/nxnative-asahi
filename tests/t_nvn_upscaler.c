// NVN -> Vulkan DM_UPSCALER test: a synthetic NDSR-like compute dispatch
// (one RGB9E5 texture in, one R11G11B10F image out, two push-constant
// rectangles) runs through the normal compute replay with DM_UPSCALER=linear
// or fsr1 and DM_UPSCALER_KEYS naming its key. The replacement's compute
// shaders scale and square the sqrt(linear) input; equal or offset cases that
// a scaler refuses run the synthetic game network, whose blue-magenta output
// marks that it did.
#include "dm.h"
#include "nvn.h"
#include "nvn_protos.h"
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern void *dm_nvn_test_lookup(const char *name);
void mtl_read_texels(const void *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img);
#define NVNF(name) ((NVNT_##name)dm_nvn_test_lookup(#name))
typedef void (*push_compute_fn)(NVNcommandBuffer *, uint64_t, uint64_t, uint64_t, const void *);
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); g_fail++; } else { printf("ok: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int g_fail;
static const char *const KEY = "47688e9a0548daa4";   // SHA-256 prefix of ctl[0]=8, rest zero

static int compile_shader(void *lib, const char *src, uint8_t **out, size_t *n) {
    void *(*ci)(void) = (void *)dlsym(lib, "shaderc_compiler_initialize");
    void *(*oi)(void) = (void *)dlsym(lib, "shaderc_compile_options_initialize");
    void *(*co)(void *, const char *, size_t, int, const char *, const char *, void *) = (void *)dlsym(lib, "shaderc_compile_into_spv");
    const uint32_t *(*by)(void *) = (void *)dlsym(lib, "shaderc_result_get_bytes");
    size_t (*le)(void *) = (void *)dlsym(lib, "shaderc_result_get_length");
    int (*st)(void *) = (void *)dlsym(lib, "shaderc_result_get_compilation_status");
    if (!ci || !oi || !co || !by || !le || !st) return -1;
    void *r = co(ci(), src, strlen(src), 2 /* compute */, "t.comp", "main", oi());
    if (!r || st(r) != 0) return -1;
    *n = le(r); *out = malloc(*n);
    if (!*out) return -1;
    memcpy(*out, by(r), *n);
    return 0;
}

static int put(const char *path, const void *p, size_t n) {
    FILE *f = fopen(path, "wb"); if (!f) return -1;
    int ok = fwrite(p, 1, n, f) == n; fclose(f); return ok ? 0 : -1;
}

// RGB9E5 sharedexponent encoding of the sqrt(linear colour) values NDSR reads.
static uint32_t rgb9e5_encode(float r, float g, float b) {
    float v[3] = {r, g, b}, m = fmaxf(r, fmaxf(g, b));
    if (m <= 0.0f) return 0;
    int e;
    frexpf(m, &e);                       // m = f * 2^e, f in [0.5, 1)
    int E = e + 15;
    if (E > 31) E = 31;
    float scale = ldexpf(1.0f, 24 - E);
    uint32_t mr = (uint32_t)lroundf(v[0] * scale), mg = (uint32_t)lroundf(v[1] * scale), mb = (uint32_t)lroundf(v[2] * scale);
    if (mr > 511) mr = 511;
    if (mg > 511) mg = 511;
    if (mb > 511) mb = 511;
    return ((uint32_t)E << 27) | mr | (mg << 9) | (mb << 18);
}

static float ufloat11(uint32_t v) {
    uint32_t e = (v >> 6) & 0x1f, m = v & 0x3f;
    if (!e) return (float)m * ldexpf(1.0f, -24);
    return (1.0f + (float)m / 64.0f) * ldexpf(1.0f, (int)e - 15);
}

static float ufloat10(uint32_t v) {
    uint32_t e = (v >> 5) & 0x1f, m = v & 0x1f;
    if (!e) return (float)m * ldexpf(1.0f, -24);
    return (1.0f + (float)m / 32.0f) * ldexpf(1.0f, (int)e - 15);
}

static void r11g11b10_decode(uint32_t bits, float *r, float *g, float *b) {
    *r = ufloat11(bits & 0x7ffu);
    *g = ufloat11((bits >> 11) & 0x7ffu);
    *b = ufloat10((bits >> 22) & 0x3ffu);
}

static int near(float a, float b, float tol) { return fabsf(a - b) <= tol; }

static int check_at(const uint32_t *px, int w, int x, int y, float er, float eg, float eb, float tol) {
    float r, g, b;
    r11g11b10_decode(px[y * w + x], &r, &g, &b);
    int ok = near(r, er, tol) && near(g, eg, tol) && near(b, eb, tol);
    if (!ok) printf("  pixel (%d,%d) = %.4f %.4f %.4f, expected %.4f %.4f %.4f (tol %.3f)\n", x, y, r, g, b, er, eg, eb, tol);
    return ok;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "linear";
    void *lib = dlopen("libshaderc_shared.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { printf("SKIP: libshaderc is not installed\n"); return 0; }
    char dir[] = "/tmp/nvn-upscaler-XXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    setenv("NX_NVN_SHADER_CACHE", dir, 1);
    setenv("DM_UPSCALER", mode, 1);
    setenv("DM_UPSCALER_KEYS", KEY, 1);
    setenv("DM_UPSCALER_SHARPNESS", "0.25", 1);

    const char *src_glsl =
        "#version 450\n"
        "layout(local_size_x=8,local_size_y=8) in;\n"
        "layout(set=0,binding=0) uniform sampler2D src;\n"
        "layout(set=0,binding=1, r11f_g11f_b10f) uniform writeonly image2D dst;\n"
        "layout(push_constant) uniform P { ivec4 in_rect; ivec4 out_rect; } p;\n"
        "void main() {\n"
        "  ivec2 o = ivec2(gl_GlobalInvocationID.xy);\n"
        "  vec4 t = textureLod(src, vec2(0.5), 0.0);\n"
        "  if (o.x <= p.out_rect.z && o.y <= p.out_rect.w && t.r >= 0.0)\n"
        "    imageStore(dst, p.out_rect.xy + o, vec4(0.5, 0.0, 1.0, 1.0));\n"
        "}\n";
    uint8_t *spv = NULL; size_t spv_n = 0;
    if (compile_shader(lib, src_glsl, &spv, &spv_n) != 0) { printf("FAIL: shaderc compile\n"); return 1; }
    char path[512];
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, KEY);
    if (put(path, spv, spv_n) != 0) { printf("FAIL: write spv\n"); return 1; }
    free(spv);
    snprintf(path, sizeof path, "%s/%s_b.json", dir, KEY);
    const char *json = "{\"stage\":\"cs\",\"entry\":\"main\",\"bindings\":["
        "{\"arg_id\":0,\"kind\":\"tex\",\"reg\":0},"
        "{\"arg_id\":1,\"kind\":\"img\",\"reg\":0}],\"vertex_inputs\":[]}\n";
    if (put(path, json, strlen(json)) != 0) { printf("FAIL: write json\n"); return 1; }

    NVNdeviceBuilder db; NVNdevice dev;
    NVNF(nvnDeviceBuilderSetDefaults)(&db); NVNF(nvnDeviceBuilderSetFlags)(&db, 0);
    CHECK(NVNF(nvnDeviceInitialize)(&dev, &db) == 1, "device initializes");
    NVNmemoryPoolBuilder pb; NVNmemoryPool pool;
    static uint8_t storage[1 << 20] __attribute__((aligned(4096)));
    memset(storage, 0, sizeof storage);
    NVNF(nvnMemoryPoolBuilderSetDefaults)(&pb); NVNF(nvnMemoryPoolBuilderSetDevice)(&pb, &dev);
    NVNF(nvnMemoryPoolBuilderSetStorage)(&pb, storage, sizeof storage);
    CHECK(NVNF(nvnMemoryPoolInitialize)(&pool, &pb) == 1, "memory pool initializes");
    NVNtexturePool tpool; NVNsamplerPool spool;
    CHECK(NVNF(nvnTexturePoolInitialize)(&tpool, &pool, 0x20000, 16) == 1, "texture pool initializes");
    CHECK(NVNF(nvnSamplerPoolInitialize)(&spool, &pool, 0x30000, 8) == 1, "sampler pool initializes");
    NVNqueueBuilder qb; NVNqueue q;
    static uint8_t qmem[1 << 20] __attribute__((aligned(4096)));
    NVNF(nvnQueueBuilderSetDefaults)(&qb); NVNF(nvnQueueBuilderSetDevice)(&qb, &dev);
    size_t qsz = NVNF(nvnQueueBuilderGetQueueMemorySize)(&qb);
    NVNF(nvnQueueBuilderSetQueueMemory)(&qb, qmem, qsz);
    CHECK(NVNF(nvnQueueInitialize)(&q, &qb) == 1, "queue initializes");

    // Source: 4x4 sqrt(linear) RGB9E5 in four 2x2 quadrants: red, green, blue,
    // white (sqrt 0.5 or 1.0, so linear output 0.25 or 1.0).
    enum { SRC_OFF = 0x40000, DST1_OFF = 0x50000, DST2_OFF = 0x60000, DST3_OFF = 0x70000 };
    uint32_t *sp = (uint32_t *)(storage + SRC_OFF);
    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
        int qx = x >= 2, qy = y >= 2, q = qy * 2 + qx;
        if (q == 0) sp[y * 4 + x] = rgb9e5_encode(0.5f, 0.0f, 0.0f);
        else if (q == 1) sp[y * 4 + x] = rgb9e5_encode(0.0f, 0.5f, 0.0f);
        else if (q == 2) sp[y * 4 + x] = rgb9e5_encode(0.0f, 0.0f, 0.5f);
        else sp[y * 4 + x] = rgb9e5_encode(1.0f, 1.0f, 1.0f);
    }
    NVNtextureBuilder tb;
    NVNF(nvnTextureBuilderSetDefaults)(&tb); NVNF(nvnTextureBuilderSetDevice)(&tb, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&tb, NVN_TEXTURE_TARGET_2D);
    NVNF(nvnTextureBuilderSetSize2D)(&tb, 4, 4);
    NVNF(nvnTextureBuilderSetLevels)(&tb, 1);
    NVNF(nvnTextureBuilderSetFormat)(&tb, NVN_FORMAT_RGB9E5F);
    NVNF(nvnTextureBuilderSetFlags)(&tb, NVN_TEXTURE_FLAGS_LINEAR);
    NVNF(nvnTextureBuilderSetStride)(&tb, 4 * 4);   // packed 4-texel rows
    NVNF(nvnTextureBuilderSetStorage)(&tb, &pool, SRC_OFF);
    NVNtexture src;
    CHECK(NVNF(nvnTextureInitialize)(&src, &tb) == 1, "RGB9E5 source initializes");
    NVNF(nvnTexturePoolRegisterTexture)(&tpool, 1, &src, NULL);

    NVNtexture dst[3];
    const int dst_w[3] = {8, 8, 4}, dst_h[3] = {8, 8, 4};
    const int dst_off[3] = {DST1_OFF, DST2_OFF, DST3_OFF};
    for (int i = 0; i < 3; i++) {
        NVNF(nvnTextureBuilderSetSize2D)(&tb, dst_w[i], dst_h[i]);
        NVNF(nvnTextureBuilderSetFormat)(&tb, NVN_FORMAT_R11G11B10F);
        NVNF(nvnTextureBuilderSetFlags)(&tb, NVN_TEXTURE_FLAGS_IMAGE);
        NVNF(nvnTextureBuilderSetStorage)(&tb, &pool, dst_off[i]);
        CHECK(NVNF(nvnTextureInitialize)(&dst[i], &tb) == 1, "R11G11B10F target %d initializes", i);
        NVNF(nvnTexturePoolRegisterImage)(&tpool, 2 + i, &dst[i], NULL);
    }
    NVNsamplerBuilder sb; NVNsampler smp;
    NVNF(nvnSamplerBuilderSetDefaults)(&sb); NVNF(nvnSamplerBuilderSetDevice)(&sb, &dev);
    CHECK(NVNF(nvnSamplerInitialize)(&smp, &sb) == 1, "sampler initializes");
    NVNF(nvnSamplerPoolRegisterSampler)(&spool, 1, &smp);

    static uint8_t ctl[0x880];
    ctl[0] = 8;
    NVNprogram prog;
    CHECK(NVNF(nvnProgramInitialize)(&prog, &dev) == 1, "program initializes");
    NVNshaderData sd[1] = {{0, ctl}};
    CHECK(NVNF(nvnProgramSetShaders)(&prog, 1, sd) == 1, "program takes the compute stage");

    NVNcommandBuffer cb;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb, &dev) == 1, "command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb, &pool, 0x10000, 0x10000);
    NVNF(nvnCommandBufferSetTexturePool)(&cb, &tpool);
    NVNF(nvnCommandBufferSetSamplerPool)(&cb, &spool);
    push_compute_fn push_compute = (push_compute_fn)dm_nvn_test_lookup("nvnCommandBufferPushComputeConstants");
    CHECK(push_compute != NULL, "compute push constants entry point is present");
    if (!push_compute) return 1;

    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferBindProgram)(&cb, &prog, NVN_SHADER_STAGE_COMPUTE_BIT);
    NVNF(nvnCommandBufferBindTexture)(&cb, NVN_SHADER_STAGE_COMPUTE, 0, (NVNtextureHandle)(1 | (1 << 20)));
    // 1: full 4x4 -> 8x8 upscale.
    NVNF(nvnCommandBufferBindImage)(&cb, NVN_SHADER_STAGE_COMPUTE, 0, (NVNimageHandle)2);
    int32_t rc[] = {0, 0, 3, 3, 0, 0, 7, 7};
    push_compute(&cb, 0, 0, sizeof rc, rc);
    NVNF(nvnCommandBufferDispatchCompute)(&cb, 1, 1, 1);
    // 2: 1x1 red texel -> 4x4 at (2,2) (linear accepts; FSR 1 refuses and
    // runs the network).
    NVNF(nvnCommandBufferBindImage)(&cb, NVN_SHADER_STAGE_COMPUTE, 0, (NVNimageHandle)3);
    int32_t offc[] = {0, 0, 0, 0, 2, 2, 3, 3};
    push_compute(&cb, 0, 0, sizeof offc, offc);
    NVNF(nvnCommandBufferDispatchCompute)(&cb, 1, 1, 1);
    // 3: equal size (not an upscale): always the network.
    NVNF(nvnCommandBufferBindImage)(&cb, NVN_SHADER_STAGE_COMPUTE, 0, (NVNimageHandle)4);
    int32_t eqc[] = {0, 0, 3, 3, 0, 0, 3, 3};
    push_compute(&cb, 0, 0, sizeof eqc, eqc);
    NVNF(nvnCommandBufferDispatchCompute)(&cb, 1, 1, 1);
    NVNcommandHandle h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &h);
    NVNF(nvnQueueFinish)(&q);

    uint32_t px1[8 * 8], px2[8 * 8], px3[4 * 4];
    NVNcopyRegion r1 = {0, 0, 0, 8, 8, 1};
    mtl_read_texels(&dst[0], 0, 0, &r1, (uint8_t *)px1, 8 * 4, sizeof px1);
    mtl_read_texels(&dst[1], 0, 0, &r1, (uint8_t *)px2, 8 * 4, sizeof px2);
    NVNcopyRegion r3 = {0, 0, 0, 4, 4, 1};
    mtl_read_texels(&dst[2], 0, 0, &r3, (uint8_t *)px3, 4 * 4, sizeof px3);

    CHECK(check_at(px1, 8, 1, 1, 0.25f, 0.0f, 0.0f, 0.04f), "full upscale top-left is linear red (0.25)");
    CHECK(check_at(px1, 8, 6, 1, 0.0f, 0.25f, 0.0f, 0.04f), "full upscale top-right is linear green (0.25)");
    CHECK(check_at(px1, 8, 1, 6, 0.0f, 0.0f, 0.25f, 0.04f), "full upscale bottom-left is linear blue (0.25)");
    CHECK(check_at(px1, 8, 6, 6, 1.0f, 1.0f, 1.0f, 0.04f), "full upscale bottom-right is linear white (1.0)");
    if (strcmp(mode, "fsr1") == 0) {
        CHECK(check_at(px2, 8, 2, 2, 0.5f, 0.0f, 1.0f, 0.04f), "offset rectangle keeps the FSR 1 network (marker)");
        CHECK(check_at(px2, 8, 7, 7, 0.0f, 0.0f, 0.0f, 0.04f), "offset rectangle leaves outside pixels untouched");
    } else {
        CHECK(check_at(px2, 8, 2, 2, 0.25f, 0.0f, 0.0f, 0.04f) && check_at(px2, 8, 5, 5, 0.25f, 0.0f, 0.0f, 0.04f),
              "offset output rectangle receives the linear red scale");
        CHECK(check_at(px2, 8, 0, 0, 0.0f, 0.0f, 0.0f, 0.04f) && check_at(px2, 8, 6, 6, 0.0f, 0.0f, 0.0f, 0.04f),
              "offset output rectangle leaves outside pixels untouched");
    }
    CHECK(check_at(px3, 4, 0, 0, 0.5f, 0.0f, 1.0f, 0.04f) && check_at(px3, 4, 3, 3, 0.5f, 0.0f, 1.0f, 0.04f),
          "equal-size dispatch keeps the game network (marker)");

    printf("\n%s (%d failure%s)\n", g_fail ? "NVN UPSCALER TEST FAILED" : "NVN UPSCALER TEST PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
