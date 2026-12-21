// Native Vulkan bridge helper for the opt-in aarch64 runtime prototype.
// Loaded only from runtime/vk_bridge.py when --enable-vk-bridge is active.
// All host Vulkan entry points are resolved dynamically from vulkan-1.dll.
// Build: runtime/vk_bridge/build.bat (x64). No game or system files are touched.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

using u8 = uint8_t;
using u32 = uint32_t;
using i32 = int32_t;
using u64 = uint64_t;
using f32 = float;
using usz = uint64_t;
using BOOL32 = u32;

static_assert(sizeof(void*) == 8, "x64 build required");

// ---------------------------------------------------------------------------
// Vulkan constants and ABI structures (no Vulkan SDK dependency)
// ---------------------------------------------------------------------------
static constexpr i32 VK_SUCCESS = 0;
static constexpr i32 VK_INCOMPLETE = 5;
static constexpr i32 VK_ERROR_OUT_OF_HOST_MEMORY = -1;
static constexpr i32 VK_ERROR_OUT_OF_DEVICE_MEMORY = -2;
static constexpr i32 VK_ERROR_INITIALIZATION_FAILED = -3;
static constexpr i32 VK_ERROR_DEVICE_LOST = -4;
static constexpr i32 VK_ERROR_MEMORY_MAP_FAILED = -5;
static constexpr i32 VK_ERROR_EXTENSION_NOT_PRESENT = -7;
static constexpr u64 VK_WHOLE_SIZE = 0xFFFFFFFFFFFFFFFFull;

static constexpr u32 VK_STRUCTURE_TYPE_APPLICATION_INFO = 0;
static constexpr u32 VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1;
static constexpr u32 VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO = 2;
static constexpr u32 VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO = 3;
static constexpr u32 VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO = 5;
static constexpr u32 VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE = 6;
static constexpr u32 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 = 1000059000;
static constexpr u32 VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR = 1000008000;
static constexpr u32 VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR = 1000001000;
static constexpr u32 VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR = 1000009000;

static const char* const VALIDATION_LAYER = "VK_LAYER_KHRONOS_validation";

typedef u64 VkInstance;
typedef u64 VkPhysicalDevice;
typedef u64 VkDevice;
typedef u64 VkSurfaceKHR;
typedef u64 VkQueue;
typedef u64 VkSwapchainKHR;
typedef u64 VkDeviceMemory;
typedef u64 VkImage;

struct VkExtent2D { u32 width, height; };
struct VkExtent3D { u32 width, height, depth; };

struct VkApplicationInfo {
    u32 sType; const void* pNext; const char* pApplicationName;
    u32 applicationVersion; const char* pEngineName; u32 engineVersion; u32 apiVersion;
};
struct VkInstanceCreateInfo {
    u32 sType; const void* pNext; u32 flags; const VkApplicationInfo* pApplicationInfo;
    u32 enabledLayerCount; const char* const* ppEnabledLayerNames;
    u32 enabledExtensionCount; const char* const* ppEnabledExtensionNames;
};
struct VkLayerProperties {
    char layerName[256]; u32 specVersion; u32 implementationVersion; char description[256];
};
struct VkExtensionProperties {
    char extensionName[256]; u32 specVersion;
};
struct VkAndroidSurfaceCreateInfoKHR {
    u32 sType; const void* pNext; u32 flags; u64 window;
};
struct VkWin32SurfaceCreateInfoKHR {
    u32 sType; const void* pNext; u32 flags; HINSTANCE hinstance; HWND hwnd;
};
struct VkSurfaceCapabilitiesKHR {
    u32 minImageCount, maxImageCount;
    VkExtent2D currentExtent, minImageExtent, maxImageExtent;
    u32 maxImageArrayLayers, supportedTransforms, currentTransform;
    u32 supportedCompositeAlpha, supportedUsageFlags;
};
struct VkSurfaceFormatKHR { i32 format; i32 colorSpace; };
struct VkDeviceQueueCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 queueFamilyIndex; u32 queueCount;
    const f32* pQueuePriorities;
};
struct VkPhysicalDeviceFeatures {
    BOOL32 robustBufferAccess, fullDrawIndexUint32, imageCubeArray, independentBlend;
    BOOL32 geometryShader, tessellationShader, sampleRateShading, dualSrcBlend;
    BOOL32 logicOp, multiDrawIndirect, drawIndirectFirstInstance, depthClamp;
    BOOL32 depthBiasClamp, fillModeNonSolid, depthBounds, wideLines, largePoints;
    BOOL32 alphaToOne, multiViewport, samplerAnisotropy, textureCompressionETC2;
    BOOL32 textureCompressionASTC_LDR, textureCompressionBC, occlusionQueryPrecise;
    BOOL32 pipelineStatisticsQuery, vertexPipelineStoresAndAtomics, fragmentStoresAndAtomics;
    BOOL32 shaderTessellationAndGeometryPointSize, shaderImageGatherExtended;
    BOOL32 shaderStorageImageExtendedFormats, shaderStorageImageMultisample;
    BOOL32 shaderStorageImageReadWithoutFormat, shaderStorageImageWriteWithoutFormat;
    BOOL32 shaderUniformBufferArrayDynamicIndexing, shaderSampledImageArrayDynamicIndexing;
    BOOL32 shaderStorageBufferArrayDynamicIndexing, shaderStorageImageArrayDynamicIndexing;
    BOOL32 shaderClipDistance, shaderCullDistance, shaderFloat64, shaderInt64, shaderInt16;
    BOOL32 shaderResourceResidency, shaderResourceMinLod, sparseBinding, sparseResidencyBuffer;
    BOOL32 sparseResidencyImage2D, sparseResidencyImage3D, sparseResidency2Samples;
    BOOL32 sparseResidency4Samples, sparseResidency8Samples, sparseResidency16Samples;
    BOOL32 sparseResidencyAliased, variableMultisampleRate, inheritedQueries;
};
struct VkDeviceCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 queueCreateInfoCount;
    const VkDeviceQueueCreateInfo* pQueueCreateInfos;
    u32 enabledLayerCount; const char* const* ppEnabledLayerNames;
    u32 enabledExtensionCount; const char* const* ppEnabledExtensionNames;
    const VkPhysicalDeviceFeatures* pEnabledFeatures;
};
struct VkPhysicalDeviceFeatures2 {
    u32 sType; const void* pNext; VkPhysicalDeviceFeatures features;
};
struct VkFormatProperties {
    u32 linearTilingFeatures;
    u32 optimalTilingFeatures;
    u32 bufferFeatures;
};
struct VkMemoryType {
    u32 propertyFlags;
    u32 heapIndex;
};
struct VkMemoryHeap {
    u64 size;
    u32 flags;
};
struct VkPhysicalDeviceMemoryProperties {
    u32 memoryTypeCount;
    VkMemoryType memoryTypes[32];
    u32 memoryHeapCount;
    VkMemoryHeap memoryHeaps[16];
};
struct VkSwapchainCreateInfoKHR {
    u32 sType; const void* pNext; u32 flags; VkSurfaceKHR surface;
    u32 minImageCount; i32 imageFormat; i32 imageColorSpace;
    VkExtent2D imageExtent; u32 imageArrayLayers; u32 imageUsage;
    i32 imageSharingMode; u32 queueFamilyIndexCount; const u32* pQueueFamilyIndices;
    u32 preTransform; u32 compositeAlpha; i32 presentMode; BOOL32 clipped;
    VkSwapchainKHR oldSwapchain;
};
struct VkMemoryAllocateInfo {
    u32 sType; const void* pNext; u64 allocationSize; u32 memoryTypeIndex;
};
struct VkMappedMemoryRange {
    u32 sType; const void* pNext; VkDeviceMemory memory; u64 offset; u64 size;
};
struct VkDeviceFaultCountsEXT {
    u32 sType; const void* pNext; u32 addressInfoCount; u32 vendorInfoCount;
    u64 vendorBinarySize;
};
struct VkDeviceFaultInfoEXT {
    u32 sType; const void* pNext; char description[256];
    const void* pAddressInfos; const void* pVendorInfos; const void* pVendorBinaryData;
};

// Guest-memory views: same ABI layout, pointer fields kept as raw 64-bit values.
struct GApplicationInfo {
    u32 sType; u64 pNext; u64 pApplicationName; u32 applicationVersion;
    u64 pEngineName; u32 engineVersion; u32 apiVersion;
};
struct GInstanceCreateInfo {
    u32 sType; u64 pNext; u32 flags; u64 pApplicationInfo;
    u32 enabledLayerCount; u64 ppEnabledLayerNames;
    u32 enabledExtensionCount; u64 ppEnabledExtensionNames;
};
struct GAndroidSurfaceCreateInfoKHR {
    u32 sType; u64 pNext; u32 flags; u64 window;
};
struct GDeviceQueueCreateInfo {
    u32 sType; u64 pNext; u32 flags; u32 queueFamilyIndex; u32 queueCount;
    u64 pQueuePriorities;
};
struct GDeviceCreateInfo {
    u32 sType; u64 pNext; u32 flags; u32 queueCreateInfoCount; u64 pQueueCreateInfos;
    u32 enabledLayerCount; u64 ppEnabledLayerNames;
    u32 enabledExtensionCount; u64 ppEnabledExtensionNames;
    u64 pEnabledFeatures;
};
struct GPhysicalDeviceFeatures2 {
    u32 sType; u64 pNext; VkPhysicalDeviceFeatures features;
};
struct GSwapchainCreateInfoKHR {
    u32 sType; u64 pNext; u32 flags; u64 surface;
    u32 minImageCount; i32 imageFormat; i32 imageColorSpace;
    VkExtent2D imageExtent; u32 imageArrayLayers; u32 imageUsage;
    i32 imageSharingMode; u32 queueFamilyIndexCount; u64 pQueueFamilyIndices;
    u32 preTransform; u32 compositeAlpha; i32 presentMode; u32 clipped;
    u64 oldSwapchain;
};
struct GMemoryAllocateInfo {
    u32 sType; u64 pNext; u64 allocationSize; u32 memoryTypeIndex;
};
struct GMappedMemoryRange {
    u32 sType; u64 pNext; u64 memory; u64 offset; u64 size;
};

struct VkPhysicalDeviceLimits {
    u32 maxImageDimension1D, maxImageDimension2D, maxImageDimension3D, maxImageDimensionCube;
    u32 maxImageArrayLayers, maxTexelBufferElements, maxUniformBufferRange, maxStorageBufferRange;
    u32 maxPushConstantsSize, maxMemoryAllocationCount, maxSamplerAllocationCount;
    u64 bufferImageGranularity, sparseAddressSpaceSize;
    u32 maxBoundDescriptorSets;
    u32 maxPerStageDescriptorSamplers, maxPerStageDescriptorUniformBuffers;
    u32 maxPerStageDescriptorStorageBuffers, maxPerStageDescriptorSampledImages;
    u32 maxPerStageDescriptorStorageImages, maxPerStageDescriptorInputAttachments;
    u32 maxPerStageResources;
    u32 maxDescriptorSetSamplers, maxDescriptorSetUniformBuffers;
    u32 maxDescriptorSetUniformBuffersDynamic, maxDescriptorSetStorageBuffers;
    u32 maxDescriptorSetStorageBuffersDynamic, maxDescriptorSetSampledImages;
    u32 maxDescriptorSetStorageImages, maxDescriptorSetInputAttachments;
    u32 maxVertexInputAttributes, maxVertexInputBindings, maxVertexInputAttributeOffset;
    u32 maxVertexInputBindingStride, maxVertexOutputComponents;
    u32 maxTessellationGenerationLevel, maxTessellationPatchSize;
    u32 maxTessellationControlPerVertexInputComponents;
    u32 maxTessellationControlPerVertexOutputComponents;
    u32 maxTessellationControlPerPatchOutputComponents;
    u32 maxTessellationControlTotalOutputComponents;
    u32 maxTessellationEvaluationInputComponents;
    u32 maxTessellationEvaluationOutputComponents;
    u32 maxGeometryShaderInvocations, maxGeometryInputComponents, maxGeometryOutputComponents;
    u32 maxGeometryOutputVertices, maxGeometryTotalOutputComponents;
    u32 maxFragmentInputComponents, maxFragmentOutputAttachments;
    u32 maxFragmentDualSrcAttachments, maxFragmentCombinedOutputResources;
    u32 maxComputeSharedMemorySize, maxComputeWorkGroupCount[3];
    u32 maxComputeWorkGroupInvocations, maxComputeWorkGroupSize[3];
    u32 subPixelPrecisionBits, subTexelPrecisionBits, mipmapPrecisionBits;
    u32 maxDrawIndexedIndexValue, maxDrawIndirectCount;
    f32 maxSamplerLodBias, maxSamplerAnisotropy;
    u32 maxViewports, maxViewportDimensions[2];
    f32 viewportBoundsRange[2];
    u32 viewportSubPixelBits;
    usz minMemoryMapAlignment;
    u64 minTexelBufferOffsetAlignment, minUniformBufferOffsetAlignment;
    u64 minStorageBufferOffsetAlignment;
    i32 minTexelOffset; u32 maxTexelOffset; i32 minTexelGatherOffset; u32 maxTexelGatherOffset;
    f32 minInterpolationOffset, maxInterpolationOffset;
    u32 subPixelInterpolationOffsetBits;
    u32 maxFramebufferWidth, maxFramebufferHeight, maxFramebufferLayers;
    u32 framebufferColorSampleCounts, framebufferDepthSampleCounts;
    u32 framebufferStencilSampleCounts, framebufferNoAttachmentsSampleCounts;
    u32 maxColorAttachments, sampledImageColorSampleCounts;
    u32 sampledImageIntegerSampleCounts, sampledImageDepthSampleCounts;
    u32 sampledImageStencilSampleCounts, storageImageSampleCounts, maxSampleMaskWords;
    BOOL32 timestampComputeAndGraphics; f32 timestampPeriod;
    u32 maxClipDistances, maxCullDistances, maxCombinedClipAndCullDistances;
    u32 discreteQueuePriorities;
    f32 pointSizeRange[2], lineWidthRange[2], pointSizeGranularity, lineWidthGranularity;
    BOOL32 strictLines, standardSampleLocations;
    u64 optimalBufferCopyOffsetAlignment, optimalBufferCopyRowPitchAlignment, nonCoherentAtomSize;
};
struct VkPhysicalDeviceSparseProperties {
    BOOL32 residencyStandard2DBlockShape, residencyStandard2DMultisampleBlockShape;
    BOOL32 residencyStandard3DBlockShape, residencyAlignedMipSize, residencyNonResidentStrict;
};
struct VkPhysicalDeviceProperties {
    u32 apiVersion, driverVersion, vendorID, deviceID, deviceType;
    char deviceName[256];
    u8 pipelineCacheUUID[16];
    VkPhysicalDeviceLimits limits;
    VkPhysicalDeviceSparseProperties sparseProperties;
};
struct VkQueueFamilyProperties {
    u32 queueFlags, queueCount, timestampValidBits;
    VkExtent3D minImageTransferGranularity;
};

static_assert(sizeof(VkApplicationInfo) == 48, "VkApplicationInfo ABI size");
static_assert(sizeof(VkInstanceCreateInfo) == 64, "VkInstanceCreateInfo ABI size");
static_assert(sizeof(VkLayerProperties) == 520, "VkLayerProperties ABI size");
static_assert(sizeof(VkExtensionProperties) == 260, "VkExtensionProperties ABI size");
static_assert(sizeof(VkAndroidSurfaceCreateInfoKHR) == 32, "VkAndroidSurfaceCreateInfoKHR ABI size");
static_assert(sizeof(VkWin32SurfaceCreateInfoKHR) == 40, "VkWin32SurfaceCreateInfoKHR ABI size");
static_assert(sizeof(VkSurfaceCapabilitiesKHR) == 52, "VkSurfaceCapabilitiesKHR ABI size");
static_assert(sizeof(VkSurfaceFormatKHR) == 8, "VkSurfaceFormatKHR ABI size");
static_assert(sizeof(VkDeviceQueueCreateInfo) == 40, "VkDeviceQueueCreateInfo ABI size");
static_assert(sizeof(VkDeviceCreateInfo) == 72, "VkDeviceCreateInfo ABI size");
static_assert(sizeof(VkPhysicalDeviceFeatures) == 220, "VkPhysicalDeviceFeatures ABI size");
static_assert(sizeof(VkPhysicalDeviceFeatures2) == 240, "VkPhysicalDeviceFeatures2 ABI size");
static_assert(sizeof(VkPhysicalDeviceLimits) == 504, "VkPhysicalDeviceLimits ABI size");
static_assert(sizeof(VkPhysicalDeviceSparseProperties) == 20, "VkPhysicalDeviceSparseProperties ABI size");
static_assert(sizeof(VkPhysicalDeviceProperties) == 824, "VkPhysicalDeviceProperties ABI size");
static_assert(sizeof(VkQueueFamilyProperties) == 24, "VkQueueFamilyProperties ABI size");
static_assert(sizeof(GApplicationInfo) == 48, "GApplicationInfo ABI size");
static_assert(sizeof(GInstanceCreateInfo) == 64, "GInstanceCreateInfo ABI size");
static_assert(sizeof(GAndroidSurfaceCreateInfoKHR) == 32, "GAndroidSurfaceCreateInfoKHR ABI size");
static_assert(sizeof(GDeviceQueueCreateInfo) == 40, "GDeviceQueueCreateInfo ABI size");
static_assert(sizeof(GDeviceCreateInfo) == 72, "GDeviceCreateInfo ABI size");
static_assert(sizeof(GPhysicalDeviceFeatures2) == 240, "GPhysicalDeviceFeatures2 ABI size");
static_assert(offsetof(VkApplicationInfo, pNext) == 8, "pNext offset");
static_assert(offsetof(VkInstanceCreateInfo, ppEnabledExtensionNames) == 56, "ext list offset");
static_assert(offsetof(VkDeviceCreateInfo, pEnabledFeatures) == 64, "features offset");
static_assert(offsetof(VkPhysicalDeviceProperties, limits) == 296, "limits offset");
static_assert(offsetof(VkPhysicalDeviceProperties, sparseProperties) == 800, "sparse offset");

