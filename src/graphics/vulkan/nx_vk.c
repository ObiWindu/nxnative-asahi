#include "graphics/vulkan/nx_vk.h"
#include "present_exposure_spv.h"
#include "platform/linux/nx_platform.h"
#include "platform/linux/nx_window.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                               VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *data, void *user) {
    (void)type; (void)user;
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) NX_LOGE("vulkan: %s", data->pMessage);
    else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) NX_LOGW("vulkan: %s", data->pMessage);
    else NX_LOGD("vulkan: %s", data->pMessage);
    return VK_FALSE;
}

static int has_layer(const char *name) {
    uint32_t n = 0;
    if (vkEnumerateInstanceLayerProperties(&n, NULL) != VK_SUCCESS) return 0;
    VkLayerProperties *p = calloc(n ? n : 1, sizeof *p);
    if (!p) return 0;
    int found = 0;
    if (vkEnumerateInstanceLayerProperties(&n, p) == VK_SUCCESS)
        for (uint32_t i = 0; i < n; i++) if (!strcmp(p[i].layerName, name)) { found = 1; break; }
    free(p);
    return found;
}

static int has_instance_ext(const char *name) {
    uint32_t n = 0;
    if (vkEnumerateInstanceExtensionProperties(NULL, &n, NULL) != VK_SUCCESS) return 0;
    VkExtensionProperties *p = calloc(n ? n : 1, sizeof *p);
    if (!p) return 0;
    int found = 0;
    if (vkEnumerateInstanceExtensionProperties(NULL, &n, p) == VK_SUCCESS)
        for (uint32_t i = 0; i < n; i++) if (!strcmp(p[i].extensionName, name)) { found = 1; break; }
    free(p);
    return found;
}

static int has_device_ext(VkPhysicalDevice dev, const char *name) {
    uint32_t n = 0;
    if (vkEnumerateDeviceExtensionProperties(dev, NULL, &n, NULL) != VK_SUCCESS) return 0;
    VkExtensionProperties *p = calloc(n ? n : 1, sizeof *p);
    if (!p) return 0;
    int found = 0;
    if (vkEnumerateDeviceExtensionProperties(dev, NULL, &n, p) == VK_SUCCESS)
        for (uint32_t i = 0; i < n; i++) if (!strcmp(p[i].extensionName, name)) { found = 1; break; }
    free(p);
    return found;
}

static void version_str(uint32_t v, char *out, size_t n) {
    snprintf(out, n, "%u.%u.%u", VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v));
}

static void osd_swap_teardown(NxVk *vk);
static void osd_destroy(NxVk *vk);
static void fx_teardown(NxVk *vk);

int nx_vk_init(NxVk *vk, const NxVkConfig *cfg) {
    memset(vk, 0, sizeof *vk);
    vk->pipeline_cache = VK_NULL_HANDLE;
    if (!cfg) return -1;
    vk->validation = cfg->enable_validation;

    const char *exts[32];
    uint32_t next = 0;
    if (has_instance_ext(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME))
        exts[next++] = VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
    int debug_ext = 0;
    if (cfg->enable_validation && has_instance_ext(VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
        exts[next++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        debug_ext = 1;
    }
    for (uint32_t i = 0; i < cfg->instance_extension_count && next < 30; i++) {
        const char *name = cfg->instance_extensions[i];
        if (!name || !has_instance_ext(name)) continue;
        uint32_t j = 0;
        while (j < next && strcmp(name, exts[j])) j++;
        if (j == next) exts[next++] = name;
    }
    // A headless surface still requires VK_KHR_surface at instance creation.
    if (next < 31 && has_instance_ext(VK_KHR_SURFACE_EXTENSION_NAME) &&
        has_instance_ext(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME)) {
        uint32_t j = 0;
        while (j < next && strcmp(exts[j], VK_KHR_SURFACE_EXTENSION_NAME)) j++;
        if (j == next) exts[next++] = VK_KHR_SURFACE_EXTENSION_NAME;
        j = 0;
        while (j < next && strcmp(exts[j], VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME)) j++;
        if (j == next && next < 32) exts[next++] = VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME;
    }
    int surface_maintenance = 0;
    if (cfg->window) {
        unsigned nw = 0;
        const char *const *wn = NULL;
        if (nx_window_vulkan_extensions((NxWindow *)cfg->window, &nw, &wn) == 0) {
            for (unsigned i = 0; i < nw && next < 32; i++) {
                if (!wn[i] || !has_instance_ext(wn[i])) continue;
                uint32_t j = 0;
                while (j < next && strcmp(wn[i], exts[j])) j++;
                if (j == next) exts[next++] = wn[i];
            }
            if (next <= 30 && has_instance_ext(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&
                has_instance_ext(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME)) {
                exts[next++] = VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME;
                exts[next++] = VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME;
                surface_maintenance = 1;
            }
        } else NX_LOGW("window does not provide Vulkan instance extensions; presentation is disabled");
    }

    const char *layers[1];
    uint32_t nlayers = 0;
    if (cfg->enable_validation) {
        if (has_layer("VK_LAYER_KHRONOS_validation")) layers[nlayers++] = "VK_LAYER_KHRONOS_validation";
        else NX_LOGW("Vulkan validation requested but VK_LAYER_KHRONOS_validation is not installed; continuing without it");
    }

    VkApplicationInfo ai = {0};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = cfg->app_name ? cfg->app_name : "nxnative-asahi";
    ai.applicationVersion = cfg->app_version ? cfg->app_version : 1;
    ai.pEngineName = "nxnative";
    ai.engineVersion = 1;
    // Prefer Vulkan 1.2: below it the loader's dispatch table has no slot for
    // 1.2 entry points such as vkGetBufferDeviceAddress (calling the global
    // trampoline jumps to null), even with the extension enabled.
    ai.apiVersion = VK_API_VERSION_1_2;

    VkInstanceCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = next;
    ici.ppEnabledExtensionNames = exts;
    ici.enabledLayerCount = nlayers;
    ici.ppEnabledLayerNames = layers;
    VkResult r = vkCreateInstance(&ici, NULL, &vk->instance);
    if (r != VK_SUCCESS) {
        ai.apiVersion = VK_API_VERSION_1_1;
        r = vkCreateInstance(&ici, NULL, &vk->instance);
    }
    if (r != VK_SUCCESS) {
        NX_LOGE("vkCreateInstance failed: %d", (int)r);
        return -1;
    }
    vk->window = cfg->window;
    if (cfg->window) {
        vk->surface = nx_window_vulkan_surface((NxWindow *)cfg->window, vk->instance);
        if (vk->surface == VK_NULL_HANDLE) NX_LOGW("no Vulkan surface from the window; presentation is disabled");
    }
    if (debug_ext) {
        VkDebugUtilsMessengerCreateInfoEXT dci = {0};
        dci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        dci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
        dci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        dci.pfnUserCallback = debug_cb;
        PFN_vkCreateDebugUtilsMessengerEXT create = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(vk->instance, "vkCreateDebugUtilsMessengerEXT");
        if (create) create(vk->instance, &dci, NULL, &vk->debug_messenger);
    }

    uint32_t ndev = 0;
    r = vkEnumeratePhysicalDevices(vk->instance, &ndev, NULL);
    if (r != VK_SUCCESS || !ndev) {
        NX_LOGE("no Vulkan physical devices (vkEnumeratePhysicalDevices %d, count %u)", (int)r, ndev);
        nx_vk_shutdown(vk);
        return -1;
    }
    VkPhysicalDevice *devs = calloc(ndev, sizeof *devs);
    if (!devs) { nx_vk_shutdown(vk); return -1; }
    vkEnumeratePhysicalDevices(vk->instance, &ndev, devs);
    int chosen = -1, fallback = -1;
    for (uint32_t i = 0; i < ndev; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devs[i], &p);
        int cpu = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        if (cpu && !cfg->allow_cpu && fallback < 0) { fallback = (int)i; continue; }
        if (cfg->device_filter && !strstr(p.deviceName, cfg->device_filter)) continue;
        if (cpu && !cfg->allow_cpu) continue;
        chosen = (int)i;
        break;
    }
    if (chosen < 0) chosen = fallback;
    if (chosen < 0 && !cfg->allow_cpu) {
        NX_LOGE("no hardware Vulkan device found (set NX_VK_ALLOW_CPU=1 for llvmpipe diagnostics only)");
        free(devs); nx_vk_shutdown(vk); return -1;
    }
    if (chosen < 0) chosen = 0;
    vk->physical = devs[chosen];
    free(devs);
    VkPhysicalDeviceProperties2 p2 = {0};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    VkPhysicalDeviceDriverProperties dp = {0};
    dp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDeviceBlendOperationAdvancedPropertiesEXT adv_props = {0};
    adv_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BLEND_OPERATION_ADVANCED_PROPERTIES_EXT;
    if (has_device_ext(vk->physical, VK_EXT_BLEND_OPERATION_ADVANCED_EXTENSION_NAME)) dp.pNext = &adv_props;
    p2.pNext = &dp;
    vkGetPhysicalDeviceProperties2(vk->physical, &p2);
    vk->caps.props = p2.properties;
    if (has_device_ext(vk->physical, VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME)) {
        VkPhysicalDeviceImage2DViewOf3DFeaturesEXT image2d = {0};
        image2d.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_2D_VIEW_OF_3D_FEATURES_EXT;
        VkPhysicalDeviceFeatures2 features = {0};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features.pNext = &image2d;
        vkGetPhysicalDeviceFeatures2(vk->physical, &features);
        vk->caps.image_2d_view_of_3d = image2d.image2DViewOf3D;
    }
    if (dp.pNext) {
        vk->caps.advanced_blend_properties = adv_props;
        vk->caps.advanced_blend_properties.pNext = NULL;
    }
    if (vk->caps.props.apiVersion >= VK_API_VERSION_1_2 ||
        has_device_ext(vk->physical, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME) ||
        has_device_ext(vk->physical, VK_EXT_BLEND_OPERATION_ADVANCED_EXTENSION_NAME)) {
        VkPhysicalDeviceDescriptorIndexingFeatures indexing = {0};
        indexing.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
        VkPhysicalDeviceBlendOperationAdvancedFeaturesEXT adv_features = {0};
        adv_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BLEND_OPERATION_ADVANCED_FEATURES_EXT;
        if (has_device_ext(vk->physical, VK_EXT_BLEND_OPERATION_ADVANCED_EXTENSION_NAME)) indexing.pNext = &adv_features;
        VkPhysicalDeviceFeatures2 features = {0};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features.pNext = &indexing;
        vkGetPhysicalDeviceFeatures2(vk->physical, &features);
        vk->caps.features = features.features;
        vk->caps.descriptor_indexing = indexing;
        vk->caps.descriptor_indexing.pNext = NULL;
        if (indexing.pNext) {
            vk->caps.advanced_blend_features = adv_features;
            vk->caps.advanced_blend_features.pNext = NULL;
        }
    } else {
        vkGetPhysicalDeviceFeatures(vk->physical, &vk->caps.features);
    }
    // Buffer device addresses (translated shaders declare
    // PhysicalStorageBufferAddresses for raw global-memory accesses) and
    // maintenance9 (a vertex input the guest program leaves unbound reads as
    // zero, as it does on NVN) are queried here and enabled below when the
    // device offers them.
    VkBool32 want_bda = VK_FALSE, want_m9 = VK_FALSE, bda_ext = VK_FALSE;
    if (vk->caps.props.apiVersion >= VK_API_VERSION_1_1) {
        VkPhysicalDeviceVulkan12Features v12 = {0};
        v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        VkPhysicalDeviceMaintenance9FeaturesKHR m9q = {0};
        m9q.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_9_FEATURES_KHR;
        VkPhysicalDeviceFeatures2 q = {0};
        q.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        q.pNext = &v12;
        if (has_device_ext(vk->physical, VK_KHR_MAINTENANCE_9_EXTENSION_NAME)) v12.pNext = &m9q;
        vkGetPhysicalDeviceFeatures2(vk->physical, &q);
        want_bda = v12.bufferDeviceAddress;
        want_m9 = m9q.maintenance9;
        if (has_device_ext(vk->physical, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME)) {
            VkPhysicalDeviceBufferDeviceAddressFeaturesEXT extq = {0};
            extq.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT;
            VkPhysicalDeviceFeatures2 q2 = {0};
            q2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            q2.pNext = &extq;
            vkGetPhysicalDeviceFeatures2(vk->physical, &q2);
            bda_ext = extq.bufferDeviceAddress;
            want_bda = want_bda || bda_ext;
        }
    }
    vk->caps.buffer_device_address = want_bda;
    vk->caps.maintenance9 = VK_FALSE;   // queried support is logged below; see the enable site
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT placed_feat = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT,
    };
    VkPhysicalDeviceMapMemoryPlacedPropertiesEXT placed_prop = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT,
    };
    if (has_device_ext(vk->physical, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME) &&
        has_device_ext(vk->physical, VK_KHR_MAP_MEMORY_2_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 pf2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &placed_feat};
        vkGetPhysicalDeviceFeatures2(vk->physical, &pf2);
        VkPhysicalDeviceProperties2 pp2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &placed_prop};
        vkGetPhysicalDeviceProperties2(vk->physical, &pp2);
        vk->caps.map_memory_placed = placed_feat.memoryMapPlaced;
        vk->caps.map_memory_unmap_reserve = placed_feat.memoryUnmapReserve;
        vk->caps.min_placed_alignment = placed_prop.minPlacedMemoryMapAlignment;
    }
    if (has_device_ext(vk->physical, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME)) {
        VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT fb_feat = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT,
        };
        VkPhysicalDeviceFeatures2 pf2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fb_feat};
        vkGetPhysicalDeviceFeatures2(vk->physical, &pf2);
        vk->caps.attachment_feedback_loop = fb_feat.attachmentFeedbackLoopLayout;
    }
    NX_LOGI("buffer device address: %d (extension path: %d), maintenance9: %d, map_memory_placed: %d (unmap_reserve: %d, align: %llu), feedback_loop: %d",
            (int)want_bda, (int)bda_ext, (int)want_m9, (int)vk->caps.map_memory_placed,
            (int)vk->caps.map_memory_unmap_reserve, (unsigned long long)vk->caps.min_placed_alignment,
            (int)vk->caps.attachment_feedback_loop);
    vkGetPhysicalDeviceMemoryProperties(vk->physical, &vk->caps.memory);
    vk->caps.api_version = vk->caps.props.apiVersion;
    vk->caps.driver_version = vk->caps.props.driverVersion;
    vk->caps.vendor_id = vk->caps.props.vendorID;
    vk->caps.device_id = vk->caps.props.deviceID;
    vk->caps.device_type = vk->caps.props.deviceType;
    snprintf(vk->caps.device_name, sizeof vk->caps.device_name, "%s", vk->caps.props.deviceName);
    snprintf(vk->caps.driver_name, sizeof vk->caps.driver_name, "%s", dp.driverName);
    snprintf(vk->caps.driver_info, sizeof vk->caps.driver_info, "%s", dp.driverInfo);
    vk->caps.is_cpu = vk->caps.device_type == VK_PHYSICAL_DEVICE_TYPE_CPU;

    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(vk->physical, &nq, NULL);
    VkQueueFamilyProperties *q = calloc(nq ? nq : 1, sizeof *q);
    if (!q) { nx_vk_shutdown(vk); return -1; }
    vkGetPhysicalDeviceQueueFamilyProperties(vk->physical, &nq, q);
    int qf = -1;
    for (uint32_t i = 0; i < nq; i++) {
        if (!(q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        VkBool32 present = VK_TRUE;
        if (vk->surface && vkGetPhysicalDeviceSurfaceSupportKHR(vk->physical, i, vk->surface, &present) != VK_SUCCESS) present = VK_FALSE;
        if (qf < 0 && present) { qf = (int)i; vk->caps.queue_flags = q[i].queueFlags; vk->caps.queue_count = q[i].queueCount; }
        if (present && (q[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && (q[i].queueFlags & VK_QUEUE_TRANSFER_BIT)) { qf = (int)i; vk->caps.queue_flags = q[i].queueFlags; vk->caps.queue_count = q[i].queueCount; break; }
    }
    if (qf < 0) for (uint32_t i = 0; i < nq; i++) {
        if (!(q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        qf = (int)i; vk->caps.queue_flags = q[i].queueFlags; vk->caps.queue_count = q[i].queueCount; break;
    }
    free(q);
    if (qf < 0) {
        NX_LOGE("the selected device has no graphics queue family");
        nx_vk_shutdown(vk);
        return -1;
    }
    vk->queue_family = (uint32_t)qf;
    vk->caps.queue_family = (uint32_t)qf;
    vk->present_family = (uint32_t)qf;

    uint32_t next_ext = 0;
    const char *dexts[32];
    static const char *const wanted[] = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
        VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME,
        VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
        VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME,
        VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME,
        VK_KHR_SHADER_DRAW_PARAMETERS_EXTENSION_NAME,
        VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME,
        VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME,
        VK_KHR_COPY_COMMANDS_2_EXTENSION_NAME,
        VK_KHR_MAINTENANCE_1_EXTENSION_NAME,
        VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
        VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
        VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,
        VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME,
        VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
        VK_EXT_BLEND_OPERATION_ADVANCED_EXTENSION_NAME,
        VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME,
        VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
        VK_EXT_HDR_METADATA_EXTENSION_NAME,
        VK_KHR_MAP_MEMORY_2_EXTENSION_NAME,
        VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME,
        VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME,
    };
    for (size_t i = 0; i < sizeof wanted / sizeof *wanted && next_ext < sizeof dexts / sizeof *dexts - 1; i++) {
        if (i == 0 && !cfg->enable_swapchain && !vk->surface) continue;
        if (!strcmp(wanted[i], VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME) &&
            !has_device_ext(vk->physical, VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME)) continue;
        if (has_device_ext(vk->physical, wanted[i])) dexts[next_ext++] = wanted[i];
    }

    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenance = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT,
    };
    if (vk->surface && surface_maintenance &&
        has_device_ext(vk->physical, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 features = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            .pNext = &maintenance,
        };
        vkGetPhysicalDeviceFeatures2(vk->physical, &features);
        if (maintenance.swapchainMaintenance1)
            dexts[next_ext++] = VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME;
        vk->swap_maintenance = maintenance.swapchainMaintenance1;
    }

    VkPhysicalDeviceFeatures enabled = vk->caps.features;
    /* Leave these off unless a caller asks: they do not affect correctness of
       the core path and some drivers accept them with expensive emulation. */
    enabled.robustBufferAccess = VK_FALSE;
    enabled.sparseBinding = VK_FALSE;
    enabled.sparseResidencyBuffer = VK_FALSE;
    enabled.sparseResidencyImage2D = VK_FALSE;
    enabled.sparseResidencyImage3D = VK_FALSE;
    enabled.sparseResidency2Samples = VK_FALSE;
    enabled.sparseResidency4Samples = VK_FALSE;
    enabled.sparseResidency8Samples = VK_FALSE;
    enabled.sparseResidency16Samples = VK_FALSE;
    enabled.sparseResidencyAliased = VK_FALSE;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {0};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = vk->queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci = {0};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &enabled;
    dci.enabledExtensionCount = next_ext;
    dci.ppEnabledExtensionNames = dexts;
    VkPhysicalDeviceBlendOperationAdvancedFeaturesEXT adv_enable = {0};
    VkPhysicalDeviceImage2DViewOf3DFeaturesEXT image2d_enable = {0};
    if (vk->caps.image_2d_view_of_3d) {
        image2d_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_2D_VIEW_OF_3D_FEATURES_EXT;
        image2d_enable.image2DViewOf3D = VK_TRUE;
        dci.pNext = &image2d_enable;
    }
    if (has_device_ext(vk->physical, VK_EXT_BLEND_OPERATION_ADVANCED_EXTENSION_NAME)) {
        adv_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BLEND_OPERATION_ADVANCED_FEATURES_EXT;
        adv_enable.advancedBlendCoherentOperations = vk->caps.advanced_blend_features.advancedBlendCoherentOperations;
        if (dci.pNext) image2d_enable.pNext = &adv_enable;
        else dci.pNext = &adv_enable;
    }
    VkPhysicalDeviceShaderDrawParametersFeatures draw_parameters = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES,
    };
    if (vk->caps.api_version >= VK_API_VERSION_1_1) {
        VkPhysicalDeviceFeatures2 features = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            .pNext = &draw_parameters,
        };
        vkGetPhysicalDeviceFeatures2(vk->physical, &features);
        if (draw_parameters.shaderDrawParameters) {
            draw_parameters.pNext = (void *)dci.pNext;
            dci.pNext = &draw_parameters;
        }
    }
    // Enable buffer device address (through the Vulkan 1.2 core struct on
    // 1.2+ devices, which also carries the promoted descriptor-indexing
    // features the extension list enables, VUID-...-02833; through the
    // extension struct below that).
    VkPhysicalDeviceBufferDeviceAddressFeaturesEXT bdaext = {0};
    VkPhysicalDeviceVulkan12Features bda12 = {0};
    if (want_bda && vk->caps.props.apiVersion < VK_API_VERSION_1_2 && bda_ext) {
        bdaext.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT;
        bdaext.bufferDeviceAddress = VK_TRUE;
        bdaext.pNext = (void *)dci.pNext;
        dci.pNext = &bdaext;
    } else if (want_bda) {
        bda12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        bda12.bufferDeviceAddress = VK_TRUE;
        bda12.descriptorIndexing = vk->caps.descriptor_indexing.shaderSampledImageArrayNonUniformIndexing ||
                                   vk->caps.descriptor_indexing.runtimeDescriptorArray;
        bda12.runtimeDescriptorArray = vk->caps.descriptor_indexing.runtimeDescriptorArray;
        bda12.shaderUniformBufferArrayNonUniformIndexing = vk->caps.descriptor_indexing.shaderUniformBufferArrayNonUniformIndexing;
        bda12.shaderSampledImageArrayNonUniformIndexing = vk->caps.descriptor_indexing.shaderSampledImageArrayNonUniformIndexing;
        bda12.shaderStorageBufferArrayNonUniformIndexing = vk->caps.descriptor_indexing.shaderStorageBufferArrayNonUniformIndexing;
        bda12.shaderStorageImageArrayNonUniformIndexing = vk->caps.descriptor_indexing.shaderStorageImageArrayNonUniformIndexing;
        bda12.shaderInputAttachmentArrayNonUniformIndexing = vk->caps.descriptor_indexing.shaderInputAttachmentArrayNonUniformIndexing;
        bda12.pNext = (void *)dci.pNext;
        dci.pNext = &bda12;
    }
    // maintenance9 is queried into caps above but deliberately not enabled:
    // it changes how validation (and drivers) track the layouts of 3D
    // array-compatible images, and this host's whole-image barriers for them
    // do not satisfy its per-level model. Unbound vertex inputs are declared
    // against a zero buffer in the NVN replay instead (nvn_vk_draw.inc).
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT placed_enable = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT,
        .memoryMapPlaced = vk->caps.map_memory_placed,
        .memoryUnmapReserve = vk->caps.map_memory_unmap_reserve,
    };
    if (vk->caps.map_memory_placed) {
        placed_enable.pNext = (void *)dci.pNext;
        dci.pNext = &placed_enable;
    }
    VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT fb_enable = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT,
        .attachmentFeedbackLoopLayout = vk->caps.attachment_feedback_loop,
    };
    if (vk->caps.attachment_feedback_loop) {
        fb_enable.pNext = (void *)dci.pNext;
        dci.pNext = &fb_enable;
    }
    if (vk->swap_maintenance) {
        maintenance.pNext = (void *)dci.pNext;
        dci.pNext = &maintenance;
    }
    r = vkCreateDevice(vk->physical, &dci, NULL, &vk->device);
    if (r != VK_SUCCESS) {
        NX_LOGE("vkCreateDevice failed: %d", (int)r);
        nx_vk_shutdown(vk);
        return -1;
    }
    vkGetDeviceQueue(vk->device, vk->queue_family, 0, &vk->queue);
    vk->hdr_set_metadata = (PFN_vkSetHdrMetadataEXT)vkGetDeviceProcAddr(vk->device, "vkSetHdrMetadataEXT");
    if (vk->caps.map_memory_placed) {
        vk->map_memory2 = (PFN_vkMapMemory2KHR)vkGetDeviceProcAddr(vk->device, "vkMapMemory2KHR");
        if (!vk->map_memory2) vk->map_memory2 = (PFN_vkMapMemory2KHR)vkGetDeviceProcAddr(vk->device, "vkMapMemory2");
        vk->unmap_memory2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(vk->device, "vkUnmapMemory2KHR");
        if (!vk->unmap_memory2) vk->unmap_memory2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(vk->device, "vkUnmapMemory2");
        if (!vk->map_memory2 || !vk->unmap_memory2) {
            vk->caps.map_memory_placed = VK_FALSE;
            vk->caps.map_memory_unmap_reserve = VK_FALSE;
        }
    }

    VkCommandPoolCreateInfo pci = {0};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pci.queueFamilyIndex = vk->queue_family;
    if (vkCreateCommandPool(vk->device, &pci, NULL, &vk->cmd_pool) != VK_SUCCESS) {
        NX_LOGE("vkCreateCommandPool failed");
        nx_vk_shutdown(vk);
        return -1;
    }

    vk->caps.n_extensions = 0;
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(vk->physical, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof *ep);
    if (ep) {
        vkEnumerateDeviceExtensionProperties(vk->physical, NULL, &ne, ep);
        vk->caps.extensions = calloc(ne ? ne : 1, sizeof *vk->caps.extensions);
        if (vk->caps.extensions) {
            for (uint32_t i = 0; i < ne; i++) vk->caps.extensions[i] = strdup(ep[i].extensionName);
            vk->caps.n_extensions = ne;
        }
        free(ep);
    }
    NX_LOGI("Vulkan device: %s (%s %s), API %u.%u.%u, queue family %u", vk->caps.device_name, vk->caps.driver_name,
            vk->caps.driver_info, VK_API_VERSION_MAJOR(vk->caps.api_version), VK_API_VERSION_MINOR(vk->caps.api_version),
            VK_API_VERSION_PATCH(vk->caps.api_version), vk->queue_family);
    return 0;
}

