#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// --- НАСТРОЙКИ ПОДМЕНЫ И ФИЛЬТРАЦИИ ДЛЯ MALI-G615 / MT6878 ---
// 0x13B5 = ARM; при необходимости можно поменять на 0x10DE / 0x1002 / 0x8086
static constexpr uint32_t SPOOF_VENDOR_ID = 0x13B5;
static constexpr uint32_t SPOOF_DEVICE_ID = 0x0615;
static constexpr const char* SPOOF_DEVICE_NAME = "Mali-G615 (MT6878 Wrapper)";
static constexpr VkPhysicalDeviceType SPOOF_DEVICE_TYPE = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;

// Расширения Instance, которые вырезаются при вызове vkCreateInstance
static constexpr const char* BLOCKED_INSTANCE_EXTS[] = {
    "VK_KHR_get_surface_capabilities2",
    "VK_EXT_debug_utils",
    nullptr
};

// Расширения Device, которые скрываются при перечислении расширений GPU
static constexpr const char* BLOCKED_DEVICE_EXTS[] = {
    "VK_EXT_mesh_shader",
    "VK_KHR_fragment_shading_rate",
    "VK_EXT_transform_feedback",
    nullptr
};
// ------------------------------------------------------------

static void* sys_vulkan_handle = nullptr;
static PFN_vkGetInstanceProcAddr real_GetInstanceProcAddr = nullptr;
static PFN_vkGetPhysicalDeviceProperties real_GetPhysicalDeviceProperties = nullptr;
static PFN_vkGetPhysicalDeviceProperties2 real_GetPhysicalDeviceProperties2 = nullptr;
static PFN_vkEnumerateDeviceExtensionProperties real_EnumerateDeviceExtensionProperties = nullptr;

static bool is_in_list(const char* name, const char* const* list) {
    if (!name || !list) return false;
    for (int i = 0; list[i] != nullptr; ++i) {
        if (strcmp(name, list[i]) == 0) return true;
    }
    return false;
}

static void init_system_driver() {
    if (real_GetInstanceProcAddr) return;

    sys_vulkan_handle = dlopen("/vendor/lib64/hw/vulkan.mali.so", RTLD_NOW | RTLD_LOCAL);
    if (!sys_vulkan_handle) {
        sys_vulkan_handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    }

    if (sys_vulkan_handle) {
        real_GetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            dlsym(sys_vulkan_handle, "vk_icdGetInstanceProcAddr"));
        if (!real_GetInstanceProcAddr) {
            real_GetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                dlsym(sys_vulkan_handle, "vkGetInstanceProcAddr"));
        }
    }
}

static void patch_device_properties(VkPhysicalDeviceProperties* props) {
    if (!props) return;
    props->vendorID = SPOOF_VENDOR_ID;
    props->deviceID = SPOOF_DEVICE_ID;
    props->deviceType = SPOOF_DEVICE_TYPE;
    memset(props->deviceName, 0, VK_MAX_PHYSICAL_DEVICE_NAME_SIZE);
    snprintf(props->deviceName, VK_MAX_PHYSICAL_DEVICE_NAME_SIZE, "%s", SPOOF_DEVICE_NAME);
}

static VKAPI_ATTR void VKAPI_CALL hook_GetPhysicalDeviceProperties(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties* pProperties
) {
    if (real_GetPhysicalDeviceProperties) {
        real_GetPhysicalDeviceProperties(physicalDevice, pProperties);
        patch_device_properties(pProperties);
    }
}

