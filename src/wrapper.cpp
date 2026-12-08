#include <vulkan/vulkan.h>
#include <android/log.h>
#include <dlfcn.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define LOG_TAG "MaliG615Wrapper"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

struct DriverHandles {
    void* lib_vulkan = nullptr;
    PFN_vkGetInstanceProcAddr real_get_instance_proc_addr = nullptr;
    PFN_vkGetDeviceProcAddr real_get_device_proc_addr = nullptr;
    bool initialized = false;
};

std::mutex g_mutex;
DriverHandles g_driver;

// Храним связку VkInstance -> реальный vkGetDeviceProcAddr конкретного инстанса
std::mutex g_instance_map_mutex;
std::unordered_map<VkInstance, PFN_vkGetDeviceProcAddr> g_instance_device_gpa;

bool ensure_system_vulkan_loaded() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_driver.initialized) {
        return g_driver.real_get_instance_proc_addr != nullptr;
    }
    g_driver.initialized = true;

    const char* candidates[] = {
        "libvulkan.so",
        "/system/lib64/libvulkan.so",
        "/vendor/lib64/hw/vulkan.mt6878.so",
        "/vendor/lib64/hw/vulkan.mali.so"
    };

    for (const char* path : candidates) {
        void* handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            continue;
        }

        auto gpa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            dlsym(handle, "vkGetInstanceProcAddr"));
        if (!gpa) {
            dlclose(handle);
            continue;
        }

        g_driver.lib_vulkan = handle;
        g_driver.real_get_instance_proc_addr = gpa;
        g_driver.real_get_device_proc_addr =
            reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                gpa(VK_NULL_HANDLE, "vkGetDeviceProcAddr"));

        LOGI("Loaded Vulkan driver from %s", path);
        return true;
    }

    LOGE("Failed to load system Vulkan library");
    return false;
}

PFN_vkGetDeviceProcAddr lookup_device_gpa(VkInstance instance) {
    if (instance != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> lock(g_instance_map_mutex);
        auto it = g_instance_device_gpa.find(instance);
        if (it != g_instance_device_gpa.end() && it->second != nullptr) {
            return it->second;
        }
    }
    if (g_driver.real_get_device_proc_addr != nullptr) {
        return g_driver.real_get_device_proc_addr;
    }
    if (g_driver.real_get_instance_proc_addr != nullptr && instance != VK_NULL_HANDLE) {
        return reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            g_driver.real_get_instance_proc_addr(instance, "vkGetDeviceProcAddr"));
    }
    return nullptr;
}

// Фильтруем только заведомо проблемные/лишние расширения, не трогая memory/swapchain/sync
bool is_problematic_device_extension(const char* name) {
    if (!name) return false;
    // Пример: если какой-то слой/рантайм конфликтует с эмуляцией, можно точечно исключить.
    // По умолчанию ничего не режем, чтобы не ломать dma_buf / external_memory / swapchain.
    return false;
}