// The device must be idle when the swapchain and its synchronization are freed.
static void expo_teardown(NxVk *vk);   // below, before present_slot_prepare
static void swap_destroy(NxVk *vk) {
    expo_teardown(vk);
    osd_swap_teardown(vk);
    for (size_t i = 0; i < sizeof vk->swap_presented / sizeof *vk->swap_presented; i++) {
        VkFence present = vk->swap_presented[i];
        if (vk->swap_present_pending[i])
            vkWaitForFences(vk->device, 1, &present, VK_TRUE, UINT64_MAX);
        if (present) vkDestroyFence(vk->device, present, NULL);
        vk->swap_presented[i] = VK_NULL_HANDLE;
        vk->swap_present_pending[i] = VK_FALSE;
    }
    vk->swap_present_cursor = 0;
    for (uint32_t i = 0; i < vk->swap_count; i++) {
        if (vk->swap_ready[i]) vkDestroySemaphore(vk->device, vk->swap_ready[i], NULL);
        vk->swap_ready[i] = VK_NULL_HANDLE;
    }
    vk->swap_count = 0;
    for (size_t i = 0; i < sizeof vk->present_slots / sizeof *vk->present_slots; i++) {
        NxVkPresentSlot *slot = &vk->present_slots[i];
        if (slot->commands) vkFreeCommandBuffers(vk->device, vk->cmd_pool, 1, &slot->commands);
        if (slot->acquired) vkDestroySemaphore(vk->device, slot->acquired, NULL);
        if (slot->copied) vkDestroyFence(vk->device, slot->copied, NULL);
        if (slot->osd_buf) nx_vk_destroy_buffer(vk, slot->osd_buf, slot->osd_mem);
        *slot = (NxVkPresentSlot){0};
    }
    if (vk->swapchain) vkDestroySwapchainKHR(vk->device, vk->swapchain, NULL);
    vk->swapchain = VK_NULL_HANDLE;
}

void nx_vk_shutdown(NxVk *vk) {
    if (!vk) return;
    if (vk->device) {
        vkDeviceWaitIdle(vk->device);
        osd_destroy(vk);
        swap_destroy(vk);
        if (vk->pipeline_cache) vkDestroyPipelineCache(vk->device, vk->pipeline_cache, NULL);
        if (vk->cmd_pool) vkDestroyCommandPool(vk->device, vk->cmd_pool, NULL);
        vkDestroyDevice(vk->device, NULL);
    }
    if (vk->debug_messenger) {
        PFN_vkDestroyDebugUtilsMessengerEXT destroy = (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(vk->instance, "vkDestroyDebugUtilsMessengerEXT");
        if (destroy) destroy(vk->instance, vk->debug_messenger, NULL);
    }
    for (uint32_t i = 0; i < vk->caps.n_extensions; i++) free(vk->caps.extensions[i]);
    free(vk->caps.extensions);
    if (vk->surface) vkDestroySurfaceKHR(vk->instance, vk->surface, NULL);
    if (vk->instance) vkDestroyInstance(vk->instance, NULL);
    memset(vk, 0, sizeof *vk);
}

int nx_vk_supports_extension(const NxVk *vk, const char *name) {
    if (!vk || !name) return 0;
    for (uint32_t i = 0; i < vk->caps.n_extensions; i++) if (!strcmp(vk->caps.extensions[i], name)) return 1;
    return 0;
}

static const char *mem_flags(VkMemoryPropertyFlags f, char *buf, size_t n) {
    buf[0] = 0;
    if (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) strncat(buf, "DEVICE_LOCAL ", n - strlen(buf) - 1);
    if (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) strncat(buf, "HOST_VISIBLE ", n - strlen(buf) - 1);
    if (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) strncat(buf, "HOST_COHERENT ", n - strlen(buf) - 1);
    if (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) strncat(buf, "HOST_CACHED ", n - strlen(buf) - 1);
    if (f & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) strncat(buf, "LAZILY_ALLOCATED ", n - strlen(buf) - 1);
    return buf;
}

void nx_vk_report(const NxVk *vk, FILE *out) {
    if (!vk || !out) return;
    char v[32];
    version_str(vk->caps.api_version, v, sizeof v);
    fprintf(out, "Vulkan API: %s\n", v);
    fprintf(out, "GPU: %s\n", vk->caps.device_name);
    fprintf(out, "Vendor: 0x%04x  Device: 0x%04x  Type: %d\n", vk->caps.vendor_id, vk->caps.device_id, (int)vk->caps.device_type);
    version_str(vk->caps.driver_version, v, sizeof v);
    fprintf(out, "Driver: %s %s (0x%s)\n", vk->caps.driver_name, vk->caps.driver_info, v);
    fprintf(out, "Queue family: %u, flags 0x%x, queues %u\n", vk->caps.queue_family, vk->caps.queue_flags, vk->caps.queue_count);
    fprintf(out, "Memory heaps: %u\n", vk->caps.memory.memoryHeapCount);
    for (uint32_t i = 0; i < vk->caps.memory.memoryHeapCount; i++)
        fprintf(out, "  heap %u: %.1f MiB, flags 0x%x\n", i,
                vk->caps.memory.memoryHeaps[i].size / 1048576.0, vk->caps.memory.memoryHeaps[i].flags);
    fprintf(out, "Memory types: %u\n", vk->caps.memory.memoryTypeCount);
    for (uint32_t i = 0; i < vk->caps.memory.memoryTypeCount; i++) {
        char f[160];
        fprintf(out, "  type %u: heap %u, %s\n", i, vk->caps.memory.memoryTypes[i].heapIndex,
                mem_flags(vk->caps.memory.memoryTypes[i].propertyFlags, f, sizeof f));
    }
    fprintf(out, "Extensions: %u\n", vk->caps.n_extensions);
    for (uint32_t i = 0; i < vk->caps.n_extensions; i++) fprintf(out, "  %s\n", vk->caps.extensions[i]);
    fprintf(out, "Limits: maxImage2D %ux%u, maxImage3D %u, maxBuffer %llu, maxMemoryAllocation %llu\n",
            vk->caps.props.limits.maxImageDimension2D, vk->caps.props.limits.maxImageDimension2D,
            vk->caps.props.limits.maxImageDimension3D, (unsigned long long)vk->caps.props.limits.maxStorageBufferRange,
            (unsigned long long)vk->caps.props.limits.maxMemoryAllocationCount);
    fprintf(out, "Compute: workgroup %ux%ux%u, shared %u bytes\n",
            vk->caps.props.limits.maxComputeWorkGroupSize[0], vk->caps.props.limits.maxComputeWorkGroupSize[1],
            vk->caps.props.limits.maxComputeWorkGroupSize[2], vk->caps.props.limits.maxComputeSharedMemorySize);
    fprintf(out, "Features: geometry %d, tessellation %d, dualSrcBlend %d, fragmentStores %d, vertexStores %d, samplerAnisotropy %d, uniformBufferArrayDynamicIndexing %d, sampledImageArrayDynamicIndexing %d, storageBufferArrayDynamicIndexing %d, storageImageArrayDynamicIndexing %d\n",
            vk->caps.features.geometryShader, vk->caps.features.tessellationShader, vk->caps.features.dualSrcBlend,
            vk->caps.features.fragmentStoresAndAtomics, vk->caps.features.vertexPipelineStoresAndAtomics,
            vk->caps.features.samplerAnisotropy, vk->caps.features.shaderUniformBufferArrayDynamicIndexing,
            vk->caps.features.shaderSampledImageArrayDynamicIndexing, vk->caps.features.shaderStorageBufferArrayDynamicIndexing,
            vk->caps.features.shaderStorageImageArrayDynamicIndexing);
    fprintf(out, "Descriptor indexing: runtimeDescriptorArray %d, sampledImageArrayNonUniformIndexing %d, storageImageArrayNonUniformIndexing %d, partiallyBound %d, variableDescriptorCount %d, sampledImageUpdateAfterBind %d\n",
            vk->caps.descriptor_indexing.runtimeDescriptorArray,
            vk->caps.descriptor_indexing.shaderSampledImageArrayNonUniformIndexing,
            vk->caps.descriptor_indexing.shaderStorageImageArrayNonUniformIndexing,
            vk->caps.descriptor_indexing.descriptorBindingPartiallyBound,
            vk->caps.descriptor_indexing.descriptorBindingVariableDescriptorCount,
            vk->caps.descriptor_indexing.descriptorBindingSampledImageUpdateAfterBind);
    fprintf(out, "Advanced blending: extension %d, coherent %d, maxColorAttachments %u, independent %d, nonPremultipliedSrc %d, nonPremultipliedDst %d, correlatedOverlap %d, allOperations %d\n",
            nx_vk_supports_extension(vk, VK_EXT_BLEND_OPERATION_ADVANCED_EXTENSION_NAME),
            vk->caps.advanced_blend_features.advancedBlendCoherentOperations,
            vk->caps.advanced_blend_properties.advancedBlendMaxColorAttachments,
            vk->caps.advanced_blend_properties.advancedBlendIndependentBlend,
            vk->caps.advanced_blend_properties.advancedBlendNonPremultipliedSrcColor,
            vk->caps.advanced_blend_properties.advancedBlendNonPremultipliedDstColor,
            vk->caps.advanced_blend_properties.advancedBlendCorrelatedOverlap,
            vk->caps.advanced_blend_properties.advancedBlendAllOperations);
    fprintf(out, "3D slice views: extension %d, image2DViewOf3D %d\n",
            nx_vk_supports_extension(vk, VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME),
            vk->caps.image_2d_view_of_3d);
    static const VkFormat fmts[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB,
                                    VK_FORMAT_D32_SFLOAT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D16_UNORM,
                                    VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK,
                                    VK_FORMAT_ASTC_4x4_UNORM_BLOCK, VK_FORMAT_R16G16B16A16_SFLOAT};
    fprintf(out, "Formats:\n");
    for (size_t i = 0; i < sizeof fmts / sizeof *fmts; i++) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(vk->physical, fmts[i], &fp);
        fprintf(out, "  %d: optimal 0x%x linear 0x%x buffer 0x%x\n", (int)fmts[i], fp.optimalTilingFeatures, fp.linearTilingFeatures, fp.bufferFeatures);
    }
}

