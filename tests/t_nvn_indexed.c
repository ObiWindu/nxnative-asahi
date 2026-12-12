// NVN -> Vulkan indexed draw test: the same pipeline as nvn_draw, but the
// geometry is selected by a guest index buffer through DrawElements.
// The shaders are compiled with the system's shaderc at test time and written
// under the keys the zeroed control sections hash to.
#include "dm.h"
#include "nvn.h"
#include "nvn_obj.h"
#include "nvn_protos.h"
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern void *dm_nvn_test_lookup(const char *name);
#define NVNF(name) ((NVNT_##name)dm_nvn_test_lookup(#name))
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); g_fail++; } else { printf("ok: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int compile_shader(void *lib, const char *src, int kind, const char *name, uint8_t **out, size_t *n) {
    void *(*ci)(void) = (void *)dlsym(lib, "shaderc_compiler_initialize");
    void *(*oi)(void) = (void *)dlsym(lib, "shaderc_compile_options_initialize");
    void *(*co)(void *, const char *, size_t, int, const char *, const char *, void *) = (void *)dlsym(lib, "shaderc_compile_into_spv");
    const uint32_t *(*by)(void *) = (void *)dlsym(lib, "shaderc_result_get_bytes");
    size_t (*le)(void *) = (void *)dlsym(lib, "shaderc_result_get_length");
    int (*st)(void *) = (void *)dlsym(lib, "shaderc_result_get_compilation_status");
    if (!ci || !oi || !co || !by || !le || !st) return -1;
    void *r = co(ci(), src, strlen(src), kind, name, "main", oi());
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

int main(void) {
    void *lib = dlopen("libshaderc_shared.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { printf("SKIP: libshaderc is not installed\n"); return 0; }
    char dir[] = "/tmp/nvn-draw-XXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    setenv("NX_NVN_SHADER_CACHE", dir, 1);
    const char *vs_src =
        "#version 450\n"
        "layout(location=0) in vec2 pos;\n"
        "void main(){ gl_Position=vec4(pos,0,1); }\n";
    const char *fs_src =
        "#version 450\n"
        "layout(location=0) out vec4 outColor;\n"
        "void main(){ outColor=vec4(1,0,0,1); }\n";
    uint8_t *vsp = NULL, *fsp = NULL; size_t vsn = 0, fsn = 0;
    if (compile_shader(lib, vs_src, 0, "t.vert", &vsp, &vsn) || compile_shader(lib, fs_src, 1, "t.frag", &fsp, &fsn)) {
        printf("FAIL: shaderc compile\n"); return 1;
    }
    // SHA-256 of 0x880 zero bytes, and of the same with byte 0 = 1: the keys
    // prog_key gives two zeroed control sections that differ in that byte.
    const char *vkey = "5626d9a8f1d7364b", *fkey = "b92a56c3b25472de";
    char path[512];
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, vkey);
    if (put(path, vsp, vsn)) { printf("FAIL: write vs\n"); return 1; }
    snprintf(path, sizeof path, "%s/%s_b.json", dir, vkey);
    const char *vsjson = "{\"stage\":\"vs\",\"entry\":\"main\",\"bindings\":[],\"vertex_inputs\":[{\"location\":0,\"msl_type\":\"float2\"}],\"raster\":{\"colors\":[0]}}\n";
    if (put(path, vsjson, strlen(vsjson))) { printf("FAIL: write vs json\n"); return 1; }
    snprintf(path, sizeof path, "%s/%s_b.spv", dir, fkey);
    if (put(path, fsp, fsn)) { printf("FAIL: write fs\n"); return 1; }
    snprintf(path, sizeof path, "%s/%s_b.json", dir, fkey);
    const char *fsjson = "{\"stage\":\"ps\",\"entry\":\"main\",\"bindings\":[],\"vertex_inputs\":[],\"raster\":{\"colors\":[0]}}\n";
    if (put(path, fsjson, strlen(fsjson))) { printf("FAIL: write fs json\n"); return 1; }

    int g_fail = 0;
    // Asahi's 48-bit userspace places guest memory above 2^47. A control
    // entry must preserve the full address while retaining its length/tag.
    const uintptr_t high = UINT64_C(0x0000ffef12345000);
    uint64_t entry = ctl_e(CTL_CHUNK, (const void *)high, 0x120);
    CHECK((uintptr_t)ctl_addr(entry) == high && ctl_len(entry) == 0x120 && ctl_kind(entry) == CTL_CHUNK,
          "NVN control entry round-trips a 48-bit address and length");
    NVNdeviceBuilder db; NVNdevice dev;
    NVNF(nvnDeviceBuilderSetDefaults)(&db); NVNF(nvnDeviceBuilderSetFlags)(&db, 0);
    CHECK(NVNF(nvnDeviceInitialize)(&dev, &db) == 1, "device initializes");
    NVNmemoryPoolBuilder pb; NVNmemoryPool pool;
    static uint8_t storage[1 << 20] __attribute__((aligned(4096)));
    NVNF(nvnMemoryPoolBuilderSetDefaults)(&pb); NVNF(nvnMemoryPoolBuilderSetDevice)(&pb, &dev);
    NVNF(nvnMemoryPoolBuilderSetStorage)(&pb, storage, sizeof storage);
    CHECK(NVNF(nvnMemoryPoolInitialize)(&pool, &pb) == 1, "memory pool initializes");
    NVNqueueBuilder qb; NVNqueue q;
    static uint8_t qmem[1 << 20] __attribute__((aligned(4096)));
    NVNF(nvnQueueBuilderSetDefaults)(&qb); NVNF(nvnQueueBuilderSetDevice)(&qb, &dev);
    size_t qsz = NVNF(nvnQueueBuilderGetQueueMemorySize)(&qb);
    NVNF(nvnQueueBuilderSetQueueMemory)(&qb, qmem, qsz);
    CHECK(NVNF(nvnQueueInitialize)(&q, &qb) == 1, "queue initializes");

    NVNtextureBuilder tb; NVNtexture tex;
    NVNF(nvnTextureBuilderSetDefaults)(&tb); NVNF(nvnTextureBuilderSetDevice)(&tb, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&tb, NVN_TEXTURE_TARGET_2D);
    NVNF(nvnTextureBuilderSetSize2D)(&tb, 64, 64);
    NVNF(nvnTextureBuilderSetFormat)(&tb, NVN_FORMAT_RGBA8);
    NVNF(nvnTextureBuilderSetFlags)(&tb, NVN_TEXTURE_FLAGS_LINEAR);
    NVNF(nvnTextureBuilderSetStorage)(&tb, &pool, 0);
    CHECK(NVNF(nvnTextureInitialize)(&tex, &tb) == 1, "render target texture initializes");

    static uint8_t ctl_vs[0x880], ctl_ps[0x880];
    ctl_ps[0] = 1;
    NVNprogram prog;
    CHECK(NVNF(nvnProgramInitialize)(&prog, &dev) == 1, "program initializes");
    NVNshaderData sd[2] = {{0, ctl_vs}, {0, ctl_ps}};
    CHECK(NVNF(nvnProgramSetShaders)(&prog, 2, sd) == 1, "program takes the two stages");

    float *verts = (float *)(storage + 0x8000);
    verts[0] = -0.5f; verts[1] = -0.5f;
    verts[2] =  0.5f; verts[3] = -0.5f;
    verts[4] =  0.0f; verts[5] =  0.5f;
    verts[6] = -0.9f; verts[7] = -0.4f;
    verts[8] = -0.6f; verts[9] = -0.4f;
    verts[10] = -0.6f; verts[11] = 0.4f;
    verts[12] = -0.9f; verts[13] = 0.4f;
    verts[14] = 0.6f; verts[15] = -0.4f;
    verts[16] = 0.9f; verts[17] = -0.4f;
    verts[18] = 0.9f; verts[19] = 0.4f;
    verts[20] = 0.6f; verts[21] = 0.4f;
    uint16_t *idx = (uint16_t *)(storage + 0x9000);
    idx[0] = 0; idx[1] = 1; idx[2] = 2;
    idx[3] = 3; idx[4] = 4; idx[5] = 5; idx[6] = 6;
    idx[7] = UINT16_MAX; idx[8] = 7; idx[9] = 8; idx[10] = 9; idx[11] = 10;

    NVNcommandBuffer cb;
    CHECK(NVNF(nvnCommandBufferInitialize)(&cb, &dev) == 1, "command buffer initializes");
    NVNF(nvnCommandBufferAddCommandMemory)(&cb, &pool, 0x10000, 0x10000);
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    const NVNtexture *color[1] = {&tex};
    NVNF(nvnCommandBufferSetRenderTargets)(&cb, 1, color, NULL, NULL, NULL);
    float blue[4] = {0, 0, 1, 1};
    NVNF(nvnCommandBufferClearColor)(&cb, 0, blue, 0xf);
    NVNF(nvnCommandBufferBindProgram)(&cb, &prog, 3);
    NVNvertexAttribState va;
    NVNF(nvnVertexAttribStateSetDefaults)(&va);
    NVNF(nvnVertexAttribStateSetFormat)(&va, NVN_FORMAT_RG32F, 0);
    NVNF(nvnVertexAttribStateSetStreamIndex)(&va, 0);
    NVNF(nvnCommandBufferBindVertexAttribState)(&cb, 1, &va);
    NVNvertexStreamState vs;
    NVNF(nvnVertexStreamStateSetDefaults)(&vs);
    NVNF(nvnVertexStreamStateSetStride)(&vs, 8);
    NVNF(nvnVertexStreamStateSetDivisor)(&vs, 0);
    NVNF(nvnCommandBufferBindVertexStreamState)(&cb, 1, &vs);
    NVNF(nvnCommandBufferBindVertexBuffer)(&cb, 0, (NVNbufferAddress)(uintptr_t)(storage + 0x8000), 88);
    NVNF(nvnCommandBufferDrawElements)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 3, (NVNbufferAddress)(uintptr_t)idx);
    NVNF(nvnCommandBufferSetPrimitiveRestart)(&cb, 1, UINT16_MAX);
    NVNF(nvnCommandBufferDrawElements)(&cb, NVN_DRAW_PRIMITIVE_QUADS, NVN_INDEX_TYPE_UNSIGNED_SHORT, 9, (NVNbufferAddress)(uintptr_t)(idx + 3));
    uint32_t *ind = (uint32_t *)(storage + 0xa000);
    ind[0] = 4; ind[1] = 1; ind[2] = 3; ind[3] = 0; ind[4] = 0;
    NVNF(nvnCommandBufferClearColor)(&cb, 0, blue, 0xf);
    NVNF(nvnCommandBufferDrawElementsIndirect)(&cb, NVN_DRAW_PRIMITIVE_QUADS,
        NVN_INDEX_TYPE_UNSIGNED_SHORT, (NVNbufferAddress)(uintptr_t)idx, (NVNbufferAddress)(uintptr_t)ind);
    // Primitive expansion must retain the NVN base-vertex offset and widen
    // uint8 indices correctly. The source indices address vertices 0..3;
    // adding baseVertex 3 selects the existing left-hand quad at 3..6.
    NVNF(nvnCommandBufferClearColor)(&cb, 0, blue, 0xf);
    uint8_t *idx8 = storage + 0x9100;
    idx8[0] = 0; idx8[1] = 1; idx8[2] = 2; idx8[3] = 3;
    NVNF(nvnCommandBufferSetPrimitiveRestart)(&cb, 0, 0xff);
    NVNF(nvnCommandBufferDrawElementsBaseVertex)(&cb, NVN_DRAW_PRIMITIVE_QUADS,
        NVN_INDEX_TYPE_UNSIGNED_BYTE, 4, (NVNbufferAddress)(uintptr_t)idx8, 3);
    NVNcounterData *counter = (NVNcounterData *)(storage + 0xa100);
    counter[0] = (NVNcounterData){17, 0};
    counter[1] = (NVNcounterData){1, 0};
    // A timestamp overwrites an earlier samples-passed report at this address.
    NVNF(nvnCommandBufferReportCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED,
        (NVNbufferAddress)(uintptr_t)counter);
    NVNF(nvnCommandBufferReportCounter)(&cb, NVN_COUNTER_TYPE_TIMESTAMP_TOP,
        (NVNbufferAddress)(uintptr_t)counter);
    NVNF(nvnCommandBufferSetRenderEnableConditional)(&cb,
        NVN_CONDITIONAL_RENDER_MODE_RENDER_IF_EQUAL, (NVNbufferAddress)(uintptr_t)counter);
    float green[4] = {0, 1, 0, 1};
    NVNF(nvnCommandBufferClearColor)(&cb, 0, green, 0xf);
    NVNF(nvnCommandBufferDrawElementsBaseVertex)(&cb, NVN_DRAW_PRIMITIVE_QUADS,
        NVN_INDEX_TYPE_UNSIGNED_BYTE, 4, (NVNbufferAddress)(uintptr_t)idx8, 3);
    // A known-false NOT_EQUAL condition must suppress clears too.
    NVNcounterData equal_counters[2] = {{9, 0}, {9, 0}};
    NVNF(nvnCommandBufferUpdateUniformBuffer)(&cb,
        (NVNbufferAddress)(uintptr_t)(storage + 0xa200), sizeof equal_counters,
        0, sizeof equal_counters, equal_counters);
    NVNF(nvnCommandBufferSetRenderEnableConditional)(&cb,
        NVN_CONDITIONAL_RENDER_MODE_RENDER_IF_NOT_EQUAL, (NVNbufferAddress)(uintptr_t)(storage + 0xa200));
    NVNF(nvnCommandBufferClearColor)(&cb, 0, green, 0xf);
    NVNF(nvnCommandBufferSetRenderEnable)(&cb, 1);
    NVNcommandHandle h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &h);
    NVNF(nvnQueueFinish)(&q);

    uint8_t px[64 * 64 * 4];
    NVNcopyRegion all = {0, 0, 0, 64, 64, 1};
    mtl_read_texels((const tex_t *)&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    const uint8_t *corner = px;
    const uint8_t *mid = px + (32 * 64 + 32) * 4;
    CHECK(corner[2] > 200 && corner[0] < 40, "clear reached the target corner: %u %u %u", corner[0], corner[1], corner[2]);
    CHECK(mid[2] > 200 && mid[0] < 40, "the first-index draw left unrelated geometry untouched: %u %u %u", mid[0], mid[1], mid[2]);
    const uint8_t *indirect_quad = px + (32 * 64 + 8) * 4;
    CHECK(indirect_quad[0] > 200 && indirect_quad[1] < 40 && indirect_quad[2] < 40,
          "indexed indirect draw applied firstIndex and expanded its quad: %u %u %u",
          indirect_quad[0], indirect_quad[1], indirect_quad[2]);
    const uint8_t *base_vertex_quad = px + (32 * 64 + 8) * 4;
    const uint8_t *base_vertex_unaffected = px + (32 * 64 + 56) * 4;
    CHECK(base_vertex_quad[0] > 200 && base_vertex_quad[2] < 40 &&
          base_vertex_unaffected[2] > 200 && base_vertex_unaffected[0] < 40,
          "expanded uint8 quad preserves baseVertex=3 and leaves unrelated geometry clear: left %u %u %u right %u %u %u",
          base_vertex_quad[0], base_vertex_quad[1], base_vertex_quad[2],
          base_vertex_unaffected[0], base_vertex_unaffected[1], base_vertex_unaffected[2]);
    CHECK(counter[0].counter == 0 && counter[0].timestamp != 0,
          "timestamp-top report writes zero to the counter field and a guest-clock timestamp");
    CHECK(base_vertex_quad[0] > 200 && base_vertex_quad[1] < 40 && base_vertex_quad[2] < 40,
          "false equal and not-equal render conditions suppress draws and clears: left %u %u %u",
          base_vertex_quad[0], base_vertex_quad[1], base_vertex_quad[2]);
    // Sample reports accumulate across submissions until reset. The same
    // triangle and render state should contribute the same sample count twice.
    NVNcounterData *samples = (NVNcounterData *)(storage + 0xa300);
    samples[0] = (NVNcounterData){UINT64_MAX, 0};
    samples[1] = (NVNcounterData){UINT64_MAX, 0};
    samples[2] = (NVNcounterData){UINT64_MAX, 0};
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferResetCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    NVNF(nvnCommandBufferDrawElements)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES,
        NVN_INDEX_TYPE_UNSIGNED_SHORT, 3, (NVNbufferAddress)(uintptr_t)idx);
    NVNF(nvnCommandBufferReportCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED,
        (NVNbufferAddress)(uintptr_t)&samples[0]);
    h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &h);
    NVNF(nvnQueueFinish)(&q);

    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferDrawElements)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES,
        NVN_INDEX_TYPE_UNSIGNED_SHORT, 3, (NVNbufferAddress)(uintptr_t)idx);
    NVNF(nvnCommandBufferReportCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED,
        (NVNbufferAddress)(uintptr_t)&samples[1]);
    NVNF(nvnCommandBufferResetCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    NVNF(nvnCommandBufferReportCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED,
        (NVNbufferAddress)(uintptr_t)&samples[2]);
    h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &h);
    NVNF(nvnQueueFinish)(&q);
    CHECK(samples[0].counter > 0 && samples[0].counter != UINT64_MAX &&
          samples[1].counter == 2 * samples[0].counter && samples[2].counter == 0,
          "samples-passed reports accumulate across submissions and reset: %llu %llu %llu",
          (unsigned long long)samples[0].counter, (unsigned long long)samples[1].counter,
          (unsigned long long)samples[2].counter);
    // A condition in the same submission must see the just-reported count.
    samples[3] = (NVNcounterData){0, 0};
    samples[4] = (NVNcounterData){0, 0};
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferClearColor)(&cb, 0, blue, 0xf);
    NVNF(nvnCommandBufferResetCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    NVNF(nvnCommandBufferDrawElements)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES,
        NVN_INDEX_TYPE_UNSIGNED_SHORT, 3, (NVNbufferAddress)(uintptr_t)idx);
    NVNF(nvnCommandBufferReportCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED,
        (NVNbufferAddress)(uintptr_t)&samples[3]);
    NVNF(nvnCommandBufferSetRenderEnableConditional)(&cb,
        NVN_CONDITIONAL_RENDER_MODE_RENDER_IF_EQUAL, (NVNbufferAddress)(uintptr_t)&samples[3]);
    NVNF(nvnCommandBufferClearColor)(&cb, 0, green, 0xf);
    NVNF(nvnCommandBufferSetRenderEnable)(&cb, 1);
    h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &h);
    NVNF(nvnQueueFinish)(&q);
    mtl_read_texels((const tex_t *)&tex, 0, 0, &all, px, 64 * 4, 64 * 4);
    CHECK(samples[3].counter > 0 && px[2] > 200 && px[1] < 40,
          "conditional clear sees a preceding samples-passed report: %llu, corner %u %u %u",
          (unsigned long long)samples[3].counter, px[0], px[1], px[2]);
    // Each NVN queue owns its running counter.
    NVNqueue q2;
    static uint8_t qmem2[1 << 20] __attribute__((aligned(4096)));
    NVNF(nvnQueueBuilderSetQueueMemory)(&qb, qmem2, qsz);
    CHECK(NVNF(nvnQueueInitialize)(&q2, &qb) == 1, "second queue initializes");
    samples[5] = (NVNcounterData){UINT64_MAX, 0};
    samples[6] = (NVNcounterData){UINT64_MAX, 0};
    samples[7] = (NVNcounterData){UINT64_MAX, 0};
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferDrawElements)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES,
        NVN_INDEX_TYPE_UNSIGNED_SHORT, 3, (NVNbufferAddress)(uintptr_t)idx);
    NVNF(nvnCommandBufferReportCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED,
        (NVNbufferAddress)(uintptr_t)&samples[7]);
    NVNF(nvnCommandBufferResetCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    NVNF(nvnCommandBufferReportCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED,
        (NVNbufferAddress)(uintptr_t)&samples[5]);
    h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q2, 1, &h);
    NVNF(nvnQueueFinish)(&q2);
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferReportCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED,
        (NVNbufferAddress)(uintptr_t)&samples[6]);
    h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &h);
    NVNF(nvnQueueFinish)(&q);
    CHECK(samples[7].counter == samples[3].counter && samples[5].counter == 0 &&
          samples[6].counter == samples[3].counter,
          "sample counters start before reset and remain independent across queues: %llu %llu %llu",
          (unsigned long long)samples[7].counter, (unsigned long long)samples[5].counter,
          (unsigned long long)samples[6].counter);
    NVNF(nvnQueueFinalize)(&q2);

    // The scissor excludes the triangle, so the precise query must report zero.
    samples[8] = (NVNcounterData){UINT64_MAX, 0};
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferSetScissor)(&cb, 0, 0, 1, 1);
    NVNF(nvnCommandBufferResetCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    NVNF(nvnCommandBufferDrawElements)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES,
        NVN_INDEX_TYPE_UNSIGNED_SHORT, 3, (NVNbufferAddress)(uintptr_t)idx);
    NVNF(nvnCommandBufferReportCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED,
        (NVNbufferAddress)(uintptr_t)&samples[8]);
    h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &h);
    NVNF(nvnQueueFinish)(&q);
    CHECK(samples[8].counter == 0, "scissored-out triangle contributes zero samples: %llu",
          (unsigned long long)samples[8].counter);
    // Count only fragments that pass the depth test, including when a depth
    // clear splits the interval into different Vulkan render passes.
    NVNtextureBuilder depth_builder;
    NVNtexture depth_tex;
    NVNF(nvnTextureBuilderSetDefaults)(&depth_builder);
    NVNF(nvnTextureBuilderSetDevice)(&depth_builder, &dev);
    NVNF(nvnTextureBuilderSetTarget)(&depth_builder, NVN_TEXTURE_TARGET_2D);
    NVNF(nvnTextureBuilderSetSize2D)(&depth_builder, 64, 64);
    NVNF(nvnTextureBuilderSetFormat)(&depth_builder, NVN_FORMAT_DEPTH32F);
    NVNF(nvnTextureBuilderSetFlags)(&depth_builder, NVN_TEXTURE_FLAGS_LINEAR);
    NVNF(nvnTextureBuilderSetStorage)(&depth_builder, &pool, 0x30000);
    CHECK(NVNF(nvnTextureInitialize)(&depth_tex, &depth_builder) == 1, "query depth target initializes");
    NVNdepthStencilState query_depth;
    NVNF(nvnDepthStencilStateSetDefaults)(&query_depth);
    NVNF(nvnDepthStencilStateSetDepthTestEnable)(&query_depth, 1);
    NVNF(nvnDepthStencilStateSetDepthWriteEnable)(&query_depth, 0);
    NVNF(nvnDepthStencilStateSetDepthFunc)(&query_depth, NVN_DEPTH_FUNC_LESS);
    samples[9] = (NVNcounterData){UINT64_MAX, 0};
    samples[10] = (NVNcounterData){UINT64_MAX, 0};
    NVNF(nvnCommandBufferBeginRecording)(&cb);
    NVNF(nvnCommandBufferSetRenderTargets)(&cb, 1, color, NULL, &depth_tex, NULL);
    NVNF(nvnCommandBufferSetScissor)(&cb, 0, 0, 64, 64);
    NVNF(nvnCommandBufferBindDepthStencilState)(&cb, &query_depth);
    NVNF(nvnCommandBufferClearDepthStencil)(&cb, 0.0f, 1, 0, 0);
    NVNF(nvnCommandBufferResetCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    NVNF(nvnCommandBufferDrawElements)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES,
        NVN_INDEX_TYPE_UNSIGNED_SHORT, 3, (NVNbufferAddress)(uintptr_t)idx);
    NVNF(nvnCommandBufferReportCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED,
        (NVNbufferAddress)(uintptr_t)&samples[9]);
    NVNF(nvnCommandBufferClearDepthStencil)(&cb, 1.0f, 1, 0, 0);
    NVNF(nvnCommandBufferDrawElements)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES,
        NVN_INDEX_TYPE_UNSIGNED_SHORT, 3, (NVNbufferAddress)(uintptr_t)idx);
    NVNF(nvnCommandBufferReportCounter)(&cb, NVN_COUNTER_TYPE_SAMPLES_PASSED,
        (NVNbufferAddress)(uintptr_t)&samples[10]);
    h = NVNF(nvnCommandBufferEndRecording)(&cb);
    NVNF(nvnQueueSubmitCommands)(&q, 1, &h);
    NVNF(nvnQueueFinish)(&q);
    CHECK(samples[9].counter == 0 && samples[10].counter == samples[3].counter,
          "depth-rejected and depth-passing draws report expected samples: %llu %llu",
          (unsigned long long)samples[9].counter, (unsigned long long)samples[10].counter);
    printf("\n%s (%d failure%s)\n", g_fail ? "NVN INDEXED DRAW TEST FAILED" : "NVN INDEXED DRAW TEST PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