static_assert(sizeof(VkFormatProperties) == 12, "VkFormatProperties ABI size");
static_assert(sizeof(VkMemoryType) == 8, "VkMemoryType ABI size");
static_assert(sizeof(VkMemoryHeap) == 16, "VkMemoryHeap ABI size");
static_assert(sizeof(VkPhysicalDeviceMemoryProperties) == 520, "VkPhysicalDeviceMemoryProperties ABI size");
static_assert(offsetof(VkPhysicalDeviceMemoryProperties, memoryHeapCount) == 260, "VkPhysicalDeviceMemoryProperties heap count offset");
static_assert(offsetof(VkPhysicalDeviceMemoryProperties, memoryHeaps) == 264, "VkPhysicalDeviceMemoryProperties heaps offset");
static_assert(sizeof(VkSwapchainCreateInfoKHR) == 104, "VkSwapchainCreateInfoKHR ABI size");
static_assert(sizeof(GSwapchainCreateInfoKHR) == 104, "GSwapchainCreateInfoKHR ABI size");
static_assert(offsetof(VkSwapchainCreateInfoKHR, surface) == 24, "VkSwapchainCreateInfoKHR surface offset");
static_assert(offsetof(VkSwapchainCreateInfoKHR, pQueueFamilyIndices) == 72, "VkSwapchainCreateInfoKHR queue indices offset");
static_assert(offsetof(VkSwapchainCreateInfoKHR, oldSwapchain) == 96, "VkSwapchainCreateInfoKHR oldSwapchain offset");
static_assert(offsetof(GSwapchainCreateInfoKHR, surface) == 24, "GSwapchainCreateInfoKHR surface offset");
static_assert(offsetof(GSwapchainCreateInfoKHR, oldSwapchain) == 96, "GSwapchainCreateInfoKHR oldSwapchain offset");
static_assert(sizeof(VkMemoryAllocateInfo) == 32, "VkMemoryAllocateInfo ABI size");
static_assert(sizeof(GMemoryAllocateInfo) == 32, "GMemoryAllocateInfo ABI size");
static_assert(offsetof(VkMemoryAllocateInfo, allocationSize) == 16, "VkMemoryAllocateInfo allocationSize offset");
static_assert(offsetof(VkMemoryAllocateInfo, memoryTypeIndex) == 24, "VkMemoryAllocateInfo memoryTypeIndex offset");
static_assert(sizeof(VkMappedMemoryRange) == 40, "VkMappedMemoryRange ABI size");
static_assert(sizeof(GMappedMemoryRange) == 40, "GMappedMemoryRange ABI size");
static_assert(offsetof(VkMappedMemoryRange, memory) == 16, "VkMappedMemoryRange memory offset");
static_assert(offsetof(VkMappedMemoryRange, offset) == 24, "VkMappedMemoryRange offset field offset");
static_assert(offsetof(VkMappedMemoryRange, size) == 32, "VkMappedMemoryRange size field offset");
static_assert(sizeof(VkDeviceFaultCountsEXT) == 32, "VkDeviceFaultCountsEXT ABI size");
static_assert(sizeof(VkDeviceFaultInfoEXT) == 296, "VkDeviceFaultInfoEXT ABI size");
static_assert(offsetof(VkDeviceFaultInfoEXT, description) == 16, "VkDeviceFaultInfoEXT description offset");
static_assert(offsetof(VkDeviceFaultInfoEXT, pAddressInfos) == 272, "VkDeviceFaultInfoEXT address infos offset");

// ---------------------------------------------------------------------------
// Host Vulkan entry points (resolved with LoadLibraryA / GetProcAddress)
// ---------------------------------------------------------------------------
typedef i32 (*PFN_vkEnumerateInstanceVersion)(u32*);
typedef i32 (*PFN_vkEnumerateInstanceLayerProperties)(u32*, VkLayerProperties*);
typedef i32 (*PFN_vkEnumerateInstanceExtensionProperties)(const char*, u32*, VkExtensionProperties*);
typedef i32 (*PFN_vkCreateInstance)(const VkInstanceCreateInfo*, const void*, VkInstance*);
typedef i32 (*PFN_vkEnumeratePhysicalDevices)(VkInstance, u32*, VkPhysicalDevice*);
typedef void (*PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDeviceProperties*);
typedef void (*PFN_vkGetPhysicalDeviceFeatures)(VkPhysicalDevice, VkPhysicalDeviceFeatures*);
typedef void (*PFN_vkGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, u32*, VkQueueFamilyProperties*);
typedef i32 (*PFN_vkCreateWin32SurfaceKHR)(VkInstance, const VkWin32SurfaceCreateInfoKHR*, const void*, VkSurfaceKHR*);
typedef void (*PFN_vkDestroySurfaceKHR)(VkInstance, VkSurfaceKHR, const void*);
typedef void (*PFN_vkDestroyInstance)(VkInstance, const void*);
typedef i32 (*PFN_vkEnumerateDeviceExtensionProperties)(VkPhysicalDevice, const char*, u32*, VkExtensionProperties*);
typedef i32 (*PFN_vkGetPhysicalDeviceSurfaceSupportKHR)(VkPhysicalDevice, u32, VkSurfaceKHR, BOOL32*);
typedef i32 (*PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR*);
typedef i32 (*PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)(VkPhysicalDevice, VkSurfaceKHR, u32*, VkSurfaceFormatKHR*);
typedef i32 (*PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)(VkPhysicalDevice, VkSurfaceKHR, u32*, i32*);
typedef i32 (*PFN_vkCreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo*, const void*, VkDevice*);
typedef void (*PFN_vkGetDeviceQueue)(VkDevice, u32, u32, VkQueue*);
typedef void (*PFN_vkDestroyDevice)(VkDevice, const void*);
typedef void (*PFN_vkGetPhysicalDeviceFormatProperties)(VkPhysicalDevice, i32, VkFormatProperties*);
typedef void (*PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties*);
typedef i32 (*PFN_vkCreateSwapchainKHR)(VkDevice, const VkSwapchainCreateInfoKHR*, const void*, VkSwapchainKHR*);
typedef void (*PFN_vkDestroySwapchainKHR)(VkDevice, VkSwapchainKHR, const void*);
typedef i32 (*PFN_vkGetSwapchainImagesKHR)(VkDevice, VkSwapchainKHR, u32*, VkImage*);
typedef i32 (*PFN_vkAllocateMemory)(VkDevice, const VkMemoryAllocateInfo*, const void*, VkDeviceMemory*);
typedef void (*PFN_vkFreeMemory)(VkDevice, VkDeviceMemory, const void*);
typedef i32 (*PFN_vkMapMemory)(VkDevice, VkDeviceMemory, u64, u64, u32, void**);
typedef void (*PFN_vkUnmapMemory)(VkDevice, VkDeviceMemory);
typedef i32 (*PFN_vkFlushMappedMemoryRanges)(VkDevice, u32, const VkMappedMemoryRange*);
typedef i32 (*PFN_vkInvalidateMappedMemoryRanges)(VkDevice, u32, const VkMappedMemoryRange*);

struct HostVk {
    HMODULE mod = nullptr;
    PFN_vkEnumerateInstanceVersion EnumerateInstanceVersion = nullptr;
    PFN_vkEnumerateInstanceLayerProperties EnumerateInstanceLayerProperties = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties = nullptr;
    PFN_vkCreateInstance CreateInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceFeatures GetPhysicalDeviceFeatures = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkCreateWin32SurfaceKHR CreateWin32SurfaceKHR = nullptr;
    PFN_vkDestroySurfaceKHR DestroySurfaceKHR = nullptr;
    PFN_vkDestroyInstance DestroyInstance = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR GetPhysicalDeviceSurfaceSupportKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR GetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR GetPhysicalDeviceSurfaceFormatsKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR GetPhysicalDeviceSurfacePresentModesKHR = nullptr;
    PFN_vkCreateDevice CreateDevice = nullptr;
    PFN_vkGetDeviceQueue GetDeviceQueue = nullptr;
    PFN_vkDestroyDevice DestroyDevice = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkCreateSwapchainKHR CreateSwapchainKHR = nullptr;
    PFN_vkDestroySwapchainKHR DestroySwapchainKHR = nullptr;
    PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR = nullptr;
    PFN_vkAllocateMemory AllocateMemory = nullptr;
    PFN_vkFreeMemory FreeMemory = nullptr;
    PFN_vkMapMemory MapMemory = nullptr;
    PFN_vkUnmapMemory UnmapMemory = nullptr;
    PFN_vkFlushMappedMemoryRanges FlushMappedMemoryRanges = nullptr;
    PFN_vkInvalidateMappedMemoryRanges InvalidateMappedMemoryRanges = nullptr;
};

// ---------------------------------------------------------------------------
// Logging callback, synthetic trampoline allocator and guest memory registry
// ---------------------------------------------------------------------------
typedef void (*vkb_log_cb)(const char* category, const char* message);
typedef u64 (*vkb_trampoline_cb)(const char* name);
typedef int (*vkb_mem_read_cb)(void* ctx, u64 addr, void* dst, size_t len);
typedef int (*vkb_mem_write_cb)(void* ctx, u64 addr, const void* src, size_t len);
typedef u64 (*vkb_guest_alloc_cb)(u64 size, u64 align);

static vkb_log_cb g_log_cb = nullptr;
static vkb_trampoline_cb g_trampoline_cb = nullptr;
static vkb_guest_alloc_cb g_guest_alloc_cb = nullptr;

static void vkb_logf(const char* cat, const char* fmt, ...) {
    if (!g_log_cb) return;
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(nullptr, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); return; }
    std::string msg(static_cast<size_t>(n), '\0');
    vsnprintf(msg.data(), msg.size() + 1, fmt, ap2);
    va_end(ap2);
    g_log_cb(cat, msg.c_str());
}

struct GuestRegion { u64 base, size; };

struct SwapchainRecord {
    VkDevice device = 0;
    VkSwapchainKHR handle = 0;
    i32 image_format = 0;
    i32 color_space = 0;
    VkExtent2D extent{};
    u32 min_image_count = 0;
    u32 array_layers = 0;
    u32 image_usage = 0;
    i32 present_mode = 0;
    std::vector<VkImage> images;
};

struct MemoryRecord {
    VkDevice device = 0;
    VkDeviceMemory handle = 0;
    u64 size = 0;
    u32 type_index = 0;
    bool host_mapped = false;
    void* host_base = nullptr;
    bool guest_mapped = false;
    u64 guest_addr = 0;
    u64 mirror_size = 0;
    u64 map_offset = 0;
    u64 map_size = 0;
    u64 map_flags = 0;
};

struct MirrorBlock { u64 addr, size; };

struct BridgeState {
    bool initialized = false;
    HostVk vk;
    HWND hwnd = nullptr;
    HINSTANCE hinstance = nullptr;
    ATOM class_atom = 0;
    u32 win_width = 0, win_height = 0;
    const wchar_t* win_class = L"A64VkBridgeTestWnd";

    bool validation_available = false;
    std::vector<std::string> host_layers;
    std::vector<std::string> host_instance_exts;
    std::vector<std::pair<std::string, u32>> host_instance_ext_entries;
    u32 host_api_version = 0x00400000;

    VkInstance instance = 0;
    std::vector<u64> physical_devices;
    std::vector<std::pair<VkInstance, VkSurfaceKHR>> surfaces;
    std::vector<u64> devices;
    std::vector<SwapchainRecord> swapchains;
    std::vector<MemoryRecord> allocations;
    std::vector<MirrorBlock> mirror_pool;

    u64 format_queries_total = 0;
    u64 memory_props_queries_total = 0;
    u64 swapchains_created_total = 0;
    u64 swapchain_images_returned_total = 0;
    u64 allocations_created_total = 0;
    u64 allocations_freed_total = 0;
    u64 allocation_bytes_total = 0;
    u64 map_calls_total = 0;
    u64 map_bytes_total = 0;
    u64 unmap_calls_total = 0;
    u64 flushes_total = 0;
    u64 flushed_bytes_total = 0;
    u64 invalidations_total = 0;
    u64 invalidated_bytes_total = 0;
    u64 fault_info_calls_total = 0;

    std::vector<GuestRegion> regions;
    std::map<std::string, u64> call_counts;
    std::map<std::string, int> unknown_hits;
    std::set<std::string> unknown_names;
    std::set<u64> ext_highlight_phys;
    std::map<std::string, u64> fake_proc_map;
    std::vector<std::string> fake_proc_order;
    std::map<std::string, u64> proc_query_counts;
    std::vector<std::string> proc_query_order;
    std::set<std::string> host_device_ext_cache_ready;

    // per-dispatch guest memory view (flat host buffer or registered callbacks)
    u8* g_mem = nullptr;
    u64 g_base = 0;
    u64 g_size = 0;
    vkb_mem_read_cb read_cb = nullptr;
    vkb_mem_write_cb write_cb = nullptr;
    void* mem_ctx = nullptr;
};

static BridgeState g_state;

// ---------------------------------------------------------------------------
// Guest memory access helpers. The DLL can either use a flat host-visible
// guest buffer passed to vkb_dispatch (guest_mem/guest_base/guest_size) or
// registered read/write callbacks plus a region table (used for sparse guest
// memory such as Unicorn mappings).
static bool region_ok(u64 g, size_t len) {
    if (g == 0) return false;
    if (g_state.g_mem && g_state.g_size) {
        if (g < g_state.g_base) return false;
        u64 off = g - g_state.g_base;
        return off <= g_state.g_size && static_cast<u64>(len) <= g_state.g_size - off;
    }
    for (const GuestRegion& r : g_state.regions) {
        if (g < r.base) continue;
        u64 off = g - r.base;
        if (off <= r.size && static_cast<u64>(len) <= r.size - off) return true;
    }
    return false;
}

static u64 region_available(u64 g) {
    if (g_state.g_mem && g_state.g_size) {
        if (g < g_state.g_base) return 0;
        u64 off = g - g_state.g_base;
        return off < g_state.g_size ? g_state.g_size - off : 0;
    }
    for (const GuestRegion& r : g_state.regions) {
        if (g < r.base) continue;
        u64 off = g - r.base;
        if (off < r.size) return r.size - off;
    }
    return 0;
}

static bool raw_read(u64 g, void* dst, size_t len) {
    if (len == 0) return true;
    if (!region_ok(g, len)) return false;
    if (g_state.g_mem && g_state.g_size) {
        memcpy(dst, g_state.g_mem + (g - g_state.g_base), len);
        return true;
    }
    if (!g_state.read_cb) return false;
    return g_state.read_cb(g_state.mem_ctx, g, dst, len) != 0;
}

static bool raw_write(u64 g, const void* src, size_t len) {
    if (len == 0) return true;
    if (!region_ok(g, len)) return false;
    if (g_state.g_mem && g_state.g_size) {
        memcpy(g_state.g_mem + (g - g_state.g_base), src, len);
        return true;
    }
    if (!g_state.write_cb) return false;
    return g_state.write_cb(g_state.mem_ctx, g, src, len) != 0;
}

template <typename T>
static bool g_read(u64 g, T& value) {
    return raw_read(g, &value, sizeof(T));
}

template <typename T>
static bool g_write(u64 g, const T& value) {
    return raw_write(g, &value, sizeof(T));
}

static bool g_write_bytes(u64 g, const void* src, size_t len) {
    return raw_write(g, src, len);
}

static bool g_read_bytes(u64 g, void* dst, size_t len) {
    return raw_read(g, dst, len);
}

static bool g_cstr(u64 g, std::string& out, size_t maxlen = 4096) {
    out.clear();
    if (!g) return false;
    u64 avail = region_available(g);
    if (avail == 0) return false;
    size_t lim = static_cast<size_t>(std::min<u64>(avail, maxlen));
    std::vector<char> buf(lim);
    if (lim == 0 || !raw_read(g, buf.data(), lim)) return false;
    size_t n = 0;
    while (n < lim && buf[n] != '\0') ++n;
    out.assign(buf.data(), n);
    return true;
}

static bool g_read_u32(u64 g, u32& v) { return g_read<u32>(g, v); }
static bool g_write_u32(u64 g, u32 v) { return g_write<u32>(g, v); }
static bool g_read_u64(u64 g, u64& v) { return g_read<u64>(g, v); }
static bool g_write_u64(u64 g, u64 v) { return g_write<u64>(g, v); }

static bool read_str_list(u64 ptr, u32 count, std::vector<std::string>& out) {
    out.clear();
    if (!ptr || count == 0) return true;
    if (count > 256) return false;
    for (u32 i = 0; i < count; ++i) {
        u64 sp = 0;
        if (!g_read_u64(ptr + 8ull * i, sp)) return false;
        std::string s;
        if (!g_cstr(sp, s)) return false;
        out.push_back(s);
    }
    return true;
}

static bool write_guest_bytes_checked(u64 g, const void* src, size_t len) {
    return g_write_bytes(g, src, len);
}

static std::string fmt_str_vec(const std::vector<std::string>& v) {
    std::string s = "[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) s += ", ";
        s += "'" + v[i] + "'";
    }
    s += "]";
    return s;
}

static std::string fmt_vec_u64_hex(const std::vector<u64>& v) {
    std::string s = "[";
    char buf[32];
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) s += ", ";
        snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v[i]));
        s += buf;
    }
    s += "]";
    return s;
}

static std::string fmt_hex(u64 v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
    return buf;
}

static std::string fmt_version(u32 v) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%u.%u.%u (0x%x)", (v >> 22) & 0x7Fu,
             (v >> 12) & 0x3FFu, v & 0xFFFu, v);
    return buf;
}