int nx_vk_memory_type(const NxVk *vk, uint32_t bits, VkMemoryPropertyFlags want, uint32_t *out) {
    for (uint32_t i = 0; i < vk->caps.memory.memoryTypeCount; i++) {
        if (!(bits & (1u << i))) continue;
        if ((vk->caps.memory.memoryTypes[i].propertyFlags & want) == want) { *out = i; return 0; }
    }
    return -1;
}

int nx_vk_create_buffer(NxVk *vk, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags want,
                        VkBuffer *buf, VkDeviceMemory *mem, void **mapped) {
    *buf = VK_NULL_HANDLE; *mem = VK_NULL_HANDLE; if (mapped) *mapped = NULL;
    VkBufferCreateInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult r = vkCreateBuffer(vk->device, &bi, NULL, buf);
    if (r != VK_SUCCESS) { NX_LOGE("vkCreateBuffer(%llu) failed: %d", (unsigned long long)size, (int)r); return -1; }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(vk->device, *buf, &req);
    uint32_t mt = 0;
    if (nx_vk_memory_type(vk, req.memoryTypeBits, want, &mt) != 0) {
        NX_LOGE("no memory type for buffer %llu (bits 0x%x want 0x%x)", (unsigned long long)size, req.memoryTypeBits, want);
        vkDestroyBuffer(vk->device, *buf, NULL); *buf = VK_NULL_HANDLE; return -1;
    }
    VkMemoryAllocateInfo ai = {0};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mt;
    r = vkAllocateMemory(vk->device, &ai, NULL, mem);
    if (r != VK_SUCCESS) { NX_LOGE("vkAllocateMemory(%llu) failed: %d", (unsigned long long)req.size, (int)r); vkDestroyBuffer(vk->device, *buf, NULL); *buf = VK_NULL_HANDLE; return -1; }
    if (vkBindBufferMemory(vk->device, *buf, *mem, 0) != VK_SUCCESS) {
        NX_LOGE("vkBindBufferMemory failed");
        vkFreeMemory(vk->device, *mem, NULL); vkDestroyBuffer(vk->device, *buf, NULL);
        *mem = VK_NULL_HANDLE; *buf = VK_NULL_HANDLE; return -1;
    }
    if (mapped && (want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
        if (vkMapMemory(vk->device, *mem, 0, VK_WHOLE_SIZE, 0, mapped) != VK_SUCCESS) {
            vkFreeMemory(vk->device, *mem, NULL); vkDestroyBuffer(vk->device, *buf, NULL);
            *mem = VK_NULL_HANDLE; *buf = VK_NULL_HANDLE; *mapped = NULL;
            return -1;
        }
    }
    return 0;
}

void nx_vk_destroy_buffer(NxVk *vk, VkBuffer buf, VkDeviceMemory mem) {
    if (buf) vkDestroyBuffer(vk->device, buf, NULL);
    if (mem) vkFreeMemory(vk->device, mem, NULL);
}

int nx_vk_format_list_compatible(VkFormat img_fmt, VkFormat view_fmt) {
    if (img_fmt == view_fmt) return 1;
    if ((img_fmt == VK_FORMAT_R8G8B8A8_UNORM && view_fmt == VK_FORMAT_R8G8B8A8_SRGB) ||
        (img_fmt == VK_FORMAT_R8G8B8A8_SRGB && view_fmt == VK_FORMAT_R8G8B8A8_UNORM) ||
        (img_fmt == VK_FORMAT_B8G8R8A8_UNORM && view_fmt == VK_FORMAT_B8G8R8A8_SRGB) ||
        (img_fmt == VK_FORMAT_B8G8R8A8_SRGB && view_fmt == VK_FORMAT_B8G8R8A8_UNORM))
        return 1;
    return 0;
}

int nx_vk_create_image_ex(NxVk *vk, VkImageType type, VkFormat fmt, VkExtent3D extent, uint32_t mips, uint32_t layers,
                          uint32_t samples, VkImageTiling tiling, VkImageCreateFlags flags, VkImageUsageFlags usage, VkImageLayout initial,
                          int allow_format_list, int *used_format_list, VkImage *img, VkDeviceMemory *mem) {
    *img = VK_NULL_HANDLE; *mem = VK_NULL_HANDLE;
    if (used_format_list) *used_format_list = 0;
    VkImageCreateInfo ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.flags = flags;
    ci.imageType = type;
    ci.format = fmt;
    ci.extent = extent;
    ci.mipLevels = mips;
    ci.arrayLayers = layers;
    ci.samples = (VkSampleCountFlagBits)samples;
    ci.tiling = tiling;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = initial;
    VkFormat fmt_list[2];
    VkImageFormatListCreateInfo flci = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    if (allow_format_list &&
        (flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) &&
        !(flags & VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT) &&
        !(usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
        (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) &&
        (vk->caps.api_version >= VK_API_VERSION_1_2 || nx_vk_supports_extension(vk, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME))) {
        fmt_list[0] = fmt;
        uint32_t nf = 1;
        if (fmt == VK_FORMAT_R8G8B8A8_UNORM) fmt_list[nf++] = VK_FORMAT_R8G8B8A8_SRGB;
        else if (fmt == VK_FORMAT_R8G8B8A8_SRGB) fmt_list[nf++] = VK_FORMAT_R8G8B8A8_UNORM;
        else if (fmt == VK_FORMAT_B8G8R8A8_UNORM) fmt_list[nf++] = VK_FORMAT_B8G8R8A8_SRGB;
        else if (fmt == VK_FORMAT_B8G8R8A8_SRGB) fmt_list[nf++] = VK_FORMAT_B8G8R8A8_UNORM;
        flci.viewFormatCount = nf;
        flci.pViewFormats = fmt_list;
        ci.pNext = &flci;
        if (used_format_list) *used_format_list = 1;
    }
    VkResult r = vkCreateImage(vk->device, &ci, NULL, img);
    if (r != VK_SUCCESS) { NX_LOGE("vkCreateImage(%dx%dx%d fmt %d) failed: %d", extent.width, extent.height, extent.depth, (int)fmt, (int)r); return -1; }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(vk->device, *img, &req);
    uint32_t mt = 0;
    VkMemoryPropertyFlags want = tiling == VK_IMAGE_TILING_LINEAR ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    if (nx_vk_memory_type(vk, req.memoryTypeBits, want, &mt) != 0 &&
        nx_vk_memory_type(vk, req.memoryTypeBits, 0, &mt) != 0) {
        NX_LOGE("no memory type for image (bits 0x%x)", req.memoryTypeBits);
        vkDestroyImage(vk->device, *img, NULL); *img = VK_NULL_HANDLE; return -1;
    }
    VkMemoryAllocateInfo ai = {0};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mt;
    r = vkAllocateMemory(vk->device, &ai, NULL, mem);
    if (r != VK_SUCCESS) { NX_LOGE("image vkAllocateMemory(%llu) failed: %d", (unsigned long long)req.size, (int)r); vkDestroyImage(vk->device, *img, NULL); *img = VK_NULL_HANDLE; return -1; }
    if (vkBindImageMemory(vk->device, *img, *mem, 0) != VK_SUCCESS) {
        NX_LOGE("vkBindImageMemory failed");
        vkFreeMemory(vk->device, *mem, NULL); vkDestroyImage(vk->device, *img, NULL);
        *mem = VK_NULL_HANDLE; *img = VK_NULL_HANDLE; return -1;
    }
    return 0;
}

int nx_vk_create_image(NxVk *vk, VkImageType type, VkFormat fmt, VkExtent3D extent, uint32_t mips, uint32_t layers,
                       uint32_t samples, VkImageTiling tiling, VkImageCreateFlags flags, VkImageUsageFlags usage, VkImageLayout initial,
                       VkImage *img, VkDeviceMemory *mem) {
    return nx_vk_create_image_ex(vk, type, fmt, extent, mips, layers, samples, tiling, flags, usage, initial, 1, NULL, img, mem);
}

void nx_vk_destroy_image(NxVk *vk, VkImage img, VkDeviceMemory mem) {
    if (img) vkDestroyImage(vk->device, img, NULL);
    if (mem) vkFreeMemory(vk->device, mem, NULL);
}

VkShaderModule nx_vk_shader_module(NxVk *vk, const uint32_t *spirv, size_t bytes) {
    VkShaderModuleCreateInfo ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = bytes;
    ci.pCode = spirv;
    VkShaderModule m = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(vk->device, &ci, NULL, &m);
    if (r != VK_SUCCESS) { NX_LOGE("vkCreateShaderModule(%zu bytes) failed: %d", bytes, (int)r); return VK_NULL_HANDLE; }
    return m;
}

VkCommandBuffer nx_vk_oneshot_begin(NxVk *vk) {
    VkCommandBufferAllocateInfo ai = {0};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = vk->cmd_pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(vk->device, &ai, &cb) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) { vkFreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cb); return VK_NULL_HANDLE; }
    return cb;
}

int nx_vk_oneshot_end(NxVk *vk, VkCommandBuffer cb) {
    if (vkEndCommandBuffer(cb) != VK_SUCCESS) { vkFreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cb); return -1; }
    VkFenceCreateInfo fi = {0};
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    if (vkCreateFence(vk->device, &fi, NULL, &fence) != VK_SUCCESS) { vkFreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cb); return -1; }
    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    VkResult r = vkQueueSubmit(vk->queue, 1, &si, fence);
    if (r == VK_SUCCESS) r = vkWaitForFences(vk->device, 1, &fence, VK_TRUE, UINT64_MAX);
    vkDestroyFence(vk->device, fence, NULL);
    vkFreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cb);
    return r == VK_SUCCESS ? 0 : -1;
}

int nx_vk_wait_idle(NxVk *vk) { return vkDeviceWaitIdle(vk->device) == VK_SUCCESS ? 0 : -1; }

