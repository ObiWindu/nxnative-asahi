// DM_UPSCALER: replace a game's own NDSR tensor-network upscaler stage with a
// plain GPU scaler at the compute dispatch (nvn_upscaler.h has the rules).
// Included by nvn_vk_draw.inc just before nvkd_dispatch, after the texture and
// descriptor helpers it uses.
//
// A matched network stage has one sampled texture input and one storage image
// output (plus any uniform/storage-buffer weights). Its two push-constant
// rectangles select the input and output regions in texels. NDSR reads
// sqrt(linear colour) in an RGB9E5 texture and writes linear colour to a
// B10G11R11 image; linear and FSR 1 run in that sqrt space and square the
// result. Any other shape, format or rectangle set keeps the game's network.

static int nvn_up_mode_cached(void) {
    static _Atomic int cached = -1;
    int m = atomic_load_explicit(&cached, memory_order_relaxed);
    if (m >= 0) return m;
    int bad = 0;
    const char *e = nvn_up_env_mode();
    if (e && !strcmp(e, "metalfx")) {
        LOG("[nvn/vk] upscaler: MetalFX is not available on the Linux Honeykrisp host; keeping the game's network");
        m = NVN_UP_GAME;
    } else {
        m = nvn_up_parse(e, &bad);
        if (bad) {
            LOG("[RED] [nvn/vk] DM_UPSCALER=%s: not game, linear, fsr1 or probe; keeping the game's upscaler", e ? e : "");
            m = NVN_UP_GAME;
        }
    }
    int expected = -1;
    if (!atomic_compare_exchange_strong(&cached, &expected, m)) {
        int stored = atomic_load_explicit(&cached, memory_order_relaxed);
        if (stored >= 0) m = stored;
    } else if (m != NVN_UP_GAME) {
        LOG("[nvn/vk] upscaler: %s",
            m == NVN_UP_LINEAR ? "linear, the game's upscaling stages replaced by a bilinear scale" :
            m == NVN_UP_FSR1 ? "fsr1, the game's upscaling stages replaced by AMD FSR 1 (EASU + RCAS)" :
                               "probe, the game's network runs and its upscaling stages are logged");
    }
    return m;
}

// The profile's NDSR shader keys, or DM_UPSCALER_KEYS (comma-separated
// 16-digit lowercase hex keys) when set, for probing/replacing a network the
// profile has no keys for yet.
static const char *g_nvn_up_key_list;
static int g_nvn_up_key_count = -1;
static void nvn_up_keys_cached(void) {
    if (g_nvn_up_key_count >= 0) return;
    int n = 0;
    const char *e = nvn_up_env_keys();
    if (e && *e) {
        n = nvn_up_keylist_count(e);
        if (n > 0) {
            g_nvn_up_key_list = e;
            g_nvn_up_key_count = n;
            LOG("[nvn/vk] upscaler: %d shader keys from DM_UPSCALER_KEYS (profile names %d)",
                n, DM_GAME_UPSCALER_N);
            return;
        }
        LOG("[RED] [nvn/vk] DM_UPSCALER_KEYS is not a comma-separated list of 16 lowercase hex digits; using the profile's %d keys",
            DM_GAME_UPSCALER_N);
    }
    g_nvn_up_key_list = DM_GAME_UPSCALER_KEYS;
    g_nvn_up_key_count = DM_GAME_UPSCALER_N;
    if (g_nvn_up_key_count == 0)
        LOG("[nvn/vk] upscaler: this profile names no NDSR upscaler shaders; the game's own network runs");
    else
        LOG("[nvn/vk] upscaler: %d profile upscaler shaders named", g_nvn_up_key_count);
}

static int nvn_up_active(void) {
    if (nvn_up_mode_cached() == NVN_UP_GAME) return 0;
    nvn_up_keys_cached();
    return g_nvn_up_key_count > 0;
}

enum { NVN_UP_PIPE_LINEAR, NVN_UP_PIPE_EASU, NVN_UP_PIPE_RCAS, NVN_UP_PIPES };
enum { NVN_UP_MIDS = 4 };
enum { NVN_UP_SHADERS = 128, NVN_UP_PROBES = 4 };

