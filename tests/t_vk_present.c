// Swapchain presentation path: a headless VkSurfaceKHR, a source image, and
// nx_vk_present_image (the same blit/present code NVN uses). Skips when the
// installed driver has no VK_EXT_headless_surface.
#include "graphics/vulkan/nx_vk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int has_ext(const char *name) {
    uint32_t n = 0;
    if (vkEnumerateInstanceExtensionProperties(NULL, &n, NULL) != VK_SUCCESS) return 0;
    VkExtensionProperties *p = calloc(n ? n : 1, sizeof *p);
    vkEnumerateInstanceExtensionProperties(NULL, &n, p);
    int found = 0;
    for (uint32_t i = 0; i < n; i++) if (!strcmp(p[i].extensionName, name)) found = 1;
    free(p);
    return found;
}
static int check_present_pixel(const NxVk *vk, const char *dir, int index, int expected) {
    if (!(vk->swap_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) return 0;
    char path[256];
    snprintf(path, sizeof path, "%s/swap_%06d.ppm", dir, index);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("FAIL: missing swapchain capture %d\n", index); return 1; }
    unsigned width, height;
    unsigned char rgb[3] = {0};
    int ok = fscanf(f, "P6\n%u %u\n255", &width, &height) == 2 && fgetc(f) == '\n' &&
             fseek(f, (long)(3u * ((height / 2) * width + width / 2)), SEEK_CUR) == 0 &&
             fread(rgb, 1, sizeof rgb, f) == sizeof rgb;
    fclose(f);
    unlink(path);
    if (ok && abs((int)rgb[0] - expected) <= 1 && rgb[1] == 0 && rgb[2] == 0) return 0;
    printf("FAIL: swapchain pixel %u/%u/%u, expected %d/0/0\n", rgb[0], rgb[1], rgb[2], expected);
    return 1;
}

static int read_present_pixel(const NxVk *vk, const char *dir, int index, unsigned x, unsigned y, unsigned char rgb[3]) {
    if (!(vk->swap_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) return 0;
    char path[256];
    snprintf(path, sizeof path, "%s/swap_%06d.ppm", dir, index);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("FAIL: missing swapchain capture %d\n", index); return 1; }
    unsigned width = 0, height = 0;
    int ok = fscanf(f, "P6\n%u %u\n255", &width, &height) == 2 && fgetc(f) == '\n' && x < width && y < height &&
             fseek(f, (long)(3u * ((size_t)y * width + x)), SEEK_CUR) == 0 &&
             fread(rgb, 1, 3, f) == 3;
    fclose(f);
    if (!ok) { printf("FAIL: cannot read swapchain pixel %u,%u of capture %d\n", x, y, index); return 1; }
    return 0;
}

static int hash_present_frame(const NxVk *vk, const char *dir, int index, unsigned *out) {
    if (!(vk->swap_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) { *out = 0; return 0; }
    char path[256];
    snprintf(path, sizeof path, "%s/swap_%06d.ppm", dir, index);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("FAIL: missing swapchain capture %d\n", index); return 1; }
    unsigned width = 0, height = 0;
    int ok = fscanf(f, "P6\n%u %u\n255", &width, &height) == 2 && fgetc(f) == '\n';
    unsigned hash = 2166136261u;
    unsigned char buf[4096];
    size_t need = ok ? (size_t)width * height * 3 : 0;
    while (ok && need) {
        size_t n = need < sizeof buf ? need : sizeof buf;
        if (fread(buf, 1, n, f) != n) { ok = 0; break; }
        for (size_t i = 0; i < n; i++) { hash ^= buf[i]; hash *= 16777619u; }
        need -= n;
    }
    fclose(f);
    unlink(path);
    if (!ok || need) { printf("FAIL: cannot read swapchain capture %d\n", index); return 1; }
    *out = hash;
    return 0;
}