VkFormat nx_vk_pick_depth_format(const NxVk *vk) {
    static const VkFormat f[] = {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D16_UNORM};
    for (size_t i = 0; i < sizeof f / sizeof *f; i++) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(vk->physical, f[i], &p);
        if ((p.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
            (p.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return f[i];
    }
    return VK_FORMAT_UNDEFINED;
}

// ---------------------------------------------------------------------------
// Pipeline cache persistence
// ---------------------------------------------------------------------------
int nx_vk_pipeline_cache_load(NxVk *vk, const char *path) {
    void *data = NULL;
    size_t size = 0;
    VkPipelineCacheCreateInfo ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    if (path && !nx_read_file(path, &data, &size)) {
        if (size >= sizeof(VkPipelineCacheHeaderVersionOne)) {
            VkPipelineCacheHeaderVersionOne h;
            memcpy(&h, data, sizeof h);
            if (h.headerSize >= sizeof h && h.headerSize <= size &&
                h.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
                h.vendorID == vk->caps.vendor_id && h.deviceID == vk->caps.device_id &&
                memcmp(h.pipelineCacheUUID, vk->caps.props.pipelineCacheUUID, VK_UUID_SIZE) == 0) {
                ci.initialDataSize = size;
                ci.pInitialData = data;
                NX_LOGI("pipeline cache: loading %zu bytes for %s / %s", size,
                        vk->caps.device_name, vk->caps.driver_name);
            } else {
                NX_LOGW("pipeline cache %s has a stale or malformed device header; rebuilding", path);
            }
        } else {
            NX_LOGW("pipeline cache %s is truncated; rebuilding", path);
        }
    }
    VkResult r = vkCreatePipelineCache(vk->device, &ci, NULL, &vk->pipeline_cache);
    free(data);
    if (r != VK_SUCCESS) { NX_LOGE("vkCreatePipelineCache failed: %d", (int)r); vk->pipeline_cache = VK_NULL_HANDLE; return -1; }
    return 0;
}

int nx_vk_pipeline_cache_save(NxVk *vk, const char *path) {
    if (!vk->pipeline_cache || !path) return -1;
    size_t size = 0;
    if (vkGetPipelineCacheData(vk->device, vk->pipeline_cache, &size, NULL) != VK_SUCCESS || !size) return -1;
    void *data = malloc(size);
    if (!data) return -1;
    if (vkGetPipelineCacheData(vk->device, vk->pipeline_cache, &size, data) != VK_SUCCESS) { free(data); return -1; }
    char tmp[1240];
    int length = snprintf(tmp, sizeof tmp, "%s.XXXXXX", path);
    if (length < 0 || (size_t)length >= sizeof tmp) { free(data); return -1; }
    int fd = mkstemp(tmp);
    if (fd < 0) { free(data); return -1; }
    FILE *f = fdopen(fd, "wb");
    if (!f) { close(fd); remove(tmp); free(data); return -1; }
    size_t wrote = fwrite(data, 1, size, f);
    int flush = fclose(f);
    free(data);
    if (wrote != size || flush != 0 || rename(tmp, path) != 0) { remove(tmp); return -1; }
    NX_LOGI("pipeline cache: saved %zu bytes to %s", size, path);
    return 0;
}

// ---------------------------------------------------------------------------
// Presentation through the platform window's swapchain
// ---------------------------------------------------------------------------
int nx_vk_has_surface(const NxVk *vk) { return vk && vk->surface != VK_NULL_HANDLE; }

// Only the 8-bit window formats have interchangeable linear and sRGB views.
static VkFormat present_srgb_format(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    default: return VK_FORMAT_UNDEFINED;
    }
}

static VkFormat present_unorm_format(VkFormat srgb) {
    return srgb == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
}

// ---------------------------------------------------------------- HDR output (DM_HDR)
// The mode state machine of nvn_mtl.m's mtl_hdr_* (DM_HDR 0 off, 1 BT.2446 inverse tone map, 2 Game's HDR),
// with the Linux screen capability in place of EDR headroom: the surface offering a BT.2020 ST 2084 (PQ)
// format, and a peak from DM_HDR_PEAK (nits, default 1000). Only Game's HDR (mode 2, a game that renders PQ
// itself) has a present route here: the swapchain is created BT.2020/PQ and the present blit passes the
// guest's PQ codes through. BT.2446 (mode 1) has no shader route yet and presents SDR (logged once).
extern int dm_game_imports(const char *prefix);   // loader.c (core); weak below so vk-only tests link without it
#pragma weak dm_game_imports
static _Atomic int g_hdr_req = -1;
static _Atomic int g_hdr_vi_on;
static _Atomic int g_hdr_capable = -1;   // -1 unknown until probed at swapchain creation
static _Atomic int g_hdr_game_native = -1;
static float g_hdr_peak_nits;
static int hdr_mode_parse(const char *e) { return e && (!strcmp(e, "1") || !strcmp(e, "2")) ? e[0] - '0' : 0; }
static int hdr_mode(void) { int m = atomic_load_explicit(&g_hdr_req, memory_order_relaxed); return m >= 0 ? m : hdr_mode_parse(getenv("DM_HDR")); }
void mtl_hdr_set_requested(int mode) { atomic_store_explicit(&g_hdr_req, mode >= 0 && mode <= 2 ? mode : 0, memory_order_relaxed); }
int mtl_hdr_requested(void) { return hdr_mode(); }
int mtl_hdr_game_native(void) {
    int v = atomic_load(&g_hdr_game_native);
    if (v >= 0) return v;
    v = dm_game_imports && dm_game_imports("_ZN2nn2vi21QueryDisplayHdrStatus") != 0;
    int was = -1;
    atomic_compare_exchange_strong(&g_hdr_game_native, &was, v);
    return atomic_load(&g_hdr_game_native);
}
int mtl_hdr_mode_shown(int requested, int game_native) { return requested == 2 && !game_native ? 1 : requested >= 0 && requested <= 2 ? requested : 0; }
int mtl_hdr_mode_allowed(int mode, int game_native, int screen_edr) { return mode == 0 || (screen_edr && (mode == 1 || (mode == 2 && game_native))); }
int mtl_hdr_mode_next(int shown, int game_native, int screen_edr) {
    if (!screen_edr) return shown;
    for (int i = 1; i <= 3; i++) { int m = (shown + i) % 3; if (mtl_hdr_mode_allowed(m, game_native, screen_edr)) return m; }
    return shown;
}
int mtl_hdr_vi_answer(void) { return atomic_load_explicit(&g_hdr_vi_on, memory_order_relaxed); }
static float hdr_peak_nits(void) {
    if (!g_hdr_peak_nits) {
        const char *e = getenv("DM_HDR_PEAK");
        float v = e ? strtof(e, NULL) : 1000.0f;
        g_hdr_peak_nits = v >= 100 && v <= 10000 ? v : 1000.0f;
    }
    return g_hdr_peak_nits;
}
int mtl_hdr_vi(uint16_t *peak) {
    *peak = 0;
    int capable = atomic_load(&g_hdr_capable) == 1;
    int edr = capable && hdr_mode() == 2;
    atomic_store_explicit(&g_hdr_vi_on, edr, memory_order_relaxed);
    if (edr) *peak = (uint16_t)fmin(fmax(round(hdr_peak_nits()), 1), 10000);
    return edr;
}
static int hdr_shown_now(void) { return mtl_hdr_mode_shown(hdr_mode(), mtl_hdr_game_native()); }
static int hdr_capable_probe(NxVk *vk) {
    int cap = atomic_load(&g_hdr_capable);
    if (cap >= 0) return cap;
    cap = 0;
    if (vk && vk->surface) {
        uint32_t nf = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical, vk->surface, &nf, NULL);
        VkSurfaceFormatKHR *fmts = calloc(nf ? nf : 1, sizeof *fmts);
        if (fmts) {
            vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical, vk->surface, &nf, fmts);
            for (uint32_t i = 0; i < nf; i++)
                if (fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) { cap = 1; break; }
            free(fmts);
        }
    }
    atomic_store(&g_hdr_capable, cap);
    return cap;
}
static void hdr_set_metadata(NxVk *vk) {
    if (!vk->hdr_set_metadata || vk->swap_color_space != VK_COLOR_SPACE_HDR10_ST2084_EXT) return;
    VkHdrMetadataEXT md = {
        .sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT,
        .displayPrimaryRed = { 0.708f, 0.292f },
        .displayPrimaryGreen = { 0.170f, 0.797f },
        .displayPrimaryBlue = { 0.131f, 0.046f },
        .whitePoint = { 0.3127f, 0.3290f },
        .maxLuminance = hdr_peak_nits(),
        .minLuminance = 0.0f,
    };
    vk->hdr_set_metadata(vk->device, 1, &vk->swapchain, &md);
}

static int swap_create(NxVk *vk, int prefer_unorm) {
    if (!vk->surface) return 1;
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->physical, vk->surface, &caps) != VK_SUCCESS) return -1;
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical, vk->surface, &nf, NULL);
    VkSurfaceFormatKHR *fmts = calloc(nf ? nf : 1, sizeof *fmts);
    if (!fmts) return -1;
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical, vk->surface, &nf, fmts);
    static const VkFormat want[] = {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB,
                                    VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
    VkSurfaceFormatKHR chosen = nf ? fmts[0] : (VkSurfaceFormatKHR){VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    int shown = hdr_shown_now();
    if (shown == 1) {
        static int logged;
        if (!logged++) NX_LOGW("HDR: BT.2446 inverse tone mapping is not ported; presenting SDR (DM_HDR=2 needs a game that renders PQ itself)");
    }
    int want_hdr = 0;
    if (shown == 2 && hdr_capable_probe(vk)) {
        static const VkFormat hdr_want[] = { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32 };
        for (size_t w = 0; w < sizeof hdr_want / sizeof *hdr_want && !want_hdr; w++)
            for (uint32_t i = 0; i < nf; i++)
                if (fmts[i].format == hdr_want[w] && fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) { chosen = fmts[i]; want_hdr = 1; break; }
        if (!want_hdr) atomic_store(&g_hdr_capable, 0);   // no usable PQ format under this surface after all
    }
    for (size_t w = 0; !want_hdr && w < sizeof want / sizeof *want; w++) {
        VkFormat format = want[(w + (prefer_unorm ? 2 : 0)) % (sizeof want / sizeof *want)];
        for (uint32_t i = 0; i < nf; i++)
            if (fmts[i].format == format && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                chosen = fmts[i]; w = sizeof want / sizeof *want; break;
            }
    }
    free(fmts);
    uint32_t npm = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(vk->physical, vk->surface, &npm, NULL);
    VkPresentModeKHR *pms = calloc(npm ? npm : 1, sizeof *pms);
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    if (pms) {
        vkGetPhysicalDeviceSurfacePresentModesKHR(vk->physical, vk->surface, &npm, pms);
        int has_fifo = 0, has_mailbox = 0, has_immediate = 0, has_relaxed = 0;
        for (uint32_t i = 0; i < npm; i++) {
            if (pms[i] == VK_PRESENT_MODE_FIFO_KHR) has_fifo = 1;
            else if (pms[i] == VK_PRESENT_MODE_MAILBOX_KHR) has_mailbox = 1;
            else if (pms[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) has_immediate = 1;
            else if (pms[i] == VK_PRESENT_MODE_FIFO_RELAXED_KHR) has_relaxed = 1;
        }
        // Prefer MAILBOX (tear-free triple buffering without VSync acquire stalls
        // that fight hle_nvn.c's frame-step pacing); allow NX_VK_PRESENT_MODE override.
        const char *pm = nx_env("NX_VK_PRESENT_MODE");
        if (pm && !strcmp(pm, "fifo") && has_fifo) mode = VK_PRESENT_MODE_FIFO_KHR;
        else if (pm && !strcmp(pm, "immediate") && has_immediate) mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        else if (pm && !strcmp(pm, "relaxed") && has_relaxed) mode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
        else if (has_mailbox) mode = VK_PRESENT_MODE_MAILBOX_KHR;
        else if (has_relaxed) mode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
        else if (has_fifo) mode = VK_PRESENT_MODE_FIFO_KHR;
        else if (npm) mode = pms[0];
        free(pms);
    }
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        int w = 0, h = 0;
        NxWindow *win = (NxWindow *)vk->window;
        if (win) nx_window_size(win, &w, &h);
        if (w > 0 && h > 0) { extent.width = (uint32_t)w; extent.height = (uint32_t)h; }
        else { extent.width = 1280; extent.height = 720; }
        if (extent.width < caps.minImageExtent.width) extent.width = caps.minImageExtent.width;
        if (extent.height < caps.minImageExtent.height) extent.height = caps.minImageExtent.height;
        if (extent.width > caps.maxImageExtent.width) extent.width = caps.maxImageExtent.width;
        if (extent.height > caps.maxImageExtent.height) extent.height = caps.maxImageExtent.height;
    }
    if (!extent.width || !extent.height) return 1;   // minimized
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return -1;
    VkSwapchainCreateInfoKHR ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    ci.surface = vk->surface;
    ci.minImageCount = count;
    ci.imageFormat = chosen.format;
    ci.imageColorSpace = chosen.colorSpace;
    ci.imageExtent = extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        ci.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (nx_env("NX_VK_SWAP_DUMP") && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    vk->swap_usage = ci.imageUsage;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    if (vk->swapchain) {
        if (vkDeviceWaitIdle(vk->device) != VK_SUCCESS) return -1;
        swap_destroy(vk);
    }
    VkResult scr = vkCreateSwapchainKHR(vk->device, &ci, NULL, &vk->swapchain);
    if (scr != VK_SUCCESS) {
        NX_LOGE("vkCreateSwapchainKHR(%ux%u, format %d, %u images) failed: %d",
                extent.width, extent.height, (int)chosen.format, count, (int)scr);
        return -1;
    }
    uint32_t n = sizeof vk->swap_images / sizeof *vk->swap_images;
    if (vkGetSwapchainImagesKHR(vk->device, vk->swapchain, &n, vk->swap_images) != VK_SUCCESS || !n) {
        swap_destroy(vk);
        return -1;
    }
    vk->swap_count = n;
    vk->swap_format = chosen.format;
    vk->swap_color_space = chosen.colorSpace;
    vk->swap_color_space = chosen.colorSpace;
    vk->swap_extent = extent;
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < n; i++) {
        if (vkCreateSemaphore(vk->device, &si, NULL, &vk->swap_ready[i]) != VK_SUCCESS) {
            swap_destroy(vk);
            return -1;
        }
    }
    vk->swap_dirty = 0;
    vk->hdr_mode_applied = shown;
    hdr_set_metadata(vk);
    NX_LOGI("swapchain: %ux%u, format %d, %u images, mode %d, present fences %s",
            extent.width, extent.height, (int)chosen.format, n, (int)mode, vk->swap_maintenance ? "enabled" : "unavailable");
    return 0;
}


// A shader blit can read the compatible view required to preserve encoded
// window pixels, or apply a linear exposure adjustment. Clear the swapchain
// image black outside the letterbox rectangle.
static void expo_teardown(NxVk *vk) {
    fx_teardown(vk);
    if (vk->expo_pipe) vkDestroyPipeline(vk->device, vk->expo_pipe, NULL);
    if (vk->expo_layout) vkDestroyPipelineLayout(vk->device, vk->expo_layout, NULL);
    if (vk->expo_rp) vkDestroyRenderPass(vk->device, vk->expo_rp, NULL);
    if (vk->expo_pool) vkDestroyDescriptorPool(vk->device, vk->expo_pool, NULL);
    if (vk->expo_set_layout) vkDestroyDescriptorSetLayout(vk->device, vk->expo_set_layout, NULL);
    if (vk->expo_sampler) vkDestroySampler(vk->device, vk->expo_sampler, NULL);
    for (size_t i = 0; i < sizeof vk->expo_fbs / sizeof *vk->expo_fbs; i++) {
        if (vk->expo_fbs[i]) vkDestroyFramebuffer(vk->device, vk->expo_fbs[i], NULL);
        if (vk->expo_swap_views[i]) vkDestroyImageView(vk->device, vk->expo_swap_views[i], NULL);
        vk->expo_fbs[i] = VK_NULL_HANDLE;
        vk->expo_swap_views[i] = VK_NULL_HANDLE;
    }
    for (size_t i = 0; i < sizeof vk->present_slots / sizeof *vk->present_slots; i++) {
        NxVkPresentSlot *slot = &vk->present_slots[i];
        if (slot->expo_view) vkDestroyImageView(vk->device, slot->expo_view, NULL);
        slot->expo_view = VK_NULL_HANDLE;
    }
    vk->expo_pipe = VK_NULL_HANDLE;
    vk->expo_layout = VK_NULL_HANDLE;
    vk->expo_rp = VK_NULL_HANDLE;
    vk->expo_pool = VK_NULL_HANDLE;
    vk->expo_set_layout = VK_NULL_HANDLE;
    vk->expo_sampler = VK_NULL_HANDLE;
    for (size_t i = 0; i < sizeof vk->expo_sets / sizeof *vk->expo_sets; i++)
        vk->expo_sets[i] = VK_NULL_HANDLE;
    vk->expo_swapchain = VK_NULL_HANDLE;
    vk->expo_format = VK_FORMAT_UNDEFINED;
}

static int expo_setup(NxVk *vk) {
    if (vk->expo_failed) return -1;
    if (vk->expo_pipe && vk->expo_swapchain == vk->swapchain && vk->expo_format == vk->swap_format) return 0;
    if (vk->expo_pipe) expo_teardown(vk);
    if (!(vk->swap_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) { vk->expo_failed = 1; return -1; }
    VkDevice dev = vk->device;
    VkShaderModuleCreateInfo vsi = {0}, fsi = {0};
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    vsi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    vsi.codeSize = sizeof kPresentExposureVertSpv; vsi.pCode = kPresentExposureVertSpv;
    fsi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    fsi.codeSize = sizeof kPresentExposureFragSpv; fsi.pCode = kPresentExposureFragSpv;
    int ok = vkCreateShaderModule(dev, &vsi, NULL, &vs) == VK_SUCCESS &&
             vkCreateShaderModule(dev, &fsi, NULL, &fs) == VK_SUCCESS;
    if (ok) {
        VkAttachmentDescription att = {0};
        att.format = vk->swap_format;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkAttachmentReference cref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub = {0};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &cref;
        VkSubpassDependency deps[2] = {
            {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_DEPENDENCY_BY_REGION_BIT},
            {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0, VK_DEPENDENCY_BY_REGION_BIT},
        };
        VkRenderPassCreateInfo rpi = {0};
        rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rpi.attachmentCount = 1; rpi.pAttachments = &att;
        rpi.subpassCount = 1; rpi.pSubpasses = &sub;
        rpi.dependencyCount = 2; rpi.pDependencies = deps;
        ok = vkCreateRenderPass(dev, &rpi, NULL, &vk->expo_rp) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorSetLayoutBinding bind = {0};
        bind.binding = 0;
        bind.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bind.descriptorCount = 1;
        bind.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo dsl = {0};
        dsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dsl.bindingCount = 1; dsl.pBindings = &bind;
        VkDescriptorSetLayout setl = VK_NULL_HANDLE;
        ok = vkCreateDescriptorSetLayout(dev, &dsl, NULL, &setl) == VK_SUCCESS;
        if (ok) vk->expo_set_layout = setl;
        if (ok) {
            VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48};
            VkPipelineLayoutCreateInfo pli = {0};
            pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            pli.setLayoutCount = 1; pli.pSetLayouts = &setl;
            pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
            ok = vkCreatePipelineLayout(dev, &pli, NULL, &vk->expo_layout) == VK_SUCCESS;
            VkPipelineShaderStageCreateInfo stages[2] = {{0}, {0}};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vs; stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = fs; stages[1].pName = "main";
            VkPipelineVertexInputStateCreateInfo vi = {0};
            vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            VkPipelineInputAssemblyStateCreateInfo ia = {0};
            ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkPipelineViewportStateCreateInfo vp = {0};
            vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
            vp.viewportCount = 1; vp.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo rs = {0};
            rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            rs.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo ms = {0};
            ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineColorBlendAttachmentState cba = {0};
            cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            VkPipelineColorBlendStateCreateInfo cb = {0};
            cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            cb.attachmentCount = 1; cb.pAttachments = &cba;
            VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dy = {0};
            dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
            dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
            VkGraphicsPipelineCreateInfo gpi = {0};
            gpi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            gpi.stageCount = 2; gpi.pStages = stages;
            gpi.pVertexInputState = &vi; gpi.pInputAssemblyState = &ia;
            gpi.pViewportState = &vp; gpi.pRasterizationState = &rs;
            gpi.pMultisampleState = &ms; gpi.pColorBlendState = &cb;
            gpi.pDynamicState = &dy;
            gpi.layout = vk->expo_layout;
            gpi.renderPass = vk->expo_rp;
            gpi.subpass = 0;
            ok = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpi, NULL, &vk->expo_pipe) == VK_SUCCESS;
            VkDescriptorPoolSize psz = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4};
            VkDescriptorPoolCreateInfo pool = {0};
            pool.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            pool.maxSets = 4;
            pool.poolSizeCount = 1; pool.pPoolSizes = &psz;
            ok = ok && vkCreateDescriptorPool(dev, &pool, NULL, &vk->expo_pool) == VK_SUCCESS;
            if (ok) {
                VkDescriptorSetAllocateInfo ai = {0};
                ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                ai.descriptorPool = vk->expo_pool;
                ai.descriptorSetCount = 1; ai.pSetLayouts = &setl;
                for (size_t si = 0; si < sizeof vk->expo_sets / sizeof *vk->expo_sets && ok; si++)
                    ok = vkAllocateDescriptorSets(dev, &ai, &vk->expo_sets[si]) == VK_SUCCESS;
            }
        }
    }
    if (ok) {
        VkSamplerCreateInfo si = {0};
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        si.magFilter = VK_FILTER_LINEAR; si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.maxAnisotropy = 1.0f;
        si.maxLod = 0.0f;
        ok = vkCreateSampler(dev, &si, NULL, &vk->expo_sampler) == VK_SUCCESS;
    }
    if (vs) vkDestroyShaderModule(dev, vs, NULL);
    if (fs) vkDestroyShaderModule(dev, fs, NULL);
    if (!ok) {
        expo_teardown(vk);
        vk->expo_failed = 1;
        NX_LOGW("exposure present setup failed; falling back to the blit");
        return -1;
    }
    for (uint32_t i = 0; i < vk->swap_count && i < 8; i++) {
        VkImageViewCreateInfo vinfo = {0};
        vinfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vinfo.image = vk->swap_images[i];
        vinfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vinfo.format = vk->swap_format;
        vinfo.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(dev, &vinfo, NULL, &vk->expo_swap_views[i]) != VK_SUCCESS) { expo_teardown(vk); vk->expo_failed = 1; return -1; }
        VkFramebufferCreateInfo fbi = {0};
        fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbi.renderPass = vk->expo_rp;
        fbi.attachmentCount = 1; fbi.pAttachments = &vk->expo_swap_views[i];
        fbi.width = vk->swap_extent.width; fbi.height = vk->swap_extent.height;
        fbi.layers = 1;
        if (vkCreateFramebuffer(dev, &fbi, NULL, &vk->expo_fbs[i]) != VK_SUCCESS) { expo_teardown(vk); vk->expo_failed = 1; return -1; }
    }
    vk->expo_swapchain = vk->swapchain;
    vk->expo_format = vk->swap_format;
    return 0;
}