static std::string res_name(i32 res) {
    const char* name = "VK_ERROR";
    switch (res) {
        case 0: name = "VK_SUCCESS"; break;
        case 1: name = "VK_NOT_READY"; break;
        case 2: name = "VK_TIMEOUT"; break;
        case 5: name = "VK_INCOMPLETE"; break;
        case -1: name = "VK_ERROR_OUT_OF_HOST_MEMORY"; break;
        case -2: name = "VK_ERROR_OUT_OF_DEVICE_MEMORY"; break;
        case -3: name = "VK_ERROR_INITIALIZATION_FAILED"; break;
        case -4: name = "VK_ERROR_DEVICE_LOST"; break;
        case -5: name = "VK_ERROR_MEMORY_MAP_FAILED"; break;
        case -6: name = "VK_ERROR_LAYER_NOT_PRESENT"; break;
        case -7: name = "VK_ERROR_EXTENSION_NOT_PRESENT"; break;
        case -8: name = "VK_ERROR_FEATURE_NOT_PRESENT"; break;
        case -9: name = "VK_ERROR_INCOMPATIBLE_DRIVER"; break;
        case -10: name = "VK_ERROR_TOO_MANY_OBJECTS"; break;
        case -11: name = "VK_ERROR_FORMAT_NOT_SUPPORTED"; break;
        case -12: name = "VK_ERROR_FRAGMENTED_POOL"; break;
        case -13: name = "VK_ERROR_UNKNOWN"; break;
        case -1000000000: name = "VK_ERROR_SURFACE_LOST_KHR"; break;
        case -1000000001: name = "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR"; break;
        case -1000001004: name = "VK_ERROR_OUT_OF_DATE_KHR"; break;
        case 1000001003: name = "VK_SUBOPTIMAL_KHR"; break;
        default: break;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "%s(%d)", name, res);
    return buf;
}

static const char* const FEATURE_NAMES[55] = {
    "robustBufferAccess", "fullDrawIndexUint32", "imageCubeArray", "independentBlend",
    "geometryShader", "tessellationShader", "sampleRateShading", "dualSrcBlend",
    "logicOp", "multiDrawIndirect", "drawIndirectFirstInstance", "depthClamp",
    "depthBiasClamp", "fillModeNonSolid", "depthBounds", "wideLines", "largePoints",
    "alphaToOne", "multiViewport", "samplerAnisotropy", "textureCompressionETC2",
    "textureCompressionASTC_LDR", "textureCompressionBC", "occlusionQueryPrecise",
    "pipelineStatisticsQuery", "vertexPipelineStoresAndAtomics", "fragmentStoresAndAtomics",
    "shaderTessellationAndGeometryPointSize", "shaderImageGatherExtended",
    "shaderStorageImageExtendedFormats", "shaderStorageImageMultisample",
    "shaderStorageImageReadWithoutFormat", "shaderStorageImageWriteWithoutFormat",
    "shaderUniformBufferArrayDynamicIndexing", "shaderSampledImageArrayDynamicIndexing",
    "shaderStorageBufferArrayDynamicIndexing", "shaderStorageImageArrayDynamicIndexing",
    "shaderClipDistance", "shaderCullDistance", "shaderFloat64", "shaderInt64", "shaderInt16",
    "shaderResourceResidency", "shaderResourceMinLod", "sparseBinding", "sparseResidencyBuffer",
    "sparseResidencyImage2D", "sparseResidencyImage3D", "sparseResidency2Samples",
    "sparseResidency4Samples", "sparseResidency8Samples", "sparseResidency16Samples",
    "sparseResidencyAliased", "variableMultisampleRate", "inheritedQueries"
};

static std::vector<std::string> enabled_feature_names(const VkPhysicalDeviceFeatures& f) {
    std::vector<std::string> out;
    const u32* words = reinterpret_cast<const u32*>(&f);
    for (int i = 0; i < 55; ++i) if (words[i]) out.emplace_back(FEATURE_NAMES[i]);
    return out;
}

static std::string fmt_pointer_list(const std::vector<std::string>& names) {
    std::string s = "[";
    for (size_t i = 0; i < names.size(); ++i) {
        if (i) s += ", ";
        s += names[i];
    }
    s += "]";
    return s;
}

static const char* format_name(i32 fmt) {
    switch (fmt) {
        case 0: return "VK_FORMAT_UNDEFINED";
        case 37: return "VK_FORMAT_R8G8B8A8_UNORM";
        case 38: return "VK_FORMAT_R8G8B8A8_SNORM";
        case 43: return "VK_FORMAT_R8G8B8A8_SRGB";
        case 44: return "VK_FORMAT_B8G8R8A8_UNORM";
        case 50: return "VK_FORMAT_B8G8R8A8_SRGB";
        case 124: return "VK_FORMAT_D16_UNORM";
        case 125: return "VK_FORMAT_X8_D24_UNORM_PACK32";
        case 126: return "VK_FORMAT_D32_SFLOAT";
        case 127: return "VK_FORMAT_S8_UINT";
        case 128: return "VK_FORMAT_D16_UNORM_S8_UINT";
        case 129: return "VK_FORMAT_D24_UNORM_S8_UINT";
        case 130: return "VK_FORMAT_D32_SFLOAT_S8_UINT";
        default: return nullptr;
    }
}

static std::string fmt_format(i32 fmt) {
    const char* n = format_name(fmt);
    char buf[96];
    if (n) snprintf(buf, sizeof(buf), "%s(0x%x=%d)", n, static_cast<u32>(fmt), fmt);
    else snprintf(buf, sizeof(buf), "0x%x(%d)", static_cast<u32>(fmt), fmt);
    return buf;
}

static const char* present_mode_name(i32 mode) {
    switch (mode) {
        case 0: return "VK_PRESENT_MODE_IMMEDIATE_KHR";
        case 1: return "VK_PRESENT_MODE_MAILBOX_KHR";
        case 2: return "VK_PRESENT_MODE_FIFO_KHR";
        case 3: return "VK_PRESENT_MODE_FIFO_RELAXED_KHR";
        case 4: return "VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR";
        case 5: return "VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR";
        default: return nullptr;
    }
}

static std::string fmt_present_mode(i32 mode) {
    const char* n = present_mode_name(mode);
    char buf[80];
    if (n) snprintf(buf, sizeof(buf), "%s(%d)", n, mode);
    else snprintf(buf, sizeof(buf), "%d", mode);
    return buf;
}

static std::vector<std::string> walk_guest_pnext(u64 ptr) {
    std::vector<std::string> out;
    std::set<u64> seen;
    for (int i = 0; i < 16 && ptr; ++i) {
        if (seen.count(ptr)) break;
        seen.insert(ptr);
        u32 st = 0; u64 nxt = 0;
        if (!g_read_u32(ptr, st) || !g_read_u64(ptr + 8, nxt)) {
            out.emplace_back("unreadable");
            break;
        }
        out.push_back("sType=" + std::to_string(st));
        ptr = nxt;
    }
    return out;
}
static std::map<std::string, int> g_log_throttle;

static void log_throttled(const std::string& key, int limit, const char* cat, const std::string& msg) {
    int c = ++g_log_throttle[key];
    if (limit > 0 && c > limit) return;
    std::string out = msg;
    if (limit > 0 && c == limit) out += "  (further '" + key + "' lines suppressed)";
    vkb_logf(cat, "%s", out.c_str());
}

template <typename T>
static bool load_proc(HMODULE mod, const char* name, T& out, std::vector<std::string>& missing) {
    FARPROC p = GetProcAddress(mod, name);
    if (!p) { missing.emplace_back(name); return false; }
    out = reinterpret_cast<T>(p);
    return true;
}

static i32 host_instance_ext_list(const char* layer, std::vector<std::pair<std::string, u32>>& out) {
    out.clear();
    if (!g_state.vk.EnumerateInstanceExtensionProperties) return VK_ERROR_INITIALIZATION_FAILED;
    u32 cnt = 0;
    i32 res = g_state.vk.EnumerateInstanceExtensionProperties(layer, &cnt, nullptr);
    if (res != VK_SUCCESS || cnt == 0) return res;
    std::vector<VkExtensionProperties> buf(cnt);
    u32 cap = cnt;
    res = g_state.vk.EnumerateInstanceExtensionProperties(layer, &cap, buf.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) return res;
    u32 n = std::min(cap, cnt);
    for (u32 i = 0; i < n; ++i) {
        size_t len = 0;
        while (len < 256 && buf[i].extensionName[len] != '\0') ++len;
        out.emplace_back(std::string(buf[i].extensionName, len), buf[i].specVersion);
    }
    return res;
}

static i32 host_device_ext_list(VkPhysicalDevice phys, const char* layer,
                                std::vector<std::pair<std::string, u32>>& out) {
    out.clear();
    if (!g_state.vk.EnumerateDeviceExtensionProperties) return VK_ERROR_INITIALIZATION_FAILED;
    u32 cnt = 0;
    i32 res = g_state.vk.EnumerateDeviceExtensionProperties(phys, layer, &cnt, nullptr);
    if (res != VK_SUCCESS || cnt == 0) return res;
    std::vector<VkExtensionProperties> buf(cnt);
    u32 cap = cnt;
    res = g_state.vk.EnumerateDeviceExtensionProperties(phys, layer, &cap, buf.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) return res;
    u32 n = std::min(cap, cnt);
    for (u32 i = 0; i < n; ++i) {
        size_t len = 0;
        while (len < 256 && buf[i].extensionName[len] != '\0') ++len;
        out.emplace_back(std::string(buf[i].extensionName, len), buf[i].specVersion);
    }
    return res;
}

static LRESULT CALLBACK vkb_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static bool create_test_window(u32 width, u32 height) {
    if (width == 0) width = 1280;
    if (height == 0) height = 720;
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    if (!hinst) {
        vkb_logf("VKBRIDGE", "GetModuleHandleW(NULL) failed (err=%lu)", GetLastError());
        return false;
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
    wc.lpfnWndProc = vkb_wnd_proc;
    wc.hInstance = hinst;
    wc.lpszClassName = g_state.win_class;
    ATOM atom = RegisterClassExW(&wc);
    if (!atom) {
        DWORD err = GetLastError();
        if (err != ERROR_CLASS_ALREADY_EXISTS) {
            vkb_logf("VKBRIDGE", "RegisterClassExW failed (err=%lu)", err);
            return false;
        }
    }
    g_state.class_atom = atom;
    HWND hwnd = CreateWindowExW(0, g_state.win_class, L"aarch64 VK bridge test window",
                                WS_OVERLAPPEDWINDOW, 0, 0, static_cast<int>(width),
                                static_cast<int>(height), nullptr, nullptr, hinst, nullptr);
    if (!hwnd) {
        DWORD err = GetLastError();
        vkb_logf("VKBRIDGE", "CreateWindowExW failed (err=%lu)", err);
        if (atom) UnregisterClassW(g_state.win_class, hinst);
        return false;
    }
    g_state.hwnd = hwnd;
    g_state.hinstance = hinst;
    g_state.win_width = width;
    g_state.win_height = height;
    vkb_logf("VKBRIDGE", "created hidden Win32 test window hwnd=0x%llx hinstance=0x%llx size=%ux%u class=A64VkBridgeTestWnd",
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hwnd)),
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hinst)), width, height);
    return true;
}

static void destroy_test_window() {
    if (g_state.hwnd) {
        DestroyWindow(g_state.hwnd);
        g_state.hwnd = nullptr;
    }
    if (g_state.hinstance) {
        UnregisterClassW(g_state.win_class, g_state.hinstance);
        g_state.hinstance = nullptr;
    }
    g_state.class_atom = 0;
}

