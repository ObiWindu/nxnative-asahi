// SPIR-V shader-cache loader and descriptor reflection.
//
// dmsh_build.py already produces the only shader form this port needs: real
// Vulkan SPIR-V translated from the game's NVN shaders by dmsh_xlate. This file
// reads the module, walks its binding decorations to build the Vulkan
// descriptor set layout, and joins each binding with the replay reflection JSON
// (which names the NVN slot and kind the descriptor comes from).
#include "nvn_spv.h"
#include "nvn_json.h"
#include "../../../dm/gfx/nvn/dmsh_chain.h"
#include "../../../dm/gfx/nvn/dmsh_abi.h"
#include "platform/linux/nx_platform.h"
#include "romfs_image.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- SPIR-V constants (only the ones used here) ----
enum {
    SPV_OP_ENTRY_POINT = 15, SPV_OP_TYPE_IMAGE = 25, SPV_OP_TYPE_SAMPLER = 26,
    SPV_OP_TYPE_SAMPLED_IMAGE = 27, SPV_OP_TYPE_ARRAY = 28, SPV_OP_TYPE_RUNTIME_ARRAY = 29,
    SPV_OP_TYPE_STRUCT = 30, SPV_OP_TYPE_POINTER = 32, SPV_OP_CONSTANT = 43,
    SPV_OP_NAME = 5, SPV_OP_VARIABLE = 59, SPV_OP_DECORATE = 71,
    SPV_DEC_BLOCK = 2, SPV_DEC_BUFFER_BLOCK = 3, SPV_DEC_BINDING = 33, SPV_DEC_DESCRIPTOR_SET = 34,
    SPV_STORAGE_UNIFORM_CONSTANT = 0, SPV_STORAGE_UNIFORM = 2, SPV_STORAGE_PUSH_CONSTANT = 9,
    SPV_STORAGE_STORAGE_BUFFER = 12
};

typedef struct {
    int kind;
    uint32_t elem;
    uint32_t count;
    uint32_t sampled, dim, arrayed;
    int block;
} spv_type;

typedef struct {
    uint32_t *words; size_t n;
    uint32_t bound;
    uint32_t *type_of;      // type id -> kind (0 unknown)
    spv_type *types;
    int32_t *binding, *set, *location;
    uint8_t *block;          // struct id is a Block (1) / BufferBlock (2)
    int32_t *array_len;      // array type id -> length type id
} spv_mod;

static void spv_free(spv_mod *m);

// The translator can declare Float64 and fragment interlock in every module.
// A capability is needed only if its corresponding types or instructions are
// present. Preserve it whenever the module actually uses the feature.
static void spv_drop_unused_capabilities(uint32_t *words, size_t *count) {
    enum {
        OP_EXTENSION = 10, OP_EXECUTION_MODE = 16, OP_CAPABILITY = 17,
        OP_TYPE_FLOAT = 22, OP_EXECUTION_MODE_ID = 331,
        OP_BEGIN_INTERLOCK = 5364, OP_END_INTERLOCK = 5365,
        CAP_FLOAT64 = 10, CAP_SAMPLE_INTERLOCK = 5363,
        CAP_RATE_INTERLOCK = 5372, CAP_PIXEL_INTERLOCK = 5378,
        FIRST_INTERLOCK_MODE = 5366, LAST_INTERLOCK_MODE = 5371
    };
    int uses_float64 = 0, uses_interlock = 0;
    for (size_t i = 5; i < *count; ) {
        uint32_t wc = words[i] >> 16, op = words[i] & 0xffff;
        if (op == OP_TYPE_FLOAT && wc >= 3 && words[i + 2] == 64) uses_float64 = 1;
        if (op == OP_BEGIN_INTERLOCK || op == OP_END_INTERLOCK ||
            ((op == OP_EXECUTION_MODE || op == OP_EXECUTION_MODE_ID) && wc >= 3 &&
             words[i + 2] >= FIRST_INTERLOCK_MODE && words[i + 2] <= LAST_INTERLOCK_MODE))
            uses_interlock = 1;
        i += wc;
    }
    static const char interlock_name[] = "SPV_EXT_fragment_shader_interlock";
    size_t dst = 5;
    for (size_t i = 5; i < *count; ) {
        uint32_t wc = words[i] >> 16, op = words[i] & 0xffff;
        int drop = op == OP_CAPABILITY && wc >= 2 &&
            ((!uses_float64 && words[i + 1] == CAP_FLOAT64) ||
             (!uses_interlock && (words[i + 1] == CAP_SAMPLE_INTERLOCK ||
                                  words[i + 1] == CAP_RATE_INTERLOCK ||
                                  words[i + 1] == CAP_PIXEL_INTERLOCK)));
        if (op == OP_EXTENSION && !uses_interlock &&
            (wc - 1) * sizeof(uint32_t) >= sizeof interlock_name &&
            memcmp(&words[i + 1], interlock_name, sizeof interlock_name) == 0)
            drop = 1;
        if (!drop) {
            if (dst != i) memmove(&words[dst], &words[i], wc * sizeof *words);
            dst += wc;
        }
        i += wc;
    }
    *count = dst;
}

static int spv_id_valid(const spv_mod *m, uint32_t id) {
    return id > 0 && id < m->bound;
}

