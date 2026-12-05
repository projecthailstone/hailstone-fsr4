// SPDX-License-Identifier: MIT
// AMD FSR 4 (FSR Upscaling, the machine-learned one) as a Hailstone upscaler provider (the client's
// sdk/hailstone_upscaler.h and docs/plugins.md "Upscaler providers"). Only the FidelityFX SDK's MIT headers are
// compiled in; the runtime is loaded from the provider's folder by its full path, and spoken to through the FFX API.
//
// Windows: AMD's signed binary distribution (the FidelityFX SDK 2.4.0's signedbin/). amd_fidelityfx_loader_vk.dll
// finds amd_fidelityfx_upscaler_vk.dll in its own folder (the SDK's docs/getting-started/ffx-api.md "Effect DLL
// lookup"). The upscaler DLL holds FSR 4 and the older FSR 3.1 and 2. Hailstone has FSR 3.1 of its own, so this
// provider runs only where FSR 4 does (an AMD Radeon RX 7000 or 9000, or a supported Ryzen APU): on any other GPU it
// says no, and the client uses its own FSR 3.1.
//
// Linux: AMD ships no runtime, so this loads libfsr4vk.so, Vela's FSR 4 provider (fsr4vk with Vela's changes,
// GPL-3.0; tools/fetch_fsr4vk.sh), which exports the FFX API itself, no loader between. It runs AMD's FSR 4.1.1 INT8
// network with portable shaders on any GPU that has the Vulkan features its contract lists
// (provider/INTEGRATION-CONTRACT.md in fsr4vk), AMD's or not. It has no sharpening of its own, so the client's RCAS
// runs after it.
//
// What the client gives, as FSR wants it (the SDK's docs/techniques/super-resolution-ml.md and -upscaler.md):
//   colour   linear HDR before the exposure: FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE with FSR's own auto exposure, as
//            the client's own FSR 3.1 runs
//   motion   UV at the render size, previous minus current: motionVectorScale is the render size
//   depth    reverse Z with a finite far plane: FFX_UPSCALE_ENABLE_DEPTH_INVERTED
//   reactive R8 0..1: FSR's reactive mask, when the client draws one
//   jitter   render pixels in FSR's convention, as it is
//   inputs in SHADER_READ_ONLY_OPTIMAL (FSR's "compute read" state), the output in GENERAL (unordered access)
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#if !defined(_WIN32)
#define __declspec(x) // ffx_api.h declares its functions __declspec(dllexport); only its types are used here
#endif
#include <ffx_api.h>
#include <ffx_api_types.h>
#include <ffx_upscale.h>
#include <vk/ffx_api_vk.h>
#if !defined(_WIN32)
#undef __declspec
#endif

#include <cstring>
#include <string>
#include <vector>

#include "hailstone_upscaler.h"
#if !defined(_WIN32)
#include <type_traits>

#include "edge_fill_spv.h"
#include "motion_rg_spv.h"
#endif

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

const HailstoneUpscalerHost* g_host = nullptr;

void say(int level, const std::string& line) {
    if (g_host && g_host->log) g_host->log(g_host->host, level, line.c_str());
}

bool ok(ffxReturnCode_t r, const char* what) {
    if (r == FFX_API_RETURN_OK) return true;
    say(HAILSTONE_UPSCALER_LOG_ERROR, std::string(what) + " failed (FFX return " + std::to_string(r) + ")");
    return false;
}

#if defined(_WIN32)
constexpr const char* kLoader = "amd_fidelityfx_loader_vk.dll";
#else
constexpr const char* kLoader = "libfsr4vk.so"; // the provider itself: it exports the FFX API
#endif

void* g_library = nullptr;
PfnFfxCreateContext g_create = nullptr;
PfnFfxDestroyContext g_destroy = nullptr;
PfnFfxQuery g_query = nullptr;
PfnFfxDispatch g_dispatch = nullptr;

void* load_runtime(const std::string& path) {
#if defined(_WIN32)
    const int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wide(n > 0 ? static_cast<std::size_t>(n) : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide.data(), n);
    return LoadLibraryExW(wide.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
#else
    return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
}

void* symbol(const char* name) {
#if defined(_WIN32)
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(g_library), name));
#else
    return dlsym(g_library, name);
#endif
}

bool load_api() {
    g_library = load_runtime(std::string(g_host->folder) + "/" + kLoader);
    if (!g_library) {
        say(HAILSTONE_UPSCALER_LOG_ERROR, std::string(kLoader) + " did not load from " + g_host->folder);
        return false;
    }
    g_create = reinterpret_cast<PfnFfxCreateContext>(symbol("ffxCreateContext"));
    g_destroy = reinterpret_cast<PfnFfxDestroyContext>(symbol("ffxDestroyContext"));
    g_query = reinterpret_cast<PfnFfxQuery>(symbol("ffxQuery"));
    g_dispatch = reinterpret_cast<PfnFfxDispatch>(symbol("ffxDispatch"));
    if (!g_create || !g_destroy || !g_query || !g_dispatch) {
        say(HAILSTONE_UPSCALER_LOG_ERROR, std::string(kLoader) + " lacks the FFX API's functions");
        return false;
    }
    return true;
}

PFN_vkGetInstanceProcAddr gipa() { return reinterpret_cast<PFN_vkGetInstanceProcAddr>(g_host->get_instance_proc_addr); }

bool has_extension(const std::vector<VkExtensionProperties>& all, const char* name) {
    for (const auto& e : all)
        if (std::strcmp(e.extensionName, name) == 0) return true;
    return false;
}

