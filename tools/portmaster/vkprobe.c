/*
 * vkprobe: what the device's Vulkan driver offers, for the GPU renderer
 * (--gs=sdlgpu, SDL3 GPU on Vulkan). Prints the loader's instance
 * extensions, every physical device with its properties, the features SDL
 * GPU asks for, its extensions and queues, and the displays VK_KHR_display
 * can drive (the way SDL reaches the screen without a desktop).
 *
 * Loads libvulkan.so.1 at run time, so it starts even where there is none.
 * Point the loader at a driver with VK_ICD_FILENAMES=/path/to/icd.json.
 *
 * Build (Vulkan headers from SDL3's source tree, or any Vulkan SDK):
 *   clang --target=aarch64-linux-gnu --sysroot=$DQ8_SYSROOT -fuse-ld=lld -O2 \
 *     -I<SDL3 src>/src/video/khronos -o vkprobe tools/portmaster/vkprobe.c -ldl
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static PFN_vkGetInstanceProcAddr getProc;

#define LOAD(inst, name) PFN_##name name = (PFN_##name)getProc(inst, #name)

static int hasExtension(const VkExtensionProperties *list, uint32_t count, const char *name)
{
    for (uint32_t i = 0; i < count; ++i)
        if (strcmp(list[i].extensionName, name) == 0)
            return 1;
    return 0;
}

int main(void)
{
    const char *icd = getenv("VK_ICD_FILENAMES");
    printf("VK_ICD_FILENAMES=%s\n", icd ? icd : "(unset)");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib)
    {
        printf("FAIL: no libvulkan.so.1 (%s)\n", dlerror());
        return 1;
    }
    getProc = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!getProc)
    {
        printf("FAIL: libvulkan.so.1 has no vkGetInstanceProcAddr\n");
        return 1;
    }

    LOAD(NULL, vkEnumerateInstanceExtensionProperties);
    LOAD(NULL, vkCreateInstance);
    uint32_t loaderVersion = VK_API_VERSION_1_0;
    PFN_vkEnumerateInstanceVersion enumVersion =
        (PFN_vkEnumerateInstanceVersion)getProc(NULL, "vkEnumerateInstanceVersion");
    if (enumVersion)
        enumVersion(&loaderVersion);
    printf("loader API %u.%u.%u\n", VK_VERSION_MAJOR(loaderVersion), VK_VERSION_MINOR(loaderVersion),
           VK_VERSION_PATCH(loaderVersion));

    uint32_t extCount = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &extCount, NULL);
    VkExtensionProperties *exts = calloc(extCount ? extCount : 1, sizeof(*exts));
    vkEnumerateInstanceExtensionProperties(NULL, &extCount, exts);
    printf("instance extensions (%u):\n", extCount);
    for (uint32_t i = 0; i < extCount; ++i)
        printf("  %s\n", exts[i].extensionName);

    LOAD(NULL, vkEnumerateInstanceLayerProperties);
    uint32_t layerCount = 0;
    if (vkEnumerateInstanceLayerProperties)
        vkEnumerateInstanceLayerProperties(&layerCount, NULL);
    VkLayerProperties *layers = calloc(layerCount ? layerCount : 1, sizeof(*layers));
    if (layerCount)
        vkEnumerateInstanceLayerProperties(&layerCount, layers);
    printf("instance layers (%u):\n", layerCount);
    for (uint32_t i = 0; i < layerCount; ++i)
        printf("  %s %u.%u.%u\n", layers[i].layerName, VK_VERSION_MAJOR(layers[i].specVersion),
               VK_VERSION_MINOR(layers[i].specVersion), VK_VERSION_PATCH(layers[i].specVersion));
    free(layers);

    const char *wanted[] = {"VK_KHR_surface", "VK_KHR_display", "VK_KHR_get_physical_device_properties2"};
    const char *enabled[3];
    uint32_t enabledCount = 0;
    for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); ++i)
        if (hasExtension(exts, extCount, wanted[i]))
            enabled[enabledCount++] = wanted[i];
    const int haveDisplay = hasExtension(exts, extCount, "VK_KHR_display");

    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "vkprobe";
    app.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = enabledCount;
    ici.ppEnabledExtensionNames = enabled;
    VkInstance instance;
    VkResult r = vkCreateInstance(&ici, NULL, &instance);
    if (r != VK_SUCCESS)
    {
        printf("FAIL: vkCreateInstance returned %d\n", (int)r);
        return 1;
    }

    LOAD(instance, vkEnumeratePhysicalDevices);
    LOAD(instance, vkGetPhysicalDeviceProperties);
    LOAD(instance, vkGetPhysicalDeviceFeatures);
    LOAD(instance, vkEnumerateDeviceExtensionProperties);
    LOAD(instance, vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD(instance, vkGetPhysicalDeviceMemoryProperties);
    uint32_t devCount = 0;
    r = vkEnumeratePhysicalDevices(instance, &devCount, NULL);
    printf("physical devices: %u (result %d)\n", devCount, (int)r);
    if (devCount == 0)
    {
        printf("FAIL: the driver lists no GPU\n");
        return 1;
    }
    VkPhysicalDevice *devs = calloc(devCount, sizeof(*devs));
    vkEnumeratePhysicalDevices(instance, &devCount, devs);
    for (uint32_t d = 0; d < devCount; ++d)
    {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devs[d], &p);
        printf("device %u: %s, type %d, API %u.%u.%u, driver 0x%x, vendor 0x%x\n", d, p.deviceName,
               (int)p.deviceType, VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion),
               VK_VERSION_PATCH(p.apiVersion), p.driverVersion, p.vendorID);
        printf("  maxImageDimension2D %u, maxColorAttachments %u, maxBoundDescriptorSets %u, "
               "maxPerStageDescriptorSampledImages %u, maxStorageBufferRange %u, maxPushConstantsSize %u\n",
               p.limits.maxImageDimension2D, p.limits.maxColorAttachments, p.limits.maxBoundDescriptorSets,
               p.limits.maxPerStageDescriptorSampledImages, p.limits.maxStorageBufferRange,
               p.limits.maxPushConstantsSize);
        VkPhysicalDeviceFeatures f;
        vkGetPhysicalDeviceFeatures(devs[d], &f);
        printf("  features: independentBlend %u, imageCubeArray %u, depthClamp %u, shaderClipDistance %u, "
               "drawIndirectFirstInstance %u, sampleRateShading %u, fragmentStoresAndAtomics %u, "
               "dualSrcBlend %u, logicOp %u, shaderInt16 %u\n",
               f.independentBlend, f.imageCubeArray, f.depthClamp, f.shaderClipDistance,
               f.drawIndirectFirstInstance, f.sampleRateShading, f.fragmentStoresAndAtomics, f.dualSrcBlend,
               f.logicOp, f.shaderInt16);
        uint32_t dext = 0;
        vkEnumerateDeviceExtensionProperties(devs[d], NULL, &dext, NULL);
        VkExtensionProperties *de = calloc(dext ? dext : 1, sizeof(*de));
        vkEnumerateDeviceExtensionProperties(devs[d], NULL, &dext, de);
        printf("  device extensions (%u):\n", dext);
        for (uint32_t i = 0; i < dext; ++i)
            printf("    %s\n", de[i].extensionName);
        free(de);
        uint32_t qCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &qCount, NULL);
        VkQueueFamilyProperties *q = calloc(qCount ? qCount : 1, sizeof(*q));
        vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &qCount, q);
        for (uint32_t i = 0; i < qCount; ++i)
            printf("  queue family %u: flags 0x%x, count %u\n", i, q[i].queueFlags, q[i].queueCount);
        free(q);
        VkPhysicalDeviceMemoryProperties m;
        vkGetPhysicalDeviceMemoryProperties(devs[d], &m);
        for (uint32_t i = 0; i < m.memoryHeapCount; ++i)
            printf("  memory heap %u: %llu MB, flags 0x%x\n", i,
                   (unsigned long long)(m.memoryHeaps[i].size >> 20), m.memoryHeaps[i].flags);

        // What the GS renderer needs from each format it uses (SDL GPU picks
        // D32, then D24, then D16 for depth; the local-copy mapping is RGBA32UI).
        LOAD(instance, vkGetPhysicalDeviceFormatProperties);
        static const struct { VkFormat format; const char *name; } formats[] = {
            {VK_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM"},
            {VK_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM"},
            {VK_FORMAT_R32G32B32A32_UINT, "R32G32B32A32_UINT"},
            {VK_FORMAT_R32_UINT, "R32_UINT"},
            {VK_FORMAT_R8_UNORM, "R8_UNORM"},
            {VK_FORMAT_D16_UNORM, "D16_UNORM"},
            {VK_FORMAT_X8_D24_UNORM_PACK32, "X8_D24_UNORM_PACK32"},
            {VK_FORMAT_D24_UNORM_S8_UINT, "D24_UNORM_S8_UINT"},
            {VK_FORMAT_D32_SFLOAT, "D32_SFLOAT"},
            {VK_FORMAT_D32_SFLOAT_S8_UINT, "D32_SFLOAT_S8_UINT"},
        };
        printf("  format features (optimal tiling): sampled S, linear filter L, colour target C, blend B, "
               "depth target D, storage T, copy from F, copy to O\n");
        for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i)
        {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(devs[d], formats[i].format, &fp);
            const VkFormatFeatureFlags o = fp.optimalTilingFeatures;
            printf("    %-20s 0x%08x %c%c%c%c%c%c%c%c\n", formats[i].name, o,
                   (o & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ? 'S' : '-',
                   (o & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? 'L' : '-',
                   (o & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ? 'C' : '-',
                   (o & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) ? 'B' : '-',
                   (o & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? 'D' : '-',
                   (o & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ? 'T' : '-',
                   (o & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) ? 'F' : '-',
                   (o & VK_FORMAT_FEATURE_TRANSFER_DST_BIT) ? 'O' : '-');
        }

        if (haveDisplay)
        {
            LOAD(instance, vkGetPhysicalDeviceDisplayPropertiesKHR);
            LOAD(instance, vkGetDisplayModePropertiesKHR);
            LOAD(instance, vkGetPhysicalDeviceDisplayPlanePropertiesKHR);
            uint32_t nd = 0;
            r = vkGetPhysicalDeviceDisplayPropertiesKHR ? vkGetPhysicalDeviceDisplayPropertiesKHR(devs[d], &nd, NULL)
                                                        : VK_ERROR_EXTENSION_NOT_PRESENT;
            printf("  VK_KHR_display: %u displays (result %d)\n", nd, (int)r);
            VkDisplayPropertiesKHR *dp = calloc(nd ? nd : 1, sizeof(*dp));
            if (nd)
                vkGetPhysicalDeviceDisplayPropertiesKHR(devs[d], &nd, dp);
            for (uint32_t i = 0; i < nd; ++i)
            {
                printf("    display %u: %s, %ux%u\n", i, dp[i].displayName ? dp[i].displayName : "(no name)",
                       dp[i].physicalResolution.width, dp[i].physicalResolution.height);
                uint32_t nm = 0;
                vkGetDisplayModePropertiesKHR(devs[d], dp[i].display, &nm, NULL);
                VkDisplayModePropertiesKHR *mp = calloc(nm ? nm : 1, sizeof(*mp));
                vkGetDisplayModePropertiesKHR(devs[d], dp[i].display, &nm, mp);
                for (uint32_t k = 0; k < nm; ++k)
                    printf("      mode %ux%u @ %.2f Hz\n", mp[k].parameters.visibleRegion.width,
                           mp[k].parameters.visibleRegion.height, mp[k].parameters.refreshRate / 1000.0);
                free(mp);
            }
            free(dp);
            uint32_t np = 0;
            if (vkGetPhysicalDeviceDisplayPlanePropertiesKHR)
                vkGetPhysicalDeviceDisplayPlanePropertiesKHR(devs[d], &np, NULL);
            printf("    display planes: %u\n", np);
        }
    }
    printf("OK\n");
    return 0;
}