static int spv_parse(const uint32_t *w, size_t n, spv_mod *m) {
    memset(m, 0, sizeof *m);
    if (n < 5 || w[0] != 0x07230203u || (w[1] >> 16) != 0x0001u || w[4] != 0) return -1;
    m->words = (uint32_t *)w; m->n = n; m->bound = w[3];
    if (m->bound < 1 || m->bound > 200000) return -1;
    m->type_of = calloc(m->bound, sizeof *m->type_of);
    m->types = calloc(m->bound, sizeof *m->types);
    m->binding = malloc(m->bound * sizeof *m->binding);
    m->set = malloc(m->bound * sizeof *m->set);
    m->location = malloc(m->bound * sizeof *m->location);
    m->block = calloc(m->bound, 1);   // Block = 1, BufferBlock = 2
    m->array_len = malloc(m->bound * sizeof *m->array_len);
    if (!m->type_of || !m->types || !m->binding || !m->set || !m->location || !m->block || !m->array_len) {
        spv_free(m);
        return -1;
    }
    for (uint32_t i = 0; i < m->bound; i++) { m->binding[i] = -1; m->set[i] = -1; m->location[i] = -1; m->array_len[i] = -1; }
    size_t i = 5;
    while (i < n) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) { spv_free(m); return -1; }
        const uint32_t *o = w + i + 1;
        uint32_t nops = wc - 1;
        switch (op) {
        case SPV_OP_TYPE_IMAGE:
            if (nops >= 8) {
                if (!spv_id_valid(m, o[0])) { spv_free(m); return -1; }
                m->type_of[o[0]] = SPV_OP_TYPE_IMAGE; m->types[o[0]].sampled = o[6]; m->types[o[0]].dim = o[2]; m->types[o[0]].arrayed = o[4];
            } else { spv_free(m); return -1; }
            break;
        case SPV_OP_TYPE_SAMPLER:
            if (nops >= 1) {
                if (!spv_id_valid(m, o[0])) { spv_free(m); return -1; }
                m->type_of[o[0]] = SPV_OP_TYPE_SAMPLER;
            } else { spv_free(m); return -1; }
            break;
        case SPV_OP_TYPE_SAMPLED_IMAGE:
            if (nops >= 2) {
                if (!spv_id_valid(m, o[0]) || !spv_id_valid(m, o[1])) { spv_free(m); return -1; }
                m->type_of[o[0]] = SPV_OP_TYPE_SAMPLED_IMAGE; m->types[o[0]].elem = o[1];
            } else { spv_free(m); return -1; }
            break;
        case SPV_OP_TYPE_ARRAY:
            if (nops >= 3) {
                if (!spv_id_valid(m, o[0]) || !spv_id_valid(m, o[1]) || !spv_id_valid(m, o[2])) { spv_free(m); return -1; }
                m->type_of[o[0]] = SPV_OP_TYPE_ARRAY; m->types[o[0]].elem = o[1]; m->array_len[o[0]] = (int32_t)o[2];
            } else { spv_free(m); return -1; }
            break;
        case SPV_OP_TYPE_RUNTIME_ARRAY:
            if (nops >= 2) {
                if (!spv_id_valid(m, o[0]) || !spv_id_valid(m, o[1])) { spv_free(m); return -1; }
                m->type_of[o[0]] = SPV_OP_TYPE_RUNTIME_ARRAY; m->types[o[0]].elem = o[1];
            } else { spv_free(m); return -1; }
            break;
        case SPV_OP_TYPE_STRUCT:
            if (nops >= 1) {
                if (!spv_id_valid(m, o[0])) { spv_free(m); return -1; }
                for (uint32_t j = 1; j < nops; j++) if (!spv_id_valid(m, o[j])) { spv_free(m); return -1; }
                m->type_of[o[0]] = SPV_OP_TYPE_STRUCT;
            } else { spv_free(m); return -1; }
            break;
        case SPV_OP_TYPE_POINTER:
            if (nops < 3 || !spv_id_valid(m, o[0]) || !spv_id_valid(m, o[2])) { spv_free(m); return -1; }
            break;
        case SPV_OP_CONSTANT:
            if (nops < 3 || !spv_id_valid(m, o[0]) || !spv_id_valid(m, o[1])) { spv_free(m); return -1; }
            break;
        case SPV_OP_VARIABLE:
            if (nops < 3 || !spv_id_valid(m, o[0]) || !spv_id_valid(m, o[1])) { spv_free(m); return -1; }
            break;
        case SPV_OP_DECORATE:
            if (nops >= 2) {
                uint32_t id = o[0], dec = o[1];
                if (!spv_id_valid(m, id)) { spv_free(m); return -1; }
                if (dec == SPV_DEC_BINDING && nops >= 3) m->binding[id] = (int32_t)o[2];
                else if (dec == SPV_DEC_DESCRIPTOR_SET && nops >= 3) m->set[id] = (int32_t)o[2];
                else if (dec == SPV_DEC_BLOCK) m->block[id] = 1;
                else if (dec == SPV_DEC_BUFFER_BLOCK) m->block[id] = 2;
                else if (dec == 30 && nops >= 3) m->location[id] = (int32_t)o[2];   // Location
            }
            break;
        default: break;
        }
        i += wc;
    }
    return 0;
}

static void spv_free(spv_mod *m) {
    free(m->type_of); free(m->types); free(m->binding); free(m->set); free(m->location); free(m->block); free(m->array_len);
    memset(m, 0, sizeof *m);
}

static uint32_t spv_const_value(const spv_mod *m, uint32_t type_id) {
    if (!spv_id_valid(m, type_id)) return 0;
    size_t i = 5;
    while (i + 3 < m->n) {
        uint32_t wc = m->words[i] >> 16, op = m->words[i] & 0xffff;
        if (!wc || i + wc > m->n) break;
        if (op == SPV_OP_CONSTANT && wc >= 4 && m->words[i + 2] == type_id) return m->words[i + 3];
        i += wc;
    }
    return 0;
}