static bool load_host_vulkan() {
    HostVk& vk = g_state.vk;
    vk.mod = LoadLibraryA("vulkan-1.dll");
    if (!vk.mod) {
        vkb_logf("VKBRIDGE", "LoadLibraryA(\"vulkan-1.dll\") failed (err=%lu)", GetLastError());
        return false;
    }
    std::vector<std::string> missing;
    load_proc(vk.mod, "vkEnumerateInstanceVersion", vk.EnumerateInstanceVersion, missing);
    load_proc(vk.mod, "vkEnumerateInstanceLayerProperties", vk.EnumerateInstanceLayerProperties, missing);
    load_proc(vk.mod, "vkEnumerateInstanceExtensionProperties", vk.EnumerateInstanceExtensionProperties, missing);
    load_proc(vk.mod, "vkCreateInstance", vk.CreateInstance, missing);
    load_proc(vk.mod, "vkEnumeratePhysicalDevices", vk.EnumeratePhysicalDevices, missing);
    load_proc(vk.mod, "vkGetPhysicalDeviceProperties", vk.GetPhysicalDeviceProperties, missing);
    load_proc(vk.mod, "vkGetPhysicalDeviceFeatures", vk.GetPhysicalDeviceFeatures, missing);
    load_proc(vk.mod, "vkGetPhysicalDeviceQueueFamilyProperties", vk.GetPhysicalDeviceQueueFamilyProperties, missing);
    load_proc(vk.mod, "vkCreateWin32SurfaceKHR", vk.CreateWin32SurfaceKHR, missing);
    load_proc(vk.mod, "vkDestroySurfaceKHR", vk.DestroySurfaceKHR, missing);
    load_proc(vk.mod, "vkDestroyInstance", vk.DestroyInstance, missing);
    load_proc(vk.mod, "vkEnumerateDeviceExtensionProperties", vk.EnumerateDeviceExtensionProperties, missing);
    load_proc(vk.mod, "vkGetPhysicalDeviceSurfaceSupportKHR", vk.GetPhysicalDeviceSurfaceSupportKHR, missing);
    load_proc(vk.mod, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR", vk.GetPhysicalDeviceSurfaceCapabilitiesKHR, missing);
    load_proc(vk.mod, "vkGetPhysicalDeviceSurfaceFormatsKHR", vk.GetPhysicalDeviceSurfaceFormatsKHR, missing);
    load_proc(vk.mod, "vkGetPhysicalDeviceSurfacePresentModesKHR", vk.GetPhysicalDeviceSurfacePresentModesKHR, missing);
    load_proc(vk.mod, "vkCreateDevice", vk.CreateDevice, missing);
    load_proc(vk.mod, "vkGetDeviceQueue", vk.GetDeviceQueue, missing);
    load_proc(vk.mod, "vkDestroyDevice", vk.DestroyDevice, missing);
    load_proc(vk.mod, "vkGetPhysicalDeviceFormatProperties", vk.GetPhysicalDeviceFormatProperties, missing);
    load_proc(vk.mod, "vkGetPhysicalDeviceMemoryProperties", vk.GetPhysicalDeviceMemoryProperties, missing);
    load_proc(vk.mod, "vkCreateSwapchainKHR", vk.CreateSwapchainKHR, missing);
    load_proc(vk.mod, "vkDestroySwapchainKHR", vk.DestroySwapchainKHR, missing);
    load_proc(vk.mod, "vkGetSwapchainImagesKHR", vk.GetSwapchainImagesKHR, missing);
    load_proc(vk.mod, "vkAllocateMemory", vk.AllocateMemory, missing);
    load_proc(vk.mod, "vkFreeMemory", vk.FreeMemory, missing);
    load_proc(vk.mod, "vkMapMemory", vk.MapMemory, missing);
    load_proc(vk.mod, "vkUnmapMemory", vk.UnmapMemory, missing);
    load_proc(vk.mod, "vkFlushMappedMemoryRanges", vk.FlushMappedMemoryRanges, missing);
    load_proc(vk.mod, "vkInvalidateMappedMemoryRanges", vk.InvalidateMappedMemoryRanges, missing);
    if (!missing.empty()) {
        std::string list = "[";
        for (size_t i = 0; i < missing.size(); ++i) { if (i) list += ", "; list += missing[i]; }
        list += "]";
        vkb_logf("VKBRIDGE", "host vulkan-1.dll is missing required entry points: %s", list.c_str());
        FreeLibrary(vk.mod);
        vk = HostVk{};
        return false;
    }

    if (vk.EnumerateInstanceVersion) {
        u32 ver = 0;
        i32 res = vk.EnumerateInstanceVersion(&ver);
        g_state.host_api_version = (res == VK_SUCCESS && ver) ? ver : 0x00400000;
    } else {
        g_state.host_api_version = 0x00400000;
    }

    g_state.host_layers.clear();
    u32 layer_cnt = 0;
    i32 lres = vk.EnumerateInstanceLayerProperties(&layer_cnt, nullptr);
    if (lres == VK_SUCCESS && layer_cnt > 0) {
        std::vector<VkLayerProperties> lbuf(layer_cnt);
        u32 cap = layer_cnt;
        lres = vk.EnumerateInstanceLayerProperties(&cap, lbuf.data());
        if (lres == VK_SUCCESS || lres == VK_INCOMPLETE) {
            u32 n = std::min(cap, layer_cnt);
            for (u32 i = 0; i < n; ++i) {
                size_t len = 0;
                while (len < 256 && lbuf[i].layerName[len] != '\0') ++len;
                g_state.host_layers.emplace_back(lbuf[i].layerName, len);
            }
        }
    }
    g_state.validation_available = std::find(g_state.host_layers.begin(), g_state.host_layers.end(),
                                              VALIDATION_LAYER) != g_state.host_layers.end();

    i32 eres = host_instance_ext_list(nullptr, g_state.host_instance_ext_entries);
    g_state.host_instance_exts.clear();
    for (const auto& e : g_state.host_instance_ext_entries) g_state.host_instance_exts.push_back(e.first);

    vkb_logf("VKBRIDGE", "host instance apiVersion=%s", fmt_version(g_state.host_api_version).c_str());
    if (g_state.validation_available) {
        vkb_logf("VKBRIDGE", "validation layer %s is available and will be enabled on vkCreateInstance", VALIDATION_LAYER);
    } else {
        vkb_logf("VKBRIDGE", "validation layer %s is NOT available on this host; continuing without it (host layers: %s)",
                 VALIDATION_LAYER, fmt_str_vec(g_state.host_layers).c_str());
    }
    vkb_logf("VKBRIDGE", "host instance extensions (%zu): %s", g_state.host_instance_exts.size(),
             fmt_str_vec(g_state.host_instance_exts).c_str());
    if (std::find(g_state.host_instance_exts.begin(), g_state.host_instance_exts.end(), "VK_KHR_win32_surface")
        == g_state.host_instance_exts.end()) {
        vkb_logf("VKBRIDGE", "WARNING: host does not list VK_KHR_win32_surface; Android->Win32 surface bridge may fail");
    }
    if (eres != VK_SUCCESS) {
        vkb_logf("VKBRIDGE", "host vkEnumerateInstanceExtensionProperties(layer=NULL) returned %s", res_name(eres).c_str());
    }
    return true;
}

// ---------------------------------------------------------------------------
// Dispatch helpers and implemented Vulkan entry points
// ---------------------------------------------------------------------------
static u64 ret_i32(i32 v) { return static_cast<u64>(static_cast<u32>(v)); }

static void log_call(const char* name, const u64* a, u64 lr, const std::string& tail,
                     int limit = 0, const char* key = nullptr) {
    char head[320];
    snprintf(head, sizeof(head),
             "%s(x0=0x%llx, x1=0x%llx, x2=0x%llx, x3=0x%llx, x4=0x%llx, x5=0x%llx) lr=0x%llx ",
             name, static_cast<unsigned long long>(a[0]), static_cast<unsigned long long>(a[1]),
             static_cast<unsigned long long>(a[2]), static_cast<unsigned long long>(a[3]),
             static_cast<unsigned long long>(a[4]), static_cast<unsigned long long>(a[5]),
             static_cast<unsigned long long>(lr));
    std::string line = std::string(head) + tail;
    if (limit > 0) log_throttled(key ? key : name, limit, "VULKAN", line);
    else vkb_logf("VULKAN", "%s", line.c_str());
}

static const std::set<std::string>& void_returning() {
    static const std::set<std::string> s = {
        "vkCmdBeginRenderPass", "vkCmdBindDescriptorSets", "vkCmdBindIndexBuffer",
        "vkCmdBindPipeline", "vkCmdBindVertexBuffers", "vkCmdBlitImage",
        "vkCmdClearColorImage", "vkCmdClearDepthStencilImage", "vkCmdCopyBuffer",
        "vkCmdCopyBufferToImage", "vkCmdCopyImage", "vkCmdCopyImageToBuffer",
        "vkCmdDispatch", "vkCmdDraw", "vkCmdDrawIndexed", "vkCmdDrawIndexedIndirect",
        "vkCmdEndRenderPass", "vkCmdFillBuffer", "vkCmdNextSubpass",
        "vkCmdPipelineBarrier", "vkCmdPushConstants", "vkCmdResetQueryPool",
        "vkCmdSetScissor", "vkCmdSetViewport", "vkCmdWriteTimestamp",
        "vkDestroyBuffer", "vkDestroyFramebuffer", "vkDestroyImage",
        "vkDestroyImageView", "vkDestroyRenderPass", "vkDestroySampler",
        "vkDestroyShaderModule", "vkDestroySurfaceKHR",
        "vkGetDeviceQueue", "vkGetBufferMemoryRequirements",
        "vkGetImageMemoryRequirements", "vkUpdateDescriptorSets"
    };
    return s;
}

static const std::set<std::string>& pointer_returning() {
    static const std::set<std::string> s = {};
    return s;
}

static u64 handle_unknown(const std::string& name, const u64* a, u64 lr) {
    g_state.unknown_names.insert(name);
    char raw[512];
    snprintf(raw, sizeof(raw),
             "x0=0x%llx, x1=0x%llx, x2=0x%llx, x3=0x%llx, x4=0x%llx, x5=0x%llx, x6=0x%llx, x7=0x%llx",
             static_cast<unsigned long long>(a[0]), static_cast<unsigned long long>(a[1]),
             static_cast<unsigned long long>(a[2]), static_cast<unsigned long long>(a[3]),
             static_cast<unsigned long long>(a[4]), static_cast<unsigned long long>(a[5]),
             static_cast<unsigned long long>(a[6]), static_cast<unsigned long long>(a[7]));
    std::string line = name + "(" + raw + ") lr=" + fmt_hex(lr) + " -> ";
    u64 ret = 0;
    if (pointer_returning().count(name)) {
        line += "NULL (pointer return; not implemented in vk_bridge)";
    } else if (void_returning().count(name)) {
        line += "void (not implemented in vk_bridge)";
    } else {
        line += "VK_ERROR_EXTENSION_NOT_PRESENT(-7) (not implemented in vk_bridge)";
        ret = ret_i32(VK_ERROR_EXTENSION_NOT_PRESENT);
    }
    // Keep full details (name, x0..x7, lr) for the first 20 calls per unknown
    // function; only then throttle. This makes the next missing entry point
    // visible in the run log without flooding it.
    log_throttled(name, 20, "VULKAN", line);
    return ret;
}

static u64 h_vk_enumerate_instance_version(const std::string& name, const u64* a, u64 lr) {
    if (!a[0]) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [pApiVersion is NULL]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    u32 ver = 0;
    i32 res = VK_ERROR_INITIALIZATION_FAILED;
    if (g_state.vk.EnumerateInstanceVersion) res = g_state.vk.EnumerateInstanceVersion(&ver);
    else { ver = g_state.host_api_version; res = VK_SUCCESS; }
    if (res == VK_SUCCESS) g_write_u32(a[0], ver);
    log_call(name.c_str(), a, lr, "-> " + res_name(res) + "; apiVersion=" + fmt_version(ver) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_enumerate_instance_extensions(const std::string& name, const u64* a, u64 lr) {
    std::string layer;
    const char* layer_c = nullptr;
    if (a[0]) {
        if (!g_cstr(a[0], layer)) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pLayerName]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        layer_c = layer.c_str();
    }
    if (!a[1]) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [pPropertyCount is NULL]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<std::pair<std::string, u32>> han;
    i32 res = host_instance_ext_list(layer_c, han);
    if (res != VK_SUCCESS) {
        log_call(name.c_str(), a, lr, "-> " + res_name(res) + " [layer='" + layer + "'] [bridge]");
        return ret_i32(res);
    }
    std::vector<std::pair<std::string, u32>> entries;
    if (layer_c == nullptr) {
        bool substituted = false;
        for (const auto& e : han) {
            if (e.first == "VK_KHR_win32_surface") {
                entries.emplace_back("VK_KHR_android_surface", e.second);
                substituted = true;
            } else if (e.first == "VK_KHR_android_surface") {
                continue;
            } else {
                entries.push_back(e);
            }
        }
        if (!substituted) {
            bool has_surface = false;
            for (const auto& e : entries) if (e.first == "VK_KHR_surface") has_surface = true;
            if (has_surface) entries.emplace_back("VK_KHR_android_surface", 6);
        }
    } else {
        entries = han;
    }
    bool guest_android = false;
    for (const auto& e : entries) if (e.first == "VK_KHR_android_surface") guest_android = true;
    if (!a[2]) {
        if (!g_write_u32(a[1], static_cast<u32>(entries.size()))) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pPropertyCount]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        log_call(name.c_str(), a, lr,
                 "-> VK_SUCCESS; count=" + std::to_string(entries.size()) +
                 " [guest view: " + (guest_android ? "True" : "False") + "] [bridge]");
        return ret_i32(VK_SUCCESS);
    }
    u32 cap = 0;
    if (!g_read_u32(a[1], cap)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pPropertyCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    u32 n = std::min<u32>(cap, static_cast<u32>(entries.size()));
    std::vector<VkExtensionProperties> out(n);
    for (u32 i = 0; i < n; ++i) {
        memset(&out[i], 0, sizeof(VkExtensionProperties));
        size_t len = std::min<size_t>(entries[i].first.size(), 255);
        memcpy(out[i].extensionName, entries[i].first.data(), len);
        out[i].specVersion = entries[i].second;
    }
    if (n > 0 && !g_write_bytes(a[2], out.data(), n * sizeof(VkExtensionProperties))) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pProperties]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(a[1], n);
    i32 out_res = (n == entries.size()) ? VK_SUCCESS : VK_INCOMPLETE;
    log_call(name.c_str(), a, lr,
             "-> " + res_name(out_res) + "; wrote " + std::to_string(n) + "/" +
             std::to_string(entries.size()) + " entries (capacity=" + std::to_string(cap) +
             ", layer='" + layer + "') [bridge]");
    return ret_i32(out_res);
}

static bool in_guest_strings(const std::vector<std::string>& v, const char* s) {
    return std::find(v.begin(), v.end(), s) != v.end();
}

static u64 h_vk_create_instance(const std::string& name, const u64* a, u64 lr) {
    const u64 pcreate = a[0], palloc = a[1], pinst = a[2];
    if (!pcreate || !pinst) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL createInfo or pInstance]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GInstanceCreateInfo gci{};
    if (!g_read(pcreate, gci)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable VkInstanceCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<std::string> layers, exts;
    if (!read_str_list(gci.ppEnabledLayerNames, gci.enabledLayerCount, layers) ||
        !read_str_list(gci.ppEnabledExtensionNames, gci.enabledExtensionCount, exts)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable layer/extension names]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<std::string> pnext_types = walk_guest_pnext(gci.pNext);

    GApplicationInfo gapp{};
    bool have_app = gci.pApplicationInfo != 0;
    std::string app_name, engine_name;
    if (have_app) {
        if (!g_read(gci.pApplicationInfo, gapp)) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable VkApplicationInfo]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        if (gapp.pApplicationName && !g_cstr(gapp.pApplicationName, app_name)) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pApplicationName]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        if (gapp.pEngineName && !g_cstr(gapp.pEngineName, engine_name)) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pEngineName]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    vkb_logf("VKBRIDGE",
             "vkCreateInstance guest input: sType=%u flags=0x%x app=<set, %zu bytes> appVersion=%u "
             "engine=<set, %zu bytes> engineVersion=%u apiVersion=%s layers=%s extensions=%s pNext=[%s]",
             gci.sType, gci.flags, app_name.size(), have_app ? gapp.applicationVersion : 0,
             engine_name.size(), have_app ? gapp.engineVersion : 0,
             fmt_version(have_app ? gapp.apiVersion : 0).c_str(), fmt_str_vec(layers).c_str(),
             fmt_str_vec(exts).c_str(), fmt_str_vec(pnext_types).c_str());
    if (palloc) {
        vkb_logf("VKBRIDGE", "vkCreateInstance: guest pAllocator=0x%llx ignored (host callbacks cannot be marshalled)",
                 static_cast<unsigned long long>(palloc));
    }
    if (!pnext_types.empty()) {
        vkb_logf("VKBRIDGE", "vkCreateInstance: guest pNext chain (%zu node(s)) not forwarded to host",
                 pnext_types.size());
    }

    std::vector<std::string> host_layers = layers;
    if (g_state.validation_available) {
        if (!in_guest_strings(host_layers, VALIDATION_LAYER)) {
            host_layers.emplace_back(VALIDATION_LAYER);
            vkb_logf("VKBRIDGE", "vkCreateInstance: enabled available validation layer %s", VALIDATION_LAYER);
        }
    } else {
        vkb_logf("VKBRIDGE", "vkCreateInstance: validation layer %s unavailable; continuing without it", VALIDATION_LAYER);
    }

    std::vector<std::string> host_exts, changes;
    for (const std::string& e : exts) {
        if (e == "VK_KHR_android_surface") {
            if (!in_guest_strings(host_exts, "VK_KHR_win32_surface")) host_exts.emplace_back("VK_KHR_win32_surface");
            changes.emplace_back("VK_KHR_android_surface -> VK_KHR_win32_surface");
        } else {
            host_exts.push_back(e);
        }
    }
    const char* needed_list[2] = {"VK_KHR_surface", "VK_KHR_win32_surface"};
    for (const char* needed : needed_list) {
        if (!in_guest_strings(host_exts, needed) &&
            in_guest_strings(g_state.host_instance_exts, needed)) {
            host_exts.insert(host_exts.begin(), needed);
            changes.emplace_back(std::string("+") + needed);
        }
    }
    if (!changes.empty()) {
        vkb_logf("VKBRIDGE", "vkCreateInstance: extension translation: %s; host extensions=%s",
                 fmt_str_vec(changes).c_str(), fmt_str_vec(host_exts).c_str());
    }
    std::vector<std::string> missing;
    for (const std::string& e : host_exts) {
        if (!in_guest_strings(g_state.host_instance_exts, e.c_str())) missing.push_back(e);
    }
    if (!missing.empty()) {
        vkb_logf("VKBRIDGE", "vkCreateInstance: WARNING host lacks requested extensions %s; letting the host loader answer",
                 fmt_str_vec(missing).c_str());
    }

    VkApplicationInfo happ{};
    happ.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    happ.pNext = nullptr;
    happ.pApplicationName = (have_app && !app_name.empty()) ? app_name.c_str() : nullptr;
    happ.applicationVersion = have_app ? gapp.applicationVersion : 0;
    happ.pEngineName = (have_app && !engine_name.empty()) ? engine_name.c_str() : nullptr;
    happ.engineVersion = have_app ? gapp.engineVersion : 0;
    happ.apiVersion = have_app ? gapp.apiVersion : 0;
    VkApplicationInfo* app_ptr = have_app ? &happ : nullptr;

    std::vector<const char*> layer_ptrs, ext_ptrs;
    for (const std::string& s : host_layers) layer_ptrs.push_back(s.c_str());
    for (const std::string& s : host_exts) ext_ptrs.push_back(s.c_str());
    VkInstanceCreateInfo hci{};
    hci.sType = gci.sType ? gci.sType : VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    hci.pNext = nullptr;
    hci.flags = gci.flags;
    hci.pApplicationInfo = app_ptr;
    hci.enabledLayerCount = static_cast<u32>(layer_ptrs.size());
    hci.ppEnabledLayerNames = layer_ptrs.empty() ? nullptr : layer_ptrs.data();
    hci.enabledExtensionCount = static_cast<u32>(ext_ptrs.size());
    hci.ppEnabledExtensionNames = ext_ptrs.empty() ? nullptr : ext_ptrs.data();

    VkInstance inst = 0;
    i32 res = g_state.vk.CreateInstance(&hci, nullptr, &inst);
    if (res == VK_SUCCESS && inst) {
        if (!g_write_u64(pinst, inst)) {
            vkb_logf("VKBRIDGE", "ERROR could not write VkInstance to guest pInstance=0x%llx",
                     static_cast<unsigned long long>(pinst));
        }
        g_state.instance = inst;
    }
    log_call(name.c_str(), a, lr,
             "-> " + res_name(res) + "; host VkInstance=" + fmt_hex(inst) +
             " enabled_layers=" + fmt_str_vec(host_layers) +
             " enabled_extensions=" + fmt_str_vec(host_exts) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_create_android_surface(const std::string& name, const u64* a, u64 lr) {
    const VkInstance instance = a[0];
    const u64 pci = a[1], palloc = a[2], psurf = a[3];
    if (!instance || !psurf) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL instance or pSurface]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (pci) {
        GAndroidSurfaceCreateInfoKHR gci{};
        if (!g_read(pci, gci)) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable VkAndroidSurfaceCreateInfoKHR]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        vkb_logf("VKBRIDGE",
                 "vkCreateAndroidSurfaceKHR guest info: sType=%u flags=0x%x ANativeWindow=0x%llx (guest native window is not used)",
                 gci.sType, gci.flags, static_cast<unsigned long long>(gci.window));
    }
    if (palloc) {
        vkb_logf("VKBRIDGE", "vkCreateAndroidSurfaceKHR: guest pAllocator=0x%llx ignored",
                 static_cast<unsigned long long>(palloc));
    }
    if (!g_state.hwnd) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [no Win32 test window]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkWin32SurfaceCreateInfoKHR hci{};
    hci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    hci.pNext = nullptr;
    hci.flags = 0;
    hci.hinstance = g_state.hinstance;
    hci.hwnd = g_state.hwnd;
    VkSurfaceKHR surface = 0;
    i32 res = g_state.vk.CreateWin32SurfaceKHR(instance, &hci, nullptr, &surface);
    if (res == VK_SUCCESS && surface) {
        if (!g_write_u64(psurf, surface)) {
            vkb_logf("VKBRIDGE", "ERROR could not write VkSurfaceKHR to guest pSurface=0x%llx",
                     static_cast<unsigned long long>(psurf));
        }
        g_state.surfaces.emplace_back(instance, surface);
    }
    log_call(name.c_str(), a, lr,
             "-> substituted host vkCreateWin32SurfaceKHR(instance=0x" + fmt_hex(instance).substr(2) +
             ", hwnd=0x" + fmt_hex(reinterpret_cast<uintptr_t>(g_state.hwnd)).substr(2) +
             ", hinstance=0x" + fmt_hex(reinterpret_cast<uintptr_t>(g_state.hinstance)).substr(2) +
             ") -> " + res_name(res) + "; VkSurfaceKHR=" + fmt_hex(surface) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_enumerate_physical_devices(const std::string& name, const u64* a, u64 lr) {
    const VkInstance instance = a[0];
    const u64 pcount = a[1], pdevs = a[2];
    if (!instance || !pcount) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL instance or pPhysicalDeviceCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!pdevs) {
        u32 cnt = 0;
        i32 res = g_state.vk.EnumeratePhysicalDevices(instance, &cnt, nullptr);
        if (res == VK_SUCCESS) g_write_u32(pcount, cnt);
        log_call(name.c_str(), a, lr, "-> " + res_name(res) + "; host physical device count=" +
                 std::to_string(cnt) + " [bridge]");
        return ret_i32(res);
    }
    u32 cap = 0;
    if (!g_read_u32(pcount, cap)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pPhysicalDeviceCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<VkPhysicalDevice> buf(std::max<u32>(cap, 1), 0);
    u32 cnt = cap;
    i32 res = g_state.vk.EnumeratePhysicalDevices(instance, &cnt, cap > 0 ? buf.data() : nullptr);
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        log_call(name.c_str(), a, lr, "-> " + res_name(res) + " (capacity=" + std::to_string(cap) + ") [bridge]");
        return ret_i32(res);
    }
    u32 written = std::min(cnt, cap);
    g_state.physical_devices.assign(buf.begin(), buf.begin() + written);
    if (written > 0 && !g_write_bytes(pdevs, buf.data(), written * sizeof(VkPhysicalDevice))) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pPhysicalDevices]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(pcount, written);
    log_call(name.c_str(), a, lr,
             "-> " + res_name(res) + "; wrote " + std::to_string(written) + " physical device(s) " +
             fmt_vec_u64_hex(g_state.physical_devices) + " (capacity=" + std::to_string(cap) + ") [bridge]");
    size_t limit = std::min<size_t>(g_state.physical_devices.size(), 4);
    for (size_t i = 0; i < limit; ++i) {
        VkPhysicalDeviceProperties props{};
        g_state.vk.GetPhysicalDeviceProperties(buf[i], &props);
        std::string dname(props.deviceName, strnlen(props.deviceName, sizeof(props.deviceName)));
        vkb_logf("VKBRIDGE",
                 "host physical device 0x%llx: name='%s' type=%u apiVersion=%s driverVersion=0x%x vendorID=0x%x deviceID=0x%x",
                 static_cast<unsigned long long>(buf[i]), dname.c_str(), props.deviceType,
                 fmt_version(props.apiVersion).c_str(), props.driverVersion, props.vendorID, props.deviceID);
    }
    return ret_i32(res);
}