void nx_vk_set_present_exposure(NxVk *vk, float exposure) {
    if (vk) vk->present_exposure = exposure;
}

// ---------------------------------------------------------------- present upscalers
// The presented picture is scaled with a spatial filter chosen by
// DM_PRESENT_UPSCALE: standard (bilinear blit, default), nearest, bicubic
// (Catmull-Rom in nine bilinear reads, clamped to the source crop) or fsr1
// (AMD FidelityFX Super Resolution 1: EASU into a per-slot intermediate image,
// then RCAS with DM_PRESENT_SHARPNESS stops). Bicubic and FSR 1 only run when
// the picture is enlarged; exposure, HDR, non-8-bit and encoded-view cases
// that cannot use the shader fall back to the existing blit/exposure present.
// The env variables are live (read at every present).
enum { PF_STANDARD, PF_NEAREST, PF_BICUBIC, PF_FSR1 };
static const char *const g_pf_name[] = {"standard", "nearest", "bicubic", "fsr1"};

static int present_upscale_filter(float *sharpness_out) {
    const char *e = nx_env("DM_PRESENT_UPSCALE");
    int f = PF_STANDARD;
    static char warned_bad[32];
    if (e && *e) {
        if (!strcasecmp(e, "off") || !strcasecmp(e, "standard") || !strcasecmp(e, "bilinear") || !strcasecmp(e, "linear") || !strcmp(e, "0")) f = PF_STANDARD;
        else if (!strcasecmp(e, "nearest") || !strcasecmp(e, "point") || !strcmp(e, "1")) f = PF_NEAREST;
        else if (!strcasecmp(e, "bicubic") || !strcasecmp(e, "catmull-rom") || !strcasecmp(e, "catmullrom") || !strcmp(e, "2")) f = PF_BICUBIC;
        else if (!strcasecmp(e, "fsr1") || !strcasecmp(e, "fsr") || !strcasecmp(e, "amd-fsr1") || !strcasecmp(e, "amd_fsr1") || !strcmp(e, "3")) f = PF_FSR1;
        else {
            if (strncmp(warned_bad, e, sizeof warned_bad - 1)) {
                snprintf(warned_bad, sizeof warned_bad, "%s", e);
                if (!strcasecmp(e, "metalfx")) NX_LOGW("present upscaler: MetalFX is not available on Honeykrisp; using standard scaling");
                else NX_LOGW("present upscaler: %s is not off/standard, nearest, bicubic or fsr1; using standard scaling", e);
            }
            f = PF_STANDARD;
        }
    }
    float sharp = 0.25f;
    const char *s = nx_env("DM_PRESENT_SHARPNESS");
    if (s && *s) {
        char *end = NULL;
        float v = strtof(s, &end);
        if (end != s && isfinite(v)) sharp = v;
        else NX_LOGW("present sharpness: %s is not a number; using 0.25 stops", s);
    }
    if (sharp < 0.0f) sharp = 0.0f;
    if (sharp > 2.0f) sharp = 2.0f;
    if (sharpness_out) *sharpness_out = sharp;
    static int logged = -1;
    if (logged != f) {
        logged = f;
        if (f == PF_FSR1) NX_LOGI("present upscaler: fsr1 (EASU + RCAS, sharpness %.2f stops)", sharp);
        else NX_LOGI("present upscaler: %s", g_pf_name[f]);
    }
    return f;
}

static uint32_t fx_float_bits(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static void fx_slot_clear(NxVk *vk, NxVkPresentSlot *slot) {
    if (!vk || !vk->device || !slot) return;
    if (slot->up_mid_fb) vkDestroyFramebuffer(vk->device, slot->up_mid_fb, NULL);
    if (slot->up_mid_view) vkDestroyImageView(vk->device, slot->up_mid_view, NULL);
    if (slot->up_mid) nx_vk_destroy_image(vk, slot->up_mid, slot->up_mid_mem);
    if (slot->up_src_view) vkDestroyImageView(vk->device, slot->up_src_view, NULL);
    slot->up_mid_fb = VK_NULL_HANDLE;
    slot->up_mid_view = VK_NULL_HANDLE;
    slot->up_mid = VK_NULL_HANDLE;
    slot->up_mid_mem = VK_NULL_HANDLE;
    slot->up_src_view = VK_NULL_HANDLE;
    slot->up_mid_w = slot->up_mid_h = 0;
}

static void fx_teardown(NxVk *vk) {
    if (!vk) return;
    if (vk->device) {
        if (vk->fx_bic_pipe) vkDestroyPipeline(vk->device, vk->fx_bic_pipe, NULL);
        if (vk->fx_easu_pipe) vkDestroyPipeline(vk->device, vk->fx_easu_pipe, NULL);
        if (vk->fx_rcas_pipe) vkDestroyPipeline(vk->device, vk->fx_rcas_pipe, NULL);
        if (vk->fx_mid_rp) vkDestroyRenderPass(vk->device, vk->fx_mid_rp, NULL);
        if (vk->fx_pool) vkDestroyDescriptorPool(vk->device, vk->fx_pool, NULL);
        if (vk->fx_layout) vkDestroyPipelineLayout(vk->device, vk->fx_layout, NULL);
        if (vk->fx_set_layout) vkDestroyDescriptorSetLayout(vk->device, vk->fx_set_layout, NULL);
        for (size_t i = 0; i < sizeof vk->present_slots / sizeof *vk->present_slots; i++)
            fx_slot_clear(vk, &vk->present_slots[i]);
    }
    vk->fx_bic_pipe = vk->fx_easu_pipe = vk->fx_rcas_pipe = VK_NULL_HANDLE;
    vk->fx_mid_rp = VK_NULL_HANDLE;
    vk->fx_pool = VK_NULL_HANDLE;
    vk->fx_layout = VK_NULL_HANDLE;
    vk->fx_set_layout = VK_NULL_HANDLE;
    memset(vk->fx_sets, 0, sizeof vk->fx_sets);
    vk->fx_ready = 0;
    vk->fx_swapchain = VK_NULL_HANDLE;
    vk->fx_format = VK_FORMAT_UNDEFINED;
}

static int fx_make_pipeline(NxVk *vk, const uint32_t *frag, size_t frag_size, VkRenderPass rp, VkPipeline *out) {
    *out = VK_NULL_HANDLE;
    VkShaderModule vs = nx_vk_shader_module(vk, kPresentExposureVertSpv, sizeof kPresentExposureVertSpv);
    VkShaderModule fs = nx_vk_shader_module(vk, frag, frag_size);
    int ok = vs && fs;
    if (ok) {
        VkPipelineShaderStageCreateInfo stages[2] = {{0}, {0}};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vs; stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = fs; stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = 1; vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState cba = {0};
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1; cb.pAttachments = &cba;
        VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo gpi = {0};
        gpi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        gpi.stageCount = 2; gpi.pStages = stages;
        gpi.pVertexInputState = &vi; gpi.pInputAssemblyState = &ia;
        gpi.pViewportState = &vp; gpi.pRasterizationState = &rs;
        gpi.pMultisampleState = &ms; gpi.pColorBlendState = &cb;
        gpi.pDynamicState = &dy;
        gpi.layout = vk->fx_layout;
        gpi.renderPass = rp;
        gpi.subpass = 0;
        if (vkCreateGraphicsPipelines(vk->device, vk->pipeline_cache, 1, &gpi, NULL, out) != VK_SUCCESS) *out = VK_NULL_HANDLE;
    }
    if (vs) vkDestroyShaderModule(vk->device, vs, NULL);
    if (fs) vkDestroyShaderModule(vk->device, fs, NULL);
    return *out ? 0 : -1;
}

static int fx_setup(NxVk *vk) {
    if (vk->fx_ready && vk->fx_swapchain == vk->swapchain && vk->fx_format == vk->swap_format) return 0;
    if (vk->fx_swapchain || vk->fx_format || vk->fx_ready) fx_teardown(vk);
    if (expo_setup(vk) != 0) return -1;
    VkDevice dev = vk->device;
    VkResult r;
    VkDescriptorSetLayoutBinding bind = {0};
    bind.binding = 0;
    bind.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bind.descriptorCount = 1;
    bind.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dsl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl.bindingCount = 1; dsl.pBindings = &bind;
    r = vkCreateDescriptorSetLayout(dev, &dsl, NULL, &vk->fx_set_layout);
    if (r != VK_SUCCESS) goto fail;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 80};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1; pli.pSetLayouts = &vk->fx_set_layout;
    pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
    r = vkCreatePipelineLayout(dev, &pli, NULL, &vk->fx_layout);
    if (r != VK_SUCCESS) goto fail;
    VkDescriptorPoolSize psz = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8};
    VkDescriptorPoolCreateInfo pool = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = 8; pool.poolSizeCount = 1; pool.pPoolSizes = &psz;
    r = vkCreateDescriptorPool(dev, &pool, NULL, &vk->fx_pool);
    if (r != VK_SUCCESS) goto fail;
    VkDescriptorSet sets[8];
    for (int i = 0; i < 8; i++) sets[i] = VK_NULL_HANDLE;
    VkDescriptorSetLayout layouts[8];
    for (int i = 0; i < 8; i++) layouts[i] = vk->fx_set_layout;
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = vk->fx_pool;
    ai.descriptorSetCount = 8;
    ai.pSetLayouts = layouts;
    r = vkAllocateDescriptorSets(dev, &ai, sets);
    if (r != VK_SUCCESS) goto fail;
    for (int s = 0; s < 4; s++) {
        vk->fx_sets[s][0] = sets[2 * s];
        vk->fx_sets[s][1] = sets[2 * s + 1];
    }
    VkAttachmentDescription att = {0};
    att.format = VK_FORMAT_R8G8B8A8_UNORM;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkAttachmentReference cref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {0};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &cref;
    VkSubpassDependency deps[2] = {
        {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_DEPENDENCY_BY_REGION_BIT},
        {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT},
    };
    VkRenderPassCreateInfo rpi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1; rpi.pAttachments = &att;
    rpi.subpassCount = 1; rpi.pSubpasses = &sub;
    rpi.dependencyCount = 2; rpi.pDependencies = deps;
    r = vkCreateRenderPass(dev, &rpi, NULL, &vk->fx_mid_rp);
    if (r != VK_SUCCESS) goto fail;
    if (fx_make_pipeline(vk, kPresentBicubicFragSpv, sizeof kPresentBicubicFragSpv, vk->expo_rp, &vk->fx_bic_pipe) != 0 ||
        fx_make_pipeline(vk, kPresentFsrEasuFragSpv, sizeof kPresentFsrEasuFragSpv, vk->fx_mid_rp, &vk->fx_easu_pipe) != 0 ||
        fx_make_pipeline(vk, kPresentFsrRcasFragSpv, sizeof kPresentFsrRcasFragSpv, vk->expo_rp, &vk->fx_rcas_pipe) != 0)
        goto fail;
    vk->fx_ready = 1;
    vk->fx_swapchain = vk->swapchain;
    vk->fx_format = vk->swap_format;
    return 0;
fail:
    NX_LOGW("present upscaler setup failed; using standard scaling");
    fx_teardown(vk);
    return -1;
}