// Resolve a pointee type into a Vulkan descriptor type and array length.
static VkDescriptorType spv_descriptor(const spv_mod *m, uint32_t type_id, uint32_t *count,
                                       int storage_class, VkImageViewType *view_type) {
    *count = 1;
    *view_type = VK_IMAGE_VIEW_TYPE_MAX_ENUM;
    for (int depth = 0; depth < 8 && type_id && type_id < m->bound; depth++) {
        uint32_t k = m->type_of[type_id];
        if (k == SPV_OP_TYPE_ARRAY || k == SPV_OP_TYPE_RUNTIME_ARRAY) {
            if (k == SPV_OP_TYPE_RUNTIME_ARRAY) *count = 0;
            else {
                uint32_t len = m->array_len[type_id] >= 0 ? spv_const_value(m, (uint32_t)m->array_len[type_id]) : 0;
                if (!len || (*count && *count > UINT32_MAX / len)) return VK_DESCRIPTOR_TYPE_MAX_ENUM;
                *count *= len;
            }
            type_id = m->types[type_id].elem;
            continue;
        }
        if (k == SPV_OP_TYPE_SAMPLER) return VK_DESCRIPTOR_TYPE_SAMPLER;
        if (k == SPV_OP_TYPE_IMAGE || k == SPV_OP_TYPE_SAMPLED_IMAGE) {
            uint32_t image = k == SPV_OP_TYPE_IMAGE ? type_id : m->types[type_id].elem;
            if (!spv_id_valid(m, image) || m->type_of[image] != SPV_OP_TYPE_IMAGE)
                return VK_DESCRIPTOR_TYPE_MAX_ENUM;
            const spv_type *t = &m->types[image];
            if (t->dim == 1)  // SPIR-V Dim2D
                *view_type = t->arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
            if (t->dim == 3)  // SPIR-V DimCube
                *view_type = t->arrayed ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
            if (t->dim == 5)
                return t->sampled == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
            if (k == SPV_OP_TYPE_SAMPLED_IMAGE) return VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            return t->sampled == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        }
        if (k == SPV_OP_TYPE_STRUCT) {
            if (storage_class == SPV_STORAGE_STORAGE_BUFFER) return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            if (storage_class == SPV_STORAGE_UNIFORM)
                return m->block[type_id] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        }
        return VK_DESCRIPTOR_TYPE_MAX_ENUM;
    }
    return VK_DESCRIPTOR_TYPE_MAX_ENUM;
}

// The module's OpName for a variable: route B names each descriptor variable
// after its MSL argument-buffer member ("vp_c4", "fp_t_tcb_8"), which is what
// pairs the SPIR-V binding with the JSON reflection (arg ids shift when the
// support buffer is not an argument member).
static void spv_var_name(const spv_mod *m, uint32_t id, char *out, size_t n) {
    out[0] = 0;
    size_t i = 5;
    while (i < m->n) {
        uint32_t wc = m->words[i] >> 16, op = m->words[i] & 0xffff;
        if (!wc || i + wc > m->n) break;
        if (op == SPV_OP_NAME && wc >= 3 && m->words[i + 1] == id) {
            const char *s = (const char *)&m->words[i + 2];
            size_t len = strnlen(s, (size_t)(wc - 2) * 4);
            if (len >= n) len = n - 1;
            memcpy(out, s, len); out[len] = 0;
            return;
        }
        i += wc;
    }
}

// Mark each descriptor variable the module samples with a depth reference
// (OpImageSampleDref* / OpImageDrefGather). The replay binds a compare-free
// sampler twin for every other binding: a guest sampler carries compare state
// for shadow sampling, but Vulkan would turn every regular sample through it
// into a comparison, which non-depth formats (a terrain height map sampled in
// the vertex shader) cannot legally do (VUID-vkCmdDraw-None-06479).
static void spv_mark_dref(const spv_mod *m, nvn_desc_bind *out, int n) {
    enum { OP_LOAD = 61, OP_SAMPLED_IMAGE = 86,
           OP_DREF_IMPLICIT = 89, OP_DREF_EXPLICIT = 90,
           OP_PROJ_DREF_IMPLICIT = 93, OP_PROJ_DREF_EXPLICIT = 94,
           OP_DREF_GATHER = 97 };
    int32_t *load_var = malloc(m->bound * sizeof *load_var);   // OpLoad result -> variable
    int32_t *samp_img = malloc(m->bound * sizeof *samp_img);   // OpSampledImage result -> image variable
    int32_t *samp_smp = malloc(m->bound * sizeof *samp_smp);   // OpSampledImage result -> sampler variable
    if (!load_var || !samp_img || !samp_smp) { free(load_var); free(samp_img); free(samp_smp); return; }
    for (uint32_t i = 0; i < m->bound; i++) load_var[i] = samp_img[i] = samp_smp[i] = -1;
    for (size_t i = 5; i < m->n; ) {
        uint32_t wc = m->words[i] >> 16, op = m->words[i] & 0xffff;
        if (!wc || i + wc > m->n) break;
        const uint32_t *o = m->words + i + 1;
        if (op == OP_LOAD && wc >= 4 && spv_id_valid(m, o[1])) load_var[o[1]] = (int32_t)o[2];
        else if (op == OP_SAMPLED_IMAGE && wc >= 5 && spv_id_valid(m, o[1])) {
            uint32_t img = o[2], smp = o[3];
            samp_img[o[1]] = spv_id_valid(m, img) && load_var[img] >= 0 ? load_var[img] : (int32_t)img;
            samp_smp[o[1]] = spv_id_valid(m, smp) && load_var[smp] >= 0 ? load_var[smp] : (int32_t)smp;
        }
        i += wc;
    }
    for (size_t i = 5; i < m->n; ) {
        uint32_t wc = m->words[i] >> 16, op = m->words[i] & 0xffff;
        if (!wc || i + wc > m->n) break;
        if ((op == OP_DREF_IMPLICIT || op == OP_DREF_EXPLICIT || op == OP_PROJ_DREF_IMPLICIT ||
             op == OP_PROJ_DREF_EXPLICIT || op == OP_DREF_GATHER) && wc >= 4) {
            uint32_t sampled = m->words[i + 3];
            if (spv_id_valid(m, sampled)) {
                // A combined image sampler reaches the Dref instruction as the
                // OpLoad of its variable, with no OpSampledImage between.
                int32_t img = samp_img[sampled] >= 0 ? samp_img[sampled] : load_var[sampled];
                int32_t smp = samp_smp[sampled] >= 0 ? samp_smp[sampled] : load_var[sampled];
                for (int k = 0; k < n; k++)
                    if (out[k].variable_id == (uint32_t)img || out[k].variable_id == (uint32_t)smp)
                        out[k].dref = 1;
            }
        }
        i += wc;
    }
    free(load_var); free(samp_img); free(samp_smp);
}