static u64 h_vk_get_physical_device_properties(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const u64 pprops = a[1];
    if (!phys || !pprops) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pProperties]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkPhysicalDeviceProperties props{};
    g_state.vk.GetPhysicalDeviceProperties(phys, &props);
    if (!g_write_bytes(pprops, &props, sizeof(props))) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pProperties]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::string dname(props.deviceName, strnlen(props.deviceName, sizeof(props.deviceName)));
    log_call(name.c_str(), a, lr,
             "-> void; copied 824 bytes: deviceName='" + dname + "' deviceType=" + std::to_string(props.deviceType) +
             " apiVersion=" + fmt_version(props.apiVersion) +
             " driverVersion=0x" + fmt_hex(props.driverVersion).substr(2) +
             " vendorID=0x" + fmt_hex(props.vendorID).substr(2) +
             " deviceID=0x" + fmt_hex(props.deviceID).substr(2) +
             " maxImageDimension2D=" + std::to_string(props.limits.maxImageDimension2D) +
             " maxPushConstantsSize=" + std::to_string(props.limits.maxPushConstantsSize) + " [bridge]");
    return 0;
}

static u64 h_vk_get_physical_device_features(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const u64 pfeat = a[1];
    if (!phys || !pfeat) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pFeatures]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkPhysicalDeviceFeatures feats{};
    g_state.vk.GetPhysicalDeviceFeatures(phys, &feats);
    if (!g_write_bytes(pfeat, &feats, sizeof(feats))) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pFeatures]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<std::string> on = enabled_feature_names(feats);
    log_call(name.c_str(), a, lr,
             "-> void; copied 220 bytes: " + std::to_string(on.size()) + "/55 enabled: " +
             fmt_pointer_list(on) + " [bridge]");
    return 0;
}

static u64 h_vk_get_physical_device_queue_family_properties(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const u64 pcount = a[1], pprops = a[2];
    if (!phys || !pcount) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pQueueFamilyPropertyCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!pprops) {
        u32 cnt = 0;
        g_state.vk.GetPhysicalDeviceQueueFamilyProperties(phys, &cnt, nullptr);
        g_write_u32(pcount, cnt);
        log_call(name.c_str(), a, lr, "-> void; count=" + std::to_string(cnt) + " [bridge]");
        return 0;
    }
    u32 cap = 0;
    if (!g_read_u32(pcount, cap)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pQueueFamilyPropertyCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<VkQueueFamilyProperties> buf(std::max<u32>(cap, 1));
    memset(buf.data(), 0, buf.size() * sizeof(VkQueueFamilyProperties));
    u32 cnt = cap;
    g_state.vk.GetPhysicalDeviceQueueFamilyProperties(phys, &cnt, cap > 0 ? buf.data() : nullptr);
    u32 written = std::min(cnt, cap);
    if (written > 0 && !g_write_bytes(pprops, buf.data(), written * sizeof(VkQueueFamilyProperties))) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pQueueFamilyProperties]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(pcount, written);
    std::string fams;
    for (u32 i = 0; i < written; ++i) {
        if (i) fams += ", ";
        char fb[160];
        snprintf(fb, sizeof(fb), "{flags=0x%x queues=%u timestampBits=%u granularity=%ux%ux%u}",
                 buf[i].queueFlags, buf[i].queueCount, buf[i].timestampValidBits,
                 buf[i].minImageTransferGranularity.width, buf[i].minImageTransferGranularity.height,
                 buf[i].minImageTransferGranularity.depth);
        fams += fb;
    }
    log_call(name.c_str(), a, lr,
             "-> void; wrote " + std::to_string(written) + " queue family/families (capacity=" +
             std::to_string(cap) + "): [" + fams + "] [bridge]");
    return 0;
}

static const std::set<std::string>& handled_names() {
    static const std::set<std::string> s = {
        "vkEnumerateInstanceVersion", "vkEnumerateInstanceExtensionProperties", "vkCreateInstance",
        "vkCreateAndroidSurfaceKHR", "vkEnumeratePhysicalDevices", "vkGetPhysicalDeviceProperties",
        "vkGetPhysicalDeviceFeatures", "vkGetPhysicalDeviceQueueFamilyProperties",
        "vkEnumerateDeviceExtensionProperties", "vkGetPhysicalDeviceSurfaceSupportKHR",
        "vkGetPhysicalDeviceSurfaceCapabilitiesKHR", "vkGetPhysicalDeviceSurfaceFormatsKHR",
        "vkGetPhysicalDeviceSurfacePresentModesKHR", "vkCreateDevice", "vkGetDeviceQueue",
        "vkGetDeviceProcAddr", "vkGetInstanceProcAddr",
        "vkGetPhysicalDeviceFormatProperties", "vkGetPhysicalDeviceMemoryProperties",
        "vkCreateSwapchainKHR", "vkGetSwapchainImagesKHR", "vkDestroySwapchainKHR",
        "vkAllocateMemory", "vkFreeMemory", "vkMapMemory", "vkUnmapMemory",
        "vkFlushMappedMemoryRanges", "vkInvalidateMappedMemoryRanges", "vkGetDeviceFaultInfoEXT"
    };
    return s;
}

static bool known_phys(VkPhysicalDevice phys) {
    return std::find(g_state.physical_devices.begin(), g_state.physical_devices.end(), phys)
           != g_state.physical_devices.end();
}

static bool known_surface(VkSurfaceKHR surf) {
    for (const auto& s : g_state.surfaces) if (s.second == surf) return true;
    return false;
}

static bool known_device(VkDevice dev) {
    return std::find(g_state.devices.begin(), g_state.devices.end(), dev) != g_state.devices.end();
}

static size_t swapchain_index(VkSwapchainKHR handle) {
    for (size_t i = 0; i < g_state.swapchains.size(); ++i) {
        if (g_state.swapchains[i].handle == handle) return i;
    }
    return static_cast<size_t>(-1);
}

static size_t allocation_index(VkDeviceMemory handle) {
    for (size_t i = 0; i < g_state.allocations.size(); ++i) {
        if (g_state.allocations[i].handle == handle) return i;
    }
    return static_cast<size_t>(-1);
}

static bool guest_write_chunked(u64 g, const void* src, u64 len) {
    const u8* p = static_cast<const u8*>(src);
    u64 off = 0;
    while (off < len) {
        size_t n = static_cast<size_t>(std::min<u64>(len - off, 1ull << 20));
        if (!raw_write(g + off, p + off, n)) return false;
        off += n;
    }
    return true;
}

static bool guest_read_chunked(u64 g, void* dst, u64 len) {
    u8* p = static_cast<u8*>(dst);
    u64 off = 0;
    while (off < len) {
        size_t n = static_cast<size_t>(std::min<u64>(len - off, 1ull << 20));
        if (!raw_read(g + off, p + off, n)) return false;
        off += n;
    }
    return true;
}

// Guest-space mirror allocator for vkMapMemory. The Python callback allocates
// inside the existing guest heap (already mapped in Unicorn); no raw host
// pointer is ever exposed to guest code. Freed mirrors are pooled for reuse.
static u64 acquire_mirror(u64 need, u64& block_size) {
    block_size = 0;
    if (!need) return 0;
    for (size_t i = 0; i < g_state.mirror_pool.size(); ++i) {
        if (g_state.mirror_pool[i].size >= need) {
            MirrorBlock b = g_state.mirror_pool[i];
            g_state.mirror_pool.erase(g_state.mirror_pool.begin() + static_cast<std::ptrdiff_t>(i));
            block_size = b.size;
            return b.addr;
        }
    }
    if (!g_guest_alloc_cb) return 0;
    u64 addr = g_guest_alloc_cb(need, 64);
    if (!addr) return 0;
    block_size = need;
    return addr;
}

static void release_mirror(u64 addr, u64 size) {
    if (!addr || !size) return;
    for (const MirrorBlock& b : g_state.mirror_pool) {
        if (b.addr == addr) return;
    }
    if (g_state.mirror_pool.size() < 128) g_state.mirror_pool.push_back({addr, size});
}

// Translate a guest pNext chain to host memory. Only structs whose layout is
// identical and contains no guest pointers are copied; others are logged and dropped.
static void* translate_pnext(u64 gptr, std::vector<std::vector<u8>>& keep, std::string& desc) {
    struct Node { u64 g; u32 st; size_t size; };
    std::vector<Node> nodes;
    std::vector<std::string> parts;
    std::set<u64> seen;
    u64 cur = gptr;
    for (int i = 0; i < 16 && cur && !seen.count(cur); ++i) {
        seen.insert(cur);
        u32 st = 0; u64 nxt = 0;
        if (!g_read_u32(cur, st) || !g_read_u64(cur + 8, nxt)) {
            parts.emplace_back("unreadable");
            break;
        }
        if (st == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
            size_t sz = sizeof(GPhysicalDeviceFeatures2);
            if (!region_ok(cur, sz)) {
                parts.push_back("sType=" + std::to_string(st) + "(unreadable, dropped)");
            } else {
                std::vector<u8> buf(sz);
                g_read_bytes(cur, buf.data(), sz);
                keep.push_back(std::move(buf));
                nodes.push_back({cur, st, sz});
                parts.push_back("sType=" + std::to_string(st) + "(VkPhysicalDeviceFeatures2 copied " +
                                std::to_string(sz) + " B)");
            }
        } else {
            parts.push_back("sType=" + std::to_string(st) + "(unknown layout, dropped)");
        }
        cur = nxt;
    }
    desc = "[";
    for (size_t i = 0; i < parts.size(); ++i) { if (i) desc += ", "; desc += parts[i]; }
    desc += "]";
    if (nodes.empty()) return nullptr;
    // Patch pNext of the newly appended nodes into a host chain.
    size_t base = keep.size() - nodes.size();
    std::vector<u64> addrs(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i)
        addrs[i] = static_cast<u64>(reinterpret_cast<uintptr_t>(keep[base + i].data()));
    for (size_t i = 0; i < nodes.size(); ++i) {
        u64 nxt = (i + 1 < nodes.size()) ? addrs[i + 1] : 0;
        memcpy(keep[base + i].data() + 8, &nxt, 8);
    }
    return reinterpret_cast<void*>(static_cast<uintptr_t>(addrs[0]));
}

static u64 h_vk_enumerate_device_extensions(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const u64 player = a[1], pcount = a[2], pprops = a[3];
    if (!phys || !pcount) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pPropertyCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_phys(phys)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unknown VkPhysicalDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::string layer;
    const char* layer_c = nullptr;
    if (player) {
        if (!g_cstr(player, layer)) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pLayerName]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        layer_c = layer.c_str();
    }
    if (!pprops) {
        u32 cnt = 0;
        i32 res = g_state.vk.EnumerateDeviceExtensionProperties(phys, layer_c, &cnt, nullptr);
        if (res == VK_SUCCESS) g_write_u32(pcount, cnt);
        log_call(name.c_str(), a, lr, "-> " + res_name(res) + "; host device extension count=" +
                 std::to_string(cnt) + " [bridge]");
        if (res == VK_SUCCESS && !g_state.ext_highlight_phys.count(phys)) {
            g_state.ext_highlight_phys.insert(phys);
            std::vector<std::pair<std::string, u32>> all;
            i32 lres = host_device_ext_list(phys, layer_c, all);
            if (lres == VK_SUCCESS || lres == VK_INCOMPLETE) {
                bool has_swapchain = false;
                std::vector<std::string> notable;
                const char* keys[] = {"swapchain", "surface", "android", "win32", "native", "external_memory", "external_semaphore"};
                for (const auto& e : all) {
                    if (e.first == "VK_KHR_swapchain") has_swapchain = true;
                    for (const char* k : keys) {
                        if (e.first.find(k) != std::string::npos) { notable.push_back(e.first); break; }
                    }
                }
                vkb_logf("VKBRIDGE",
                         "host device extensions for 0x%llx (%zu total; VK_KHR_swapchain=%s; notable=%s)",
                         static_cast<unsigned long long>(phys), all.size(),
                         has_swapchain ? "yes" : "no", fmt_str_vec(notable).c_str());
            }
        }
        return ret_i32(res);
    }
    u32 cap = 0;
    if (!g_read_u32(pcount, cap)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pPropertyCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (cap == 0) {
        u32 total = 0;
        i32 qres = g_state.vk.EnumerateDeviceExtensionProperties(phys, layer_c, &total, nullptr);
        if (qres != VK_SUCCESS) {
            log_call(name.c_str(), a, lr, "-> " + res_name(qres) + " (capacity=0) [bridge]");
            return ret_i32(qres);
        }
        g_write_u32(pcount, 0);
        i32 out_res = total > 0 ? VK_INCOMPLETE : VK_SUCCESS;
        log_call(name.c_str(), a, lr, "-> " + res_name(out_res) + "; wrote 0/" + std::to_string(total) +
                 " entries (capacity=0) [bridge]");
        return ret_i32(out_res);
    }
    std::vector<VkExtensionProperties> buf(cap);
    memset(buf.data(), 0, buf.size() * sizeof(VkExtensionProperties));
    u32 cnt = cap;
    i32 res = g_state.vk.EnumerateDeviceExtensionProperties(phys, layer_c, &cnt, buf.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        log_call(name.c_str(), a, lr, "-> " + res_name(res) + " (capacity=" + std::to_string(cap) + ") [bridge]");
        return ret_i32(res);
    }
    u32 written = std::min(cnt, cap);
    if (written > 0 && !g_write_bytes(pprops, buf.data(), written * sizeof(VkExtensionProperties))) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pProperties]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(pcount, written);
    bool has_swapchain = false;
    for (u32 i = 0; i < written; ++i) {
        if (strncmp(buf[i].extensionName, "VK_KHR_swapchain", 256) == 0) has_swapchain = true;
    }
    log_call(name.c_str(), a, lr,
             "-> " + res_name(res) + "; wrote " + std::to_string(written) + " entries (capacity=" +
             std::to_string(cap) + ", layer='" + layer + "', includes VK_KHR_swapchain=" +
             (has_swapchain ? "yes" : "no") + ") [bridge]");
    return ret_i32(res);
}

static u64 h_vk_get_surface_support(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const u32 family = static_cast<u32>(a[1]);
    const VkSurfaceKHR surface = a[2];
    const u64 psupported = a[3];
    if (!phys || !surface || !psupported) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pSupported]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_phys(phys) || !known_surface(surface)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unknown physical device or surface handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    BOOL32 supported = 0;
    i32 res = g_state.vk.GetPhysicalDeviceSurfaceSupportKHR(phys, family, surface, &supported);
    if (res == VK_SUCCESS) g_write_u32(psupported, supported);
    log_call(name.c_str(), a, lr, "-> " + res_name(res) + "; queueFamilyIndex=" + std::to_string(family) +
             " supported=" + (supported ? "1" : "0") + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_get_surface_capabilities(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const VkSurfaceKHR surface = a[1];
    const u64 pcaps = a[2];
    if (!phys || !surface || !pcaps) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pSurfaceCapabilities]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_phys(phys) || !known_surface(surface)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unknown physical device or surface handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkSurfaceCapabilitiesKHR caps{};
    i32 res = g_state.vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps);
    if (res == VK_SUCCESS && !g_write_bytes(pcaps, &caps, sizeof(caps))) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pSurfaceCapabilities]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    char extbuf[160];
    snprintf(extbuf, sizeof(extbuf),
             "currentExtent=%ux%u minImageExtent=%ux%u maxImageExtent=%ux%u",
             caps.currentExtent.width, caps.currentExtent.height,
             caps.minImageExtent.width, caps.minImageExtent.height,
             caps.maxImageExtent.width, caps.maxImageExtent.height);
    log_call(name.c_str(), a, lr,
             "-> " + res_name(res) + "; copied 52 bytes: minImageCount=" + std::to_string(caps.minImageCount) +
             " maxImageCount=" + std::to_string(caps.maxImageCount) + " " + extbuf +
             " maxImageArrayLayers=" + std::to_string(caps.maxImageArrayLayers) +
             " supportedTransforms=0x" + fmt_hex(caps.supportedTransforms).substr(2) +
             " currentTransform=0x" + fmt_hex(caps.currentTransform).substr(2) +
             " supportedCompositeAlpha=0x" + fmt_hex(caps.supportedCompositeAlpha).substr(2) +
             " supportedUsageFlags=0x" + fmt_hex(caps.supportedUsageFlags).substr(2) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_get_surface_formats(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const VkSurfaceKHR surface = a[1];
    const u64 pcount = a[2], pformats = a[3];
    if (!phys || !surface || !pcount) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pSurfaceFormatCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_phys(phys) || !known_surface(surface)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unknown physical device or surface handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!pformats) {
        u32 cnt = 0;
        i32 res = g_state.vk.GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &cnt, nullptr);
        if (res == VK_SUCCESS) g_write_u32(pcount, cnt);
        log_call(name.c_str(), a, lr, "-> " + res_name(res) + "; count=" + std::to_string(cnt) + " [bridge]");
        return ret_i32(res);
    }
    u32 cap = 0;
    if (!g_read_u32(pcount, cap)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pSurfaceFormatCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (cap == 0) {
        u32 total = 0;
        i32 qres = g_state.vk.GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &total, nullptr);
        if (qres != VK_SUCCESS) {
            log_call(name.c_str(), a, lr, "-> " + res_name(qres) + " (capacity=0) [bridge]");
            return ret_i32(qres);
        }
        g_write_u32(pcount, 0);
        i32 out_res = total > 0 ? VK_INCOMPLETE : VK_SUCCESS;
        log_call(name.c_str(), a, lr, "-> " + res_name(out_res) + "; wrote 0/" + std::to_string(total) +
                 " formats (capacity=0) [bridge]");
        return ret_i32(out_res);
    }
    std::vector<VkSurfaceFormatKHR> buf(cap);
    memset(buf.data(), 0, buf.size() * sizeof(VkSurfaceFormatKHR));
    u32 cnt = cap;
    i32 res = g_state.vk.GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &cnt, buf.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        log_call(name.c_str(), a, lr, "-> " + res_name(res) + " (capacity=" + std::to_string(cap) + ") [bridge]");
        return ret_i32(res);
    }
    u32 written = std::min(cnt, cap);
    if (written > 0 && !g_write_bytes(pformats, buf.data(), written * sizeof(VkSurfaceFormatKHR))) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pSurfaceFormats]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(pcount, written);
    std::string fmts;
    for (u32 i = 0; i < written; ++i) {
        if (i) fmts += ", ";
        fmts += "{" + fmt_format(buf[i].format) + ", colorSpace=" + std::to_string(buf[i].colorSpace) + "}";
    }
    log_call(name.c_str(), a, lr, "-> " + res_name(res) + "; wrote " + std::to_string(written) +
             " format(s) (capacity=" + std::to_string(cap) + "): [" + fmts + "] [bridge]");
    return ret_i32(res);
}