static int fx_prepare_mid(NxVk *vk, NxVkPresentSlot *slot, uint32_t w, uint32_t h) {
    if (slot->up_mid && slot->up_mid_view && slot->up_mid_fb && slot->up_mid_w == w && slot->up_mid_h == h) return 1;
    if (slot->up_mid_fb) { vkDestroyFramebuffer(vk->device, slot->up_mid_fb, NULL); slot->up_mid_fb = VK_NULL_HANDLE; }
    if (slot->up_mid_view) { vkDestroyImageView(vk->device, slot->up_mid_view, NULL); slot->up_mid_view = VK_NULL_HANDLE; }
    if (slot->up_mid) { nx_vk_destroy_image(vk, slot->up_mid, slot->up_mid_mem); slot->up_mid = VK_NULL_HANDLE; slot->up_mid_mem = VK_NULL_HANDLE; }
    slot->up_mid_w = slot->up_mid_h = 0;
    if (nx_vk_create_image(vk, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, (VkExtent3D){w, h, 1}, 1, 1, 1,
                           VK_IMAGE_TILING_OPTIMAL, 0,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, &slot->up_mid, &slot->up_mid_mem) != 0)
        return 0;
    VkImageViewCreateInfo vinfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vinfo.image = slot->up_mid;
    vinfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vinfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    vinfo.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(vk->device, &vinfo, NULL, &slot->up_mid_view) != VK_SUCCESS) goto fail;
    VkFramebufferCreateInfo fbi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fbi.renderPass = vk->fx_mid_rp;
    fbi.attachmentCount = 1; fbi.pAttachments = &slot->up_mid_view;
    fbi.width = w; fbi.height = h; fbi.layers = 1;
    if (vkCreateFramebuffer(vk->device, &fbi, NULL, &slot->up_mid_fb) != VK_SUCCESS) goto fail;
    slot->up_mid_w = w;
    slot->up_mid_h = h;
    return 1;
fail:
    fx_slot_clear(vk, slot);
    return 0;
}

static int fx_prepare_src_view(NxVk *vk, NxVkPresentSlot *slot, VkImage src, VkFormat src_format, VkFormat view_format) {
    if (slot->up_src_view) { vkDestroyImageView(vk->device, slot->up_src_view, NULL); slot->up_src_view = VK_NULL_HANDLE; }
    VkImageViewUsageCreateInfo usage = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usage.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImageViewCreateInfo vinfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vinfo.image = src;
    vinfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vinfo.format = view_format;
    vinfo.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (view_format != src_format) vinfo.pNext = &usage;
    if (vkCreateImageView(vk->device, &vinfo, NULL, &slot->up_src_view) != VK_SUCCESS) {
        slot->up_src_view = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static void fx_update_set(NxVk *vk, VkDescriptorSet set, VkImageView view) {
    VkDescriptorImageInfo di = {vk->expo_sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &di;
    vkUpdateDescriptorSets(vk->device, 1, &w, 0, NULL);
}

static void fx_draw_swap(NxVk *vk, VkCommandBuffer cb, uint32_t index, VkPipeline pipe,
                         VkDescriptorSet set, const uint32_t pc[16], int32_t dx, int32_t dy, int32_t dw, int32_t dh) {
    VkClearValue clear = {{{0.0f, 0.0f, 0.0f, 1.0f}}};
    VkRenderPassBeginInfo rpb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rpb.renderPass = vk->expo_rp;
    rpb.framebuffer = vk->expo_fbs[index];
    rpb.renderArea = (VkRect2D){{0, 0}, vk->swap_extent};
    rpb.clearValueCount = 1;
    rpb.pClearValues = &clear;
    vkCmdBeginRenderPass(cb, &rpb, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp = {(float)dx, (float)dy, (float)dw, (float)dh, 0.0f, 1.0f};
    VkRect2D sc = {{dx, dy}, {(uint32_t)dw, (uint32_t)dh}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vk->fx_layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, vk->fx_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
}

// ---------------------------------------------------------------- stats overlay (OSD)
// Top-right in-game stats panel: FPS (one-second rolling average), process
// CPU% (100% = all logical CPUs), GPU busy% and resident memory. Enabled for
// windowed presentation by default; NX_OSD=0 disables it. The panel is a
// 256x160 UNORM texture refreshed four times a second, drawn after the game
// image with one alpha-blended pass.
#define OSD_TEX_W 256
#define OSD_TEX_H 160
#define OSD_LINES 4
#define OSD_COLS 12

static const uint8_t g_osd_font[64][7] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x1f, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x0c}, {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10},
    {0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e}, {0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e},
    {0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f}, {0x1f, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0e},
    {0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02}, {0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e},
    {0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e}, {0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e}, {0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c},
    {0x00, 0x0c, 0x0c, 0x00, 0x00, 0x0c, 0x0c}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11},
    {0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e}, {0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e},
    {0x1e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1e}, {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f},
    {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10}, {0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f},
    {0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}, {0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e},
    {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0c}, {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f}, {0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11},
    {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, {0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e},
    {0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10}, {0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d},
    {0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11}, {0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e},
    {0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e},
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04}, {0x11, 0x11, 0x11, 0x15, 0x15, 0x1b, 0x11},
    {0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11}, {0x11, 0x11, 0x0a, 0x04, 0x04, 0x04, 0x04},
    {0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
};

extern uint64_t nvn_gpu_busy_ns(void) __attribute__((weak));

typedef struct {
    int failed;
    VkImage image;
    VkDeviceMemory image_mem;
    VkImageView view;
    VkImageLayout image_layout;
    VkSampler sampler;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout pipe_layout;
    VkDescriptorPool desc_pool;
    VkDescriptorSet desc_set;
    VkPipeline pipe;
    VkRenderPass rp;
    VkFramebuffer fbs[8];
    VkImageView swap_views[8];
    VkSwapchainKHR swapchain;
    VkFormat swap_format;
    uint32_t swap_count;
    int scale;
    uint32_t panel_w, panel_h, margin;
    uint8_t pixels[OSD_TEX_W * OSD_TEX_H * 4];
    int dirty, uploaded;
    uint64_t frames, frames_prev, t_prev, cpu_prev, gpu_prev, next_sample;
    uint64_t fps_frames[4], fps_dt[4];
    int fps_next;
    uint64_t rss_bytes;
    int have_prev, have_gpu;
    double fps, cpu_pct, gpu_pct;
    char lines[OSD_LINES][32];
} osd_state;

static int osd_cpu_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

static uint64_t osd_cpu_ns(void) {
    FILE *f = fopen("/proc/self/stat", "r");
    if (!f) return 0;
    char buf[512];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    if (!n) return 0;
    buf[n] = 0;
    char *p = strrchr(buf, ')');
    if (!p || p[1] != ' ') return 0;
    p += 2;
    char *save = NULL;
    if (!strtok_r(p, " ", &save)) return 0;   // state
    unsigned long long utime = 0, stime = 0;
    for (int i = 0; i <= 11; i++) {
        char *t = strtok_r(NULL, " ", &save);
        if (!t) return 0;
        if (i == 10) utime = strtoull(t, NULL, 10);
        else if (i == 11) stime = strtoull(t, NULL, 10);
    }
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) hz = 100;
    return (utime + stime) * 1000000000ull / (unsigned long long)hz;
}

static uint64_t osd_rss_bytes(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    unsigned long long size = 0, res = 0;
    int ok = fscanf(f, "%llu %llu", &size, &res) == 2;
    fclose(f);
    if (!ok) return 0;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    return res * (uint64_t)ps;
}

static void osd_pixel(osd_state *o, int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if ((unsigned)x >= OSD_TEX_W || (unsigned)y >= OSD_TEX_H) return;
    uint8_t *p = o->pixels + ((size_t)y * OSD_TEX_W + (size_t)x) * 4;
    p[0] = r; p[1] = g; p[2] = b; p[3] = a;
}

static void osd_fill(osd_state *o, int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) osd_pixel(o, x, y, r, g, b, a);
}

static void osd_draw_text(osd_state *o) {
    int scale = o->scale;
    if (scale < 1) scale = 1;
    if (scale > 3) scale = 3;
    o->scale = scale;
    int pad = 4 * scale;
    o->panel_w = (uint32_t)((OSD_COLS * 6 + 8) * scale);
    o->panel_h = (uint32_t)((OSD_LINES * 9 + 8) * scale);
    o->margin = (uint32_t)(8 * scale);
    memset(o->pixels, 0, sizeof o->pixels);
    osd_fill(o, 0, 0, (int)o->panel_w, (int)o->panel_h, 10, 12, 16, 190);
    for (int row = 0; row < OSD_LINES; row++) {
        const char *s = o->lines[row];
        for (int col = 0; col < OSD_COLS && s[col]; col++) {
            unsigned char ch = (unsigned char)s[col];
            if (ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 32);
            if (ch < 32 || ch > 95) continue;
            const uint8_t *glyph = g_osd_font[ch - 32];
            int gx0 = pad + col * 6 * scale, gy0 = pad + row * 9 * scale;
            for (int gy = 0; gy < 7; gy++)
                for (int gx = 0; gx < 5; gx++)
                    if (glyph[gy] & (1u << (4 - gx)))
                        osd_fill(o, gx0 + gx * scale, gy0 + gy * scale,
                                 gx0 + (gx + 1) * scale, gy0 + (gy + 1) * scale, 245, 245, 245, 255);
        }
    }
    o->dirty = 1;
}

static void osd_set_text(osd_state *o, int force) {
    char nl[OSD_LINES][32];
    snprintf(nl[0], sizeof nl[0], "FPS %.1f", o->fps);
    snprintf(nl[1], sizeof nl[1], "CPU %.0f%%", o->cpu_pct);
    if (o->have_gpu) snprintf(nl[2], sizeof nl[2], "GPU %.0f%%", o->gpu_pct);
    else snprintf(nl[2], sizeof nl[2], "GPU --%%");
    if (o->rss_bytes >= (1ull << 30))
        snprintf(nl[3], sizeof nl[3], "MEM %.1f GB", (double)o->rss_bytes / 1073741824.0);
    else
        snprintf(nl[3], sizeof nl[3], "MEM %.0f MB", (double)o->rss_bytes / 1048576.0);
    int changed = force;
    for (int i = 0; i < OSD_LINES; i++) {
        if (strcmp(nl[i], o->lines[i])) {
            memcpy(o->lines[i], nl[i], sizeof nl[i]);
            changed = 1;
        }
    }
    if (changed) osd_draw_text(o);
}

static void osd_observe(NxVk *vk, osd_state *o, uint64_t now) {
    int scale = vk->swap_extent.height >= 1000 ? 3 : vk->swap_extent.height >= 500 ? 2 : 1;
    int force = scale != o->scale;
    o->scale = scale;
    o->frames++;
    uint64_t cpu = osd_cpu_ns();
    uint64_t gpu = 0;
    int have_gpu = nvn_gpu_busy_ns ? (gpu = nvn_gpu_busy_ns(), 1) : 0;
    if (!o->have_prev) {
        o->have_prev = 1;
        o->t_prev = now;
        o->frames_prev = o->frames;
        o->cpu_prev = cpu;
        o->gpu_prev = gpu;
        o->have_gpu = have_gpu;
        o->rss_bytes = osd_rss_bytes();
        o->next_sample = now + 250000000ull;
        memset(o->fps_frames, 0, sizeof o->fps_frames);
        memset(o->fps_dt, 0, sizeof o->fps_dt);
        o->fps_next = 0;
        osd_set_text(o, 1);
        return;
    }
    if (force) osd_draw_text(o);
    if (now < o->next_sample) return;
    uint64_t dt = now - o->t_prev;
    if (dt < 50000000ull) return;
    uint64_t df = o->frames - o->frames_prev;
    // Report a one-second rolling average (four 250 ms buckets) so a single
    // late frame or a brief hold-2 stretch does not blink the readout to 30.
    o->fps_frames[o->fps_next] = df;
    o->fps_dt[o->fps_next] = dt;
    o->fps_next = (o->fps_next + 1) % 4;
    uint64_t fsum = 0, dsum = 0;
    for (int i = 0; i < 4; i++) { fsum += o->fps_frames[i]; dsum += o->fps_dt[i]; }
    o->fps = dsum ? (double)fsum * 1e9 / (double)dsum : (double)df * 1e9 / (double)dt;
    uint64_t dc = cpu >= o->cpu_prev ? cpu - o->cpu_prev : 0;
    o->cpu_pct = 100.0 * (double)dc / ((double)dt * (double)osd_cpu_count());
    if (o->cpu_pct > 100.0) o->cpu_pct = 100.0;
    if (have_gpu) {
        uint64_t dg = gpu >= o->gpu_prev ? gpu - o->gpu_prev : 0;
        double g = 100.0 * (double)dg / (double)dt;
        if (g < 0.0) g = 0.0;
        if (g > 100.0) g = 100.0;
        o->gpu_pct = g;
    } else o->gpu_pct = 0;
    o->have_gpu = have_gpu;
    o->rss_bytes = osd_rss_bytes();
    o->t_prev = now;
    o->frames_prev = o->frames;
    o->cpu_prev = cpu;
    o->gpu_prev = gpu;
    o->next_sample = now + 250000000ull;
    osd_set_text(o, force);
}

static void osd_swap_teardown(NxVk *vk) {
    osd_state *o = vk ? (osd_state *)vk->osd : NULL;
    if (!o) return;
    if (vk->device) {
        if (o->pipe) vkDestroyPipeline(vk->device, o->pipe, NULL);
        if (o->rp) vkDestroyRenderPass(vk->device, o->rp, NULL);
        for (int i = 0; i < 8; i++) {
            if (o->fbs[i]) vkDestroyFramebuffer(vk->device, o->fbs[i], NULL);
            if (o->swap_views[i]) vkDestroyImageView(vk->device, o->swap_views[i], NULL);
        }
    }
    o->pipe = VK_NULL_HANDLE;
    o->rp = VK_NULL_HANDLE;
    for (int i = 0; i < 8; i++) { o->fbs[i] = VK_NULL_HANDLE; o->swap_views[i] = VK_NULL_HANDLE; }
    o->swapchain = VK_NULL_HANDLE;
    o->swap_format = VK_FORMAT_UNDEFINED;
    o->swap_count = 0;
}

static void osd_destroy(NxVk *vk) {
    osd_state *o = vk ? (osd_state *)vk->osd : NULL;
    if (!o) return;
    osd_swap_teardown(vk);
    if (vk->device) {
        if (o->desc_pool) vkDestroyDescriptorPool(vk->device, o->desc_pool, NULL);
        if (o->pipe_layout) vkDestroyPipelineLayout(vk->device, o->pipe_layout, NULL);
        if (o->set_layout) vkDestroyDescriptorSetLayout(vk->device, o->set_layout, NULL);
        if (o->sampler) vkDestroySampler(vk->device, o->sampler, NULL);
        if (o->view) vkDestroyImageView(vk->device, o->view, NULL);
        if (o->image) nx_vk_destroy_image(vk, o->image, o->image_mem);
    }
    free(o);
    vk->osd = NULL;
}

static int osd_base_init(NxVk *vk, osd_state *o) {
    if (o->image) return 0;
    VkDevice dev = vk->device;
    if (nx_vk_create_image(vk, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                           (VkExtent3D){OSD_TEX_W, OSD_TEX_H, 1}, 1, 1, 1,
                           VK_IMAGE_TILING_OPTIMAL, 0,
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, &o->image, &o->image_mem) != 0)
        return -1;
    VkImageViewCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = o->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    if (vkCreateImageView(dev, &vi, NULL, &o->view) != VK_SUCCESS) return -1;
    VkSamplerCreateInfo si = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxAnisotropy = 1.0f, .maxLod = 0.0f,
    };
    if (vkCreateSampler(dev, &si, NULL, &o->sampler) != VK_SUCCESS) return -1;
    VkDescriptorSetLayoutBinding bind = {
        .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorSetLayoutCreateInfo dsl = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &bind,
    };
    if (vkCreateDescriptorSetLayout(dev, &dsl, NULL, &o->set_layout) != VK_SUCCESS) return -1;
    VkPushConstantRange pcr = {
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16,
    };
    VkPipelineLayoutCreateInfo pli = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &o->set_layout,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr,
    };
    if (vkCreatePipelineLayout(dev, &pli, NULL, &o->pipe_layout) != VK_SUCCESS) return -1;
    VkDescriptorPoolSize psz = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &psz,
    };
    if (vkCreateDescriptorPool(dev, &pool, NULL, &o->desc_pool) != VK_SUCCESS) return -1;
    VkDescriptorSetAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = o->desc_pool, .descriptorSetCount = 1, .pSetLayouts = &o->set_layout,
    };
    if (vkAllocateDescriptorSets(dev, &ai, &o->desc_set) != VK_SUCCESS) return -1;
    VkDescriptorImageInfo di = {o->sampler, o->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wds = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = o->desc_set, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &di,
    };
    vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);
    o->image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return 0;
}