static int spv_reflect(const spv_mod *m, nvn_desc_bind *out, int max) {
    int n = 0;
    size_t i = 5;
    while (i < m->n) {
        uint32_t wc = m->words[i] >> 16, op = m->words[i] & 0xffff;
        if (!wc || i + wc > m->n) break;
        if (op == SPV_OP_VARIABLE && wc >= 4) {
            uint32_t type_id = m->words[i + 1], id = m->words[i + 2], sc = m->words[i + 3];
            if (!spv_id_valid(m, type_id) || !spv_id_valid(m, id)) return -1;
            int32_t binding = m->binding[id], set = m->set[id];
            if (binding >= 0 && (sc == SPV_STORAGE_UNIFORM_CONSTANT || sc == SPV_STORAGE_UNIFORM || sc == SPV_STORAGE_STORAGE_BUFFER)) {
                // type_id is a pointer: its pointee is the variable's type
                uint32_t pointee = (type_id < m->bound && m->type_of[type_id] == SPV_OP_TYPE_POINTER) ? 0 : 0;
                // The pointer's pointee is word 3 of OpTypePointer; index it from the instruction table.
                size_t j = 5;
                while (j < m->n) {
                    uint32_t w2 = m->words[j] >> 16, o2 = m->words[j] & 0xffff;
                    if (!w2 || j + w2 > m->n) break;
                    if (o2 == SPV_OP_TYPE_POINTER && w2 >= 4 && m->words[j + 1] == type_id) { pointee = m->words[j + 3]; break; }
                    j += w2;
                }
                uint32_t count = 1;
                VkImageViewType view_type;
                VkDescriptorType dt = spv_descriptor(m, pointee, &count, sc, &view_type);
                if (dt == VK_DESCRIPTOR_TYPE_MAX_ENUM || n >= max) return -1;
                uint32_t desc_set = set >= 0 ? (uint32_t)set : 0;
                for (int j = 0; j < n; j++)
                    if (out[j].binding == (uint32_t)binding && out[j].set == desc_set) return -1;
                out[n] = (nvn_desc_bind){
                    .binding = (uint32_t)binding, .set = desc_set, .variable_id = id, .type = dt,
                    .count = count, .refl = -1, .view_type = view_type,
                };
                spv_var_name(m, id, out[n].name, sizeof out[n].name);
                n++;
            }
        }
        i += wc;
    }
    spv_mark_dref(m, out, n);
    return n;
}

// Prove that a storage-buffer variable is only used as the base of access
// chains followed by loads. Any pointer escape, store, atomic, or instruction
// we cannot classify keeps the original writable declaration.
static int spv_buffer_load_only(const spv_mod *m, uint32_t variable, uint8_t *derived) {
    enum { OP_FUNCTION = 54, OP_FUNCTION_END = 56, OP_LOAD = 61,
           OP_ACCESS_CHAIN = 65, OP_IN_BOUNDS_ACCESS_CHAIN = 66 };
    memset(derived, 0, m->bound);
    derived[variable] = 1;
    int changed;
    do {
        changed = 0;
        for (size_t i = 5; i < m->n; ) {
            uint32_t wc = m->words[i] >> 16, op = m->words[i] & 0xffff;
            if ((op == OP_ACCESS_CHAIN || op == OP_IN_BOUNDS_ACCESS_CHAIN) && wc >= 4) {
                uint32_t result = m->words[i + 2], base = m->words[i + 3];
                if (!spv_id_valid(m, result) || !spv_id_valid(m, base)) return 0;
                if (derived[base] && !derived[result]) { derived[result] = 1; changed = 1; }
            }
            i += wc;
        }
    } while (changed);
    int in_function = 0;
    for (size_t i = 5; i < m->n; ) {
        uint32_t wc = m->words[i] >> 16, op = m->words[i] & 0xffff;
        if (op == OP_FUNCTION) in_function = 1;
        if (in_function) for (uint32_t j = 1; j < wc; j++) {
            uint32_t word = m->words[i + j];
            if (word >= m->bound || !derived[word]) continue;
            if ((op == OP_ACCESS_CHAIN || op == OP_IN_BOUNDS_ACCESS_CHAIN) && (j == 2 || j == 3)) continue;
            if (op == OP_LOAD && j == 3 && wc >= 4 && spv_id_valid(m, m->words[i + 1]) &&
                m->type_of[m->words[i + 1]] != SPV_OP_TYPE_POINTER) continue;
            return 0;
        }
        if (op == OP_FUNCTION_END) in_function = 0;
        i += wc;
    }
    return 1;
}

static int spv_add_readonly_buffer_decorations(nvn_shader *shader, const uint32_t *ids, size_t count) {
    if (!count) return 0;
    if (count > (SIZE_MAX / sizeof(uint32_t) - shader->spv_words) / 3) return -1;
    size_t pos = 5;
    while (pos < shader->spv_words) {
        uint32_t op = shader->spv[pos] & 0xffff;
        if (op >= 19 && op <= 39) break; // first type declaration, after annotations
        pos += shader->spv[pos] >> 16;
    }
    if (pos == shader->spv_words) return -1;
    uint32_t *words = realloc(shader->spv, (shader->spv_words + 3 * count) * sizeof *words);
    if (!words) return -1;
    shader->spv = words;
    memmove(words + pos + 3 * count, words + pos, (shader->spv_words - pos) * sizeof *words);
    for (size_t i = 0; i < count; i++) {
        words[pos++] = (3u << 16) | SPV_OP_DECORATE;
        words[pos++] = ids[i];
        words[pos++] = 24; // NonWritable
    }
    shader->spv_words += 3 * count;
    return 0;
}

// The module's own entry point name (SPIR-V OpEntryPoint), which is what
// vkCreateShaderModule/pipeline needs. The JSON's "entry" is the Metal name
// (main0) and must not be used here.
static void spv_entry_name(const spv_mod *m, char *out, size_t n) {
    out[0] = 0;
    size_t i = 5;
    while (i < m->n) {
        uint32_t wc = m->words[i] >> 16, op = m->words[i] & 0xffff;
        if (!wc || i + wc > m->n) break;
        if (op == SPV_OP_ENTRY_POINT && wc >= 4) {
            const char *name = (const char *)&m->words[i + 3];
            size_t max = (size_t)(wc - 3) * 4;
            size_t len = strnlen(name, max);
            if (len && len < n) { memcpy(out, name, len); out[len] = 0; return; }
        }
        i += wc;
    }
}