int instance_requirements(void*, const char* const** names, uint32_t* count, uint32_t* min_api) {
    *names = nullptr;
    *count = 0;
    *min_api = VK_MAKE_API_VERSION(0, 1, 3, 0);
    return 1;
}

#if defined(_WIN32)
// What FSR 4 may use, where the GPU has it (AMD's own sample turns these on: the SDK's Cauldron2 device_vk.cpp): the
// FP8 model's cooperative matrices and 8-bit floats (RX 9000), the INT8 model's dot products and 8-bit integers
// (RX 7000, APUs), compute derivatives for its prepass, subgroup size control, 16-bit floats and storage.
struct Wanted {
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    VkPhysicalDeviceShaderFloat8FeaturesEXT float8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR derivatives{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
    std::vector<const char*> extensions;
};
Wanted g_wanted; // the structs stay valid until create, as the client's header asks

int device_requirements(void*, void* instance_handle, void* physical_handle, const char* const** names, uint32_t* count,
                        void* features) {
    auto instance = static_cast<VkInstance>(instance_handle);
    auto physical = static_cast<VkPhysicalDevice>(physical_handle);
    auto get_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa()(instance, "vkGetPhysicalDeviceProperties"));
    auto get_features2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa()(instance, "vkGetPhysicalDeviceFeatures2"));
    auto enum_ext = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        gipa()(instance, "vkEnumerateDeviceExtensionProperties"));
    if (!get_props || !get_features2 || !enum_ext) return 0;
    VkPhysicalDeviceProperties props{};
    get_props(physical, &props);
    if (props.vendorID != 0x1002) { // AMD's PCI vendor id: FSR 4 runs on no other vendor's GPU
        say(HAILSTONE_UPSCALER_LOG_INFO, std::string("FSR 4 needs an AMD GPU; this is ") + props.deviceName);
        return 0;
    }
    uint32_t n = 0;
    enum_ext(physical, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> all(n);
    enum_ext(physical, nullptr, &n, all.data());

    // What the GPU has of the extension features: asked for in one chain, then each kept only where it is there.
    g_wanted = Wanted{};
    Wanted& w = g_wanted;
    VkPhysicalDeviceVulkan12Features have12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features have13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan11Features have11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceFeatures2 have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    have.pNext = &have11;
    have11.pNext = &have12;
    have12.pNext = &have13;
    void** tail = &have13.pNext;
    const bool coop = has_extension(all, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    const bool float8 = has_extension(all, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
    const bool deriv = has_extension(all, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
    if (coop) { *tail = &w.coop; tail = &w.coop.pNext; }
    if (float8) { *tail = &w.float8; tail = &w.float8.pNext; }
    if (deriv) { *tail = &w.derivatives; tail = &w.derivatives.pNext; }
    get_features2(physical, &have);

    // The extension structs, holding only what the GPU said it has; their chain rebuilt for the client.
    void* first = nullptr;
    void** link = &first;
    auto keep = [&](void* s, void** next, const char* ext) {
        *link = s;
        link = next;
        w.extensions.push_back(ext);
    };
    w.coop.pNext = w.float8.pNext = w.derivatives.pNext = nullptr;
    if (coop && w.coop.cooperativeMatrix) {
        w.coop.cooperativeMatrixRobustBufferAccess = VK_FALSE;
        keep(&w.coop, &w.coop.pNext, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    }
    if (float8 && w.float8.shaderFloat8) keep(&w.float8, &w.float8.pNext, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
    if (deriv && (w.derivatives.computeDerivativeGroupLinear || w.derivatives.computeDerivativeGroupQuads))
        keep(&w.derivatives, &w.derivatives.pNext, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);

    // The core features, where the GPU has them, into the client's structs.
    auto* f2 = static_cast<VkPhysicalDeviceFeatures2*>(features);
    auto* f11 = static_cast<VkPhysicalDeviceVulkan11Features*>(f2->pNext);
    auto* f12 = static_cast<VkPhysicalDeviceVulkan12Features*>(f11->pNext);
    auto* f13 = static_cast<VkPhysicalDeviceVulkan13Features*>(f12->pNext);
    f2->features.shaderStorageImageExtendedFormats = have.features.shaderStorageImageExtendedFormats;
    f2->features.shaderStorageImageWriteWithoutFormat = have.features.shaderStorageImageWriteWithoutFormat;
    f2->features.shaderInt16 = have.features.shaderInt16;
    f11->storageBuffer16BitAccess = have11.storageBuffer16BitAccess;
    f12->shaderFloat16 = have12.shaderFloat16;
    f12->shaderInt8 = have12.shaderInt8;
    f12->storageBuffer8BitAccess = have12.storageBuffer8BitAccess;
    f12->vulkanMemoryModel = have12.vulkanMemoryModel;
    f13->subgroupSizeControl = have13.subgroupSizeControl;
    f13->computeFullSubgroups = have13.computeFullSubgroups;
    f13->shaderIntegerDotProduct = have13.shaderIntegerDotProduct;
    // Appended after the client's four structs.
    if (first) {
        VkBaseOutStructure* s = reinterpret_cast<VkBaseOutStructure*>(f13);
        while (s->pNext) s = s->pNext;
        s->pNext = static_cast<VkBaseOutStructure*>(first);
    }
    *names = w.extensions.data();
    *count = static_cast<uint32_t>(w.extensions.size());
    return 1;
}
#else
// What fsr4vk needs (its provider/INTEGRATION-CONTRACT.md "Device creation", and the device requirements its
// ffxQuery prepares in provider/vulkan_device_features.hpp), all mandatory: three extensions with a feature each, and
// core features of Vulkan 1.0, 1.2 and 1.3. Vela's passes also ask for a subgroup size (subgroupSizeControl), which
// the contract does not list. Without the optional VK_VALVE_shader_mixed_float_dot_product it runs its
// portable INT8 shaders, the only ones 4.1.1 has. Robust buffer access stays off, as the client has it.
struct Wanted {
    VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mutable_type{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT};
    VkPhysicalDeviceDescriptorBufferFeaturesEXT descriptor_buffer{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT};
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR derivatives{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
};
Wanted g_wanted; // the structs stay valid until create, as the client's header asks
const char* const kExtensions[] = {VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME,
                                   VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME};

int device_requirements(void*, void* instance_handle, void* physical_handle, const char* const** names, uint32_t* count,
                        void* features) {
    auto instance = static_cast<VkInstance>(instance_handle);
    auto physical = static_cast<VkPhysicalDevice>(physical_handle);
    auto get_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa()(instance, "vkGetPhysicalDeviceProperties"));
    auto get_features2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa()(instance, "vkGetPhysicalDeviceFeatures2"));
    auto enum_ext = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        gipa()(instance, "vkEnumerateDeviceExtensionProperties"));
    if (!get_props || !get_features2 || !enum_ext) return 0;
    VkPhysicalDeviceProperties props{};
    get_props(physical, &props);
    uint32_t n = 0;
    enum_ext(physical, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> all(n);
    enum_ext(physical, nullptr, &n, all.data());

    std::string missing;
    auto lacks = [&](const char* what) { missing += (missing.empty() ? "" : ", ") + std::string(what); };
    for (const char* e : kExtensions)
        if (!has_extension(all, e)) lacks(e);
    if (!missing.empty()) {
        say(HAILSTONE_UPSCALER_LOG_INFO, std::string("FSR 4 needs Vulkan extensions ") + props.deviceName + " lacks: " + missing);
        return 0;
    }

    g_wanted = Wanted{};
    Wanted& w = g_wanted;
    VkPhysicalDeviceVulkan11Features have11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features have12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features have13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceFeatures2 have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    have.pNext = &have11;
    have11.pNext = &have12;
    have12.pNext = &have13;
    have13.pNext = &w.mutable_type;
    w.mutable_type.pNext = &w.descriptor_buffer;
    w.descriptor_buffer.pNext = &w.derivatives;
    get_features2(physical, &have);
    w.mutable_type.pNext = w.descriptor_buffer.pNext = w.derivatives.pNext = nullptr;

    auto need = [&](VkBool32 has, const char* what) { if (!has) lacks(what); };
    need(have.features.shaderInt16, "shaderInt16");
    need(have.features.shaderStorageImageReadWithoutFormat, "shaderStorageImageReadWithoutFormat");
    need(have.features.shaderStorageImageWriteWithoutFormat, "shaderStorageImageWriteWithoutFormat");
    need(have12.shaderFloat16, "shaderFloat16");
    need(have12.shaderInt8, "shaderInt8");
    need(have12.storageBuffer8BitAccess, "storageBuffer8BitAccess");
    need(have12.runtimeDescriptorArray, "runtimeDescriptorArray");
    need(have12.descriptorBindingVariableDescriptorCount, "descriptorBindingVariableDescriptorCount");
    need(have12.bufferDeviceAddress, "bufferDeviceAddress");
    need(have13.synchronization2, "synchronization2");
    need(have13.shaderIntegerDotProduct, "shaderIntegerDotProduct");
    need(have13.subgroupSizeControl, "subgroupSizeControl"); // Vela's passes ask for a subgroup size
    need(w.mutable_type.mutableDescriptorType, "mutableDescriptorType");
    need(w.descriptor_buffer.descriptorBuffer, "descriptorBuffer");
    need(w.derivatives.computeDerivativeGroupLinear, "computeDerivativeGroupLinear");
    if (!missing.empty()) {
        say(HAILSTONE_UPSCALER_LOG_INFO, std::string("FSR 4 needs Vulkan features ") + props.deviceName + " lacks: " + missing);
        return 0;
    }

    // Only the features it uses, each of them on; the rest of what the GPU has stays off.
    w.mutable_type = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT};
    w.mutable_type.mutableDescriptorType = VK_TRUE;
    w.descriptor_buffer = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT};
    w.descriptor_buffer.descriptorBuffer = VK_TRUE;
    w.derivatives = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
    w.derivatives.computeDerivativeGroupLinear = VK_TRUE;
    w.mutable_type.pNext = &w.descriptor_buffer;
    w.descriptor_buffer.pNext = &w.derivatives;

    auto* f2 = static_cast<VkPhysicalDeviceFeatures2*>(features);
    auto* f11 = static_cast<VkPhysicalDeviceVulkan11Features*>(f2->pNext);
    auto* f12 = static_cast<VkPhysicalDeviceVulkan12Features*>(f11->pNext);
    auto* f13 = static_cast<VkPhysicalDeviceVulkan13Features*>(f12->pNext);
    f2->features.shaderInt16 = VK_TRUE;
    f2->features.shaderStorageImageReadWithoutFormat = VK_TRUE;
    f2->features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    f12->shaderFloat16 = VK_TRUE;
    f12->shaderInt8 = VK_TRUE;
    f12->storageBuffer8BitAccess = VK_TRUE;
    f12->runtimeDescriptorArray = VK_TRUE;
    f12->descriptorBindingVariableDescriptorCount = VK_TRUE;
    f12->bufferDeviceAddress = VK_TRUE;
    f13->synchronization2 = VK_TRUE;
    f13->shaderIntegerDotProduct = VK_TRUE;
    f13->subgroupSizeControl = VK_TRUE;
    // Appended after the client's four structs.
    VkBaseOutStructure* s = reinterpret_cast<VkBaseOutStructure*>(f13);
    while (s->pNext) s = s->pNext;
    s->pNext = reinterpret_cast<VkBaseOutStructure*>(&w.mutable_type);
    *names = kExtensions;
    *count = static_cast<uint32_t>(sizeof(kExtensions) / sizeof(kExtensions[0]));
    return 1;
}
#endif

#if !defined(_WIN32)
// fsr4vk's own create descriptors (its provider/ffx_vk_provider.cpp and provider/ffx_vk_create_device_features.h): the
// instance's Vulkan version, else it assumes 1.1, and how the device was made. Without the second it guesses from the
// descriptor sizes whether robust buffer access is on, and has no queue family for its optional GPU timings.
constexpr ffxStructType_t kFsr4vkApiVersionDesc = 0x46535234564b4150ull;
struct Fsr4vkApiVersion {
    ffxApiHeader header;
    uint32_t apiVersion;
};
constexpr ffxStructType_t kFsr4vkDeviceFeaturesDesc = 0x4653523444455643ull;
struct Fsr4vkDeviceFeatures {
    ffxCreateContextDescHeader header;
    uint32_t enabledFlags; // 1 robust buffer access, 2 native mixed dot: neither on in the client's device
    uint32_t apiVersion;
    uint32_t queueFamilyIndex;
};
// fsr4vk reads the Vulkan backend descriptor by its FidelityFX SDK 2.0 type, 3. SDK 2.4 numbers it
// FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK (0x01000003), which AMD's own runtime takes; the layout is the same.
constexpr ffxStructType_t kBackendVkDesc = 3u;

// Motion for fsr4vk. It takes motion only as R16G16_SFLOAT and makes its own views of the image in that format; the
// client's is RGBA16F and only sampled. Each frame a compute pass (shaders/motion_rg.comp) copies red and green into
// an image of this provider's own, which fsr4vk reads instead, in SHADER_READ_ONLY_OPTIMAL as the client's inputs.
class MotionRg {
public:
    bool start(const HailstoneUpscalerDevice* d) {
        device_ = static_cast<VkDevice>(d->device);
        auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(d->get_device_proc_addr);
        bool all = true;
        auto get = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(gdpa(device_, name));
            all = all && fn;
        };
        get(create_image_, "vkCreateImage");
        get(destroy_image_, "vkDestroyImage");
        get(image_requirements_, "vkGetImageMemoryRequirements");
        get(allocate_, "vkAllocateMemory");
        get(free_, "vkFreeMemory");
        get(bind_, "vkBindImageMemory");
        get(create_view_, "vkCreateImageView");
        get(destroy_view_, "vkDestroyImageView");
        get(create_sampler_, "vkCreateSampler");
        get(destroy_sampler_, "vkDestroySampler");
        get(create_set_layout_, "vkCreateDescriptorSetLayout");
        get(destroy_set_layout_, "vkDestroyDescriptorSetLayout");
        get(create_layout_, "vkCreatePipelineLayout");
        get(destroy_layout_, "vkDestroyPipelineLayout");
        get(create_module_, "vkCreateShaderModule");
        get(destroy_module_, "vkDestroyShaderModule");
        get(create_pipelines_, "vkCreateComputePipelines");
        get(destroy_pipeline_, "vkDestroyPipeline");
        get(create_pool_, "vkCreateDescriptorPool");
        get(destroy_pool_, "vkDestroyDescriptorPool");
        get(allocate_sets_, "vkAllocateDescriptorSets");
        get(update_sets_, "vkUpdateDescriptorSets");
        get(barrier_, "vkCmdPipelineBarrier2");
        get(bind_pipeline_, "vkCmdBindPipeline");
        get(bind_sets_, "vkCmdBindDescriptorSets");
        get(push_, "vkCmdPushConstants");
        get(dispatch_, "vkCmdDispatch");
        auto memory_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            gipa()(static_cast<VkInstance>(d->instance), "vkGetPhysicalDeviceMemoryProperties"));
        if (!all || !memory_properties) return fail("a Vulkan function is missing");
        memory_properties(static_cast<VkPhysicalDevice>(d->physical_device), &memory_);

        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (create_sampler_(device_, &si, nullptr, &sampler_) != VK_SUCCESS) return fail("vkCreateSampler");
        VkDescriptorSetLayoutBinding b[2]{};
        b[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        b[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        if (!make_pipeline(motion_, b, 2, kMotionRgSpv, sizeof(kMotionRgSpv))) return false;
        VkDescriptorSetLayoutBinding e{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        if (!make_pipeline(edge_, &e, 1, kEdgeFillSpv, sizeof(kEdgeFillSpv))) return false;
        VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSlots},
                                         {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * kSlots}};
        VkDescriptorPoolCreateInfo poi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poi.maxSets = 2 * kSlots;
        poi.poolSizeCount = 2;
        poi.pPoolSizes = sizes;
        if (create_pool_(device_, &poi, nullptr, &pool_) != VK_SUCCESS) return fail("vkCreateDescriptorPool");
        for (Pipeline* p : {&motion_, &edge_}) {
            VkDescriptorSetLayout layouts[kSlots];
            for (auto& l : layouts) l = p->set_layout;
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = pool_;
            ai.descriptorSetCount = kSlots;
            ai.pSetLayouts = layouts;
            if (allocate_sets_(device_, &ai, p->sets) != VK_SUCCESS) return fail("vkAllocateDescriptorSets");
        }
        return true;
    }

    // The image at the render size; the device is idle.
    bool resize(uint32_t w, uint32_t h) {
        drop_image();
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R16G16_SFLOAT;
        ii.extent = {w, h, 1};
        ii.mipLevels = ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        // fsr4vk samples it and, in some of its modes, copies it
        ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (create_image_(device_, &ii, nullptr, &image_) != VK_SUCCESS) return fail("vkCreateImage");
        VkMemoryRequirements req{};
        image_requirements_(device_, image_, &req);
        uint32_t type = UINT32_MAX;
        for (uint32_t i = 0; i < memory_.memoryTypeCount && type == UINT32_MAX; ++i)
            if ((req.memoryTypeBits & (1u << i)) &&
                (memory_.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                type = i;
        for (uint32_t i = 0; i < memory_.memoryTypeCount && type == UINT32_MAX; ++i)
            if (req.memoryTypeBits & (1u << i)) type = i;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = type;
        if (type == UINT32_MAX || allocate_(device_, &mai, nullptr, &memory_block_) != VK_SUCCESS)
            return fail("vkAllocateMemory");
        if (bind_(device_, image_, memory_block_, 0) != VK_SUCCESS) return fail("vkBindImageMemory");
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image_;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = VK_FORMAT_R16G16_SFLOAT;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (create_view_(device_, &vi, nullptr, &view_) != VK_SUCCESS) return fail("vkCreateImageView");
        width_ = w;
        height_ = h;
        for (auto& v : motion_.written) v = 0; // every set names the old image: written again at its next use
        return true;
    }

    // Records the copy into the frame's command buffer and points `out` at the image fsr4vk is to read.
    bool record(const HailstoneUpscalerFrame* f, FfxApiResource& out) {
        const HailstoneUpscalerImage& m = f->motion;
        if (!view_ || m.width > width_ || m.height > height_ || !m.view) return fail("no motion image to copy");
        // A slot's set is written only when its frame comes round again, and so is no longer in flight.
        const uint32_t slot = f->frame_slot % kSlots;
        if (f->frames_in_flight > kSlots) return fail("more frames in flight than it has descriptor sets for");
        if (motion_.written[slot] != m.view) {
            VkDescriptorImageInfo src{sampler_, reinterpret_cast<VkImageView>(static_cast<uintptr_t>(m.view)),
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo dst{VK_NULL_HANDLE, view_, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet w[2]{};
            for (int i = 0; i < 2; ++i) {
                w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                w[i].dstSet = motion_.sets[slot];
                w[i].dstBinding = static_cast<uint32_t>(i);
                w[i].descriptorCount = 1;
            }
            w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w[0].pImageInfo = &src;
            w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w[1].pImageInfo = &dst;
            update_sets_(device_, 2, w, 0, nullptr);
            motion_.written[slot] = m.view;
        }
        auto cmd = static_cast<VkCommandBuffer>(f->command_buffer);
        // After whatever read it last (the previous frame's upscale), its old contents dropped.
        VkImageMemoryBarrier2 to_write{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        to_write.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        to_write.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        to_write.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        to_write.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        to_write.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        to_write.srcQueueFamilyIndex = to_write.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_write.image = image_;
        to_write.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &to_write;
        barrier_(cmd, &dep);
        bind_pipeline_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, motion_.pipeline);
        bind_sets_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, motion_.layout, 0, 1, &motion_.sets[slot], 0, nullptr);
        const uint32_t size[2] = {m.width, m.height};
        push_(cmd, motion_.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(size), size);
        dispatch_(cmd, (m.width + 7) / 8, (m.height + 7) / 8, 1);
        // Read by fsr4vk's passes (compute, and copies in some of its modes).
        VkImageMemoryBarrier2 to_read = to_write;
        to_read.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        to_read.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        to_read.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        to_read.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
        to_read.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        dep.pImageMemoryBarriers = &to_read;
        barrier_(cmd, &dep);

        out = FfxApiResource{};
        out.resource = image_;
        out.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
        out.description.format = FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
        out.description.width = m.width;
        out.description.height = m.height;
        out.description.depth = 1;
        out.description.mipCount = 1;
        out.description.usage = FFX_API_RESOURCE_USAGE_READ_ONLY;
        out.state = FFX_API_RESOURCE_STATE_COMPUTE_READ;
        return true;
    }

    // fsr4vk's 4.1.1 leaves the last column or row of an odd-sized output unwritten (its INTEGRATION-CONTRACT.md,
    // "Known 4.1.1 limitation"; a 1920x963 view on the AYN Odin 3 showed a black bottom row). The client wants all of
    // it written: after fsr4vk's passes a compute pass (shaders/edge_fill.comp) gives that edge the pixels beside it.
    // The output is a storage image but not a transfer source, so it cannot be copied.
    bool fill_odd_edges(const HailstoneUpscalerFrame* f) {
        const HailstoneUpscalerImage& o = f->output;
        const uint32_t w = o.width, h = o.height;
        if ((w % 2 == 0 && h % 2 == 0) || w < 2 || h < 2) return true;
        if (!o.view) return fail("no output view");
        const uint32_t slot = f->frame_slot % kSlots; // record() has checked frames_in_flight
        if (edge_.written[slot] != o.view) {
            VkDescriptorImageInfo img{VK_NULL_HANDLE, reinterpret_cast<VkImageView>(static_cast<uintptr_t>(o.view)),
                                      VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            wr.dstSet = edge_.sets[slot];
            wr.descriptorCount = 1;
            wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wr.pImageInfo = &img;
            update_sets_(device_, 1, &wr, 0, nullptr);
            edge_.written[slot] = o.view;
        }
        auto cmd = static_cast<VkCommandBuffer>(f->command_buffer);
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; // fsr4vk's last pass, compute or copy
        mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        mb.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &mb;
        barrier_(cmd, &dep);
        bind_pipeline_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, edge_.pipeline);
        bind_sets_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, edge_.layout, 0, 1, &edge_.sets[slot], 0, nullptr);
        const uint32_t size[2] = {w, h};
        push_(cmd, edge_.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(size), size);
        const uint32_t pixels = (w % 2 ? h - 1 : 0) + (h % 2 ? w : 0);
        dispatch_(cmd, (pixels + 63) / 64, 1, 1);
        // The client makes the output visible to its fragment shaders after the call; this makes these writes
        // available to that barrier as fsr4vk's are.
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT;
        barrier_(cmd, &dep);
        return true;
    }

    // Everything; the device is idle.
    void stop() {
        drop_image();
        if (!device_) return;
        if (pool_) destroy_pool_(device_, pool_, nullptr);
        pool_ = VK_NULL_HANDLE;
        for (Pipeline* p : {&motion_, &edge_}) {
            if (p->pipeline) destroy_pipeline_(device_, p->pipeline, nullptr);
            if (p->layout) destroy_layout_(device_, p->layout, nullptr);
            if (p->set_layout) destroy_set_layout_(device_, p->set_layout, nullptr);
            *p = Pipeline{};
        }
        if (sampler_) destroy_sampler_(device_, sampler_, nullptr);
        sampler_ = VK_NULL_HANDLE;
    }

private:
    static constexpr uint32_t kSlots = 8;

    // A compute pipeline with one descriptor set per frame slot, each rewritten when the view it names changes.
    struct Pipeline {
        VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkDescriptorSet sets[kSlots]{};
        uint64_t written[kSlots]{}; // the view each set was last written with
    };

    // Its set layout from `bindings`, a push constant of two uints (the size), and the pipeline from `code`.
    bool make_pipeline(Pipeline& p, const VkDescriptorSetLayoutBinding* bindings, uint32_t count, const uint32_t* code,
                       size_t bytes) {
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = count;
        li.pBindings = bindings;
        if (create_set_layout_(device_, &li, nullptr, &p.set_layout) != VK_SUCCESS)
            return fail("vkCreateDescriptorSetLayout");
        VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 2 * sizeof(uint32_t)};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &p.set_layout;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &range;
        if (create_layout_(device_, &pli, nullptr, &p.layout) != VK_SUCCESS) return fail("vkCreatePipelineLayout");
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = bytes;
        mi.pCode = code;
        VkShaderModule module = VK_NULL_HANDLE;
        if (create_module_(device_, &mi, nullptr, &module) != VK_SUCCESS) return fail("vkCreateShaderModule");
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        ci.layout = p.layout;
        const VkResult made = create_pipelines_(device_, VK_NULL_HANDLE, 1, &ci, nullptr, &p.pipeline);
        destroy_module_(device_, module, nullptr);
        return made == VK_SUCCESS || fail("vkCreateComputePipelines");
    }

    bool fail(const char* what) {
        say(HAILSTONE_UPSCALER_LOG_ERROR, std::string("motion copy for fsr4vk: ") + what);
        return false;
    }
    void drop_image() {
        if (view_) destroy_view_(device_, view_, nullptr);
        if (image_) destroy_image_(device_, image_, nullptr);
        if (memory_block_) free_(device_, memory_block_, nullptr);
        view_ = VK_NULL_HANDLE;
        image_ = VK_NULL_HANDLE;
        memory_block_ = VK_NULL_HANDLE;
        width_ = height_ = 0;
    }

    VkDevice device_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory_{};
    VkSampler sampler_ = VK_NULL_HANDLE;
    Pipeline motion_; // shaders/motion_rg.comp
    Pipeline edge_;   // shaders/edge_fill.comp
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkImage image_ = VK_NULL_HANDLE;
    VkDeviceMemory memory_block_ = VK_NULL_HANDLE;
    VkImageView view_ = VK_NULL_HANDLE;
    uint32_t width_ = 0, height_ = 0;

    PFN_vkCreateImage create_image_ = nullptr;
    PFN_vkDestroyImage destroy_image_ = nullptr;
    PFN_vkGetImageMemoryRequirements image_requirements_ = nullptr;
    PFN_vkAllocateMemory allocate_ = nullptr;
    PFN_vkFreeMemory free_ = nullptr;
    PFN_vkBindImageMemory bind_ = nullptr;
    PFN_vkCreateImageView create_view_ = nullptr;
    PFN_vkDestroyImageView destroy_view_ = nullptr;
    PFN_vkCreateSampler create_sampler_ = nullptr;
    PFN_vkDestroySampler destroy_sampler_ = nullptr;
    PFN_vkCreateDescriptorSetLayout create_set_layout_ = nullptr;
    PFN_vkDestroyDescriptorSetLayout destroy_set_layout_ = nullptr;
    PFN_vkCreatePipelineLayout create_layout_ = nullptr;
    PFN_vkDestroyPipelineLayout destroy_layout_ = nullptr;
    PFN_vkCreateShaderModule create_module_ = nullptr;
    PFN_vkDestroyShaderModule destroy_module_ = nullptr;
    PFN_vkCreateComputePipelines create_pipelines_ = nullptr;
    PFN_vkDestroyPipeline destroy_pipeline_ = nullptr;
    PFN_vkCreateDescriptorPool create_pool_ = nullptr;
    PFN_vkDestroyDescriptorPool destroy_pool_ = nullptr;
    PFN_vkAllocateDescriptorSets allocate_sets_ = nullptr;
    PFN_vkUpdateDescriptorSets update_sets_ = nullptr;
    PFN_vkCmdPipelineBarrier2 barrier_ = nullptr;
    PFN_vkCmdBindPipeline bind_pipeline_ = nullptr;
    PFN_vkCmdBindDescriptorSets bind_sets_ = nullptr;
    PFN_vkCmdPushConstants push_ = nullptr;
    PFN_vkCmdDispatch dispatch_ = nullptr;
};
MotionRg g_motion;
#else
constexpr ffxStructType_t kBackendVkDesc = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
#endif

VkDeviceContext g_device{};
uint32_t g_queue_family = 0;
ffxContext g_context = nullptr;
bool g_reactive = false;
uint64_t g_fsr4_version = 0;
std::string g_version_name;

// The newest FSR 4 provider the runtime offers on this device (its name starts with "4."), or 0.
uint64_t find_fsr4() {
    ffxQueryDescGetVersions q{};
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    q.device = &g_device;
    uint64_t count = 0;
    q.outputCount = &count;
    if (!ok(g_query(nullptr, &q.header), "ffxQuery (versions)") || count == 0) return 0;
    std::vector<uint64_t> ids(count);
    std::vector<const char*> names(count);
    q.versionIds = ids.data();
    q.versionNames = names.data();
    if (!ok(g_query(nullptr, &q.header), "ffxQuery (versions)")) return 0;
    std::string listed;
    uint64_t best = 0;
    for (uint64_t i = 0; i < count; ++i) {
        std::string name = names[i] ? names[i] : "";
        name.erase(0, name.find_first_not_of(' ')); // fsr4vk's names start with a space (" 4.1.1 VK INT8")
        listed += (listed.empty() ? "" : ", ") + name;
        if (name.rfind("4.", 0) == 0 && !best) { // the runtime lists the newest first
            best = ids[i];
            g_version_name = name; // copied: the runtime's names may be overwritten by a later query
        }
    }
    say(HAILSTONE_UPSCALER_LOG_INFO, "FSR versions on this GPU: " + listed);
    return best;
}

int create(void*, const HailstoneUpscalerDevice* d) {
    g_reactive = (d->flags & HAILSTONE_UPSCALER_DEVICE_REACTIVE) != 0;
    g_device.vkDevice = static_cast<VkDevice>(d->device);
    g_device.vkPhysicalDevice = static_cast<VkPhysicalDevice>(d->physical_device);
    g_device.vkDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(d->get_device_proc_addr);
    g_queue_family = d->queue_family;
    g_fsr4_version = find_fsr4();
    if (!g_fsr4_version) {
        say(HAILSTONE_UPSCALER_LOG_INFO, "FSR 4 does not run on this GPU or driver");
        return 0;
    }
#if !defined(_WIN32)
    if (!g_motion.start(d)) return 0; // the client calls destroy, which stops it
#endif
    return 1;
}

void destroy_context() {
    if (g_context) g_destroy(&g_context, nullptr);
    g_context = nullptr;
}

void ffx_message(uint32_t type, const wchar_t* message) {
    if (!message) return;
    std::string text;
    for (const wchar_t* p = message; *p; ++p) text += *p < 0x80 ? static_cast<char>(*p) : '?';
    say(type == FFX_API_MESSAGE_TYPE_ERROR ? HAILSTONE_UPSCALER_LOG_ERROR : HAILSTONE_UPSCALER_LOG_WARN, "FSR: " + text);
}


int resize(void*, uint32_t rw, uint32_t rh, uint32_t vw, uint32_t vh) {
    destroy_context(); // the device is idle
#if !defined(_WIN32)
    // fsr4vk's bounds (its contract's "Input, API, and lifetime"): 64x64 to 3840x2160, the output no smaller than the
    // input. Outside them the client uses its own FSR 3.1.
    if (rw < 64 || rh < 64 || vw > 3840 || vh > 2160 || rw > vw || rh > vh) {
        say(HAILSTONE_UPSCALER_LOG_WARN, "FSR 4 upscales only to 3840x2160 at most, from 64x64 at least; not " +
                                             std::to_string(rw) + "x" + std::to_string(rh) + " to " + std::to_string(vw) +
                                             "x" + std::to_string(vh));
        return 0;
    }
    if (!g_motion.resize(rw, rh)) return 0;
#endif
    ffxCreateBackendVKDesc backend{};
    backend.header.type = kBackendVkDesc;
    backend.deviceContext = g_device;
    ffxOverrideVersion version{};
    version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    version.versionId = g_fsr4_version;
    ffxCreateContextDescUpscaleVersion api{};
    api.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    api.version = FFX_UPSCALER_VERSION;
    ffxCreateContextDescUpscale desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    desc.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    desc.maxRenderSize = {rw, rh};
    desc.maxUpscaleSize = {vw, vh};
    desc.fpMessage = ffx_message;
    desc.header.pNext = &backend.header;
    backend.header.pNext = &version.header;
    version.header.pNext = &api.header;
#if !defined(_WIN32)
    Fsr4vkApiVersion api_version{};
    api_version.header.type = kFsr4vkApiVersionDesc;
    api_version.apiVersion = VK_API_VERSION_1_3; // the client's instance
    Fsr4vkDeviceFeatures made{};
    made.header.type = kFsr4vkDeviceFeaturesDesc;
    made.enabledFlags = 0;
    made.apiVersion = VK_API_VERSION_1_3;
    made.queueFamilyIndex = g_queue_family;
    api.header.pNext = &api_version.header;
    api_version.header.pNext = &made.header;
#endif
    if (!ok(g_create(&g_context, &desc.header, nullptr), "ffxCreateContext (upscale)")) {
        g_context = nullptr;
        return 0;
    }
    say(HAILSTONE_UPSCALER_LOG_INFO, "FSR " + g_version_name + ": " + std::to_string(rw) + "x" + std::to_string(rh) +
                                         " to " + std::to_string(vw) + "x" + std::to_string(vh));
    return 1;
}

uint32_t surface_format(uint32_t vk) {
    switch (static_cast<VkFormat>(vk)) {
    case VK_FORMAT_R16G16B16A16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case VK_FORMAT_R8_UNORM: return FFX_API_SURFACE_FORMAT_R8_UNORM;
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return FFX_API_SURFACE_FORMAT_R32_FLOAT;
    case VK_FORMAT_D24_UNORM_S8_UINT: return FFX_API_SURFACE_FORMAT_R32_UINT;
    default: return FFX_API_SURFACE_FORMAT_UNKNOWN;
    }
}

FfxApiResource resource_of(const HailstoneUpscalerImage& i, bool output) {
    FfxApiResource r{};
    if (!i.image) return r;
    r.resource = reinterpret_cast<void*>(static_cast<uintptr_t>(i.image));
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    r.description.format = surface_format(i.format);
    r.description.width = i.width;
    r.description.height = i.height;
    r.description.depth = 1;
    r.description.mipCount = 1;
    r.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
    r.description.usage = output ? FFX_API_RESOURCE_USAGE_UAV
                          : (i.aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? FFX_API_RESOURCE_USAGE_DEPTHTARGET
                                                                   : FFX_API_RESOURCE_USAGE_READ_ONLY;
    r.state = output ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ;
    return r;
}

int evaluate(void*, const HailstoneUpscalerFrame* f) {
    if (!g_context) return 0;
    ffxDispatchDescUpscale d{};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = f->command_buffer;
    d.color = resource_of(f->color, false);
    d.depth = resource_of(f->depth, false);
    d.motionVectors = resource_of(f->motion, false);
#if defined(_WIN32)
    if (g_reactive && f->reactive.image) d.reactive = resource_of(f->reactive, false);
#endif // fsr4vk does not read a reactive mask (and says so each time it is given one)
    d.output = resource_of(f->output, true);
    d.jitterOffset = {f->jitter_x, f->jitter_y};
    d.motionVectorScale = {f->motion_scale_x, f->motion_scale_y};
    d.renderSize = {f->color.width, f->color.height};
    d.upscaleSize = {f->output.width, f->output.height};
#if defined(_WIN32)
    d.enableSharpening = f->sharpness > 0.0f; // fsr4vk has none: the client's RCAS sharpens after it instead
#else
    if (!g_motion.record(f, d.motionVectors)) return 0;
#endif
    d.sharpness = f->sharpness;
    d.frameTimeDelta = f->frame_seconds * 1000.0f; // milliseconds
    d.preExposure = 1.0f;                          // the scene as drawn, as the client's own FSR 3.1 gets it
    d.reset = (f->flags & HAILSTONE_UPSCALER_FRAME_RESET) != 0;
    d.cameraNear = f->near_plane;
    d.cameraFar = f->far_plane;
    d.cameraFovAngleVertical = f->fov_y;
    d.viewSpaceToMetersFactor = 1.0f; // the SDK's default, as the client's own FSR 3.1 gives
    if (!ok(g_dispatch(&g_context, &d.header), "ffxDispatch (upscale)")) return 0;
#if !defined(_WIN32)
    if (!g_motion.fill_odd_edges(f)) return 0;
#endif
    return 1;
}

void destroy(void*) {
    destroy_context();
#if !defined(_WIN32)
    g_motion.stop();
#endif
}

const HailstoneUpscaler g_table = {
    HAILSTONE_UPSCALER_ABI,
    sizeof(HailstoneUpscaler),
    "AMD FSR 4",
#if defined(_WIN32)
    HAILSTONE_UPSCALER_SHARPENS, // FSR's own RCAS at display.sharpness
#else
    0, // fsr4vk does not sharpen: the client's RCAS runs after it
#endif
    0,
    instance_requirements,
    device_requirements,
    create,
    resize,
    evaluate,
    destroy,
};

} // namespace

HAILSTONE_UPSCALER_API const HailstoneUpscaler* hailstone_upscaler(const HailstoneUpscalerHost* host) {
    if (!host || host->abi < 1 || host->size < sizeof(HailstoneUpscalerHost)) return nullptr;
    g_host = host;
    if (!g_library && !load_api()) return nullptr;
    return &g_table;
}