static int osd_swap_prepare(NxVk *vk, osd_state *o) {
    if (o->rp && o->swapchain == vk->swapchain) return 0;
    osd_swap_teardown(vk);
    if (osd_base_init(vk, o) != 0) return -1;
    VkDevice dev = vk->device;
    VkShaderModuleCreateInfo vsi = {0}, fsi = {0};
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    vsi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    vsi.codeSize = sizeof kPresentOverlayVertSpv; vsi.pCode = kPresentOverlayVertSpv;
    fsi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    fsi.codeSize = sizeof kPresentOverlayFragSpv; fsi.pCode = kPresentOverlayFragSpv;
    int ok = vkCreateShaderModule(dev, &vsi, NULL, &vs) == VK_SUCCESS &&
             vkCreateShaderModule(dev, &fsi, NULL, &fs) == VK_SUCCESS;
    if (ok) {
        VkAttachmentDescription att = {0};
        att.format = vk->swap_format;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkAttachmentReference cref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub = {0};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1; sub.pColorAttachments = &cref;
        VkSubpassDependency deps[2] = {
            {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
             VK_DEPENDENCY_BY_REGION_BIT},
            {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0,
             VK_DEPENDENCY_BY_REGION_BIT},
        };
        VkRenderPassCreateInfo rpi = {0};
        rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rpi.attachmentCount = 1; rpi.pAttachments = &att;
        rpi.subpassCount = 1; rpi.pSubpasses = &sub;
        rpi.dependencyCount = 2; rpi.pDependencies = deps;
        ok = vkCreateRenderPass(dev, &rpi, NULL, &o->rp) == VK_SUCCESS;
    }
    if (ok) {
        VkPipelineShaderStageCreateInfo stages[2] = {{0}, {0}};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vs; stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = fs; stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vi = {0};
        vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        VkPipelineInputAssemblyStateCreateInfo ia = {0};
        ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp = {0};
        vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vp.viewportCount = 1; vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs = {0};
        rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms = {0};
        ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState cba = {0};
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        cba.colorBlendOp = VK_BLEND_OP_ADD;
        cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        cba.alphaBlendOp = VK_BLEND_OP_ADD;
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb = {0};
        cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = 1; cb.pAttachments = &cba;
        VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy = {0};
        dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo gpi = {0};
        gpi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        gpi.stageCount = 2; gpi.pStages = stages;
        gpi.pVertexInputState = &vi; gpi.pInputAssemblyState = &ia;
        gpi.pViewportState = &vp; gpi.pRasterizationState = &rs;
        gpi.pMultisampleState = &ms; gpi.pColorBlendState = &cb;
        gpi.pDynamicState = &dy;
        gpi.layout = o->pipe_layout;
        gpi.renderPass = o->rp;
        gpi.subpass = 0;
        ok = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpi, NULL, &o->pipe) == VK_SUCCESS;
    }
    if (vs) vkDestroyShaderModule(dev, vs, NULL);
    if (fs) vkDestroyShaderModule(dev, fs, NULL);
    if (ok) {
        for (uint32_t i = 0; i < vk->swap_count && i < 8; i++) {
            VkImageViewCreateInfo vinfo = {0};
            vinfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            vinfo.image = vk->swap_images[i];
            vinfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vinfo.format = vk->swap_format;
            vinfo.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (vkCreateImageView(dev, &vinfo, NULL, &o->swap_views[i]) != VK_SUCCESS) { ok = 0; break; }
            VkFramebufferCreateInfo fbi = {0};
            fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            fbi.renderPass = o->rp;
            fbi.attachmentCount = 1; fbi.pAttachments = &o->swap_views[i];
            fbi.width = vk->swap_extent.width; fbi.height = vk->swap_extent.height;
            fbi.layers = 1;
            if (vkCreateFramebuffer(dev, &fbi, NULL, &o->fbs[i]) != VK_SUCCESS) { ok = 0; break; }
        }
    }
    if (!ok) {
        osd_swap_teardown(vk);
        NX_LOGW("stats overlay: Vulkan setup failed; overlay disabled");
        return -1;
    }
    o->swapchain = vk->swapchain;
    o->swap_format = vk->swap_format;
    o->swap_count = vk->swap_count;
    return 0;
}

static void osd_record_upload(NxVk *vk, osd_state *o, VkCommandBuffer cb, NxVkPresentSlot *slot) {
    if (!o->dirty) return;
    if (!slot->osd_buf) {
        if (nx_vk_create_buffer(vk, (VkDeviceSize)OSD_TEX_W * OSD_TEX_H * 4,
                                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                &slot->osd_buf, &slot->osd_mem, &slot->osd_map) != 0 || !slot->osd_map)
            return;
    }
    memcpy(slot->osd_map, o->pixels, sizeof o->pixels);
    VkImageMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = o->image;
    b.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (o->image_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &b);
    } else {
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &b);
    }
    VkBufferImageCopy c = {0};
    c.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = (VkExtent3D){OSD_TEX_W, OSD_TEX_H, 1};
    vkCmdCopyBufferToImage(cb, slot->osd_buf, o->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, NULL, 0, NULL, 1, &b);
    o->image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    o->uploaded = 1;
    o->dirty = 0;
}