static int spv_push_size(const spv_mod *m) {
    size_t i = 5;
    while (i < m->n) {
        uint32_t wc = m->words[i] >> 16, op = m->words[i] & 0xffff;
        if (!wc || i + wc > m->n) break;
        if (op == SPV_OP_VARIABLE && wc >= 4 && m->words[i + 3] == SPV_STORAGE_PUSH_CONSTANT) {
            uint32_t type_id = m->words[i + 1];
            size_t j = 5;
            while (j < m->n) {
                uint32_t w2 = m->words[j] >> 16, o2 = m->words[j] & 0xffff;
                if (!w2 || j + w2 > m->n) break;
                if (o2 == SPV_OP_TYPE_POINTER && w2 >= 4 && m->words[j + 1] == type_id) {
                    uint32_t pointee = m->words[j + 3];
                    // The translated NVN shaders reserve one 256-byte block.
                    (void)pointee;
                    return 256;
                }
                j += w2;
            }
        }
        i += wc;
    }
    return 0;
}

void nvn_shader_key_hex(const uint8_t key[8], char out[17]) {
    for (int i = 0; i < 8; i++) snprintf(out + 2 * i, 3, "%02x", key[i]);
}

// Keep the index open while loading a library. A new path replaces it, and
// each returned blob is private because replay rewrites the SPIR-V in place.
static uint8_t *read_image_file(const char *path, const char *name, size_t *size) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static romfs_img *image;
    static char *image_path;
    uint8_t *bytes = NULL;
    pthread_mutex_lock(&lock);
    if (!image_path || strcmp(image_path, path)) {
        romfs_image_close(image);
        free(image_path);
        image = romfs_image_open(path);
        image_path = image ? strdup(path) : NULL;
    }
    const img_ent *entry = image ? romfs_image_find_child(image, &image->e[0], name, strlen(name)) : NULL;
    if (entry && entry->type && entry->b && entry->b <= SIZE_MAX) {
        size_t length = (size_t)entry->b;
        bytes = malloc(length);
        if (bytes && !romfs_image_read(image->fd, bytes, length, (off_t)entry->a)) {
            free(bytes);
            bytes = NULL;
        }
        if (bytes) *size = length;
    }
    pthread_mutex_unlock(&lock);
    return bytes;
}

static uint8_t *read_file(const char *dir, const char *name, size_t *n) {
    size_t dir_len = strlen(dir);
    if (dir_len >= 4 && !strcmp(dir + dir_len - 4, ".img"))
        return read_image_file(dir, name, n);
    char path[1200];
    int written = snprintf(path, sizeof path, "%s/%s", dir, name);
    if (written < 0 || (size_t)written >= sizeof path) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint8_t *p = malloc((size_t)sz);
    if (!p) { fclose(f); return NULL; }
    if (fread(p, 1, (size_t)sz, f) != (size_t)sz) { free(p); fclose(f); return NULL; }
    fclose(f);
    *n = (size_t)sz;
    return p;
}

typedef struct {
    uint64_t key;
    uint32_t cb_bytes[16];
    uint32_t s_ro_mask;
} cb_ext_ent;

static pthread_mutex_t g_cb_ext_mu = PTHREAD_MUTEX_INITIALIZER;
static cb_ext_ent *g_cb_ext;
static size_t g_cb_ext_cap;
static char *g_cb_ext_dir;

static uint8_t *read_disk_file(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint8_t *p = malloc((size_t)sz + 1);
    if (!p) { fclose(f); return NULL; }
    if (fread(p, 1, (size_t)sz, f) != (size_t)sz) { free(p); fclose(f); return NULL; }
    fclose(f);
    p[sz] = 0;
    *n = (size_t)sz;
    return p;
}

static uint32_t cb_ext_hash(uint64_t key) {
    key ^= key >> 33;
    key *= 0xff51afd7ed558ccdull;
    key ^= key >> 33;
    return (uint32_t)key;
}