static struct {
    int state;   // 0 untried, 1 ready, -1 failed
    VkDescriptorSetLayout dsl[NVN_UP_PIPES];
    VkPipelineLayout pl[NVN_UP_PIPES];
    VkPipeline pipe[NVN_UP_PIPES];
    VkSampler samp;
    float sharpness;
    int rgba16f_storage;   // FSR 1's EASU intermediate needs it
    int src_linear;        // bilinear sampler needs linear filtering of RGB9E5
    struct { VkImage img; VkDeviceMemory mem; VkImageView view; uint32_t w, h; int fresh; } mid[NVN_UP_MIDS];
    int nmid;
} g_nvn_up;

// Refusals and probe logs are kept once per shader key and mode so a
// network stage that cannot run this replacement does not spam every frame.
static struct { char key[17]; unsigned mask; } g_nvn_up_refused[NVN_UP_SHADERS];
static int g_nvn_up_nrefused;
static struct { char key[17]; int n; } g_nvn_up_probed[NVN_UP_SHADERS];
static int g_nvn_up_nprobed;
static uint64_t g_nvn_up_dispatches;

static int nvn_up_refused(const char *key, int mode) {
    for (int i = 0; i < g_nvn_up_nrefused; i++)
        if (!strcmp(g_nvn_up_refused[i].key, key)) return (g_nvn_up_refused[i].mask >> mode) & 1;
    return 0;
}

static void nvn_up_refuse(const char *key, int mode, const char *why) {
    for (int i = 0; i < g_nvn_up_nrefused; i++)
        if (!strcmp(g_nvn_up_refused[i].key, key)) {
            g_nvn_up_refused[i].mask |= 1u << mode;
            LOG("[RED] [nvn/vk] upscaler: %s cannot be drawn by %s (%s); the game's network runs for this shader",
                key, mode == NVN_UP_FSR1 ? "FSR 1" : "linear", why);
            return;
        }
    if (g_nvn_up_nrefused < (int)(sizeof g_nvn_up_refused / sizeof *g_nvn_up_refused)) {
        snprintf(g_nvn_up_refused[g_nvn_up_nrefused].key, sizeof g_nvn_up_refused[0].key, "%s", key);
        g_nvn_up_refused[g_nvn_up_nrefused].mask = 1u << mode;
        g_nvn_up_nrefused++;
    }
    LOG("[RED] [nvn/vk] upscaler: %s cannot be drawn by %s (%s); the game's network runs for this shader",
        key, mode == NVN_UP_FSR1 ? "FSR 1" : "linear", why);
}