static osd_state *osd_begin_frame(NxVk *vk, VkCommandBuffer cb, NxVkPresentSlot *slot) {
    if (!vk || !vk->surface || !vk->swapchain) return NULL;
    if (!(vk->swap_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return NULL;
    if (vk->swap_color_space != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) return NULL;
    if (vk->swap_extent.width < 200 || vk->swap_extent.height < 120) return NULL;
    osd_state *o = (osd_state *)vk->osd;
    if (!o) {
        if (!nx_env_bool("NX_OSD", 1)) return NULL;
        o = calloc(1, sizeof *o);
        if (!o) return NULL;
        o->image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        vk->osd = o;
    }
    if (o->failed) return NULL;
    if (osd_swap_prepare(vk, o) != 0) { o->failed = 1; return NULL; }
    osd_observe(vk, o, nx_monotonic_ns());
    osd_record_upload(vk, o, cb, slot);
    return o;
}

static void osd_on_fail(NxVk *vk) {
    osd_state *o = (osd_state *)vk->osd;
    if (!o || !o->uploaded) return;
    // The recorded upload was not submitted (or the present failed): keep the
    // next frame's upload path consistent and discard the stale image layout.
    o->image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    o->dirty = 1;
}

static void osd_record_draw(NxVk *vk, VkCommandBuffer cb, uint32_t swap_index) {
    osd_state *o = (osd_state *)vk->osd;
    if (!o || !o->uploaded || !o->rp || !o->pipe || o->swapchain != vk->swapchain) return;
    if (o->image_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) return;
    if (swap_index >= 8 || !o->fbs[swap_index]) return;
    if (vk->swap_extent.width < o->panel_w + 2 * o->margin ||
        vk->swap_extent.height < o->panel_h + 2 * o->margin) return;
    int32_t vx = (int32_t)(vk->swap_extent.width - o->panel_w - o->margin);
    int32_t vy = (int32_t)o->margin;
    VkImageMemoryBarrier ob = {0};
    ob.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    ob.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    ob.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    ob.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    ob.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ob.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ob.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ob.image = vk->swap_images[swap_index];
    ob.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &ob);
    VkRenderPassBeginInfo rpb = {0};
    rpb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpb.renderPass = o->rp;
    rpb.framebuffer = o->fbs[swap_index];
    // Restrict the LOAD/STORE pass to the panel rectangle: the rest of the
    // swapchain image is untouched and does not need to be loaded or stored.
    rpb.renderArea = (VkRect2D){{vx, vy}, {o->panel_w, o->panel_h}};
    vkCmdBeginRenderPass(cb, &rpb, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp = {(float)vx, (float)vy, (float)o->panel_w, (float)o->panel_h, 0.0f, 1.0f};
    VkRect2D sc = {{vx, vy}, {o->panel_w, o->panel_h}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, o->pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, o->pipe_layout, 0, 1, &o->desc_set, 0, NULL);
    float pc[4] = {(float)o->panel_w / (float)OSD_TEX_W,
                   (float)o->panel_h / (float)OSD_TEX_H,
                   present_srgb_format(vk->swap_format) != VK_FORMAT_UNDEFINED ? 1.0f : 0.0f, 0.0f};
    vkCmdPushConstants(cb, o->pipe_layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof pc, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
}

static int present_slot_prepare(NxVk *vk, NxVkPresentSlot *slot) {
    if (slot->ticket && vkWaitForFences(vk->device, 1, &slot->copied, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
        return -1;
    slot->ticket = 0;
    if (slot->expo_view) { vkDestroyImageView(vk->device, slot->expo_view, NULL); slot->expo_view = VK_NULL_HANDLE; }
    if (slot->up_src_view) { vkDestroyImageView(vk->device, slot->up_src_view, NULL); slot->up_src_view = VK_NULL_HANDLE; }
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkCommandBufferAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    if (!slot->acquired && vkCreateSemaphore(vk->device, &si, NULL, &slot->acquired) != VK_SUCCESS)
        return -1;
    if (!slot->copied && vkCreateFence(vk->device, &fi, NULL, &slot->copied) != VK_SUCCESS)
        return -1;
    if (!slot->commands && vkAllocateCommandBuffers(vk->device, &ai, &slot->commands) != VK_SUCCESS)
        return -1;
    return 0;
}

int nx_vk_present_wait(NxVk *vk, uint64_t ticket) {
    if (!ticket) return 0;
    for (size_t i = 0; i < sizeof vk->present_slots / sizeof *vk->present_slots; i++) {
        NxVkPresentSlot *slot = &vk->present_slots[i];
        if (slot->ticket != ticket) continue;
        if (vkWaitForFences(vk->device, 1, &slot->copied, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
            return -1;
        slot->ticket = 0;
    }
    return 0;
}

int nx_vk_present_image(NxVk *vk, VkImage src, VkFormat src_format, VkImageLayout src_layout, uint32_t width, uint32_t height,
                        const int crop[4], int flip_y, int encoded_window, uint64_t *copy_ticket) {
    if (copy_ticket) *copy_ticket = 0;
    if (!vk || !vk->surface || !src) return 1;
    if (!width || !height) return -1;
    VkFormat src_srgb = present_srgb_format(src_format);
    if (hdr_shown_now() != vk->hdr_mode_applied) vk->swap_dirty = 1;   // DM_HDR mode changed since creation: recreate
    if (!vk->swapchain || vk->swap_dirty) {
        int prefer_unorm = encoded_window && src_srgb != VK_FORMAT_UNDEFINED && src_format != src_srgb;
        int result = swap_create(vk, prefer_unorm);
        if (result) return result;
    }
    size_t slot_index = vk->present_ticket % (sizeof vk->present_slots / sizeof *vk->present_slots);
    NxVkPresentSlot *slot = &vk->present_slots[slot_index];
    if (present_slot_prepare(vk, slot) != 0) return -1;
    uint32_t index = 0;
    VkResult ar = vkAcquireNextImageKHR(vk->device, vk->swapchain, UINT64_MAX, slot->acquired, VK_NULL_HANDLE, &index);
    if (ar == VK_ERROR_OUT_OF_DATE_KHR) { vk->swap_dirty = 1; return 1; }
    if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR)
        return ar == VK_ERROR_SURFACE_LOST_KHR ? 1 : -1;
    // A present fence is independent of the acquired image. Rotate through
    // enough fences to avoid a host wait when the image is acquired before
    // its previous presentation completes.
    size_t present_slot = vk->swap_present_cursor;
    VkFence *presented = &vk->swap_presented[present_slot];
    if (vk->swap_maintenance) {
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (!*presented && vkCreateFence(vk->device, &fi, NULL, presented) != VK_SUCCESS) goto fail;
        if (vk->swap_present_pending[present_slot]) {
            if (vkWaitForFences(vk->device, 1, presented, VK_TRUE, UINT64_MAX) != VK_SUCCESS) goto fail;
            vk->swap_present_pending[present_slot] = VK_FALSE;
            if (vkResetFences(vk->device, 1, presented) != VK_SUCCESS) goto fail;
        }
    }
    uint32_t sx = 0, sy = 0, sw = width, sh = height;
    if (crop && crop[2] > 0 && crop[3] > 0) {
        int x = crop[0] < 0 ? 0 : crop[0], y = crop[1] < 0 ? 0 : crop[1];
        if ((uint32_t)x < width) sx = (uint32_t)x;
        if ((uint32_t)y < height) sy = (uint32_t)y;
        if (sx + (uint32_t)crop[2] <= width) sw = (uint32_t)crop[2];
        if (sy + (uint32_t)crop[3] <= height) sh = (uint32_t)crop[3];
    }
    if (sw > width - sx) sw = width - sx;
    if (sh > height - sy) sh = height - sy;
    float scale_x = (float)vk->swap_extent.width / (float)sw, scale_y = (float)vk->swap_extent.height / (float)sh;
    float scale = scale_x < scale_y ? scale_x : scale_y;
    int stretch = nx_env_bool("NX_VK_STRETCH", 0);
    int32_t dw = stretch ? (int32_t)vk->swap_extent.width : (int32_t)(sw * scale + 0.5f);
    int32_t dh = stretch ? (int32_t)vk->swap_extent.height : (int32_t)(sh * scale + 0.5f);
    if (dw > (int32_t)vk->swap_extent.width) dw = (int32_t)vk->swap_extent.width;
    if (dh > (int32_t)vk->swap_extent.height) dh = (int32_t)vk->swap_extent.height;
    int32_t dx = ((int32_t)vk->swap_extent.width - dw) / 2, dy = ((int32_t)vk->swap_extent.height - dh) / 2;
    float present_sharpness = 0.25f;
    int present_filter = present_upscale_filter(&present_sharpness);
    VkCommandBuffer cb = slot->commands;
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) goto fail;
    osd_begin_frame(vk, cb, slot);
    VkFormat dst_srgb = present_srgb_format(vk->swap_format);
    int preserve_encoded = encoded_window && src_srgb != VK_FORMAT_UNDEFINED && dst_srgb != VK_FORMAT_UNDEFINED &&
                           vk->swap_color_space == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    int src_decodes = src_format == src_srgb;
    int dst_encodes = vk->swap_format == dst_srgb;
    int needs_view = preserve_encoded && src_decodes != dst_encodes;
    int adjust_exposure = vk->present_exposure != 1.0f && src_format != VK_FORMAT_UNDEFINED;
    VkFormat view_format = src_format;
    if (preserve_encoded && (needs_view || adjust_exposure))
        view_format = dst_encodes || adjust_exposure ? src_srgb : present_unorm_format(src_srgb);
    int encode_output = preserve_encoded && adjust_exposure && !dst_encodes;
    // Present upscalers: bicubic (Catmull-Rom) and FSR 1 (EASU + RCAS) use
    // their own fragment shaders into the swapchain framebuffers; nearest uses
    // the existing blit/exposure path with point sampling. Bicubic and FSR 1
    // require an enlargement, an 8-bit 2D source and target, sRGB colorspace
    // and no exposure adjustment; otherwise the existing path handles it.
    int fx_eligible = (present_filter == PF_BICUBIC || present_filter == PF_FSR1) &&
                      (dw > (int32_t)sw || dh > (int32_t)sh) &&
                      src_srgb != VK_FORMAT_UNDEFINED && dst_srgb != VK_FORMAT_UNDEFINED &&
                      vk->swap_color_space == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
                      vk->present_exposure == 1.0f;
    int use_fx = 0;
    int fx_linearize = 0;
    if (fx_eligible && fx_setup(vk) == 0) {
        VkFormat fx_src_view_format = preserve_encoded ? present_unorm_format(src_srgb) : src_format;
        fx_linearize = preserve_encoded && dst_encodes;
        int enc_ok = preserve_encoded || (src_decodes == dst_encodes);
        if (enc_ok && fx_prepare_src_view(vk, slot, src, src_format, fx_src_view_format) == 0 &&
            (present_filter != PF_FSR1 || fx_prepare_mid(vk, slot, (uint32_t)dw, (uint32_t)dh))) {
            size_t sfx = (size_t)(slot - vk->present_slots);
            fx_update_set(vk, vk->fx_sets[sfx][0], slot->up_src_view);
            if (present_filter == PF_FSR1) fx_update_set(vk, vk->fx_sets[sfx][1], slot->up_mid_view);
            use_fx = 1;
        }
    }
    int use_expo = !use_fx && (needs_view || adjust_exposure) && expo_setup(vk) == 0;
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (use_fx) {
        size_t sfx = (size_t)(slot - vk->present_slots);
        VkImageMemoryBarrier sb = {0};
        sb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        sb.oldLayout = src_layout;
        sb.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        sb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        sb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        sb.image = src;
        sb.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        sb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        sb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &sb);
        if (present_filter == PF_FSR1) {
            // EASU: crop (sx, sy, sw x sh) of the source image -> dw x dh intermediate.
            float fx = (float)sw / (float)dw, fy = (float)sh / (float)dh;
            float con[16] = {
                fx, fy, 0.5f * fx - 0.5f + (float)sx, 0.5f * fy - 0.5f + (float)sy,
                1.0f / (float)width, 1.0f / (float)height, 1.0f / (float)width, -1.0f / (float)height,
                -1.0f / (float)width, 2.0f / (float)height, 1.0f / (float)width, 2.0f / (float)height,
                0.0f, 4.0f / (float)height, 0.0f, 0.0f,
            };
            if (flip_y) {
                con[1] = -fy;
                con[3] = (float)sy + (float)sh - 0.5f * fy - 0.5f;
            }
            uint32_t pc[20];
            for (int k = 0; k < 16; k++) pc[k] = fx_float_bits(con[k]);
            float crop[4] = {(float)sx, (float)sy, (float)sw, (float)sh};
            memcpy(&pc[16], crop, sizeof crop);
            VkRenderPassBeginInfo rpb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rpb.renderPass = vk->fx_mid_rp;
            rpb.framebuffer = slot->up_mid_fb;
            rpb.renderArea = (VkRect2D){{0, 0}, {(uint32_t)dw, (uint32_t)dh}};
            rpb.clearValueCount = 0;
            rpb.pClearValues = NULL;
            vkCmdBeginRenderPass(cb, &rpb, VK_SUBPASS_CONTENTS_INLINE);
            VkViewport vp = {0.0f, 0.0f, (float)dw, (float)dh, 0.0f, 1.0f};
            VkRect2D sc = {{0, 0}, {(uint32_t)dw, (uint32_t)dh}};
            vkCmdSetViewport(cb, 0, 1, &vp);
            vkCmdSetScissor(cb, 0, 1, &sc);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vk->fx_easu_pipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vk->fx_layout, 0, 1, &vk->fx_sets[sfx][0], 0, NULL);
            vkCmdPushConstants(cb, vk->fx_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 80, pc);
            vkCmdDraw(cb, 3, 1, 0, 0);
            vkCmdEndRenderPass(cb);
            VkImageMemoryBarrier mb = {0};
            mb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            mb.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            mb.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            mb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            mb.image = slot->up_mid;
            mb.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &mb);
            if (src_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                VkImageMemoryBarrier rb = sb;
                rb.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                rb.newLayout = src_layout;
                rb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
                rb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &rb);
            }
            uint32_t rpc[16];
            memset(rpc, 0, sizeof rpc);
            rpc[0] = fx_float_bits(exp2f(-present_sharpness));
            float dst[4] = {(float)dx, (float)dy, (float)dw, (float)dh};
            float flags[4] = {(float)fx_linearize, 0.0f, 0.0f, 0.0f};
            memcpy(&rpc[4], dst, sizeof dst);
            memcpy(&rpc[8], flags, sizeof flags);
            fx_draw_swap(vk, cb, index, vk->fx_rcas_pipe, vk->fx_sets[sfx][1], rpc, dx, dy, dw, dh);
        } else {
            // Bicubic: map the destination rectangle to the source crop. A
            // lower-left window texture flips the normalized V endpoints.
            float u0 = (float)sx / (float)width, u1 = (float)(sx + sw) / (float)width;
            float v0 = (float)sy / (float)height, v1 = (float)(sy + sh) / (float)height;
            if (flip_y) { float tmp = v0; v0 = v1; v1 = tmp; }
            uint32_t pc[16];
            memset(pc, 0, sizeof pc);
            float src_rect[4] = {u0, v0, u1, v1};
            float dst[4] = {(float)dx, (float)dy, (float)dw, (float)dh};
            float crop[4] = {(float)sx, (float)sy, (float)sw, (float)sh};
            float flags[4] = {(float)fx_linearize, 0.0f, 0.0f, 0.0f};
            memcpy(&pc[0], src_rect, sizeof src_rect);
            memcpy(&pc[4], dst, sizeof dst);
            memcpy(&pc[8], crop, sizeof crop);
            memcpy(&pc[12], flags, sizeof flags);
            fx_draw_swap(vk, cb, index, vk->fx_bic_pipe, vk->fx_sets[sfx][0], pc, dx, dy, dw, dh);
            if (src_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                VkImageMemoryBarrier rb = sb;
                rb.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                rb.newLayout = src_layout;
                rb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
                rb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &rb);
            }
        }
        wait_stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    } else {
    if (use_expo) {
        size_t slot_idx = (size_t)(slot - vk->present_slots);
        if (!slot->expo_view) {
            VkImageViewCreateInfo vinfo = {0};
            vinfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            VkImageViewUsageCreateInfo sampled = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
            };
            if (view_format != src_format) vinfo.pNext = &sampled;
            vinfo.image = src;
            vinfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vinfo.format = view_format;
            vinfo.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (vkCreateImageView(vk->device, &vinfo, NULL, &slot->expo_view) != VK_SUCCESS) use_expo = 0;
        }
        if (use_expo) {
            VkDescriptorImageInfo di = {vk->expo_sampler, slot->expo_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet wds = {0};
            wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wds.dstSet = vk->expo_sets[slot_idx];
            wds.dstBinding = 0;
            wds.descriptorCount = 1;
            wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wds.pImageInfo = &di;
            vkUpdateDescriptorSets(vk->device, 1, &wds, 0, NULL);
        }
    }
    if (needs_view && !use_expo) goto fail;
    if (use_expo) {
        VkImageMemoryBarrier sb2 = {0};
        sb2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        sb2.oldLayout = src_layout;
        sb2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        sb2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; sb2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        sb2.image = src;
        sb2.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        sb2.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        sb2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &sb2);
        VkClearValue clear = {{{0.0f, 0.0f, 0.0f, 1.0f}}};
        VkRenderPassBeginInfo rpb = {0};
        rpb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpb.renderPass = vk->expo_rp;
        rpb.framebuffer = vk->expo_fbs[index];
        rpb.renderArea = (VkRect2D){{0, 0}, vk->swap_extent};
        rpb.clearValueCount = 1; rpb.pClearValues = &clear;
        vkCmdBeginRenderPass(cb, &rpb, VK_SUBPASS_CONTENTS_INLINE);
        VkViewport vp = {0, 0, (float)vk->swap_extent.width, (float)vk->swap_extent.height, 0.0f, 1.0f};
        VkRect2D sc = {{0, 0}, vk->swap_extent};
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &sc);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vk->expo_pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vk->expo_layout, 0, 1, &vk->expo_sets[(size_t)(slot - vk->present_slots)], 0, NULL);
        float va = (float)sy / (float)height, vb = (float)(sy + sh) / (float)height;
        if (flip_y) { float tmp = va; va = vb; vb = tmp; }
        float pc[12] = {(float)sx / (float)width, va, (float)(sx + sw) / (float)width, vb,
                       (float)dx / (float)vk->swap_extent.width, (float)dy / (float)vk->swap_extent.height,
                       (float)(dx + dw) / (float)vk->swap_extent.width, (float)(dy + dh) / (float)vk->swap_extent.height,
                       vk->present_exposure, (float)encode_output,
                       present_filter == PF_NEAREST ? 1.0f : 0.0f, 0.0f};
        vkCmdPushConstants(cb, vk->expo_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRenderPass(cb);
        if (src_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            VkImageMemoryBarrier rb2 = sb2;
            rb2.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            rb2.newLayout = src_layout;
            rb2.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            rb2.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &rb2);
        }
        wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    } else {
    VkImageMemoryBarrier sb = {0};
    sb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    sb.oldLayout = src_layout;
    sb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    sb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; sb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    sb.image = src;
    sb.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    sb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    sb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &sb);
    VkImageMemoryBarrier db = {0};
    db.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    db.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    db.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    db.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; db.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    db.image = vk->swap_images[index];
    db.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    db.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &db);
    if (dx > 0 || dy > 0 || dw < (int32_t)vk->swap_extent.width || dh < (int32_t)vk->swap_extent.height) {
        VkClearColorValue black = {{0.0f, 0.0f, 0.0f, 1.0f}};
        VkImageSubresourceRange clr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, vk->swap_images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &clr);
        VkImageMemoryBarrier cb2 = db;
        cb2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        cb2.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        cb2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        cb2.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &cb2);
    }
    VkImageBlit region = {0};
    region.srcSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.srcOffsets[0] = (VkOffset3D){(int32_t)sx, (int32_t)sy, 0};
    region.srcOffsets[1] = (VkOffset3D){(int32_t)(sx + sw), (int32_t)(sy + sh), 1};
    region.dstSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstOffsets[0] = (VkOffset3D){dx, flip_y ? dy + dh : dy, 0};
    region.dstOffsets[1] = (VkOffset3D){dx + dw, flip_y ? dy : dy + dh, 1};
    vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vk->swap_images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                   present_filter == PF_NEAREST ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    VkImageMemoryBarrier pb = db;
    pb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pb.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    pb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pb.dstAccessMask = 0;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &pb);
    if (src_layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        VkImageMemoryBarrier rb = sb;
        rb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        rb.newLayout = src_layout;
        rb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        rb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &rb);
    }
    }
    }
    osd_record_draw(vk, cb, index);
    // Verification aid (NX_VK_SWAP_DUMP=<dir>:<every>): copy the presented
    // swapchain image to host memory for a pixel comparison without a compositor.
    {
        static const char *sd_dir;
        static int sd_every = 1;
        static uint64_t sd_count;
        if (!sd_dir) {
            const char *e = nx_env("NX_VK_SWAP_DUMP");
            if (e && *e) {
                static char dirbuf[512];
                const char *c = strchr(e, ':');
                if (c) { size_t n = (size_t)(c - e); if (n >= sizeof dirbuf) n = sizeof dirbuf - 1; memcpy(dirbuf, e, n); dirbuf[n] = 0; sd_every = atoi(c + 1); if (sd_every < 1) sd_every = 1; }
                else snprintf(dirbuf, sizeof dirbuf, "%s", e);
                sd_dir = dirbuf;
            } else sd_dir = "";
        }
        if (*sd_dir && (vk->swap_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
            dst_srgb != VK_FORMAT_UNDEFINED && (sd_count++ % (uint64_t)sd_every) == 0) {
            VkDeviceSize bytes = (VkDeviceSize)vk->swap_extent.width * vk->swap_extent.height * 4;
            VkBuffer sbuf = VK_NULL_HANDLE; VkDeviceMemory smem = VK_NULL_HANDLE; void *smap = NULL;
            if (nx_vk_create_buffer(vk, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    &sbuf, &smem, &smap) == 0 && smap) {
                VkImageMemoryBarrier tb = {0};
                tb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                tb.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                tb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                tb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; tb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                tb.image = vk->swap_images[index];
                tb.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                tb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                tb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &tb);
                VkBufferImageCopy region2 = {0};
                region2.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                region2.imageExtent = (VkExtent3D){vk->swap_extent.width, vk->swap_extent.height, 1};
                vkCmdCopyImageToBuffer(cb, vk->swap_images[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sbuf, 1, &region2);
                tb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                tb.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                tb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                tb.dstAccessMask = 0;
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &tb);
                // Read back after the submit below: stash for the wait.
                vk->expo_dump_buf = sbuf; vk->expo_dump_mem = smem; vk->expo_dump_map = smap;
                snprintf((char *)vk->expo_dump_path, sizeof vk->expo_dump_path, "%s/swap_%06llu.ppm", sd_dir, (unsigned long long)sd_count);
            } else if (sbuf) {
                nx_vk_destroy_buffer(vk, sbuf, smem);
            }
        }
    }
    if (vkEndCommandBuffer(cb) != VK_SUCCESS) goto fail;
    if (vkResetFences(vk->device, 1, &slot->copied) != VK_SUCCESS) goto fail;
    VkPipelineStageFlags wait = wait_stage;
    // The WSI engine owns its wait semaphore until this same image is acquired
    // again. The copy fence only covers the command buffer and acquire wait.
    VkSemaphore *ready = &vk->swap_ready[index];
    VkSubmitInfo sub = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &slot->acquired, .pWaitDstStageMask = &wait,
        .commandBufferCount = 1, .pCommandBuffers = &cb,
        .signalSemaphoreCount = 1, .pSignalSemaphores = ready,
    };
    if (vkQueueSubmit(vk->queue, 1, &sub, slot->copied) != VK_SUCCESS) goto fail;
    slot->ticket = ++vk->present_ticket;
    if (vk->expo_dump_buf) {
        if (vkWaitForFences(vk->device, 1, &slot->copied, VK_TRUE, UINT64_MAX) == VK_SUCCESS && vk->expo_dump_map) {
            FILE *f = fopen(vk->expo_dump_path, "wb");
            if (f) {
                fprintf(f, "P6\n%u %u\n255\n", vk->swap_extent.width, vk->swap_extent.height);
                int bgra = vk->swap_format == VK_FORMAT_B8G8R8A8_SRGB || vk->swap_format == VK_FORMAT_B8G8R8A8_UNORM;
                const uint8_t *px = (const uint8_t *)vk->expo_dump_map;
                for (uint32_t y = 0; y < vk->swap_extent.height; y++) {
                    const uint8_t *row = px + (size_t)y * vk->swap_extent.width * 4;
                    for (uint32_t x = 0; x < vk->swap_extent.width; x++) {
                        uint8_t rgb[3] = {row[4 * x + (bgra ? 2 : 0)], row[4 * x + 1], row[4 * x + (bgra ? 0 : 2)]};
                        fwrite(rgb, 1, 3, f);
                    }
                }
                fclose(f);
            }
        }
        nx_vk_destroy_buffer(vk, vk->expo_dump_buf, vk->expo_dump_mem);
        vk->expo_dump_buf = VK_NULL_HANDLE; vk->expo_dump_mem = VK_NULL_HANDLE; vk->expo_dump_map = NULL;
    }
    if (copy_ticket) *copy_ticket = slot->ticket;
    VkSwapchainPresentFenceInfoEXT present_fence = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT,
        .swapchainCount = 1, .pFences = presented,
    };
    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .pNext = vk->swap_maintenance ? &present_fence : NULL,
        .waitSemaphoreCount = 1, .pWaitSemaphores = ready,
        .swapchainCount = 1, .pSwapchains = &vk->swapchain, .pImageIndices = &index,
    };
    VkResult pr = vkQueuePresentKHR(vk->queue, &pi);
    if (vk->swap_maintenance && (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR)) {
        vk->swap_present_pending[present_slot] = VK_TRUE;
        vk->swap_present_cursor = (present_slot + 1) % (sizeof vk->swap_presented / sizeof *vk->swap_presented);
    }
    if (ar == VK_SUBOPTIMAL_KHR || pr == VK_SUBOPTIMAL_KHR || pr == VK_ERROR_OUT_OF_DATE_KHR)
        vk->swap_dirty = 1;
    if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR && pr != VK_ERROR_OUT_OF_DATE_KHR)
        goto fail;
    return 0;

fail:
    osd_on_fail(vk);
    vk->swap_dirty = 1;
    return -1;
}