static u64 h_vk_get_surface_present_modes(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const VkSurfaceKHR surface = a[1];
    const u64 pcount = a[2], pmodes = a[3];
    if (!phys || !surface || !pcount) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pPresentModeCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_phys(phys) || !known_surface(surface)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unknown physical device or surface handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!pmodes) {
        u32 cnt = 0;
        i32 res = g_state.vk.GetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &cnt, nullptr);
        if (res == VK_SUCCESS) g_write_u32(pcount, cnt);
        log_call(name.c_str(), a, lr, "-> " + res_name(res) + "; count=" + std::to_string(cnt) + " [bridge]");
        return ret_i32(res);
    }
    u32 cap = 0;
    if (!g_read_u32(pcount, cap)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pPresentModeCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (cap == 0) {
        u32 total = 0;
        i32 qres = g_state.vk.GetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &total, nullptr);
        if (qres != VK_SUCCESS) {
            log_call(name.c_str(), a, lr, "-> " + res_name(qres) + " (capacity=0) [bridge]");
            return ret_i32(qres);
        }
        g_write_u32(pcount, 0);
        i32 out_res = total > 0 ? VK_INCOMPLETE : VK_SUCCESS;
        log_call(name.c_str(), a, lr, "-> " + res_name(out_res) + "; wrote 0/" + std::to_string(total) +
                 " present modes (capacity=0) [bridge]");
        return ret_i32(out_res);
    }
    std::vector<i32> buf(cap);
    memset(buf.data(), 0, buf.size() * sizeof(i32));
    u32 cnt = cap;
    i32 res = g_state.vk.GetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &cnt, buf.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        log_call(name.c_str(), a, lr, "-> " + res_name(res) + " (capacity=" + std::to_string(cap) + ") [bridge]");
        return ret_i32(res);
    }
    u32 written = std::min(cnt, cap);
    if (written > 0 && !g_write_bytes(pmodes, buf.data(), written * sizeof(i32))) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pPresentModes]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(pcount, written);
    std::string modes;
    for (u32 i = 0; i < written; ++i) {
        if (i) modes += ", ";
        modes += fmt_present_mode(buf[i]);
    }
    log_call(name.c_str(), a, lr, "-> " + res_name(res) + "; wrote " + std::to_string(written) +
             " present mode(s) (capacity=" + std::to_string(cap) + "): [" + modes + "] [bridge]");
    return ret_i32(res);
}