static int nvn_up_create_pipe(int idx, const uint32_t *spv, size_t spv_bytes,
                              VkDescriptorType binding0, uint32_t push_size) {
    VkDescriptorSetLayoutBinding lb[2] = {
        {0, binding0, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo dsl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl.bindingCount = 2;
    dsl.pBindings = lb;
    if (vkCreateDescriptorSetLayout(g_vk.device, &dsl, NULL, &g_nvn_up.dsl[idx]) != VK_SUCCESS) return -1;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &g_nvn_up.dsl[idx];
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(g_vk.device, &pli, NULL, &g_nvn_up.pl[idx]) != VK_SUCCESS) return -1;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = spv_bytes;
    smi.pCode = spv;
    VkShaderModule sm = VK_NULL_HANDLE;
    if (vkCreateShaderModule(g_vk.device, &smi, NULL, &sm) != VK_SUCCESS) return -1;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = sm;
    ci.stage.pName = "main";
    ci.layout = g_nvn_up.pl[idx];
    VkResult r = vkCreateComputePipelines(g_vk.device, VK_NULL_HANDLE, 1, &ci, NULL, &g_nvn_up.pipe[idx]);
    vkDestroyShaderModule(g_vk.device, sm, NULL);
    return r == VK_SUCCESS ? 0 : -1;
}

static void nvn_up_teardown_partial(void) {
    for (int i = 0; i < NVN_UP_PIPES; i++) {
        if (g_nvn_up.pipe[i]) vkDestroyPipeline(g_vk.device, g_nvn_up.pipe[i], NULL);
        if (g_nvn_up.pl[i]) vkDestroyPipelineLayout(g_vk.device, g_nvn_up.pl[i], NULL);
        if (g_nvn_up.dsl[i]) vkDestroyDescriptorSetLayout(g_vk.device, g_nvn_up.dsl[i], NULL);
        g_nvn_up.pipe[i] = VK_NULL_HANDLE;
        g_nvn_up.pl[i] = VK_NULL_HANDLE;
        g_nvn_up.dsl[i] = VK_NULL_HANDLE;
    }
    if (g_nvn_up.samp) vkDestroySampler(g_vk.device, g_nvn_up.samp, NULL);
    g_nvn_up.samp = VK_NULL_HANDLE;
}

static int nvn_up_init(void) {
    if (g_nvn_up.state) return g_nvn_up.state > 0;
    g_nvn_up.state = -1;
    VkFormatProperties fp = {0};
    vkGetPhysicalDeviceFormatProperties(g_vk.physical, VK_FORMAT_R16G16B16A16_SFLOAT, &fp);
    g_nvn_up.rgba16f_storage = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    fp = (VkFormatProperties){0};
    vkGetPhysicalDeviceFormatProperties(g_vk.physical, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, &fp);
    g_nvn_up.src_linear = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = VK_FILTER_LINEAR;
    si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxAnisotropy = 1.0f;
    si.maxLod = 0.0f;
    if (vkCreateSampler(g_vk.device, &si, NULL, &g_nvn_up.samp) != VK_SUCCESS) goto fail;
    if (nvn_up_create_pipe(NVN_UP_PIPE_LINEAR, kUpscaleLinearCompSpv, sizeof kUpscaleLinearCompSpv,
                           VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 40) != 0 ||
        nvn_up_create_pipe(NVN_UP_PIPE_EASU, kUpscaleFsrEasuCompSpv, sizeof kUpscaleFsrEasuCompSpv,
                           VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 24) != 0 ||
        nvn_up_create_pipe(NVN_UP_PIPE_RCAS, kUpscaleFsrRcasCompSpv, sizeof kUpscaleFsrRcasCompSpv,
                           VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 12) != 0)
        goto fail;
    int bad = 0;
    const char *se = nvn_up_env_sharpness();
    g_nvn_up.sharpness = nvn_up_sharpness(se, &bad);
    if (bad) LOG("[nvn/vk] upscaler: DM_UPSCALER_SHARPNESS=%s is not a number of stops from 0 to 8; using %.2f", se, g_nvn_up.sharpness);
    g_nvn_up.state = 1;
    LOG("[nvn/vk] upscaler: FSR 1 (EASU + RCAS, sharpness %.2f stops) and linear scalers ready", g_nvn_up.sharpness);
    return 1;
fail:
    LOG("[RED] [nvn/vk] upscaler: its Vulkan objects could not be made; the game's network runs");
    nvn_up_teardown_partial();
    return 0;
}

static VkDescriptorSet nvn_up_alloc_set(VkDescriptorSetLayout dsl) {
    VkDescriptorPool pool = batch_desc_pool();
    if (!pool) return VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &dsl;
    VkDescriptorSet set = VK_NULL_HANDLE;
    return vkAllocateDescriptorSets(g_vk.device, &ai, &set) == VK_SUCCESS ? set : VK_NULL_HANDLE;
}

static void nvn_up_write_sets(VkDescriptorSet set, VkDescriptorType binding0,
                              VkSampler samp, VkImageView view0, VkImageView view1) {
    VkDescriptorImageInfo ii[2] = {
        {binding0 == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ? samp : VK_NULL_HANDLE, view0, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, view1, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet w[2] = {{0}, {0}};
    w[0].sType = w[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[0].dstSet = w[1].dstSet = set;
    w[0].dstBinding = 0;
    w[0].descriptorCount = 1;
    w[0].descriptorType = binding0;
    w[0].pImageInfo = &ii[0];
    w[1].dstBinding = 1;
    w[1].descriptorCount = 1;
    w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w[1].pImageInfo = &ii[1];
    vkUpdateDescriptorSets(g_vk.device, 2, w, 0, NULL);
}

static int nvn_up_mid_for(uint32_t w, uint32_t h, int *index) {
    for (int i = 0; i < g_nvn_up.nmid; i++)
        if (g_nvn_up.mid[i].w == w && g_nvn_up.mid[i].h == h) { *index = i; return 1; }
    if (g_nvn_up.nmid >= NVN_UP_MIDS) {
        static int logged;
        if (!logged++) LOG("[RED] [nvn/vk] upscaler: FSR 1 already has intermediates for %d output sizes; later sizes keep the game's network", NVN_UP_MIDS);
        return 0;
    }
    int slot = g_nvn_up.nmid;
    if (nx_vk_create_image(&g_vk, VK_IMAGE_TYPE_2D, VK_FORMAT_R16G16B16A16_SFLOAT,
                           (VkExtent3D){w, h, 1}, 1, 1, 1, VK_IMAGE_TILING_OPTIMAL, 0,
                           VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                           &g_nvn_up.mid[slot].img, &g_nvn_up.mid[slot].mem) != 0)
        return 0;
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = g_nvn_up.mid[slot].img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    vi.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(g_vk.device, &vi, NULL, &g_nvn_up.mid[slot].view) != VK_SUCCESS) {
        nx_vk_destroy_image(&g_vk, g_nvn_up.mid[slot].img, g_nvn_up.mid[slot].mem);
        g_nvn_up.mid[slot].img = VK_NULL_HANDLE;
        g_nvn_up.mid[slot].mem = VK_NULL_HANDLE;
        return 0;
    }
    g_nvn_up.mid[slot].w = w;
    g_nvn_up.mid[slot].h = h;
    g_nvn_up.mid[slot].fresh = 1;
    g_nvn_up.nmid++;
    *index = slot;
    LOG("[nvn/vk] upscaler: FSR 1 intermediate %ux%u RGBA16F", w, h);
    return 1;
}

// Resolve and run the replacement at a compute dispatch. Returns 1 when this
// dispatch was recorded as the replacement (the caller skips the game's
// shader); 0 to run the game's own network.
static int nvn_upscaler_dispatch(const nvn_shader *sh, const p_dispatch *d) {
    int mode = nvn_up_mode_cached();
    if (mode == NVN_UP_GAME || d->ind) return 0;
    if (!g_nvn_up_key_count || !nvn_up_named(g_nvn_up_key_list, sh->key)) return 0;
    if (mode != NVN_UP_PROBE && nvn_up_refused(sh->key, mode)) return 0;

    const nvn_desc_bind *bin = NULL, *bout = NULL;
    for (int i = 0; i < sh->ndesc; i++) {
        const nvn_desc_bind *db = &sh->desc[i];
        uint8_t k = db->kind_id;
        if (k == NVDK_TEX) {
            if (bin || db->count != 1 || (db->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER &&
                                         db->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE)) return 0;
            bin = db;
        } else if (k == NVDK_IMG) {
            if (bout || db->count != 1 || db->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) return 0;
            bout = db;
        } else if (k != NVDK_SUPPORT && k != NVDK_C1 && k != NVDK_DRVCB && k != NVDK_CBUF &&
                   k != NVDK_SBUF && k != NVDK_SBUF_PUSH && k != NVDK_SBUF_UBO &&
                   k != NVDK_CBSIZE && k != NVDK_SBLEN && k != NVDK_ZERO2K &&
                   k != NVDK_GMEM_MAP && k != NVDK_GMEM_LOG) {
            return 0;   // samplers, bindless tables or another texture/image stage
        }
    }
    if (!bin || !bout || bin->refl < 0 || bout->refl < 0 ||
        bin->refl >= sh->nrb || bout->refl >= sh->nrb ||
        sh->nrb > (int)(sizeof sh->rb / sizeof *sh->rb)) return 0;
    nvn_refl_bind rin = sh->rb[bin->refl], rout = sh->rb[bout->refl];
    if (strcmp(rin.kind, DMSH_KIND_TEX) || strcmp(rout.kind, DMSH_KIND_IMG) ||
        rin.reg < 0 || rin.reg >= 256 || rout.reg < 0 || rout.reg >= 32)
        return 0;

    uint32_t v[8] = {0};
    if (sh->push_size) memcpy(v, g_st.push[1], sizeof v);
    uint64_t hi = g_st.tex[5][rin.reg], ho = g_st.img[5][rout.reg];
    int sid = hi ? (int)(hi & 0xfffff) + g_st.tex_base : 0;
    int did = ho ? (int)(ho & 0xfffff) + g_st.tex_base : 0;
    VkImageView siv = VK_NULL_HANDLE;
    VkFormat src_fmt = VK_FORMAT_UNDEFINED;
    tex_ent *src = sid ? texid_image(sid, bin->view_type, &siv, NULL, &src_fmt) : NULL;
    img_id_ent *im = did ? imgid_find(did) : NULL;
    tex_ent *dst = im ? tex_ensure(&im->t) : NULL;
    uint32_t sw = src && src->t.d.width ? src->t.d.width : 0;
    uint32_t shh = src && src->t.d.height ? src->t.d.height : 0;
    uint32_t dw = dst && dst->t.d.width ? dst->t.d.width : 0;
    uint32_t dhh = dst && dst->t.d.height ? dst->t.d.height : 0;
    nvn_up_rect ir = {0}, orr = {0};
    int rects = sh->push_size && src && dst &&
        nvn_up_rect_parse(v, sw, shh, &ir) && nvn_up_rect_parse(v + 4, dw, dhh, &orr);

    if (mode == NVN_UP_PROBE) {
        int pi = -1;
        for (int i = 0; i < g_nvn_up_nprobed; i++)
            if (!strcmp(g_nvn_up_probed[i].key, sh->key)) { pi = i; break; }
        if (pi < 0 && g_nvn_up_nprobed < (int)(sizeof g_nvn_up_probed / sizeof *g_nvn_up_probed)) {
            pi = g_nvn_up_nprobed++;
            snprintf(g_nvn_up_probed[pi].key, sizeof g_nvn_up_probed[0].key, "%s", sh->key);
            g_nvn_up_probed[pi].n = 0;
        }
        if (pi >= 0 && g_nvn_up_probed[pi].n < NVN_UP_PROBES) {
            g_nvn_up_probed[pi].n++;
            LOG("[nvn/vk] upscaler probe: %s groups %u %u %u: in tex %d %ux%u fmt %d view %d, out img %d %ux%u fmt %d; c24 %u %u %u %u | %u %u %u %u; rectangles %s%s%s",
                sh->key, (unsigned)d->x, (unsigned)d->y, (unsigned)d->z, sid, sw, shh,
                src ? (int)src->fmt : -1, (int)src_fmt, did, dw, dhh, dst ? (int)dst->fmt : -1,
                v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7],
                rects ? "valid" : "INVALID", rects && nvn_up_accept(ir, orr) ? ", an upscale" : "",
                sh->push_size ? "" : ", no push constants");
        }
        return 0;
    }

    if (!sh->push_size) {
        nvn_up_refuse(sh->key, mode, "the shader reads no push-constant rectangles");
        return 0;
    }
    if (!hi || !ho) {
        nvn_up_refuse(sh->key, mode, "its input texture or output image is not bound");
        return 0;
    }
    if (!src || !siv || !im || !dst || !dst->view) {
        nvn_up_refuse(sh->key, mode, "its input texture or output image is not available");
        return 0;
    }
    if (dst->t.d.target != NVN_TEXTURE_TARGET_2D || src->t.d.target != NVN_TEXTURE_TARGET_2D ||
        src->samples != 1 || dst->samples != 1 || src->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        dst->aspect != VK_IMAGE_ASPECT_COLOR_BIT || src->levels != 1 || dst->levels != 1 ||
        src->layers != 1 || dst->layers != 1 || src->img == dst->img) {
        nvn_up_refuse(sh->key, mode, "its textures are not two single-sample 2D colour textures");
        return 0;
    }
    if (src_fmt != VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 || dst->fmt != VK_FORMAT_B10G11R11_UFLOAT_PACK32) {
        nvn_up_refuse(sh->key, mode, "not the sqrt RGB9E5 -> B10G11R11 encoding");
        return 0;
    }
    if (!src->can_sample || !dst->can_storage) {
        nvn_up_refuse(sh->key, mode, "the input cannot be sampled or the output cannot be a storage image");
        return 0;
    }
    if (!rects) {
        nvn_up_refuse(sh->key, mode, "push-constant rectangles do not fit its textures");
        return 0;
    }
    if (!nvn_up_accept(ir, orr)) {
        nvn_up_refuse(sh->key, mode, "not an upscale");
        return 0;
    }
    if (mode == NVN_UP_FSR1 && !nvn_up_fsr_rects(ir, orr)) {
        nvn_up_refuse(sh->key, mode, "a rectangle not at the texture origin");
        return 0;
    }
    if (!nvn_up_init()) {
        nvn_up_refuse(sh->key, mode, "its Vulkan objects could not be made");
        return 0;
    }
    if (mode == NVN_UP_FSR1 && !g_nvn_up.rgba16f_storage) {
        nvn_up_refuse(sh->key, mode, "RGBA16F storage images are not supported on this device");
        return 0;
    }
    if (mode == NVN_UP_LINEAR && !g_nvn_up.src_linear) {
        nvn_up_refuse(sh->key, mode, "RGB9E5 linear filtering is not supported on this device");
        return 0;
    }
    defer_flush_for(dst);
    if (tex_stale(dst, &im->t)) upload_guest_texture(&im->t, dst);

    VkDescriptorSet set0 = VK_NULL_HANDLE, set1 = VK_NULL_HANDLE;
    int mid = 0;
    struct { float in_view[2], in_size[2], out_size[2]; } pe = {{(float)ir.w, (float)ir.h}, {(float)sw, (float)shh}, {(float)orr.w, (float)orr.h}};
    struct { float out_size[2], sharpness; } pr = {{(float)orr.w, (float)orr.h}, g_nvn_up.sharpness};
    struct { int32_t in[4], out[4]; float src_size[2]; } pl = {
        {(int32_t)ir.x, (int32_t)ir.y, (int32_t)ir.w, (int32_t)ir.h},
        {(int32_t)orr.x, (int32_t)orr.y, (int32_t)orr.w, (int32_t)orr.h},
        {(float)sw, (float)shh},
    };
    if (mode == NVN_UP_LINEAR) {
        set0 = nvn_up_alloc_set(g_nvn_up.dsl[NVN_UP_PIPE_LINEAR]);
        if (!set0) { nvn_up_refuse(sh->key, mode, "no descriptor set"); return 0; }
        nvn_up_write_sets(set0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, g_nvn_up.samp, siv, dst->view);
    } else {
        if (!nvn_up_mid_for(orr.w, orr.h, &mid)) {
            nvn_up_refuse(sh->key, mode, "no FSR 1 intermediate image for this output size");
            return 0;
        }
        set0 = nvn_up_alloc_set(g_nvn_up.dsl[NVN_UP_PIPE_EASU]);
        set1 = nvn_up_alloc_set(g_nvn_up.dsl[NVN_UP_PIPE_RCAS]);
        if (!set0 || !set1) { nvn_up_refuse(sh->key, mode, "no descriptor sets"); return 0; }
        nvn_up_write_sets(set0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, g_nvn_up.samp, siv, g_nvn_up.mid[mid].view);
        nvn_up_write_sets(set1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_NULL_HANDLE, g_nvn_up.mid[mid].view, dst->view);
    }

    // From here on commands are recorded; the source is read and the output
    // image is written in GENERAL layout.
    VkCommandBuffer cb = rp_cb();
    if (!cb) { nvn_up_refuse(sh->key, mode, "its command buffer could not be started"); return 0; }
    nvn_image_shader_barrier(cb, src, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    nvn_image_shader_barrier(cb, dst, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    if (mode == NVN_UP_LINEAR) {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_nvn_up.pipe[NVN_UP_PIPE_LINEAR]);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_nvn_up.pl[NVN_UP_PIPE_LINEAR], 0, 1, &set0, 0, NULL);
        vkCmdPushConstants(cb, g_nvn_up.pl[NVN_UP_PIPE_LINEAR], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pl, &pl);
        vkCmdDispatch(cb, (orr.w + 7) / 8, (orr.h + 7) / 8, 1);
    } else {
        VkImageMemoryBarrier mb = {0};
        mb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.oldLayout = g_nvn_up.mid[mid].fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
        mb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        mb.srcQueueFamilyIndex = mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mb.image = g_nvn_up.mid[mid].img;
        mb.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &mb);
        g_nvn_up.mid[mid].fresh = 0;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_nvn_up.pipe[NVN_UP_PIPE_EASU]);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_nvn_up.pl[NVN_UP_PIPE_EASU], 0, 1, &set0, 0, NULL);
        vkCmdPushConstants(cb, g_nvn_up.pl[NVN_UP_PIPE_EASU], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pe, &pe);
        vkCmdDispatch(cb, (orr.w + 7) / 8, (orr.h + 7) / 8, 1);
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        mb.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &mb);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_nvn_up.pipe[NVN_UP_PIPE_RCAS]);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_nvn_up.pl[NVN_UP_PIPE_RCAS], 0, 1, &set1, 0, NULL);
        vkCmdPushConstants(cb, g_nvn_up.pl[NVN_UP_PIPE_RCAS], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pr, &pr);
        vkCmdDispatch(cb, (orr.w + 7) / 8, (orr.h + 7) / 8, 1);
    }
    g_cur_push_pl = VK_NULL_HANDLE;
    dst->gpu_dirty = 1;
    dst->wgen++;
    rp_done(cb);
    if (!g_nvn_up_dispatches++)
        LOG("[nvn/vk] upscaler: %s drawn by the %s scaler, %ux%u at %u,%u -> %ux%u at %u,%u (view formats %d -> %d)",
            sh->key, mode == NVN_UP_FSR1 ? "FSR 1" : "linear", ir.w, ir.h, ir.x, ir.y, orr.w, orr.h, orr.x, orr.y,
            (int)src_fmt, (int)dst->fmt);
    return 1;
}
