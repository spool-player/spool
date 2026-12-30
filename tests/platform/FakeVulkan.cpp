#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <vulkan/vulkan.h>

extern "C" VkResult vkCreateInstance(const VkInstanceCreateInfo *, const VkAllocationCallbacks *, VkInstance *)
{
    if (getenv("VK_DRIVER_FILES"))
        return VK_ERROR_INITIALIZATION_FAILED;
    if (auto *file = fopen("probes", "a")) {
        fputs("probe\n", file);
        fclose(file);
    }
    const auto *mode = getenv("FAKE_DRIVER");
    if (!mode)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!strcmp(mode, "crash"))
        abort();
    if (!strcmp(mode, "hang"))
        sleep(60);
    if (!strcmp(mode, "slow"))
        sleep(2);
    return VK_SUCCESS;
}

extern "C" VkResult vkEnumeratePhysicalDevices(VkInstance, uint32_t *count, VkPhysicalDevice *devices)
{
    *count = 2;
    if (devices) {
        devices[0] = nullptr;
        devices[1] = reinterpret_cast<VkPhysicalDevice>(1);
    }
    return VK_SUCCESS;
}

extern "C" void vkGetPhysicalDeviceProperties(VkPhysicalDevice device, VkPhysicalDeviceProperties *info)
{
    info->deviceType = device && strcmp(getenv("FAKE_DRIVER"), "cpu") ? VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
                                                                      : VK_PHYSICAL_DEVICE_TYPE_CPU;
}