static u64 h_vk_create_device(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const u64 pcreate = a[1], palloc = a[2], pdevice = a[3];
    if (!phys || !pcreate || !pdevice) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pCreateInfo/pDevice]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_phys(phys)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unknown VkPhysicalDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GDeviceCreateInfo gci{};
    if (!g_read(pcreate, gci)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable VkDeviceCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<std::string> layers, exts;
    if (!read_str_list(gci.ppEnabledLayerNames, gci.enabledLayerCount, layers) ||
        !read_str_list(gci.ppEnabledExtensionNames, gci.enabledExtensionCount, exts)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable device layer/extension names]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<std::string> guest_pnext = walk_guest_pnext(gci.pNext);
    std::vector<std::vector<u8>> pnext_keep;
    std::string pnext_trans;
    void* pnext_head = translate_pnext(gci.pNext, pnext_keep, pnext_trans);
    if (gci.pNext) {
        vkb_logf("VKBRIDGE", "vkCreateDevice pNext translation: %s -> host head=%s",
                 pnext_trans.c_str(),
                 pnext_head ? fmt_hex(static_cast<u64>(reinterpret_cast<uintptr_t>(pnext_head))).c_str() : "NULL");
    }

    const u32 nq = gci.queueCreateInfoCount;
    if (nq > 64) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [queueCreateInfoCount too large]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<GDeviceQueueCreateInfo> gq(nq);
    if (nq > 0) {
        if (!gci.pQueueCreateInfos ||
            !g_read_bytes(gci.pQueueCreateInfos, gq.data(), nq * sizeof(GDeviceQueueCreateInfo))) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pQueueCreateInfos]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    std::vector<std::vector<f32>> prios(nq);
    std::vector<VkDeviceQueueCreateInfo> hq(nq);
    std::string qdesc = "[";
    for (u32 i = 0; i < nq; ++i) {
        const GDeviceQueueCreateInfo& q = gq[i];
        void* qnext = nullptr;
        if (q.pNext) {
            std::string qt;
            qnext = translate_pnext(q.pNext, pnext_keep, qt);
            vkb_logf("VKBRIDGE", "vkCreateDevice queue[%u] pNext translation: %s", i, qt.c_str());
        }
        const u32 qc = q.queueCount;
        if (qc > 1024) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [queueCount too large]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        prios[i].assign(qc, 1.0f);
        if (qc > 0) {
            if (q.pQueuePriorities) {
                if (!g_read_bytes(q.pQueuePriorities, prios[i].data(), qc * sizeof(f32))) {
                    log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pQueuePriorities]");
                    return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
                }
            } else {
                vkb_logf("VKBRIDGE", "vkCreateDevice: queue[%u] has NULL pQueuePriorities; using 1.0", i);
            }
        }
        hq[i].sType = q.sType ? q.sType : VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        hq[i].pNext = qnext;
        hq[i].flags = q.flags;
        hq[i].queueFamilyIndex = q.queueFamilyIndex;
        hq[i].queueCount = qc;
        hq[i].pQueuePriorities = qc ? prios[i].data() : nullptr;
        if (i) qdesc += ", ";
        qdesc += "{family=" + std::to_string(q.queueFamilyIndex) + ", count=" + std::to_string(qc) + ", priorities=[";
        for (u32 j = 0; j < qc; ++j) {
            if (j) qdesc += ", ";
            char fb[32];
            snprintf(fb, sizeof(fb), "%g", static_cast<double>(prios[i][j]));
            qdesc += fb;
        }
        qdesc += "]}";
    }
    qdesc += "]";

    std::vector<std::pair<std::string, u32>> have;
    i32 hres = host_device_ext_list(phys, nullptr, have);
    if (hres != VK_SUCCESS && hres != VK_INCOMPLETE) {
        vkb_logf("VKBRIDGE", "vkCreateDevice: WARNING host device extension query failed: %s", res_name(hres).c_str());
    }
    std::vector<std::string> missing, present;
    for (const std::string& e : exts) {
        bool found = false;
        for (const auto& h : have) if (h.first == e) { found = true; break; }
        if (found) present.push_back(e); else missing.push_back(e);
    }
    if (!missing.empty()) {
        vkb_logf("VKBRIDGE", "vkCreateDevice: WARNING host device lacks requested extensions %s (available=%s)",
                 fmt_str_vec(missing).c_str(), fmt_str_vec(present).c_str());
    }

    VkPhysicalDeviceFeatures feats{};
    const VkPhysicalDeviceFeatures* feat_ptr = nullptr;
    std::string feat_desc = "NULL";
    if (gci.pEnabledFeatures) {
        if (!g_read(gci.pEnabledFeatures, feats)) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pEnabledFeatures]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        feat_ptr = &feats;
        std::vector<std::string> on = enabled_feature_names(feats);
        feat_desc = std::to_string(on.size()) + "/55 enabled: " + fmt_pointer_list(on);
    }
    vkb_logf("VKBRIDGE",
             "vkCreateDevice guest input: sType=%u flags=0x%x queues=%s layers=%s extensions=%s "
             "pNext=[%s] pEnabledFeatures=<%s> pAllocator=0x%llx",
             gci.sType, gci.flags, qdesc.c_str(), fmt_str_vec(layers).c_str(), fmt_str_vec(exts).c_str(),
             fmt_str_vec(guest_pnext).c_str(), feat_desc.c_str(),
             static_cast<unsigned long long>(palloc));
    if (palloc) {
        vkb_logf("VKBRIDGE", "vkCreateDevice: guest pAllocator=0x%llx ignored",
                 static_cast<unsigned long long>(palloc));
    }

    std::vector<const char*> layer_ptrs, ext_ptrs;
    for (const std::string& s : layers) layer_ptrs.push_back(s.c_str());
    for (const std::string& s : exts) ext_ptrs.push_back(s.c_str());
    VkDeviceCreateInfo hci{};
    hci.sType = gci.sType ? gci.sType : VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    hci.pNext = pnext_head;
    hci.flags = gci.flags;
    hci.queueCreateInfoCount = nq;
    hci.pQueueCreateInfos = nq ? hq.data() : nullptr;
    hci.enabledLayerCount = static_cast<u32>(layer_ptrs.size());
    hci.ppEnabledLayerNames = layer_ptrs.empty() ? nullptr : layer_ptrs.data();
    hci.enabledExtensionCount = static_cast<u32>(ext_ptrs.size());
    hci.ppEnabledExtensionNames = ext_ptrs.empty() ? nullptr : ext_ptrs.data();
    hci.pEnabledFeatures = feat_ptr;

    VkDevice dev = 0;
    i32 res = g_state.vk.CreateDevice(phys, &hci, nullptr, &dev);
    if (res == VK_SUCCESS && dev) {
        if (!g_write_u64(pdevice, dev)) {
            vkb_logf("VKBRIDGE", "ERROR could not write VkDevice to guest pDevice=0x%llx",
                     static_cast<unsigned long long>(pdevice));
        }
        g_state.devices.push_back(dev);
    }
    log_call(name.c_str(), a, lr,
             "-> " + res_name(res) + "; host VkDevice=" + fmt_hex(dev) + " queues=" + qdesc +
             " layers=" + fmt_str_vec(layers) + " extensions=" + fmt_str_vec(exts) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_get_device_queue(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u32 family = static_cast<u32>(a[1]), index = static_cast<u32>(a[2]);
    const u64 pqueue = a[3];
    if (!dev || !pqueue) {
        log_call(name.c_str(), a, lr, "-> void [NULL VkDevice or pQueue; host call skipped]");
        return 0;
    }
    if (!known_device(dev)) {
        log_call(name.c_str(), a, lr, "-> void [unknown VkDevice handle; host call skipped]");
        return 0;
    }
    VkQueue queue = 0;
    g_state.vk.GetDeviceQueue(dev, family, index, &queue);
    if (!g_write_u64(pqueue, queue)) {
        log_call(name.c_str(), a, lr, "-> void [unwritable pQueue]");
        return 0;
    }
    log_call(name.c_str(), a, lr,
             "-> void; VkQueue=" + fmt_hex(queue) + " (device=" + fmt_hex(dev) +
             ", family=" + std::to_string(family) + ", index=" + std::to_string(index) + ") [bridge]");
    return 0;
}

static u64 h_vk_get_physical_device_format_properties(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const i32 format = static_cast<i32>(static_cast<u32>(a[1]));
    const u64 pprops = a[2];
    if (!phys || !pprops) {
        log_call(name.c_str(), a, lr, "-> void [NULL VkPhysicalDevice or pFormatProperties; host call skipped]");
        return 0;
    }
    if (!known_phys(phys)) {
        log_call(name.c_str(), a, lr, "-> void [unknown VkPhysicalDevice handle; host call skipped]");
        return 0;
    }
    VkFormatProperties props{};
    g_state.vk.GetPhysicalDeviceFormatProperties(phys, format, &props);
    if (!g_write_bytes(pprops, &props, sizeof(props))) {
        log_call(name.c_str(), a, lr, "-> void [unwritable pFormatProperties]");
        return 0;
    }
    g_state.format_queries_total++;
    log_call(name.c_str(), a, lr,
             "-> void; format=" + fmt_format(format) +
             " linearTilingFeatures=0x" + fmt_hex(props.linearTilingFeatures).substr(2) +
             " optimalTilingFeatures=0x" + fmt_hex(props.optimalTilingFeatures).substr(2) +
             " bufferFeatures=0x" + fmt_hex(props.bufferFeatures).substr(2) +
             " (copied 12 bytes) [bridge]");
    return 0;
}

static u64 h_vk_get_physical_device_memory_properties(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const u64 pmem = a[1];
    if (!phys || !pmem) {
        log_call(name.c_str(), a, lr, "-> void [NULL VkPhysicalDevice or pMemoryProperties; host call skipped]");
        return 0;
    }
    if (!known_phys(phys)) {
        log_call(name.c_str(), a, lr, "-> void [unknown VkPhysicalDevice handle; host call skipped]");
        return 0;
    }
    VkPhysicalDeviceMemoryProperties props{};
    g_state.vk.GetPhysicalDeviceMemoryProperties(phys, &props);
    if (!g_write_bytes(pmem, &props, sizeof(props))) {
        log_call(name.c_str(), a, lr, "-> void [unwritable pMemoryProperties]");
        return 0;
    }
    g_state.memory_props_queries_total++;
    u32 nt = std::min<u32>(props.memoryTypeCount, 32);
    u32 nh = std::min<u32>(props.memoryHeapCount, 16);
    std::string types = "[", heaps = "[";
    for (u32 i = 0; i < nt; ++i) {
        if (i) types += ", ";
        char b[96];
        snprintf(b, sizeof(b), "{flags=0x%x heapIndex=%u}", props.memoryTypes[i].propertyFlags,
                 props.memoryTypes[i].heapIndex);
        types += b;
    }
    types += "]";
    for (u32 i = 0; i < nh; ++i) {
        if (i) heaps += ", ";
        char b[96];
        snprintf(b, sizeof(b), "{size=%llu bytes flags=0x%x}",
                 static_cast<unsigned long long>(props.memoryHeaps[i].size),
                 props.memoryHeaps[i].flags);
        heaps += b;
    }
    heaps += "]";
    log_call(name.c_str(), a, lr,
             "-> void; copied 520 bytes: memoryTypeCount=" + std::to_string(nt) +
             " memoryHeapCount=" + std::to_string(nh) + " types=" + types + " heaps=" + heaps + " [bridge]");
    return 0;
}

static u64 h_vk_create_swapchain(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], pswap = a[3];
    if (!dev || !pcreate || !pswap) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pSwapchain]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GSwapchainCreateInfoKHR gci{};
    if (!g_read(pcreate, gci)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkSwapchainCreateInfoKHR]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!gci.surface || !known_surface(gci.surface)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL or unknown VkSurfaceKHR handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (palloc) {
        vkb_logf("VKBRIDGE", "vkCreateSwapchainKHR: guest pAllocator=0x%llx ignored",
                 static_cast<unsigned long long>(palloc));
    }
    std::vector<std::string> pnext = walk_guest_pnext(gci.pNext);
    if (!pnext.empty()) {
        vkb_logf("VKBRIDGE", "vkCreateSwapchainKHR: guest pNext chain dropped: %s",
                 fmt_str_vec(pnext).c_str());
    }
    if (gci.queueFamilyIndexCount > 64) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [queueFamilyIndexCount too large]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<u32> qidx(gci.queueFamilyIndexCount);
    if (!qidx.empty()) {
        if (!gci.pQueueFamilyIndices ||
            !g_read_bytes(gci.pQueueFamilyIndices, qidx.data(), qidx.size() * sizeof(u32))) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pQueueFamilyIndices]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VkSwapchainKHR old_sw = 0;
    if (gci.oldSwapchain) {
        size_t oi = swapchain_index(gci.oldSwapchain);
        if (oi != static_cast<size_t>(-1)) old_sw = gci.oldSwapchain;
        else vkb_logf("VKBRIDGE", "vkCreateSwapchainKHR: unknown oldSwapchain=0x%llx replaced with NULL",
                      static_cast<unsigned long long>(gci.oldSwapchain));
    }

    VkSwapchainCreateInfoKHR hci{};
    hci.sType = gci.sType ? gci.sType : VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    hci.pNext = nullptr;
    hci.flags = gci.flags;
    hci.surface = gci.surface;
    hci.minImageCount = gci.minImageCount;
    hci.imageFormat = gci.imageFormat;
    hci.imageColorSpace = gci.imageColorSpace;
    hci.imageExtent = gci.imageExtent;
    hci.imageArrayLayers = gci.imageArrayLayers;
    hci.imageUsage = gci.imageUsage;
    hci.imageSharingMode = gci.imageSharingMode;
    hci.queueFamilyIndexCount = gci.queueFamilyIndexCount;
    hci.pQueueFamilyIndices = qidx.empty() ? nullptr : qidx.data();
    hci.preTransform = gci.preTransform;
    hci.compositeAlpha = gci.compositeAlpha;
    hci.presentMode = gci.presentMode;
    hci.clipped = gci.clipped;
    hci.oldSwapchain = old_sw;

    VkSwapchainKHR sw = 0;
    i32 res = g_state.vk.CreateSwapchainKHR(dev, &hci, nullptr, &sw);
    if (res == VK_SUCCESS && sw) {
        if (!g_write_u64(pswap, sw)) {
            vkb_logf("VKBRIDGE", "ERROR could not write VkSwapchainKHR to guest pSwapchain=0x%llx",
                     static_cast<unsigned long long>(pswap));
        }
        SwapchainRecord rec;
        rec.device = dev;
        rec.handle = sw;
        rec.image_format = gci.imageFormat;
        rec.color_space = gci.imageColorSpace;
        rec.extent = gci.imageExtent;
        rec.min_image_count = gci.minImageCount;
        rec.array_layers = gci.imageArrayLayers;
        rec.image_usage = gci.imageUsage;
        rec.present_mode = gci.presentMode;
        g_state.swapchains.push_back(rec);
        g_state.swapchains_created_total++;
    }
    std::string qs = "[";
    for (size_t i = 0; i < qidx.size(); ++i) {
        if (i) qs += ", ";
        qs += std::to_string(qidx[i]);
    }
    qs += "]";
    char extb[64];
    snprintf(extb, sizeof(extb), "%ux%u", gci.imageExtent.width, gci.imageExtent.height);
    log_call(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkSwapchainKHR=" + fmt_hex(sw) +
             " surface=" + fmt_hex(gci.surface) +
             " minImageCount=" + std::to_string(gci.minImageCount) +
             " imageFormat=" + fmt_format(gci.imageFormat) +
             " imageColorSpace=" + std::to_string(gci.imageColorSpace) +
             " extent=" + extb +
             " arrayLayers=" + std::to_string(gci.imageArrayLayers) +
             " imageUsage=0x" + fmt_hex(gci.imageUsage).substr(2) +
             " sharingMode=" + std::to_string(gci.imageSharingMode) +
             " queueFamilies=" + qs +
             " preTransform=0x" + fmt_hex(gci.preTransform).substr(2) +
             " compositeAlpha=0x" + fmt_hex(gci.compositeAlpha).substr(2) +
             " presentMode=" + fmt_present_mode(gci.presentMode) +
             " clipped=" + (gci.clipped ? "1" : "0") +
             " oldSwapchain=" + fmt_hex(old_sw) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_get_swapchain_images(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkSwapchainKHR sw = a[1];
    const u64 pcount = a[2], pimages = a[3];
    if (!dev || !sw || !pcount) {
        log_call(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/VkSwapchainKHR/pSwapchainImageCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    size_t si = swapchain_index(sw);
    if (!known_device(dev) || si == static_cast<size_t>(-1) || g_state.swapchains[si].device != dev) {
        log_call(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown device/swapchain handle pair]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!pimages) {
        u32 cnt = 0;
        i32 res = g_state.vk.GetSwapchainImagesKHR(dev, sw, &cnt, nullptr);
        if (res == VK_SUCCESS) g_write_u32(pcount, cnt);
        log_call(name.c_str(), a, lr, "-> " + res_name(res) + "; count=" + std::to_string(cnt) + " [bridge]");
        return ret_i32(res);
    }
    u32 cap = 0;
    if (!g_read_u32(pcount, cap)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pSwapchainImageCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (cap == 0) {
        u32 total = 0;
        i32 qres = g_state.vk.GetSwapchainImagesKHR(dev, sw, &total, nullptr);
        if (qres != VK_SUCCESS) {
            log_call(name.c_str(), a, lr, "-> " + res_name(qres) + " (capacity=0) [bridge]");
            return ret_i32(qres);
        }
        g_write_u32(pcount, 0);
        i32 out_res = total > 0 ? VK_INCOMPLETE : VK_SUCCESS;
        log_call(name.c_str(), a, lr, "-> " + res_name(out_res) + "; wrote 0/" + std::to_string(total) +
                 " swapchain images (capacity=0) [bridge]");
        return ret_i32(out_res);
    }
    std::vector<VkImage> buf(cap, 0);
    u32 cnt = cap;
    i32 res = g_state.vk.GetSwapchainImagesKHR(dev, sw, &cnt, buf.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        log_call(name.c_str(), a, lr, "-> " + res_name(res) + " (capacity=" + std::to_string(cap) + ") [bridge]");
        return ret_i32(res);
    }
    u32 written = std::min(cnt, cap);
    if (written > 0 && !g_write_bytes(pimages, buf.data(), static_cast<size_t>(written) * sizeof(VkImage))) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unwritable pSwapchainImages]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(pcount, written);
    g_state.swapchains[si].images.assign(buf.begin(), buf.begin() + written);
    g_state.swapchain_images_returned_total += written;
    std::vector<u64> handles(buf.begin(), buf.begin() + written);
    log_call(name.c_str(), a, lr,
             "-> " + res_name(res) + "; wrote " + std::to_string(written) + "/" + std::to_string(cap) +
             " swapchain image handle(s): " + fmt_vec_u64_hex(handles) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_destroy_swapchain(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkSwapchainKHR sw = a[1];
    const u64 palloc = a[2];
    if (!dev || !sw) {
        log_call(name.c_str(), a, lr, "-> void [NULL VkDevice or VkSwapchainKHR; host call skipped]");
        return 0;
    }
    size_t si = swapchain_index(sw);
    if (!known_device(dev) || si == static_cast<size_t>(-1) || g_state.swapchains[si].device != dev) {
        log_call(name.c_str(), a, lr, "-> void [unknown device/swapchain handle pair; host call skipped]");
        return 0;
    }
    if (palloc) {
        vkb_logf("VKBRIDGE", "vkDestroySwapchainKHR: guest pAllocator=0x%llx ignored",
                 static_cast<unsigned long long>(palloc));
    }
    g_state.vk.DestroySwapchainKHR(dev, sw, nullptr);
    g_state.swapchains.erase(g_state.swapchains.begin() + static_cast<std::ptrdiff_t>(si));
    log_call(name.c_str(), a, lr, "-> void; destroyed host VkSwapchainKHR=" + fmt_hex(sw) + " [bridge]");
    return 0;
}

static u64 h_vk_allocate_memory(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pinfo = a[1], palloc = a[2], pmem = a[3];
    if (!dev || !pinfo || !pmem) {
        log_call(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pAllocateInfo/pMemory]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GMemoryAllocateInfo gi{};
    if (!g_read(pinfo, gi)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkMemoryAllocateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (palloc) {
        vkb_logf("VKBRIDGE", "vkAllocateMemory: guest pAllocator=0x%llx ignored",
                 static_cast<unsigned long long>(palloc));
    }
    std::vector<std::string> pnext = walk_guest_pnext(gi.pNext);
    if (!pnext.empty()) {
        vkb_logf("VKBRIDGE", "vkAllocateMemory: guest pNext chain dropped: %s", fmt_str_vec(pnext).c_str());
    }
    VkMemoryAllocateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    hi.pNext = nullptr;
    hi.allocationSize = gi.allocationSize;
    hi.memoryTypeIndex = gi.memoryTypeIndex;

    VkDeviceMemory mem = 0;
    i32 res = g_state.vk.AllocateMemory(dev, &hi, nullptr, &mem);
    if (res == VK_SUCCESS && mem) {
        if (!g_write_u64(pmem, mem)) {
            vkb_logf("VKBRIDGE", "ERROR could not write VkDeviceMemory to guest pMemory=0x%llx",
                     static_cast<unsigned long long>(pmem));
        }
        MemoryRecord rec;
        rec.device = dev;
        rec.handle = mem;
        rec.size = gi.allocationSize;
        rec.type_index = gi.memoryTypeIndex;
        g_state.allocations.push_back(rec);
        g_state.allocations_created_total++;
        g_state.allocation_bytes_total += gi.allocationSize;
    }
    log_call(name.c_str(), a, lr,
             "-> " + res_name(res) + "; host VkDeviceMemory=" + fmt_hex(mem) +
             " allocationSize=" + std::to_string(gi.allocationSize) + " bytes memoryTypeIndex=" +
             std::to_string(gi.memoryTypeIndex) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_free_memory(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkDeviceMemory mem = a[1];
    const u64 palloc = a[2];
    if (!dev || !mem) {
        log_call(name.c_str(), a, lr, "-> void [NULL VkDevice or VkDeviceMemory; host call skipped]");
        return 0;
    }
    size_t mi = allocation_index(mem);
    if (!known_device(dev) || mi == static_cast<size_t>(-1) || g_state.allocations[mi].device != dev) {
        log_call(name.c_str(), a, lr, "-> void [unknown device/memory handle pair; host call skipped]");
        return 0;
    }
    if (palloc) {
        vkb_logf("VKBRIDGE", "vkFreeMemory: guest pAllocator=0x%llx ignored",
                 static_cast<unsigned long long>(palloc));
    }
    MemoryRecord rec = g_state.allocations[mi];
    u64 synced = 0;
    if (rec.host_mapped && rec.guest_mapped && rec.host_base && rec.map_size) {
        u8* dst = static_cast<u8*>(rec.host_base) + rec.map_offset;
        if (guest_read_chunked(rec.guest_addr, dst, rec.map_size)) synced = rec.map_size;
        else vkb_logf("VKBRIDGE", "vkFreeMemory: WARNING could not sync guest mirror for memory=0x%llx",
                      static_cast<unsigned long long>(mem));
    }
    if (rec.host_mapped) {
        g_state.vk.UnmapMemory(dev, mem);
        rec.host_mapped = false;
    }
    if (rec.guest_addr) release_mirror(rec.guest_addr, rec.mirror_size);
    g_state.vk.FreeMemory(dev, mem, nullptr);
    g_state.allocations.erase(g_state.allocations.begin() + static_cast<std::ptrdiff_t>(mi));
    g_state.allocations_freed_total++;
    log_call(name.c_str(), a, lr,
             "-> void; freed host VkDeviceMemory=" + fmt_hex(mem) + " size=" + std::to_string(rec.size) +
             " bytes" + (synced ? " (guest mirror synced " + std::to_string(synced) + " bytes before free)" : "") +
             " [bridge]");
    return 0;
}

static u64 h_vk_map_memory(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkDeviceMemory mem = a[1];
    const u64 offset = a[2], req_size = a[3];
    const u32 flags = static_cast<u32>(a[4]);
    const u64 ppdata = a[5];
    if (!dev || !mem || !ppdata) {
        log_call(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/VkDeviceMemory/ppData]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    size_t mi = allocation_index(mem);
    if (!known_device(dev) || mi == static_cast<size_t>(-1) || g_state.allocations[mi].device != dev) {
        log_call(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown device/memory handle pair]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    MemoryRecord& rec = g_state.allocations[mi];
    if (rec.guest_mapped) {
        log_call(name.c_str(), a, lr,
                 "-> VK_ERROR_MEMORY_MAP_FAILED(-5) [VkDeviceMemory is already mapped]");
        return ret_i32(VK_ERROR_MEMORY_MAP_FAILED);
    }
    u64 eff = 0;
    if (req_size == VK_WHOLE_SIZE) {
        if (offset >= rec.size) {
            log_call(name.c_str(), a, lr,
                     "-> VK_ERROR_MEMORY_MAP_FAILED(-5) [offset beyond allocation; offset=" +
                     std::to_string(offset) + " size=" + std::to_string(rec.size) + "]");
            return ret_i32(VK_ERROR_MEMORY_MAP_FAILED);
        }
        eff = rec.size - offset;
    } else {
        if (offset > rec.size || req_size == 0 || req_size > rec.size - offset) {
            log_call(name.c_str(), a, lr,
                     "-> VK_ERROR_MEMORY_MAP_FAILED(-5) [range out of allocation; offset=" +
                     std::to_string(offset) + " size=" + std::to_string(req_size) +
                     " allocationSize=" + std::to_string(rec.size) + "]");
            return ret_i32(VK_ERROR_MEMORY_MAP_FAILED);
        }
        eff = req_size;
    }
    if (!g_guest_alloc_cb) {
        log_call(name.c_str(), a, lr,
                 "-> VK_ERROR_OUT_OF_HOST_MEMORY(-1) [no guest mirror allocator registered]");
        return ret_i32(VK_ERROR_OUT_OF_HOST_MEMORY);
    }
    bool newly_mapped = false;
    if (!rec.host_mapped) {
        void* host_ptr = nullptr;
        i32 mres = g_state.vk.MapMemory(dev, mem, 0, rec.size, flags, &host_ptr);
        if (mres != VK_SUCCESS || !host_ptr) {
            log_call(name.c_str(), a, lr,
                     "-> " + res_name(mres) + "; host vkMapMemory failed for memory=" + fmt_hex(mem) +
                     " size=" + std::to_string(rec.size) + " [bridge]");
            return ret_i32(mres);
        }
        rec.host_mapped = true;
        rec.host_base = host_ptr;
        rec.map_flags = flags;
        newly_mapped = true;
    }
    u64 block_size = 0;
    u64 mirror = acquire_mirror(eff, block_size);
    if (!mirror) {
        if (newly_mapped) {
            g_state.vk.UnmapMemory(dev, mem);
            rec.host_mapped = false;
            rec.host_base = nullptr;
        }
        log_call(name.c_str(), a, lr,
                 "-> VK_ERROR_OUT_OF_HOST_MEMORY(-1) [guest mirror allocation failed for " +
                 std::to_string(eff) + " bytes]");
        return ret_i32(VK_ERROR_OUT_OF_HOST_MEMORY);
    }
    const u8* hsrc = static_cast<const u8*>(rec.host_base) + offset;
    if (!guest_write_chunked(mirror, hsrc, eff)) {
        release_mirror(mirror, block_size);
        if (newly_mapped) {
            g_state.vk.UnmapMemory(dev, mem);
            rec.host_mapped = false;
            rec.host_base = nullptr;
        }
        log_call(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [could not copy host mapping into guest mirror]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!g_write_u64(ppdata, mirror)) {
        release_mirror(mirror, block_size);
        if (newly_mapped) {
            g_state.vk.UnmapMemory(dev, mem);
            rec.host_mapped = false;
            rec.host_base = nullptr;
        }
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unwritable ppData]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    rec.guest_mapped = true;
    rec.guest_addr = mirror;
    rec.mirror_size = block_size;
    rec.map_offset = offset;
    rec.map_size = eff;
    g_state.map_calls_total++;
    g_state.map_bytes_total += eff;
    log_call(name.c_str(), a, lr,
             "-> VK_SUCCESS; memory=" + fmt_hex(mem) + " offset=" + std::to_string(offset) +
             " size=" + std::to_string(eff) + " flags=0x" + fmt_hex(flags).substr(2) +
             "; host mapping=" + fmt_hex(static_cast<u64>(reinterpret_cast<uintptr_t>(rec.host_base))) +
             " (not exposed); guest mirror=" + fmt_hex(mirror) + " (Unicorn-addressable, copied host->guest) [bridge]");
    return ret_i32(VK_SUCCESS);
}

static u64 h_vk_unmap_memory(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkDeviceMemory mem = a[1];
    if (!dev || !mem) {
        log_call(name.c_str(), a, lr, "-> void [NULL VkDevice or VkDeviceMemory; host call skipped]");
        return 0;
    }
    size_t mi = allocation_index(mem);
    if (!known_device(dev) || mi == static_cast<size_t>(-1) || g_state.allocations[mi].device != dev) {
        log_call(name.c_str(), a, lr, "-> void [unknown device/memory handle pair; host call skipped]");
        return 0;
    }
    MemoryRecord& rec = g_state.allocations[mi];
    if (!rec.host_mapped) {
        log_call(name.c_str(), a, lr, "-> void [VkDeviceMemory is not mapped; host call skipped]");
        return 0;
    }
    u64 synced = 0;
    if (rec.guest_mapped && rec.host_base && rec.map_size) {
        u8* dst = static_cast<u8*>(rec.host_base) + rec.map_offset;
        if (guest_read_chunked(rec.guest_addr, dst, rec.map_size)) synced = rec.map_size;
        else vkb_logf("VKBRIDGE", "vkUnmapMemory: WARNING could not copy guest mirror 0x%llx to host mapping",
                      static_cast<unsigned long long>(rec.guest_addr));
    }
    u64 mirror = rec.guest_addr;
    g_state.vk.UnmapMemory(dev, mem);
    if (mirror) release_mirror(mirror, rec.mirror_size);
    rec.host_mapped = false;
    rec.host_base = nullptr;
    rec.guest_mapped = false;
    rec.guest_addr = 0;
    rec.mirror_size = 0;
    rec.map_offset = 0;
    rec.map_size = 0;
    g_state.unmap_calls_total++;
    log_call(name.c_str(), a, lr,
             "-> void; unmapped memory=" + fmt_hex(mem) + ", synced " + std::to_string(synced) +
             " bytes guest->host from mirror " + fmt_hex(mirror) + " [bridge]");
    return 0;
}

struct RangeSync { u64 guest; u8* host; u64 size; };

static i32 collect_mapped_ranges(VkDevice dev, u32 count, u64 pranges,
                                 std::vector<VkMappedMemoryRange>& host,
                                 std::vector<RangeSync>& syncs, std::string& err) {
    if (count > 1024) { err = "memoryRangeCount too large"; return VK_ERROR_INITIALIZATION_FAILED; }
    if (count > 0 && !pranges) { err = "pMemoryRanges is NULL"; return VK_ERROR_INITIALIZATION_FAILED; }
    for (u32 i = 0; i < count; ++i) {
        GMappedMemoryRange gm{};
        if (!g_read(pranges + static_cast<u64>(i) * sizeof(GMappedMemoryRange), gm)) {
            err = "unreadable VkMappedMemoryRange[" + std::to_string(i) + "]";
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        size_t mi = allocation_index(gm.memory);
        if (mi == static_cast<size_t>(-1) || g_state.allocations[mi].device != dev) {
            err = "unknown memory handle at range[" + std::to_string(i) + "]";
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        MemoryRecord& rec = g_state.allocations[mi];
        if (!rec.guest_mapped || !rec.host_mapped || !rec.host_base) {
            err = "range[" + std::to_string(i) + "] refers to unmapped memory";
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        u64 eff = 0;
        if (gm.size == VK_WHOLE_SIZE) {
            if (gm.offset >= rec.size) {
                err = "range[" + std::to_string(i) + "] offset beyond allocation";
                return VK_ERROR_MEMORY_MAP_FAILED;
            }
            eff = rec.size - gm.offset;
        } else {
            if (gm.offset > rec.size || gm.size == 0 || gm.size > rec.size - gm.offset) {
                err = "range[" + std::to_string(i) + "] outside allocation";
                return VK_ERROR_MEMORY_MAP_FAILED;
            }
            eff = gm.size;
        }
        if (gm.offset < rec.map_offset) {
            err = "range[" + std::to_string(i) + "] below mapped offset";
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        u64 rel = gm.offset - rec.map_offset;
        if (rel > rec.map_size || eff > rec.map_size - rel) {
            err = "range[" + std::to_string(i) + "] outside mapped window";
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        VkMappedMemoryRange hr{};
        hr.sType = gm.sType ? gm.sType : VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        hr.pNext = nullptr;
        hr.memory = gm.memory;
        hr.offset = gm.offset;
        hr.size = eff;
        host.push_back(hr);
        syncs.push_back({rec.guest_addr + rel, static_cast<u8*>(rec.host_base) + gm.offset, eff});
    }
    return VK_SUCCESS;
}

static std::string fmt_ranges(const std::vector<VkMappedMemoryRange>& ranges) {
    std::string s = "[";
    for (size_t i = 0; i < ranges.size(); ++i) {
        if (i) s += ", ";
        s += "{memory=" + fmt_hex(ranges[i].memory) + " offset=" + std::to_string(ranges[i].offset) +
             " size=" + std::to_string(ranges[i].size) + "}";
    }
    s += "]";
    return s;
}

static u64 h_vk_flush_mapped_ranges(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u32 count = static_cast<u32>(a[1]);
    const u64 pranges = a[2];
    if (!known_device(dev)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<VkMappedMemoryRange> host;
    std::vector<RangeSync> syncs;
    std::string err;
    i32 vres = collect_mapped_ranges(dev, count, pranges, host, syncs, err);
    if (vres != VK_SUCCESS) {
        log_call(name.c_str(), a, lr, "-> " + res_name(vres) + " [" + err + "]");
        return ret_i32(vres);
    }
    u64 bytes = 0;
    for (const RangeSync& s : syncs) {
        if (!guest_read_chunked(s.guest, s.host, s.size)) {
            log_call(name.c_str(), a, lr,
                     "-> VK_ERROR_INITIALIZATION_FAILED(-3) [could not copy guest mirror range to host mapping]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        bytes += s.size;
    }
    i32 res = VK_SUCCESS;
    if (!host.empty()) {
        res = g_state.vk.FlushMappedMemoryRanges(dev, static_cast<u32>(host.size()), host.data());
    }
    g_state.flushes_total++;
    g_state.flushed_bytes_total += bytes;
    log_call(name.c_str(), a, lr,
             "-> " + res_name(res) + "; flushed " + std::to_string(count) + " range(s), copied " +
             std::to_string(bytes) + " bytes guest mirror->host mapping, ranges=" + fmt_ranges(host) +
             " [host vkFlushMappedMemoryRanges called; host pointers not exposed] [bridge]");
    return ret_i32(res);
}

static u64 h_vk_invalidate_mapped_ranges(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u32 count = static_cast<u32>(a[1]);
    const u64 pranges = a[2];
    if (!known_device(dev)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<VkMappedMemoryRange> host;
    std::vector<RangeSync> syncs;
    std::string err;
    i32 vres = collect_mapped_ranges(dev, count, pranges, host, syncs, err);
    if (vres != VK_SUCCESS) {
        log_call(name.c_str(), a, lr, "-> " + res_name(vres) + " [" + err + "]");
        return ret_i32(vres);
    }
    i32 res = VK_SUCCESS;
    if (!host.empty()) {
        res = g_state.vk.InvalidateMappedMemoryRanges(dev, static_cast<u32>(host.size()), host.data());
    }
    if (res != VK_SUCCESS) {
        log_call(name.c_str(), a, lr,
                 "-> " + res_name(res) + "; host invalidate failed, ranges=" + fmt_ranges(host) + " [bridge]");
        return ret_i32(res);
    }
    u64 bytes = 0;
    for (const RangeSync& s : syncs) {
        if (!guest_write_chunked(s.guest, s.host, s.size)) {
            log_call(name.c_str(), a, lr,
                     "-> VK_ERROR_INITIALIZATION_FAILED(-3) [could not copy host mapping range to guest mirror]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        bytes += s.size;
    }
    g_state.invalidations_total++;
    g_state.invalidated_bytes_total += bytes;
    log_call(name.c_str(), a, lr,
             "-> VK_SUCCESS; invalidated " + std::to_string(count) + " range(s), copied " +
             std::to_string(bytes) + " bytes host mapping->guest mirror, ranges=" + fmt_ranges(host) +
             " [host vkInvalidateMappedMemoryRanges called] [bridge]");
    return ret_i32(VK_SUCCESS);
}

static u64 h_vk_get_device_fault_info_ext(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcounts = a[1], pinfo = a[2];
    if (!known_device(dev)) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!pcounts) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL pFaultCounts]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<u8> cbuf(sizeof(VkDeviceFaultCountsEXT), 0);
    if (!g_read_bytes(pcounts, cbuf.data(), cbuf.size())) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pFaultCounts]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    memset(cbuf.data() + 16, 0, cbuf.size() - 16);
    if (!g_write_bytes(pcounts, cbuf.data(), cbuf.size())) {
        log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unwritable pFaultCounts]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    bool wrote_info = false;
    if (pinfo) {
        std::vector<u8> ibuf(sizeof(VkDeviceFaultInfoEXT), 0);
        if (!g_read_bytes(pinfo, ibuf.data(), ibuf.size())) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pFaultInfo]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        memset(ibuf.data() + 16, 0, ibuf.size() - 16);
        if (!g_write_bytes(pinfo, ibuf.data(), ibuf.size())) {
            log_call(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unwritable pFaultInfo]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        wrote_info = true;
    }
    g_state.fault_info_calls_total++;
    log_call(name.c_str(), a, lr,
             "-> VK_SUCCESS; clean stub: addressInfoCount=0 vendorInfoCount=0 vendorBinarySize=0" +
             std::string(wrote_info ? "; pFaultInfo zeroed (description empty, no address/vendor/binary records)" : "") +
             " [bridge]");
    return ret_i32(VK_SUCCESS);
}

static bool valid_vk_command_name(const std::string& s) {
    if (s.size() < 3 || s.size() > 255) return false;
    if (s[0] != 'v' || s[1] != 'k') return false;
    for (unsigned char c : s) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_')) return false;
    }
    return true;
}

static u64 proc_addr_common(const std::string& name, const u64* a, u64 lr, bool is_device) {
    const u64 handle = a[0], pname = a[1];
    std::string tail;
    u64 ret = 0;
    if (is_device && !known_device(handle)) {
        tail = "-> NULL (unknown VkDevice handle) [bridge]";
    } else if (!is_device && handle != 0 && handle != g_state.instance) {
        tail = "-> NULL (unknown VkInstance handle) [bridge]";
    } else if (!pname) {
        tail = "-> NULL (pName is NULL) [bridge]";
    } else {
        std::string fname;
        if (!g_cstr(pname, fname, 255)) {
            tail = "-> NULL (unreadable pName) [bridge]";
        } else if (!valid_vk_command_name(fname)) {
            tail = "-> NULL (pName='" + fname + "' is not a vk* command name) [bridge]";
        } else {
            if (g_state.proc_query_counts[fname]++ == 0) g_state.proc_query_order.push_back(fname);
            bool cached = true;
            auto it = g_state.fake_proc_map.find(fname);
            if (it != g_state.fake_proc_map.end()) {
                ret = it->second;
            } else {
                cached = false;
                if (g_trampoline_cb) ret = g_trampoline_cb(fname.c_str());
                if (ret) {
                    g_state.fake_proc_map[fname] = ret;
                    g_state.fake_proc_order.push_back(fname);
                }
            }
            if (!ret) {
                tail = "-> NULL (synthetic guest trampoline allocation failed for '" + fname + "') [bridge]";
            } else {
                bool impl = handled_names().count(fname) != 0;
                tail = "-> synthetic guest trampoline " + fmt_hex(ret) + " for '" + fname +
                       "' (guest-space only; cached=" + (cached ? "yes" : "no") +
                       "; dispatched through vk_bridge; implemented=" + (impl ? "yes" : "no") + ") [bridge]";
            }
        }
    }
    if (name == "vkGetDeviceProcAddr") {
        log_call(name.c_str(), a, lr, tail);
    } else {
        log_call(name.c_str(), a, lr, tail);
    }
    return ret;
}

static u64 h_vk_get_device_proc_addr(const std::string& name, const u64* a, u64 lr) {
    return proc_addr_common(name, a, lr, true);
}

static u64 h_vk_get_instance_proc_addr(const std::string& name, const u64* a, u64 lr) {
    return proc_addr_common(name, a, lr, false);
}

static u64 dispatch_impl(const std::string& name, const u64* a, u64 lr) {
    struct Entry { const char* name; u64 (*fn)(const std::string&, const u64*, u64); };
    static const Entry table[] = {
        {"vkEnumerateInstanceVersion", h_vk_enumerate_instance_version},
        {"vkEnumerateInstanceExtensionProperties", h_vk_enumerate_instance_extensions},
        {"vkCreateInstance", h_vk_create_instance},
        {"vkCreateAndroidSurfaceKHR", h_vk_create_android_surface},
        {"vkEnumeratePhysicalDevices", h_vk_enumerate_physical_devices},
        {"vkGetPhysicalDeviceProperties", h_vk_get_physical_device_properties},
        {"vkGetPhysicalDeviceFeatures", h_vk_get_physical_device_features},
        {"vkGetPhysicalDeviceQueueFamilyProperties", h_vk_get_physical_device_queue_family_properties},
        {"vkEnumerateDeviceExtensionProperties", h_vk_enumerate_device_extensions},
        {"vkGetPhysicalDeviceSurfaceSupportKHR", h_vk_get_surface_support},
        {"vkGetPhysicalDeviceSurfaceCapabilitiesKHR", h_vk_get_surface_capabilities},
        {"vkGetPhysicalDeviceSurfaceFormatsKHR", h_vk_get_surface_formats},
        {"vkGetPhysicalDeviceSurfacePresentModesKHR", h_vk_get_surface_present_modes},
        {"vkCreateDevice", h_vk_create_device},
        {"vkGetDeviceQueue", h_vk_get_device_queue},
        {"vkGetDeviceProcAddr", h_vk_get_device_proc_addr},
        {"vkGetInstanceProcAddr", h_vk_get_instance_proc_addr},
        {"vkGetPhysicalDeviceFormatProperties", h_vk_get_physical_device_format_properties},
        {"vkGetPhysicalDeviceMemoryProperties", h_vk_get_physical_device_memory_properties},
        {"vkCreateSwapchainKHR", h_vk_create_swapchain},
        {"vkGetSwapchainImagesKHR", h_vk_get_swapchain_images},
        {"vkDestroySwapchainKHR", h_vk_destroy_swapchain},
        {"vkAllocateMemory", h_vk_allocate_memory},
        {"vkFreeMemory", h_vk_free_memory},
        {"vkMapMemory", h_vk_map_memory},
        {"vkUnmapMemory", h_vk_unmap_memory},
        {"vkFlushMappedMemoryRanges", h_vk_flush_mapped_ranges},
        {"vkInvalidateMappedMemoryRanges", h_vk_invalidate_mapped_ranges},
        {"vkGetDeviceFaultInfoEXT", h_vk_get_device_fault_info_ext},
    };
    for (const Entry& e : table) {
        if (name == e.name) return e.fn(name, a, lr);
    }
    return handle_unknown(name, a, lr);
}

// ---------------------------------------------------------------------------
// Exported C API
// ---------------------------------------------------------------------------
extern "C" __declspec(dllexport) void vkb_set_log_callback(vkb_log_cb cb) {
    g_log_cb = cb;
}

extern "C" __declspec(dllexport) void vkb_set_trampoline_allocator(vkb_trampoline_cb cb) {
    g_trampoline_cb = cb;
}

extern "C" __declspec(dllexport) void vkb_set_guest_allocator(vkb_guest_alloc_cb cb) {
    g_guest_alloc_cb = cb;
}

extern "C" __declspec(dllexport) void vkb_set_memory_callbacks(vkb_mem_read_cb read_cb,
                                                               vkb_mem_write_cb write_cb,
                                                               void* ctx) {
    g_state.read_cb = read_cb;
    g_state.write_cb = write_cb;
    g_state.mem_ctx = ctx;
}

extern "C" __declspec(dllexport) void vkb_add_guest_region(u64 base, u64 size) {
    if (!base || !size) return;
    for (const GuestRegion& r : g_state.regions) {
        if (r.base == base && r.size == size) return;
    }
    g_state.regions.push_back({base, size});
}

extern "C" __declspec(dllexport) void vkb_shutdown(void);

extern "C" __declspec(dllexport) int vkb_init(u32 width, u32 height) {
    if (g_state.initialized) {
        vkb_logf("VKBRIDGE", "vkb_init called while already initialized; shutting down previous state");
        vkb_shutdown();
    }
    if (!load_host_vulkan()) {
        return 0;
    }
    if (!create_test_window(width, height)) {
        if (g_state.vk.mod) {
            FreeLibrary(g_state.vk.mod);
            g_state.vk = HostVk{};
        }
        return 0;
    }
    g_state.initialized = true;
    if (g_state.g_mem && g_state.g_size) {
        vkb_logf("VKBRIDGE", "native vk_bridge.dll initialised (backend=native; hidden window ready, guest memory range [0x%llx, 0x%llx))",
                 static_cast<unsigned long long>(g_state.g_base),
                 static_cast<unsigned long long>(g_state.g_base + g_state.g_size));
    } else {
        vkb_logf("VKBRIDGE", "native vk_bridge.dll initialised (backend=native; hidden window ready, guest memory via callbacks, regions=%zu)",
                 g_state.regions.size());
    }
    return 1;
}

extern "C" __declspec(dllexport) void vkb_shutdown(void) {
    if (!g_state.initialized && !g_state.vk.mod && !g_state.hwnd) return;

    bool had_instance = g_state.instance != 0;
    bool had_window = g_state.hwnd != nullptr;
    size_t surfaces_created = g_state.surfaces.size();
    size_t devices_created = g_state.devices.size();
    size_t trampolines_created = g_state.fake_proc_map.size();

    std::vector<std::pair<std::string, u64>> counts(g_state.call_counts.begin(), g_state.call_counts.end());
    std::sort(counts.begin(), counts.end(), [](const auto& x, const auto& y) {
        if (x.second != y.second) return x.second > y.second;
        return x.first < y.first;
    });
    u64 total_calls = 0;
    std::string calls_str;
    for (size_t i = 0; i < counts.size(); ++i) {
        total_calls += counts[i].second;
        if (i) calls_str += ", ";
        calls_str += counts[i].first + " x" + std::to_string(counts[i].second);
    }
    std::vector<std::string> unknown_sorted(g_state.unknown_names.begin(), g_state.unknown_names.end());
    std::string proc_str;
    for (const std::string& n : g_state.proc_query_order) {
        if (!proc_str.empty()) proc_str += ", ";
        proc_str += n + " x" + std::to_string(g_state.proc_query_counts[n]);
    }
    std::string tramp_str = fmt_str_vec(g_state.fake_proc_order);

    if (g_state.vk.DestroyDevice) {
        for (u64 d : g_state.devices) {
            try { g_state.vk.DestroyDevice(d, nullptr); } catch (...) {}
        }
    }
    if (g_state.vk.DestroySurfaceKHR) {
        for (const auto& s : g_state.surfaces) {
            try { g_state.vk.DestroySurfaceKHR(s.first, s.second, nullptr); } catch (...) {}
        }
    }
    if (g_state.vk.DestroyInstance && g_state.instance) {
        try { g_state.vk.DestroyInstance(g_state.instance, nullptr); } catch (...) {}
    }
    destroy_test_window();
    if (g_state.vk.mod) {
        FreeLibrary(g_state.vk.mod);
    }
    g_state.vk = HostVk{};
    g_state.initialized = false;

    vkb_logf("VKBRIDGE",
             "SUMMARY: %llu vk* calls through the bridge over %zu distinct functions: %s (backend=native vk_bridge.dll)",
             static_cast<unsigned long long>(total_calls), counts.size(),
             calls_str.empty() ? "(none)" : calls_str.c_str());
    vkb_logf("VKBRIDGE",
             "SUMMARY: host VkInstance=%s; hidden Win32 window=%s; Win32 surfaces created=%zu; "
             "host VkDevice=%s (%zu); synthetic proc trampolines=%zu %s; unimplemented vk* functions hit (%zu): %s",
             had_instance ? "created" : "not created", had_window ? "created" : "not created",
             surfaces_created, devices_created ? "created" : "not created", devices_created,
             trampolines_created, tramp_str.c_str(), unknown_sorted.size(),
             fmt_str_vec(unknown_sorted).c_str());
    if (!proc_str.empty()) {
        vkb_logf("VKBRIDGE", "SUMMARY: proc address query names: %s", proc_str.c_str());
    }

    g_state.instance = 0;
    g_state.physical_devices.clear();
    g_state.surfaces.clear();
    g_state.devices.clear();
    g_state.call_counts.clear();
    g_state.unknown_hits.clear();
    g_state.unknown_names.clear();
    g_state.ext_highlight_phys.clear();
    g_state.fake_proc_map.clear();
    g_state.fake_proc_order.clear();
    g_state.proc_query_counts.clear();
    g_state.proc_query_order.clear();
    g_state.host_device_ext_cache_ready.clear();
    g_state.host_layers.clear();
    g_state.host_instance_exts.clear();
    g_state.host_instance_ext_entries.clear();
    g_state.regions.clear();
    g_state.g_mem = nullptr;
    g_state.g_base = 0;
    g_state.g_size = 0;
    g_log_throttle.clear();
}

extern "C" __declspec(dllexport) int vkb_dispatch(const char* name, const u64 args[8], u64 lr,
                                                   void* guest_mem, u64 guest_base, u64 guest_size,
                                                   u64* out_ret) {
    if (!out_ret) return -1;
    *out_ret = ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    if (!name) return -1;
    if (!g_state.initialized) {
        vkb_logf("VKBRIDGE", "ERROR vkb_dispatch(%s) called before vkb_init", name);
        return -1;
    }
    u64 a[8] = {0};
    if (args) memcpy(a, args, sizeof(a));
    g_state.g_mem = static_cast<u8*>(guest_mem);
    g_state.g_base = guest_base;
    g_state.g_size = guest_size;
    g_state.call_counts[name]++;
    u64 ret = ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    try {
        ret = dispatch_impl(name, a, lr);
    } catch (...) {
        vkb_logf("VKBRIDGE", "ERROR while handling %s: unknown C++ exception", name);
        ret = ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    *out_ret = ret;
    return 0;
}