static int upload_rgba8(NxVk *vk, VkImage img, const unsigned char *pixels, unsigned w, unsigned h) {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void *map = NULL;
    if (nx_vk_create_buffer(vk, (VkDeviceSize)w * h * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            &buf, &mem, &map) != 0 || !map) return 1;
    memcpy(map, pixels, (size_t)w * h * 4);
    VkCommandBuffer cb = nx_vk_oneshot_begin(vk);
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img; b.subresourceRange = range;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy c = {0};
    c.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = (VkExtent3D){w, h, 1};
    vkCmdCopyBufferToImage(cb, buf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    nx_vk_oneshot_end(vk, cb);
    nx_vk_destroy_buffer(vk, buf, mem);
    return 0;
}

static int check_rgb(const char *what, const unsigned char got[3], unsigned r, unsigned g, unsigned b) {
    if (abs((int)got[0] - (int)r) <= 2 && abs((int)got[1] - (int)g) <= 2 && abs((int)got[2] - (int)b) <= 2) return 0;
    printf("FAIL: %s pixel %u/%u/%u, expected %u/%u/%u\n", what, got[0], got[1], got[2], r, g, b);
    return 1;
}

int main(void) {
    if (!has_ext(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME)) { printf("SKIP: VK_EXT_headless_surface is not available\n"); return 0; }
    const char *iext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME};
    VkApplicationInfo ai = {0};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "nxnative present test"; ai.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai; ici.enabledExtensionCount = 2; ici.ppEnabledExtensionNames = iext;
    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) { printf("SKIP: no Vulkan instance\n"); return 0; }
    uint32_t nd = 0;
    vkEnumeratePhysicalDevices(inst, &nd, NULL);
    VkPhysicalDevice *devs = calloc(nd ? nd : 1, sizeof *devs);
    vkEnumeratePhysicalDevices(inst, &nd, devs);
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t qf = 0;
    for (uint32_t i = 0; i < nd && !phys; i++) {
        uint32_t nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nq, NULL);
        VkQueueFamilyProperties *q = calloc(nq ? nq : 1, sizeof *q);
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nq, q);
        for (uint32_t k = 0; k < nq; k++) if (q[k].queueFlags & VK_QUEUE_GRAPHICS_BIT) { phys = devs[i]; qf = k; break; }
        free(q);
    }
    free(devs);
    if (!phys) { printf("SKIP: no graphics device\n"); vkDestroyInstance(inst, NULL); return 0; }
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(phys, NULL, &ne, ep);
    int swap = 0;
    for (uint32_t i = 0; i < ne; i++) if (!strcmp(ep[i].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) swap = 1;
    free(ep);
    if (!swap) { printf("SKIP: no swapchain extension\n"); vkDestroyInstance(inst, NULL); return 0; }
    VkHeadlessSurfaceCreateInfoEXT hci = {0};
    hci.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    if (vkCreateHeadlessSurfaceEXT(inst, &hci, NULL, &surface) != VK_SUCCESS) { printf("SKIP: no headless surface\n"); vkDestroyInstance(inst, NULL); return 0; }
    VkBool32 present = 0;
    vkGetPhysicalDeviceSurfaceSupportKHR(phys, qf, surface, &present);
    if (!present) { printf("SKIP: headless surface cannot present\n"); vkDestroySurfaceKHR(inst, surface, NULL); vkDestroyInstance(inst, NULL); return 0; }
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {0};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO; qci.queueFamilyIndex = qf; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    const char *dext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {0};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = dext;
    VkDevice dev = VK_NULL_HANDLE;
    if (vkCreateDevice(phys, &dci, NULL, &dev) != VK_SUCCESS) { printf("SKIP: no device\n"); vkDestroySurfaceKHR(inst, surface, NULL); vkDestroyInstance(inst, NULL); return 0; }
    VkQueue queue = VK_NULL_HANDLE; vkGetDeviceQueue(dev, qf, 0, &queue);
    VkCommandPoolCreateInfo pci = {0};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO; pci.queueFamilyIndex = qf; pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool = VK_NULL_HANDLE;
    vkCreateCommandPool(dev, &pci, NULL, &pool);
    NxVk vk = {0};
    vk.instance = inst; vk.physical = phys; vk.device = dev; vk.queue = queue; vk.queue_family = qf; vk.present_family = qf; vk.surface = surface; vk.cmd_pool = pool;
    vkGetPhysicalDeviceProperties(phys, &vk.caps.props);
    vkGetPhysicalDeviceMemoryProperties(phys, &vk.caps.memory);
    VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE;
    if (nx_vk_create_image(&vk, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, (VkExtent3D){64, 64, 1}, 1, 1, 1,
                           VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, &img, &mem) != 0) { printf("FAIL: source image\n"); return 1; }
    VkCommandBuffer cb = nx_vk_oneshot_begin(&vk);
    VkImageMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img; b.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkClearColorValue red = {{128.0f / 255.0f, 0, 0, 1}};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_GENERAL, &red, 1, &range);
    nx_vk_oneshot_end(&vk, cb);
    char dump_dir[] = "/tmp/nx-vk-present-XXXXXX";
    if (!mkdtemp(dump_dir) || setenv("NX_VK_SWAP_DUMP", dump_dir, 1) != 0 || setenv("NX_OSD", "0", 1) != 0) return 1;
    nx_vk_set_present_exposure(&vk, 1.0f);
    // Create the sRGB-preferred swapchain first, then present the same UNORM
    // image as an NVN window image whose stored values are already encoded.
    int r = nx_vk_present_image(&vk, img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL,
                                64, 64, NULL, 0, 0, NULL);
    if (r != 0 || !vk.swapchain || !vk.swap_count) { printf("FAIL: initial present returned %d\n", r); return 1; }
    int srgb_swap = vk.swap_format == VK_FORMAT_B8G8R8A8_SRGB || vk.swap_format == VK_FORMAT_R8G8B8A8_SRGB;
    if (check_present_pixel(&vk, dump_dir, 1, srgb_swap ? 188 : 128)) return 1;
    r = nx_vk_present_image(&vk, img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL,
                            64, 64, NULL, 0, 1, NULL);
    if (r != 0 || check_present_pixel(&vk, dump_dir, 2, 128)) return 1;
    // Recreate with the encoded UNORM format preferred, then check exposure
    // on that swapchain. Halving linear light maps sRGB byte 128 to 92.
    vk.swap_dirty = 1;
    r = nx_vk_present_image(&vk, img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL,
                            64, 64, NULL, 0, 1, NULL);
    if (r != 0 || check_present_pixel(&vk, dump_dir, 3, 128)) return 1;
    nx_vk_set_present_exposure(&vk, 0.5f);
    r = nx_vk_present_image(&vk, img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL,
                            64, 64, NULL, 0, 1, NULL);
    if (r != 0 || check_present_pixel(&vk, dump_dir, 4, 92)) return 1;

    // Present upscalers on an encoded window picture: uniform colour stays
    // exact through nearest, bicubic and FSR 1 (with RCAS). The sRGB source
    // and swapchain path is exercised further below.
    nx_vk_set_present_exposure(&vk, 1.0f);
    const char *filters[4] = {"off", "nearest", "bicubic", "fsr1"};
    int capture = 5;
    for (int f = 0; f < 4; f++) {
        if (setenv("DM_PRESENT_UPSCALE", filters[f], 1) != 0) return 1;
        r = nx_vk_present_image(&vk, img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL,
                                64, 64, NULL, 0, 1, NULL);
        if (r != 0 || check_present_pixel(&vk, dump_dir, capture++, 128)) {
            printf("FAIL: upscaler %s uniform present (result %d)\n", filters[f], r);
            return 1;
        }
    }

    // A four-quadrant 16x16 picture enlarged to the swapchain: every filter
    // keeps each quadrant's colour inside its interior, clears the letterbox
    // black, and produces its own scaled edge (distinct whole-frame hashes).
    VkImage pimg = VK_NULL_HANDLE;
    VkDeviceMemory pmem_image = VK_NULL_HANDLE;
    if (nx_vk_create_image(&vk, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, (VkExtent3D){16, 16, 1}, 1, 1, 1,
                           VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, &pimg, &pmem_image) != 0) { printf("FAIL: pattern image\n"); return 1; }
    unsigned char pat[16 * 16 * 4];
    for (unsigned y = 0; y < 16; y++)
        for (unsigned x = 0; x < 16; x++) {
            unsigned char *p = pat + 4 * (y * 16 + x);
            if (x < 8 && y < 8) { p[0] = 128; p[1] = 0; p[2] = 0; p[3] = 255; }
            else if (x >= 8 && y < 8) { p[0] = 0; p[1] = 128; p[2] = 0; p[3] = 255; }
            else if (x < 8 && y >= 8) { p[0] = 0; p[1] = 0; p[2] = 128; p[3] = 255; }
            else { p[0] = 255; p[1] = 192; p[2] = 64; p[3] = 255; }
        }
    if (upload_rgba8(&vk, pimg, pat, 16, 16) != 0) { printf("FAIL: upload pattern\n"); return 1; }
    unsigned hashes[4] = {0};
    for (int f = 0; f < 4; f++) {
        if (setenv("DM_PRESENT_UPSCALE", filters[f], 1) != 0) return 1;
        r = nx_vk_present_image(&vk, pimg, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL,
                                16, 16, NULL, 0, 1, NULL);
        if (r != 0) { printf("FAIL: pattern present %s returned %d\n", filters[f], r); return 1; }
        unsigned W = vk.swap_extent.width, H = vk.swap_extent.height;
        float scale = W / 16.0f < H / 16.0f ? W / 16.0f : H / 16.0f;
        int dw = (int)(16 * scale + 0.5f), dh = (int)(16 * scale + 0.5f);
        int dx = ((int)W - dw) / 2, dy = ((int)H - dh) / 2;
        // Sample each quadrant's interior and the black letterbox.
        unsigned char rgb[3];
        struct { float u, v; unsigned r, g, b; const char *name; } q[5] = {
            {0.25f, 0.25f, 128, 0, 0, "top-left"},
            {0.75f, 0.25f, 0, 128, 0, "top-right"},
            {0.25f, 0.75f, 0, 0, 128, "bottom-left"},
            {0.75f, 0.75f, 255, 192, 64, "bottom-right"},
            {-1.0f, 0.5f, 0, 0, 0, "letterbox"},
        };
        for (int k = 0; k < 5; k++) {
            unsigned px = k == 4 ? 2u : (unsigned)(dx + (int)(q[k].u * dw));
            unsigned py = (unsigned)(dy + (int)(q[k].v * dh));
            if (read_present_pixel(&vk, dump_dir, capture, px, py, rgb) != 0) return 1;
            char what[96];
            snprintf(what, sizeof what, "%s %s", filters[f], q[k].name);
            if (check_rgb(what, rgb, q[k].r, q[k].g, q[k].b)) return 1;
        }
        if (hash_present_frame(&vk, dump_dir, capture++, &hashes[f])) return 1;
    }
    if (hashes[0] == hashes[1] || hashes[0] == hashes[2] || hashes[0] == hashes[3] ||
        hashes[1] == hashes[2] || hashes[1] == hashes[3] || hashes[2] == hashes[3]) {
        printf("FAIL: present upscalers do not produce distinct frames (%u %u %u %u)\n",
               hashes[0], hashes[1], hashes[2], hashes[3]);
        return 1;
    }

    // FSR 1 sharpness changes the result, and the lower-left flip maps the
    // bottom-left source quadrant to the top-left of the window.
    if (setenv("DM_PRESENT_UPSCALE", "fsr1", 1) != 0 || setenv("DM_PRESENT_SHARPNESS", "0.00", 1) != 0) return 1;
    r = nx_vk_present_image(&vk, pimg, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL, 16, 16, NULL, 0, 1, NULL);
    unsigned sharp_hash = 0;
    if (r != 0 || hash_present_frame(&vk, dump_dir, capture++, &sharp_hash)) return 1;
    if (sharp_hash == hashes[3]) {
        printf("FAIL: FSR 1 sharpness 0.00 and 0.25 produced the same frame\n");
        return 1;
    }
    if (setenv("DM_PRESENT_SHARPNESS", "0.25", 1) != 0) return 1;
    r = nx_vk_present_image(&vk, pimg, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL, 16, 16, NULL, 1, 1, NULL);
    if (r != 0) { printf("FAIL: flipped present returned %d\n", r); return 1; }
    {
        unsigned W = vk.swap_extent.width, H = vk.swap_extent.height;
        float scale = W / 16.0f < H / 16.0f ? W / 16.0f : H / 16.0f;
        int dw = (int)(16 * scale + 0.5f), dh = (int)(16 * scale + 0.5f);
        int dx = ((int)W - dw) / 2, dy = ((int)H - dh) / 2;
        unsigned char rgb[3];
        if (read_present_pixel(&vk, dump_dir, capture, (unsigned)(dx + (int)(0.25f * dw)), (unsigned)(dy + (int)(0.25f * dh)), rgb) != 0 ||
            check_rgb("flipped fsr1 top-left", rgb, 0, 0, 128)) return 1;
        if (hash_present_frame(&vk, dump_dir, capture++, &sharp_hash)) return 1;
    }
    // A crop wholly inside the top-left red quadrant must not pick up the
    // green or blue texels just outside it at the right and bottom edges.
    if (setenv("DM_PRESENT_SHARPNESS", "0.25", 1) != 0) return 1;
    if (setenv("DM_PRESENT_UPSCALE", "fsr1", 1) != 0) return 1;
    r = nx_vk_present_image(&vk, pimg, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL,
                            16, 16, (const int[4]){0, 0, 8, 8}, 0, 1, NULL);
    if (r != 0) { printf("FAIL: cropped fsr1 present returned %d\n", r); return 1; }
    {
        unsigned W = vk.swap_extent.width, H = vk.swap_extent.height;
        float scale = W / 8.0f < H / 8.0f ? W / 8.0f : H / 8.0f;
        int dw = (int)(8 * scale + 0.5f), dh = (int)(8 * scale + 0.5f);
        int dx = ((int)W - dw) / 2, dy = ((int)H - dh) / 2;
        unsigned char rgb[3];
        unsigned px = (unsigned)(dx + dw - 3), py = (unsigned)(dy + 3);
        if (read_present_pixel(&vk, dump_dir, capture, px, py, rgb) != 0 ||
            check_rgb("cropped fsr1 right edge", rgb, 128, 0, 0)) return 1;
        px = (unsigned)(dx + 3); py = (unsigned)(dy + dh - 3);
        if (read_present_pixel(&vk, dump_dir, capture, px, py, rgb) != 0 ||
            check_rgb("cropped fsr1 bottom edge", rgb, 128, 0, 0)) return 1;
        if (hash_present_frame(&vk, dump_dir, capture++, &sharp_hash)) return 1;
    }
    // Same FSR 1 upscale with an sRGB source and swapchain: the raw UNORM
    // twin view reads the stored encoded bytes and the shader linearizes its
    // encoded result before the sRGB attachment encodes it back, so the
    // quadrant bytes are unchanged across the swapchain format switch.
    {
        VkImage simg = VK_NULL_HANDLE;
        VkDeviceMemory smem_image = VK_NULL_HANDLE;
        if (nx_vk_create_image(&vk, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_SRGB, (VkExtent3D){16, 16, 1}, 1, 1, 1,
                               VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                               VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                               VK_IMAGE_LAYOUT_UNDEFINED, &simg, &smem_image) != 0) { printf("FAIL: sRGB pattern image\n"); return 1; }
        if (upload_rgba8(&vk, simg, pat, 16, 16) != 0) { printf("FAIL: upload sRGB pattern\n"); return 1; }
        vk.swap_dirty = 1;
        if (setenv("DM_PRESENT_UPSCALE", "fsr1", 1) != 0) return 1;
        r = nx_vk_present_image(&vk, simg, VK_FORMAT_R8G8B8A8_SRGB, VK_IMAGE_LAYOUT_GENERAL, 16, 16, NULL, 0, 1, NULL);
        if (r != 0) { printf("FAIL: sRGB upscaler present returned %d\n", r); return 1; }
        unsigned W = vk.swap_extent.width, H = vk.swap_extent.height;
        float scale = W / 16.0f < H / 16.0f ? W / 16.0f : H / 16.0f;
        int dw = (int)(16 * scale + 0.5f), dh = (int)(16 * scale + 0.5f);
        int dx = ((int)W - dw) / 2, dy = ((int)H - dh) / 2;
        unsigned char rgb[3];
        if (read_present_pixel(&vk, dump_dir, capture, (unsigned)(dx + (int)(0.25f * dw)), (unsigned)(dy + (int)(0.25f * dh)), rgb) != 0 ||
            check_rgb("sRGB fsr1 top-left", rgb, 128, 0, 0)) return 1;
        if (read_present_pixel(&vk, dump_dir, capture, (unsigned)(dx + (int)(0.75f * dw)), (unsigned)(dy + (int)(0.75f * dh)), rgb) != 0 ||
            check_rgb("sRGB fsr1 bottom-right", rgb, 255, 192, 64)) return 1;
        if (hash_present_frame(&vk, dump_dir, capture++, &sharp_hash)) return 1;
        nx_vk_destroy_image(&vk, simg, smem_image);
    }
    if (setenv("DM_PRESENT_SHARPNESS", "0.25", 1) != 0 || setenv("DM_PRESENT_UPSCALE", "off", 1) != 0) return 1;
    nx_vk_destroy_image(&vk, pimg, pmem_image);
    rmdir(dump_dir);
    nx_vk_wait_idle(&vk);
    nx_vk_destroy_image(&vk, img, mem);
    nx_vk_shutdown(&vk);
    printf("VK PRESENT TEST PASSED\n");
    return 0;
}