static VKAPI_ATTR void VKAPI_CALL hook_GetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties2* pProperties
) {
    if (real_GetPhysicalDeviceProperties2) {
        real_GetPhysicalDeviceProperties2(physicalDevice, pProperties);
        if (pProperties) {
            patch_device_properties(&pProperties->properties);
        }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL hook_EnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice,
    const char* pLayerName,
    uint32_t* pPropertyCount,
    VkExtensionProperties* pProperties
) {
    if (!real_EnumerateDeviceExtensionProperties || !pPropertyCount) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    uint32_t totalCount = 0;
    VkResult res = real_EnumerateDeviceExtensionProperties(physicalDevice, pLayerName, &totalCount, nullptr);
    if (res != VK_SUCCESS || totalCount == 0) {
        *pPropertyCount = 0;
        return res;
    }

    VkExtensionProperties tempAll[512];
    uint32_t fetchCount = (totalCount > 512) ? 512 : totalCount;
    res = real_EnumerateDeviceExtensionProperties(physicalDevice, pLayerName, &fetchCount, tempAll);
    if (res != VK_SUCCESS) return res;

    uint32_t filteredCount = 0;
    for (uint32_t i = 0; i < fetchCount; ++i) {
        if (!is_in_list(tempAll[i].extensionName, BLOCKED_DEVICE_EXTS)) {
            if (pProperties && filteredCount < *pPropertyCount) {
                pProperties[filteredCount] = tempAll[i];
            }
            filteredCount++;
        }
    }

    if (!pProperties) {
        *pPropertyCount = filteredCount;
        return VK_SUCCESS;
    }

    *pPropertyCount = (filteredCount > *pPropertyCount) ? *pPropertyCount : filteredCount;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hook_CreateInstance(
    const VkInstanceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkInstance* pInstance
) {
    PFN_vkCreateInstance real_CreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
        real_GetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!real_CreateInstance) return VK_ERROR_OUT_OF_HOST_MEMORY;

    if (!pCreateInfo || pCreateInfo->enabledExtensionCount == 0 || !pCreateInfo->ppEnabledExtensionNames) {
        return real_CreateInstance(pCreateInfo, pAllocator, pInstance);
    }

    const char* filteredExts[128];
    uint32_t count = 0;
    for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount && count < 128; ++i) {
        const char* ext = pCreateInfo->ppEnabledExtensionNames[i];
        if (!is_in_list(ext, BLOCKED_INSTANCE_EXTS)) {
            filteredExts[count++] = ext;
        }
    }

    VkInstanceCreateInfo modifiedInfo = *pCreateInfo;
    modifiedInfo.enabledExtensionCount = count;
    modifiedInfo.ppEnabledExtensionNames = (count > 0) ? filteredExts : nullptr;

    return real_CreateInstance(&modifiedInfo, pAllocator, pInstance);
}

extern "C" VKAPI_ATTR uint32_t VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(
    uint32_t* pSupportedVersion
) {
    if (pSupportedVersion && *pSupportedVersion > 5) {
        *pSupportedVersion = 5;
    }
    return VK_SUCCESS;
}

extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(
    VkInstance instance,
    const char* pName
) {
    init_system_driver();
    if (!real_GetInstanceProcAddr || !pName) return nullptr;

    if (strcmp(pName, "vkCreateInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(hook_CreateInstance);
    }
    if (strcmp(pName, "vkGetPhysicalDeviceProperties") == 0) {
        if (!real_GetPhysicalDeviceProperties && instance) {
            real_GetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
                real_GetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties"));
        }
        return reinterpret_cast<PFN_vkVoidFunction>(hook_GetPhysicalDeviceProperties);
    }
    if (strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0) {
        if (!real_GetPhysicalDeviceProperties2 && instance) {
            PFN_vkGetPhysicalDeviceProperties2 fn = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
                real_GetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"));
            if (!fn) {
                fn = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
                    real_GetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2KHR"));
            }
            real_GetPhysicalDeviceProperties2 = fn;
        }
        return reinterpret_cast<PFN_vkVoidFunction>(hook_GetPhysicalDeviceProperties2);
    }
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) {
        if (!real_EnumerateDeviceExtensionProperties && instance) {
            real_EnumerateDeviceExtensionProperties = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
                real_GetInstanceProcAddr(instance, "vkEnumerateDeviceExtensionProperties"));
        }
        return reinterpret_cast<PFN_vkVoidFunction>(hook_EnumerateDeviceExtensionProperties);
    }

    return real_GetInstanceProcAddr(instance, pName);
}