VKAPI_ATTR VkResult VKAPI_CALL wrapped_vkCreateInstance(
    const VkInstanceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkInstance* pInstance) {
    if (!ensure_system_vulkan_loaded() || !pCreateInfo || !pInstance) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    auto real_create_instance = reinterpret_cast<PFN_vkCreateInstance>(
        g_driver.real_get_instance_proc_addr(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!real_create_instance) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkInstanceCreateInfo modified_info = *pCreateInfo;
    std::vector<const char*> enabled_exts;
    if (pCreateInfo->enabledExtensionCount > 0 && pCreateInfo->ppEnabledExtensionNames) {
        enabled_exts.reserve(pCreateInfo->enabledExtensionCount);
        for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
            const char* ext = pCreateInfo->ppEnabledExtensionNames[i];
            if (ext && !is_problematic_device_extension(ext)) {
                enabled_exts.push_back(ext);
            }
        }
        modified_info.enabledExtensionCount = static_cast<uint32_t>(enabled_exts.size());
        modified_info.ppEnabledExtensionNames =
            enabled_exts.empty() ? nullptr : enabled_exts.data();
    }

    VkResult res = real_create_instance(&modified_info, pAllocator, pInstance);
    if (res == VK_SUCCESS && *pInstance != VK_NULL_HANDLE) {
        auto dev_gpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            g_driver.real_get_instance_proc_addr(*pInstance, "vkGetDeviceProcAddr"));
        std::lock_guard<std::mutex> lock(g_instance_map_mutex);
        g_instance_device_gpa[*pInstance] = dev_gpa;
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL wrapped_vkDestroyInstance(
    VkInstance instance,
    const VkAllocationCallbacks* pAllocator) {
    if (instance != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> lock(g_instance_map_mutex);
        g_instance_device_gpa.erase(instance);
    }

    if (g_driver.real_get_instance_proc_addr) {
        auto real_destroy = reinterpret_cast<PFN_vkDestroyInstance>(
            g_driver.real_get_instance_proc_addr(instance, "vkCreateInstance")
                ? g_driver.real_get_instance_proc_addr(instance, "vkDestroyInstance")
                : nullptr);
        if (real_destroy) {
            real_destroy(instance, pAllocator);
        }
    }
}

VKAPI_ATTR void VKAPI_CALL wrapped_vkGetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties2* pProperties) {
    if (!g_driver.real_get_instance_proc_addr || !pProperties) return;

    auto real_fn = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        g_driver.real_get_instance_proc_addr(VK_NULL_HANDLE, "vkGetPhysicalDeviceProperties2"));
    if (!real_fn) {
        real_fn = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
            g_driver.real_get_instance_proc_addr(VK_NULL_HANDLE, "vkGetPhysicalDeviceProperties2KHR"));
    }
    if (real_fn) {
        real_fn(physicalDevice, pProperties);
    }

    // При необходимости можно скорректировать имя устройства/версию API без порчи pNext-цепочки
    if (pProperties->properties.deviceName[0] == '\0') {
        std::snprintf(pProperties->properties.deviceName,
                      VK_MAX_PHYSICAL_DEVICE_NAME_SIZE,
                      "Mali-G615 MC2 (MT6878)");
    }
}

VKAPI_ATTR VkResult VKAPI_CALL wrapped_vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkDevice* pDevice) {
    if (!g_driver.real_get_instance_proc_addr || !pCreateInfo || !pDevice) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    auto real_create_device = reinterpret_cast<PFN_vkCreateDevice>(
        g_driver.real_get_instance_proc_addr(VK_NULL_HANDLE, "vkCreateDevice"));
    if (!real_create_device) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkDeviceCreateInfo modified_info = *pCreateInfo;
    std::vector<const char*> filtered_exts;
    if (pCreateInfo->enabledExtensionCount > 0 && pCreateInfo->ppEnabledExtensionNames) {
        filtered_exts.reserve(pCreateInfo->enabledExtensionCount);
        for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
            const char* ext = pCreateInfo->ppEnabledExtensionNames[i];
            if (ext && !is_problematic_device_extension(ext)) {
                filtered_exts.push_back(ext);
            }
        }
        modified_info.enabledExtensionCount = static_cast<uint32_t>(filtered_exts.size());
        modified_info.ppEnabledExtensionNames =
            filtered_exts.empty() ? nullptr : filtered_exts.data();
    }

    return real_create_device(physicalDevice, &modified_info, pAllocator, pDevice);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL wrapped_vkGetDeviceProcAddr(
    VkDevice device,
    const char* pName) {
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkGetDeviceProcAddr);
    }

    PFN_vkGetDeviceProcAddr real_dev_gpa = lookup_device_gpa(VK_NULL_HANDLE);
    if (!real_dev_gpa) return nullptr;
    return real_dev_gpa(device, pName);
}

}  // namespace

extern "C" {

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(
    VkInstance instance,
    const char* pName) {
    if (!pName) return nullptr;
    if (!ensure_system_vulkan_loaded()) return nullptr;

    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(vkGetInstanceProcAddr);
    }
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkGetDeviceProcAddr);
    }
    if (std::strcmp(pName, "vkCreateInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkCreateInstance);
    }
    if (std::strcmp(pName, "vkDestroyInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkDestroyInstance);
    }
    if (std::strcmp(pName, "vkCreateDevice") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkCreateDevice);
    }
    if (std::strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0 ||
        std::strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrapped_vkGetPhysicalDeviceProperties2);
    }

    return g_driver.real_get_instance_proc_addr(instance, pName);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(
    VkDevice device,
    const char* pName) {
    return wrapped_vkGetDeviceProcAddr(device, pName);
}

}  // extern "C"