static int parse_inputs_tsv(const char *dir, char *game_id, size_t game_sz, char *inputs, size_t in_sz) {
    game_id[0] = inputs[0] = 0;
    size_t n = 0;
    uint8_t *buf = read_file(dir, "inputs.tsv", &n);
    if (!buf) return 0;
    const char *p = (const char *)buf, *end = p + n;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t len = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (len > 5 && !strncmp(p, "game\t", 5)) {
            size_t vlen = len - 5;
            if (vlen >= game_sz) vlen = game_sz - 1;
            memcpy(game_id, p + 5, vlen); game_id[vlen] = 0;
        } else if (len > 7 && !strncmp(p, "inputs\t", 7)) {
            size_t vlen = len - 7;
            if (vlen >= in_sz) vlen = in_sz - 1;
            memcpy(inputs, p + 7, vlen); inputs[vlen] = 0;
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(buf);
    return inputs[0] != 0;
}

static int cb_ext_header_matches(const char *line, size_t len, const char *dir, const char *inputs_hex) {
    char chain_tok[64];
    int cl = snprintf(chain_tok, sizeof chain_tok, "# chain b-%s ", DMSH_CHAIN);
    int chain_ok = (cl > 0 && len >= (size_t)cl && strncmp(line, chain_tok, (size_t)cl) == 0);
    // Also accept a cb_extent.tsv whose chain matches the explicitly loaded cache's
    // own b-<hex> basename (e.g. NX_NVN_SHADER_CACHE=.../b-<hex>.img) when inputs match.
    if (!chain_ok && dir && *dir && inputs_hex && inputs_hex[0]) {
        const char *base = strrchr(dir, '/');
        base = base ? base + 1 : dir;
        if (strncmp(base, "b-", 2) == 0) {
            size_t blen = strlen(base);
            if (blen > 4 && strcmp(base + blen - 4, ".img") == 0) blen -= 4;
            if (blen > 2 && blen < 48) {
                cl = snprintf(chain_tok, sizeof chain_tok, "# chain %.*s ", (int)blen, base);
                chain_ok = (cl > 0 && len >= (size_t)cl && strncmp(line, chain_tok, (size_t)cl) == 0);
            }
        }
    }
    if (!chain_ok) return 0;
    if (!inputs_hex[0]) return 1;
    char in_tok[96];
    int il = snprintf(in_tok, sizeof in_tok, "inputs %s", inputs_hex);
    const char *found = strstr(line, in_tok);
    if (!found || found >= line + len) return 0;
    char next = found[il];
    return next == ' ' || next == '\t' || next == '\r' || next == '\n' || next == 0;
}

static void strip_component(char *path) {
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') path[--len] = 0;
    char *slash = strrchr(path, '/');
    if (slash && slash > path) *slash = 0;
    else path[0] = 0;
}

static uint8_t *locate_cb_extent(const char *dir, size_t *out_n) {
    const char *env = getenv("NX_NVN_CB_EXTENT");
    if (!env || !*env) env = getenv("DM_NVN_CB_EXTENT");
    if (env && *env) return read_disk_file(env, out_n);

    uint8_t *blob = read_file(dir, "cb_extent.tsv", out_n);
    if (blob) return blob;

    char game_id[64], inputs_hex[64];
    parse_inputs_tsv(dir, game_id, sizeof game_id, inputs_hex, sizeof inputs_hex);

    char cur[1200], cand[1400];
    snprintf(cur, sizeof cur, "%s", dir);
    for (int up = 1; up <= 3; up++) {
        strip_component(cur);
        if (!cur[0]) break;
        snprintf(cand, sizeof cand, "%s/cb_extent.tsv", cur);
        if ((blob = read_disk_file(cand, out_n))) return blob;
        if (game_id[0]) {
            snprintf(cand, sizeof cand, "%s/profile/%s/cb_extent.tsv", cur, game_id);
            if ((blob = read_disk_file(cand, out_n))) return blob;
        }
    }
    const char *shmap = getenv("DM_NVN_SHMAP");
    if (shmap && *shmap) {
        snprintf(cur, sizeof cur, "%s", shmap);
        strip_component(cur);
        if (cur[0]) {
            snprintf(cand, sizeof cand, "%s/cb_extent.tsv", cur);
            if ((blob = read_disk_file(cand, out_n))) return blob;
        }
    }
    return NULL;
}

static void cb_ext_load(const char *dir) {
    free(g_cb_ext); g_cb_ext = NULL; g_cb_ext_cap = 0;
    size_t n = 0;
    uint8_t *blob = locate_cb_extent(dir, &n);
    if (!blob) return;

    char game_id[64], inputs_hex[64];
    parse_inputs_tsv(dir, game_id, sizeof game_id, inputs_hex, sizeof inputs_hex);
    const char *p = (const char *)blob, *end = p + n;
    const char *nl = memchr(p, '\n', n);
    size_t hlen = nl ? (size_t)(nl - p) : n;
    if (!cb_ext_header_matches(p, hlen, dir, inputs_hex)) {
        free(blob);
        return;
    }

    size_t lines = 0;
    for (size_t i = 0; i < n; i++) if (blob[i] == '\n') lines++;
    size_t cap = 64;
    while (cap < lines * 2 + 16) cap *= 2;
    cb_ext_ent *tab = calloc(cap, sizeof *tab);
    if (!tab) { free(blob); return; }

    p = nl ? nl + 1 : end;
    while (p < end) {
        nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        if (p < le && *p != '#') {
            const char *tabc = memchr(p, '\t', (size_t)(le - p));
            if (tabc && tabc > p) {
                char hex[20];
                size_t kl = (size_t)(tabc - p);
                if (kl < sizeof hex) {
                    memcpy(hex, p, kl); hex[kl] = 0;
                    uint64_t key = strtoull(hex, NULL, 16);
                    if (key) {
                        cb_ext_ent ent = { .key = key };
                        const char *q = tabc + 1;
                        while (q < le) {
                            while (q < le && (*q == ' ' || *q == '\t' || *q == '\r')) q++;
                            if (q >= le) break;
                            if (*q == 's') {
                                q++;
                                char *nq = NULL;
                                long r = strtol(q, &nq, 10);
                                if (nq > q && r >= 0 && r < 32) ent.s_ro_mask |= 1u << (unsigned)r;
                                q = nq ? nq : le;
                            } else {
                                char *colon = NULL, *nq = NULL;
                                long r = strtol(q, &colon, 10);
                                if (colon && colon < le && *colon == ':') {
                                    long b = strtol(colon + 1, &nq, 10);
                                    if (nq > colon + 1 && r >= 0 && r < 16 && b > 0)
                                        ent.cb_bytes[r] = (uint32_t)b;
                                    q = nq ? nq : le;
                                } else {
                                    while (q < le && *q != ' ' && *q != '\t') q++;
                                }
                            }
                        }
                        uint32_t idx = cb_ext_hash(key) & (uint32_t)(cap - 1);
                        while (tab[idx].key && tab[idx].key != key) idx = (idx + 1) & (uint32_t)(cap - 1);
                        tab[idx] = ent;
                    }
                }
            }
        }
        p = nl ? nl + 1 : end;
    }
    free(blob);
    g_cb_ext = tab;
    g_cb_ext_cap = cap;
}

static const cb_ext_ent *cb_ext_lookup(const char *dir, const char *key_hex) {
    uint64_t key = strtoull(key_hex, NULL, 16);
    if (!key) return NULL;
    pthread_mutex_lock(&g_cb_ext_mu);
    if (!g_cb_ext_dir || strcmp(g_cb_ext_dir, dir) != 0) {
        free(g_cb_ext_dir);
        g_cb_ext_dir = strdup(dir);
        cb_ext_load(dir);
    }
    const cb_ext_ent *found = NULL;
    if (g_cb_ext && g_cb_ext_cap) {
        uint32_t mask = (uint32_t)(g_cb_ext_cap - 1);
        uint32_t idx = cb_ext_hash(key) & mask;
        while (g_cb_ext[idx].key) {
            if (g_cb_ext[idx].key == key) { found = &g_cb_ext[idx]; break; }
            idx = (idx + 1) & mask;
        }
    }
    pthread_mutex_unlock(&g_cb_ext_mu);
    return found;
}

static int shader_load_impl(const char *dir, const char *key, int geo, nvn_shader *out) {
    memset(out, 0, sizeof *out);
    snprintf(out->key, sizeof out->key, "%s", key);
    snprintf(out->entry, sizeof out->entry, "main");
    out->pos_attr = -1;
    if (!dir || !key) { snprintf(out->load_error, sizeof out->load_error, "no shader cache directory"); return -1; }
    char path[64], suffix[16] = "_b";
    size_t n = 0;
    uint8_t *spv = NULL;
    if (geo >= 0) {
        // A geometry shader has one SPIR-V module per input topology, named as
        // its JSON is (dmsh_build's geometry_finish).
        snprintf(suffix, sizeof suffix, "_bg%d", geo);
        snprintf(path, sizeof path, "%s%s.spv", key, suffix);
        spv = read_file(dir, path, &n);
    } else {
        snprintf(path, sizeof path, "%s_b.spv", key);
        spv = read_file(dir, path, &n);
        if (!spv) {
            snprintf(path, sizeof path, "%s.spv", key);
            spv = read_file(dir, path, &n);
        }
        if (!spv) {
            // A geometry shader's base variant is <key>_bg0; the JSON has the
            // same suffix. Draws pick the topology-specific variant later.
            snprintf(path, sizeof path, "%s_bg0.spv", key);
            spv = read_file(dir, path, &n);
            if (spv) snprintf(suffix, sizeof suffix, "%s", "_bg0");
        }
    }
    if (!spv || n < 20 || (n % 4)) {
        free(spv);
        snprintf(out->load_error, sizeof out->load_error, "%s%s.spv is missing in %s", key, suffix, dir);
        return -1;
    }
    out->spv = (uint32_t *)spv;
    out->spv_words = n / 4;
    spv_mod m;
    if (spv_parse(out->spv, out->spv_words, &m) != 0) {
        snprintf(out->load_error, sizeof out->load_error, "%s_b.spv is not SPIR-V", key);
        free(out->spv);
        out->spv = NULL;
        out->spv_words = 0;
        return -1;
    }
    out->ndesc = spv_reflect(&m, out->desc, (int)(sizeof out->desc / sizeof *out->desc));
    if (out->ndesc < 0) {
        snprintf(out->load_error, sizeof out->load_error, "%s%s.spv has unsupported or excessive descriptor bindings", key, suffix);
        spv_free(&m);
        free(out->spv);
        out->spv = NULL;
        out->spv_words = 0;
        return -1;
    }
    out->push_size = spv_push_size(&m);
    spv_entry_name(&m, out->entry, sizeof out->entry);
    uint32_t readonly_ids[64];
    size_t readonly_count = 0;
    uint8_t *derived = NULL;
    for (int i = 0; i < out->ndesc; i++) {
        nvn_desc_bind *desc = &out->desc[i];
        if (desc->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) continue;
        if (!derived) {
            derived = calloc(m.bound, 1);
            if (!derived) {
                snprintf(out->load_error, sizeof out->load_error, "cannot analyze storage-buffer access");
                spv_free(&m);
                free(out->spv); out->spv = NULL; out->spv_words = 0;
                return -1;
            }
        }
        int decorated = 0;
        for (size_t j = 5; j < m.n; j += m.words[j] >> 16) {
            uint32_t wc = m.words[j] >> 16;
            if ((m.words[j] & 0xffff) == SPV_OP_DECORATE && wc >= 3 &&
                m.words[j + 1] == desc->variable_id && m.words[j + 2] == 24) decorated = 1;
        }
        if (!decorated && spv_buffer_load_only(&m, desc->variable_id, derived))
            readonly_ids[readonly_count++] = desc->variable_id;
    }
    free(derived);
    spv_free(&m);
    spv_drop_unused_capabilities(out->spv, &out->spv_words);
    if (spv_add_readonly_buffer_decorations(out, readonly_ids, readonly_count) != 0) {
        snprintf(out->load_error, sizeof out->load_error, "cannot mark read-only storage buffers");
        free(out->spv); out->spv = NULL; out->spv_words = 0;
        return -1;
    }
    if (!out->entry[0]) snprintf(out->entry, sizeof out->entry, "main");

    snprintf(path, sizeof path, "%s%s.json", key, suffix);
    size_t jn = 0;
    uint8_t *jt = read_file(dir, path, &jn);
    if (jt) {
        nj_arena arena;
        nj_val *root = nj_parse((const char *)jt, jn, &arena);
        if (root) {
            snprintf(out->stage, sizeof out->stage, "%s", nj_str(nj_get(root, "stage"), ""));
            // The JSON "entry" is the Metal name (main0); the Vulkan entry point
            // is the SPIR-V OpEntryPoint read above and is not overwritten.
            const nj_val *c1 = nj_get(root, "c1");
            if (c1 && c1->type == NJ_STRING && c1->text) {
                size_t hn = strlen(c1->text);
                if (!(hn & 1) && hn / 2 <= 0xffff) {
                    out->c1_len = hn / 2;
                    out->c1 = malloc(out->c1_len ? out->c1_len : 1);
                    if (out->c1) for (size_t i = 0; i < out->c1_len; i++) {
                        char b[3] = {c1->text[2 * i], c1->text[2 * i + 1], 0};
                        out->c1[i] = (uint8_t)strtoul(b, NULL, 16);
                    }
                }
            }
            const nj_val *bs = nj_get(root, "bindings");
            if (bs && bs->type == NJ_ARRAY) {
                for (size_t i = 0; i < bs->count && out->nrb < (int)(sizeof out->rb / sizeof *out->rb); i++) {
                    const nj_val *b = nj_at(bs, i);
                    nvn_refl_bind *r = &out->rb[out->nrb];
                    memset(r, 0, sizeof *r);
                    r->arg_id = nj_int(nj_get(b, "arg_id"), -1);
                    snprintf(r->msl_name, sizeof r->msl_name, "%s", nj_str(nj_get(b, "msl_name"), ""));
                    snprintf(r->kind, sizeof r->kind, "%s", nj_str(nj_get(b, "kind"), "?"));
                    r->reg = nj_int(nj_get(b, "reg"), -1);
                    r->count = nj_int(nj_get(b, "count"), 0);
                    snprintf(r->msl_type, sizeof r->msl_type, "%s", nj_str(nj_get(b, "msl_type"), ""));
                    r->elem = nj_int(nj_get(b, "elem"), 0);
                    r->bank = nj_int(nj_get(b, "bank"), 0);
                    r->off = nj_int(nj_get(b, "off"), 0);
                    r->soff = nj_int(nj_get(b, "soff"), -1);
                    const nj_val *sr = nj_get(b, "sreg");
                    r->sreg = (sr && sr->type == NJ_STRING && !strcmp(nj_str(sr, ""), "c2")) ? 2 :
                              (sr && sr->type == NJ_STRING && !strcmp(nj_str(sr, ""), "id")) ? -2 : nj_int(sr, -1);
                    r->tbx = nj_int(nj_get(b, "tbx"), 0);
                    r->rw = nj_int(nj_get(b, "rw"), 1);  // older caches may omit write metadata
                    r->raw_id = nj_int(nj_get(b, "raw_id"), 0);
                    r->fixed = nj_int(nj_get(b, "fixed"), 0);
                    out->nrb++;
                }
            }
            const nj_val *vs = nj_get(root, "vertex_inputs");
            if (vs && vs->type == NJ_ARRAY) {
                for (size_t i = 0; i < vs->count && out->nvin < (int)(sizeof out->vin / sizeof *out->vin); i++) {
                    const nj_val *v = nj_at(vs, i);
                    out->vin[out->nvin].location = nj_int(nj_get(v, "location"), -1);
                    snprintf(out->vin[out->nvin].type, sizeof out->vin[out->nvin].type, "%s", nj_str(nj_get(v, "msl_type"), ""));
                    if (out->vin[out->nvin].location >= 0) out->nvin++;
                }
            }
            const nj_val *ra = nj_get(root, "raster");
            if (ra) {
                out->pos_attr = nj_int(nj_get(ra, "pos_attr"), -1);
                out->discard = nj_int(nj_get(ra, "discard"), 0);
                const nj_val *cols = nj_get(ra, "colors");
                if (cols && cols->type == NJ_ARRAY) for (size_t i = 0; i < cols->count; i++) {
                    int c = nj_int(nj_at(cols, i), -1);
                    if (c >= 0 && c < 32) out->color_mask |= 1 << c;
                }
            }
        }
        nj_arena_free(&arena);
        free(jt);
    }
    // Pair each SPIR-V binding with the JSON reflection entry that describes
    // it: by the shader variable's name first (the JSON's msl_name, also
    // without a combined sampler's "Smplr" suffix), then by the MSL argument
    // id for shaders that carry no names (the tests) or older cache entries.
    for (int i = 0; i < out->ndesc; i++) {
        const char *nm = out->desc[i].name;
        // The translator adds its support buffer to the shader's bindings; it
        // has no JSON entry, and its binding number (0) collides with the
        // game's first binding before the stage rebind, so an argument-id
        // fallback paired it with that binding's reflection: the replay then
        // bound the game's constant buffer (or a texture) where the shader
        // reads the support buffer. Super Mario Odyssey's system-data compositor
        // was the visible case (a flat colour instead of the scene).
        if (!strcmp(nm, "support_buffer")) continue;
        if (nm[0]) for (int j = 0; j < out->nrb && out->desc[i].refl < 0; j++) {
            const char *mn = out->rb[j].msl_name;
            if (!mn[0]) continue;
            size_t ml = strlen(mn);
            int smplr = ml > 5 && !strcmp(mn + ml - 5, "Smplr");
            if (!strcmp(nm, mn) || (smplr && ml - 5 == strlen(nm) && !strncmp(nm, mn, ml - 5)))
                out->desc[i].refl = j;
        }
        // A name that matches no JSON entry falls back to the argument id
        // (synthetic test shaders carry names the JSON does not use).
        if (out->desc[i].refl < 0)
            for (int j = 0; j < out->nrb; j++)
                if (out->rb[j].arg_id == (int)out->desc[i].binding) { out->desc[i].refl = j; break; }
    }
    const cb_ext_ent *ext = cb_ext_lookup(dir, key);
    if (ext) {
        for (int i = 0; i < out->nrb; i++) {
            nvn_refl_bind *r = &out->rb[i];
            if (!strcmp(r->kind, DMSH_KIND_CBUF) && r->reg >= 0 && r->reg < 16 && ext->cb_bytes[r->reg] > 0)
                r->cb_extent = (int)ext->cb_bytes[r->reg];
            else if (!strcmp(r->kind, DMSH_KIND_SBUF) && r->reg >= 0 && r->reg < 32 && (ext->s_ro_mask & (1u << r->reg)))
                r->rw = 0;
        }
    }
    return 0;
}

int nvn_shader_load(const char *dir, const char *key, nvn_shader *out) {
    return shader_load_impl(dir, key, -1, out);
}

int nvn_shader_load_geo(const char *dir, const char *key, int topology, nvn_shader *out) {
    if (topology < 0 || topology > 4) { memset(out, 0, sizeof *out); snprintf(out->load_error, sizeof out->load_error, "geometry topology %d", topology); return -1; }
    return shader_load_impl(dir, key, topology, out);
}

void nvn_spv_rebind(nvn_shader *s, uint32_t add) {
    if (!s || !add || !s->spv) return;
    size_t i = 5;
    while (i < s->spv_words) {
        uint32_t wc = s->spv[i] >> 16, op = s->spv[i] & 0xffff;
        if (!wc || i + wc > s->spv_words) break;
        if (op == SPV_OP_DECORATE && wc >= 4 && s->spv[i + 2] == SPV_DEC_BINDING)
            s->spv[i + 3] += add;
        i += wc;
    }
    for (int k = 0; k < s->ndesc; k++) s->desc[k].binding += add;
}

void nvn_shader_free(nvn_shader *s) {
    if (!s) return;
    free(s->spv); free(s->c1);
    memset(s, 0, sizeof *s);
}

const nvn_refl_bind *nvn_shader_bind(const nvn_shader *s, uint32_t binding) {
    if (!s) return NULL;
    for (int i = 0; i < s->ndesc; i++) if (s->desc[i].binding == binding) return s->desc[i].refl >= 0 ? &s->rb[s->desc[i].refl] : NULL;
    return NULL;
}
