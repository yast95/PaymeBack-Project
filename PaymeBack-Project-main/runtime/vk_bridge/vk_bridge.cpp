// Native Vulkan bridge helper for the opt-in aarch64 runtime prototype.
// Loaded only from runtime/vk_bridge.py when --enable-vk-bridge is active.
// All host Vulkan entry points are resolved dynamically from vulkan-1.dll.
// Build: runtime/vk_bridge/build.bat (x64). No game or system files are touched.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <set>
#include <string>
#include <vector>

// Vendored ASTC LDR decoder (Apache-2.0, see astc/NOTICE.md and astc/LICENSE).
// Only used when the bridge substitutes an ASTC guest image with an RGBA8 host
// image on GPUs without ASTC support.
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include "astc/astc_decomp.cpp"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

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
static constexpr i32 VK_NOT_READY = 1;
static constexpr i32 VK_INCOMPLETE = 5;
static constexpr i32 VK_ERROR_OUT_OF_HOST_MEMORY = -1;
static constexpr i32 VK_ERROR_OUT_OF_DEVICE_MEMORY = -2;
static constexpr i32 VK_ERROR_INITIALIZATION_FAILED = -3;
static constexpr i32 VK_ERROR_DEVICE_LOST = -4;
static constexpr i32 VK_ERROR_MEMORY_MAP_FAILED = -5;
static constexpr i32 VK_ERROR_EXTENSION_NOT_PRESENT = -7;
static constexpr i32 VK_ERROR_FORMAT_NOT_SUPPORTED = -11;
static constexpr u64 VK_WHOLE_SIZE = 0xFFFFFFFFFFFFFFFFull;

// Host-side substitute formats used when the guest creates ASTC LDR images on
// a GPU without ASTC support (GTX 1650 here). Guest-visible handles keep the
// original ASTC format; images/views are created as RGBA8 and block data is
// decoded on vkCmdCopyBufferToImage.
static constexpr i32 VK_FORMAT_R8G8B8A8_UNORM = 37;
static constexpr i32 VK_FORMAT_R8G8B8A8_SRGB = 43;
static constexpr i32 VK_FORMAT_ASTC_4X4_UNORM_BLOCK = 157;
static constexpr i32 VK_FORMAT_ASTC_12X12_SRGB_BLOCK = 184;
static constexpr u32 VK_IMAGE_USAGE_TRANSFER_SRC_BIT = 0x1;
static constexpr u32 VK_BUFFER_USAGE_TRANSFER_DST_BIT = 0x2;
static constexpr u32 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 0x1;
static constexpr u32 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x2;
static constexpr u32 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x4;
static constexpr u32 VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT = 0x2;
static constexpr u32 VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT = 0x1;
static constexpr u32 VK_PIPELINE_STAGE_TRANSFER_BIT = 0x1000;
static constexpr u32 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT = 0x10000;
static constexpr u32 VK_ACCESS_TRANSFER_READ_BIT = 0x800;
static constexpr u32 VK_ACCESS_MEMORY_WRITE_BIT = 0x10000;

static constexpr u32 VK_STRUCTURE_TYPE_APPLICATION_INFO = 0;
static constexpr u32 VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1;
static constexpr u32 VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO = 2;
static constexpr u32 VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO = 3;
static constexpr u32 VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO = 5;
static constexpr u32 VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE = 6;
static constexpr u32 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 = 1000059000;
static constexpr u32 VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR = 1000008000;
static constexpr u32 VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR = 1000001000;
static constexpr u32 VK_STRUCTURE_TYPE_PRESENT_INFO_KHR = 1000001001;
static constexpr u32 VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR = 1000009000;
static constexpr u32 VK_STRUCTURE_TYPE_SUBMIT_INFO = 4;
static constexpr u32 VK_STRUCTURE_TYPE_FENCE_CREATE_INFO = 8;
static constexpr u32 VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO = 9;
static constexpr u32 VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO = 11;
static constexpr u32 VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO = 12;
static constexpr u32 VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO = 14;
static constexpr u32 VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO = 15;
static constexpr u32 VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO = 16;
static constexpr u32 VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO = 17;
static constexpr u32 VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO = 18;
static constexpr u32 VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO = 19;
static constexpr u32 VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO = 20;
static constexpr u32 VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO = 21;
static constexpr u32 VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO = 22;
static constexpr u32 VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO = 23;
static constexpr u32 VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO = 24;
static constexpr u32 VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO = 25;
static constexpr u32 VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO = 26;
static constexpr u32 VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO = 27;
static constexpr u32 VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO = 28;
static constexpr u32 VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO = 29;
static constexpr u32 VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO = 30;
static constexpr u32 VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO = 31;
static constexpr u32 VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO = 32;
static constexpr u32 VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO = 33;
static constexpr u32 VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO = 34;
static constexpr u32 VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET = 35;
static constexpr u32 VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET = 36;
static constexpr u32 VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO = 37;
static constexpr u32 VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO = 38;
static constexpr u32 VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO = 39;
static constexpr u32 VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO = 40;
static constexpr u32 VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO = 41;
static constexpr u32 VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO = 42;
static constexpr u32 VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO = 43;
static constexpr u32 VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER = 44;
static constexpr u32 VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER = 45;
static constexpr u32 VK_STRUCTURE_TYPE_MEMORY_BARRIER = 46;

static const char* const VALIDATION_LAYER = "VK_LAYER_KHRONOS_validation";

typedef u64 VkInstance;
typedef u64 VkPhysicalDevice;
typedef u64 VkDevice;
typedef u64 VkSurfaceKHR;
typedef u64 VkQueue;
typedef u64 VkSwapchainKHR;
typedef u64 VkDeviceMemory;
typedef u64 VkImage;
typedef u64 VkCommandPool;
typedef u64 VkCommandBuffer;
typedef u64 VkSemaphore;
typedef u64 VkFence;
typedef u64 VkShaderModule;
typedef u64 VkDescriptorSetLayout;
typedef u64 VkPipelineLayout;
typedef u64 VkRenderPass;
typedef u64 VkFramebuffer;
typedef u64 VkImageView;
typedef u64 VkSampler;
typedef u64 VkBuffer;
typedef u64 VkDescriptorPool;
typedef u64 VkDescriptorSet;
typedef u64 VkPipelineCache;
typedef u64 VkPipeline;
typedef u64 VkQueryPool;
typedef u64 VkBufferView;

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
static_assert(offsetof(VkPhysicalDeviceFeatures, textureCompressionASTC_LDR) == 0x54,
              "textureCompressionASTC_LDR offset");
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
// Additional Vulkan ABI structures for the command/pipeline/descriptor layer.
// Guest-memory views (G*) keep pointer fields as raw 64-bit guest addresses.
// ---------------------------------------------------------------------------
struct VkCommandPoolCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 queueFamilyIndex;
};
struct VkCommandBufferAllocateInfo {
    u32 sType; const void* pNext; VkCommandPool commandPool; i32 level; u32 commandBufferCount;
};
struct VkCommandBufferInheritanceInfo {
    u32 sType; const void* pNext; VkRenderPass renderPass; u32 subpass;
    VkFramebuffer framebuffer; BOOL32 occlusionQueryEnable; u32 queryFlags;
    u32 pipelineStatistics;
};
struct GCommandBufferInheritanceInfo {
    u32 sType; u32 pad0; u64 pNext; u64 renderPass; u32 subpass; u32 pad1;
    u64 framebuffer; BOOL32 occlusionQueryEnable; u32 queryFlags;
    u32 pipelineStatistics; u32 pad2;
};
struct VkCommandBufferBeginInfo {
    u32 sType; const void* pNext; u32 flags; const VkCommandBufferInheritanceInfo* pInheritanceInfo;
};
struct GCommandBufferBeginInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 pad1; u64 pInheritanceInfo;
};
struct VkSubmitInfo {
    u32 sType; const void* pNext; u32 waitSemaphoreCount;
    const VkSemaphore* pWaitSemaphores; const u32* pWaitDstStageMask;
    u32 commandBufferCount; const VkCommandBuffer* pCommandBuffers;
    u32 signalSemaphoreCount; const VkSemaphore* pSignalSemaphores;
};
struct GSubmitInfo {
    u32 sType; u32 pad0; u64 pNext; u32 waitSemaphoreCount; u32 pad1;
    u64 pWaitSemaphores; u64 pWaitDstStageMask; u32 commandBufferCount; u32 pad2;
    u64 pCommandBuffers; u32 signalSemaphoreCount; u32 pad3; u64 pSignalSemaphores;
};
struct VkPresentInfoKHR {
    u32 sType; const void* pNext; u32 waitSemaphoreCount;
    const VkSemaphore* pWaitSemaphores; u32 swapchainCount;
    const VkSwapchainKHR* pSwapchains; const u32* pImageIndices; i32* pResults;
};
struct GPresentInfoKHR {
    u32 sType; u32 pad0; u64 pNext; u32 waitSemaphoreCount; u32 pad1;
    u64 pWaitSemaphores; u32 swapchainCount; u32 pad2; u64 pSwapchains;
    u64 pImageIndices; u64 pResults;
};
struct VkFenceCreateInfo { u32 sType; const void* pNext; u32 flags; };
struct VkSemaphoreCreateInfo { u32 sType; const void* pNext; u32 flags; };
struct VkShaderModuleCreateInfo {
    u32 sType; const void* pNext; u32 flags; usz codeSize; const u32* pCode;
};
struct GShaderModuleCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 pad1; u64 codeSize; u64 pCode;
};
struct VkSpecializationMapEntry { u32 constantID; u32 offset; usz size; };
struct VkSpecializationInfo {
    u32 mapEntryCount; const VkSpecializationMapEntry* pMapEntries;
    usz dataSize; const void* pData;
};
struct GSpecializationInfo {
    u32 mapEntryCount; u32 pad0; u64 pMapEntries; usz dataSize; u64 pData;
};
struct VkDescriptorSetLayoutBinding {
    u32 binding; u32 descriptorType; u32 descriptorCount; u32 stageFlags;
    const VkSampler* pImmutableSamplers;
};
struct GDescriptorSetLayoutBinding {
    u32 binding; u32 descriptorType; u32 descriptorCount; u32 stageFlags; u64 pImmutableSamplers;
};
struct VkDescriptorSetLayoutCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 bindingCount;
    const VkDescriptorSetLayoutBinding* pBindings;
};
struct GDescriptorSetLayoutCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 bindingCount; u64 pBindings;
};
struct VkPushConstantRange { u32 stageFlags; u32 offset; u32 size; };
struct VkPipelineLayoutCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 setLayoutCount;
    const VkDescriptorSetLayout* pSetLayouts; u32 pushConstantRangeCount;
    const VkPushConstantRange* pPushConstantRanges;
};
struct GPipelineLayoutCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 setLayoutCount; u64 pSetLayouts;
    u32 pushConstantRangeCount; u32 pad1; u64 pPushConstantRanges;
};
struct VkAttachmentDescription {
    u32 flags; i32 format; u32 samples; u32 loadOp; u32 storeOp;
    u32 stencilLoadOp; u32 stencilStoreOp; u32 initialLayout; u32 finalLayout;
};
struct VkAttachmentReference { u32 attachment; u32 layout; };
struct VkSubpassDescription {
    u32 flags; u32 pipelineBindPoint; u32 inputAttachmentCount;
    const VkAttachmentReference* pInputAttachments; u32 colorAttachmentCount;
    const VkAttachmentReference* pColorAttachments;
    const VkAttachmentReference* pResolveAttachments;
    const VkAttachmentReference* pDepthStencilAttachment;
    u32 preserveAttachmentCount; const u32* pPreserveAttachments;
};
struct GSubpassDescription {
    u32 flags; u32 pipelineBindPoint; u32 inputAttachmentCount; u32 pad0;
    u64 pInputAttachments; u32 colorAttachmentCount; u32 pad1; u64 pColorAttachments;
    u64 pResolveAttachments; u64 pDepthStencilAttachment; u32 preserveAttachmentCount;
    u32 pad2; u64 pPreserveAttachments;
};
struct VkSubpassDependency {
    u32 srcSubpass, dstSubpass, srcStageMask, dstStageMask;
    u32 srcAccessMask, dstAccessMask, dependencyFlags;
};
struct VkRenderPassCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 attachmentCount;
    const VkAttachmentDescription* pAttachments; u32 subpassCount;
    const VkSubpassDescription* pSubpasses; u32 dependencyCount;
    const VkSubpassDependency* pDependencies;
};
struct GRenderPassCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 attachmentCount; u64 pAttachments;
    u32 subpassCount; u32 pad1; u64 pSubpasses; u32 dependencyCount; u32 pad2; u64 pDependencies;
};
struct VkFramebufferCreateInfo {
    u32 sType; const void* pNext; u32 flags; VkRenderPass renderPass;
    u32 attachmentCount; const VkImageView* pAttachments;
    u32 width, height, layers;
};
struct GFramebufferCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 pad1; u64 renderPass;
    u32 attachmentCount; u32 pad2; u64 pAttachments; u32 width; u32 height; u32 layers; u32 pad3;
};
struct VkImageCreateInfo {
    u32 sType; const void* pNext; u32 flags; i32 imageType; i32 format;
    VkExtent3D extent; u32 mipLevels, arrayLayers, samples; i32 tiling;
    u32 usage; i32 sharingMode; u32 queueFamilyIndexCount;
    const u32* pQueueFamilyIndices; i32 initialLayout;
};
struct GImageCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; i32 imageType; i32 format;
    VkExtent3D extent; u32 mipLevels; u32 arrayLayers; u32 samples; i32 tiling;
    u32 usage; i32 sharingMode; u32 queueFamilyIndexCount; u32 pad1;
    u64 pQueueFamilyIndices; i32 initialLayout; u32 pad2;
};
struct VkImageViewCreateInfo {
    u32 sType; const void* pNext; u32 flags; VkImage image; i32 viewType; i32 format;
    struct { i32 r, g, b, a; } components;
    struct { u32 aspectMask, baseMipLevel, levelCount, baseArrayLayer, layerCount; } subresourceRange;
};
struct GImageViewCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 pad1; u64 image;
    i32 viewType; i32 format; i32 componentR, componentG, componentB, componentA;
    u32 aspectMask, baseMipLevel, levelCount, baseArrayLayer, layerCount;
};
struct VkSamplerCreateInfo {
    u32 sType; const void* pNext; u32 flags; i32 magFilter, minFilter, mipmapMode;
    i32 addressModeU, addressModeV, addressModeW; f32 mipLodBias; BOOL32 anisotropyEnable;
    f32 maxAnisotropy; BOOL32 compareEnable; i32 compareOp; f32 minLod, maxLod;
    i32 borderColor; BOOL32 unnormalizedCoordinates;
};
struct VkBufferCreateInfo {
    u32 sType; const void* pNext; u32 flags; u64 size; u32 usage; i32 sharingMode;
    u32 queueFamilyIndexCount; const u32* pQueueFamilyIndices;
};
struct GBufferCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 pad1; u64 size; u32 usage;
    i32 sharingMode; u32 queueFamilyIndexCount; u32 pad2; u64 pQueueFamilyIndices;
};
struct VkMemoryRequirements { u64 size; u64 alignment; u32 memoryTypeBits; };
struct VkDescriptorPoolSize { u32 type; u32 descriptorCount; };
struct VkDescriptorPoolCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 maxSets; u32 poolSizeCount;
    const VkDescriptorPoolSize* pPoolSizes;
};
struct GDescriptorPoolCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 maxSets; u32 poolSizeCount; u32 pad1; u64 pPoolSizes;
};
struct VkDescriptorSetAllocateInfo {
    u32 sType; const void* pNext; VkDescriptorPool descriptorPool;
    u32 descriptorSetCount; const VkDescriptorSetLayout* pSetLayouts;
};
struct GDescriptorSetAllocateInfo {
    u32 sType; u32 pad0; u64 pNext; u64 descriptorPool; u32 descriptorSetCount; u32 pad1; u64 pSetLayouts;
};
struct VkDescriptorImageInfo { VkSampler sampler; VkImageView imageView; i32 imageLayout; };
struct VkDescriptorBufferInfo { VkBuffer buffer; u64 offset; u64 range; };
struct VkWriteDescriptorSet {
    u32 sType; const void* pNext; VkDescriptorSet dstSet; u32 dstBinding; u32 dstArrayElement;
    u32 descriptorCount; u32 descriptorType; const VkDescriptorImageInfo* pImageInfo;
    const VkDescriptorBufferInfo* pBufferInfo; const VkBufferView* pTexelBufferView;
};
struct GWriteDescriptorSet {
    u32 sType; u32 pad0; u64 pNext; u64 dstSet; u32 dstBinding; u32 dstArrayElement;
    u32 descriptorCount; u32 descriptorType; u64 pImageInfo; u64 pBufferInfo; u64 pTexelBufferView;
};
struct VkCopyDescriptorSet {
    u32 sType; const void* pNext; VkDescriptorSet srcSet; u32 srcBinding; u32 srcArrayElement;
    VkDescriptorSet dstSet; u32 dstBinding; u32 dstArrayElement; u32 descriptorCount;
};
struct GCopyDescriptorSet {
    u32 sType; u32 pad0; u64 pNext; u64 srcSet; u32 srcBinding; u32 srcArrayElement;
    u64 dstSet; u32 dstBinding; u32 dstArrayElement; u32 descriptorCount; u32 pad1;
};
struct VkPipelineCacheCreateInfo {
    u32 sType; const void* pNext; u32 flags; usz initialDataSize; const void* pInitialData;
};
struct GPipelineCacheCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 pad1; usz initialDataSize; u64 pInitialData;
};
struct VkShaderStageCreateInfo {
    u32 sType; const void* pNext; u32 flags; i32 stage; VkShaderModule module;
    const char* pName; const VkSpecializationInfo* pSpecializationInfo;
};
struct GShaderStageCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 stage; u64 module; u64 pName; u64 pSpecializationInfo;
};
struct VkVertexInputBindingDescription { u32 binding; u32 stride; i32 inputRate; };
struct VkVertexInputAttributeDescription { u32 location; u32 binding; i32 format; u32 offset; };
struct VkPipelineVertexInputStateCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 vertexBindingDescriptionCount;
    const VkVertexInputBindingDescription* pVertexBindingDescriptions;
    u32 vertexAttributeDescriptionCount;
    const VkVertexInputAttributeDescription* pVertexAttributeDescriptions;
};
struct GVertexInputStateCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 vertexBindingDescriptionCount;
    u64 pVertexBindingDescriptions; u32 vertexAttributeDescriptionCount; u32 pad1;
    u64 pVertexAttributeDescriptions;
};
struct VkPipelineInputAssemblyStateCreateInfo {
    u32 sType; const void* pNext; u32 flags; i32 topology; BOOL32 primitiveRestartEnable;
};
struct VkPipelineTessellationStateCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 patchControlPoints;
};
struct VkViewport { f32 x, y, width, height, minDepth, maxDepth; };
struct VkRect2D { struct { i32 x, y; } offset; VkExtent2D extent; };
struct VkPipelineViewportStateCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 viewportCount; const VkViewport* pViewports;
    u32 scissorCount; const VkRect2D* pScissors;
};
struct GViewportStateCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 viewportCount; u64 pViewports;
    u32 scissorCount; u32 pad1; u64 pScissors;
};
struct VkPipelineRasterizationStateCreateInfo {
    u32 sType; const void* pNext; u32 flags; BOOL32 depthClampEnable; BOOL32 rasterizerDiscardEnable;
    i32 polygonMode, cullMode, frontFace; BOOL32 depthBiasEnable;
    f32 depthBiasConstantFactor, depthBiasClamp, depthBiasSlopeFactor, lineWidth;
};
struct VkPipelineMultisampleStateCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 rasterizationSamples;
    BOOL32 sampleShadingEnable; f32 minSampleShading; const u32* pSampleMask;
    BOOL32 alphaToCoverageEnable; BOOL32 alphaToOneEnable;
};
struct GMultisampleStateCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 rasterizationSamples;
    BOOL32 sampleShadingEnable; f32 minSampleShading; u64 pSampleMask;
    BOOL32 alphaToCoverageEnable; BOOL32 alphaToOneEnable;
};
struct VkStencilOpState {
    i32 failOp, passOp, depthFailOp, compareOp; u32 compareMask, writeMask, reference;
};
struct VkPipelineDepthStencilStateCreateInfo {
    u32 sType; const void* pNext; u32 flags; BOOL32 depthTestEnable; BOOL32 depthWriteEnable;
    i32 depthCompareOp; BOOL32 depthBoundsTestEnable; BOOL32 stencilTestEnable;
    VkStencilOpState front, back; f32 minDepthBounds, maxDepthBounds;
};
struct VkPipelineColorBlendAttachmentState {
    BOOL32 blendEnable; i32 srcColorBlendFactor, dstColorBlendFactor, colorBlendOp;
    i32 srcAlphaBlendFactor, dstAlphaBlendFactor, alphaBlendOp; u32 colorWriteMask;
};
struct VkPipelineColorBlendStateCreateInfo {
    u32 sType; const void* pNext; u32 flags; BOOL32 logicOpEnable; i32 logicOp;
    u32 attachmentCount; const VkPipelineColorBlendAttachmentState* pAttachments;
    f32 blendConstants[4];
};
struct GColorBlendStateCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; BOOL32 logicOpEnable; i32 logicOp;
    u32 attachmentCount; u64 pAttachments; f32 blendConstants[4];
};
struct VkPipelineDynamicStateCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 dynamicStateCount; const i32* pDynamicStates;
};
struct GDynamicStateCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 dynamicStateCount; u64 pDynamicStates;
};
struct VkGraphicsPipelineCreateInfo {
    u32 sType; const void* pNext; u32 flags; u32 stageCount;
    const VkShaderStageCreateInfo* pStages;
    const VkPipelineVertexInputStateCreateInfo* pVertexInputState;
    const VkPipelineInputAssemblyStateCreateInfo* pInputAssemblyState;
    const VkPipelineTessellationStateCreateInfo* pTessellationState;
    const VkPipelineViewportStateCreateInfo* pViewportState;
    const VkPipelineRasterizationStateCreateInfo* pRasterizationState;
    const VkPipelineMultisampleStateCreateInfo* pMultisampleState;
    const VkPipelineDepthStencilStateCreateInfo* pDepthStencilState;
    const VkPipelineColorBlendStateCreateInfo* pColorBlendState;
    const VkPipelineDynamicStateCreateInfo* pDynamicState;
    VkPipelineLayout layout; VkRenderPass renderPass; u32 subpass;
    VkPipeline basePipelineHandle; i32 basePipelineIndex;
};
struct GGraphicsPipelineCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 stageCount; u64 pStages;
    u64 pVertexInputState; u64 pInputAssemblyState; u64 pTessellationState;
    u64 pViewportState; u64 pRasterizationState; u64 pMultisampleState;
    u64 pDepthStencilState; u64 pColorBlendState; u64 pDynamicState;
    u64 layout; u64 renderPass; u32 subpass; u32 pad1;
    u64 basePipelineHandle; i32 basePipelineIndex; u32 pad2;
};
struct VkComputePipelineCreateInfo {
    u32 sType; const void* pNext; u32 flags; VkShaderStageCreateInfo stage;
    VkPipelineLayout layout; VkPipeline basePipelineHandle; i32 basePipelineIndex;
};
struct GComputePipelineCreateInfo {
    u32 sType; u32 pad0; u64 pNext; u32 flags; u32 pad1;
    GShaderStageCreateInfo stage; u64 layout; u64 basePipelineHandle; i32 basePipelineIndex; u32 pad2;
};
struct VkRenderPassBeginInfo {
    u32 sType; const void* pNext; VkRenderPass renderPass; VkFramebuffer framebuffer;
    VkRect2D renderArea; u32 clearValueCount; const void* pClearValues;
};
struct GRenderPassBeginInfo {
    u32 sType; u32 pad0; u64 pNext; u64 renderPass; u64 framebuffer;
    VkRect2D renderArea; u32 clearValueCount; u32 pad1; u64 pClearValues;
};
struct VkImageSubresourceRange { u32 aspectMask, baseMipLevel, levelCount, baseArrayLayer, layerCount; };
struct VkMemoryBarrier {
    u32 sType; const void* pNext; u32 srcAccessMask; u32 dstAccessMask;
};
struct GMemoryBarrier {
    u32 sType; u32 pad0; u64 pNext; u32 srcAccessMask; u32 dstAccessMask;
};
struct VkBufferMemoryBarrier {
    u32 sType; const void* pNext; u32 srcAccessMask; u32 dstAccessMask;
    u32 srcQueueFamilyIndex; u32 dstQueueFamilyIndex; VkBuffer buffer; u64 offset; u64 size;
};
struct GBufferMemoryBarrier {
    u32 sType; u32 pad0; u64 pNext; u32 srcAccessMask; u32 dstAccessMask;
    u32 srcQueueFamilyIndex; u32 dstQueueFamilyIndex; u64 buffer; u64 offset; u64 size;
};
struct VkImageMemoryBarrier {
    u32 sType; const void* pNext; u32 srcAccessMask; u32 dstAccessMask;
    i32 oldLayout; i32 newLayout; u32 srcQueueFamilyIndex; u32 dstQueueFamilyIndex;
    VkImage image; VkImageSubresourceRange subresourceRange;
};
struct GImageMemoryBarrier {
    u32 sType; u32 pad0; u64 pNext; u32 srcAccessMask; u32 dstAccessMask;
    i32 oldLayout; i32 newLayout; u32 srcQueueFamilyIndex; u32 dstQueueFamilyIndex;
    u64 image; VkImageSubresourceRange subresourceRange; u32 pad1;
};
struct VkImageSubresourceLayers { u32 aspectMask, mipLevel, baseArrayLayer, layerCount; };
struct VkOffset3D { i32 x, y, z; };
struct VkBufferImageCopy {
    u64 bufferOffset; u32 bufferRowLength, bufferImageHeight;
    VkImageSubresourceLayers imageSubresource; VkOffset3D imageOffset; VkExtent3D imageExtent;
};
struct VkImageCopy {
    VkImageSubresourceLayers srcSubresource, dstSubresource;
    VkOffset3D srcOffset, dstOffset; VkExtent3D extent;
};
struct VkImageBlit {
    VkImageSubresourceLayers srcSubresource; VkOffset3D srcOffsets[2];
    VkImageSubresourceLayers dstSubresource; VkOffset3D dstOffsets[2]; i32 filter;
};
struct VkBufferCopy { u64 srcOffset, dstOffset, size; };
struct VkClearColorValue { union { f32 float32[4]; i32 int32[4]; u32 uint32[4]; }; };
struct VkClearDepthStencilValue { f32 depth; u32 stencil; };
struct VkQueryPoolCreateInfo {
    u32 sType; const void* pNext; u32 flags; i32 queryType; u32 queryCount; u32 pipelineStatistics;
};

static_assert(sizeof(VkCommandPoolCreateInfo) == 24, "VkCommandPoolCreateInfo ABI size");
static_assert(sizeof(VkCommandBufferAllocateInfo) == 32, "VkCommandBufferAllocateInfo ABI size");
static_assert(sizeof(VkCommandBufferInheritanceInfo) == 56, "VkCommandBufferInheritanceInfo ABI size");
static_assert(sizeof(GCommandBufferInheritanceInfo) == 56, "GCommandBufferInheritanceInfo ABI size");
static_assert(sizeof(VkCommandBufferBeginInfo) == 32, "VkCommandBufferBeginInfo ABI size");
static_assert(sizeof(GCommandBufferBeginInfo) == 32, "GCommandBufferBeginInfo ABI size");
static_assert(sizeof(VkSubmitInfo) == 72, "VkSubmitInfo ABI size");
static_assert(sizeof(GSubmitInfo) == 72, "GSubmitInfo ABI size");
static_assert(sizeof(VkPresentInfoKHR) == 64, "VkPresentInfoKHR ABI size");
static_assert(sizeof(GPresentInfoKHR) == 64, "GPresentInfoKHR ABI size");
static_assert(sizeof(VkFenceCreateInfo) == 24, "VkFenceCreateInfo ABI size");
static_assert(sizeof(VkSemaphoreCreateInfo) == 24, "VkSemaphoreCreateInfo ABI size");
static_assert(sizeof(VkShaderModuleCreateInfo) == 40, "VkShaderModuleCreateInfo ABI size");
static_assert(sizeof(GShaderModuleCreateInfo) == 40, "GShaderModuleCreateInfo ABI size");
static_assert(sizeof(VkSpecializationMapEntry) == 16, "VkSpecializationMapEntry ABI size");
static_assert(sizeof(VkSpecializationInfo) == 32, "VkSpecializationInfo ABI size");
static_assert(sizeof(GSpecializationInfo) == 32, "GSpecializationInfo ABI size");
static_assert(sizeof(VkDescriptorSetLayoutBinding) == 24, "VkDescriptorSetLayoutBinding ABI size");
static_assert(sizeof(GDescriptorSetLayoutBinding) == 24, "GDescriptorSetLayoutBinding ABI size");
static_assert(sizeof(VkDescriptorSetLayoutCreateInfo) == 32, "VkDescriptorSetLayoutCreateInfo ABI size");
static_assert(sizeof(GDescriptorSetLayoutCreateInfo) == 32, "GDescriptorSetLayoutCreateInfo ABI size");
static_assert(sizeof(VkPushConstantRange) == 12, "VkPushConstantRange ABI size");
static_assert(sizeof(VkPipelineLayoutCreateInfo) == 48, "VkPipelineLayoutCreateInfo ABI size");
static_assert(sizeof(GPipelineLayoutCreateInfo) == 48, "GPipelineLayoutCreateInfo ABI size");
static_assert(sizeof(VkAttachmentDescription) == 36, "VkAttachmentDescription ABI size");
static_assert(sizeof(VkAttachmentReference) == 8, "VkAttachmentReference ABI size");
static_assert(sizeof(VkSubpassDescription) == 72, "VkSubpassDescription ABI size");
static_assert(sizeof(GSubpassDescription) == 72, "GSubpassDescription ABI size");
static_assert(sizeof(VkSubpassDependency) == 28, "VkSubpassDependency ABI size");
static_assert(sizeof(VkRenderPassCreateInfo) == 64, "VkRenderPassCreateInfo ABI size");
static_assert(sizeof(GRenderPassCreateInfo) == 64, "GRenderPassCreateInfo ABI size");
static_assert(sizeof(VkFramebufferCreateInfo) == 64, "VkFramebufferCreateInfo ABI size");
static_assert(sizeof(GFramebufferCreateInfo) == 64, "GFramebufferCreateInfo ABI size");
static_assert(sizeof(VkImageCreateInfo) == 88, "VkImageCreateInfo ABI size");
static_assert(sizeof(GImageCreateInfo) == 88, "GImageCreateInfo ABI size");
static_assert(sizeof(VkImageViewCreateInfo) == 80, "VkImageViewCreateInfo ABI size");
static_assert(sizeof(GImageViewCreateInfo) == 80, "GImageViewCreateInfo ABI size");
static_assert(sizeof(VkSamplerCreateInfo) == 80, "VkSamplerCreateInfo ABI size");
static_assert(sizeof(VkBufferCreateInfo) == 56, "VkBufferCreateInfo ABI size");
static_assert(sizeof(GBufferCreateInfo) == 56, "GBufferCreateInfo ABI size");
static_assert(sizeof(VkMemoryRequirements) == 24, "VkMemoryRequirements ABI size");
static_assert(sizeof(VkDescriptorPoolSize) == 8, "VkDescriptorPoolSize ABI size");
static_assert(sizeof(VkDescriptorPoolCreateInfo) == 40, "VkDescriptorPoolCreateInfo ABI size");
static_assert(sizeof(GDescriptorPoolCreateInfo) == 40, "GDescriptorPoolCreateInfo ABI size");
static_assert(sizeof(VkDescriptorSetAllocateInfo) == 40, "VkDescriptorSetAllocateInfo ABI size");
static_assert(sizeof(GDescriptorSetAllocateInfo) == 40, "GDescriptorSetAllocateInfo ABI size");
static_assert(sizeof(VkDescriptorImageInfo) == 24, "VkDescriptorImageInfo ABI size");
static_assert(sizeof(VkDescriptorBufferInfo) == 24, "VkDescriptorBufferInfo ABI size");
static_assert(sizeof(VkWriteDescriptorSet) == 64, "VkWriteDescriptorSet ABI size");
static_assert(sizeof(GWriteDescriptorSet) == 64, "GWriteDescriptorSet ABI size");
static_assert(sizeof(VkCopyDescriptorSet) == 56, "VkCopyDescriptorSet ABI size");
static_assert(sizeof(GCopyDescriptorSet) == 56, "GCopyDescriptorSet ABI size");
static_assert(sizeof(VkPipelineCacheCreateInfo) == 40, "VkPipelineCacheCreateInfo ABI size");
static_assert(sizeof(GPipelineCacheCreateInfo) == 40, "GPipelineCacheCreateInfo ABI size");
static_assert(sizeof(VkShaderStageCreateInfo) == 48, "VkShaderStageCreateInfo ABI size");
static_assert(sizeof(GShaderStageCreateInfo) == 48, "GShaderStageCreateInfo ABI size");
static_assert(sizeof(VkVertexInputBindingDescription) == 12, "VkVertexInputBindingDescription ABI size");
static_assert(sizeof(VkVertexInputAttributeDescription) == 16, "VkVertexInputAttributeDescription ABI size");
static_assert(sizeof(VkPipelineVertexInputStateCreateInfo) == 48, "VkPipelineVertexInputStateCreateInfo ABI size");
static_assert(sizeof(GVertexInputStateCreateInfo) == 48, "GVertexInputStateCreateInfo ABI size");
static_assert(sizeof(VkPipelineInputAssemblyStateCreateInfo) == 32, "VkPipelineInputAssemblyStateCreateInfo ABI size");
static_assert(sizeof(VkPipelineTessellationStateCreateInfo) == 24, "VkPipelineTessellationStateCreateInfo ABI size");
static_assert(sizeof(VkViewport) == 24, "VkViewport ABI size");
static_assert(sizeof(VkRect2D) == 16, "VkRect2D ABI size");
static_assert(sizeof(VkPipelineViewportStateCreateInfo) == 48, "VkPipelineViewportStateCreateInfo ABI size");
static_assert(sizeof(GViewportStateCreateInfo) == 48, "GViewportStateCreateInfo ABI size");
static_assert(sizeof(VkPipelineRasterizationStateCreateInfo) == 64, "VkPipelineRasterizationStateCreateInfo ABI size");
static_assert(sizeof(VkPipelineMultisampleStateCreateInfo) == 48, "VkPipelineMultisampleStateCreateInfo ABI size");
static_assert(sizeof(GMultisampleStateCreateInfo) == 48, "GMultisampleStateCreateInfo ABI size");
static_assert(sizeof(VkStencilOpState) == 28, "VkStencilOpState ABI size");
static_assert(sizeof(VkPipelineDepthStencilStateCreateInfo) == 104, "VkPipelineDepthStencilStateCreateInfo ABI size");
static_assert(sizeof(VkPipelineColorBlendAttachmentState) == 32, "VkPipelineColorBlendAttachmentState ABI size");
static_assert(sizeof(VkPipelineColorBlendStateCreateInfo) == 56, "VkPipelineColorBlendStateCreateInfo ABI size");
static_assert(sizeof(GColorBlendStateCreateInfo) == 56, "GColorBlendStateCreateInfo ABI size");
static_assert(sizeof(VkPipelineDynamicStateCreateInfo) == 32, "VkPipelineDynamicStateCreateInfo ABI size");
static_assert(sizeof(GDynamicStateCreateInfo) == 32, "GDynamicStateCreateInfo ABI size");
static_assert(sizeof(VkGraphicsPipelineCreateInfo) == 144, "VkGraphicsPipelineCreateInfo ABI size");
static_assert(sizeof(GGraphicsPipelineCreateInfo) == 144, "GGraphicsPipelineCreateInfo ABI size");
static_assert(sizeof(VkComputePipelineCreateInfo) == 96, "VkComputePipelineCreateInfo ABI size");
static_assert(sizeof(GComputePipelineCreateInfo) == 96, "GComputePipelineCreateInfo ABI size");
static_assert(sizeof(VkRenderPassBeginInfo) == 64, "VkRenderPassBeginInfo ABI size");
static_assert(sizeof(GRenderPassBeginInfo) == 64, "GRenderPassBeginInfo ABI size");
static_assert(sizeof(VkImageSubresourceRange) == 20, "VkImageSubresourceRange ABI size");
static_assert(sizeof(VkMemoryBarrier) == 24, "VkMemoryBarrier ABI size");
static_assert(sizeof(GMemoryBarrier) == 24, "GMemoryBarrier ABI size");
static_assert(sizeof(VkBufferMemoryBarrier) == 56, "VkBufferMemoryBarrier ABI size");
static_assert(sizeof(GBufferMemoryBarrier) == 56, "GBufferMemoryBarrier ABI size");
static_assert(sizeof(VkImageMemoryBarrier) == 72, "VkImageMemoryBarrier ABI size");
static_assert(sizeof(GImageMemoryBarrier) == 72, "GImageMemoryBarrier ABI size");
static_assert(sizeof(VkImageSubresourceLayers) == 16, "VkImageSubresourceLayers ABI size");
static_assert(sizeof(VkOffset3D) == 12, "VkOffset3D ABI size");
static_assert(sizeof(VkBufferImageCopy) == 56, "VkBufferImageCopy ABI size");
static_assert(sizeof(VkImageCopy) == 68, "VkImageCopy ABI size");
static_assert(sizeof(VkImageBlit) == 84, "VkImageBlit ABI size");
static_assert(sizeof(VkBufferCopy) == 24, "VkBufferCopy ABI size");
static_assert(sizeof(VkClearColorValue) == 16, "VkClearColorValue ABI size");
static_assert(sizeof(VkClearDepthStencilValue) == 8, "VkClearDepthStencilValue ABI size");
static_assert(sizeof(VkQueryPoolCreateInfo) == 32, "VkQueryPoolCreateInfo ABI size");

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
typedef i32 (*PFN_vkCreateCommandPool)(VkDevice, const VkCommandPoolCreateInfo*, const void*, VkCommandPool*);
typedef void (*PFN_vkDestroyCommandPool)(VkDevice, VkCommandPool, const void*);
typedef i32 (*PFN_vkAllocateCommandBuffers)(VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer*);
typedef i32 (*PFN_vkBeginCommandBuffer)(VkCommandBuffer, const VkCommandBufferBeginInfo*);
typedef i32 (*PFN_vkEndCommandBuffer)(VkCommandBuffer);
typedef i32 (*PFN_vkResetCommandBuffer)(VkCommandBuffer, u32);
typedef i32 (*PFN_vkQueueSubmit)(VkQueue, u32, const VkSubmitInfo*, VkFence);
typedef i32 (*PFN_vkQueuePresentKHR)(VkQueue, const VkPresentInfoKHR*);
typedef i32 (*PFN_vkAcquireNextImageKHR)(VkDevice, VkSwapchainKHR, u64, VkSemaphore, VkFence, u32*);
typedef i32 (*PFN_vkDeviceWaitIdle)(VkDevice);
typedef i32 (*PFN_vkCreateFence)(VkDevice, const VkFenceCreateInfo*, const void*, VkFence*);
typedef void (*PFN_vkDestroyFence)(VkDevice, VkFence, const void*);
typedef i32 (*PFN_vkCreateSemaphore)(VkDevice, const VkSemaphoreCreateInfo*, const void*, VkSemaphore*);
typedef i32 (*PFN_vkWaitForFences)(VkDevice, u32, const VkFence*, u32, u64);
typedef i32 (*PFN_vkResetFences)(VkDevice, u32, const VkFence*);
typedef i32 (*PFN_vkGetFenceStatus)(VkDevice, VkFence);
typedef i32 (*PFN_vkCreateShaderModule)(VkDevice, const VkShaderModuleCreateInfo*, const void*, VkShaderModule*);
typedef void (*PFN_vkDestroyShaderModule)(VkDevice, VkShaderModule, const void*);
typedef i32 (*PFN_vkCreateDescriptorSetLayout)(VkDevice, const VkDescriptorSetLayoutCreateInfo*, const void*, VkDescriptorSetLayout*);
typedef i32 (*PFN_vkCreatePipelineLayout)(VkDevice, const VkPipelineLayoutCreateInfo*, const void*, VkPipelineLayout*);
typedef i32 (*PFN_vkCreateRenderPass)(VkDevice, const VkRenderPassCreateInfo*, const void*, VkRenderPass*);
typedef i32 (*PFN_vkCreateFramebuffer)(VkDevice, const VkFramebufferCreateInfo*, const void*, VkFramebuffer*);
typedef i32 (*PFN_vkCreateImage)(VkDevice, const VkImageCreateInfo*, const void*, VkImage*);
typedef i32 (*PFN_vkCreateImageView)(VkDevice, const VkImageViewCreateInfo*, const void*, VkImageView*);
typedef void (*PFN_vkDestroyImage)(VkDevice, VkImage, const void*);
typedef void (*PFN_vkDestroyImageView)(VkDevice, VkImageView, const void*);
typedef void (*PFN_vkDestroyFramebuffer)(VkDevice, VkFramebuffer, const void*);
typedef void (*PFN_vkDestroyRenderPass)(VkDevice, VkRenderPass, const void*);
typedef void (*PFN_vkDestroySampler)(VkDevice, VkSampler, const void*);
typedef i32 (*PFN_vkCreateSampler)(VkDevice, const VkSamplerCreateInfo*, const void*, VkSampler*);
typedef i32 (*PFN_vkCreateBuffer)(VkDevice, const VkBufferCreateInfo*, const void*, VkBuffer*);
typedef void (*PFN_vkGetBufferMemoryRequirements)(VkDevice, VkBuffer, VkMemoryRequirements*);
typedef i32 (*PFN_vkBindBufferMemory)(VkDevice, VkBuffer, VkDeviceMemory, u64);
typedef void (*PFN_vkDestroyBuffer)(VkDevice, VkBuffer, const void*);
typedef void (*PFN_vkGetImageMemoryRequirements)(VkDevice, VkImage, VkMemoryRequirements*);
typedef i32 (*PFN_vkBindImageMemory)(VkDevice, VkImage, VkDeviceMemory, u64);
typedef i32 (*PFN_vkCreateDescriptorPool)(VkDevice, const VkDescriptorPoolCreateInfo*, const void*, VkDescriptorPool*);
typedef i32 (*PFN_vkAllocateDescriptorSets)(VkDevice, const VkDescriptorSetAllocateInfo*, VkDescriptorSet*);
typedef void (*PFN_vkUpdateDescriptorSets)(VkDevice, u32, const VkWriteDescriptorSet*, u32, const VkCopyDescriptorSet*);
typedef i32 (*PFN_vkCreateGraphicsPipelines)(VkDevice, VkPipelineCache, u32, const VkGraphicsPipelineCreateInfo*, const void*, VkPipeline*);
typedef i32 (*PFN_vkCreateComputePipelines)(VkDevice, VkPipelineCache, u32, const VkComputePipelineCreateInfo*, const void*, VkPipeline*);
typedef i32 (*PFN_vkCreatePipelineCache)(VkDevice, const VkPipelineCacheCreateInfo*, const void*, VkPipelineCache*);
typedef i32 (*PFN_vkGetPipelineCacheData)(VkDevice, VkPipelineCache, usz*, void*);
typedef void (*PFN_vkCmdBeginRenderPass)(VkCommandBuffer, const VkRenderPassBeginInfo*, u32);
typedef void (*PFN_vkCmdEndRenderPass)(VkCommandBuffer);
typedef void (*PFN_vkCmdNextSubpass)(VkCommandBuffer, u32);
typedef void (*PFN_vkCmdBindPipeline)(VkCommandBuffer, i32, VkPipeline);
typedef void (*PFN_vkCmdBindDescriptorSets)(VkCommandBuffer, i32, VkPipelineLayout, u32, u32, const VkDescriptorSet*, u32, const u32*);
typedef void (*PFN_vkCmdBindVertexBuffers)(VkCommandBuffer, u32, u32, const VkBuffer*, const u64*);
typedef void (*PFN_vkCmdBindIndexBuffer)(VkCommandBuffer, VkBuffer, u64, i32);
typedef void (*PFN_vkCmdSetViewport)(VkCommandBuffer, u32, u32, const VkViewport*);
typedef void (*PFN_vkCmdSetScissor)(VkCommandBuffer, u32, u32, const VkRect2D*);
typedef void (*PFN_vkCmdPushConstants)(VkCommandBuffer, VkPipelineLayout, u32, u32, u32, const void*);
typedef void (*PFN_vkCmdDraw)(VkCommandBuffer, u32, u32, u32, u32);
typedef void (*PFN_vkCmdDrawIndexed)(VkCommandBuffer, u32, u32, u32, i32, u32);
typedef void (*PFN_vkCmdDrawIndexedIndirect)(VkCommandBuffer, VkBuffer, u64, u32, u32);
typedef void (*PFN_vkCmdDispatch)(VkCommandBuffer, u32, u32, u32);
typedef void (*PFN_vkCmdPipelineBarrier)(VkCommandBuffer, u32, u32, u32, u32, const VkMemoryBarrier*, u32, const VkBufferMemoryBarrier*, u32, const VkImageMemoryBarrier*);
typedef void (*PFN_vkCmdCopyBuffer)(VkCommandBuffer, VkBuffer, VkBuffer, u32, const VkBufferCopy*);
typedef void (*PFN_vkCmdCopyBufferToImage)(VkCommandBuffer, VkBuffer, VkImage, i32, u32, const VkBufferImageCopy*);
typedef void (*PFN_vkCmdCopyImage)(VkCommandBuffer, VkImage, i32, VkImage, i32, u32, const VkImageCopy*);
typedef void (*PFN_vkCmdCopyImageToBuffer)(VkCommandBuffer, VkImage, i32, VkBuffer, u32, const VkBufferImageCopy*);
typedef void (*PFN_vkCmdBlitImage)(VkCommandBuffer, VkImage, i32, VkImage, i32, u32, const VkImageBlit*, i32);
typedef void (*PFN_vkCmdClearColorImage)(VkCommandBuffer, VkImage, i32, const VkClearColorValue*, u32, const VkImageSubresourceRange*);
typedef void (*PFN_vkCmdClearDepthStencilImage)(VkCommandBuffer, VkImage, i32, const VkClearDepthStencilValue*, u32, const VkImageSubresourceRange*);
typedef void (*PFN_vkCmdFillBuffer)(VkCommandBuffer, VkBuffer, u64, u64, u32);
typedef void (*PFN_vkCmdResetQueryPool)(VkCommandBuffer, VkQueryPool, u32, u32);
typedef void (*PFN_vkCmdWriteTimestamp)(VkCommandBuffer, u32, VkQueryPool, u32);
typedef i32 (*PFN_vkCreateQueryPool)(VkDevice, const VkQueryPoolCreateInfo*, const void*, VkQueryPool*);
typedef i32 (*PFN_vkGetQueryPoolResults)(VkDevice, VkQueryPool, u32, u32, usz, void*, u64, u32);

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
    PFN_vkCreateCommandPool CreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool DestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer EndCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer ResetCommandBuffer = nullptr;
    PFN_vkQueueSubmit QueueSubmit = nullptr;
    PFN_vkQueuePresentKHR QueuePresentKHR = nullptr;
    PFN_vkAcquireNextImageKHR AcquireNextImageKHR = nullptr;
    PFN_vkDeviceWaitIdle DeviceWaitIdle = nullptr;
    PFN_vkCreateFence CreateFence = nullptr;
    PFN_vkDestroyFence DestroyFence = nullptr;
    PFN_vkCreateSemaphore CreateSemaphore = nullptr;
    PFN_vkWaitForFences WaitForFences = nullptr;
    PFN_vkResetFences ResetFences = nullptr;
    PFN_vkGetFenceStatus GetFenceStatus = nullptr;
    PFN_vkCreateShaderModule CreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule DestroyShaderModule = nullptr;
    PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout = nullptr;
    PFN_vkCreatePipelineLayout CreatePipelineLayout = nullptr;
    PFN_vkCreateRenderPass CreateRenderPass = nullptr;
    PFN_vkCreateFramebuffer CreateFramebuffer = nullptr;
    PFN_vkCreateImage CreateImage = nullptr;
    PFN_vkCreateImageView CreateImageView = nullptr;
    PFN_vkDestroyImage DestroyImage = nullptr;
    PFN_vkDestroyImageView DestroyImageView = nullptr;
    PFN_vkDestroyFramebuffer DestroyFramebuffer = nullptr;
    PFN_vkDestroyRenderPass DestroyRenderPass = nullptr;
    PFN_vkDestroySampler DestroySampler = nullptr;
    PFN_vkCreateSampler CreateSampler = nullptr;
    PFN_vkCreateBuffer CreateBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements = nullptr;
    PFN_vkBindBufferMemory BindBufferMemory = nullptr;
    PFN_vkDestroyBuffer DestroyBuffer = nullptr;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements = nullptr;
    PFN_vkBindImageMemory BindImageMemory = nullptr;
    PFN_vkCreateDescriptorPool CreateDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets AllocateDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets UpdateDescriptorSets = nullptr;
    PFN_vkCreateGraphicsPipelines CreateGraphicsPipelines = nullptr;
    PFN_vkCreateComputePipelines CreateComputePipelines = nullptr;
    PFN_vkCreatePipelineCache CreatePipelineCache = nullptr;
    PFN_vkGetPipelineCacheData GetPipelineCacheData = nullptr;
    PFN_vkCmdBeginRenderPass CmdBeginRenderPass = nullptr;
    PFN_vkCmdEndRenderPass CmdEndRenderPass = nullptr;
    PFN_vkCmdNextSubpass CmdNextSubpass = nullptr;
    PFN_vkCmdBindPipeline CmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets = nullptr;
    PFN_vkCmdBindVertexBuffers CmdBindVertexBuffers = nullptr;
    PFN_vkCmdBindIndexBuffer CmdBindIndexBuffer = nullptr;
    PFN_vkCmdSetViewport CmdSetViewport = nullptr;
    PFN_vkCmdSetScissor CmdSetScissor = nullptr;
    PFN_vkCmdPushConstants CmdPushConstants = nullptr;
    PFN_vkCmdDraw CmdDraw = nullptr;
    PFN_vkCmdDrawIndexed CmdDrawIndexed = nullptr;
    PFN_vkCmdDrawIndexedIndirect CmdDrawIndexedIndirect = nullptr;
    PFN_vkCmdDispatch CmdDispatch = nullptr;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier = nullptr;
    PFN_vkCmdCopyBuffer CmdCopyBuffer = nullptr;
    PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage = nullptr;
    PFN_vkCmdCopyImage CmdCopyImage = nullptr;
    PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer = nullptr;
    PFN_vkCmdBlitImage CmdBlitImage = nullptr;
    PFN_vkCmdClearColorImage CmdClearColorImage = nullptr;
    PFN_vkCmdClearDepthStencilImage CmdClearDepthStencilImage = nullptr;
    PFN_vkCmdFillBuffer CmdFillBuffer = nullptr;
    PFN_vkCmdResetQueryPool CmdResetQueryPool = nullptr;
    PFN_vkCmdWriteTimestamp CmdWriteTimestamp = nullptr;
    PFN_vkCreateQueryPool CreateQueryPool = nullptr;
    PFN_vkGetQueryPoolResults GetQueryPoolResults = nullptr;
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
    bool host_visible = false;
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

struct ImageRecord {
    VkDevice device = 0;
    i32 guest_format = 0;
    i32 host_format = 0;
    VkExtent3D extent{};
    u32 mip_levels = 1;
    u32 array_layers = 1;
    u32 samples = 1;
    bool astc = false;
    int block_w = 0;
    int block_h = 0;
    bool srgb = false;
};

struct ImageViewRecord {
    VkDevice device = 0;
    VkImage image = 0;
    i32 format = 0;
};

struct RenderPassAttachmentRecord {
    i32 format = 0;
    i32 load_op = 0;
    i32 store_op = 0;
    i32 initial_layout = 0;
    i32 final_layout = 0;
    i32 samples = 1;
};

struct RenderPassRecord {
    VkDevice device = 0;
    std::vector<RenderPassAttachmentRecord> attachments;
    std::vector<i32> color_refs;  // subpass 0 colour attachment indices
    i32 depth_ref = -1;
};

struct FramebufferRecord {
    VkDevice device = 0;
    VkRenderPass render_pass = 0;
    std::vector<VkImageView> views;
    u32 width = 0, height = 0;
};

struct BufferRecord {
    VkDevice device = 0;
    u64 size = 0;
    u32 usage = 0;
    VkDeviceMemory memory = 0;
    u64 memory_offset = 0;
};

struct StagingAlloc {
    VkDevice device = 0;
    VkBuffer buffer = 0;
    VkDeviceMemory memory = 0;
    u64 size = 0;
    void* mapped = nullptr;
    u64 mapped_size = 0;
};

// A guest ASTC copy whose source bytes are only available after earlier GPU
// work in the same command buffer has executed. The copy splits the guest
// command buffer into host segments; the marker runs at submit time between the
// prefix and continuation segments.
struct PendingAstcCopy {
    VkDevice device = 0;
    u32 queue_family = 0;
    VkBuffer src_buffer = 0;
    VkImage dst_image = 0;
    i32 dst_layout = 0;
    ImageRecord image;
    std::vector<VkBufferImageCopy> regions;
    u64 span_offset = 0;
    u64 span_size = 0;
};

struct CmdSegment {
    bool marker = false;        // true: deferred ASTC copy; false: host command buffer
    VkCommandBuffer host_cmd = 0;
    bool owns_cmd = false;      // true: allocated from a bridge-owned command pool
    PendingAstcCopy astc;
};

// One recorded pipeline/descriptor state change, replayed into continuation
// segments after a split (state does not carry across host command buffers).
struct CmdStateOp {
    enum Kind {
        BindPipeline, BindDescriptorSets, PushConstants, BindVertexBuffers,
        BindIndexBuffer, SetViewport, SetScissor
    };
    Kind kind = BindPipeline;
    i32 bind_point = 0;
    VkPipeline pipeline = 0;
    VkPipelineLayout layout = 0;
    u32 first = 0;
    std::vector<u64> sets;
    std::vector<u32> dyn;
    std::vector<u8> data;
    std::vector<u64> buffers;
    std::vector<u64> offsets;
    u64 buffer = 0;
    u64 offset = 0;
    i32 index_type = 0;
    std::vector<VkViewport> viewports;
    std::vector<VkRect2D> scissors;
};

struct CmdRecordState {
    VkDevice device = 0;
    u32 queue_family = 0;
    std::vector<CmdSegment> segments;
    VkCommandBuffer active = 0;
    bool recording = false;
    bool in_render_pass = false;
    bool has_marker = false;
    bool failed = false;
    u64 current_rp = 0;      // render pass currently open (PB_FRAME_DIAG)
    u64 last_pipeline = 0;   // last pipeline bound (PB_FRAME_DIAG)
    int pass_draws = 0;      // draws recorded in the open render pass (PB_FRAME_DIAG)
    u64 current_att0 = 0;    // image of attachment 0 of the open pass (PB_FRAME_DIAG)
    std::vector<u64> last_vbufs;     // PB_FRAME_DIAG: last bound vertex buffers
    std::vector<u64> last_vbuf_offs;
    u64 last_ibuf = 0;
    u64 last_ibuf_off = 0;
    std::vector<u64> last_desc_sets; // PB_FRAME_DIAG: last bound descriptor sets
    std::vector<CmdStateOp> state_ops;
    // Bridge frame profiler GPU timestamp tracking (never accessed on hot path
    // unless PB_PROF_CSV is enabled).
    int prof_ring = -1;
    int prof_slot = -1;
    bool prof_start = false;
    bool prof_end = false;
    int prof_open_ring = -1;
    int prof_open_slot = -1;
    u64 prof_open_hcmd = 0;
    std::vector<std::pair<int, int>> prof_done;
};

struct CommandPoolRecord {
    VkDevice device = 0;
    u32 queue_family = 0;
    u32 flags = 0;
};

struct CommandBufferInfo {
    VkDevice device = 0;
    VkCommandPool pool = 0;
    u32 queue_family = 0;
};

struct AuxCmdRef {
    VkDevice device = 0;
    u32 queue_family = 0;
    VkCommandBuffer cmd = 0;
};

// Per (device, queue family) bridge-owned resources used by deferred ASTC
// readback/upload and continuation segments.
struct AuxRecord {
    VkDevice device = 0;
    u32 queue_family = 0;
    VkCommandPool pool = 0;
    VkCommandBuffer util_cmd = 0;
    VkFence util_fence = 0;
    StagingAlloc readback;
    std::vector<VkCommandBuffer> free_cmds;
};

struct AstcBaseImage {
    u32 w = 0, h = 0;
    std::vector<u8> rgba;
};

struct BridgeState {
    bool initialized = false;
    // Decoded base level (mip 0) of each ASTC-substituted image, RGBA8.
    // Used to regenerate mip levels whose GPU-generated source blocks are
    // invalid (the engine's ASTC mipgen compute output is not decodable when
    // the image was substituted to RGBA8).
    std::map<u64, AstcBaseImage> astc_base;
    // PB_DEBUG_VARIANTS (NOTES 19.39): alternative pipelines for the swapchain
    // render pass to isolate which forced state (blend/cull/depth+stencil) makes
    // the UI visible. orig handle -> [orig, no-blend, no-cull, no-depth/stencil, all].
    std::map<u64, std::vector<u64>> pipe_variants;
    u64 present_frames = 0;
    // PB_FRAME_DIAG (NOTES 19.46): light descriptor-set tracking + final-pass
    // draw logs + HDR render-target readback statistics.
    struct DescBindingInfo {
        u32 type = 0;
        u64 image_view = 0;
        u64 sampler = 0;
        u64 buffer = 0;
        u64 offset = 0;
        u64 range = 0;
    };
    std::map<u64, std::map<u32, std::vector<DescBindingInfo>>> desc_sets;
    std::set<u64> image_diag_done;
    std::set<u64> diag_final_images;      // images sampled by the swapchain pass
    std::set<u64> diag_big_pass_images;   // att0 images of passes with >= 10 draws
    std::set<u64> diag_read_done;
    std::set<std::pair<u64, u64>> diag_rp_sets_logged;  // PB_FRAME_DIAG>=2 dedup
    std::set<std::string> diag_draw_seen;               // PB_FRAME_DIAG>=3 draw dedup
    u64 diag_big_vbuf = 0;
    u64 diag_big_ibuf = 0;
    bool diag_buf_read_done = false;
    int frame_diag_binds = 0;
    int frame_diag_draws = 0;
    int frame_diag_readbacks = 0;
    HostVk vk;
    HWND hwnd = nullptr;
    HINSTANCE hinstance = nullptr;
    ATOM class_atom = 0;
    u32 win_width = 0, win_height = 0;
    bool window_closed = false;
    const wchar_t* win_class = L"A64VkBridgeTestWnd";

    // Window input queue (Win32 mouse/keyboard -> runtime touch/key injection).
    struct InputEvent { int type; int x; int y; int extra; };
    std::vector<InputEvent> input_queue;
    int client_w = 0, client_h = 0;

    bool validation_available = false;
    bool host_astc_ldr = false;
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
    std::map<u64, ImageRecord> images;
    std::map<u64, ImageViewRecord> image_views;
    std::map<u64, RenderPassRecord> render_passes;
    std::map<u64, FramebufferRecord> framebuffers;
    std::map<u64, BufferRecord> buffers;
    // Per swapchain-style image: how many render passes began against it and
    // the framebuffer of the most recent one (frame capture diagnostics).
    std::map<u64, u64> image_render_passes;
    std::map<u64, u64> image_last_framebuffer;
    std::map<u64, std::vector<StagingAlloc>> cmd_staging;
    std::map<u64, std::vector<StagingAlloc>> fence_staging;
    std::vector<StagingAlloc> pending_staging;
    std::vector<StagingAlloc> orphan_staging;
    std::map<u64, CommandPoolRecord> cmd_pools;
    std::map<u64, CommandBufferInfo> cmd_buffers;
    std::map<u64, CmdRecordState> cmd_records;
    std::map<std::pair<u64, u32>, AuxRecord> aux_records;
    std::map<u64, std::vector<AuxCmdRef>> fence_cmds;
    std::vector<AuxCmdRef> pending_cmds;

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
    u64 astc_images_substituted_total = 0;
    u64 astc_views_substituted_total = 0;
    u64 astc_copies_decoded_total = 0;
    u64 astc_blocks_decoded_total = 0;
    u64 astc_decode_failures_total = 0;
    u64 astc_staging_bytes_total = 0;
    u64 astc_deferred_copies_total = 0;
    u64 astc_deferred_uploads_total = 0;
    u64 astc_skipped_copies_total = 0;
    u64 astc_upload_failures_total = 0;
    u64 capture_count = 0;
    std::map<u64, u32> queue_family_by_queue;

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

// Returns the host command buffer that receives guest-recorded commands for
// this guest handle. Normally the guest handle itself; after a reset+re-record
// the entry is recreated, and after a deferred-ASTC split it is the current
// bridge-owned continuation segment.
static VkCommandBuffer active_cmd(VkCommandBuffer cmd) {
    auto it = g_state.cmd_records.find(cmd);
    if (it != g_state.cmd_records.end() && it->second.active) return it->second.active;
    return cmd;
}

static CmdRecordState& cmd_record(VkCommandBuffer cmd) {
    auto it = g_state.cmd_records.find(cmd);
    if (it != g_state.cmd_records.end()) return it->second;
    CmdRecordState rs;
    auto bi = g_state.cmd_buffers.find(cmd);
    if (bi != g_state.cmd_buffers.end()) {
        rs.device = bi->second.device;
        rs.queue_family = bi->second.queue_family;
    }
    if (!rs.device) rs.device = g_state.devices.empty() ? 0 : g_state.devices[0];
    rs.active = cmd;
    return g_state.cmd_records.emplace(cmd, std::move(rs)).first->second;
}

// ---------------------------------------------------------------------------
// C++ frame profiler (PB_PROF_CSV=<path>, PB_PROF_EVERY=60 default).
// Measures bridge CPU time, lock/sync/fence/submit/present waits and GPU time via
// vkCmdWriteTimestamp query pools. Writes 1 CSV line every N frames and a
// per-function breakdown CSV alongside it. Zero Python callbacks in the loop.
// ---------------------------------------------------------------------------
static bool vk_quiet_logs();
using ProfClock = std::chrono::steady_clock;
static std::recursive_mutex g_vkb_mutex;

static constexpr int kProfMaxSlots = 160;
static constexpr int kProfRingSlots = 256;
static constexpr int kProfMaxRings = 4;

struct ProfGpuRing {
    VkDevice dev = 0;
    VkQueryPool pool = 0;
    float period_ns = 1.0f;
    u32 family_bits = 0;
    bool ts_ok = false;
    int next = 0;
    bool in_flight[kProfRingSlots] = {};
};

struct BridgeProfState {
    bool enabled = false;
    bool gpu_wanted = true;
    int every = 60;
    std::string path;
    std::string vk_csv_path;
    FILE* csv = nullptr;
    u64 window_frames = 0;
    u64 present_total = 0;
    ProfClock::time_point window_start{};
    bool window_started = false;

    // Current frame accumulators (reset on frame boundary).
    u64 cur_ext_guest_ns = 0;
    u64 cur_guest_cpu_sum_ns = 0;
    u64 cur_ext_sync_ns = 0;
    u64 cur_bridge_cpu_ns = 0;
    u64 cur_lock_ns = 0;
    u64 cur_bridge_sync_ns = 0;  // whole handlers: WaitForFences/QueueSubmit/Present/Acquire
    u64 cur_fence_host_ns = 0;   // raw vkWaitForFences host API call duration
    u64 cur_submit_host_ns = 0;  // raw vkQueueSubmit host API call duration
    u64 cur_present_host_ns = 0; // raw vkQueuePresentKHR host API call duration
    u64 cur_gpu_last_ns = 0;

    // Window sums.
    u64 w_wall_ns = 0;
    u64 w_guest_ns = 0, w_guest_cpu_sum_ns = 0, w_bridge_cpu_ns = 0, w_sync_ns = 0, w_gpu_ns = 0;
    u64 w_fence_host_ns = 0, w_submit_host_ns = 0, w_present_host_ns = 0, w_lock_ns = 0;
    u64 w_bridge_sync_ns = 0;
    u64 w_gpu_samples = 0;
    u64 max_wall_ns = 0, max_guest_ns = 0, max_bridge_ns = 0, max_sync_ns = 0, max_gpu_ns = 0;
    u64 last_sample_frame = 0;
    double last_avg[4] = {0, 0, 0, 0};  // guest, bridge, sync, gpu ms

    // Per-slot call counts and CPU ns accumulated over the window (all calls),
    // plus cumulative call counts for the shutdown summary.
    u64 slot_ns[kProfMaxSlots] = {};
    u64 slot_cnt[kProfMaxSlots] = {};
    u64 all_cnt[kProfMaxSlots] = {};
    std::string slot_names[kProfMaxSlots];

    ProfGpuRing rings[kProfMaxRings];
    int ring_count = 0;
    u32 sync_slots[4] = {~0u, ~0u, ~0u, ~0u};  // WaitForFences, QueueSubmit, Present, Acquire
    bool sync_slots_init = false;

    std::atomic<u64> ext_guest_ns{0};
    std::atomic<u64> ext_guest_cpu_sum_ns{0};
    std::atomic<u64> ext_sync_ns{0};

    BridgeProfState() {
        const char* e = getenv("PB_PROF_CSV");
        if (e && *e && e[0] != '0') {
            enabled = true;
            path = (std::string(e) == "1") ? "pb_frame_prof.csv" : std::string(e);
            vk_csv_path = path;
            const size_t dot = vk_csv_path.find_last_of('.');
            if (dot != std::string::npos) vk_csv_path = vk_csv_path.substr(0, dot);
            vk_csv_path += "_vk.csv";
            const char* ev = getenv("PB_PROF_EVERY");
            if (ev && atoi(ev) > 0) every = atoi(ev);
            const char* gp = getenv("PB_PROF_GPU");
            if (gp && gp[0] == '0') gpu_wanted = false;
            window_start = ProfClock::now();
            window_started = true;
        }
    }
};

static BridgeProfState g_prof;

static bool prof_is_sync_slot(u32 s) {
    if (!g_prof.sync_slots_init) {
        return false;
    }
    for (int i = 0; i < 4; ++i) {
        if (g_prof.sync_slots[i] == s) return true;
    }
    return false;
}

static void prof_sync_extern_feed() {
    if (!g_prof.enabled) return;
    g_prof.cur_ext_guest_ns += g_prof.ext_guest_ns.exchange(0);
    g_prof.cur_guest_cpu_sum_ns += g_prof.ext_guest_cpu_sum_ns.exchange(0);
    g_prof.cur_ext_sync_ns += g_prof.ext_sync_ns.exchange(0);
}

static void prof_harvest_slot(ProfGpuRing& r, int s) {
    if (!r.ts_ok || !r.in_flight[s] || !g_state.vk.GetQueryPoolResults) return;
    u64 buf[4] = {0, 0, 0, 0};
    const u32 flags = 0x1u | 0x4u;  // VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT
    const u32 q0 = 2u * static_cast<u32>(s);
    const i32 res = g_state.vk.GetQueryPoolResults(r.dev, r.pool, q0, 2, sizeof(buf), buf, 16, flags);
    if ((res == 0 || res == 2) && buf[1] != 0 && buf[3] != 0) {  // VK_SUCCESS / VK_NOT_READY
        r.in_flight[s] = false;
        if (buf[2] >= buf[0]) {
            const u64 ns = static_cast<u64>(static_cast<double>(buf[2] - buf[0]) *
                                            static_cast<double>(r.period_ns));
            g_prof.w_gpu_samples++;
            g_prof.cur_gpu_last_ns = ns;
            g_prof.w_gpu_ns += ns;
            if (ns > g_prof.max_gpu_ns) g_prof.max_gpu_ns = ns;
        }
    }
}

static void prof_harvest_all() {
    for (int ri = 0; ri < g_prof.ring_count; ++ri) {
        ProfGpuRing& r = g_prof.rings[ri];
        for (int s = 0; s < kProfRingSlots; ++s) {
            if (r.in_flight[s]) prof_harvest_slot(r, s);
        }
    }
}

static ProfGpuRing* prof_ring_for_device(VkDevice dev, u32 family) {
    for (int i = 0; i < g_prof.ring_count; ++i) {
        if (g_prof.rings[i].dev == dev) return &g_prof.rings[i];
    }
    if (g_prof.ring_count >= kProfMaxRings || !dev || !g_state.vk.CreateQueryPool ||
        !g_state.vk.CmdResetQueryPool || !g_state.vk.CmdWriteTimestamp ||
        !g_state.vk.GetQueryPoolResults || g_state.physical_devices.empty()) {
        return nullptr;
    }
    ProfGpuRing& r = g_prof.rings[g_prof.ring_count];
    VkPhysicalDevice phys = g_state.physical_devices[0];
    if (g_state.vk.GetPhysicalDeviceProperties) {
        VkPhysicalDeviceProperties props{};
        g_state.vk.GetPhysicalDeviceProperties(phys, &props);
        r.period_ns = props.limits.timestampPeriod > 0.0f ? props.limits.timestampPeriod : 1.0f;
    }
    if (g_state.vk.GetPhysicalDeviceQueueFamilyProperties) {
        u32 cnt = 0;
        g_state.vk.GetPhysicalDeviceQueueFamilyProperties(phys, &cnt, nullptr);
        std::vector<VkQueueFamilyProperties> qf(cnt ? cnt : 1);
        u32 cap = cnt;
        g_state.vk.GetPhysicalDeviceQueueFamilyProperties(phys, &cnt, cap ? qf.data() : nullptr);
        if (family < cnt) r.family_bits = qf[family].timestampValidBits;
    }
    VkQueryPoolCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    ci.queryType = 0;  // VK_QUERY_TYPE_TIMESTAMP
    ci.queryCount = 2u * static_cast<u32>(kProfRingSlots);
    VkQueryPool pool = 0;
    if (g_state.vk.CreateQueryPool(dev, &ci, nullptr, &pool) != 0 || !pool) {
        r.ts_ok = false;
    } else {
        r.pool = pool;
        r.ts_ok = (r.family_bits != 0);
    }
    r.dev = dev;
    g_prof.ring_count++;
    vkb_logf("PROF", "GPU timestamp ring for device=0x%llx pool=0x%llx period_ns=%.4f family=%u bits=%u ok=%d",
             static_cast<unsigned long long>(dev), static_cast<unsigned long long>(r.pool),
             static_cast<double>(r.period_ns), family, r.family_bits, r.ts_ok ? 1 : 0);
    return r.ts_ok ? &r : nullptr;
}

static void prof_on_begin_cmd(VkCommandBuffer cmd, bool is_primary) {
    (void)is_primary;
    auto it = g_state.cmd_records.find(cmd);
    if (it == g_state.cmd_records.end()) return;
    CmdRecordState& rs = it->second;
    rs.prof_open_ring = -1;
    rs.prof_open_slot = -1;
    rs.prof_open_hcmd = 0;
    rs.prof_done.clear();
}

static void prof_on_end_cmd(VkCommandBuffer cmd, VkCommandBuffer host_cmd) {
    (void)cmd; (void)host_cmd;
}

// Bracket one render pass on ONE host command buffer with q0 (before
// CmdBeginRenderPass, TOP_OF_PIPE) and q1 (after CmdEndRenderPass, BOTTOM_OF_PIPE).
// Keeping both timestamps on the same hcmd avoids cross-segment submission skew.
static void prof_on_rp_begin(VkCommandBuffer cmd, VkCommandBuffer hcmd) {
    if (!g_prof.enabled || !g_prof.gpu_wanted || !hcmd) return;
    auto it = g_state.cmd_records.find(cmd);
    if (it == g_state.cmd_records.end()) return;
    CmdRecordState& rs = it->second;
    if (rs.prof_open_slot >= 0) return;
    ProfGpuRing* rp = prof_ring_for_device(rs.device, rs.queue_family);
    if (!rp) return;
    ProfGpuRing& r = *rp;
    int s = -1;
    for (int tries = 0; tries < kProfRingSlots; ++tries) {
        const int cand = r.next;
        r.next = (r.next + 1) % kProfRingSlots;
        if (!r.in_flight[cand]) { s = cand; break; }
    }
    if (s < 0) return;  // all slots in flight; skip timing this pass
    const u32 q0 = 2u * static_cast<u32>(s);
    g_state.vk.CmdResetQueryPool(hcmd, r.pool, q0, 2);
    g_state.vk.CmdWriteTimestamp(hcmd, 0x1u, r.pool, q0);  // TOP_OF_PIPE
    rs.prof_open_ring = static_cast<int>(rp - g_prof.rings);
    rs.prof_open_slot = s;
    rs.prof_open_hcmd = static_cast<u64>(hcmd);
}

static void prof_on_rp_end(VkCommandBuffer cmd, VkCommandBuffer hcmd) {
    if (!g_prof.enabled || !g_prof.gpu_wanted) return;
    auto it = g_state.cmd_records.find(cmd);
    if (it == g_state.cmd_records.end()) return;
    CmdRecordState& rs = it->second;
    if (rs.prof_open_slot < 0) return;
    const int s = rs.prof_open_slot;
    const int ri = rs.prof_open_ring;
    const bool same = (rs.prof_open_hcmd == static_cast<u64>(hcmd));
    rs.prof_open_ring = -1;
    rs.prof_open_slot = -1;
    rs.prof_open_hcmd = 0;
    if (!same || ri < 0 || ri >= g_prof.ring_count) return;
    ProfGpuRing& r = g_prof.rings[ri];
    const u32 q1 = 2u * static_cast<u32>(s) + 1u;
    g_state.vk.CmdWriteTimestamp(hcmd, 0x2000u, r.pool, q1);  // BOTTOM_OF_PIPE
    rs.prof_done.push_back(std::make_pair(ri, s));
}

static void prof_mark_submitted_cmd(VkCommandBuffer c) {
    if (!g_prof.enabled || !g_prof.gpu_wanted) return;
    auto it = g_state.cmd_records.find(c);
    if (it == g_state.cmd_records.end()) return;
    CmdRecordState& rs = it->second;
    for (const auto& pr : rs.prof_done) {
        if (pr.first >= 0 && pr.first < g_prof.ring_count &&
            pr.second >= 0 && pr.second < kProfRingSlots) {
            g_prof.rings[pr.first].in_flight[pr.second] = true;
        }
    }
    rs.prof_done.clear();
    rs.prof_open_ring = -1;
    rs.prof_open_slot = -1;
    rs.prof_open_hcmd = 0;
}

static int prof_lookup_slot(const char* name);

static ProfClock::time_point g_prof_last_frame_tp;
static bool g_prof_have_last_tp = false;

static void prof_write_header(FILE* f) {
    fprintf(f, "present_frame,wall_ms_avg,fps_avg,t_guest_ms,t_bridge_ms,t_sync_ms,t_gpu_ms,"
               "wall_ms_max,t_guest_ms_max,t_bridge_ms_max,t_sync_ms_max,t_gpu_ms_max,"
               "guest_cpu_sum_ms_pf,fence_host_ms_pf,submit_host_ms_pf,present_host_ms_pf,"
               "lock_wait_ms_pf,bridge_sync_ms_pf,residual_ms_pf,gpu_samples,"
               "begin_rp_pf,create_rp_pf,create_fb_pf,create_pipe_pf,alloc_desc_pf,update_desc_pf,vk_calls_pf,"
               "window_ms\n");
}

static void prof_reset_window_counters() {
    g_prof.w_wall_ns = 0;
    g_prof.w_guest_ns = 0; g_prof.w_guest_cpu_sum_ns = 0;
    g_prof.w_bridge_cpu_ns = 0; g_prof.w_sync_ns = 0; g_prof.w_gpu_ns = 0;
    g_prof.w_fence_host_ns = 0; g_prof.w_submit_host_ns = 0;
    g_prof.w_present_host_ns = 0;     g_prof.w_lock_ns = 0;
    g_prof.w_bridge_sync_ns = 0;
    g_prof.w_gpu_samples = 0;
    g_prof.max_wall_ns = 0; g_prof.max_guest_ns = 0;
    g_prof.max_bridge_ns = 0; g_prof.max_sync_ns = 0; g_prof.max_gpu_ns = 0;
    memset(g_prof.slot_ns, 0, sizeof(g_prof.slot_ns));
    memset(g_prof.slot_cnt, 0, sizeof(g_prof.slot_cnt));
    g_prof.window_frames = 0;
    g_prof.window_start = ProfClock::now();
}

static void prof_close_frame_locked() {
    if (!g_prof.enabled) return;
    g_prof.present_total = g_state.present_frames;
    prof_sync_extern_feed();
    prof_harvest_all();
    const ProfClock::time_point now = ProfClock::now();
    u64 frame_wall_ns = 0;
    if (g_prof_have_last_tp) {
        frame_wall_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - g_prof_last_frame_tp).count());
    }
    g_prof_last_frame_tp = now;
    g_prof_have_last_tp = true;

    const u64 sync_total = g_prof.cur_ext_sync_ns + g_prof.cur_lock_ns + g_prof.cur_bridge_sync_ns;
    g_prof.w_wall_ns += frame_wall_ns;
    g_prof.w_guest_ns += g_prof.cur_ext_guest_ns;
    g_prof.w_guest_cpu_sum_ns += g_prof.cur_guest_cpu_sum_ns;
    g_prof.w_bridge_cpu_ns += g_prof.cur_bridge_cpu_ns;
    g_prof.w_sync_ns += sync_total;
    g_prof.w_bridge_sync_ns += g_prof.cur_lock_ns + g_prof.cur_bridge_sync_ns;
    g_prof.w_fence_host_ns += g_prof.cur_fence_host_ns;
    g_prof.w_submit_host_ns += g_prof.cur_submit_host_ns;
    g_prof.w_present_host_ns += g_prof.cur_present_host_ns;
    g_prof.w_lock_ns += g_prof.cur_lock_ns;
    if (frame_wall_ns > g_prof.max_wall_ns) g_prof.max_wall_ns = frame_wall_ns;
    if (g_prof.cur_ext_guest_ns > g_prof.max_guest_ns) g_prof.max_guest_ns = g_prof.cur_ext_guest_ns;
    if (g_prof.cur_bridge_cpu_ns > g_prof.max_bridge_ns) g_prof.max_bridge_ns = g_prof.cur_bridge_cpu_ns;
    if (sync_total > g_prof.max_sync_ns) g_prof.max_sync_ns = sync_total;
    // w_gpu_ns and max_gpu_ns accumulate in prof_harvest_slot on completed pairs.
    g_prof.window_frames++;

    g_prof.cur_ext_guest_ns = 0;
    g_prof.cur_guest_cpu_sum_ns = 0;
    g_prof.cur_ext_sync_ns = 0;
    g_prof.cur_bridge_cpu_ns = 0;
    g_prof.cur_lock_ns = 0;
    g_prof.cur_bridge_sync_ns = 0;
    g_prof.cur_fence_host_ns = 0;
    g_prof.cur_submit_host_ns = 0;
    g_prof.cur_present_host_ns = 0;
    g_prof.cur_gpu_last_ns = 0;
}

static void prof_flush_window_locked(bool closing_file) {
    if (!g_prof.enabled || !g_prof.csv || g_prof.window_frames == 0) return;
    g_prof.present_total = g_state.present_frames;
    const double nf = static_cast<double>(g_prof.window_frames);
    const double win_ms = std::chrono::duration<double, std::milli>(
        ProfClock::now() - g_prof.window_start).count();
    const double w_wall_ms = (static_cast<double>(g_prof.w_wall_ns) / nf) / 1e6;
    const double w_guest_ms = (static_cast<double>(g_prof.w_guest_ns) / nf) / 1e6;
    const double w_bcpu_ms = (static_cast<double>(g_prof.w_bridge_cpu_ns) / nf) / 1e6;
    const double w_sync_ms = (static_cast<double>(g_prof.w_sync_ns) / nf) / 1e6;
    // Sum of completed render-pass GPU durations per frame in this window.
    const double w_gpu_ms = (static_cast<double>(g_prof.w_gpu_ns) / nf) / 1e6;
    const double resid_ms = w_wall_ms - (w_guest_ms + w_bcpu_ms + w_sync_ms);

    static const int idx_rp_begin = prof_lookup_slot("vkCmdBeginRenderPass");
    static const int idx_crp = prof_lookup_slot("vkCreateRenderPass");
    static const int idx_cfb = prof_lookup_slot("vkCreateFramebuffer");
    static const int idx_cpipe = prof_lookup_slot("vkCreateGraphicsPipelines");
    static const int idx_adesc = prof_lookup_slot("vkAllocateDescriptorSets");
    static const int idx_udesc = prof_lookup_slot("vkUpdateDescriptorSets");
    auto cnt_pf = [&](int idx) -> double {
        return (idx >= 0 && idx < kProfMaxSlots) ? static_cast<double>(g_prof.slot_cnt[idx]) / nf : 0.0;
    };

    long total_calls = 0;
    for (int i = 0; i < kProfMaxSlots; ++i) total_calls += static_cast<long>(g_prof.slot_cnt[i]);

    fprintf(g_prof.csv,
            "%llu,%.4f,%.3f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,"
            "%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%llu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.1f,%.1f\n",
            static_cast<unsigned long long>(g_prof.present_total),
            w_wall_ms, w_wall_ms > 0.0 ? 1000.0 / w_wall_ms : 0.0,
            w_guest_ms, w_bcpu_ms, w_sync_ms, w_gpu_ms,
            static_cast<double>(g_prof.max_wall_ns) / 1e6,
            static_cast<double>(g_prof.max_guest_ns) / 1e6,
            static_cast<double>(g_prof.max_bridge_ns) / 1e6,
            static_cast<double>(g_prof.max_sync_ns) / 1e6,
            static_cast<double>(g_prof.max_gpu_ns) / 1e6,
            static_cast<double>(g_prof.w_guest_cpu_sum_ns / nf) / 1e6,
            static_cast<double>(g_prof.w_fence_host_ns / nf) / 1e6,
            static_cast<double>(g_prof.w_submit_host_ns / nf) / 1e6,
            static_cast<double>(g_prof.w_present_host_ns / nf) / 1e6,
            static_cast<double>(g_prof.w_lock_ns / nf) / 1e6,
            (static_cast<double>(g_prof.w_bridge_sync_ns / nf) / 1e6),
            resid_ms,
            static_cast<unsigned long long>(g_prof.w_gpu_samples),
            cnt_pf(idx_rp_begin), cnt_pf(idx_crp), cnt_pf(idx_cfb),
            cnt_pf(idx_cpipe), cnt_pf(idx_adesc), cnt_pf(idx_udesc),
            static_cast<double>(total_calls) / nf, win_ms);
    fflush(g_prof.csv);
    if (closing_file) {
        fclose(g_prof.csv);
        g_prof.csv = nullptr;
    }

    g_prof.last_avg[0] = w_guest_ms;
    g_prof.last_avg[1] = w_bcpu_ms;
    g_prof.last_avg[2] = w_sync_ms;
    g_prof.last_avg[3] = w_gpu_ms;

    // Per-function breakdown CSV (sorted by CPU time in this window).
    int order[kProfMaxSlots];
    int n = 0;
    for (int i = 0; i < kProfMaxSlots; ++i) {
        if (g_prof.slot_cnt[i]) order[n++] = i;
    }
    std::sort(order, order + n, [](int a, int b) {
        if (g_prof.slot_ns[a] != g_prof.slot_ns[b]) return g_prof.slot_ns[a] > g_prof.slot_ns[b];
        return g_prof.slot_cnt[a] > g_prof.slot_cnt[b];
    });
    FILE* vf = nullptr;
    if (fopen_s(&vf, g_prof.vk_csv_path.c_str(), "a") == 0 && vf) {
        fseek(vf, 0, SEEK_END);
        if (ftell(vf) == 0) {
            fprintf(vf, "present_frame,window_frames,rank,name,calls,calls_per_frame,cpu_ms_total,cpu_ms_per_frame,window_ms\n");
        }
        for (int r = 0; r < n; ++r) {
            const int s = order[r];
            fprintf(vf, "%llu,%llu,%d,%s,%llu,%.3f,%.4f,%.4f,%.1f\n",
                    static_cast<unsigned long long>(g_prof.present_total),
                    static_cast<unsigned long long>(g_prof.window_frames), r,
                    g_prof.slot_names[s].empty() ? "unknown" : g_prof.slot_names[s].c_str(),
                    static_cast<unsigned long long>(g_prof.slot_cnt[s]),
                    static_cast<double>(g_prof.slot_cnt[s]) / nf,
                    static_cast<double>(g_prof.slot_ns[s]) / 1e6,
                    (static_cast<double>(g_prof.slot_ns[s]) / nf) / 1e6,
                    win_ms);
        }
        fclose(vf);
    }

    // Compact log summary: top 6 by CPU ms and top 6 by call count.
    char top_cpu[512] = {0};
    size_t pos = 0;
    for (int r = 0; r < n && r < 6; ++r) {
        const int s = order[r];
        const int w = snprintf(top_cpu + pos, sizeof(top_cpu) - pos, "%s%s(%.1fms,%.0f/f)",
                               r ? " " : "",
                               g_prof.slot_names[s].c_str(),
                               static_cast<double>(g_prof.slot_ns[s]) / 1e6,
                               static_cast<double>(g_prof.slot_cnt[s]) / nf);
        if (w > 0) pos += static_cast<size_t>(w);
        if (pos >= sizeof(top_cpu) - 40) break;
    }
    vkb_logf("PROF", "frames=%llu wall=%.3fms guest=%.3f bridge=%.3f sync=%.3f gpu=%.3f ms | top CPU: %s",
             static_cast<unsigned long long>(g_prof.present_total), w_wall_ms, w_guest_ms,
             w_bcpu_ms, w_sync_ms, w_gpu_ms, top_cpu);

    if (!closing_file && !g_prof.csv) {
        FILE* f = nullptr;
        if (fopen_s(&f, g_prof.path.c_str(), "ab") == 0 && f) {
            g_prof.csv = f;
            fseek(f, 0, SEEK_END);
            if (ftell(f) == 0) prof_write_header(f);
        }
    }
    prof_reset_window_counters();
}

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
static bool g_log_all = false;  // PB_VK_LOG_ALL=1: never suppress repeated log lines

static void log_throttled(const std::string& key, int limit, const char* cat, const std::string& msg) {
    int c = ++g_log_throttle[key];
    if (!g_log_all) {
        if (limit > 0 && c > limit) return;
    }
    std::string out = msg;
    if (!g_log_all && limit > 0 && c == limit) out += "  (further '" + key + "' lines suppressed)";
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

// ---- Startup loading / charging bar overlay (drawn until first real frames) ----
static int g_loading_pct = -1;           // <0 = hidden; 0..100 = visible
static std::wstring g_loading_status = L"Starting engine...";
static DWORD g_loading_last_draw = 0;

static void vkb_fill_rect(HDC hdc, int x, int y, int w, int h, COLORREF col) {
    RECT r{x, y, x + w, y + h};
    HBRUSH b = CreateSolidBrush(col);
    FillRect(hdc, &r, b);
    DeleteObject(b);
}

static void vkb_text(HDC hdc, const wchar_t* s, const RECT& r, HFONT f, COLORREF col) {
    HFONT old = static_cast<HFONT>(SelectObject(hdc, f));
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, col);
    RECT tmp = r;
    DrawTextW(hdc, s, -1, &tmp, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(hdc, old);
}

static void draw_loading_screen(HDC hdc) {
    if (!g_state.hwnd || g_loading_pct < 0) return;
    RECT cr{};
    GetClientRect(g_state.hwnd, &cr);
    int w = cr.right - cr.left;
    int h = cr.bottom - cr.top;
    if (w <= 0 || h <= 0) return;

    static HFONT f_title = nullptr, f_pct = nullptr, f_sub = nullptr, f_text = nullptr, f_foot = nullptr;
    if (!f_title) {
        f_title = CreateFontW(40, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        f_pct = CreateFontW(30, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        f_sub = CreateFontW(16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        f_text = CreateFontW(19, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        f_foot = CreateFontW(17, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    }

    vkb_fill_rect(hdc, 0, 0, w, h, RGB(13, 17, 26));
    vkb_fill_rect(hdc, w / 2 - 120, h / 2 - 128, 240, 3, RGB(45, 180, 255));

    int top_y = h / 2 - 110;
    RECT rt{0, top_y, w, top_y + 52};
    vkb_text(hdc, L"PaymeBack 3", rt, f_title, RGB(236, 243, 255));
    RECT rs{0, top_y + 54, w, top_y + 84};
    vkb_text(hdc, L"Native ARM64 Runtime  -  Loading", rs, f_sub, RGB(110, 185, 255));

    int pct = std::max(0, std::min(100, g_loading_pct));
    wchar_t pbuf[16];
    swprintf(pbuf, 16, L"%d%%", pct);
    RECT rp{0, top_y + 88, w, top_y + 132};
    vkb_text(hdc, pbuf, rp, f_pct, RGB(70, 215, 255));

    // Segmented charging bar (24 segments)
    const int segs = 24;
    int bar_w = std::min(w - 100, 640);
    if (bar_w < 120) bar_w = w > 40 ? w - 40 : 80;
    int bx = (w - bar_w) / 2;
    int by = top_y + 146;
    vkb_fill_rect(hdc, bx - 3, by - 3, bar_w + 6, 40, RGB(55, 95, 140));
    vkb_fill_rect(hdc, bx, by, bar_w, 34, RGB(24, 31, 44));
    int gap = 3;
    int seg_w = (bar_w - (segs - 1) * gap) / segs;
    int lit = (pct * segs + 50) / 100;
    DWORD tick = GetTickCount();
    int pulse_idx = lit < segs ? lit : -1;
    bool pulse_on = ((tick / 180) % 2) == 0;
    for (int i = 0; i < segs; ++i) {
        int sx = bx + i * (seg_w + gap);
        COLORREF c = RGB(26, 34, 48);
        if (i < lit) {
            c = (i < lit / 3) ? RGB(30, 150, 255) : (i < 2 * lit / 3) ? RGB(35, 190, 255) : RGB(60, 225, 255);
        } else if (i == pulse_idx && pulse_on) {
            c = RGB(70, 120, 160);
        }
        vkb_fill_rect(hdc, sx, by + 2, seg_w, 30, c);
    }

    RECT rst{0, by + 52, w, by + 82};
    vkb_text(hdc, g_loading_status.c_str(), rst, f_text, RGB(205, 215, 230));

    RECT rf{0, h - 52, w, h - 22};
    vkb_text(hdc, L"Creator: y.as95 (Discord)", rf, f_foot, RGB(255, 205, 90));
}

static void vkb_draw_loading_now() {
    if (!g_state.hwnd || g_loading_pct < 0) return;
    HDC hdc = GetDC(g_state.hwnd);
    if (!hdc) return;
    draw_loading_screen(hdc);
    ReleaseDC(g_state.hwnd, hdc);
    g_loading_last_draw = GetTickCount();
}

static LRESULT CALLBACK vkb_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto push = [](int type, int x, int y, int extra) {
        if (g_state.input_queue.size() < 512) g_state.input_queue.push_back({type, x, y, extra});
    };
    switch (msg) {
    case WM_CLOSE:
    case WM_DESTROY:
        g_state.window_closed = true;
        return 0;
    case WM_SIZE:
        g_state.client_w = LOWORD(lp);
        g_state.client_h = HIWORD(lp);
        if (g_loading_pct >= 0) InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_PAINT:
        if (g_loading_pct >= 0) {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            vkb_draw_loading_now();
            return 0;
        }
        break;
    case WM_LBUTTONDOWN:
        SetCapture(hwnd);
        push(0, static_cast<int>(static_cast<short>(LOWORD(lp))), static_cast<int>(static_cast<short>(HIWORD(lp))), 0);
        return 0;
    case WM_LBUTTONUP:
        ReleaseCapture();
        push(1, static_cast<int>(static_cast<short>(LOWORD(lp))), static_cast<int>(static_cast<short>(HIWORD(lp))), 0);
        return 0;
    case WM_MOUSEMOVE:
        if (wp & MK_LBUTTON) {
            push(2, static_cast<int>(static_cast<short>(LOWORD(lp))), static_cast<int>(static_cast<short>(HIWORD(lp))), 0);
        }
        return 0;
    case WM_RBUTTONDOWN:
        push(3, static_cast<int>(static_cast<short>(LOWORD(lp))), static_cast<int>(static_cast<short>(HIWORD(lp))), 0);
        return 0;
    case WM_RBUTTONUP:
        push(4, static_cast<int>(static_cast<short>(LOWORD(lp))), static_cast<int>(static_cast<short>(HIWORD(lp))), 0);
        return 0;
    case WM_MOUSEWHEEL:
        push(5, 0, 0, static_cast<int>(static_cast<short>(HIWORD(wp))));
        return 0;
    case WM_KEYDOWN:
        push(6, 0, 0, static_cast<int>(wp));
        return 0;
    case WM_KEYUP:
        push(7, 0, 0, static_cast<int>(wp));
        return 0;
    default:
        break;
    }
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
    load_proc(vk.mod, "vkCreateCommandPool", vk.CreateCommandPool, missing);
    load_proc(vk.mod, "vkDestroyCommandPool", vk.DestroyCommandPool, missing);
    load_proc(vk.mod, "vkAllocateCommandBuffers", vk.AllocateCommandBuffers, missing);
    load_proc(vk.mod, "vkBeginCommandBuffer", vk.BeginCommandBuffer, missing);
    load_proc(vk.mod, "vkEndCommandBuffer", vk.EndCommandBuffer, missing);
    load_proc(vk.mod, "vkResetCommandBuffer", vk.ResetCommandBuffer, missing);
    load_proc(vk.mod, "vkQueueSubmit", vk.QueueSubmit, missing);
    load_proc(vk.mod, "vkQueuePresentKHR", vk.QueuePresentKHR, missing);
    load_proc(vk.mod, "vkAcquireNextImageKHR", vk.AcquireNextImageKHR, missing);
    load_proc(vk.mod, "vkDeviceWaitIdle", vk.DeviceWaitIdle, missing);
    load_proc(vk.mod, "vkCreateFence", vk.CreateFence, missing);
    load_proc(vk.mod, "vkDestroyFence", vk.DestroyFence, missing);
    load_proc(vk.mod, "vkCreateSemaphore", vk.CreateSemaphore, missing);
    load_proc(vk.mod, "vkWaitForFences", vk.WaitForFences, missing);
    load_proc(vk.mod, "vkResetFences", vk.ResetFences, missing);
    load_proc(vk.mod, "vkGetFenceStatus", vk.GetFenceStatus, missing);
    load_proc(vk.mod, "vkCreateShaderModule", vk.CreateShaderModule, missing);
    load_proc(vk.mod, "vkDestroyShaderModule", vk.DestroyShaderModule, missing);
    load_proc(vk.mod, "vkCreateDescriptorSetLayout", vk.CreateDescriptorSetLayout, missing);
    load_proc(vk.mod, "vkCreatePipelineLayout", vk.CreatePipelineLayout, missing);
    load_proc(vk.mod, "vkCreateRenderPass", vk.CreateRenderPass, missing);
    load_proc(vk.mod, "vkCreateFramebuffer", vk.CreateFramebuffer, missing);
    load_proc(vk.mod, "vkCreateImage", vk.CreateImage, missing);
    load_proc(vk.mod, "vkCreateImageView", vk.CreateImageView, missing);
    load_proc(vk.mod, "vkDestroyImage", vk.DestroyImage, missing);
    load_proc(vk.mod, "vkDestroyImageView", vk.DestroyImageView, missing);
    load_proc(vk.mod, "vkDestroyFramebuffer", vk.DestroyFramebuffer, missing);
    load_proc(vk.mod, "vkDestroyRenderPass", vk.DestroyRenderPass, missing);
    load_proc(vk.mod, "vkDestroySampler", vk.DestroySampler, missing);
    load_proc(vk.mod, "vkCreateSampler", vk.CreateSampler, missing);
    load_proc(vk.mod, "vkCreateBuffer", vk.CreateBuffer, missing);
    load_proc(vk.mod, "vkGetBufferMemoryRequirements", vk.GetBufferMemoryRequirements, missing);
    load_proc(vk.mod, "vkBindBufferMemory", vk.BindBufferMemory, missing);
    load_proc(vk.mod, "vkDestroyBuffer", vk.DestroyBuffer, missing);
    load_proc(vk.mod, "vkGetImageMemoryRequirements", vk.GetImageMemoryRequirements, missing);
    load_proc(vk.mod, "vkBindImageMemory", vk.BindImageMemory, missing);
    load_proc(vk.mod, "vkCreateDescriptorPool", vk.CreateDescriptorPool, missing);
    load_proc(vk.mod, "vkAllocateDescriptorSets", vk.AllocateDescriptorSets, missing);
    load_proc(vk.mod, "vkUpdateDescriptorSets", vk.UpdateDescriptorSets, missing);
    load_proc(vk.mod, "vkCreateGraphicsPipelines", vk.CreateGraphicsPipelines, missing);
    load_proc(vk.mod, "vkCreateComputePipelines", vk.CreateComputePipelines, missing);
    load_proc(vk.mod, "vkCreatePipelineCache", vk.CreatePipelineCache, missing);
    load_proc(vk.mod, "vkGetPipelineCacheData", vk.GetPipelineCacheData, missing);
    load_proc(vk.mod, "vkCmdBeginRenderPass", vk.CmdBeginRenderPass, missing);
    load_proc(vk.mod, "vkCmdEndRenderPass", vk.CmdEndRenderPass, missing);
    load_proc(vk.mod, "vkCmdNextSubpass", vk.CmdNextSubpass, missing);
    load_proc(vk.mod, "vkCmdBindPipeline", vk.CmdBindPipeline, missing);
    load_proc(vk.mod, "vkCmdBindDescriptorSets", vk.CmdBindDescriptorSets, missing);
    load_proc(vk.mod, "vkCmdBindVertexBuffers", vk.CmdBindVertexBuffers, missing);
    load_proc(vk.mod, "vkCmdBindIndexBuffer", vk.CmdBindIndexBuffer, missing);
    load_proc(vk.mod, "vkCmdSetViewport", vk.CmdSetViewport, missing);
    load_proc(vk.mod, "vkCmdSetScissor", vk.CmdSetScissor, missing);
    load_proc(vk.mod, "vkCmdPushConstants", vk.CmdPushConstants, missing);
    load_proc(vk.mod, "vkCmdDraw", vk.CmdDraw, missing);
    load_proc(vk.mod, "vkCmdDrawIndexed", vk.CmdDrawIndexed, missing);
    load_proc(vk.mod, "vkCmdDrawIndexedIndirect", vk.CmdDrawIndexedIndirect, missing);
    load_proc(vk.mod, "vkCmdDispatch", vk.CmdDispatch, missing);
    load_proc(vk.mod, "vkCmdPipelineBarrier", vk.CmdPipelineBarrier, missing);
    load_proc(vk.mod, "vkCmdCopyBuffer", vk.CmdCopyBuffer, missing);
    load_proc(vk.mod, "vkCmdCopyBufferToImage", vk.CmdCopyBufferToImage, missing);
    load_proc(vk.mod, "vkCmdCopyImage", vk.CmdCopyImage, missing);
    load_proc(vk.mod, "vkCmdCopyImageToBuffer", vk.CmdCopyImageToBuffer, missing);
    load_proc(vk.mod, "vkCmdBlitImage", vk.CmdBlitImage, missing);
    load_proc(vk.mod, "vkCmdClearColorImage", vk.CmdClearColorImage, missing);
    load_proc(vk.mod, "vkCmdClearDepthStencilImage", vk.CmdClearDepthStencilImage, missing);
    load_proc(vk.mod, "vkCmdFillBuffer", vk.CmdFillBuffer, missing);
    load_proc(vk.mod, "vkCmdResetQueryPool", vk.CmdResetQueryPool, missing);
    load_proc(vk.mod, "vkCmdWriteTimestamp", vk.CmdWriteTimestamp, missing);
    load_proc(vk.mod, "vkCreateQueryPool", vk.CreateQueryPool, missing);
    load_proc(vk.mod, "vkGetQueryPoolResults", vk.GetQueryPoolResults, missing);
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

static bool vk_quiet_logs() {
    // PB_VK_QUIET=1 (NOTES 19.58): skip per-call vk* logging (string formatting +
    // Python callback per call) to maximize FPS once the game is unblocked.
    static int q = -1;
    if (q < 0) {
        const char* e = getenv("PB_VK_QUIET");
        q = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return q != 0;
}

static void log_call(const char* name, const u64* a, u64 lr, const std::string& tail,
                     int limit = 0, const char* key = nullptr) {
    if (vk_quiet_logs()) return;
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

// Evaluate tail (string formatting + hex conversions) only when logs are not
// suppressed by PB_VK_QUIET=1. Without this macro the const std::string& argument
// is materialized at every call site before log_call() can return early.
#define VKB_LOG_CALL(name, a, lr, tail_expr, ...) \
    do { if (!vk_quiet_logs()) log_call((name), (a), (lr), (tail_expr), ##__VA_ARGS__); } while (0)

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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [pApiVersion is NULL]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    u32 ver = 0;
    i32 res = VK_ERROR_INITIALIZATION_FAILED;
    if (g_state.vk.EnumerateInstanceVersion) res = g_state.vk.EnumerateInstanceVersion(&ver);
    else { ver = g_state.host_api_version; res = VK_SUCCESS; }
    if (res == VK_SUCCESS) g_write_u32(a[0], ver);
    VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + "; apiVersion=" + fmt_version(ver) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_enumerate_instance_extensions(const std::string& name, const u64* a, u64 lr) {
    std::string layer;
    const char* layer_c = nullptr;
    if (a[0]) {
        if (!g_cstr(a[0], layer)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pLayerName]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        layer_c = layer.c_str();
    }
    if (!a[1]) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [pPropertyCount is NULL]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<std::pair<std::string, u32>> han;
    i32 res = host_instance_ext_list(layer_c, han);
    if (res != VK_SUCCESS) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + " [layer='" + layer + "'] [bridge]");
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
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pPropertyCount]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_SUCCESS; count=" + std::to_string(entries.size()) +
                 " [guest view: " + (guest_android ? "True" : "False") + "] [bridge]");
        return ret_i32(VK_SUCCESS);
    }
    u32 cap = 0;
    if (!g_read_u32(a[1], cap)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pPropertyCount]");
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pProperties]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(a[1], n);
    i32 out_res = (n == entries.size()) ? VK_SUCCESS : VK_INCOMPLETE;
    VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL createInfo or pInstance]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GInstanceCreateInfo gci{};
    if (!g_read(pcreate, gci)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable VkInstanceCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<std::string> layers, exts;
    if (!read_str_list(gci.ppEnabledLayerNames, gci.enabledLayerCount, layers) ||
        !read_str_list(gci.ppEnabledExtensionNames, gci.enabledExtensionCount, exts)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable layer/extension names]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<std::string> pnext_types = walk_guest_pnext(gci.pNext);

    GApplicationInfo gapp{};
    bool have_app = gci.pApplicationInfo != 0;
    std::string app_name, engine_name;
    if (have_app) {
        if (!g_read(gci.pApplicationInfo, gapp)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable VkApplicationInfo]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        if (gapp.pApplicationName && !g_cstr(gapp.pApplicationName, app_name)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pApplicationName]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        if (gapp.pEngineName && !g_cstr(gapp.pEngineName, engine_name)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pEngineName]");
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
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; host VkInstance=" + fmt_hex(inst) +
             " enabled_layers=" + fmt_str_vec(host_layers) +
             " enabled_extensions=" + fmt_str_vec(host_exts) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_create_android_surface(const std::string& name, const u64* a, u64 lr) {
    const VkInstance instance = a[0];
    const u64 pci = a[1], palloc = a[2], psurf = a[3];
    if (!instance || !psurf) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL instance or pSurface]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (pci) {
        GAndroidSurfaceCreateInfoKHR gci{};
        if (!g_read(pci, gci)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable VkAndroidSurfaceCreateInfoKHR]");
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [no Win32 test window]");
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
    VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL instance or pPhysicalDeviceCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!pdevs) {
        u32 cnt = 0;
        i32 res = g_state.vk.EnumeratePhysicalDevices(instance, &cnt, nullptr);
        if (res == VK_SUCCESS) g_write_u32(pcount, cnt);
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + "; host physical device count=" +
                 std::to_string(cnt) + " [bridge]");
        return ret_i32(res);
    }
    u32 cap = 0;
    if (!g_read_u32(pcount, cap)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pPhysicalDeviceCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<VkPhysicalDevice> buf(std::max<u32>(cap, 1), 0);
    u32 cnt = cap;
    i32 res = g_state.vk.EnumeratePhysicalDevices(instance, &cnt, cap > 0 ? buf.data() : nullptr);
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + " (capacity=" + std::to_string(cap) + ") [bridge]");
        return ret_i32(res);
    }
    u32 written = std::min(cnt, cap);
    g_state.physical_devices.assign(buf.begin(), buf.begin() + written);
    if (written > 0 && !g_write_bytes(pdevs, buf.data(), written * sizeof(VkPhysicalDevice))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pPhysicalDevices]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(pcount, written);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; wrote " + std::to_string(written) + " physical device(s) " +
             fmt_vec_u64_hex(g_state.physical_devices) + " (capacity=" + std::to_string(cap) + ") [bridge]");
    size_t limit = std::min<size_t>(g_state.physical_devices.size(), 4);
    g_state.host_astc_ldr = false;
    for (size_t i = 0; i < limit; ++i) {
        VkPhysicalDeviceProperties props{};
        g_state.vk.GetPhysicalDeviceProperties(buf[i], &props);
        VkPhysicalDeviceFeatures hf{};
        g_state.vk.GetPhysicalDeviceFeatures(buf[i], &hf);
        if (hf.textureCompressionASTC_LDR) g_state.host_astc_ldr = true;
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pProperties]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkPhysicalDeviceProperties props{};
    g_state.vk.GetPhysicalDeviceProperties(phys, &props);
    if (!g_write_bytes(pprops, &props, sizeof(props))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pProperties]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::string dname(props.deviceName, strnlen(props.deviceName, sizeof(props.deviceName)));
    VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pFeatures]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkPhysicalDeviceFeatures feats{};
    g_state.vk.GetPhysicalDeviceFeatures(phys, &feats);
    // Opt-in (--enable-vk-bridge) guest feature shim: the engine's startup gate
    // rejects ASTC-LDR-less devices even though this GTX 1650 never creates ASTC
    // images. Expose VK_TRUE to the guest, then mask it back to VK_FALSE in
    // vkCreateDevice before forwarding pEnabledFeatures to vulkan-1.dll.
    const BOOL32 host_astc = feats.textureCompressionASTC_LDR;
    g_state.host_astc_ldr = host_astc != 0;
    feats.textureCompressionASTC_LDR = 1u;
    if (!g_write_bytes(pfeat, &feats, sizeof(feats))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pFeatures]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (host_astc != 1u) {
        vkb_logf("VKBRIDGE",
                 "vkGetPhysicalDeviceFeatures: OVERRIDE textureCompressionASTC_LDR host=%u -> guest=1 "
                 "(guest-visible feature shim; vkCreateDevice will clear it back to 0 for host)",
                 static_cast<unsigned>(host_astc));
    }
    std::vector<std::string> on = enabled_feature_names(feats);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; copied 220 bytes: " + std::to_string(on.size()) + "/55 enabled: " +
             fmt_pointer_list(on) + " [bridge]");
    return 0;
}

static u64 h_vk_get_physical_device_queue_family_properties(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const u64 pcount = a[1], pprops = a[2];
    if (!phys || !pcount) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pQueueFamilyPropertyCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!pprops) {
        u32 cnt = 0;
        g_state.vk.GetPhysicalDeviceQueueFamilyProperties(phys, &cnt, nullptr);
        g_write_u32(pcount, cnt);
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void; count=" + std::to_string(cnt) + " [bridge]");
        return 0;
    }
    u32 cap = 0;
    if (!g_read_u32(pcount, cap)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pQueueFamilyPropertyCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<VkQueueFamilyProperties> buf(std::max<u32>(cap, 1));
    memset(buf.data(), 0, buf.size() * sizeof(VkQueueFamilyProperties));
    u32 cnt = cap;
    g_state.vk.GetPhysicalDeviceQueueFamilyProperties(phys, &cnt, cap > 0 ? buf.data() : nullptr);
    u32 written = std::min(cnt, cap);
    if (written > 0 && !g_write_bytes(pprops, buf.data(), written * sizeof(VkQueueFamilyProperties))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pQueueFamilyProperties]");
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
    VKB_LOG_CALL(name.c_str(), a, lr,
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
        "vkFlushMappedMemoryRanges", "vkInvalidateMappedMemoryRanges", "vkGetDeviceFaultInfoEXT",
        "vkCreateCommandPool", "vkAllocateCommandBuffers", "vkBeginCommandBuffer",
        "vkEndCommandBuffer", "vkResetCommandBuffer", "vkCreateFence", "vkCreateSemaphore",
        "vkWaitForFences", "vkResetFences", "vkGetFenceStatus", "vkDeviceWaitIdle",
        "vkCreateShaderModule", "vkDestroyShaderModule", "vkDestroySurfaceKHR",
        "vkQueueSubmit", "vkQueuePresentKHR", "vkAcquireNextImageKHR",
        "vkCreateDescriptorSetLayout", "vkCreatePipelineLayout", "vkCreateDescriptorPool",
        "vkAllocateDescriptorSets", "vkUpdateDescriptorSets", "vkCreatePipelineCache",
        "vkGetPipelineCacheData", "vkCreateRenderPass", "vkCreateFramebuffer", "vkCreateImage",
        "vkCreateImageView", "vkCreateSampler", "vkCreateBuffer",
        "vkGetBufferMemoryRequirements", "vkGetImageMemoryRequirements", "vkBindBufferMemory",
        "vkBindImageMemory", "vkDestroyBuffer", "vkDestroyImage", "vkDestroyImageView",
        "vkDestroyFramebuffer", "vkDestroyRenderPass", "vkDestroySampler",
        "vkCreateQueryPool", "vkGetQueryPoolResults", "vkCmdBeginRenderPass",
        "vkCmdEndRenderPass", "vkCmdNextSubpass", "vkCmdBindPipeline",
        "vkCmdBindDescriptorSets", "vkCmdBindVertexBuffers", "vkCmdBindIndexBuffer",
        "vkCmdSetViewport", "vkCmdSetScissor", "vkCmdPushConstants", "vkCmdDraw",
        "vkCmdDrawIndexed", "vkCmdDrawIndexedIndirect", "vkCmdDispatch", "vkCmdPipelineBarrier",
        "vkCmdCopyBuffer", "vkCmdCopyBufferToImage", "vkCmdCopyImage",
        "vkCmdCopyImageToBuffer", "vkCmdBlitImage", "vkCmdClearColorImage",
        "vkCmdClearDepthStencilImage", "vkCmdFillBuffer", "vkCmdResetQueryPool",
        "vkCmdWriteTimestamp", "vkCreateGraphicsPipelines", "vkCreateComputePipelines"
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

// ---------------------------------------------------------------------------
// ASTC LDR substitution helpers.
// On a host GPU without ASTC support, guest ASTC images/views are created as
// RGBA8 (UNORM or SRGB, matching the guest format) and compressed blocks are
// decoded into a transient RGBA8 staging buffer when the guest records
// vkCmdCopyBufferToImage. The staging buffer stays alive until the submitting
// fence is observed signaled.
// ---------------------------------------------------------------------------
struct AstcFormatInfo {
    int block_w = 0;
    int block_h = 0;
    bool srgb = false;
    i32 host_format = 0;
};

static bool astc_format_info(i32 format, AstcFormatInfo& out) {
    if (format < VK_FORMAT_ASTC_4X4_UNORM_BLOCK || format > VK_FORMAT_ASTC_12X12_SRGB_BLOCK) return false;
    static const int kDims[14][2] = {
        {4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6},
        {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12},
    };
    const int idx = format - VK_FORMAT_ASTC_4X4_UNORM_BLOCK;
    out.block_w = kDims[idx / 2][0];
    out.block_h = kDims[idx / 2][1];
    out.srgb = (idx & 1) != 0;
    out.host_format = out.srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    return true;
}

static bool astc_substitution_active(i32 format, AstcFormatInfo* info = nullptr) {
    if (g_state.host_astc_ldr) return false;
    AstcFormatInfo tmp{};
    if (!astc_format_info(format, tmp)) return false;
    if (info) *info = tmp;
    return true;
}

static bool find_host_visible_memory_type(VkPhysicalDevice phys, u32 type_bits, u32& out_type) {
    out_type = 0;
    if (!phys) return false;
    VkPhysicalDeviceMemoryProperties mp{};
    g_state.vk.GetPhysicalDeviceMemoryProperties(phys, &mp);
    int best = -1;
    int best_score = -1;
    for (u32 i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
        if (!(type_bits & (1u << i))) continue;
        const u32 f = mp.memoryTypes[i].propertyFlags;
        if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
        int score = 0;
        if (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) score += 4;
        if (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) score += 1;
        if (score > best_score) { best_score = score; best = static_cast<int>(i); }
    }
    if (best < 0) return false;
    out_type = static_cast<u32>(best);
    return true;
}

static void free_staging_alloc(StagingAlloc& s) {
    if (!s.device) { s = StagingAlloc{}; return; }
    if (s.mapped && s.memory && g_state.vk.UnmapMemory) g_state.vk.UnmapMemory(s.device, s.memory);
    if (s.buffer && g_state.vk.DestroyBuffer) g_state.vk.DestroyBuffer(s.device, s.buffer, nullptr);
    if (s.memory && g_state.vk.FreeMemory) g_state.vk.FreeMemory(s.device, s.memory, nullptr);
    s = StagingAlloc{};
}

static void free_staging_list(std::vector<StagingAlloc>& list) {
    for (StagingAlloc& s : list) free_staging_alloc(s);
    list.clear();
}

static void release_cmd_staging(VkCommandBuffer cmd) {
    auto it = g_state.cmd_staging.find(cmd);
    if (it == g_state.cmd_staging.end()) return;
    free_staging_list(it->second);
    g_state.cmd_staging.erase(it);
}

static void release_fence_staging(VkFence fence) {
    auto it = g_state.fence_staging.find(fence);
    if (it == g_state.fence_staging.end()) return;
    free_staging_list(it->second);
    g_state.fence_staging.erase(it);
}

static void release_all_staging() {
    for (auto& kv : g_state.cmd_staging) free_staging_list(kv.second);
    g_state.cmd_staging.clear();
    for (auto& kv : g_state.fence_staging) free_staging_list(kv.second);
    g_state.fence_staging.clear();
    free_staging_list(g_state.pending_staging);
    free_staging_list(g_state.orphan_staging);
}

// Allocates a host-visible staging buffer and keeps it mapped in
// StagingAlloc::mapped. free_staging_alloc unmaps before freeing.
static bool create_staging_alloc(VkDevice dev, u64 size, u32 usage, StagingAlloc& out,
                                 std::string& err) {
    out = StagingAlloc{};
    if (!dev || size == 0) { err = "empty staging payload"; return false; }
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = 0; // VK_SHARING_MODE_EXCLUSIVE
    VkBuffer buf = 0;
    i32 res = g_state.vk.CreateBuffer(dev, &bci, nullptr, &buf);
    if (res != VK_SUCCESS || !buf) { err = "host vkCreateBuffer failed (" + res_name(res) + ")"; return false; }
    VkMemoryRequirements req{};
    g_state.vk.GetBufferMemoryRequirements(dev, buf, &req);
    VkPhysicalDevice phys = g_state.physical_devices.empty() ? 0 : g_state.physical_devices[0];
    u32 mtype = 0;
    if (!find_host_visible_memory_type(phys, req.memoryTypeBits, mtype)) {
        g_state.vk.DestroyBuffer(dev, buf, nullptr);
        err = "no host-visible memory type for staging buffer";
        return false;
    }
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mtype;
    VkDeviceMemory mem = 0;
    res = g_state.vk.AllocateMemory(dev, &mai, nullptr, &mem);
    if (res != VK_SUCCESS || !mem) {
        g_state.vk.DestroyBuffer(dev, buf, nullptr);
        err = "host vkAllocateMemory failed (" + res_name(res) + ")";
        return false;
    }
    res = g_state.vk.BindBufferMemory(dev, buf, mem, 0);
    if (res != VK_SUCCESS) {
        g_state.vk.FreeMemory(dev, mem, nullptr);
        g_state.vk.DestroyBuffer(dev, buf, nullptr);
        err = "host vkBindBufferMemory failed (" + res_name(res) + ")";
        return false;
    }
    void* ptr = nullptr;
    res = g_state.vk.MapMemory(dev, mem, 0, req.size, 0, &ptr);
    if (res != VK_SUCCESS || !ptr) {
        g_state.vk.FreeMemory(dev, mem, nullptr);
        g_state.vk.DestroyBuffer(dev, buf, nullptr);
        err = "host vkMapMemory failed (" + res_name(res) + ")";
        return false;
    }
    out.device = dev;
    out.buffer = buf;
    out.memory = mem;
    out.size = req.size;
    out.mapped = ptr;
    out.mapped_size = req.size;
    return true;
}

static bool create_filled_staging(VkDevice dev, const std::vector<u8>& data, StagingAlloc& out,
                                  std::string& err) {
    if (data.empty()) { err = "empty staging payload"; return false; }
    if (!create_staging_alloc(dev, data.size(), VK_IMAGE_USAGE_TRANSFER_SRC_BIT, out, err)) return false;
    memcpy(out.mapped, data.data(), data.size());
    g_state.vk.UnmapMemory(dev, out.memory);
    out.mapped = nullptr;
    out.mapped_size = 0;
    g_state.astc_staging_bytes_total += data.size();
    return true;
}

// Bridge-owned (device, queue family) helper pool/fence used by deferred ASTC
// readback and upload copies, plus a free list of continuation command buffers.
static AuxRecord* find_aux(VkDevice dev, u32 family) {
    auto it = g_state.aux_records.find(std::make_pair(dev, family));
    return it == g_state.aux_records.end() ? nullptr : &it->second;
}

static bool ensure_aux(VkDevice dev, u32 family, AuxRecord*& out, std::string& err) {
    out = find_aux(dev, family);
    if (out) return true;
    if (!dev || !g_state.vk.CreateCommandPool || !g_state.vk.AllocateCommandBuffers ||
        !g_state.vk.CreateFence || !g_state.vk.DestroyCommandPool || !g_state.vk.DestroyFence) {
        err = "aux command pool/fence entry points unavailable";
        return false;
    }
    AuxRecord aux;
    aux.device = dev;
    aux.queue_family = family;
    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = family;
    i32 res = g_state.vk.CreateCommandPool(dev, &pci, nullptr, &aux.pool);
    if (res != VK_SUCCESS || !aux.pool) {
        err = "host aux vkCreateCommandPool failed (" + res_name(res) + ")";
        return false;
    }
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = aux.pool;
    ai.level = 0;
    ai.commandBufferCount = 1;
    res = g_state.vk.AllocateCommandBuffers(dev, &ai, &aux.util_cmd);
    if (res != VK_SUCCESS || !aux.util_cmd) {
        g_state.vk.DestroyCommandPool(dev, aux.pool, nullptr);
        err = "host aux vkAllocateCommandBuffers failed (" + res_name(res) + ")";
        return false;
    }
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    res = g_state.vk.CreateFence(dev, &fci, nullptr, &aux.util_fence);
    if (res != VK_SUCCESS || !aux.util_fence) {
        g_state.vk.DestroyCommandPool(dev, aux.pool, nullptr);
        err = "host aux vkCreateFence failed (" + res_name(res) + ")";
        return false;
    }
    auto ins = g_state.aux_records.emplace(std::make_pair(dev, family), std::move(aux));
    out = &ins.first->second;
    return true;
}

static bool acquire_aux_cmd(AuxRecord& aux, VkCommandBuffer& out, std::string& err) {
    out = 0;
    if (!aux.free_cmds.empty()) {
        out = aux.free_cmds.back();
        aux.free_cmds.pop_back();
        return true;
    }
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = aux.pool;
    ai.level = 0;
    ai.commandBufferCount = 1;
    i32 res = g_state.vk.AllocateCommandBuffers(aux.device, &ai, &out);
    if (res != VK_SUCCESS || !out) {
        out = 0;
        err = "host aux vkAllocateCommandBuffers failed (" + res_name(res) + ")";
        return false;
    }
    return true;
}

static void recycle_aux_cmd_ref(const AuxCmdRef& r) {
    if (!r.cmd) return;
    AuxRecord* aux = find_aux(r.device, r.queue_family);
    if (!aux) return;
    if (g_state.vk.ResetCommandBuffer) g_state.vk.ResetCommandBuffer(r.cmd, 0);
    aux->free_cmds.push_back(r.cmd);
}

static void recycle_aux_cmd(AuxRecord& aux, VkCommandBuffer cmd) {
    if (!cmd) return;
    if (g_state.vk.ResetCommandBuffer) g_state.vk.ResetCommandBuffer(cmd, 0);
    aux.free_cmds.push_back(cmd);
}

// Drops a guest command buffer's recording state before a new begin/reset.
// Any bridge-owned continuation segments that were never submitted are reset
// and returned to the aux free list.
static void discard_cmd_record(VkCommandBuffer cmd) {
    auto it = g_state.cmd_records.find(cmd);
    if (it == g_state.cmd_records.end()) return;
    CmdRecordState rs = std::move(it->second);
    g_state.cmd_records.erase(it);
    for (const CmdSegment& seg : rs.segments) {
        if (!seg.marker && seg.owns_cmd) {
            AuxCmdRef r;
            r.device = rs.device;
            r.queue_family = rs.queue_family;
            r.cmd = seg.host_cmd;
            recycle_aux_cmd_ref(r);
        }
    }
}

static void release_fence_cmds(VkFence fence) {
    auto it = g_state.fence_cmds.find(fence);
    if (it == g_state.fence_cmds.end()) return;
    std::vector<AuxCmdRef> refs = std::move(it->second);
    g_state.fence_cmds.erase(it);
    for (const AuxCmdRef& r : refs) recycle_aux_cmd_ref(r);
}

static void release_pending_cmds() {
    std::vector<AuxCmdRef> refs = std::move(g_state.pending_cmds);
    g_state.pending_cmds.clear();
    for (const AuxCmdRef& r : refs) recycle_aux_cmd_ref(r);
}

static void release_all_cmds() {
    for (auto& kv : g_state.fence_cmds) {
        for (const AuxCmdRef& r : kv.second) recycle_aux_cmd_ref(r);
    }
    g_state.fence_cmds.clear();
    release_pending_cmds();
    g_state.cmd_records.clear();
}

static void release_all_aux() {
    release_all_cmds();
    for (auto& kv : g_state.aux_records) {
        AuxRecord& aux = kv.second;
        free_staging_alloc(aux.readback);
        if (aux.util_fence && g_state.vk.DestroyFence) g_state.vk.DestroyFence(aux.device, aux.util_fence, nullptr);
        if (aux.pool && g_state.vk.DestroyCommandPool) g_state.vk.DestroyCommandPool(aux.device, aux.pool, nullptr);
        aux = AuxRecord{};
    }
    g_state.aux_records.clear();
}

static bool ensure_readback_buffer(AuxRecord& aux, u64 size, std::string& err) {
    if (aux.readback.buffer && aux.readback.size >= size && aux.readback.mapped) return true;
    free_staging_alloc(aux.readback);
    return create_staging_alloc(aux.device, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, aux.readback, err);
}

static bool begin_aux_util_cmd(AuxRecord& aux, VkCommandBuffer& out, std::string& err) {
    out = aux.util_cmd;
    i32 res = g_state.vk.ResetCommandBuffer(out, 0);
    if (res != VK_SUCCESS) { err = "host util vkResetCommandBuffer failed (" + res_name(res) + ")"; return false; }
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    res = g_state.vk.BeginCommandBuffer(out, &bi);
    if (res != VK_SUCCESS) { err = "host util vkBeginCommandBuffer failed (" + res_name(res) + ")"; return false; }
    return true;
}

static i32 submit_wait_aux_cmd(AuxRecord& aux, VkQueue queue, VkCommandBuffer cmd, std::string& err) {
    i32 res = g_state.vk.ResetFences(aux.device, 1, &aux.util_fence);
    if (res != VK_SUCCESS) { err = "host util vkResetFences failed (" + res_name(res) + ")"; return res; }
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    res = g_state.vk.QueueSubmit(queue, 1, &si, aux.util_fence);
    if (res != VK_SUCCESS) { err = "host util vkQueueSubmit failed (" + res_name(res) + ")"; return res; }
    res = g_state.vk.WaitForFences(aux.device, 1, &aux.util_fence, 1, VK_WHOLE_SIZE);
    if (res != VK_SUCCESS) { err = "host util vkWaitForFences failed (" + res_name(res) + ")"; return res; }
    return VK_SUCCESS;
}

// Decides at record time whether a guest buffer range can be read directly from
// CPU-visible memory. Device-local allocations are only readable after earlier
// GPU commands in the command buffer have executed, so their ASTC copies must be
// deferred to submit time.
static bool buffer_span_cpu_readable(VkDevice dev, VkBuffer buf, u64 offset, u64 size,
                                     std::string& reason) {
    auto bit = g_state.buffers.find(buf);
    if (bit == g_state.buffers.end() || bit->second.device != dev) {
        reason = "source VkBuffer is not tracked for this device";
        return false;
    }
    const BufferRecord& br = bit->second;
    if (offset > br.size || size > br.size - offset) {
        reason = "buffer range " + std::to_string(offset) + "+" + std::to_string(size) +
                 " exceeds buffer size " + std::to_string(br.size);
        return false;
    }
    if (!br.memory) { reason = "source VkBuffer has no bound memory"; return false; }
    const size_t mi = allocation_index(br.memory);
    if (mi == static_cast<size_t>(-1) || g_state.allocations[mi].device != dev) {
        reason = "source VkBuffer is bound to an unknown VkDeviceMemory";
        return false;
    }
    const MemoryRecord& mr = g_state.allocations[mi];
    const u64 abs = br.memory_offset + offset;
    if (abs > mr.size || size > mr.size - abs) {
        reason = "source VkBuffer binding exceeds allocation size";
        return false;
    }
    if (mr.host_mapped && mr.host_base) return true;
    if (mr.guest_mapped && abs >= mr.map_offset && abs + size <= mr.map_offset + mr.map_size) return true;
    if (mr.host_visible) return true;
    reason = "memoryTypeIndex=" + std::to_string(mr.type_index) + " is device-local (not host-visible)";
    return false;
}

// Reads a byte range out of a guest VkBuffer using the bridge's own buffer and
// memory bookkeeping. The buffer may currently be unmapped (typical texture
// upload pattern: map -> fill -> flush -> unmap -> copy); in that case the
// device memory is mapped on the host temporarily for the read.
static bool read_guest_buffer_range(VkDevice dev, VkBuffer buf, u64 offset, u64 size,
                                    std::vector<u8>& out, std::string& err) {
    out.clear();
    auto bit = g_state.buffers.find(buf);
    if (bit == g_state.buffers.end() || bit->second.device != dev) {
        err = "source VkBuffer is not tracked for this device";
        return false;
    }
    const BufferRecord& br = bit->second;
    if (offset > br.size || size > br.size - offset) {
        err = "buffer range " + std::to_string(offset) + "+" + std::to_string(size) +
              " exceeds buffer size " + std::to_string(br.size);
        return false;
    }
    if (!br.memory) { err = "source VkBuffer has no bound memory"; return false; }
    const size_t mi = allocation_index(br.memory);
    if (mi == static_cast<size_t>(-1) || g_state.allocations[mi].device != dev) {
        err = "source VkBuffer is bound to an unknown VkDeviceMemory";
        return false;
    }
    MemoryRecord& mr = g_state.allocations[mi];
    const u64 abs = br.memory_offset + offset;
    if (abs > mr.size || size > mr.size - abs) {
        err = "source VkBuffer binding exceeds allocation size";
        return false;
    }
    out.resize(static_cast<size_t>(size));
    if (mr.guest_mapped && abs >= mr.map_offset && abs + size <= mr.map_offset + mr.map_size) {
        if (!guest_read_chunked(mr.guest_addr + (abs - mr.map_offset), out.data(), size)) {
            err = "could not read guest mirror for source buffer";
            out.clear();
            return false;
        }
        return true;
    }
    if (mr.host_mapped && mr.host_base) {
        memcpy(out.data(), static_cast<const u8*>(mr.host_base) + abs, static_cast<size_t>(size));
        return true;
    }
    void* ptr = nullptr;
    i32 mres = g_state.vk.MapMemory(dev, mr.handle, 0, mr.size, 0, &ptr);
    if (mres != VK_SUCCESS || !ptr) {
        err = "temporary host vkMapMemory failed (" + res_name(mres) + ")";
        out.clear();
        return false;
    }
    memcpy(out.data(), static_cast<const u8*>(ptr) + abs, static_cast<size_t>(size));
    g_state.vk.UnmapMemory(dev, mr.handle);
    return true;
}

struct AstcRegionGeom {
    int bw = 0, bh = 0;
    u32 blocks_x = 0, blocks_y = 0, layers = 0;
    u32 mip = 0, mip_w = 0, mip_h = 0, mip_d = 0;
    u32 x0 = 0, y0 = 0, z0 = 0, rw = 0, rh = 0, rd = 0;
    u64 row_pitch = 0, layer_stride = 0, needed = 0;
};

static bool astc_region_geometry(const ImageRecord& ir, const VkBufferImageCopy& reg,
                                 AstcRegionGeom& g, std::string& err) {
    g = AstcRegionGeom{};
    const int bw = ir.block_w, bh = ir.block_h;
    if (bw <= 0 || bh <= 0 || !ir.astc) { err = "invalid ASTC image record"; return false; }
    if (reg.imageSubresource.aspectMask != 1 /* VK_IMAGE_ASPECT_COLOR_BIT */) {
        err = "unexpected aspectMask for ASTC image";
        return false;
    }
    const u32 mip = reg.imageSubresource.mipLevel;
    if (mip >= ir.mip_levels) { err = "mip level out of range"; return false; }
    const u32 mip_w = std::max(1u, ir.extent.width >> mip);
    const u32 mip_h = std::max(1u, ir.extent.height >> mip);
    const u32 mip_d = std::max(1u, ir.extent.depth >> mip);
    const u32 x0 = static_cast<u32>(std::max(0, reg.imageOffset.x));
    const u32 y0 = static_cast<u32>(std::max(0, reg.imageOffset.y));
    const u32 z0 = static_cast<u32>(std::max(0, reg.imageOffset.z));
    const u32 rw = reg.imageExtent.width, rh = reg.imageExtent.height,
              rd = reg.imageExtent.depth ? reg.imageExtent.depth : 1;
    if (rw == 0 || rh == 0 || rd == 0 || x0 + rw > mip_w || y0 + rh > mip_h || z0 + rd > mip_d) {
        err = "copy region outside mip extent";
        return false;
    }
    const u32 layers = std::max(1u, reg.imageSubresource.layerCount);
    if (reg.imageSubresource.baseArrayLayer + layers > ir.array_layers) {
        err = "copy region layer range outside image";
        return false;
    }
    g.bw = bw; g.bh = bh;
    g.mip = mip; g.mip_w = mip_w; g.mip_h = mip_h; g.mip_d = mip_d;
    g.x0 = x0; g.y0 = y0; g.z0 = z0; g.rw = rw; g.rh = rh; g.rd = rd;
    g.layers = layers;
    g.blocks_x = (rw + static_cast<u32>(bw) - 1) / static_cast<u32>(bw);
    g.blocks_y = (rh + static_cast<u32>(bh) - 1) / static_cast<u32>(bh);
    g.row_pitch = reg.bufferRowLength
                      ? static_cast<u64>((reg.bufferRowLength + bw - 1) / bw) * 16ull
                      : static_cast<u64>(g.blocks_x) * 16ull;
    g.layer_stride = reg.bufferImageHeight
                         ? g.row_pitch * static_cast<u64>((reg.bufferImageHeight + bh - 1) / bh)
                         : g.row_pitch * static_cast<u64>(g.blocks_y);
    g.needed = static_cast<u64>(g.blocks_y - 1) * g.row_pitch + static_cast<u64>(g.blocks_x) * 16ull;
    return true;
}

static bool compute_astc_source_span(const ImageRecord& ir,
                                     const std::vector<VkBufferImageCopy>& regions,
                                     u64& span_offset, u64& span_size, std::string& err) {
    if (regions.empty()) { err = "no copy regions"; return false; }
    u64 min_off = ~0ull, max_end = 0;
    for (size_t i = 0; i < regions.size(); ++i) {
        AstcRegionGeom g;
        std::string gerr;
        if (!astc_region_geometry(ir, regions[i], g, gerr)) {
            err = "region " + std::to_string(i) + ": " + gerr;
            return false;
        }
        for (u32 layer = 0; layer < g.layers; ++layer) {
            const u64 off = regions[i].bufferOffset + g.layer_stride * layer;
            if (off < min_off) min_off = off;
            if (off + g.needed > max_end) max_end = off + g.needed;
        }
    }
    if (min_off == ~0ull || max_end <= min_off) { err = "empty ASTC source span"; return false; }
    span_offset = min_off & ~3ull;
    span_size = ((max_end + 3ull) & ~3ull) - span_offset;
    return true;
}

// Decode one ASTC-substituted vkCmdCopyBufferToImage region into RGBA8 staging
// data laid out as full mip levels (one after another per array layer). When
// raw_span is non-null the source block bytes come from the span read back from
// GPU memory at submit time instead of from read_guest_buffer_range().
// Regenerate an ASTC-substituted image's mip level from the cached RGBA8 base
// level by iterative 2x2 box filtering (NOTES 19.37).
static bool astc_mip_from_base(const AstcBaseImage& base, u32 mw, u32 mh, std::vector<u8>& out) {
    if (base.w == 0 || base.h == 0 || base.rgba.size() < static_cast<size_t>(base.w) * base.h * 4) return false;
    if (mw == 0 || mh == 0 || mw > base.w || mh > base.h) return false;
    std::vector<u8> cur = base.rgba;
    u32 cw = base.w, ch = base.h;
    while (cw > mw || ch > mh) {
        u32 nw = (cw > 1) ? std::max<u32>(1, cw / 2) : 1;
        u32 nh = (ch > 1) ? std::max<u32>(1, ch / 2) : 1;
        std::vector<u8> nxt(static_cast<size_t>(nw) * nh * 4, 0);
        for (u32 y = 0; y < nh; ++y) {
            for (u32 x = 0; x < nw; ++x) {
                u32 x0 = std::min<u32>(cw - 1, x * 2), x1 = std::min<u32>(cw - 1, x * 2 + 1);
                u32 y0 = std::min<u32>(ch - 1, y * 2), y1 = std::min<u32>(ch - 1, y * 2 + 1);
                for (int c = 0; c < 4; ++c) {
                    u32 sum = cur[(static_cast<size_t>(y0) * cw + x0) * 4 + c] +
                              cur[(static_cast<size_t>(y0) * cw + x1) * 4 + c] +
                              cur[(static_cast<size_t>(y1) * cw + x0) * 4 + c] +
                              cur[(static_cast<size_t>(y1) * cw + x1) * 4 + c];
                    nxt[(static_cast<size_t>(y) * nw + x) * 4 + c] = static_cast<u8>((sum + 2) / 4);
                }
            }
        }
        cur.swap(nxt);
        cw = nw;
        ch = nh;
    }
    if (cw != mw || ch != mh) return false;
    out = std::move(cur);
    return true;
}

static bool decode_astc_region(VkDevice dev, const ImageRecord& ir, VkBuffer src_buffer,
                               const VkBufferImageCopy& reg,
                               std::vector<u8>& staging, std::vector<VkBufferImageCopy>& host_regions,
                               std::string& err,
                               const u8* raw_span = nullptr, u64 raw_base = 0, u64 raw_size = 0) {
    AstcRegionGeom g;
    if (!astc_region_geometry(ir, reg, g, err)) return false;
    const int bw = g.bw, bh = g.bh;
    const u32 mip = g.mip, mip_w = g.mip_w, mip_h = g.mip_h;
    const u32 x0 = g.x0, y0 = g.y0, rw = g.rw, rh = g.rh, rd = g.rd, layers = g.layers;
    const u32 blocks_x = g.blocks_x, blocks_y = g.blocks_y;
    const u64 row_pitch = g.row_pitch, layer_stride = g.layer_stride, needed = g.needed;

    const u64 level_bytes = static_cast<u64>(mip_w) * mip_h * 4ull;
    const size_t base = staging.size();
    const bool partial = (x0 != 0 || y0 != 0 || rw != mip_w || rh != mip_h || rd != 1 || g.z0 != 0);
    if (partial) {
        // The staging buffer only carries the decoded region at its final
        // position; unsupplied texels are zero. Full-level copies (the normal
        // path for asset uploads) are exact.
        vkb_logf("VKBRIDGE", "WARNING ASTC partial-level copy (offset=%u,%u extent=%ux%u mip=%ux%u) is zero-padded",
                 x0, y0, rw, rh, mip_w, mip_h);
    }
    staging.resize(base + static_cast<size_t>(level_bytes) * layers, 0);
    u8 block_rgba[12 * 12 * 4];
    for (u32 layer = 0; layer < layers; ++layer) {
        const u64 src_off = reg.bufferOffset + layer_stride * layer;
        std::vector<u8> src;
        const u8* src_ptr = nullptr;
        if (raw_span) {
            if (src_off < raw_base || src_off + needed > raw_base + raw_size) {
                err = "ASTC source span does not cover region layer " + std::to_string(layer);
                return false;
            }
            src_ptr = raw_span + (src_off - raw_base);
        } else {
            if (!read_guest_buffer_range(dev, src_buffer, src_off, needed, src, err)) return false;
            src_ptr = src.data();
        }
        u8* level_dst = staging.data() + base + level_bytes * layer;
        for (u32 by = 0; by < blocks_y; ++by) {
            for (u32 bx = 0; bx < blocks_x; ++bx) {
                const u8* src_block = src_ptr + static_cast<size_t>(by * row_pitch + static_cast<u64>(bx) * 16ull);
                const bool ok = basisu::astc::decompress(block_rgba, src_block, ir.srgb, bw, bh);
                g_state.astc_blocks_decoded_total++;
                if (!ok) {
                    g_state.astc_decode_failures_total++;
                    static int magenta_on = -1;
                    if (magenta_on < 0) {
                        const char* e = getenv("PB_ASTC_MAGENTA");
                        magenta_on = (!e || e[0] != '0') ? 1 : 0;
                    }
                    if (magenta_on) {
                        // Diagnostic (NOTES 19.36): rejected blocks were zero-filled
                        // (black); fill them opaque magenta RGBA (255,0,255,255) so
                        // textures using them show up visibly in the frame.
                        for (size_t px = 0; px < sizeof(block_rgba) / 4; ++px) {
                            block_rgba[px * 4 + 0] = 0xFF;
                            block_rgba[px * 4 + 1] = 0x00;
                            block_rgba[px * 4 + 2] = 0xFF;
                            block_rgba[px * 4 + 3] = 0xFF;
                        }
                    } else {
                        memset(block_rgba, 0, sizeof(block_rgba));
                    }
                }
                const u32 px = x0 + bx * static_cast<u32>(bw);
                const u32 py = y0 + by * static_cast<u32>(bh);
                const u32 copy_w = std::min<u32>(static_cast<u32>(bw), std::min(rw - bx * static_cast<u32>(bw), mip_w - px));
                const u32 copy_h = std::min<u32>(static_cast<u32>(bh), std::min(rh - by * static_cast<u32>(bh), mip_h - py));
                for (u32 row = 0; row < copy_h; ++row) {
                    memcpy(level_dst + (static_cast<u64>(py + row) * mip_w + px) * 4ull,
                           block_rgba + static_cast<size_t>(row * bw * 4), static_cast<size_t>(copy_w) * 4);
                }
            }
        }
        VkBufferImageCopy hr{};
        hr.bufferOffset = base + level_bytes * layer;
        hr.bufferRowLength = mip_w;
        hr.bufferImageHeight = mip_h;
        hr.imageSubresource.aspectMask = 1;
        hr.imageSubresource.mipLevel = mip;
        hr.imageSubresource.baseArrayLayer = reg.imageSubresource.baseArrayLayer + layer;
        hr.imageSubresource.layerCount = 1;
        hr.imageOffset = {0, 0, 0};
        hr.imageExtent = {mip_w, mip_h, 1};
        host_regions.push_back(hr);
    }
    g_state.astc_copies_decoded_total++;
    return true;
}

// Records a state-setting command for replay into continuation segments.
static void record_state_op(VkCommandBuffer guest_cmd, CmdStateOp&& op) {
    auto it = g_state.cmd_records.find(guest_cmd);
    if (it == g_state.cmd_records.end() || !it->second.recording) return;
    it->second.state_ops.push_back(std::move(op));
}

// Re-emits recorded pipeline/descriptor/dynamic state into a continuation
// command buffer after a deferred-ASTC split. Host command buffers do not
// inherit state from the previous segment.
static void replay_cmd_state(const CmdRecordState& rs, VkCommandBuffer dst) {
    for (const CmdStateOp& op : rs.state_ops) {
        switch (op.kind) {
        case CmdStateOp::BindPipeline:
            if (g_state.vk.CmdBindPipeline) g_state.vk.CmdBindPipeline(dst, op.bind_point, op.pipeline);
            break;
        case CmdStateOp::BindDescriptorSets:
            if (g_state.vk.CmdBindDescriptorSets) {
                g_state.vk.CmdBindDescriptorSets(dst, op.bind_point, op.layout, op.first,
                                                 static_cast<u32>(op.sets.size()),
                                                 op.sets.empty() ? nullptr : op.sets.data(),
                                                 static_cast<u32>(op.dyn.size()),
                                                 op.dyn.empty() ? nullptr : op.dyn.data());
            }
            break;
        case CmdStateOp::PushConstants:
            if (g_state.vk.CmdPushConstants) {
                g_state.vk.CmdPushConstants(dst, op.layout, op.first,
                                            static_cast<u32>(op.offset),
                                            static_cast<u32>(op.data.size()),
                                            op.data.empty() ? nullptr : op.data.data());
            }
            break;
        case CmdStateOp::BindVertexBuffers:
            if (g_state.vk.CmdBindVertexBuffers) {
                g_state.vk.CmdBindVertexBuffers(dst, op.first,
                                                static_cast<u32>(op.buffers.size()),
                                                op.buffers.empty() ? nullptr : op.buffers.data(),
                                                op.offsets.empty() ? nullptr : op.offsets.data());
            }
            break;
        case CmdStateOp::BindIndexBuffer:
            if (g_state.vk.CmdBindIndexBuffer) g_state.vk.CmdBindIndexBuffer(dst, op.buffer, op.offset, op.index_type);
            break;
        case CmdStateOp::SetViewport:
            if (g_state.vk.CmdSetViewport) {
                g_state.vk.CmdSetViewport(dst, op.first, static_cast<u32>(op.viewports.size()),
                                          op.viewports.empty() ? nullptr : op.viewports.data());
            }
            break;
        case CmdStateOp::SetScissor:
            if (g_state.vk.CmdSetScissor) {
                g_state.vk.CmdSetScissor(dst, op.first, static_cast<u32>(op.scissors.size()),
                                         op.scissors.empty() ? nullptr : op.scissors.data());
            }
            break;
        }
    }
}

// Ends the currently recording host segment, appends a deferred-ASTC marker,
// and starts a bridge-owned continuation segment with replayed state.
static bool split_for_deferred_astc(VkCommandBuffer guest_cmd, PendingAstcCopy&& copy,
                                    std::string& err) {
    CmdRecordState& rs = cmd_record(guest_cmd);
    if (rs.failed) { err = "command buffer is already in a failed recording state"; return false; }
    if (rs.in_render_pass) { err = "ASTC copy inside an active render pass cannot be split"; return false; }
    AuxRecord* aux = nullptr;
    if (!ensure_aux(copy.device, copy.queue_family, aux, err)) return false;
    VkCommandBuffer next = 0;
    if (!acquire_aux_cmd(*aux, next, err)) return false;
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = 0; // may be re-submitted if the guest re-submits without re-recording
    i32 res = g_state.vk.BeginCommandBuffer(next, &bi);
    if (res != VK_SUCCESS) {
        recycle_aux_cmd(*aux, next);
        err = "host continuation vkBeginCommandBuffer failed (" + res_name(res) + ")";
        return false;
    }
    res = g_state.vk.EndCommandBuffer(rs.active);
    if (res != VK_SUCCESS) {
        g_state.vk.EndCommandBuffer(next);
        recycle_aux_cmd(*aux, next);
        err = "host vkEndCommandBuffer(prefix) failed (" + res_name(res) + ")";
        return false;
    }
    CmdSegment marker;
    marker.marker = true;
    marker.astc = std::move(copy);
    rs.segments.push_back(std::move(marker));
    CmdSegment cont;
    cont.marker = false;
    cont.host_cmd = next;
    cont.owns_cmd = true;
    rs.segments.push_back(cont);
    rs.active = next;
    rs.has_marker = true;
    replay_cmd_state(rs, next);
    return true;
}

// Runs between prefix and continuation submissions: copies the deferred ASTC
// source span to a host-visible readback buffer, waits, decodes on CPU, then
// records and waits on a host copy into the substituted RGBA8 destination.
static bool execute_deferred_astc(VkQueue queue, const PendingAstcCopy& m, std::string& err) {
    AuxRecord* aux = nullptr;
    if (!ensure_aux(m.device, m.queue_family, aux, err)) return false;
    if (!ensure_readback_buffer(*aux, m.span_size, err)) return false;
    VkCommandBuffer cmd = 0;
    if (!begin_aux_util_cmd(*aux, cmd, err)) return false;
    // Make earlier GPU writes (compute dispatches and buffer fills recorded in
    // the prefix segment) available to the transfer read even though the prefix
    // was submitted separately.
    VkMemoryBarrier pre{};
    pre.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    pre.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    pre.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    g_state.vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &pre,
                                  0, nullptr, 0, nullptr);
    VkBufferCopy bc{};
    bc.srcOffset = m.span_offset;
    bc.dstOffset = 0;
    bc.size = m.span_size;
    g_state.vk.CmdCopyBuffer(cmd, m.src_buffer, aux->readback.buffer, 1, &bc);
    i32 res = g_state.vk.EndCommandBuffer(cmd);
    if (res != VK_SUCCESS) { err = "readback vkEndCommandBuffer failed (" + res_name(res) + ")"; return false; }
    res = submit_wait_aux_cmd(*aux, queue, cmd, err);
    if (res != VK_SUCCESS) return false;
    VkMappedMemoryRange mr{};
    mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    mr.memory = aux->readback.memory;
    mr.offset = 0;
    mr.size = VK_WHOLE_SIZE;
    if (g_state.vk.InvalidateMappedMemoryRanges) g_state.vk.InvalidateMappedMemoryRanges(m.device, 1, &mr);
    const u8* raw = static_cast<const u8*>(aux->readback.mapped);
    if (!raw) { err = "readback staging buffer is not mapped"; return false; }
    {
        std::string sample;
        char hb[4];
        const u64 n = std::min<u64>(m.span_size, 32);
        for (u64 i = 0; i < n; ++i) {
            snprintf(hb, sizeof(hb), "%02x", raw[i]);
            sample += hb;
        }
        vkb_logf("VKBRIDGE",
                 "deferred ASTC readback: src=0x%llx dst=0x%llx span=%llu+%llu first=%s regions=%zu",
                 static_cast<unsigned long long>(m.src_buffer),
                 static_cast<unsigned long long>(m.dst_image),
                 static_cast<unsigned long long>(m.span_offset),
                 static_cast<unsigned long long>(m.span_size), sample.c_str(), m.regions.size());
    }
    {
        // Diagnostic (NOTES 19.36): regions[0] geometry + first 16 source bytes
        // at regions[0].bufferOffset (relative to the readback span) to check
        // the offset/stride used for ASTC block reads. Throttled to 96 lines.
        static int region_logs = 0;
        if (region_logs < 96 && !m.regions.empty()) {
            region_logs++;
            const VkBufferImageCopy& r0 = m.regions[0];
            char hex16[40];
            hex16[0] = '\0';
            if (r0.bufferOffset >= m.span_offset &&
                r0.bufferOffset - m.span_offset + 16 <= m.span_size) {
                const u8* p0 = raw + (r0.bufferOffset - m.span_offset);
                for (int i = 0; i < 16; ++i) snprintf(hex16 + i * 2, 3, "%02x", p0[i]);
            } else {
                snprintf(hex16, sizeof(hex16), "(out of span)");
            }
            vkb_logf("VKBRIDGE",
                     "ASTC region[0]: dst=0x%llx fmt=%d(host %d) imgExtent=%ux%ux%u mips=%u astc=%dx%d "
                     "bufferOffset=%llu bufferRowLength=%u bufferImageHeight=%u mip=%u layer=%u/%u "
                     "extent=%ux%ux%u span=%llu+%llu src16=%s",
                     static_cast<unsigned long long>(m.dst_image), m.image.guest_format,
                     m.image.host_format, m.image.extent.width, m.image.extent.height,
                     m.image.extent.depth, m.image.mip_levels, m.image.block_w, m.image.block_h,
                     static_cast<unsigned long long>(r0.bufferOffset), r0.bufferRowLength,
                     r0.bufferImageHeight, r0.imageSubresource.mipLevel,
                     r0.imageSubresource.baseArrayLayer, r0.imageSubresource.layerCount,
                     r0.imageExtent.width, r0.imageExtent.height, r0.imageExtent.depth,
                     static_cast<unsigned long long>(m.span_offset),
                     static_cast<unsigned long long>(m.span_size), hex16);
        }
    }
    const u64 fail_before = g_state.astc_decode_failures_total;

    std::vector<u8> staging_data;
    std::vector<VkBufferImageCopy> host_regions;
    for (size_t ri = 0; ri < m.regions.size(); ++ri) {
        const u64 f0 = g_state.astc_decode_failures_total;
        const size_t hr_before = host_regions.size();
        std::string rerr;
        if (!decode_astc_region(m.device, m.image, m.src_buffer, m.regions[ri], staging_data,
                                host_regions, rerr, raw, m.span_offset, m.span_size)) {
            err = "region " + std::to_string(ri) + ": " + rerr;
            return false;
        }
        const u64 region_fails = g_state.astc_decode_failures_total - f0;
        const u32 rmip = m.regions[ri].imageSubresource.mipLevel;
        static int mip_fallback_on = -1;
        if (mip_fallback_on < 0) {
            const char* e = getenv("PB_ASTC_MIP_FALLBACK");
            mip_fallback_on = (!e || e[0] != '0') ? 1 : 0;
        }
        if (mip_fallback_on && region_fails && rmip > 0 && host_regions.size() > hr_before) {
            auto bit = g_state.astc_base.find(m.dst_image);
            const VkBufferImageCopy& hr = host_regions[hr_before];
            std::vector<u8> gen;
            if (bit != g_state.astc_base.end() &&
                astc_mip_from_base(bit->second, hr.bufferRowLength, hr.bufferImageHeight, gen) &&
                hr.bufferOffset + gen.size() <= staging_data.size()) {
                memcpy(staging_data.data() + hr.bufferOffset, gen.data(), gen.size());
                static int fallback_logs = 0;
                if (fallback_logs < 40) {
                    fallback_logs++;
                    size_t gnz = 0;
                    const size_t gtotal = gen.size() / 4;
                    for (size_t pi = 0; pi < gtotal; ++pi) if (gen[pi * 4 + 3]) gnz++;
                    vkb_logf("VKBRIDGE", "ASTC mip fallback: dst=0x%llx mip=%u %ux%u regenerated from base "
                                         "%ux%u (%llu invalid block(s)); gen nonzeroAlpha=%zu/%zu",
                             static_cast<unsigned long long>(m.dst_image), rmip,
                             hr.bufferRowLength, hr.bufferImageHeight, bit->second.w, bit->second.h,
                             static_cast<unsigned long long>(region_fails), gnz, gtotal);
                }
            }
        }
    }
    const u64 fail_delta = g_state.astc_decode_failures_total - fail_before;
    if (fail_delta) {
        vkb_logf("VKBRIDGE", "deferred ASTC decode: %llu block(s) rejected by decoder for dst=0x%llx",
                 static_cast<unsigned long long>(fail_delta),
                 static_cast<unsigned long long>(m.dst_image));
    }
    StagingAlloc sa;
    if (!create_filled_staging(m.device, staging_data, sa, err)) return false;
    if (!begin_aux_util_cmd(*aux, cmd, err)) {
        free_staging_alloc(sa);
        return false;
    }
    g_state.vk.CmdCopyBufferToImage(cmd, sa.buffer, m.dst_image, m.dst_layout,
                                    static_cast<u32>(host_regions.size()), host_regions.data());
    res = g_state.vk.EndCommandBuffer(cmd);
    if (res == VK_SUCCESS) res = submit_wait_aux_cmd(*aux, queue, cmd, err);
    else err = "upload vkEndCommandBuffer failed (" + res_name(res) + ")";
    free_staging_alloc(sa);
    if (res != VK_SUCCESS) return false;
    g_state.astc_deferred_uploads_total++;
    return true;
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pPropertyCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_phys(phys)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unknown VkPhysicalDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::string layer;
    const char* layer_c = nullptr;
    if (player) {
        if (!g_cstr(player, layer)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pLayerName]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        layer_c = layer.c_str();
    }
    if (!pprops) {
        u32 cnt = 0;
        i32 res = g_state.vk.EnumerateDeviceExtensionProperties(phys, layer_c, &cnt, nullptr);
        if (res == VK_SUCCESS) g_write_u32(pcount, cnt);
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + "; host device extension count=" +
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pPropertyCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (cap == 0) {
        u32 total = 0;
        i32 qres = g_state.vk.EnumerateDeviceExtensionProperties(phys, layer_c, &total, nullptr);
        if (qres != VK_SUCCESS) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(qres) + " (capacity=0) [bridge]");
            return ret_i32(qres);
        }
        g_write_u32(pcount, 0);
        i32 out_res = total > 0 ? VK_INCOMPLETE : VK_SUCCESS;
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(out_res) + "; wrote 0/" + std::to_string(total) +
                 " entries (capacity=0) [bridge]");
        return ret_i32(out_res);
    }
    std::vector<VkExtensionProperties> buf(cap);
    memset(buf.data(), 0, buf.size() * sizeof(VkExtensionProperties));
    u32 cnt = cap;
    i32 res = g_state.vk.EnumerateDeviceExtensionProperties(phys, layer_c, &cnt, buf.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + " (capacity=" + std::to_string(cap) + ") [bridge]");
        return ret_i32(res);
    }
    u32 written = std::min(cnt, cap);
    if (written > 0 && !g_write_bytes(pprops, buf.data(), written * sizeof(VkExtensionProperties))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pProperties]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(pcount, written);
    bool has_swapchain = false;
    for (u32 i = 0; i < written; ++i) {
        if (strncmp(buf[i].extensionName, "VK_KHR_swapchain", 256) == 0) has_swapchain = true;
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pSupported]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_phys(phys) || !known_surface(surface)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unknown physical device or surface handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    BOOL32 supported = 0;
    i32 res = g_state.vk.GetPhysicalDeviceSurfaceSupportKHR(phys, family, surface, &supported);
    if (res == VK_SUCCESS) g_write_u32(psupported, supported);
    VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + "; queueFamilyIndex=" + std::to_string(family) +
             " supported=" + (supported ? "1" : "0") + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_get_surface_capabilities(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const VkSurfaceKHR surface = a[1];
    const u64 pcaps = a[2];
    if (!phys || !surface || !pcaps) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pSurfaceCapabilities]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_phys(phys) || !known_surface(surface)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unknown physical device or surface handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkSurfaceCapabilitiesKHR caps{};
    i32 res = g_state.vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps);
    if (res == VK_SUCCESS) {
        // Optional diagnostic: let the game render its full design resolution
        // (e.g. 2400x1080) even when the desktop/window is smaller. Both the
        // reported currentExtent and the swapchain extent then use that size;
        // the presented image is clipped to the window by the compositor.
        static bool have_override = false;
        static u32 ow = 0, oh = 0;
        if (!have_override) {
            have_override = true;
            const char* ew = getenv("PB_SURFACE_W");
            const char* eh = getenv("PB_SURFACE_H");
            if (ew && *ew) { long v = atol(ew); if (v >= 320 && v <= 8192) ow = static_cast<u32>(v); }
            if (eh && *eh) { long v = atol(eh); if (v >= 240 && v <= 8192) oh = static_cast<u32>(v); }
        }
        if (ow && oh) {
            caps.currentExtent = {ow, oh};
            if (caps.minImageExtent.width > ow) caps.minImageExtent.width = ow;
            if (caps.minImageExtent.height > oh) caps.minImageExtent.height = oh;
            if (caps.maxImageExtent.width < ow) caps.maxImageExtent.width = ow;
            if (caps.maxImageExtent.height < oh) caps.maxImageExtent.height = oh;
        }
    }
    if (res == VK_SUCCESS && !g_write_bytes(pcaps, &caps, sizeof(caps))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pSurfaceCapabilities]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    char extbuf[160];
    snprintf(extbuf, sizeof(extbuf),
             "currentExtent=%ux%u minImageExtent=%ux%u maxImageExtent=%ux%u",
             caps.currentExtent.width, caps.currentExtent.height,
             caps.minImageExtent.width, caps.minImageExtent.height,
             caps.maxImageExtent.width, caps.maxImageExtent.height);
    VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pSurfaceFormatCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_phys(phys) || !known_surface(surface)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unknown physical device or surface handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!pformats) {
        u32 cnt = 0;
        i32 res = g_state.vk.GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &cnt, nullptr);
        if (res == VK_SUCCESS) g_write_u32(pcount, cnt);
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + "; count=" + std::to_string(cnt) + " [bridge]");
        return ret_i32(res);
    }
    u32 cap = 0;
    if (!g_read_u32(pcount, cap)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pSurfaceFormatCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (cap == 0) {
        u32 total = 0;
        i32 qres = g_state.vk.GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &total, nullptr);
        if (qres != VK_SUCCESS) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(qres) + " (capacity=0) [bridge]");
            return ret_i32(qres);
        }
        g_write_u32(pcount, 0);
        i32 out_res = total > 0 ? VK_INCOMPLETE : VK_SUCCESS;
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(out_res) + "; wrote 0/" + std::to_string(total) +
                 " formats (capacity=0) [bridge]");
        return ret_i32(out_res);
    }
    std::vector<VkSurfaceFormatKHR> buf(cap);
    memset(buf.data(), 0, buf.size() * sizeof(VkSurfaceFormatKHR));
    u32 cnt = cap;
    i32 res = g_state.vk.GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &cnt, buf.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + " (capacity=" + std::to_string(cap) + ") [bridge]");
        return ret_i32(res);
    }
    u32 written = std::min(cnt, cap);
    if (written > 0 && !g_write_bytes(pformats, buf.data(), written * sizeof(VkSurfaceFormatKHR))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pSurfaceFormats]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(pcount, written);
    std::string fmts;
    for (u32 i = 0; i < written; ++i) {
        if (i) fmts += ", ";
        fmts += "{" + fmt_format(buf[i].format) + ", colorSpace=" + std::to_string(buf[i].colorSpace) + "}";
    }
    VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + "; wrote " + std::to_string(written) +
             " format(s) (capacity=" + std::to_string(cap) + "): [" + fmts + "] [bridge]");
    return ret_i32(res);
}

// Preferred present mode order: PB_PRESENT_MODE=immediate (default) -> immediate,
// mailbox, fifo; =mailbox -> mailbox, immediate, fifo; =fifo -> no override.
static i32 choose_present_mode(VkPhysicalDevice phys, VkSurfaceKHR surface, i32 requested) {
    const char* pm_env = getenv("PB_PRESENT_MODE");
    std::string pm_str = (pm_env && *pm_env) ? std::string(pm_env) : std::string("immediate");
    if (pm_str == "fifo" || pm_str == "fifo_khr" || pm_str == "off" || pm_str == "0") return requested;
    if (!phys || !surface || !g_state.vk.GetPhysicalDeviceSurfacePresentModesKHR) return requested;
    u32 cnt = 0;
    if (g_state.vk.GetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &cnt, nullptr) != VK_SUCCESS || !cnt) {
        return requested;
    }
    std::vector<i32> modes(cnt, 2);
    i32 qres = g_state.vk.GetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &cnt, modes.data());
    if (qres != VK_SUCCESS && qres != VK_INCOMPLETE) {
        return requested;
    }
    i32 order[3];
    order[0] = (pm_str == "mailbox") ? 1 : 0;
    order[1] = (pm_str == "mailbox") ? 0 : 1;
    order[2] = 2;
    for (int k = 0; k < 3; ++k) {
        const i32 cand = order[k];
        for (u32 i = 0; i < cnt && i < modes.size(); ++i) {
            if (modes[i] == cand) return cand;
        }
    }
    return requested;
}

static u64 h_vk_get_surface_present_modes(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const VkSurfaceKHR surface = a[1];
    const u64 pcount = a[2], pmodes = a[3];
    if (!phys || !surface || !pcount) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pPresentModeCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_phys(phys) || !known_surface(surface)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unknown physical device or surface handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!pmodes) {
        u32 cnt = 0;
        i32 res = g_state.vk.GetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &cnt, nullptr);
        if (res == VK_SUCCESS) g_write_u32(pcount, cnt);
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + "; count=" + std::to_string(cnt) + " [bridge]");
        return ret_i32(res);
    }
    u32 cap = 0;
    if (!g_read_u32(pcount, cap)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pPresentModeCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (cap == 0) {
        u32 total = 0;
        i32 qres = g_state.vk.GetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &total, nullptr);
        if (qres != VK_SUCCESS) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(qres) + " (capacity=0) [bridge]");
            return ret_i32(qres);
        }
        g_write_u32(pcount, 0);
        i32 out_res = total > 0 ? VK_INCOMPLETE : VK_SUCCESS;
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(out_res) + "; wrote 0/" + std::to_string(total) +
                 " present modes (capacity=0) [bridge]");
        return ret_i32(out_res);
    }
    std::vector<i32> buf(cap);
    memset(buf.data(), 0, buf.size() * sizeof(i32));
    u32 cnt = cap;
    i32 res = g_state.vk.GetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &cnt, buf.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + " (capacity=" + std::to_string(cap) + ") [bridge]");
        return ret_i32(res);
    }
    u32 written = std::min(cnt, cap);
    // Put the preferred present mode first so games that pick pPresentModes[0] choose it.
    if (written > 1) {
        const i32 pref = choose_present_mode(phys, surface, buf[0]);
        for (u32 i = 0; i < written; ++i) {
            if (buf[i] == pref) {
                std::swap(buf[0], buf[i]);
                break;
            }
        }
    }
    if (written > 0 && !g_write_bytes(pmodes, buf.data(), written * sizeof(i32))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unwritable pPresentModes]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(pcount, written);
    std::string modes;
    for (u32 i = 0; i < written; ++i) {
        if (i) modes += ", ";
        modes += fmt_present_mode(buf[i]);
    }
    VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + "; wrote " + std::to_string(written) +
             " present mode(s) (capacity=" + std::to_string(cap) + "): [" + modes + "] [bridge]");
    return ret_i32(res);
}

static u64 h_vk_create_device(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const u64 pcreate = a[1], palloc = a[2], pdevice = a[3];
    if (!phys || !pcreate || !pdevice) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pCreateInfo/pDevice]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_phys(phys)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unknown VkPhysicalDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GDeviceCreateInfo gci{};
    if (!g_read(pcreate, gci)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable VkDeviceCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<std::string> layers, exts;
    if (!read_str_list(gci.ppEnabledLayerNames, gci.enabledLayerCount, layers) ||
        !read_str_list(gci.ppEnabledExtensionNames, gci.enabledExtensionCount, exts)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable device layer/extension names]");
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [queueCreateInfoCount too large]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<GDeviceQueueCreateInfo> gq(nq);
    if (nq > 0) {
        if (!gci.pQueueCreateInfos ||
            !g_read_bytes(gci.pQueueCreateInfos, gq.data(), nq * sizeof(GDeviceQueueCreateInfo))) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pQueueCreateInfos]");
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
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [queueCount too large]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        prios[i].assign(qc, 1.0f);
        if (qc > 0) {
            if (q.pQueuePriorities) {
                if (!g_read_bytes(q.pQueuePriorities, prios[i].data(), qc * sizeof(f32))) {
                    VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pQueuePriorities]");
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
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [unreadable pEnabledFeatures]");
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
    if (feat_ptr && feats.textureCompressionASTC_LDR) {
        feats.textureCompressionASTC_LDR = 0u;
        vkb_logf("VKBRIDGE",
                 "vkCreateDevice: OVERRIDE textureCompressionASTC_LDR guest=1 -> host=0 "
                 "(guest-visible feature shim; not forwarded to vulkan-1.dll)");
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
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; host VkDevice=" + fmt_hex(dev) + " queues=" + qdesc +
             " layers=" + fmt_str_vec(layers) + " extensions=" + fmt_str_vec(exts) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_get_device_queue(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u32 family = static_cast<u32>(a[1]), index = static_cast<u32>(a[2]);
    const u64 pqueue = a[3];
    if (!dev || !pqueue) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkDevice or pQueue; host call skipped]");
        return 0;
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unknown VkDevice handle; host call skipped]");
        return 0;
    }
    VkQueue queue = 0;
    g_state.vk.GetDeviceQueue(dev, family, index, &queue);
    if (queue) g_state.queue_family_by_queue[queue] = family;
    if (!g_write_u64(pqueue, queue)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unwritable pQueue]");
        return 0;
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; VkQueue=" + fmt_hex(queue) + " (device=" + fmt_hex(dev) +
             ", family=" + std::to_string(family) + ", index=" + std::to_string(index) + ") [bridge]");
    return 0;
}

static u64 h_vk_get_physical_device_format_properties(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const i32 format = static_cast<i32>(static_cast<u32>(a[1]));
    const u64 pprops = a[2];
    if (!phys || !pprops) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkPhysicalDevice or pFormatProperties; host call skipped]");
        return 0;
    }
    if (!known_phys(phys)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unknown VkPhysicalDevice handle; host call skipped]");
        return 0;
    }
    VkFormatProperties props{};
    AstcFormatInfo af{};
    const bool subst = astc_substitution_active(format, &af);
    g_state.vk.GetPhysicalDeviceFormatProperties(phys, subst ? af.host_format : format, &props);
    if (!g_write_bytes(pprops, &props, sizeof(props))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unwritable pFormatProperties]");
        return 0;
    }
    g_state.format_queries_total++;
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; format=" + fmt_format(format) +
             " linearTilingFeatures=0x" + fmt_hex(props.linearTilingFeatures).substr(2) +
             " optimalTilingFeatures=0x" + fmt_hex(props.optimalTilingFeatures).substr(2) +
             " bufferFeatures=0x" + fmt_hex(props.bufferFeatures).substr(2) +
             (subst ? " [ASTC->RGBA8 substitute]" : "") +
             " (copied 12 bytes) [bridge]");
    return 0;
}

static u64 h_vk_get_physical_device_memory_properties(const std::string& name, const u64* a, u64 lr) {
    const VkPhysicalDevice phys = a[0];
    const u64 pmem = a[1];
    if (!phys || !pmem) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkPhysicalDevice or pMemoryProperties; host call skipped]");
        return 0;
    }
    if (!known_phys(phys)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unknown VkPhysicalDevice handle; host call skipped]");
        return 0;
    }
    VkPhysicalDeviceMemoryProperties props{};
    g_state.vk.GetPhysicalDeviceMemoryProperties(phys, &props);
    if (!g_write_bytes(pmem, &props, sizeof(props))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unwritable pMemoryProperties]");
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
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; copied 520 bytes: memoryTypeCount=" + std::to_string(nt) +
             " memoryHeapCount=" + std::to_string(nh) + " types=" + types + " heaps=" + heaps + " [bridge]");
    return 0;
}

static u64 h_vk_create_swapchain(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], pswap = a[3];
    if (!dev || !pcreate || !pswap) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pSwapchain]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GSwapchainCreateInfoKHR gci{};
    if (!g_read(pcreate, gci)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkSwapchainCreateInfoKHR]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!gci.surface || !known_surface(gci.surface)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL or unknown VkSurfaceKHR handle]");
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [queueFamilyIndexCount too large]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<u32> qidx(gci.queueFamilyIndexCount);
    if (!qidx.empty()) {
        if (!gci.pQueueFamilyIndices ||
            !g_read_bytes(gci.pQueueFamilyIndices, qidx.data(), qidx.size() * sizeof(u32))) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pQueueFamilyIndices]");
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
    {
        static bool have_override = false;
        static u32 ow = 0, oh = 0;
        if (!have_override) {
            have_override = true;
            const char* ew = getenv("PB_SURFACE_W");
            const char* eh = getenv("PB_SURFACE_H");
            if (ew && *ew) { long v = atol(ew); if (v >= 320 && v <= 8192) ow = static_cast<u32>(v); }
            if (eh && *eh) { long v = atol(eh); if (v >= 240 && v <= 8192) oh = static_cast<u32>(v); }
        }
        if (ow && oh) {
            hci.imageExtent = {ow, oh};
            gci.imageExtent = {ow, oh};
        }
    }
    hci.imageArrayLayers = gci.imageArrayLayers;
    hci.imageUsage = gci.imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    hci.imageSharingMode = gci.imageSharingMode;
    hci.queueFamilyIndexCount = gci.queueFamilyIndexCount;
    hci.pQueueFamilyIndices = qidx.empty() ? nullptr : qidx.data();
    hci.preTransform = gci.preTransform;
    hci.compositeAlpha = gci.compositeAlpha;
    {
        VkPhysicalDevice pm_phys = g_state.physical_devices.empty() ? static_cast<VkPhysicalDevice>(0) : g_state.physical_devices[0];
        const i32 chosen_pm = choose_present_mode(pm_phys, gci.surface, gci.presentMode);
        if (chosen_pm != gci.presentMode) {
            vkb_logf("VKBRIDGE", "swapchain presentMode override: %s -> %s",
                     present_mode_name(gci.presentMode), present_mode_name(chosen_pm));
            if (hci.minImageCount < 2) hci.minImageCount = 2;
        }
        hci.presentMode = chosen_pm;
        gci.presentMode = chosen_pm;
    }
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
    VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/VkSwapchainKHR/pSwapchainImageCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    size_t si = swapchain_index(sw);
    if (!known_device(dev) || si == static_cast<size_t>(-1) || g_state.swapchains[si].device != dev) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown device/swapchain handle pair]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!pimages) {
        u32 cnt = 0;
        i32 res = g_state.vk.GetSwapchainImagesKHR(dev, sw, &cnt, nullptr);
        if (res == VK_SUCCESS) g_write_u32(pcount, cnt);
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + "; count=" + std::to_string(cnt) + " [bridge]");
        return ret_i32(res);
    }
    u32 cap = 0;
    if (!g_read_u32(pcount, cap)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pSwapchainImageCount]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (cap == 0) {
        u32 total = 0;
        i32 qres = g_state.vk.GetSwapchainImagesKHR(dev, sw, &total, nullptr);
        if (qres != VK_SUCCESS) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(qres) + " (capacity=0) [bridge]");
            return ret_i32(qres);
        }
        g_write_u32(pcount, 0);
        i32 out_res = total > 0 ? VK_INCOMPLETE : VK_SUCCESS;
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(out_res) + "; wrote 0/" + std::to_string(total) +
                 " swapchain images (capacity=0) [bridge]");
        return ret_i32(out_res);
    }
    std::vector<VkImage> buf(cap, 0);
    u32 cnt = cap;
    i32 res = g_state.vk.GetSwapchainImagesKHR(dev, sw, &cnt, buf.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + " (capacity=" + std::to_string(cap) + ") [bridge]");
        return ret_i32(res);
    }
    u32 written = std::min(cnt, cap);
    if (written > 0 && !g_write_bytes(pimages, buf.data(), static_cast<size_t>(written) * sizeof(VkImage))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unwritable pSwapchainImages]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    g_write_u32(pcount, written);
    g_state.swapchains[si].images.assign(buf.begin(), buf.begin() + written);
    g_state.swapchain_images_returned_total += written;
    std::vector<u64> handles(buf.begin(), buf.begin() + written);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; wrote " + std::to_string(written) + "/" + std::to_string(cap) +
             " swapchain image handle(s): " + fmt_vec_u64_hex(handles) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_destroy_swapchain(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkSwapchainKHR sw = a[1];
    const u64 palloc = a[2];
    if (!dev || !sw) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkDevice or VkSwapchainKHR; host call skipped]");
        return 0;
    }
    size_t si = swapchain_index(sw);
    if (!known_device(dev) || si == static_cast<size_t>(-1) || g_state.swapchains[si].device != dev) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unknown device/swapchain handle pair; host call skipped]");
        return 0;
    }
    if (palloc) {
        vkb_logf("VKBRIDGE", "vkDestroySwapchainKHR: guest pAllocator=0x%llx ignored",
                 static_cast<unsigned long long>(palloc));
    }
    g_state.vk.DestroySwapchainKHR(dev, sw, nullptr);
    g_state.swapchains.erase(g_state.swapchains.begin() + static_cast<std::ptrdiff_t>(si));
    VKB_LOG_CALL(name.c_str(), a, lr, "-> void; destroyed host VkSwapchainKHR=" + fmt_hex(sw) + " [bridge]");
    return 0;
}

static u64 h_vk_allocate_memory(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pinfo = a[1], palloc = a[2], pmem = a[3];
    if (!dev || !pinfo || !pmem) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pAllocateInfo/pMemory]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GMemoryAllocateInfo gi{};
    if (!g_read(pinfo, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkMemoryAllocateInfo]");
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
        if (!g_state.physical_devices.empty()) {
            VkPhysicalDeviceMemoryProperties mp{};
            g_state.vk.GetPhysicalDeviceMemoryProperties(g_state.physical_devices[0], &mp);
            if (gi.memoryTypeIndex < mp.memoryTypeCount) {
                rec.host_visible = (mp.memoryTypes[gi.memoryTypeIndex].propertyFlags &
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
            }
        }
        g_state.allocations.push_back(rec);
        g_state.allocations_created_total++;
        g_state.allocation_bytes_total += gi.allocationSize;
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkDevice or VkDeviceMemory; host call skipped]");
        return 0;
    }
    size_t mi = allocation_index(mem);
    if (!known_device(dev) || mi == static_cast<size_t>(-1) || g_state.allocations[mi].device != dev) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unknown device/memory handle pair; host call skipped]");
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
    VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/VkDeviceMemory/ppData]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    size_t mi = allocation_index(mem);
    if (!known_device(dev) || mi == static_cast<size_t>(-1) || g_state.allocations[mi].device != dev) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown device/memory handle pair]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    MemoryRecord& rec = g_state.allocations[mi];
    if (rec.guest_mapped) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_MEMORY_MAP_FAILED(-5) [VkDeviceMemory is already mapped]");
        return ret_i32(VK_ERROR_MEMORY_MAP_FAILED);
    }
    u64 eff = 0;
    if (req_size == VK_WHOLE_SIZE) {
        if (offset >= rec.size) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_ERROR_MEMORY_MAP_FAILED(-5) [offset beyond allocation; offset=" +
                     std::to_string(offset) + " size=" + std::to_string(rec.size) + "]");
            return ret_i32(VK_ERROR_MEMORY_MAP_FAILED);
        }
        eff = rec.size - offset;
    } else {
        if (offset > rec.size || req_size == 0 || req_size > rec.size - offset) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_ERROR_MEMORY_MAP_FAILED(-5) [range out of allocation; offset=" +
                     std::to_string(offset) + " size=" + std::to_string(req_size) +
                     " allocationSize=" + std::to_string(rec.size) + "]");
            return ret_i32(VK_ERROR_MEMORY_MAP_FAILED);
        }
        eff = req_size;
    }
    if (!g_guest_alloc_cb) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_OUT_OF_HOST_MEMORY(-1) [no guest mirror allocator registered]");
        return ret_i32(VK_ERROR_OUT_OF_HOST_MEMORY);
    }
    bool newly_mapped = false;
    if (!rec.host_mapped) {
        void* host_ptr = nullptr;
        i32 mres = g_state.vk.MapMemory(dev, mem, 0, rec.size, flags, &host_ptr);
        if (mres != VK_SUCCESS || !host_ptr) {
            VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unwritable ppData]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    rec.guest_mapped = true;
    rec.guest_addr = mirror;
    rec.mirror_size = block_size;
    rec.map_offset = offset;
    rec.map_size = eff;
    g_state.map_calls_total++;
    g_state.map_bytes_total += eff;
    VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkDevice or VkDeviceMemory; host call skipped]");
        return 0;
    }
    size_t mi = allocation_index(mem);
    if (!known_device(dev) || mi == static_cast<size_t>(-1) || g_state.allocations[mi].device != dev) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unknown device/memory handle pair; host call skipped]");
        return 0;
    }
    MemoryRecord& rec = g_state.allocations[mi];
    if (!rec.host_mapped) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [VkDeviceMemory is not mapped; host call skipped]");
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
    VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<VkMappedMemoryRange> host;
    std::vector<RangeSync> syncs;
    std::string err;
    i32 vres = collect_mapped_ranges(dev, count, pranges, host, syncs, err);
    if (vres != VK_SUCCESS) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(vres) + " [" + err + "]");
        return ret_i32(vres);
    }
    u64 bytes = 0;
    for (const RangeSync& s : syncs) {
        if (!guest_read_chunked(s.guest, s.host, s.size)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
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
    VKB_LOG_CALL(name.c_str(), a, lr,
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
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<VkMappedMemoryRange> host;
    std::vector<RangeSync> syncs;
    std::string err;
    i32 vres = collect_mapped_ranges(dev, count, pranges, host, syncs, err);
    if (vres != VK_SUCCESS) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(vres) + " [" + err + "]");
        return ret_i32(vres);
    }
    i32 res = VK_SUCCESS;
    if (!host.empty()) {
        res = g_state.vk.InvalidateMappedMemoryRanges(dev, static_cast<u32>(host.size()), host.data());
    }
    if (res != VK_SUCCESS) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> " + res_name(res) + "; host invalidate failed, ranges=" + fmt_ranges(host) + " [bridge]");
        return ret_i32(res);
    }
    u64 bytes = 0;
    for (const RangeSync& s : syncs) {
        if (!guest_write_chunked(s.guest, s.host, s.size)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_ERROR_INITIALIZATION_FAILED(-3) [could not copy host mapping range to guest mirror]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        bytes += s.size;
    }
    g_state.invalidations_total++;
    g_state.invalidated_bytes_total += bytes;
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> VK_SUCCESS; invalidated " + std::to_string(count) + " range(s), copied " +
             std::to_string(bytes) + " bytes host mapping->guest mirror, ranges=" + fmt_ranges(host) +
             " [host vkInvalidateMappedMemoryRanges called] [bridge]");
    return ret_i32(VK_SUCCESS);
}

static u64 h_vk_get_device_fault_info_ext(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcounts = a[1], pinfo = a[2];
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!pcounts) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL pFaultCounts]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<u8> cbuf(sizeof(VkDeviceFaultCountsEXT), 0);
    if (!g_read_bytes(pcounts, cbuf.data(), cbuf.size())) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pFaultCounts]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    memset(cbuf.data() + 16, 0, cbuf.size() - 16);
    if (!g_write_bytes(pcounts, cbuf.data(), cbuf.size())) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unwritable pFaultCounts]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    bool wrote_info = false;
    if (pinfo) {
        std::vector<u8> ibuf(sizeof(VkDeviceFaultInfoEXT), 0);
        if (!g_read_bytes(pinfo, ibuf.data(), ibuf.size())) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pFaultInfo]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        memset(ibuf.data() + 16, 0, ibuf.size() - 16);
        if (!g_write_bytes(pinfo, ibuf.data(), ibuf.size())) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unwritable pFaultInfo]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        wrote_info = true;
    }
    g_state.fault_info_calls_total++;
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> VK_SUCCESS; clean stub: addressInfoCount=0 vendorInfoCount=0 vendorBinarySize=0" +
             std::string(wrote_info ? "; pFaultInfo zeroed (description empty, no address/vendor/binary records)" : "") +
             " [bridge]");
    return ret_i32(VK_SUCCESS);
}

// ---------------------------------------------------------------------------
// Helpers for the object / pipeline / command translation layer
// ---------------------------------------------------------------------------
static void log_pnext_dropped(const char* what, u64 gnext, int limit = 5) {
    if (!gnext) return;
    std::vector<std::string> types = walk_guest_pnext(gnext);
    std::string msg = std::string(what) + ": guest pNext chain dropped: " + fmt_str_vec(types);
    log_throttled(std::string("pnext:") + what, limit, "VKBRIDGE", msg);
}

static void log_palloc_ignored(const char* what, u64 palloc) {
    if (!palloc) return;
    log_throttled(std::string("palloc:") + what, 1, "VKBRIDGE",
                  std::string(what) + ": guest pAllocator=" + fmt_hex(palloc) + " ignored");
}

template <typename T>
static bool read_guest_array(u64 gptr, u32 count, std::vector<T>& out,
                             u64 max_count = (1ull << 20)) {
    out.clear();
    if (count == 0) return true;
    if (!gptr || static_cast<u64>(count) > max_count) return false;
    out.resize(count);
    return g_read_bytes(gptr, out.data(), static_cast<size_t>(count) * sizeof(T));
}

static bool read_u64_array(u64 gptr, u32 count, std::vector<u64>& out,
                           u64 max_count = (1ull << 20)) {
    return read_guest_array<u64>(gptr, count, out, max_count);
}

static bool read_u32_array(u64 gptr, u32 count, std::vector<u32>& out,
                           u64 max_count = (1ull << 20)) {
    return read_guest_array<u32>(gptr, count, out, max_count);
}

static bool read_bytes_vec(u64 gptr, u64 size, std::vector<u8>& out,
                           u64 max_size = (1ull << 26)) {
    out.clear();
    if (size == 0) return true;
    if (!gptr || size > max_size) return false;
    out.resize(static_cast<size_t>(size));
    return g_read_bytes(gptr, out.data(), static_cast<size_t>(size));
}

// ---------------------------------------------------------------------------
// Command pools, command buffers, fences, semaphores, shader modules
// ---------------------------------------------------------------------------
static u64 h_vk_create_command_pool(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], ppool = a[3];
    if (!dev || !pcreate || !ppool) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pCommandPool]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkCommandPoolCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkCommandPoolCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateCommandPool", reinterpret_cast<u64>(gi.pNext));
    log_palloc_ignored("vkCreateCommandPool", palloc);
    VkCommandPoolCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    hi.queueFamilyIndex = gi.queueFamilyIndex;
    VkCommandPool pool = 0;
    i32 res = g_state.vk.CreateCommandPool(dev, &hi, nullptr, &pool);
    if (res == VK_SUCCESS && pool) {
        if (!g_write_u64(ppool, pool)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_SUCCESS but could not write pCommandPool=0x" + fmt_hex(ppool).substr(2));
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        CommandPoolRecord prec;
        prec.device = dev;
        prec.queue_family = hi.queueFamilyIndex;
        prec.flags = hi.flags;
        g_state.cmd_pools[pool] = prec;
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkCommandPool=" + fmt_hex(pool) +
             " queueFamilyIndex=" + std::to_string(hi.queueFamilyIndex) +
             " flags=0x" + fmt_hex(hi.flags).substr(2) + " [bridge]");
    return ret_i32(res);
}

static u64 h_vk_allocate_command_buffers(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 palloc_info = a[1], pcmds = a[2];
    if (!dev || !palloc_info || !pcmds) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pAllocateInfo/pCommandBuffers]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkCommandBufferAllocateInfo gi{};
    if (!g_read(palloc_info, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkCommandBufferAllocateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkAllocateCommandBuffers", reinterpret_cast<u64>(gi.pNext));
    if (gi.commandBufferCount == 0 || gi.commandBufferCount > 4096) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [invalid commandBufferCount=" +
                 std::to_string(gi.commandBufferCount) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkCommandBufferAllocateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    hi.pNext = nullptr;
    hi.commandPool = gi.commandPool;
    hi.level = gi.level;
    hi.commandBufferCount = gi.commandBufferCount;
    std::vector<VkCommandBuffer> out(hi.commandBufferCount, 0);
    i32 res = g_state.vk.AllocateCommandBuffers(dev, &hi, out.data());
    if (res == VK_SUCCESS) {
        u32 family = 0;
        auto pit = g_state.cmd_pools.find(gi.commandPool);
        if (pit != g_state.cmd_pools.end()) family = pit->second.queue_family;
        for (VkCommandBuffer cb : out) {
            CommandBufferInfo info;
            info.device = dev;
            info.pool = gi.commandPool;
            info.queue_family = family;
            g_state.cmd_buffers[cb] = info;
        }
        if (!g_write_bytes(pcmds, out.data(), out.size() * sizeof(u64))) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_SUCCESS but could not write pCommandBuffers=" + fmt_hex(pcmds));
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; pool=" + fmt_hex(hi.commandPool) +
             " level=" + std::to_string(hi.level) + " count=" + std::to_string(hi.commandBufferCount) +
             " first=" + fmt_hex(out.empty() ? 0 : out[0]) + " [bridge]", 60);
    return ret_i32(res);
}

static u64 h_vk_begin_command_buffer(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const u64 pbegin = a[1];
    if (!cmd || !pbegin) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkCommandBuffer/pBeginInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GCommandBufferBeginInfo gi{};
    if (!g_read(pbegin, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkCommandBufferBeginInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkBeginCommandBuffer", gi.pNext);
    VkCommandBufferInheritanceInfo hinh{};
    const VkCommandBufferInheritanceInfo* hinh_ptr = nullptr;
    if (gi.pInheritanceInfo) {
        GCommandBufferInheritanceInfo ginh{};
        if (!g_read(gi.pInheritanceInfo, ginh)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkCommandBufferInheritanceInfo]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        log_pnext_dropped("vkBeginCommandBuffer(inheritance)", ginh.pNext);
        hinh.sType = ginh.sType ? ginh.sType : VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
        hinh.pNext = nullptr;
        hinh.renderPass = ginh.renderPass;
        hinh.subpass = ginh.subpass;
        hinh.framebuffer = ginh.framebuffer;
        hinh.occlusionQueryEnable = ginh.occlusionQueryEnable;
        hinh.queryFlags = ginh.queryFlags;
        hinh.pipelineStatistics = ginh.pipelineStatistics;
        hinh_ptr = &hinh;
    }
    VkCommandBufferBeginInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    hi.pInheritanceInfo = hinh_ptr;
    i32 res = g_state.vk.BeginCommandBuffer(cmd, &hi);
    if (res == VK_SUCCESS) {
        release_cmd_staging(cmd);
        discard_cmd_record(cmd);
        CmdRecordState rs;
        auto bi = g_state.cmd_buffers.find(cmd);
        if (bi != g_state.cmd_buffers.end()) {
            rs.device = bi->second.device;
            rs.queue_family = bi->second.queue_family;
        }
        if (!rs.device) rs.device = g_state.devices.empty() ? 0 : g_state.devices[0];
        rs.active = cmd;
        rs.recording = true;
        CmdSegment seg;
        seg.marker = false;
        seg.host_cmd = cmd;
        seg.owns_cmd = false;
        rs.segments.push_back(seg);
        g_state.cmd_records[cmd] = std::move(rs);
        prof_on_begin_cmd(cmd, hinh_ptr == nullptr);
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; cmd=" + fmt_hex(cmd) + " flags=0x" +
             fmt_hex(hi.flags).substr(2) + (hinh_ptr ? " (inheritance info)" : "") + " [bridge]", 60);
    return ret_i32(res);
}

static u64 h_vk_end_command_buffer(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkCommandBuffer]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    const VkCommandBuffer host_cmd = active_cmd(cmd);
    prof_on_end_cmd(cmd, host_cmd);
    i32 res = g_state.vk.EndCommandBuffer(host_cmd);
    std::string extra;
    auto it = g_state.cmd_records.find(cmd);
    if (it != g_state.cmd_records.end()) {
        if (res == VK_SUCCESS) it->second.recording = false;
        if (it->second.has_marker) extra = " segments=" + std::to_string(it->second.segments.size()) +
                                             " (deferred ASTC splits)";
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; cmd=" + fmt_hex(cmd) + extra + " [bridge]", 60);
    return ret_i32(res);
}

static u64 h_vk_reset_command_buffer(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const u32 flags = static_cast<u32>(a[1]);
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkCommandBuffer]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    const VkCommandBuffer host_cmd = active_cmd(cmd);
    i32 res = g_state.vk.ResetCommandBuffer(host_cmd, flags);
    if (res == VK_SUCCESS) {
        if (host_cmd != cmd) {
            // The guest command buffer was ended early at the first deferred
            // ASTC split; reset it too so it can be recorded again.
            g_state.vk.ResetCommandBuffer(cmd, 0);
        }
        release_cmd_staging(cmd);
        discard_cmd_record(cmd);
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; cmd=" + fmt_hex(cmd) + " flags=0x" +
             fmt_hex(flags).substr(2) + " [bridge]", 40);
    return ret_i32(res);
}

static u64 h_vk_create_fence(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], pfence = a[3];
    if (!dev || !pcreate || !pfence) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pFence]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkFenceCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkFenceCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateFence", reinterpret_cast<u64>(gi.pNext));
    log_palloc_ignored("vkCreateFence", palloc);
    VkFenceCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    VkFence fence = 0;
    i32 res = g_state.vk.CreateFence(dev, &hi, nullptr, &fence);
    if (res == VK_SUCCESS && fence) {
        if (!g_write_u64(pfence, fence)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pFence");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkFence=" + fmt_hex(fence) + " flags=0x" +
             fmt_hex(hi.flags).substr(2) + " [bridge]", 40);
    return ret_i32(res);
}

static u64 h_vk_create_semaphore(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], psem = a[3];
    if (!dev || !pcreate || !psem) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pSemaphore]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkSemaphoreCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkSemaphoreCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateSemaphore", reinterpret_cast<u64>(gi.pNext));
    log_palloc_ignored("vkCreateSemaphore", palloc);
    VkSemaphoreCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    VkSemaphore sem = 0;
    i32 res = g_state.vk.CreateSemaphore(dev, &hi, nullptr, &sem);
    if (res == VK_SUCCESS && sem) {
        if (!g_write_u64(psem, sem)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pSemaphore");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkSemaphore=" + fmt_hex(sem) + " flags=0x" +
             fmt_hex(hi.flags).substr(2) + " [bridge]", 40);
    return ret_i32(res);
}

static u64 h_vk_wait_for_fences(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u32 count = static_cast<u32>(a[1]);
    const u64 pfences = a[2];
    const u32 wait_all = static_cast<u32>(a[3]);
    const u64 timeout = a[4];
    if (!dev || !known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<u64> fences;
    if (!read_u64_array(pfences, count, fences, 4096)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pFences/count=" +
                 std::to_string(count) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    const bool prof_t = g_prof.enabled;
    ProfClock::time_point tw0;
    if (prof_t) tw0 = ProfClock::now();
    i32 res = g_state.vk.WaitForFences(dev, count, fences.empty() ? nullptr : fences.data(),
                                       wait_all, timeout);
    if (prof_t) {
        g_prof.cur_fence_host_ns += static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(ProfClock::now() - tw0).count());
    }
    if (wait_all && res == VK_SUCCESS) {
        for (VkFence f : fences) { release_fence_staging(f); release_fence_cmds(f); }
    } else if (!wait_all) {
        for (VkFence f : fences) {
            if (g_state.vk.GetFenceStatus(dev, f) == VK_SUCCESS) {
                release_fence_staging(f);
                release_fence_cmds(f);
            }
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; fences=" + std::to_string(count) + " waitAll=" +
             std::to_string(wait_all) + " timeout=" + std::to_string(timeout) + " [bridge]", 30);
    return ret_i32(res);
}

static u64 h_vk_reset_fences(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u32 count = static_cast<u32>(a[1]);
    const u64 pfences = a[2];
    if (!dev || !known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<u64> fences;
    if (!read_u64_array(pfences, count, fences, 4096)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pFences/count=" +
                 std::to_string(count) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    i32 res = g_state.vk.ResetFences(dev, count, fences.empty() ? nullptr : fences.data());
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; fences=" + std::to_string(count) + " [bridge]", 30);
    return ret_i32(res);
}

static u64 h_vk_get_fence_status(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkFence fence = a[1];
    if (!dev || !known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    i32 res = g_state.vk.GetFenceStatus(dev, fence);
    if (res == VK_SUCCESS) { release_fence_staging(fence); release_fence_cmds(fence); }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; fence=" + fmt_hex(fence) + " [bridge]", 30);
    return ret_i32(res);
}

static u64 h_vk_device_wait_idle(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    if (!dev || !known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    i32 res = g_state.vk.DeviceWaitIdle(dev);
    if (res == VK_SUCCESS) {
        for (auto& kv : g_state.fence_staging) free_staging_list(kv.second);
        g_state.fence_staging.clear();
        free_staging_list(g_state.pending_staging);
        for (auto& kv : g_state.fence_cmds) {
            for (const AuxCmdRef& r : kv.second) recycle_aux_cmd_ref(r);
        }
        g_state.fence_cmds.clear();
        release_pending_cmds();
    }
    VKB_LOG_CALL(name.c_str(), a, lr, "-> " + res_name(res) + "; device=" + fmt_hex(dev) + " [bridge]", 20);
    return ret_i32(res);
}

static u64 h_vk_create_shader_module(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], pmodule = a[3];
    if (!dev || !pcreate || !pmodule) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pShaderModule]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GShaderModuleCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkShaderModuleCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateShaderModule", gi.pNext);
    log_palloc_ignored("vkCreateShaderModule", palloc);
    if (!gi.pCode || gi.codeSize == 0 || (gi.codeSize & 3u) != 0 || gi.codeSize > (64ull << 20)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [invalid SPIR-V codeSize=" +
                 std::to_string(gi.codeSize) + " pCode=" + fmt_hex(gi.pCode) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<u32> code(static_cast<size_t>((gi.codeSize + 3) / 4), 0);
    if (!g_read_bytes(gi.pCode, code.data(), static_cast<size_t>(gi.codeSize))) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable SPIR-V pCode=" +
                 fmt_hex(gi.pCode) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkShaderModuleCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    hi.codeSize = gi.codeSize;
    hi.pCode = code.data();
    VkShaderModule mod = 0;
    i32 res = g_state.vk.CreateShaderModule(dev, &hi, nullptr, &mod);
    if (res == VK_SUCCESS && mod) {
        if (!g_write_u64(pmodule, mod)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pShaderModule");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkShaderModule=" + fmt_hex(mod) + " codeSize=" +
             std::to_string(gi.codeSize) + " words=" + std::to_string(code.size()) +
             " magic=0x" + fmt_hex(code.empty() ? 0 : code[0]).substr(2) + " [bridge]", 80);
    return ret_i32(res);
}

static u64 h_vk_destroy_shader_module(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkShaderModule mod = a[1];
    const u64 palloc = a[2];
    log_palloc_ignored("vkDestroyShaderModule", palloc);
    if (!dev || !mod) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkDevice/VkShaderModule; host call skipped]");
        return 0;
    }
    g_state.vk.DestroyShaderModule(dev, mod, nullptr);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; destroyed VkShaderModule=" + fmt_hex(mod) + " [bridge]", 60);
    return 0;
}

static u64 h_vk_destroy_surface(const std::string& name, const u64* a, u64 lr) {
    const VkInstance inst = a[0];
    const VkSurfaceKHR surf = a[1];
    const u64 palloc = a[2];
    log_palloc_ignored("vkDestroySurfaceKHR", palloc);
    if (!inst || !surf) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkInstance/VkSurfaceKHR; host call skipped]");
        return 0;
    }
    bool found = false;
    for (auto it = g_state.surfaces.begin(); it != g_state.surfaces.end(); ++it) {
        if (it->second == surf) {
            g_state.surfaces.erase(it);
            found = true;
            break;
        }
    }
    if (!found) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void [unknown VkSurfaceKHR handle; host call skipped]");
        return 0;
    }
    g_state.vk.DestroySurfaceKHR(inst, surf, nullptr);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; destroyed host VkSurfaceKHR=" + fmt_hex(surf) + " [bridge]");
    return 0;
}

struct SubmitHold {
    std::vector<u64> waits, cmds, signals;
    std::vector<u32> stages;
    VkSubmitInfo info{};
};

static u64 h_vk_queue_submit(const std::string& name, const u64* a, u64 lr) {
    const VkQueue queue = a[0];
    const u32 count = static_cast<u32>(a[1]);
    const u64 psubmits = a[2];
    const VkFence fence = a[3];
    if (count > 256) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [submitCount too large: " +
                 std::to_string(count) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (count > 0 && !psubmits) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [pSubmits is NULL with count=" +
                 std::to_string(count) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<SubmitHold> holds(count);
    std::vector<VkSubmitInfo> host(count);
    std::string desc = "[";
    for (u32 i = 0; i < count; ++i) {
        GSubmitInfo gi{};
        if (!g_read(psubmits + static_cast<u64>(i) * sizeof(GSubmitInfo), gi)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkSubmitInfo[" +
                     std::to_string(i) + "]]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        log_pnext_dropped("vkQueueSubmit", gi.pNext, 2);
        SubmitHold& h = holds[i];
        if (!read_u64_array(gi.pWaitSemaphores, gi.waitSemaphoreCount, h.waits) ||
            !read_u32_array(gi.pWaitDstStageMask, gi.waitSemaphoreCount, h.stages) ||
            !read_u64_array(gi.pCommandBuffers, gi.commandBufferCount, h.cmds) ||
            !read_u64_array(gi.pSignalSemaphores, gi.signalSemaphoreCount, h.signals)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkSubmitInfo[" +
                     std::to_string(i) + "] arrays]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        h.info.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_SUBMIT_INFO;
        h.info.pNext = nullptr;
        h.info.waitSemaphoreCount = gi.waitSemaphoreCount;
        h.info.pWaitSemaphores = h.waits.empty() ? nullptr : h.waits.data();
        h.info.pWaitDstStageMask = h.stages.empty() ? nullptr : h.stages.data();
        h.info.commandBufferCount = gi.commandBufferCount;
        h.info.pCommandBuffers = h.cmds.empty() ? nullptr : h.cmds.data();
        h.info.signalSemaphoreCount = gi.signalSemaphoreCount;
        h.info.pSignalSemaphores = h.signals.empty() ? nullptr : h.signals.data();
        host[i] = h.info;
        if (i) desc += ", ";
        desc += "{waits=" + std::to_string(gi.waitSemaphoreCount) +
                ", cmds=" + std::to_string(gi.commandBufferCount) +
                ", signals=" + std::to_string(gi.signalSemaphoreCount) + "}";
    }
    desc += "]";

    bool any_deferred = false;
    for (const SubmitHold& h : holds) {
        for (VkCommandBuffer c : h.cmds) {
            auto it = g_state.cmd_records.find(c);
            if (it != g_state.cmd_records.end() && it->second.has_marker) {
                any_deferred = true;
                break;
            }
        }
        if (any_deferred) break;
    }

    i32 res = VK_SUCCESS;
    ProfClock::time_point ts0;
    if (g_prof.enabled) ts0 = ProfClock::now();
    if (!any_deferred) {
        res = g_state.vk.QueueSubmit(queue, count, count ? host.data() : nullptr, fence);
        if (g_prof.enabled) {
            g_prof.cur_submit_host_ns += static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(ProfClock::now() - ts0).count());
        }
    } else {
        // At least one submitted guest command buffer was split into host
        // segments by a deferred ASTC copy. Host command buffers cannot contain
        // marker commands, so submit each segment on the queue in order, run the
        // deferred decode/upload between segments, and attach guest semaphores
        // and the guest fence to the right host submission.
        struct Unit {
            bool marker = false;
            VkCommandBuffer cmd = 0;   // 0 for an empty submit info
            const PendingAstcCopy* astc = nullptr;
            VkDevice dev = 0;
            u32 family = 0;
        };
        VkDevice default_dev = g_state.devices.empty() ? 0 : g_state.devices[0];
        u32 default_family = 0;
        if (!g_state.cmd_buffers.empty()) default_family = g_state.cmd_buffers.begin()->second.queue_family;

        std::vector<std::vector<Unit>> plans(count);
        int last_host_plan = -1, last_host_unit = -1;
        for (u32 i = 0; i < count; ++i) {
            const SubmitHold& h = holds[i];
            if (h.cmds.empty()) {
                Unit u;
                u.dev = default_dev;
                u.family = default_family;
                plans[i].push_back(u);
            } else {
                for (VkCommandBuffer c : h.cmds) {
                    auto rit = g_state.cmd_records.find(c);
                    if (rit != g_state.cmd_records.end() && rit->second.has_marker) {
                        const CmdRecordState& rs = rit->second;
                        for (const CmdSegment& seg : rs.segments) {
                            Unit u;
                            u.dev = rs.device ? rs.device : default_dev;
                            u.family = rs.queue_family;
                            if (seg.marker) {
                                u.marker = true;
                                u.astc = &seg.astc;
                            } else {
                                u.cmd = seg.host_cmd;
                            }
                            plans[i].push_back(u);
                        }
                    } else {
                        Unit u;
                        u.cmd = c;
                        auto bi = g_state.cmd_buffers.find(c);
                        if (bi != g_state.cmd_buffers.end()) {
                            u.dev = bi->second.device;
                            u.family = bi->second.queue_family;
                        } else if (rit != g_state.cmd_records.end()) {
                            u.dev = rit->second.device;
                            u.family = rit->second.queue_family;
                        }
                        if (!u.dev) u.dev = default_dev;
                        plans[i].push_back(u);
                    }
                }
            }
            for (size_t k = 0; k < plans[i].size(); ++k) {
                if (!plans[i][k].marker) {
                    last_host_plan = static_cast<int>(i);
                    last_host_unit = static_cast<int>(k);
                }
            }
        }

        std::string seg_err;
        for (u32 i = 0; i < count && res == VK_SUCCESS; ++i) {
            std::vector<Unit>& units = plans[i];
            int first_host = -1, last_host = -1;
            for (size_t k = 0; k < units.size(); ++k) {
                if (units[k].marker) continue;
                if (first_host < 0) first_host = static_cast<int>(k);
                last_host = static_cast<int>(k);
            }
            for (size_t k = 0; k < units.size(); ++k) {
                Unit& u = units[k];
                if (u.marker) {
                    std::string merr;
                    if (!execute_deferred_astc(queue, *u.astc, merr)) {
                        g_state.astc_upload_failures_total++;
                        g_state.astc_skipped_copies_total++;
                        vkb_logf("VKBRIDGE",
                                 "deferred ASTC copy failed at submit time: %s; source image left unuploaded",
                                 merr.c_str());
                    }
                    continue;
                }
                const bool is_first = (static_cast<int>(k) == first_host);
                const bool is_last = (static_cast<int>(k) == last_host);
                const bool is_global_last = (static_cast<int>(i) == last_host_plan &&
                                             static_cast<int>(k) == last_host_unit);
                VkSubmitInfo si{};
                si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                si.waitSemaphoreCount = is_first ? holds[i].info.waitSemaphoreCount : 0;
                si.pWaitSemaphores = is_first ? holds[i].info.pWaitSemaphores : nullptr;
                si.pWaitDstStageMask = is_first ? holds[i].info.pWaitDstStageMask : nullptr;
                si.commandBufferCount = u.cmd ? 1 : 0;
                si.pCommandBuffers = u.cmd ? &u.cmd : nullptr;
                si.signalSemaphoreCount = is_last ? holds[i].info.signalSemaphoreCount : 0;
                si.pSignalSemaphores = is_last ? holds[i].info.pSignalSemaphores : nullptr;

                AuxRecord* aux = nullptr;
                if (!is_global_last) {
                    std::string aerr;
                    if (!ensure_aux(u.dev, u.family, aux, aerr)) {
                        res = VK_ERROR_INITIALIZATION_FAILED;
                        seg_err = aerr;
                        break;
                    }
                    res = g_state.vk.ResetFences(aux->device, 1, &aux->util_fence);
                    if (res != VK_SUCCESS) {
                        seg_err = "host vkResetFences(segment) failed (" + res_name(res) + ")";
                        break;
                    }
                }
                ProfClock::time_point tseg0;
                if (g_prof.enabled) tseg0 = ProfClock::now();
                res = g_state.vk.QueueSubmit(queue, 1, &si, is_global_last ? fence : aux->util_fence);
                if (g_prof.enabled) {
                    g_prof.cur_submit_host_ns += static_cast<u64>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(ProfClock::now() - tseg0).count());
                }
                if (res != VK_SUCCESS) {
                    seg_err = "host vkQueueSubmit(segment) failed (" + res_name(res) + ")";
                    break;
                }
                if (!is_global_last) {
                    res = g_state.vk.WaitForFences(aux->device, 1, &aux->util_fence, 1, VK_WHOLE_SIZE);
                    if (res != VK_SUCCESS) {
                        seg_err = "host vkWaitForFences(segment) failed (" + res_name(res) + ")";
                        break;
                    }
                }
            }
        }
        if (res != VK_SUCCESS) {
            vkb_logf("VKBRIDGE", "segmented submit failed: %s", seg_err.c_str());
        }
    }

    if (res == VK_SUCCESS) {
        std::vector<StagingAlloc>& dst = fence ? g_state.fence_staging[fence] : g_state.pending_staging;
        for (const SubmitHold& h : holds) {
            for (VkCommandBuffer c : h.cmds) {
                prof_mark_submitted_cmd(c);
                auto it = g_state.cmd_staging.find(c);
                if (it == g_state.cmd_staging.end()) continue;
                dst.insert(dst.end(), it->second.begin(), it->second.end());
                g_state.cmd_staging.erase(it);
            }
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; queue=" + fmt_hex(queue) + " submits=" + desc +
             " fence=" + fmt_hex(fence) + (any_deferred ? " [bridge; segmented for deferred ASTC]" : " [bridge]"), 25);
    return ret_i32(res);
}

// Optional frame readback for evidence: when PB_CAPTURE_DIR is set, copy the
// presented swapchain image to a staging buffer just before present and write
// it as a 24-bit BMP (vk_0001.bmp, ...). This is the engine's real Vulkan output,
// independent of what other windows cover on the desktop.
static void capture_swapchain_frame(VkQueue queue, const std::vector<u64>& chains,
                                    const std::vector<u32>& indices) {
    static int enabled = -1;
    static std::string dir;
    static u64 max_frames = 60;
    static u64 start_frame = 0;
    static u64 stride = 1;
    static u64 present_idx = 0;
    if (enabled < 0) {
        const char* d = getenv("PB_CAPTURE_DIR");
        if (d && *d) {
            enabled = 1;
            dir = d;
            const char* m = getenv("PB_CAPTURE_MAX");
            if (m) {
                long v = atol(m);
                if (v > 0) max_frames = static_cast<u64>(v);
            }
            const char* s = getenv("PB_CAPTURE_START");
            if (s) {
                long v = atol(s);
                if (v > 0) start_frame = static_cast<u64>(v);
            }
            const char* st = getenv("PB_CAPTURE_STRIDE");
            if (st) {
                long v = atol(st);
                if (v > 0) stride = static_cast<u64>(v);
            }
        } else {
            enabled = 0;
        }
    }
    if (!enabled) return;
    const u64 this_present = present_idx++;
    if (g_state.capture_count >= max_frames) return;
    if (this_present < start_frame) return;
    if ((this_present - start_frame) % stride != 0) return;
    if (chains.empty() || indices.empty()) return;
    if (!g_state.vk.CmdPipelineBarrier || !g_state.vk.CmdCopyImageToBuffer) return;
    size_t si = swapchain_index(chains[0]);
    if (si == static_cast<size_t>(-1)) return;
    SwapchainRecord& rec = g_state.swapchains[si];
    const u32 idx = indices[0];
    if (idx >= rec.images.size()) return;
    const VkImage img = rec.images[idx];
    if (!img || !rec.extent.width || !rec.extent.height) return;
    const VkDevice dev = rec.device;
    u32 family = 0;
    auto qit = g_state.queue_family_by_queue.find(queue);
    if (qit != g_state.queue_family_by_queue.end()) family = qit->second;
    AuxRecord* aux = nullptr;
    std::string err;
    if (!ensure_aux(dev, family, aux, err)) {
        vkb_logf("VKBRIDGE", "frame capture: %s", err.c_str());
        return;
    }
    const u64 size = static_cast<u64>(rec.extent.width) * rec.extent.height * 4ull;
    if (!ensure_readback_buffer(*aux, size, err)) {
        vkb_logf("VKBRIDGE", "frame capture: %s", err.c_str());
        return;
    }
    VkCommandBuffer cmd = 0;
    if (!begin_aux_util_cmd(*aux, cmd, err)) {
        vkb_logf("VKBRIDGE", "frame capture: %s", err.c_str());
        return;
    }
    VkImageMemoryBarrier b{};
    b.sType = 45;  // VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER
    // Make render-pass colour writes available to the transfer read; srcAccessMask
    // = 0 gives only an execution dependency and leaves the captured image black
    // on drivers that keep colour writes in a tile/cache until flushed.
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = 0x800;  // VK_ACCESS_TRANSFER_READ_BIT
    b.oldLayout = 1000001002;  // VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
    b.newLayout = 6;           // VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
    b.srcQueueFamilyIndex = 0xFFFFFFFFu;
    b.dstQueueFamilyIndex = 0xFFFFFFFFu;
    b.image = img;
    b.subresourceRange.aspectMask = 1;
    b.subresourceRange.baseMipLevel = 0;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.baseArrayLayer = 0;
    b.subresourceRange.layerCount = 1;
    g_state.vk.CmdPipelineBarrier(cmd, 0x10000 /*ALL_COMMANDS*/, 0x1000 /*TRANSFER*/, 0, 0, nullptr,
                                  0, nullptr, 1, &b);
    VkBufferImageCopy reg{};
    reg.bufferOffset = 0;
    reg.bufferRowLength = 0;
    reg.bufferImageHeight = 0;
    reg.imageSubresource.aspectMask = 1;
    reg.imageSubresource.mipLevel = 0;
    reg.imageSubresource.baseArrayLayer = 0;
    reg.imageSubresource.layerCount = 1;
    reg.imageOffset = {0, 0, 0};
    reg.imageExtent = {rec.extent.width, rec.extent.height, 1};
    g_state.vk.CmdCopyImageToBuffer(cmd, img, 6, aux->readback.buffer, 1, &reg);
    VkImageMemoryBarrier b2 = b;
    b2.srcAccessMask = 0x800;
    b2.dstAccessMask = 0;
    b2.oldLayout = 6;
    b2.newLayout = 1000001002;
    g_state.vk.CmdPipelineBarrier(cmd, 0x1000, 0x10000, 0, 0, nullptr, 0, nullptr, 1, &b2);
    i32 res = g_state.vk.EndCommandBuffer(cmd);
    if (res != VK_SUCCESS) {
        vkb_logf("VKBRIDGE", "frame capture: vkEndCommandBuffer failed (%s)", res_name(res));
        return;
    }
    res = submit_wait_aux_cmd(*aux, queue, cmd, err);
    if (res != VK_SUCCESS) {
        vkb_logf("VKBRIDGE", "frame capture submit: %s", err.c_str());
        return;
    }
    if (g_state.vk.InvalidateMappedMemoryRanges) {
        VkMappedMemoryRange mr{};
        mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        mr.memory = aux->readback.memory;
        mr.offset = 0;
        mr.size = VK_WHOLE_SIZE;
        g_state.vk.InvalidateMappedMemoryRanges(dev, 1, &mr);
    }
    const u8* raw = static_cast<const u8*>(aux->readback.mapped);
    if (!raw) return;
    const int w = static_cast<int>(rec.extent.width), h = static_cast<int>(rec.extent.height);
    const int row_in = w * 4;
    const int row_out = (w * 3 + 3) & ~3;
    const u32 img_size = static_cast<u32>(row_out) * static_cast<u32>(h);
    char path[1024];
    snprintf(path, sizeof(path), "%s\\vk_%04llu.bmp", dir.c_str(),
             static_cast<unsigned long long>(g_state.capture_count + 1));
    FILE* f = nullptr;
    if (fopen_s(&f, path, "wb") != 0 || !f) {
        vkb_logf("VKBRIDGE", "frame capture: cannot write %s", path);
        return;
    }
    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fh.bfSize = fh.bfOffBits + img_size;
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(BITMAPINFOHEADER);
    ih.biWidth = w;
    ih.biHeight = h;
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = img_size;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    const bool bgra = (rec.image_format == 44 || rec.image_format == 50);
    std::vector<u8> row(static_cast<size_t>(row_out), 0);
    u64 nonzero = 0, sum_rgb = 0, total = static_cast<u64>(w) * static_cast<u64>(h);
    u32 max_c = 0;
    for (int y = h - 1; y >= 0; --y) {
        const u8* s = raw + static_cast<size_t>(y) * row_in;
        for (int x = 0; x < w; ++x) {
            const u32 r = s[x * 4 + 0], g = s[x * 4 + 1], b = s[x * 4 + 2];
            if (r | g | b) nonzero++;
            sum_rgb += static_cast<u64>(r) + g + b;
            if (r > max_c) max_c = r;
            if (g > max_c) max_c = g;
            if (b > max_c) max_c = b;
            if (bgra) {
                row[x * 3 + 0] = s[x * 4 + 0];
                row[x * 3 + 1] = s[x * 4 + 1];
                row[x * 3 + 2] = s[x * 4 + 2];
            } else {
                row[x * 3 + 0] = s[x * 4 + 2];
                row[x * 3 + 1] = s[x * 4 + 1];
                row[x * 3 + 2] = s[x * 4 + 0];
            }
        }
        fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);
    g_state.capture_count++;
    {
        const u64 rp_count = g_state.image_render_passes.count(img) ? g_state.image_render_passes[img] : 0;
        const u64 last_fb = g_state.image_last_framebuffer.count(img) ? g_state.image_last_framebuffer[img] : 0;
        vkb_logf("VKBRIDGE",
                 "captured swapchain frame %llu (%dx%d format=%d) image=0x%llx renderPassesTargetingImage=%llu "
                 "lastFramebuffer=0x%llx nonzeroPixels=%llu/%llu maxChannel=%u sumRgb=%llu -> %s",
                 static_cast<unsigned long long>(g_state.capture_count), w, h, rec.image_format,
                 static_cast<unsigned long long>(img), static_cast<unsigned long long>(rp_count),
                 static_cast<unsigned long long>(last_fb), static_cast<unsigned long long>(nonzero),
                 static_cast<unsigned long long>(total), max_c, static_cast<unsigned long long>(sum_rgb),
                 path);
    }
}

// PB_FRAME_DIAG: read back the first bytes of a (device-local) VkBuffer via a
// staging copy and log them as hex + floats (NOTES 19.49: check whether the
// 112 MB world vertex buffer / index buffer actually contain mesh data).
static void diag_read_buffer_head(VkQueue queue, VkBuffer buf, const char* tag, u64 nbytes) {
    if (!buf) return;
    auto bit = g_state.buffers.find(buf);
    if (bit == g_state.buffers.end()) return;
    const BufferRecord& br = bit->second;
    const u64 n = std::min<u64>(nbytes, br.size);
    if (!n) return;
    const VkDevice dev = br.device;
    u32 family = 0;
    auto qit = g_state.queue_family_by_queue.find(queue);
    if (qit != g_state.queue_family_by_queue.end()) family = qit->second;
    AuxRecord* aux = nullptr;
    std::string err;
    if (!ensure_aux(dev, family, aux, err)) return;
    if (!ensure_readback_buffer(*aux, n, err)) return;
    VkCommandBuffer cmd = 0;
    if (!begin_aux_util_cmd(*aux, cmd, err)) return;
    VkBufferCopy bc{};
    bc.srcOffset = 0;
    bc.dstOffset = 0;
    bc.size = n;
    g_state.vk.CmdCopyBuffer(cmd, buf, aux->readback.buffer, 1, &bc);
    i32 res = g_state.vk.EndCommandBuffer(cmd);
    if (res == VK_SUCCESS) res = submit_wait_aux_cmd(*aux, queue, cmd, err);
    if (res != VK_SUCCESS) {
        vkb_logf("VKBRIDGE", "FRAMEDIAG buffer %s readback failed: %s", tag, err.c_str());
        return;
    }
    if (g_state.vk.InvalidateMappedMemoryRanges) {
        VkMappedMemoryRange mr{};
        mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        mr.memory = aux->readback.memory;
        mr.offset = 0;
        mr.size = VK_WHOLE_SIZE;
        g_state.vk.InvalidateMappedMemoryRanges(dev, 1, &mr);
    }
    const u8* raw = static_cast<const u8*>(aux->readback.mapped);
    if (!raw) return;
    char hx[129];
    const u64 hn = std::min<u64>(n, 64);
    for (u64 i = 0; i < hn; ++i) snprintf(hx + i * 2, 3, "%02x", raw[i]);
    hx[hn * 2] = '\0';
    char fl[160];
    fl[0] = '\0';
    int off = 0;
    for (int i = 0; i < 4 && static_cast<u64>((i + 1) * 4) <= n; ++i) {
        float fv = 0.0f;
        memcpy(&fv, raw + i * 4, 4);
        off += snprintf(fl + off, sizeof(fl) - off, "%s%.4g", i ? "," : "", static_cast<double>(fv));
    }
    vkb_logf("VKBRIDGE", "FRAMEDIAG buffer %s handle=0x%llx size=%llu head64=%s floats=[%s]",
             tag, static_cast<unsigned long long>(buf),
             static_cast<unsigned long long>(br.size), hx, fl);
}

// PB_FRAME_DIAG: read back a few HDR render targets (guest format 122 =
// B10G11R11_UFLOAT) at present time and log non-zero statistics, to tell whether
// the 3D passes produce colour or black (NOTES 19.46).
static void frame_diag_readback(VkQueue queue) {
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("PB_FRAME_DIAG") ? 1 : 0;
    if (!enabled || g_state.frame_diag_readbacks >= 60) return;
    // Only after the first two presents (which happen during loading): present
    // #3 is the first frame after the loader release in the cold runs.
    // PB_FRAME_DIAG_MINPRESENT=N delays readbacks to a later frame (NOTES 19.50).
    {
        static u64 min_present = 0;
        static bool min_present_init = false;
        if (!min_present_init) {
            min_present_init = true;
            const char* mp = getenv("PB_FRAME_DIAG_MINPRESENT");
            min_present = (mp && mp[0]) ? static_cast<u64>(atoi(mp)) : 2ull;
        }
        if (g_state.present_frames < min_present) return;
    }
    if (!g_state.vk.CmdPipelineBarrier || !g_state.vk.CmdCopyImageToBuffer) return;
    if (!g_state.diag_buf_read_done && g_state.diag_big_vbuf) {
        g_state.diag_buf_read_done = true;
        diag_read_buffer_head(queue, g_state.diag_big_vbuf, "bigpass-vbuf", 64);
        if (g_state.diag_big_ibuf)
            diag_read_buffer_head(queue, g_state.diag_big_ibuf, "bigpass-ibuf", 48);
    }
    int picked = 0;
    std::vector<u64> cand;
    for (u64 im : g_state.diag_final_images) cand.push_back(im);
    for (u64 im : g_state.diag_big_pass_images) cand.push_back(im);
    for (u64 img : cand) {
        if (g_state.frame_diag_readbacks >= 60 || picked >= 4) break;
        if (g_state.diag_read_done.count(img)) continue;
        auto iit = g_state.images.find(img);
        if (iit == g_state.images.end()) continue;
        const ImageRecord& ir = iit->second;
        if (ir.extent.width < 16 || ir.extent.height < 16) continue;
        if (ir.extent.width * ir.extent.height > 4000000ull) continue;
        g_state.diag_read_done.insert(img);
        g_state.frame_diag_readbacks++;
        picked++;
        const VkDevice dev = ir.device;
        u32 family = 0;
        auto qit = g_state.queue_family_by_queue.find(queue);
        if (qit != g_state.queue_family_by_queue.end()) family = qit->second;
        AuxRecord* aux = nullptr;
        std::string err;
        if (!ensure_aux(dev, family, aux, err)) {
            vkb_logf("VKBRIDGE", "FRAMEDIAG hdr readback: %s", err.c_str());
            continue;
        }
        const u64 size = static_cast<u64>(ir.extent.width) * ir.extent.height * 4ull;
        if (!ensure_readback_buffer(*aux, size, err)) {
            vkb_logf("VKBRIDGE", "FRAMEDIAG hdr readback: %s", err.c_str());
            continue;
        }
        VkCommandBuffer cmd = 0;
        if (!begin_aux_util_cmd(*aux, cmd, err)) continue;
        VkImageMemoryBarrier b{};
        b.sType = 45;
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = 0x800;
        b.oldLayout = 0;   // UNDEFINED (diagnostic: don't care about previous layout)
        b.newLayout = 6;   // TRANSFER_SRC_OPTIMAL
        b.srcQueueFamilyIndex = 0xFFFFFFFFu;
        b.dstQueueFamilyIndex = 0xFFFFFFFFu;
        b.image = img;
        b.subresourceRange.aspectMask = 1;
        b.subresourceRange.baseMipLevel = 0;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.baseArrayLayer = 0;
        b.subresourceRange.layerCount = 1;
        g_state.vk.CmdPipelineBarrier(cmd, 0x10000, 0x1000, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy reg{};
        reg.imageSubresource.aspectMask = 1;
        reg.imageSubresource.layerCount = 1;
        reg.imageExtent = {ir.extent.width, ir.extent.height, 1};
        g_state.vk.CmdCopyImageToBuffer(cmd, img, 6, aux->readback.buffer, 1, &reg);
        VkImageMemoryBarrier b2 = b;
        b2.srcAccessMask = 0x800;
        b2.dstAccessMask = 0;
        b2.oldLayout = 6;
        b2.newLayout = 0;
        g_state.vk.CmdPipelineBarrier(cmd, 0x1000, 0x10000, 0, 0, nullptr, 0, nullptr, 1, &b2);
        i32 res = g_state.vk.EndCommandBuffer(cmd);
        if (res == VK_SUCCESS) res = submit_wait_aux_cmd(*aux, queue, cmd, err);
        if (res != VK_SUCCESS) {
            vkb_logf("VKBRIDGE", "FRAMEDIAG hdr readback submit failed: %s", err.c_str());
            continue;
        }
        if (g_state.vk.InvalidateMappedMemoryRanges) {
            VkMappedMemoryRange mr{};
            mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
            mr.memory = aux->readback.memory;
            mr.offset = 0;
            mr.size = VK_WHOLE_SIZE;
            g_state.vk.InvalidateMappedMemoryRanges(dev, 1, &mr);
        }
        const u8* raw = static_cast<const u8*>(aux->readback.mapped);
        if (!raw) continue;
        u64 nonzero = 0, sum = 0;
        const u64 total = static_cast<u64>(ir.extent.width) * ir.extent.height;
        u8 maxb = 0;
        for (u64 i = 0; i < total; ++i) {
            const u8* px = raw + i * 4;
            const u32 any = px[0] | px[1] | px[2] | px[3];
            if (any) nonzero++;
            sum += static_cast<u64>(px[0]) + px[1] + px[2];
            if (px[0] > maxb) maxb = px[0];
            if (px[1] > maxb) maxb = px[1];
            if (px[2] > maxb) maxb = px[2];
        }
        // Dump the image as BMP (NOTES 19.49): lets us see what the game already
        // rendered into the 512x272 final-pass input, HDR targets, etc.
        {
            static int bmp_dumps = 0;
            const char* ddir = getenv("PB_FRAME_DIAG_DIR");
            if (ddir && *ddir && bmp_dumps < 12) {
                char bpath[1024];
                snprintf(bpath, sizeof(bpath), "%s\\img_%d_fmt%d_%ux%u.bmp", ddir, bmp_dumps,
                         ir.guest_format, ir.extent.width, ir.extent.height);
                FILE* bf = nullptr;
                if (fopen_s(&bf, bpath, "wb") == 0 && bf) {
                    const int W = static_cast<int>(ir.extent.width);
                    const int H = static_cast<int>(ir.extent.height);
                    const int row_out = (W * 3 + 3) & ~3;
                    const u32 img_size = static_cast<u32>(row_out) * static_cast<u32>(H);
                    BITMAPFILEHEADER fh{};
                    fh.bfType = 0x4D42;
                    fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
                    fh.bfSize = fh.bfOffBits + img_size;
                    BITMAPINFOHEADER ih{};
                    ih.biSize = sizeof(BITMAPINFOHEADER);
                    ih.biWidth = W;
                    ih.biHeight = H;
                    ih.biPlanes = 1;
                    ih.biBitCount = 24;
                    ih.biCompression = BI_RGB;
                    ih.biSizeImage = img_size;
                    fwrite(&fh, sizeof(fh), 1, bf);
                    fwrite(&ih, sizeof(ih), 1, bf);
                    std::vector<u8> row(static_cast<size_t>(row_out), 0);
                    auto f11 = [](u32 v, int mant_bits) -> double {
                        const u32 e = (v >> mant_bits) & 0x1F;
                        const u32 m = v & ((1u << mant_bits) - 1);
                        const double frac = static_cast<double>(m) / static_cast<double>(1u << mant_bits);
                        if (e == 0) return frac * 0.00006103515625;  // 2^-14
                        if (e == 31) return 1.0;
                        return (1.0 + frac) * pow(2.0, static_cast<double>(e) - 15.0);
                    };
                    auto half = [](unsigned short h) -> double {
                        const u32 s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
                        double v;
                        if (e == 0) v = (static_cast<double>(m) / 1024.0) * 0.00006103515625;
                        else if (e == 31) v = 1.0;
                        else v = (1.0 + static_cast<double>(m) / 1024.0) * pow(2.0, static_cast<double>(e) - 15.0);
                        return s ? -v : v;
                    };
                    auto to8 = [](double v) -> u8 {
                        if (v < 0.0) v = 0.0;
                        if (v > 1.0) v = 1.0;
                        return static_cast<u8>(v * 255.0 + 0.5);
                    };
                    for (int y = H - 1; y >= 0; --y) {
                        const u8* srow = raw + static_cast<size_t>(y) * W * 4;
                        for (int x = 0; x < W; ++x) {
                            u8 r = 0, g = 0, b = 0;
                            const u8* px = srow + x * 4;
                            if (ir.guest_format == 122) {
                                const u32 v = static_cast<u32>(px[0]) | (static_cast<u32>(px[1]) << 8) |
                                              (static_cast<u32>(px[2]) << 16) | (static_cast<u32>(px[3]) << 24);
                                r = to8(f11(v & 0x7FF, 6));
                                g = to8(f11((v >> 11) & 0x7FF, 6));
                                b = to8(f11((v >> 22) & 0x3FF, 5));
                            } else if (ir.guest_format == 64) {
                                const u32 v = static_cast<u32>(px[0]) | (static_cast<u32>(px[1]) << 8) |
                                              (static_cast<u32>(px[2]) << 16) | (static_cast<u32>(px[3]) << 24);
                                r = static_cast<u8>((v & 0x3FF) >> 2);
                                g = static_cast<u8>(((v >> 10) & 0x3FF) >> 2);
                                b = static_cast<u8>(((v >> 20) & 0x3FF) >> 2);
                            } else if (ir.guest_format == 37 || ir.guest_format == 43) {
                                r = px[0]; g = px[1]; b = px[2];
                            } else if (ir.guest_format == 97) {
                                r = to8(half(static_cast<unsigned short>(px[0] | (px[1] << 8))));
                                g = to8(half(static_cast<unsigned short>(px[2] | (px[3] << 8))));
                                b = r;
                            } else if (ir.guest_format == 76) {
                                r = g = b = to8(half(static_cast<unsigned short>(px[0] | (px[1] << 8))));
                            } else if (ir.guest_format == 100) {
                                float fv = 0.0f;
                                memcpy(&fv, px, 4);
                                r = g = b = to8(static_cast<double>(fv));
                            } else {
                                b = px[0]; g = px[1]; r = px[2];
                            }
                            row[x * 3 + 0] = b;
                            row[x * 3 + 1] = g;
                            row[x * 3 + 2] = r;
                        }
                        fwrite(row.data(), 1, row.size(), bf);
                    }
                    fclose(bf);
                    bmp_dumps++;
                    vkb_logf("VKBRIDGE", "FRAMEDIAG bmp saved %s", bpath);
                }
            }
        }
        vkb_logf("VKBRIDGE",
                 "FRAMEDIAG hdr image=0x%llx fmt=%d %ux%u nonzero=%llu/%llu avgByte=%.2f maxByte=%u%s%s",
                 static_cast<unsigned long long>(img), ir.guest_format,
                 ir.extent.width, ir.extent.height,
                 static_cast<unsigned long long>(nonzero),
                 static_cast<unsigned long long>(total),
                 total ? static_cast<double>(sum) / (static_cast<double>(total) * 3.0) : 0.0,
                 static_cast<unsigned>(maxb),
                 g_state.diag_final_images.count(img) ? " [final-pass-sampled]" : "",
                 g_state.diag_big_pass_images.count(img) ? " [big-pass-att0]" : "");
    }
}

static u64 h_vk_queue_present(const std::string& name, const u64* a, u64 lr) {
    const VkQueue queue = a[0];
    const u64 pinfo = a[1];
    if (!queue || !pinfo) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkQueue/pPresentInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GPresentInfoKHR gi{};
    if (!g_read(pinfo, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkPresentInfoKHR]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkQueuePresentKHR", gi.pNext);
    if (gi.swapchainCount == 0 || gi.swapchainCount > 64) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [invalid swapchainCount=" +
                 std::to_string(gi.swapchainCount) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<u64> waits, chains;
    std::vector<u32> indices;
    if (!read_u64_array(gi.pWaitSemaphores, gi.waitSemaphoreCount, waits, 4096) ||
        !read_u64_array(gi.pSwapchains, gi.swapchainCount, chains, 64) ||
        !read_u32_array(gi.pImageIndices, gi.swapchainCount, indices, 64)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkPresentInfoKHR arrays]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<i32> results(gi.swapchainCount, 0);
    VkPresentInfoKHR hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    hi.pNext = nullptr;
    hi.waitSemaphoreCount = gi.waitSemaphoreCount;
    hi.pWaitSemaphores = waits.empty() ? nullptr : waits.data();
    hi.swapchainCount = gi.swapchainCount;
    hi.pSwapchains = chains.data();
    hi.pImageIndices = indices.data();
    hi.pResults = gi.pResults ? results.data() : nullptr;
    if (getenv("PB_DEBUG_VARIANTS")) {
        vkb_logf("VKBRIDGE", "PB_DEBUG_VARIANTS present #%llu uses variant=%llu "
                             "(0=orig,1=no-blend,2=no-cull,3=no-depth,4=no-stencil,5=all)",
                 static_cast<unsigned long long>(g_state.present_frames + 1),
                 static_cast<unsigned long long>((g_state.present_frames / 2) % 6));
    }
    capture_swapchain_frame(queue, chains, indices);
    frame_diag_readback(queue);
    g_state.present_frames++;
    {
        // PB_FPS=1 (NOTES 19.59): log the present rate every 5 s (FPS measurement).
        static int fps_on = -1;
        if (fps_on < 0) {
            const char* e = getenv("PB_FPS");
            fps_on = (e && e[0] && e[0] != '0') ? 1 : 0;
        }
        if (fps_on) {
            static u64 last_t = 0, last_n = 0;
            const u64 now_ms = GetTickCount64();
            if (last_t == 0) {
                last_t = now_ms;
                last_n = g_state.present_frames;
            } else if (now_ms - last_t >= 5000) {
                const double dt = static_cast<double>(now_ms - last_t) / 1000.0;
                const double fps = static_cast<double>(g_state.present_frames - last_n) / dt;
                vkb_logf("FPS", "FPSLOG presents=%llu fps=%.2f frame_ms=%.1f",
                         static_cast<unsigned long long>(g_state.present_frames), fps,
                         fps > 0.0 ? 1000.0 / fps : 0.0);
                last_t = now_ms;
                last_n = g_state.present_frames;
            }
        }
    }
    const bool prof_t = g_prof.enabled;
    ProfClock::time_point tp0;
    if (prof_t) tp0 = ProfClock::now();
    i32 res = g_state.vk.QueuePresentKHR(queue, &hi);
    if (prof_t) {
        g_prof.cur_present_host_ns += static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(ProfClock::now() - tp0).count());
        prof_close_frame_locked();
        if (g_prof.window_frames >= static_cast<u64>(g_prof.every)) {
            prof_flush_window_locked(false);
        }
    }
    if (gi.pResults) {
        g_write_bytes(gi.pResults, results.data(), results.size() * sizeof(i32));
    }
    std::string idx_desc = "[";
    for (size_t i = 0; i < indices.size(); ++i) {
        if (i) idx_desc += ", ";
        idx_desc += std::to_string(indices[i]);
    }
    idx_desc += "]";
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; queue=" + fmt_hex(queue) + " waits=" +
             std::to_string(gi.waitSemaphoreCount) + " swapchains=" + fmt_hex(chains[0]) +
             " imageIndices=" + idx_desc + " [bridge]", 20);
    return ret_i32(res);
}

static u64 h_vk_acquire_next_image(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkSwapchainKHR sw = a[1];
    const u64 timeout = a[2];
    const VkSemaphore sem = a[3];
    const VkFence fence = a[4];
    const u64 pindex = a[5];
    if (!dev || !sw || !pindex) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/VkSwapchainKHR/pImageIndex]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    u32 index = 0xFFFFFFFFu;
    i32 res = g_state.vk.AcquireNextImageKHR(dev, sw, timeout, sem, fence, &index);
    if (res == VK_SUCCESS || res == 1000001003 /* VK_SUBOPTIMAL_KHR */) {
        if (!g_write_u32(pindex, index)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> " + res_name(res) + " but could not write pImageIndex=" + fmt_hex(pindex));
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; swapchain=" + fmt_hex(sw) + " timeout=" +
             std::to_string(timeout) + " semaphore=" + fmt_hex(sem) + " fence=" + fmt_hex(fence) +
             " imageIndex=" + std::to_string(index) + " [bridge]", 20);
    return ret_i32(res);
}

static u64 h_vk_create_descriptor_set_layout(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], pset_layout = a[3];
    if (!dev || !pcreate || !pset_layout) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pSetLayout]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GDescriptorSetLayoutCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkDescriptorSetLayoutCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateDescriptorSetLayout", gi.pNext);
    log_palloc_ignored("vkCreateDescriptorSetLayout", palloc);
    std::vector<GDescriptorSetLayoutBinding> gb;
    if (!read_guest_array(gi.pBindings, gi.bindingCount, gb, 4096)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pBindings/bindingCount=" +
                 std::to_string(gi.bindingCount) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<std::vector<u64>> imm(gb.size());
    std::vector<VkDescriptorSetLayoutBinding> hb(gb.size());
    std::string bdesc = "[";
    for (size_t i = 0; i < gb.size(); ++i) {
        const GDescriptorSetLayoutBinding& b = gb[i];
        if (b.pImmutableSamplers && b.descriptorCount > 0) {
            if (!read_u64_array(b.pImmutableSamplers, b.descriptorCount, imm[i], 256)) {
                VKB_LOG_CALL(name.c_str(), a, lr,
                         "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pImmutableSamplers for binding " +
                         std::to_string(b.binding) + "]");
                return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
            }
        }
        VkDescriptorSetLayoutBinding h{};
        h.binding = b.binding;
        h.descriptorType = b.descriptorType;
        h.descriptorCount = b.descriptorCount;
        h.stageFlags = b.stageFlags;
        h.pImmutableSamplers = imm[i].empty() ? nullptr : imm[i].data();
        hb[i] = h;
        if (i) bdesc += ", ";
        bdesc += "{binding=" + std::to_string(b.binding) + ", type=" + std::to_string(b.descriptorType) +
                 ", count=" + std::to_string(b.descriptorCount) + ", stages=0x" +
                 fmt_hex(b.stageFlags).substr(2) + "}";
    }
    bdesc += "]";
    VkDescriptorSetLayoutCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    hi.bindingCount = static_cast<u32>(hb.size());
    hi.pBindings = hb.empty() ? nullptr : hb.data();
    VkDescriptorSetLayout layout = 0;
    i32 res = g_state.vk.CreateDescriptorSetLayout(dev, &hi, nullptr, &layout);
    if (res == VK_SUCCESS && layout) {
        if (!g_write_u64(pset_layout, layout)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pSetLayout");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkDescriptorSetLayout=" + fmt_hex(layout) +
             " bindings=" + bdesc + " [bridge]", 60);
    return ret_i32(res);
}

static u64 h_vk_create_pipeline_layout(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], playout = a[3];
    if (!dev || !pcreate || !playout) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pPipelineLayout]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GPipelineLayoutCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkPipelineLayoutCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreatePipelineLayout", gi.pNext);
    log_palloc_ignored("vkCreatePipelineLayout", palloc);
    std::vector<u64> sets;
    if (!read_u64_array(gi.pSetLayouts, gi.setLayoutCount, sets, 4096)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pSetLayouts]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<VkPushConstantRange> ranges;
    if (!read_guest_array(gi.pPushConstantRanges, gi.pushConstantRangeCount, ranges, 4096)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pPushConstantRanges]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkPipelineLayoutCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    hi.setLayoutCount = static_cast<u32>(sets.size());
    hi.pSetLayouts = sets.empty() ? nullptr : sets.data();
    hi.pushConstantRangeCount = static_cast<u32>(ranges.size());
    hi.pPushConstantRanges = ranges.empty() ? nullptr : ranges.data();
    VkPipelineLayout layout = 0;
    i32 res = g_state.vk.CreatePipelineLayout(dev, &hi, nullptr, &layout);
    if (res == VK_SUCCESS && layout) {
        if (!g_write_u64(playout, layout)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pPipelineLayout");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkPipelineLayout=" + fmt_hex(layout) + " sets=" +
             std::to_string(sets.size()) + " pushConstantRanges=" + std::to_string(ranges.size()) +
             " [bridge]", 60);
    return ret_i32(res);
}

static u64 h_vk_create_descriptor_pool(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], ppool = a[3];
    if (!dev || !pcreate || !ppool) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pDescriptorPool]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GDescriptorPoolCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkDescriptorPoolCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateDescriptorPool", gi.pNext);
    log_palloc_ignored("vkCreateDescriptorPool", palloc);
    std::vector<VkDescriptorPoolSize> sizes;
    if (!read_guest_array(gi.pPoolSizes, gi.poolSizeCount, sizes, 4096)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pPoolSizes]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkDescriptorPoolCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    hi.maxSets = gi.maxSets;
    hi.poolSizeCount = static_cast<u32>(sizes.size());
    hi.pPoolSizes = sizes.empty() ? nullptr : sizes.data();
    VkDescriptorPool pool = 0;
    i32 res = g_state.vk.CreateDescriptorPool(dev, &hi, nullptr, &pool);
    if (res == VK_SUCCESS && pool) {
        if (!g_write_u64(ppool, pool)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pDescriptorPool");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkDescriptorPool=" + fmt_hex(pool) + " maxSets=" +
             std::to_string(gi.maxSets) + " poolSizes=" + std::to_string(sizes.size()) +
             " flags=0x" + fmt_hex(gi.flags).substr(2) + " [bridge]", 60);
    return ret_i32(res);
}

static u64 h_vk_allocate_descriptor_sets(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 palloc_info = a[1], psets = a[2];
    if (!dev || !palloc_info || !psets) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pAllocateInfo/pDescriptorSets]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GDescriptorSetAllocateInfo gi{};
    if (!g_read(palloc_info, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkDescriptorSetAllocateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkAllocateDescriptorSets", gi.pNext);
    if (gi.descriptorSetCount == 0 || gi.descriptorSetCount > 4096) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [invalid descriptorSetCount=" +
                 std::to_string(gi.descriptorSetCount) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<u64> layouts;
    if (!read_u64_array(gi.pSetLayouts, gi.descriptorSetCount, layouts, 4096)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pSetLayouts]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkDescriptorSetAllocateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    hi.pNext = nullptr;
    hi.descriptorPool = gi.descriptorPool;
    hi.descriptorSetCount = static_cast<u32>(layouts.size());
    hi.pSetLayouts = layouts.data();
    std::vector<u64> out(layouts.size(), 0);
    i32 res = g_state.vk.AllocateDescriptorSets(dev, &hi, out.data());
    if (res == VK_SUCCESS) {
        if (!g_write_bytes(psets, out.data(), out.size() * sizeof(u64))) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_SUCCESS but could not write pDescriptorSets=" + fmt_hex(psets));
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; pool=" + fmt_hex(hi.descriptorPool) + " sets=" +
             std::to_string(out.size()) + " first=" + fmt_hex(out.empty() ? 0 : out[0]) +
             " [bridge]", 60);
    return ret_i32(res);
}

struct WriteHold {
    std::vector<VkDescriptorImageInfo> imgs;
    std::vector<VkDescriptorBufferInfo> bufs;
    std::vector<u64> views;
    VkWriteDescriptorSet h{};
};

static u64 h_vk_update_descriptor_sets(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u32 write_count = static_cast<u32>(a[1]);
    const u64 pwrite = a[2];
    const u32 copy_count = static_cast<u32>(a[3]);
    const u64 pcopy = a[4];
    if (!dev || !known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unknown VkDevice handle; host call skipped]");
        return 0;
    }
    if (write_count > 4096 || copy_count > 4096) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [write/copy count too large; host call skipped]");
        return 0;
    }
    std::vector<GWriteDescriptorSet> gw;
    if (!read_guest_array(pwrite, write_count, gw, 4096)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unreadable pDescriptorWrites; host call skipped]");
        return 0;
    }
    std::vector<WriteHold> holds(gw.size());
    std::string desc = "[";
    for (size_t i = 0; i < gw.size(); ++i) {
        const GWriteDescriptorSet& g = gw[i];
        WriteHold& h = holds[i];
        const u32 dt = g.descriptorType;
        if (dt == 0 || dt == 1 || dt == 2 || dt == 3 || dt == 10) {
            if (!read_guest_array(g.pImageInfo, g.descriptorCount, h.imgs, 4096)) {
                VKB_LOG_CALL(name.c_str(), a, lr,
                         "-> void [unreadable pImageInfo for write " + std::to_string(i) +
                         "; host call skipped]");
                return 0;
            }
        } else if (dt == 4 || dt == 5) {
            if (!read_u64_array(g.pTexelBufferView, g.descriptorCount, h.views, 4096)) {
                VKB_LOG_CALL(name.c_str(), a, lr,
                         "-> void [unreadable pTexelBufferView for write " + std::to_string(i) +
                         "; host call skipped]");
                return 0;
            }
        } else if (dt == 6 || dt == 7 || dt == 8 || dt == 9) {
            if (!read_guest_array(g.pBufferInfo, g.descriptorCount, h.bufs, 4096)) {
                VKB_LOG_CALL(name.c_str(), a, lr,
                         "-> void [unreadable pBufferInfo for write " + std::to_string(i) +
                         "; host call skipped]");
                return 0;
            }
        }
        h.h.sType = g.sType ? g.sType : VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        h.h.pNext = nullptr;
        h.h.dstSet = g.dstSet;
        h.h.dstBinding = g.dstBinding;
        h.h.dstArrayElement = g.dstArrayElement;
        h.h.descriptorCount = g.descriptorCount;
        h.h.descriptorType = dt;
        h.h.pImageInfo = h.imgs.empty() ? nullptr : h.imgs.data();
        h.h.pBufferInfo = h.bufs.empty() ? nullptr : h.bufs.data();
        h.h.pTexelBufferView = h.views.empty() ? nullptr : h.views.data();
        if (i) desc += ", ";
        desc += "{set=" + fmt_hex(g.dstSet) + ", binding=" + std::to_string(g.dstBinding) +
                ", arrayElem=" + std::to_string(g.dstArrayElement) + ", count=" +
                std::to_string(g.descriptorCount) + ", type=" + std::to_string(dt) + "}";
    }
    desc += "]";
    std::vector<GCopyDescriptorSet> gc;
    if (!read_guest_array(pcopy, copy_count, gc, 4096)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unreadable pDescriptorCopies; host call skipped]");
        return 0;
    }
    std::vector<VkCopyDescriptorSet> copies(gc.size());
    for (size_t i = 0; i < gc.size(); ++i) {
        const GCopyDescriptorSet& g = gc[i];
        VkCopyDescriptorSet& h = copies[i];
        h.sType = g.sType ? g.sType : VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
        h.pNext = nullptr;
        h.srcSet = g.srcSet;
        h.srcBinding = g.srcBinding;
        h.srcArrayElement = g.srcArrayElement;
        h.dstSet = g.dstSet;
        h.dstBinding = g.dstBinding;
        h.dstArrayElement = g.dstArrayElement;
        h.descriptorCount = g.descriptorCount;
    }
    std::vector<VkWriteDescriptorSet> hw(holds.size());
    for (size_t i = 0; i < holds.size(); ++i) hw[i] = holds[i].h;
    // PB_FRAME_DIAG: remember each set's bindings (image views / buffers) so
    // the final pass can report which textures it samples.
    if (getenv("PB_FRAME_DIAG")) {
        for (size_t i = 0; i < holds.size(); ++i) {
            const GWriteDescriptorSet& g = gw[i];
            auto& bindings = g_state.desc_sets[g.dstSet];
            auto& vec = bindings[g.dstBinding];
            vec.clear();
            const u32 n = std::min<u32>(g.descriptorCount, 32);
            if (!holds[i].imgs.empty()) {
                for (u32 j = 0; j < n && j < holds[i].imgs.size(); ++j) {
                    BridgeState::DescBindingInfo b;
                    b.type = g.descriptorType;
                    b.sampler = holds[i].imgs[j].sampler;
                    b.image_view = holds[i].imgs[j].imageView;
                    vec.push_back(b);
                }
            } else if (!holds[i].bufs.empty()) {
                for (u32 j = 0; j < n && j < holds[i].bufs.size(); ++j) {
                    BridgeState::DescBindingInfo b;
                    b.type = g.descriptorType;
                    b.buffer = holds[i].bufs[j].buffer;
                    b.offset = holds[i].bufs[j].offset;
                    b.range = holds[i].bufs[j].range;
                    vec.push_back(b);
                }
            }
        }
    }
    g_state.vk.UpdateDescriptorSets(dev, static_cast<u32>(hw.size()), hw.empty() ? nullptr : hw.data(),
                                    static_cast<u32>(copies.size()),
                                    copies.empty() ? nullptr : copies.data());
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; writes=" + std::to_string(hw.size()) + " " + desc + " copies=" +
             std::to_string(copies.size()) + " [bridge]", 80);
    return 0;
}

static u64 h_vk_create_pipeline_cache(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], pcache = a[3];
    if (!dev || !pcreate || !pcache) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pPipelineCache]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GPipelineCacheCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkPipelineCacheCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreatePipelineCache", gi.pNext);
    log_palloc_ignored("vkCreatePipelineCache", palloc);
    std::vector<u8> initial;
    if (gi.initialDataSize && gi.pInitialData) {
        if (!read_bytes_vec(gi.pInitialData, gi.initialDataSize, initial, 64ull << 20)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pipeline cache initial data]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VkPipelineCacheCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    hi.initialDataSize = initial.size();
    hi.pInitialData = initial.empty() ? nullptr : initial.data();
    VkPipelineCache cache = 0;
    i32 res = g_state.vk.CreatePipelineCache(dev, &hi, nullptr, &cache);
    if (res == VK_SUCCESS && cache) {
        if (!g_write_u64(pcache, cache)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pPipelineCache");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkPipelineCache=" + fmt_hex(cache) +
             " initialDataSize=" + std::to_string(initial.size()) + " [bridge]", 40);
    return ret_i32(res);
}

static u64 h_vk_get_pipeline_cache_data(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkPipelineCache cache = a[1];
    const u64 psize = a[2], pdata = a[3];
    if (!dev || !known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!psize) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL pDataSize]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    u64 cap = 0;
    if (!g_read_u64(psize, cap)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pDataSize]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (cap > (64ull << 20)) cap = 64ull << 20;
    std::vector<u8> buf;
    if (pdata && cap) buf.resize(static_cast<size_t>(cap));
    usz size = static_cast<usz>(buf.size());
    i32 res = g_state.vk.GetPipelineCacheData(dev, cache, &size, pdata ? buf.data() : nullptr);
    if (res == VK_SUCCESS || res == VK_INCOMPLETE) {
        if (pdata && size > buf.size()) size = buf.size();
        if (pdata && size > 0) g_write_bytes(pdata, buf.data(), static_cast<size_t>(size));
        g_write_u64(psize, size);
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; cache=" + fmt_hex(cache) + " dataSize=" +
             std::to_string(size) + (pdata ? " (copied to guest)" : " (size query only)") +
             " [bridge]", 20);
    return ret_i32(res);
}

struct SubpassHold {
    std::vector<VkAttachmentReference> inputs, colors, resolves;
    VkAttachmentReference depth{};
    bool has_depth = false;
    std::vector<u32> preserves;
    VkSubpassDescription h{};
};

static u64 h_vk_create_render_pass(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], prender_pass = a[3];
    if (!dev || !pcreate || !prender_pass) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pRenderPass]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GRenderPassCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkRenderPassCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateRenderPass", gi.pNext);
    log_palloc_ignored("vkCreateRenderPass", palloc);
    std::vector<VkAttachmentDescription> attachments;
    if (!read_guest_array(gi.pAttachments, gi.attachmentCount, attachments, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pAttachments]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<GSubpassDescription> gsubs;
    if (!read_guest_array(gi.pSubpasses, gi.subpassCount, gsubs, 64)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pSubpasses]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<VkSubpassDependency> deps;
    if (!read_guest_array(gi.pDependencies, gi.dependencyCount, deps, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pDependencies]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<SubpassHold> holds(gsubs.size());
    std::vector<VkSubpassDescription> hsubs(gsubs.size());
    for (size_t i = 0; i < gsubs.size(); ++i) {
        const GSubpassDescription& g = gsubs[i];
        SubpassHold& h = holds[i];
        if (!read_guest_array(g.pInputAttachments, g.inputAttachmentCount, h.inputs, 256) ||
            !read_guest_array(g.pColorAttachments, g.colorAttachmentCount, h.colors, 256)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable attachment references in subpass " +
                     std::to_string(i) + "]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        if (g.pResolveAttachments &&
            !read_guest_array(g.pResolveAttachments, g.colorAttachmentCount, h.resolves, 256)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable resolve attachment references in subpass " +
                     std::to_string(i) + "]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        if (g.pDepthStencilAttachment) {
            if (!g_read(g.pDepthStencilAttachment, h.depth)) {
                VKB_LOG_CALL(name.c_str(), a, lr,
                         "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable depth attachment ref in subpass " +
                         std::to_string(i) + "]");
                return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
            }
            h.has_depth = true;
        }
        if (!read_u32_array(g.pPreserveAttachments, g.preserveAttachmentCount, h.preserves, 256)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable preserve attachments in subpass " +
                     std::to_string(i) + "]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        h.h.flags = g.flags;
        h.h.pipelineBindPoint = g.pipelineBindPoint;
        h.h.inputAttachmentCount = static_cast<u32>(h.inputs.size());
        h.h.pInputAttachments = h.inputs.empty() ? nullptr : h.inputs.data();
        h.h.colorAttachmentCount = static_cast<u32>(h.colors.size());
        h.h.pColorAttachments = h.colors.empty() ? nullptr : h.colors.data();
        h.h.pResolveAttachments = h.resolves.empty() ? nullptr : h.resolves.data();
        h.h.pDepthStencilAttachment = h.has_depth ? &h.depth : nullptr;
        h.h.preserveAttachmentCount = static_cast<u32>(h.preserves.size());
        h.h.pPreserveAttachments = h.preserves.empty() ? nullptr : h.preserves.data();
        hsubs[i] = h.h;
    }
    VkRenderPassCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    hi.attachmentCount = static_cast<u32>(attachments.size());
    hi.pAttachments = attachments.empty() ? nullptr : attachments.data();
    hi.subpassCount = static_cast<u32>(hsubs.size());
    hi.pSubpasses = hsubs.empty() ? nullptr : hsubs.data();
    hi.dependencyCount = static_cast<u32>(deps.size());
    hi.pDependencies = deps.empty() ? nullptr : deps.data();
    VkRenderPass rp = 0;
    i32 res = g_state.vk.CreateRenderPass(dev, &hi, nullptr, &rp);
    if (res == VK_SUCCESS && rp) {
        if (!g_write_u64(prender_pass, rp)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pRenderPass");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        RenderPassRecord rpr;
        rpr.device = dev;
        for (const VkAttachmentDescription& ad : attachments) {
            RenderPassAttachmentRecord ar;
            ar.format = static_cast<i32>(ad.format);
            ar.load_op = static_cast<i32>(ad.loadOp);
            ar.store_op = static_cast<i32>(ad.storeOp);
            ar.initial_layout = static_cast<i32>(ad.initialLayout);
            ar.final_layout = static_cast<i32>(ad.finalLayout);
            ar.samples = static_cast<i32>(ad.samples);
            rpr.attachments.push_back(ar);
        }
        if (!gsubs.empty()) {
            for (const VkAttachmentReference& cr : holds[0].colors) {
                rpr.color_refs.push_back(static_cast<i32>(cr.attachment));
            }
            if (holds[0].has_depth) rpr.depth_ref = static_cast<i32>(holds[0].depth.attachment);
        }
        g_state.render_passes[rp] = std::move(rpr);
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkRenderPass=" + fmt_hex(rp) + " attachments=" +
             std::to_string(attachments.size()) + " subpasses=" + std::to_string(hsubs.size()) +
             " dependencies=" + std::to_string(deps.size()) + " [bridge]", 40);
    return ret_i32(res);
}

static u64 h_vk_create_framebuffer(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], pfb = a[3];
    if (!dev || !pcreate || !pfb) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pFramebuffer]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GFramebufferCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkFramebufferCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateFramebuffer", gi.pNext);
    log_palloc_ignored("vkCreateFramebuffer", palloc);
    std::vector<u64> atts;
    if (!read_u64_array(gi.pAttachments, gi.attachmentCount, atts, 64)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pAttachments]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkFramebufferCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    hi.renderPass = gi.renderPass;
    hi.attachmentCount = static_cast<u32>(atts.size());
    hi.pAttachments = atts.empty() ? nullptr : atts.data();
    hi.width = gi.width;
    hi.height = gi.height;
    hi.layers = gi.layers;
    VkFramebuffer fb = 0;
    i32 res = g_state.vk.CreateFramebuffer(dev, &hi, nullptr, &fb);
    if (res == VK_SUCCESS && fb) {
        if (!g_write_u64(pfb, fb)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pFramebuffer");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        FramebufferRecord fbr;
        fbr.device = dev;
        fbr.render_pass = gi.renderPass;
        fbr.views.assign(atts.begin(), atts.end());
        fbr.width = gi.width;
        fbr.height = gi.height;
        g_state.framebuffers[fb] = std::move(fbr);
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkFramebuffer=" + fmt_hex(fb) + " renderPass=" +
             fmt_hex(hi.renderPass) + " attachments=" + std::to_string(atts.size()) + " size=" +
             std::to_string(hi.width) + "x" + std::to_string(hi.height) + "x" +
             std::to_string(hi.layers) + " [bridge]", 40);
    return ret_i32(res);
}

static i32 host_create_image_guarded(VkDevice dev, const VkImageCreateInfo* ci, VkImage* out,
                                     u32* exc_code) {
    *exc_code = 0;
    __try {
        return g_state.vk.CreateImage(dev, ci, nullptr, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *exc_code = static_cast<u32>(GetExceptionCode());
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
}

static u64 h_vk_create_image(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], pimage = a[3];
    if (!dev || !pcreate || !pimage) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pImage]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GImageCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkImageCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateImage", gi.pNext);
    log_palloc_ignored("vkCreateImage", palloc);
    std::vector<u32> qf;
    if (!read_u32_array(gi.pQueueFamilyIndices, gi.queueFamilyIndexCount, qf, 64)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pQueueFamilyIndices]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    AstcFormatInfo af{};
    const bool astc_subst = astc_substitution_active(gi.format, &af);
    VkImageCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    hi.imageType = gi.imageType;
    hi.format = astc_subst ? af.host_format : gi.format;
    hi.extent = gi.extent;
    hi.mipLevels = gi.mipLevels;
    hi.arrayLayers = gi.arrayLayers;
    hi.samples = gi.samples;
    hi.tiling = gi.tiling;
    hi.usage = gi.usage;
    hi.sharingMode = gi.sharingMode;
    hi.queueFamilyIndexCount = static_cast<u32>(qf.size());
    hi.pQueueFamilyIndices = qf.empty() ? nullptr : qf.data();
    hi.initialLayout = gi.initialLayout;
    VkImage img = 0;
    u32 exc_code = 0;
    i32 res = host_create_image_guarded(dev, &hi, &img, &exc_code);
    if (res == VK_SUCCESS && img) {
        if (!g_write_u64(pimage, img)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pImage");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        ImageRecord rec;
        rec.device = dev;
        rec.guest_format = gi.format;
        rec.host_format = hi.format;
        rec.extent = gi.extent;
        rec.mip_levels = std::max(1u, gi.mipLevels);
        rec.array_layers = std::max(1u, gi.arrayLayers);
        rec.samples = std::max(1u, gi.samples);
        rec.astc = astc_subst;
        rec.block_w = af.block_w;
        rec.block_h = af.block_h;
        rec.srgb = af.srgb;
        g_state.images[img] = rec;
        if (astc_subst) g_state.astc_images_substituted_total++;
    }
    const std::string tail =
        "-> " + res_name(res) + "; VkImage=" + fmt_hex(img) + " type=" +
        std::to_string(hi.imageType) + " format=" + fmt_format(gi.format) +
        (astc_subst ? " -> host " + fmt_format(hi.format) + " (ASTC substituted; blocks decoded on upload)" : "") +
        " extent=" +
        std::to_string(hi.extent.width) + "x" + std::to_string(hi.extent.height) + "x" +
        std::to_string(hi.extent.depth) + " mips=" + std::to_string(hi.mipLevels) +
        " layers=" + std::to_string(hi.arrayLayers) + " samples=" + std::to_string(hi.samples) +
        " tiling=" + std::to_string(hi.tiling) + " usage=0x" + fmt_hex(hi.usage).substr(2) +
        (exc_code ? " [host exception 0x" + fmt_hex(exc_code).substr(2) + "]" : "") +
        " [bridge]";
    if (exc_code || res != VK_SUCCESS) log_call(name.c_str(), a, lr, tail);
    else if (astc_subst) log_call(name.c_str(), a, lr, tail, 24);
    else log_call(name.c_str(), a, lr, tail, 120);
    return ret_i32(res);
}

static u64 h_vk_create_image_view(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], pview = a[3];
    if (!dev || !pcreate || !pview) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pImageView]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GImageViewCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkImageViewCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateImageView", gi.pNext);
    log_palloc_ignored("vkCreateImageView", palloc);
    auto iit = g_state.images.find(gi.image);
    const bool astc_view = iit != g_state.images.end() && iit->second.astc;
    VkImageViewCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    hi.image = gi.image;
    hi.viewType = gi.viewType;
    hi.format = astc_view ? iit->second.host_format : gi.format;
    hi.components.r = gi.componentR;
    hi.components.g = gi.componentG;
    hi.components.b = gi.componentB;
    hi.components.a = gi.componentA;
    hi.subresourceRange.aspectMask = gi.aspectMask;
    hi.subresourceRange.baseMipLevel = gi.baseMipLevel;
    hi.subresourceRange.levelCount = gi.levelCount;
    hi.subresourceRange.baseArrayLayer = gi.baseArrayLayer;
    hi.subresourceRange.layerCount = gi.layerCount;
    VkImageView view = 0;
    i32 res = g_state.vk.CreateImageView(dev, &hi, nullptr, &view);
    if (res == VK_SUCCESS && view) {
        if (!g_write_u64(pview, view)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pImageView");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        if (astc_view) g_state.astc_views_substituted_total++;
        ImageViewRecord ivr;
        ivr.device = dev;
        ivr.image = gi.image;
        ivr.format = gi.format;
        g_state.image_views[view] = ivr;
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkImageView=" + fmt_hex(view) + " image=" +
             fmt_hex(hi.image) + " type=" + std::to_string(hi.viewType) + " format=" +
             fmt_format(gi.format) +
             (astc_view ? " -> host " + fmt_format(hi.format) + " (ASTC substituted)" : "") +
             " range={aspect=0x" + fmt_hex(hi.subresourceRange.aspectMask).substr(2) +
             ", baseMip=" + std::to_string(hi.subresourceRange.baseMipLevel) +
             ", levels=" + std::to_string(hi.subresourceRange.levelCount) +
             ", baseLayer=" + std::to_string(hi.subresourceRange.baseArrayLayer) +
             ", layers=" + std::to_string(hi.subresourceRange.layerCount) + "} [bridge]", 80);
    return ret_i32(res);
}

static u64 h_vk_create_sampler(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], psampler = a[3];
    if (!dev || !pcreate || !psampler) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pSampler]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkSamplerCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkSamplerCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateSampler", reinterpret_cast<u64>(gi.pNext));
    log_palloc_ignored("vkCreateSampler", palloc);
    VkSamplerCreateInfo hi = gi;
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    hi.pNext = nullptr;
    VkSampler sampler = 0;
    i32 res = g_state.vk.CreateSampler(dev, &hi, nullptr, &sampler);
    if (res == VK_SUCCESS && sampler) {
        if (!g_write_u64(psampler, sampler)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pSampler");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkSampler=" + fmt_hex(sampler) + " filters=" +
             std::to_string(hi.magFilter) + "/" + std::to_string(hi.minFilter) + "/" +
             std::to_string(hi.mipmapMode) + " address=" + std::to_string(hi.addressModeU) + "/" +
             std::to_string(hi.addressModeV) + "/" + std::to_string(hi.addressModeW) +
             " aniso=" + std::to_string(hi.anisotropyEnable) + " maxLod=" +
             std::to_string(hi.maxLod) + " [bridge]", 80);
    return ret_i32(res);
}

static u64 h_vk_create_buffer(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], pbuffer = a[3];
    if (!dev || !pcreate || !pbuffer) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pBuffer]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    GBufferCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkBufferCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateBuffer", gi.pNext);
    log_palloc_ignored("vkCreateBuffer", palloc);
    std::vector<u32> qf;
    if (!read_u32_array(gi.pQueueFamilyIndices, gi.queueFamilyIndexCount, qf, 64)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pQueueFamilyIndices]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkBufferCreateInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    hi.pNext = nullptr;
    hi.flags = gi.flags;
    hi.size = gi.size;
    hi.usage = gi.usage;
    hi.sharingMode = gi.sharingMode;
    hi.queueFamilyIndexCount = static_cast<u32>(qf.size());
    hi.pQueueFamilyIndices = qf.empty() ? nullptr : qf.data();
    VkBuffer buf = 0;
    i32 res = g_state.vk.CreateBuffer(dev, &hi, nullptr, &buf);
    if (res == VK_SUCCESS && buf) {
        if (!g_write_u64(pbuffer, buf)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pBuffer");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        BufferRecord rec;
        rec.device = dev;
        rec.size = hi.size;
        rec.usage = hi.usage;
        g_state.buffers[buf] = rec;
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkBuffer=" + fmt_hex(buf) + " size=" +
             std::to_string(hi.size) + " usage=0x" + fmt_hex(hi.usage).substr(2) +
             " sharingMode=" + std::to_string(hi.sharingMode) + " flags=0x" +
             fmt_hex(hi.flags).substr(2) + " [bridge]", 120);
    return ret_i32(res);
}

static u64 h_vk_get_buffer_memory_requirements(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkBuffer buf = a[1];
    const u64 preq = a[2];
    if (!dev || !known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unknown VkDevice handle; host call skipped]");
        return 0;
    }
    if (!preq) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL pMemoryRequirements; host call skipped]");
        return 0;
    }
    VkMemoryRequirements req{};
    g_state.vk.GetBufferMemoryRequirements(dev, buf, &req);
    if (!g_write_bytes(preq, &req, sizeof(req))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unwritable pMemoryRequirements]");
        return 0;
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; buffer=" + fmt_hex(buf) + " requirements: size=" +
             std::to_string(req.size) + " alignment=" + std::to_string(req.alignment) +
             " memoryTypeBits=0x" + fmt_hex(req.memoryTypeBits).substr(2) + " [bridge]", 80);
    return 0;
}

static u64 h_vk_get_image_memory_requirements(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkImage img = a[1];
    const u64 preq = a[2];
    if (!dev || !known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unknown VkDevice handle; host call skipped]");
        return 0;
    }
    if (!preq) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL pMemoryRequirements; host call skipped]");
        return 0;
    }
    VkMemoryRequirements req{};
    g_state.vk.GetImageMemoryRequirements(dev, img, &req);
    if (!g_write_bytes(preq, &req, sizeof(req))) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unwritable pMemoryRequirements]");
        return 0;
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; image=" + fmt_hex(img) + " requirements: size=" +
             std::to_string(req.size) + " alignment=" + std::to_string(req.alignment) +
             " memoryTypeBits=0x" + fmt_hex(req.memoryTypeBits).substr(2) + " [bridge]", 80);
    return 0;
}

static u64 h_vk_bind_buffer_memory(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkBuffer buf = a[1];
    const VkDeviceMemory mem = a[2];
    const u64 offset = a[3];
    if (!dev || !known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    i32 res = g_state.vk.BindBufferMemory(dev, buf, mem, offset);
    if (res == VK_SUCCESS) {
        auto it = g_state.buffers.find(buf);
        if (it != g_state.buffers.end()) {
            it->second.memory = mem;
            it->second.memory_offset = offset;
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; buffer=" + fmt_hex(buf) + " memory=" + fmt_hex(mem) +
             " offset=" + std::to_string(offset) + " [bridge]", 80);
    return ret_i32(res);
}

static u64 h_vk_bind_image_memory(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkImage img = a[1];
    const VkDeviceMemory mem = a[2];
    const u64 offset = a[3];
    if (!dev || !known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    i32 res = g_state.vk.BindImageMemory(dev, img, mem, offset);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; image=" + fmt_hex(img) + " memory=" + fmt_hex(mem) +
             " offset=" + std::to_string(offset) + " [bridge]", 80);
    return ret_i32(res);
}

static u64 h_vk_destroy_buffer(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkBuffer buf = a[1];
    const u64 palloc = a[2];
    log_palloc_ignored("vkDestroyBuffer", palloc);
    if (!dev || !buf) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkDevice/VkBuffer; host call skipped]");
        return 0;
    }
    g_state.vk.DestroyBuffer(dev, buf, nullptr);
    g_state.buffers.erase(buf);
    VKB_LOG_CALL(name.c_str(), a, lr, "-> void; destroyed VkBuffer=" + fmt_hex(buf) + " [bridge]", 60);
    return 0;
}

static u64 h_vk_destroy_image(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkImage img = a[1];
    const u64 palloc = a[2];
    log_palloc_ignored("vkDestroyImage", palloc);
    if (!dev || !img) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkDevice/VkImage; host call skipped]");
        return 0;
    }
    g_state.vk.DestroyImage(dev, img, nullptr);
    g_state.images.erase(img);
    VKB_LOG_CALL(name.c_str(), a, lr, "-> void; destroyed VkImage=" + fmt_hex(img) + " [bridge]", 60);
    return 0;
}

static u64 h_vk_destroy_image_view(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkImageView view = a[1];
    const u64 palloc = a[2];
    log_palloc_ignored("vkDestroyImageView", palloc);
    if (!dev || !view) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkDevice/VkImageView; host call skipped]");
        return 0;
    }
    g_state.vk.DestroyImageView(dev, view, nullptr);
    g_state.image_views.erase(view);
    VKB_LOG_CALL(name.c_str(), a, lr, "-> void; destroyed VkImageView=" + fmt_hex(view) + " [bridge]", 60);
    return 0;
}

static u64 h_vk_destroy_framebuffer(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkFramebuffer fb = a[1];
    const u64 palloc = a[2];
    log_palloc_ignored("vkDestroyFramebuffer", palloc);
    if (!dev || !fb) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkDevice/VkFramebuffer; host call skipped]");
        return 0;
    }
    g_state.vk.DestroyFramebuffer(dev, fb, nullptr);
    g_state.framebuffers.erase(fb);
    VKB_LOG_CALL(name.c_str(), a, lr, "-> void; destroyed VkFramebuffer=" + fmt_hex(fb) + " [bridge]", 60);
    return 0;
}

static u64 h_vk_destroy_render_pass(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkRenderPass rp = a[1];
    const u64 palloc = a[2];
    log_palloc_ignored("vkDestroyRenderPass", palloc);
    if (!dev || !rp) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkDevice/VkRenderPass; host call skipped]");
        return 0;
    }
    g_state.vk.DestroyRenderPass(dev, rp, nullptr);
    g_state.render_passes.erase(rp);
    VKB_LOG_CALL(name.c_str(), a, lr, "-> void; destroyed VkRenderPass=" + fmt_hex(rp) + " [bridge]", 60);
    return 0;
}

static u64 h_vk_destroy_sampler(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkSampler sampler = a[1];
    const u64 palloc = a[2];
    log_palloc_ignored("vkDestroySampler", palloc);
    if (!dev || !sampler) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkDevice/VkSampler; host call skipped]");
        return 0;
    }
    g_state.vk.DestroySampler(dev, sampler, nullptr);
    VKB_LOG_CALL(name.c_str(), a, lr, "-> void; destroyed VkSampler=" + fmt_hex(sampler) + " [bridge]", 60);
    return 0;
}

static u64 h_vk_create_query_pool(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const u64 pcreate = a[1], palloc = a[2], ppool = a[3];
    if (!dev || !pcreate || !ppool) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfo/pQueryPool]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    VkQueryPoolCreateInfo gi{};
    if (!g_read(pcreate, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable VkQueryPoolCreateInfo]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_pnext_dropped("vkCreateQueryPool", reinterpret_cast<u64>(gi.pNext));
    log_palloc_ignored("vkCreateQueryPool", palloc);
    VkQueryPoolCreateInfo hi = gi;
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    hi.pNext = nullptr;
    VkQueryPool pool = 0;
    i32 res = g_state.vk.CreateQueryPool(dev, &hi, nullptr, &pool);
    if (res == VK_SUCCESS && pool) {
        if (!g_write_u64(ppool, pool)) {
            VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_SUCCESS but could not write pQueryPool");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkQueryPool=" + fmt_hex(pool) + " type=" +
             std::to_string(hi.queryType) + " count=" + std::to_string(hi.queryCount) +
             " pipelineStatistics=0x" + fmt_hex(hi.pipelineStatistics).substr(2) + " [bridge]", 40);
    return ret_i32(res);
}

static u64 h_vk_get_query_pool_results(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkQueryPool pool = a[1];
    const u32 first = static_cast<u32>(a[2]);
    const u32 count = static_cast<u32>(a[3]);
    const u64 data_size = a[4];
    const u64 pdata = a[5];
    const u64 stride = static_cast<u64>(a[6]);
    const u32 flags = static_cast<u32>(a[7]);
    if (!dev || !known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (data_size > (16ull << 20)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [dataSize too large: " +
                 std::to_string(data_size) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<u8> buf;
    if (pdata && data_size) buf.resize(static_cast<size_t>(data_size));
    if (pdata && data_size && !g_read_bytes(pdata, buf.data(), buf.size())) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pData]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    i32 res = g_state.vk.GetQueryPoolResults(dev, pool, first, count, static_cast<usz>(data_size),
                                             pdata ? buf.data() : nullptr, stride, flags);
    if (pdata && data_size && (res == VK_SUCCESS || res == VK_NOT_READY)) {
        if (!g_write_bytes(pdata, buf.data(), buf.size())) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> " + res_name(res) + " but could not write pData=" + fmt_hex(pdata));
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; pool=" + fmt_hex(pool) + " first=" +
             std::to_string(first) + " count=" + std::to_string(count) + " dataSize=" +
             std::to_string(data_size) + " stride=" + std::to_string(stride) + " flags=0x" +
             fmt_hex(flags).substr(2) + " [bridge]", 30);
    return ret_i32(res);
}

static u64 h_vk_cmd_begin_render_pass(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const u64 pbegin = a[1];
    const u32 contents = static_cast<u32>(a[2]);
    if (!cmd || !pbegin) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void [NULL VkCommandBuffer/pRenderPassBeginInfo; host call skipped]");
        return 0;
    }
    GRenderPassBeginInfo gi{};
    if (!g_read(pbegin, gi)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void [unreadable VkRenderPassBeginInfo; host call skipped]");
        return 0;
    }
    log_pnext_dropped("vkCmdBeginRenderPass", gi.pNext);
    u8 clears_stack[64 * 16];
    std::vector<u8> clears_heap;
    u8* clears_ptr = clears_stack;
    size_t clears_bytes = static_cast<size_t>(gi.clearValueCount) * 16;
    if (gi.clearValueCount > 0) {
        if (gi.clearValueCount > 256 || !gi.pClearValues) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                         "-> void [unreadable pClearValues/count=" +
                         std::to_string(gi.clearValueCount) + "; host call skipped]");
            return 0;
        }
        if (gi.clearValueCount > 64) {
            clears_heap.resize(clears_bytes);
            clears_ptr = clears_heap.data();
        }
        if (!g_read_bytes(gi.pClearValues, clears_ptr, clears_bytes)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                         "-> void [unreadable pClearValues/count=" +
                         std::to_string(gi.clearValueCount) + "; host call skipped]");
            return 0;
        }
    }
    if (getenv("PB_DEBUG_CLEAR") && clears_bytes >= 16) {
        // Diagnostic: force the first clear value to opaque red to verify the
        // render-pass/capture readback path independently of game textures.
        float rgb[4] = {1.0f, 0.2f, 0.0f, 1.0f};
        memcpy(clears_ptr, rgb, sizeof(rgb));
    }
    VkRenderPassBeginInfo hi{};
    hi.sType = gi.sType ? gi.sType : VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    hi.pNext = nullptr;
    hi.renderPass = gi.renderPass;
    hi.framebuffer = gi.framebuffer;
    hi.renderArea = gi.renderArea;
    hi.clearValueCount = static_cast<u32>(clears_bytes / 16);
    hi.pClearValues = clears_bytes ? clears_ptr : nullptr;
    const VkCommandBuffer hcmd = active_cmd(cmd);
    prof_on_rp_begin(cmd, hcmd);
    g_state.vk.CmdBeginRenderPass(hcmd, &hi, contents);
    cmd_record(cmd).in_render_pass = true;
    cmd_record(cmd).current_rp = hi.renderPass;
    cmd_record(cmd).pass_draws = 0;
    cmd_record(cmd).current_att0 = 0;
    {
        auto fbit = g_state.framebuffers.find(hi.framebuffer);
        if (fbit != g_state.framebuffers.end() && !fbit->second.views.empty()) {
            auto vit = g_state.image_views.find(fbit->second.views[0]);
            if (vit != g_state.image_views.end()) cmd_record(cmd).current_att0 = vit->second.image;
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " renderPass=" + fmt_hex(hi.renderPass) +
             " framebuffer=" + fmt_hex(hi.framebuffer) + " area={" +
             std::to_string(hi.renderArea.offset.x) + "," + std::to_string(hi.renderArea.offset.y) +
             " " + std::to_string(hi.renderArea.extent.width) + "x" +
             std::to_string(hi.renderArea.extent.height) + "} clearValues=" +
             std::to_string(hi.clearValueCount) + " contents=" + std::to_string(contents) +
             " [bridge]", 40);
    {
        // Per-image render pass diagnostics: skip string building in quiet mode
        // (kept when PB_FRAME_DIAG is set for pass diagnostics).
        static int fdiag_on = -1;
        if (fdiag_on < 0) {
            const char* fd = getenv("PB_FRAME_DIAG");
            fdiag_on = (fd && fd[0] && fd[0] != '0') ? 1 : 0;
        }
        if (vk_quiet_logs() && !fdiag_on) return 0;
        std::string line = "render pass begin: cmd=" + fmt_hex(cmd) +
                           " rp=" + fmt_hex(hi.renderPass) + " fb=" + fmt_hex(hi.framebuffer);
        auto fbit = g_state.framebuffers.find(hi.framebuffer);
        auto rpit = g_state.render_passes.find(hi.renderPass);
        if (fbit != g_state.framebuffers.end()) {
            for (size_t i = 0; i < fbit->second.views.size(); ++i) {
                const VkImageView view = fbit->second.views[i];
                auto vit = g_state.image_views.find(view);
                const VkImage img = vit == g_state.image_views.end() ? 0 : vit->second.image;
                line += " att" + std::to_string(i) + "={view=" + fmt_hex(view) + " image=" + fmt_hex(img) + "}";
                if (img) {
                    g_state.image_render_passes[img]++;
                    g_state.image_last_framebuffer[img] = hi.framebuffer;
                }
                if (rpit != g_state.render_passes.end() &&
                    i < rpit->second.attachments.size()) {
                    const RenderPassAttachmentRecord& ar = rpit->second.attachments[i];
                    line += " fmt=" + std::to_string(ar.format) + " loadOp=" + std::to_string(ar.load_op) +
                            " storeOp=" + std::to_string(ar.store_op) +
                            " layout=" + std::to_string(ar.initial_layout) + "->" +
                            std::to_string(ar.final_layout);
                }
                if (i < hi.clearValueCount && (i + 1) * 16 <= clears_bytes) {
                    float cv[4];
                    memcpy(cv, clears_ptr + i * 16, 16);
                    char cb[128];
                    snprintf(cb, sizeof(cb), " clear={%.4g, %.4g, %.4g, %.4g}", cv[0], cv[1], cv[2], cv[3]);
                    line += cb;
                }
            }
        } else {
            line += " (framebuffer not tracked)";
        }
        log_throttled("VKBRIDGE_RENDER_PASS_BEGIN", getenv("PB_FRAME_DIAG") ? 400 : 60, "VKBRIDGE", line);
    }
    return 0;
}

static std::string buffer_head_hex(VkBuffer buf, u64 maxlen);  // defined below (PB_FRAME_DIAG)

static u64 h_vk_cmd_end_render_pass(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    g_state.vk.CmdEndRenderPass(active_cmd(cmd));
    prof_on_rp_end(cmd, active_cmd(cmd));
    {
        // PB_FRAME_DIAG>=2 (NOTES 19.50): one line per distinct render pass
        // (pipeline + att0 + bound descriptors) to map the 512x272 post chain.
        const char* fd2 = getenv("PB_FRAME_DIAG");
        if (fd2 && fd2[0] && atoi(fd2) >= 2) {
            const CmdRecordState& rs = cmd_record(cmd);
            static std::set<u64> passinfo_seen;
            if (rs.pass_draws >= 1 && passinfo_seen.size() < 140 &&
                passinfo_seen.insert(rs.current_rp).second) {
                std::string line = "FRAMEDIAG passInfo cmd=0x" + fmt_hex(cmd).substr(2) +
                                   " rp=" + fmt_hex(rs.current_rp) +
                                   " att0=" + fmt_hex(rs.current_att0);
                auto ait = g_state.images.find(rs.current_att0);
                if (ait != g_state.images.end())
                    line += "(fmt=" + std::to_string(ait->second.guest_format) + " " +
                            std::to_string(ait->second.extent.width) + "x" +
                            std::to_string(ait->second.extent.height) + ")";
                line += " draws=" + std::to_string(rs.pass_draws) +
                        " pipe=" + fmt_hex(rs.last_pipeline);
                for (u64 set : rs.last_desc_sets) {
                    auto sit = g_state.desc_sets.find(set);
                    if (sit == g_state.desc_sets.end()) continue;
                    for (auto& kv : sit->second) {
                        for (auto& b : kv.second) {
                            if (b.image_view) {
                                auto vit = g_state.image_views.find(b.image_view);
                                const VkImage im = vit == g_state.image_views.end() ? 0 : vit->second.image;
                                auto iit = g_state.images.find(im);
                                line += " desc[b=" + std::to_string(kv.first) + " t=" + std::to_string(b.type) +
                                        " img=" + fmt_hex(im);
                                if (iit != g_state.images.end())
                                    line += " fmt=" + std::to_string(iit->second.guest_format) +
                                            " " + std::to_string(iit->second.extent.width) + "x" +
                                            std::to_string(iit->second.extent.height);
                                line += "]";
                            } else if (b.buffer) {
                                auto bit = g_state.buffers.find(b.buffer);
                                line += " desc[b=" + std::to_string(kv.first) + " t=" + std::to_string(b.type) +
                                        " buf=" + fmt_hex(b.buffer);
                                if (bit != g_state.buffers.end())
                                    line += " size=" + std::to_string(bit->second.size);
                                line += " off=" + std::to_string(b.offset) +
                                        " head=" + buffer_head_hex(b.buffer, 16) + "]";
                            }
                            if (line.size() > 1200) break;
                        }
                        if (line.size() > 1200) break;
                    }
                }
                vkb_logf("VKBRIDGE", "%s", line.c_str());
            }
        }
    }
    {
        static int passend_logs = 0;
        if (getenv("PB_FRAME_DIAG") && cmd_record(cmd).pass_draws >= 6) {
            static int pass3d_logs = 0;
            if (pass3d_logs < 24) {
                pass3d_logs++;
                const CmdRecordState& rs = cmd_record(cmd);
                std::string line = "FRAMEDIAG pass3D cmd=0x" + fmt_hex(cmd).substr(2) +
                                   " rp=" + fmt_hex(rs.current_rp) +
                                   " att0=" + fmt_hex(rs.current_att0) +
                                   " draws=" + std::to_string(rs.pass_draws) +
                                   " pipe=" + fmt_hex(rs.last_pipeline);
                for (size_t vi = 0; vi < rs.last_vbufs.size() && vi < 3; ++vi) {
                    const VkBuffer vb = rs.last_vbufs[vi];
                    auto bit = g_state.buffers.find(vb);
                    line += " vbuf" + std::to_string(vi) + "=" + fmt_hex(vb);
                    if (bit != g_state.buffers.end())
                        line += "(size=" + std::to_string(bit->second.size) + ")";
                    line += "[off=" + std::to_string(vi < rs.last_vbuf_offs.size() ? rs.last_vbuf_offs[vi] : 0) +
                            " head=" + buffer_head_hex(vb, 16) + "]";
                }
                if (rs.last_ibuf) {
                    auto bit = g_state.buffers.find(rs.last_ibuf);
                    line += " ibuf=" + fmt_hex(rs.last_ibuf);
                    if (bit != g_state.buffers.end())
                        line += "(size=" + std::to_string(bit->second.size) + ")";
                    line += "[off=" + std::to_string(rs.last_ibuf_off) + " head=" +
                            buffer_head_hex(rs.last_ibuf, 12) + "]";
                }
                for (u64 set : rs.last_desc_sets) {
                    auto sit = g_state.desc_sets.find(set);
                    if (sit == g_state.desc_sets.end()) continue;
                    for (auto& kv : sit->second) {
                        for (auto& b : kv.second) {
                            if (b.image_view) {
                                auto vit = g_state.image_views.find(b.image_view);
                                const VkImage im = vit == g_state.image_views.end() ? 0 : vit->second.image;
                                auto iit = g_state.images.find(im);
                                line += " desc[b=" + std::to_string(kv.first) + " t=" + std::to_string(b.type) +
                                        " img=" + fmt_hex(im);
                                if (iit != g_state.images.end())
                                    line += " fmt=" + std::to_string(iit->second.guest_format) +
                                            " " + std::to_string(iit->second.extent.width) + "x" +
                                            std::to_string(iit->second.extent.height);
                                line += "]";
                            } else if (b.buffer) {
                                auto bit = g_state.buffers.find(b.buffer);
                                line += " desc[b=" + std::to_string(kv.first) + " t=" + std::to_string(b.type) +
                                        " buf=" + fmt_hex(b.buffer);
                                if (bit != g_state.buffers.end())
                                    line += " size=" + std::to_string(bit->second.size);
                                line += " off=" + std::to_string(b.offset) +
                                        " head=" + buffer_head_hex(b.buffer, 16) + "]";
                            }
                            if (line.size() > 1200) break;
                        }
                        if (line.size() > 1200) break;
                    }
                }
                vkb_logf("VKBRIDGE", "%s", line.c_str());
            }
        }
        if (getenv("PB_FRAME_DIAG") && passend_logs < 400) {
            passend_logs++;
            vkb_logf("VKBRIDGE", "FRAMEDIAG passEnd cmd=0x%llx rp=0x%llx draws=%d att0=0x%llx",
                     static_cast<unsigned long long>(cmd),
                     static_cast<unsigned long long>(cmd_record(cmd).current_rp),
                     cmd_record(cmd).pass_draws,
                     static_cast<unsigned long long>(cmd_record(cmd).current_att0));
        }
        if (getenv("PB_FRAME_DIAG") && cmd_record(cmd).pass_draws >= 10 &&
            cmd_record(cmd).current_att0) {
            g_state.diag_big_pass_images.insert(cmd_record(cmd).current_att0);
            if (!g_state.diag_big_vbuf && !cmd_record(cmd).last_vbufs.empty())
                g_state.diag_big_vbuf = cmd_record(cmd).last_vbufs[0];
            if (!g_state.diag_big_ibuf)
                g_state.diag_big_ibuf = cmd_record(cmd).last_ibuf;
        }
    }
    cmd_record(cmd).in_render_pass = false;
    cmd_record(cmd).current_rp = 0;
    VKB_LOG_CALL(name.c_str(), a, lr, "-> void; cmd=" + fmt_hex(cmd) + " [bridge]", 40);
    return 0;
}

static u64 h_vk_cmd_next_subpass(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const u32 contents = static_cast<u32>(a[1]);
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    g_state.vk.CmdNextSubpass(active_cmd(cmd), contents);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " contents=" + std::to_string(contents) +
             " [bridge]", 20);
    return 0;
}

static u64 h_vk_cmd_bind_pipeline(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const i32 bind_point = static_cast<i32>(static_cast<u32>(a[1]));
    const VkPipeline pipeline = a[2];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    VkPipeline bind_pipe = pipeline;
    {
        static int dbg_variants_env = -1;
        if (dbg_variants_env < 0) dbg_variants_env = getenv("PB_DEBUG_VARIANTS") ? 1 : 0;
        if (dbg_variants_env) {
            auto vit = g_state.pipe_variants.find(pipeline);
            if (vit != g_state.pipe_variants.end() && vit->second.size() == 6) {
                const size_t sel = static_cast<size_t>((g_state.present_frames / 2) % 6);
                if (vit->second[sel] && vit->second[sel] != pipeline) {
                    static int bind_vlogs = 0;
                    if (bind_vlogs < 60) {
                        bind_vlogs++;
                        vkb_logf("VKBRIDGE", "PB_DEBUG_VARIANTS bind variant=%zu pipe=0x%llx -> 0x%llx (present_frames=%llu)",
                                 sel, static_cast<unsigned long long>(pipeline),
                                 static_cast<unsigned long long>(vit->second[sel]),
                                 static_cast<unsigned long long>(g_state.present_frames));
                    }
                    bind_pipe = vit->second[sel];
                }
            }
        }
    }
    g_state.vk.CmdBindPipeline(active_cmd(cmd), bind_point, bind_pipe);
    cmd_record(cmd).last_pipeline = bind_pipe;
    CmdStateOp op;
    op.kind = CmdStateOp::BindPipeline;
    op.bind_point = bind_point;
    op.pipeline = bind_pipe;
    record_state_op(cmd, std::move(op));
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " bindPoint=" + std::to_string(bind_point) +
             " pipeline=" + fmt_hex(pipeline) + " [bridge]", 40);
    return 0;
}

static bool is_swapchain_render_pass(u64 rp);  // defined below (PB_FRAME_DIAG)
static std::string buffer_head_hex(VkBuffer buf, u64 maxlen);  // defined below (PB_FRAME_DIAG)

static u64 h_vk_cmd_bind_descriptor_sets(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const i32 bind_point = static_cast<i32>(static_cast<u32>(a[1]));
    const VkPipelineLayout layout = a[2];
    const u32 first_set = static_cast<u32>(a[3]);
    const u32 set_count = static_cast<u32>(a[4]);
    const u64 psets = a[5];
    const u32 dyn_count = static_cast<u32>(a[6]);
    const u64 pdyn = a[7];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    std::vector<u64> sets;
    std::vector<u32> dyn;
    if (!read_u64_array(psets, set_count, sets, 256) ||
        !read_u32_array(pdyn, dyn_count, dyn, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void [unreadable descriptor set/dynamic offset arrays; host call skipped]");
        return 0;
    }
    g_state.vk.CmdBindDescriptorSets(active_cmd(cmd), bind_point, layout, first_set, set_count,
                                     sets.empty() ? nullptr : sets.data(), dyn_count,
                                     dyn.empty() ? nullptr : dyn.data());
    CmdStateOp op;
    op.kind = CmdStateOp::BindDescriptorSets;
    op.bind_point = bind_point;
    op.layout = layout;
    op.first = first_set;
    op.sets = sets;
    op.dyn = dyn;
    cmd_record(cmd).last_desc_sets = sets;
    record_state_op(cmd, std::move(op));
    const char* fd_mode = getenv("PB_FRAME_DIAG");
    if (fd_mode) {
        // PB_FRAME_DIAG=1: swapchain pass only (cap 200 lines).
        // PB_FRAME_DIAG>=2 (NOTES 19.50): every render pass, deduplicated per
        // (rp, set), so each pass's inputs (textures / buffers) are logged once.
        const u64 cur_rp = cmd_record(cmd).current_rp;
        const bool swap_pass = is_swapchain_render_pass(cur_rp);
        const bool all_pass = (!swap_pass) && fd_mode[0] && atoi(fd_mode) >= 2;
        static int all_pass_lines = 0;
        if (swap_pass || all_pass) {
            for (u64 set : sets) {
                if (all_pass && all_pass_lines >= 1600) break;
                if (!all_pass && g_state.frame_diag_binds >= 200) break;
                if (all_pass &&
                    !g_state.diag_rp_sets_logged.insert(std::make_pair(cur_rp, set)).second) {
                    continue;
                }
                auto sit = g_state.desc_sets.find(set);
                if (sit == g_state.desc_sets.end()) continue;
                for (auto& kv : sit->second) {
                    for (auto& b : kv.second) {
                        if (all_pass && all_pass_lines >= 1600) break;
                        if (!all_pass && g_state.frame_diag_binds >= 200) break;
                        if (all_pass) all_pass_lines++;
                        else g_state.frame_diag_binds++;
                        if (b.image_view) {
                            auto vit = g_state.image_views.find(b.image_view);
                            const VkImage im = vit == g_state.image_views.end() ? 0 : vit->second.image;
                            if (im && swap_pass) g_state.diag_final_images.insert(im);
                            auto iit = g_state.images.find(im);
                            std::string extra = "image=" + fmt_hex(im);
                            if (iit != g_state.images.end()) {
                                const ImageRecord& ir = iit->second;
                                extra += " fmt=" + std::to_string(ir.guest_format) +
                                         " hostfmt=" + std::to_string(ir.host_format) +
                                         " ext=" + std::to_string(ir.extent.width) + "x" +
                                         std::to_string(ir.extent.height) +
                                         " astc=" + (ir.astc ? "1" : "0");
                            }
                            vkb_logf("VKBRIDGE",
                                     "FRAMEDIAG bindDesc cmd=0x%llx rp=0x%llx set=0x%llx binding=%u type=%u "
                                     "imageView=0x%llx %s",
                                     static_cast<unsigned long long>(cmd),
                                     static_cast<unsigned long long>(cur_rp),
                                     static_cast<unsigned long long>(set), kv.first, b.type,
                                     static_cast<unsigned long long>(b.image_view), extra.c_str());
                        } else if (b.buffer) {
                            vkb_logf("VKBRIDGE",
                                     "FRAMEDIAG bindDesc cmd=0x%llx rp=0x%llx set=0x%llx binding=%u type=%u "
                                     "buffer=0x%llx offset=%llu range=%llu",
                                     static_cast<unsigned long long>(cmd),
                                     static_cast<unsigned long long>(cur_rp),
                                     static_cast<unsigned long long>(set), kv.first, b.type,
                                     static_cast<unsigned long long>(b.buffer),
                                     static_cast<unsigned long long>(b.offset),
                                     static_cast<unsigned long long>(b.range));
                        }
                    }
                }
            }
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " bindPoint=" + std::to_string(bind_point) +
             " layout=" + fmt_hex(layout) + " firstSet=" + std::to_string(first_set) +
             " sets=" + std::to_string(set_count) + " dynamicOffsets=" + std::to_string(dyn_count) +
             " [bridge]", 40);
    return 0;
}

static u64 h_vk_cmd_bind_vertex_buffers(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const u32 first_binding = static_cast<u32>(a[1]);
    const u32 binding_count = static_cast<u32>(a[2]);
    const u64 pbuffers = a[3];
    const u64 poffsets = a[4];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    std::vector<u64> buffers, offsets;
    if (!read_u64_array(pbuffers, binding_count, buffers, 64) ||
        !read_u64_array(poffsets, binding_count, offsets, 64)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void [unreadable pBuffers/pOffsets; host call skipped]");
        return 0;
    }
    g_state.vk.CmdBindVertexBuffers(active_cmd(cmd), first_binding, binding_count,
                                    buffers.empty() ? nullptr : buffers.data(),
                                    offsets.empty() ? nullptr : offsets.data());
    if (first_binding == 0) {
        cmd_record(cmd).last_vbufs = buffers;
        cmd_record(cmd).last_vbuf_offs = offsets;
    }
    CmdStateOp op;
    op.kind = CmdStateOp::BindVertexBuffers;
    op.first = first_binding;
    op.buffers = buffers;
    op.offsets = offsets;
    record_state_op(cmd, std::move(op));
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " firstBinding=" + std::to_string(first_binding) +
             " count=" + std::to_string(binding_count) + " buffers=" +
             fmt_vec_u64_hex(buffers) + " offsets=" + fmt_vec_u64_hex(offsets) + " [bridge]", 40);
    return 0;
}

static u64 h_vk_cmd_bind_index_buffer(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const VkBuffer buf = a[1];
    const u64 offset = a[2];
    const i32 index_type = static_cast<i32>(static_cast<u32>(a[3]));
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    g_state.vk.CmdBindIndexBuffer(active_cmd(cmd), buf, offset, index_type);
    cmd_record(cmd).last_ibuf = buf;
    cmd_record(cmd).last_ibuf_off = offset;
    CmdStateOp op;
    op.kind = CmdStateOp::BindIndexBuffer;
    op.buffer = buf;
    op.offset = offset;
    op.index_type = index_type;
    record_state_op(cmd, std::move(op));
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " buffer=" + fmt_hex(buf) + " offset=" +
             std::to_string(offset) + " indexType=" + std::to_string(index_type) + " [bridge]", 40);
    return 0;
}

// The engine renders at a fixed design resolution (2400x1080) via dynamic
// viewport/scissor regardless of the surface size. When the surface is smaller,
// scale a viewport that exceeds the surface down uniformly (letterboxed) so the
// whole game UI fits in the window instead of being cropped off-screen.
static bool surface_scale_rect(float ox, float oy, float w, float h, float& sx, float& sy,
                               float& dx, float& dy) {
    static int disabled = -1;
    if (disabled < 0) disabled = getenv("PB_NO_VIEWPORT_SCALE") ? 1 : 0;
    if (disabled) return false;
    if (g_state.swapchains.empty()) return false;
    VkExtent2D ext = g_state.swapchains.back().extent;
    if (!ext.width || !ext.height) return false;
    if (w <= static_cast<float>(ext.width) && h <= static_cast<float>(ext.height)) return false;
    if (w <= 0.0f || h <= 0.0f) return false;
    const float s = std::min(static_cast<float>(ext.width) / w,
                             static_cast<float>(ext.height) / h);
    sx = s; sy = s;
    dx = (static_cast<float>(ext.width) - w * s) * 0.5f;
    dy = (static_cast<float>(ext.height) - h * s) * 0.5f;
    return true;
}

static u64 h_vk_cmd_set_viewport(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const u32 first = static_cast<u32>(a[1]);
    const u32 count = static_cast<u32>(a[2]);
    const u64 pviewports = a[3];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    std::vector<VkViewport> vps;
    if (!read_guest_array(pviewports, count, vps, 64)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void [unreadable pViewports; host call skipped]");
        return 0;
    }
    for (auto& v : vps) {
        float sx, sy, dx, dy;
        if (surface_scale_rect(v.x, v.y, v.width, v.height, sx, sy, dx, dy)) {
            v.x = v.x * sx + dx;
            v.y = v.y * sy + dy;
            v.width *= sx;
            v.height *= sy;
        }
    }
    g_state.vk.CmdSetViewport(active_cmd(cmd), first, count, vps.empty() ? nullptr : vps.data());
    CmdStateOp op;
    op.kind = CmdStateOp::SetViewport;
    op.first = first;
    op.viewports = vps;
    record_state_op(cmd, std::move(op));
    std::string vdesc = "";
    if (!vps.empty()) {
        char b[160];
        snprintf(b, sizeof(b), " viewport[0]={x=%g, y=%g, w=%g, h=%g, minDepth=%g, maxDepth=%g}",
                 static_cast<double>(vps[0].x), static_cast<double>(vps[0].y),
                 static_cast<double>(vps[0].width), static_cast<double>(vps[0].height),
                 static_cast<double>(vps[0].minDepth), static_cast<double>(vps[0].maxDepth));
        vdesc = b;
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " first=" + std::to_string(first) +
             " count=" + std::to_string(count) + vdesc + " [bridge]", 30);
    return 0;
}

static u64 h_vk_cmd_set_scissor(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const u32 first = static_cast<u32>(a[1]);
    const u32 count = static_cast<u32>(a[2]);
    const u64 pscissors = a[3];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    std::vector<VkRect2D> rects;
    if (!read_guest_array(pscissors, count, rects, 64)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void [unreadable pScissors; host call skipped]");
        return 0;
    }
    for (auto& r : rects) {
        float sx, sy, dx, dy;
        if (surface_scale_rect(static_cast<float>(r.offset.x), static_cast<float>(r.offset.y),
                               static_cast<float>(r.extent.width), static_cast<float>(r.extent.height),
                               sx, sy, dx, dy)) {
            r.offset.x = static_cast<i32>(static_cast<float>(r.offset.x) * sx + dx);
            r.offset.y = static_cast<i32>(static_cast<float>(r.offset.y) * sy + dy);
            r.extent.width = std::max<u32>(1, static_cast<u32>(static_cast<float>(r.extent.width) * sx));
            r.extent.height = std::max<u32>(1, static_cast<u32>(static_cast<float>(r.extent.height) * sy));
        }
    }
    g_state.vk.CmdSetScissor(active_cmd(cmd), first, count, rects.empty() ? nullptr : rects.data());
    CmdStateOp op;
    op.kind = CmdStateOp::SetScissor;
    op.first = first;
    op.scissors = rects;
    record_state_op(cmd, std::move(op));
    std::string sdesc = "";
    if (!rects.empty()) {
        sdesc = " scissor[0]={" + std::to_string(rects[0].offset.x) + "," +
                std::to_string(rects[0].offset.y) + " " + std::to_string(rects[0].extent.width) +
                "x" + std::to_string(rects[0].extent.height) + "}";
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " first=" + std::to_string(first) +
             " count=" + std::to_string(count) + sdesc + " [bridge]", 30);
    return 0;
}

static u64 h_vk_cmd_push_constants(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const VkPipelineLayout layout = a[1];
    const u32 stage_flags = static_cast<u32>(a[2]);
    const u32 offset = static_cast<u32>(a[3]);
    const u32 size = static_cast<u32>(a[4]);
    const u64 pvalues = a[5];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    std::vector<u8> data;
    if (size > 0 && !read_bytes_vec(pvalues, size, data, 65536)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void [unreadable pValues/size=" + std::to_string(size) +
                 "; host call skipped]");
        return 0;
    }
    g_state.vk.CmdPushConstants(active_cmd(cmd), layout, stage_flags, offset, size,
                                data.empty() ? nullptr : data.data());
    CmdStateOp op;
    op.kind = CmdStateOp::PushConstants;
    op.layout = layout;
    op.first = stage_flags;
    op.offset = offset;
    op.data = data;
    record_state_op(cmd, std::move(op));
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " layout=" + fmt_hex(layout) + " stages=0x" +
             fmt_hex(stage_flags).substr(2) + " offset=" + std::to_string(offset) +
             " size=" + std::to_string(size) + " [bridge]", 30);
    return 0;
}

static u64 h_vk_cmd_draw(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const u32 vertex_count = static_cast<u32>(a[1]);
    const u32 instance_count = static_cast<u32>(a[2]);
    const u32 first_vertex = static_cast<u32>(a[3]);
    const u32 first_instance = static_cast<u32>(a[4]);
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    g_state.vk.CmdDraw(active_cmd(cmd), vertex_count, instance_count, first_vertex, first_instance);
    cmd_record(cmd).pass_draws++;
    if (getenv("PB_FRAME_DIAG") && g_state.frame_diag_draws < 200 &&
        is_swapchain_render_pass(cmd_record(cmd).current_rp)) {
        g_state.frame_diag_draws++;
        vkb_logf("VKBRIDGE", "FRAMEDIAG draw cmd=0x%llx pipe=0x%llx vertices=%u instances=%u "
                             "firstVertex=%u firstInstance=%u",
                 static_cast<unsigned long long>(cmd),
                 static_cast<unsigned long long>(cmd_record(cmd).last_pipeline),
                 vertex_count, instance_count, first_vertex, first_instance);
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " vertices=" + std::to_string(vertex_count) +
             " instances=" + std::to_string(instance_count) + " firstVertex=" +
             std::to_string(first_vertex) + " firstInstance=" + std::to_string(first_instance) +
             " [bridge]", 25);
    return 0;
}

static u64 h_vk_cmd_draw_indexed(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const u32 index_count = static_cast<u32>(a[1]);
    const u32 instance_count = static_cast<u32>(a[2]);
    const u32 first_index = static_cast<u32>(a[3]);
    const i32 vertex_offset = static_cast<i32>(static_cast<u32>(a[4]));
    const u32 first_instance = static_cast<u32>(a[5]);
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    g_state.vk.CmdDrawIndexed(active_cmd(cmd), index_count, instance_count, first_index, vertex_offset,
                              first_instance);
    cmd_record(cmd).pass_draws++;
    if (getenv("PB_FRAME_DIAG") && g_state.frame_diag_draws < 200 &&
        is_swapchain_render_pass(cmd_record(cmd).current_rp)) {
        g_state.frame_diag_draws++;
        vkb_logf("VKBRIDGE", "FRAMEDIAG drawIndexed cmd=0x%llx pipe=0x%llx indices=%u instances=%u "
                             "firstIndex=%u vertexOffset=%d firstInstance=%u",
                 static_cast<unsigned long long>(cmd),
                 static_cast<unsigned long long>(cmd_record(cmd).last_pipeline),
                 index_count, instance_count, first_index, vertex_offset, first_instance);
    }
    {
        // PB_FRAME_DIAG>=3 (NOTES 19.50): every distinct indexed draw of every
        // render pass (dedup by rp+pipe+params), to check instance/index counts.
        const char* fd_draw = getenv("PB_FRAME_DIAG");
        const u64 rp_d = cmd_record(cmd).current_rp;
        if (fd_draw && fd_draw[0] && atoi(fd_draw) >= 3 &&
            !is_swapchain_render_pass(rp_d) && g_state.diag_draw_seen.size() < 600) {
            const u64 pipe_d = cmd_record(cmd).last_pipeline;
            char keybuf[192];
            snprintf(keybuf, sizeof(keybuf), "%llx:%llx:%u:%u:%u:%d:%u",
                     static_cast<unsigned long long>(rp_d), static_cast<unsigned long long>(pipe_d),
                     index_count, instance_count, first_index, vertex_offset, first_instance);
            if (g_state.diag_draw_seen.insert(keybuf).second) {
                vkb_logf("VKBRIDGE",
                         "FRAMEDIAG drawIdxAll cmd=0x%llx rp=0x%llx pipe=0x%llx indices=%u "
                         "instances=%u firstIndex=%u vertexOffset=%d firstInstance=%u",
                         static_cast<unsigned long long>(cmd),
                         static_cast<unsigned long long>(rp_d),
                         static_cast<unsigned long long>(pipe_d),
                         index_count, instance_count, first_index, vertex_offset, first_instance);
            }
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " indices=" + std::to_string(index_count) +
             " instances=" + std::to_string(instance_count) + " firstIndex=" +
             std::to_string(first_index) + " vertexOffset=" + std::to_string(vertex_offset) +
             " firstInstance=" + std::to_string(first_instance) + " [bridge]", 25);
    return 0;
}

// PB_FRAME_DIAG (NOTES 19.49): hex of the first bytes of a tracked buffer.
static std::string buffer_head_hex(VkBuffer buf, u64 maxlen) {
    auto bit = g_state.buffers.find(buf);
    if (bit == g_state.buffers.end()) return "(untracked)";
    const BufferRecord& br = bit->second;
    const size_t mi = allocation_index(br.memory);
    if (mi == static_cast<size_t>(-1)) return "(no-mem)";
    const MemoryRecord& mr = g_state.allocations[mi];
    const u64 n = std::min<u64>(maxlen, br.size);
    std::vector<u8> raw;
    if (mr.host_mapped && mr.host_base && br.memory_offset + n <= mr.size) {
        const u8* p = static_cast<const u8*>(mr.host_base) + br.memory_offset;
        raw.assign(p, p + n);
    } else if (mr.guest_mapped && mr.guest_addr && br.memory_offset >= mr.map_offset &&
               br.memory_offset + n <= mr.map_offset + mr.map_size) {
        raw.resize(static_cast<size_t>(n));
        if (!g_read_bytes(mr.guest_addr + (br.memory_offset - mr.map_offset), raw.data(),
                          static_cast<size_t>(n))) return "(unreadable)";
    } else {
        return "(not-cpu-readable)";
    }
    std::string out;
    char hb[3];
    for (u8 b : raw) { snprintf(hb, sizeof(hb), "%02x", b); out += hb; }
    return out;
}

// Diagnostic (cache15, NOTES 19.34): dump the VkDrawIndexedIndirectCommand
// structures (5 x u32: indexCount, instanceCount, firstIndex, vertexOffset,
// firstInstance) of a drawIndexedIndirect call. Enabled with PB_DUMP_INDIRECT=1,
// throttled to the first 80 dumps. Reads the buffer through the bridge's host
// mapping or guest mirror (whichever is available).
static void dump_indirect_commands(const VkBuffer buf, u64 offset, u32 draw_count, u32 stride) {
    static int enabled = -1;
    static u64 dumped = 0;
    if (enabled < 0) enabled = getenv("PB_DUMP_INDIRECT") ? 1 : 0;
    if (!enabled || dumped >= 150) return;
    // cache16: only the final swapchain pass uses the >= 0x20000 command slots
    // (offset 131072); skip the geometry passes so the throttle is not wasted.
    if (offset < 0x20000) return;
    const u32 eff_stride = stride ? stride : 20;
    std::string line = "indirect dump: buffer=" + fmt_hex(buf) + " offset=" + std::to_string(offset) +
                       " drawCount=" + std::to_string(draw_count) + " stride=" + std::to_string(eff_stride);
    auto bit = g_state.buffers.find(buf);
    if (bit == g_state.buffers.end()) {
        line += " [buffer not tracked]";
        vkb_logf("VKBRIDGE", "%s", line.c_str());
        dumped++;
        return;
    }
    const BufferRecord& br = bit->second;
    const size_t mi = allocation_index(br.memory);
    if (mi == static_cast<size_t>(-1)) {
        line += " [memory not tracked]";
        vkb_logf("VKBRIDGE", "%s", line.c_str());
        dumped++;
        return;
    }
    const MemoryRecord& mr = g_state.allocations[mi];
    const u64 abs = br.memory_offset + offset;
    const u64 need = static_cast<u64>(draw_count) * eff_stride;
    std::vector<u8> raw;
    bool have = false;
    if (mr.host_mapped && mr.host_base && abs + need <= mr.size) {
        const u8* p = static_cast<const u8*>(mr.host_base) + abs;
        raw.assign(p, p + need);
        have = true;
    } else if (mr.guest_mapped && mr.guest_addr && abs >= mr.map_offset &&
               abs + need <= mr.map_offset + mr.map_size) {
        raw.resize(static_cast<size_t>(need));
        if (g_read_bytes(mr.guest_addr + (abs - mr.map_offset), raw.data(), static_cast<size_t>(need))) have = true;
    }
    if (!have) {
        line += " [memory not CPU-readable at record time]";
        vkb_logf("VKBRIDGE", "%s", line.c_str());
        dumped++;
        return;
    }
    line += " cmds=[";
    for (u32 i = 0; i < draw_count && static_cast<u64>(i + 1) * eff_stride <= need; ++i) {
        const u8* q = raw.data() + static_cast<size_t>(i) * eff_stride;
        u32 v[5] = {0, 0, 0, 0, 0};
        memcpy(v, q, sizeof(v));
        if (i) line += ", ";
        line += "{" + std::to_string(v[0]) + "," + std::to_string(v[1]) + "," + std::to_string(v[2]) +
                "," + std::to_string(v[3]) + "," + std::to_string(v[4]) + "}";
    }
    line += "]";
    vkb_logf("VKBRIDGE", "%s", line.c_str());
    dumped++;
}

static u64 h_vk_cmd_draw_indexed_indirect(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const VkBuffer buf = a[1];
    const u64 offset = a[2];
    const u32 draw_count = static_cast<u32>(a[3]);
    const u32 stride = static_cast<u32>(a[4]);
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    g_state.vk.CmdDrawIndexedIndirect(active_cmd(cmd), buf, offset, draw_count, stride);
    cmd_record(cmd).pass_draws++;
    if (getenv("PB_FRAME_DIAG") && g_state.frame_diag_draws < 200 &&
        is_swapchain_render_pass(cmd_record(cmd).current_rp)) {
        g_state.frame_diag_draws++;
        vkb_logf("VKBRIDGE", "FRAMEDIAG drawIndexedIndirect cmd=0x%llx pipe=0x%llx buffer=0x%llx "
                             "offset=%llu drawCount=%u stride=%u",
                 static_cast<unsigned long long>(cmd),
                 static_cast<unsigned long long>(cmd_record(cmd).last_pipeline),
                 static_cast<unsigned long long>(buf),
                 static_cast<unsigned long long>(offset), draw_count, stride);
    }
    dump_indirect_commands(buf, offset, draw_count, stride);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " buffer=" + fmt_hex(buf) + " offset=" +
             std::to_string(offset) + " drawCount=" + std::to_string(draw_count) +
             " stride=" + std::to_string(stride) + " [bridge]", 25);
    return 0;
}

static u64 h_vk_cmd_dispatch(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const u32 gx = static_cast<u32>(a[1]);
    const u32 gy = static_cast<u32>(a[2]);
    const u32 gz = static_cast<u32>(a[3]);
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    g_state.vk.CmdDispatch(active_cmd(cmd), gx, gy, gz);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " groups=" + std::to_string(gx) + "x" +
             std::to_string(gy) + "x" + std::to_string(gz) + " [bridge]", 25);
    return 0;
}

static u64 h_vk_cmd_pipeline_barrier(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const u32 src_stage = static_cast<u32>(a[1]);
    const u32 dst_stage = static_cast<u32>(a[2]);
    const u32 dep_flags = static_cast<u32>(a[3]);
    const u32 mem_count = static_cast<u32>(a[4]);
    const u64 pmem = a[5];
    const u32 buf_count = static_cast<u32>(a[6]);
    const u64 pbuf = a[7];
    const u32 img_count = static_cast<u32>(a[8]);
    const u64 pimg = a[9];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    std::vector<GMemoryBarrier> gmem;
    if (!read_guest_array(pmem, mem_count, gmem, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void [unreadable pMemoryBarriers/count=" + std::to_string(mem_count) +
                 "; host call skipped]");
        return 0;
    }
    std::vector<VkMemoryBarrier> hmem(gmem.size());
    for (size_t i = 0; i < gmem.size(); ++i) {
        log_pnext_dropped("vkCmdPipelineBarrier(memory)", gmem[i].pNext, 2);
        hmem[i].sType = gmem[i].sType ? gmem[i].sType : VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        hmem[i].pNext = nullptr;
        hmem[i].srcAccessMask = gmem[i].srcAccessMask;
        hmem[i].dstAccessMask = gmem[i].dstAccessMask;
    }
    std::vector<GBufferMemoryBarrier> gbuf;
    if (!read_guest_array(pbuf, buf_count, gbuf, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void [unreadable pBufferMemoryBarriers/count=" + std::to_string(buf_count) +
                 "; host call skipped]");
        return 0;
    }
    std::vector<VkBufferMemoryBarrier> hbuf(gbuf.size());
    for (size_t i = 0; i < gbuf.size(); ++i) {
        log_pnext_dropped("vkCmdPipelineBarrier(buffer)", gbuf[i].pNext, 2);
        hbuf[i].sType = gbuf[i].sType ? gbuf[i].sType : VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        hbuf[i].pNext = nullptr;
        hbuf[i].srcAccessMask = gbuf[i].srcAccessMask;
        hbuf[i].dstAccessMask = gbuf[i].dstAccessMask;
        hbuf[i].srcQueueFamilyIndex = gbuf[i].srcQueueFamilyIndex;
        hbuf[i].dstQueueFamilyIndex = gbuf[i].dstQueueFamilyIndex;
        hbuf[i].buffer = gbuf[i].buffer;
        hbuf[i].offset = gbuf[i].offset;
        hbuf[i].size = gbuf[i].size;
    }
    std::vector<GImageMemoryBarrier> gimg;
    if (!read_guest_array(pimg, img_count, gimg, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void [unreadable pImageMemoryBarriers/count=" + std::to_string(img_count) +
                 "; host call skipped]");
        return 0;
    }
    std::vector<VkImageMemoryBarrier> himg(gimg.size());
    for (size_t i = 0; i < gimg.size(); ++i) {
        log_pnext_dropped("vkCmdPipelineBarrier(image)", gimg[i].pNext, 2);
        himg[i].sType = gimg[i].sType ? gimg[i].sType : VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        himg[i].pNext = nullptr;
        himg[i].srcAccessMask = gimg[i].srcAccessMask;
        himg[i].dstAccessMask = gimg[i].dstAccessMask;
        himg[i].oldLayout = gimg[i].oldLayout;
        himg[i].newLayout = gimg[i].newLayout;
        himg[i].srcQueueFamilyIndex = gimg[i].srcQueueFamilyIndex;
        himg[i].dstQueueFamilyIndex = gimg[i].dstQueueFamilyIndex;
        himg[i].image = gimg[i].image;
        himg[i].subresourceRange = gimg[i].subresourceRange;
    }
    g_state.vk.CmdPipelineBarrier(active_cmd(cmd), src_stage, dst_stage, dep_flags,
                                  static_cast<u32>(hmem.size()), hmem.empty() ? nullptr : hmem.data(),
                                  static_cast<u32>(hbuf.size()), hbuf.empty() ? nullptr : hbuf.data(),
                                  static_cast<u32>(himg.size()), himg.empty() ? nullptr : himg.data());
    std::string idesc = "";
    if (!himg.empty()) {
        idesc = " firstImage={image=" + fmt_hex(himg[0].image) + ", oldLayout=" +
                std::to_string(himg[0].oldLayout) + ", newLayout=" +
                std::to_string(himg[0].newLayout) + "}";
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " srcStage=0x" + fmt_hex(src_stage).substr(2) +
             " dstStage=0x" + fmt_hex(dst_stage).substr(2) + " flags=0x" +
             fmt_hex(dep_flags).substr(2) + " memoryBarriers=" + std::to_string(hmem.size()) +
             " bufferBarriers=" + std::to_string(hbuf.size()) + " imageBarriers=" +
             std::to_string(himg.size()) + idesc + " [bridge]", 30);
    return 0;
}

static u64 h_vk_cmd_copy_buffer(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const VkBuffer src = a[1];
    const VkBuffer dst = a[2];
    const u32 count = static_cast<u32>(a[3]);
    const u64 pregions = a[4];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    std::vector<VkBufferCopy> regions;
    if (!read_guest_array(pregions, count, regions, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void [unreadable pRegions; host call skipped]");
        return 0;
    }
    g_state.vk.CmdCopyBuffer(active_cmd(cmd), src, dst, count, regions.empty() ? nullptr : regions.data());
    std::string rdesc = "";
    if (!regions.empty()) {
        rdesc = " region[0]={srcOffset=" + std::to_string(regions[0].srcOffset) + ", dstOffset=" +
                std::to_string(regions[0].dstOffset) + ", size=" + std::to_string(regions[0].size) + "}";
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " src=" + fmt_hex(src) + " dst=" + fmt_hex(dst) +
             " regions=" + std::to_string(count) + rdesc + " [bridge]", 25);
    return 0;
}

static u64 h_vk_cmd_copy_buffer_to_image(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const VkBuffer src = a[1];
    const VkImage dst = a[2];
    const i32 dst_layout = static_cast<i32>(static_cast<u32>(a[3]));
    const u32 count = static_cast<u32>(a[4]);
    const u64 pregions = a[5];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    std::vector<VkBufferImageCopy> regions;
    if (!read_guest_array(pregions, count, regions, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unreadable pRegions; host call skipped]");
        return 0;
    }
    auto iit = g_state.images.find(dst);
    if (iit != g_state.images.end() && iit->second.astc) {
        const ImageRecord ir = iit->second;
        u64 span_offset = 0, span_size = 0;
        std::string err;
        if (!compute_astc_source_span(ir, regions, span_offset, span_size, err)) {
            g_state.astc_skipped_copies_total++;
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> void [ASTC source span check failed: " + err + "; host copy skipped]");
            return 0;
        }
        std::string reason;
        if (!buffer_span_cpu_readable(ir.device, src, span_offset, span_size, reason)) {
            PendingAstcCopy p;
            p.device = ir.device;
            auto bi = g_state.cmd_buffers.find(cmd);
            if (bi != g_state.cmd_buffers.end()) p.queue_family = bi->second.queue_family;
            auto rit = g_state.cmd_records.find(cmd);
            if (rit != g_state.cmd_records.end() && rit->second.queue_family != 0)
                p.queue_family = rit->second.queue_family;
            p.src_buffer = src;
            p.dst_image = dst;
            p.dst_layout = dst_layout;
            p.image = ir;
            p.regions = regions;
            p.span_offset = span_offset;
            p.span_size = span_size;
            std::string serr;
            if (!split_for_deferred_astc(cmd, std::move(p), serr)) {
                g_state.astc_skipped_copies_total++;
                VKB_LOG_CALL(name.c_str(), a, lr,
                         "-> void [ASTC copy deferral failed: " + serr + "; host copy skipped]");
                return 0;
            }
            g_state.astc_deferred_copies_total++;
            std::string r0desc = "";
            if (!regions.empty()) {
                const VkBufferImageCopy& r0 = regions[0];
                r0desc = " region[0]={bufferOffset=" + std::to_string(r0.bufferOffset) +
                         ", rowLength=" + std::to_string(r0.bufferRowLength) +
                         ", imageHeight=" + std::to_string(r0.bufferImageHeight) +
                         ", mip=" + std::to_string(r0.imageSubresource.mipLevel) +
                         ", layer=" + std::to_string(r0.imageSubresource.baseArrayLayer) +
                         ", extent=" + std::to_string(r0.imageExtent.width) + "x" +
                         std::to_string(r0.imageExtent.height) + "x" +
                         std::to_string(r0.imageExtent.depth) + "}";
            }
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> void; cmd=" + fmt_hex(cmd) + " srcBuffer=" + fmt_hex(src) +
                     " dstImage=" + fmt_hex(dst) + " dstLayout=" + std::to_string(dst_layout) +
                     " regions=" + std::to_string(count) + " img=" + std::to_string(ir.extent.width) +
                     "x" + std::to_string(ir.extent.height) + " fmt=" +
                     std::to_string(ir.guest_format) + " mips=" + std::to_string(ir.mip_levels) +
                     r0desc + " [ASTC source not CPU-readable at record time (" +
                     reason + "); copy deferred to submit, source span=" +
                     std::to_string(span_offset) + "+" + std::to_string(span_size) +
                     " bytes, command buffer split] [bridge]", 40);
            return 0;
        }
        const VkCommandBuffer hcmd = active_cmd(cmd);
        std::vector<u8> staging_data;
        std::vector<VkBufferImageCopy> host_regions;
        for (size_t ri = 0; ri < regions.size(); ++ri) {
            if (!decode_astc_region(ir.device, ir, src, regions[ri], staging_data, host_regions, err)) {
                g_state.astc_skipped_copies_total++;
                VKB_LOG_CALL(name.c_str(), a, lr,
                         "-> void [ASTC decode failed for region " + std::to_string(ri) + ": " + err +
                         "; host copy skipped]");
                return 0;
            }
        }
        // Cache the decoded base level (mip 0) so later GPU-generated mips whose
        // blocks are invalid can be regenerated from it (NOTES 19.37).
        for (const VkBufferImageCopy& hr : host_regions) {
            if (hr.imageSubresource.mipLevel == 0 && hr.imageExtent.width && hr.imageExtent.height &&
                hr.bufferOffset + static_cast<u64>(hr.imageExtent.width) * hr.imageExtent.height * 4 <= staging_data.size()) {
                AstcBaseImage& b = g_state.astc_base[dst];
                b.w = hr.imageExtent.width;
                b.h = hr.imageExtent.height;
                b.rgba.assign(staging_data.begin() + hr.bufferOffset,
                              staging_data.begin() + hr.bufferOffset + static_cast<size_t>(hr.imageExtent.width) * hr.imageExtent.height * 4);
                static int base_logs = 0;
                if (base_logs < 48) {
                    base_logs++;
                    const size_t total = static_cast<size_t>(b.w) * b.h;
                    size_t nz = 0;
                    u64 sr = 0, sg = 0, sb = 0, sa = 0;
                    for (size_t pi = 0; pi < total; ++pi) {
                        const u8* px = &b.rgba[pi * 4];
                        if (px[3]) nz++;
                        sr += px[0]; sg += px[1]; sb += px[2]; sa += px[3];
                    }
                    vkb_logf("VKBRIDGE",
                             "ASTC base cached: dst=0x%llx %ux%u nonzeroAlpha=%zu/%zu avgA=%.1f "
                             "avgRGB=(%.0f,%.0f,%.0f) px0=(%u,%u,%u,%u)",
                             static_cast<unsigned long long>(dst), b.w, b.h, nz, total,
                             total ? static_cast<double>(sa) / total : 0.0,
                             total ? static_cast<double>(sr) / total : 0.0,
                             total ? static_cast<double>(sg) / total : 0.0,
                             total ? static_cast<double>(sb) / total : 0.0,
                             b.rgba.size() >= 4 ? b.rgba[0] : 0, b.rgba.size() >= 4 ? b.rgba[1] : 0,
                             b.rgba.size() >= 4 ? b.rgba[2] : 0, b.rgba.size() >= 4 ? b.rgba[3] : 0);
                }
            }
        }
        StagingAlloc sa;
        if (!create_filled_staging(ir.device, staging_data, sa, err)) {
            g_state.astc_skipped_copies_total++;
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> void [ASTC staging upload failed: " + err + "; host copy skipped]");
            return 0;
        }
        g_state.vk.CmdCopyBufferToImage(hcmd, sa.buffer, dst, dst_layout,
                                        static_cast<u32>(host_regions.size()), host_regions.data());
        g_state.cmd_staging[cmd].push_back(sa);
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> void; cmd=" + fmt_hex(cmd) + " srcBuffer=" + fmt_hex(src) + " dstImage=" +
                 fmt_hex(dst) + " dstLayout=" + std::to_string(dst_layout) + " regions=" +
                 std::to_string(count) + " [ASTC->RGBA8 decoded " +
                 std::to_string(host_regions.size()) + " layer(s), staging " +
                 std::to_string(staging_data.size()) + " bytes, host copy recorded] [bridge]", 20);
        return 0;
    }
    g_state.vk.CmdCopyBufferToImage(active_cmd(cmd), src, dst, dst_layout, count,
                                    regions.empty() ? nullptr : regions.data());
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " srcBuffer=" + fmt_hex(src) + " dstImage=" +
             fmt_hex(dst) + " dstLayout=" + std::to_string(dst_layout) + " regions=" +
             std::to_string(count) + " [bridge]", 25);
    return 0;
}

static u64 h_vk_cmd_copy_image(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const VkImage src = a[1];
    const i32 src_layout = static_cast<i32>(static_cast<u32>(a[2]));
    const VkImage dst = a[3];
    const i32 dst_layout = static_cast<i32>(static_cast<u32>(a[4]));
    const u32 count = static_cast<u32>(a[5]);
    const u64 pregions = a[6];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    std::vector<VkImageCopy> regions;
    if (!read_guest_array(pregions, count, regions, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unreadable pRegions; host call skipped]");
        return 0;
    }
    g_state.vk.CmdCopyImage(active_cmd(cmd), src, src_layout, dst, dst_layout, count,
                            regions.empty() ? nullptr : regions.data());
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " srcImage=" + fmt_hex(src) + " srcLayout=" +
             std::to_string(src_layout) + " dstImage=" + fmt_hex(dst) + " dstLayout=" +
             std::to_string(dst_layout) + " regions=" + std::to_string(count) + " [bridge]", 25);
    return 0;
}

static u64 h_vk_cmd_copy_image_to_buffer(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const VkImage src = a[1];
    const i32 src_layout = static_cast<i32>(static_cast<u32>(a[2]));
    const VkBuffer dst = a[3];
    const u32 count = static_cast<u32>(a[4]);
    const u64 pregions = a[5];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    std::vector<VkBufferImageCopy> regions;
    if (!read_guest_array(pregions, count, regions, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unreadable pRegions; host call skipped]");
        return 0;
    }
    g_state.vk.CmdCopyImageToBuffer(active_cmd(cmd), src, src_layout, dst, count,
                                    regions.empty() ? nullptr : regions.data());
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " srcImage=" + fmt_hex(src) + " srcLayout=" +
             std::to_string(src_layout) + " dstBuffer=" + fmt_hex(dst) + " regions=" +
             std::to_string(count) + " [bridge]", 25);
    return 0;
}

static u64 h_vk_cmd_blit_image(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const VkImage src = a[1];
    const i32 src_layout = static_cast<i32>(static_cast<u32>(a[2]));
    const VkImage dst = a[3];
    const i32 dst_layout = static_cast<i32>(static_cast<u32>(a[4]));
    const u32 count = static_cast<u32>(a[5]);
    const u64 pregions = a[6];
    const i32 filter = static_cast<i32>(static_cast<u32>(a[7]));
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    std::vector<VkImageBlit> regions;
    if (!read_guest_array(pregions, count, regions, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unreadable pRegions; host call skipped]");
        return 0;
    }
    g_state.vk.CmdBlitImage(active_cmd(cmd), src, src_layout, dst, dst_layout, count,
                            regions.empty() ? nullptr : regions.data(), filter);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " srcImage=" + fmt_hex(src) + " srcLayout=" +
             std::to_string(src_layout) + " dstImage=" + fmt_hex(dst) + " dstLayout=" +
             std::to_string(dst_layout) + " regions=" + std::to_string(count) + " filter=" +
             std::to_string(filter) + " [bridge]", 25);
    return 0;
}

static u64 h_vk_cmd_clear_color_image(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const VkImage img = a[1];
    const i32 layout = static_cast<i32>(static_cast<u32>(a[2]));
    const u64 pcolor = a[3];
    const u32 count = static_cast<u32>(a[4]);
    const u64 pranges = a[5];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    VkClearColorValue color{};
    if (!g_read(pcolor, color)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unreadable pColor; host call skipped]");
        return 0;
    }
    std::vector<VkImageSubresourceRange> ranges;
    if (!read_guest_array(pranges, count, ranges, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unreadable pRanges; host call skipped]");
        return 0;
    }
    g_state.vk.CmdClearColorImage(active_cmd(cmd), img, layout, &color, count,
                                  ranges.empty() ? nullptr : ranges.data());
    char cb[128];
    snprintf(cb, sizeof(cb), " color={%g, %g, %g, %g}",
             static_cast<double>(color.float32[0]), static_cast<double>(color.float32[1]),
             static_cast<double>(color.float32[2]), static_cast<double>(color.float32[3]));
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " image=" + fmt_hex(img) + " layout=" +
             std::to_string(layout) + std::string(cb) + " ranges=" + std::to_string(count) +
             " [bridge]", 25);
    return 0;
}

static u64 h_vk_cmd_clear_depth_stencil_image(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const VkImage img = a[1];
    const i32 layout = static_cast<i32>(static_cast<u32>(a[2]));
    const u64 pdepth = a[3];
    const u32 count = static_cast<u32>(a[4]);
    const u64 pranges = a[5];
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    VkClearDepthStencilValue ds{};
    if (!g_read(pdepth, ds)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unreadable pDepthStencil; host call skipped]");
        return 0;
    }
    std::vector<VkImageSubresourceRange> ranges;
    if (!read_guest_array(pranges, count, ranges, 256)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [unreadable pRanges; host call skipped]");
        return 0;
    }
    g_state.vk.CmdClearDepthStencilImage(active_cmd(cmd), img, layout, &ds, count,
                                         ranges.empty() ? nullptr : ranges.data());
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " image=" + fmt_hex(img) + " layout=" +
             std::to_string(layout) + " depth=" + std::to_string(ds.depth) + " stencil=" +
             std::to_string(ds.stencil) + " ranges=" + std::to_string(count) + " [bridge]", 25);
    return 0;
}

static u64 h_vk_cmd_fill_buffer(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const VkBuffer buf = a[1];
    const u64 dst_offset = a[2];
    const u64 size = a[3];
    const u32 data = static_cast<u32>(a[4]);
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    g_state.vk.CmdFillBuffer(active_cmd(cmd), buf, dst_offset, size, data);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " buffer=" + fmt_hex(buf) + " dstOffset=" +
             std::to_string(dst_offset) + " size=" + std::to_string(size) + " data=0x" +
             fmt_hex(data).substr(2) + " [bridge]", 25);
    return 0;
}

static u64 h_vk_cmd_reset_query_pool(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const VkQueryPool pool = a[1];
    const u32 first = static_cast<u32>(a[2]);
    const u32 count = static_cast<u32>(a[3]);
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    g_state.vk.CmdResetQueryPool(active_cmd(cmd), pool, first, count);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " queryPool=" + fmt_hex(pool) + " firstQuery=" +
             std::to_string(first) + " queryCount=" + std::to_string(count) + " [bridge]", 25);
    return 0;
}

static u64 h_vk_cmd_write_timestamp(const std::string& name, const u64* a, u64 lr) {
    const VkCommandBuffer cmd = a[0];
    const u32 stage = static_cast<u32>(a[1]);
    const VkQueryPool pool = a[2];
    const u32 query = static_cast<u32>(a[3]);
    if (!cmd) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> void [NULL VkCommandBuffer; host call skipped]");
        return 0;
    }
    g_state.vk.CmdWriteTimestamp(active_cmd(cmd), stage, pool, query);
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> void; cmd=" + fmt_hex(cmd) + " pipelineStage=0x" + fmt_hex(stage).substr(2) +
             " queryPool=" + fmt_hex(pool) + " query=" + std::to_string(query) + " [bridge]", 25);
    return 0;
}

struct StageHold {
    std::string name;
    std::vector<VkSpecializationMapEntry> entries;
    std::vector<u8> data;
    VkSpecializationInfo spec{};
    VkShaderStageCreateInfo h{};
};

static bool translate_shader_stage(const GShaderStageCreateInfo& g, StageHold& hold,
                                   std::string& err) {
    if (!g.pName || !g_cstr(g.pName, hold.name, 1024)) {
        err = "unreadable pName";
        return false;
    }
    hold.h.sType = g.sType ? g.sType : VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    hold.h.pNext = nullptr;
    hold.h.flags = g.flags;
    hold.h.stage = g.stage;
    hold.h.module = g.module;
    hold.h.pName = hold.name.c_str();
    hold.h.pSpecializationInfo = nullptr;
    if (g.pSpecializationInfo) {
        GSpecializationInfo gs{};
        if (!g_read(g.pSpecializationInfo, gs)) {
            err = "unreadable pSpecializationInfo";
            return false;
        }
        if (!read_guest_array(gs.pMapEntries, gs.mapEntryCount, hold.entries, 256) ||
            !read_bytes_vec(gs.pData, gs.dataSize, hold.data, 1ull << 20)) {
            err = "unreadable specialization map/data";
            return false;
        }
        hold.spec.mapEntryCount = static_cast<u32>(hold.entries.size());
        hold.spec.pMapEntries = hold.entries.empty() ? nullptr : hold.entries.data();
        hold.spec.dataSize = hold.data.size();
        hold.spec.pData = hold.data.empty() ? nullptr : hold.data.data();
        hold.h.pSpecializationInfo = &hold.spec;
    }
    return true;
}

struct VertexInputHold {
    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attrs;
    VkPipelineVertexInputStateCreateInfo h{};
};

static bool translate_vertex_input(u64 gptr, VertexInputHold& hold, std::string& err) {
    GVertexInputStateCreateInfo g{};
    if (!g_read(gptr, g)) { err = "unreadable pVertexInputState"; return false; }
    log_pnext_dropped("vkCreateGraphicsPipelines(vertexInput)", g.pNext, 2);
    if (!read_guest_array(g.pVertexBindingDescriptions, g.vertexBindingDescriptionCount,
                          hold.bindings, 64) ||
        !read_guest_array(g.pVertexAttributeDescriptions, g.vertexAttributeDescriptionCount,
                          hold.attrs, 256)) {
        err = "unreadable vertex binding/attribute arrays";
        return false;
    }
    hold.h.sType = g.sType ? g.sType : VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    hold.h.pNext = nullptr;
    hold.h.flags = g.flags;
    hold.h.vertexBindingDescriptionCount = static_cast<u32>(hold.bindings.size());
    hold.h.pVertexBindingDescriptions = hold.bindings.empty() ? nullptr : hold.bindings.data();
    hold.h.vertexAttributeDescriptionCount = static_cast<u32>(hold.attrs.size());
    hold.h.pVertexAttributeDescriptions = hold.attrs.empty() ? nullptr : hold.attrs.data();
    return true;
}

struct ViewportHold {
    std::vector<VkViewport> viewports;
    std::vector<VkRect2D> scissors;
    VkPipelineViewportStateCreateInfo h{};
};

static bool translate_viewport_state(u64 gptr, ViewportHold& hold, std::string& err) {
    GViewportStateCreateInfo g{};
    if (!g_read(gptr, g)) { err = "unreadable pViewportState"; return false; }
    log_pnext_dropped("vkCreateGraphicsPipelines(viewport)", g.pNext, 2);
    if (g.pViewports && g.viewportCount > 0 &&
        !read_guest_array(g.pViewports, g.viewportCount, hold.viewports, 64)) {
        err = "unreadable pViewports";
        return false;
    }
    if (g.pScissors && g.scissorCount > 0 &&
        !read_guest_array(g.pScissors, g.scissorCount, hold.scissors, 64)) {
        err = "unreadable pScissors";
        return false;
    }
    hold.h.sType = g.sType ? g.sType : VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    hold.h.pNext = nullptr;
    hold.h.flags = g.flags;
    hold.h.viewportCount = g.viewportCount;
    hold.h.pViewports = hold.viewports.empty() ? nullptr : hold.viewports.data();
    hold.h.scissorCount = g.scissorCount;
    hold.h.pScissors = hold.scissors.empty() ? nullptr : hold.scissors.data();
    return true;
}

struct MultisampleHold {
    u32 sample_mask[2] = {0, 0};
    bool has_mask = false;
    VkPipelineMultisampleStateCreateInfo h{};
};

static bool translate_multisample_state(u64 gptr, MultisampleHold& hold, std::string& err) {
    GMultisampleStateCreateInfo g{};
    if (!g_read(gptr, g)) { err = "unreadable pMultisampleState"; return false; }
    log_pnext_dropped("vkCreateGraphicsPipelines(multisample)", g.pNext, 2);
    if (g.pSampleMask) {
        if (!g_read_bytes(g.pSampleMask, hold.sample_mask, sizeof(hold.sample_mask))) {
            err = "unreadable pSampleMask";
            return false;
        }
        hold.has_mask = true;
    }
    hold.h.sType = g.sType ? g.sType : VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    hold.h.pNext = nullptr;
    hold.h.flags = g.flags;
    hold.h.rasterizationSamples = g.rasterizationSamples;
    hold.h.sampleShadingEnable = g.sampleShadingEnable;
    hold.h.minSampleShading = g.minSampleShading;
    hold.h.pSampleMask = hold.has_mask ? hold.sample_mask : nullptr;
    hold.h.alphaToCoverageEnable = g.alphaToCoverageEnable;
    hold.h.alphaToOneEnable = g.alphaToOneEnable;
    return true;
}

struct ColorBlendHold {
    std::vector<VkPipelineColorBlendAttachmentState> attachments;
    VkPipelineColorBlendStateCreateInfo h{};
};

static bool translate_color_blend_state(u64 gptr, ColorBlendHold& hold, std::string& err) {
    GColorBlendStateCreateInfo g{};
    if (!g_read(gptr, g)) { err = "unreadable pColorBlendState"; return false; }
    log_pnext_dropped("vkCreateGraphicsPipelines(colorBlend)", g.pNext, 2);
    if (!read_guest_array(g.pAttachments, g.attachmentCount, hold.attachments, 64)) {
        err = "unreadable color blend pAttachments";
        return false;
    }
    hold.h.sType = g.sType ? g.sType : VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    hold.h.pNext = nullptr;
    hold.h.flags = g.flags;
    hold.h.logicOpEnable = g.logicOpEnable;
    hold.h.logicOp = g.logicOp;
    hold.h.attachmentCount = static_cast<u32>(hold.attachments.size());
    hold.h.pAttachments = hold.attachments.empty() ? nullptr : hold.attachments.data();
    for (int i = 0; i < 4; ++i) hold.h.blendConstants[i] = g.blendConstants[i];
    return true;
}

struct DynamicStateHold {
    std::vector<i32> states;
    VkPipelineDynamicStateCreateInfo h{};
};

static bool translate_dynamic_state(u64 gptr, DynamicStateHold& hold, std::string& err) {
    GDynamicStateCreateInfo g{};
    if (!g_read(gptr, g)) { err = "unreadable pDynamicState"; return false; }
    log_pnext_dropped("vkCreateGraphicsPipelines(dynamicState)", g.pNext, 2);
    if (!read_guest_array(g.pDynamicStates, g.dynamicStateCount, hold.states, 256)) {
        err = "unreadable pDynamicStates";
        return false;
    }
    hold.h.sType = g.sType ? g.sType : VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    hold.h.pNext = nullptr;
    hold.h.flags = g.flags;
    hold.h.dynamicStateCount = static_cast<u32>(hold.states.size());
    hold.h.pDynamicStates = hold.states.empty() ? nullptr : hold.states.data();
    return true;
}

struct GraphicsPipeHold {
    std::vector<StageHold> stages;
    // Host expects a contiguous VkShaderStageCreateInfo[]; StageHold is larger
    // than the ABI struct, so the ABI views are kept in their own array.
    std::vector<VkShaderStageCreateInfo> stage_infos;
    VertexInputHold vertex_input;
    bool has_vertex_input = false;
    VkPipelineInputAssemblyStateCreateInfo input_assembly{};
    bool has_input_assembly = false;
    VkPipelineTessellationStateCreateInfo tessellation{};
    bool has_tessellation = false;
    ViewportHold viewport;
    bool has_viewport = false;
    VkPipelineRasterizationStateCreateInfo raster{};
    bool has_raster = false;
    MultisampleHold multisample;
    bool has_multisample = false;
    VkPipelineDepthStencilStateCreateInfo depth_stencil{};
    bool has_depth_stencil = false;
    ColorBlendHold color_blend;
    bool has_color_blend = false;
    DynamicStateHold dynamic_state;
    bool has_dynamic_state = false;
    VkGraphicsPipelineCreateInfo h{};
};

static bool translate_graphics_pipeline(const GGraphicsPipelineCreateInfo& g, GraphicsPipeHold& hold,
                                        std::string& err) {
    log_pnext_dropped("vkCreateGraphicsPipelines", g.pNext, 2);
    if (g.stageCount == 0 || g.stageCount > 16 || !g.pStages) {
        err = "invalid stageCount/pStages";
        return false;
    }
    std::vector<GShaderStageCreateInfo> gstages;
    if (!read_guest_array(g.pStages, g.stageCount, gstages, 16)) {
        err = "unreadable pStages";
        return false;
    }
    hold.stages.resize(gstages.size());
    for (size_t i = 0; i < gstages.size(); ++i) {
        std::string serr;
        if (!translate_shader_stage(gstages[i], hold.stages[i], serr)) {
            err = "stage[" + std::to_string(i) + "]: " + serr;
            return false;
        }
    }
    hold.stage_infos.resize(hold.stages.size());
    for (size_t i = 0; i < hold.stages.size(); ++i) hold.stage_infos[i] = hold.stages[i].h;
    if (g.pVertexInputState) {
        if (!translate_vertex_input(g.pVertexInputState, hold.vertex_input, err)) return false;
        hold.has_vertex_input = true;
    }
    if (g.pInputAssemblyState) {
        if (!g_read(g.pInputAssemblyState, hold.input_assembly)) {
            err = "unreadable pInputAssemblyState";
            return false;
        }
        log_pnext_dropped("vkCreateGraphicsPipelines(inputAssembly)",
                          reinterpret_cast<u64>(hold.input_assembly.pNext), 2);
        hold.input_assembly.sType = hold.input_assembly.sType
                                        ? hold.input_assembly.sType
                                        : VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        hold.input_assembly.pNext = nullptr;
        hold.has_input_assembly = true;
    }
    if (g.pTessellationState) {
        if (!g_read(g.pTessellationState, hold.tessellation)) {
            err = "unreadable pTessellationState";
            return false;
        }
        log_pnext_dropped("vkCreateGraphicsPipelines(tessellation)",
                          reinterpret_cast<u64>(hold.tessellation.pNext), 2);
        hold.tessellation.sType = hold.tessellation.sType
                                      ? hold.tessellation.sType
                                      : VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
        hold.tessellation.pNext = nullptr;
        hold.has_tessellation = true;
    }
    if (g.pViewportState) {
        if (!translate_viewport_state(g.pViewportState, hold.viewport, err)) return false;
        hold.has_viewport = true;
    }
    if (g.pRasterizationState) {
        if (!g_read(g.pRasterizationState, hold.raster)) {
            err = "unreadable pRasterizationState";
            return false;
        }
        log_pnext_dropped("vkCreateGraphicsPipelines(rasterization)",
                          reinterpret_cast<u64>(hold.raster.pNext), 2);
        hold.raster.sType = hold.raster.sType
                                ? hold.raster.sType
                                : VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        hold.raster.pNext = nullptr;
        hold.has_raster = true;
    }
    if (g.pMultisampleState) {
        if (!translate_multisample_state(g.pMultisampleState, hold.multisample, err)) return false;
        hold.has_multisample = true;
    }
    if (g.pDepthStencilState) {
        if (!g_read(g.pDepthStencilState, hold.depth_stencil)) {
            err = "unreadable pDepthStencilState";
            return false;
        }
        log_pnext_dropped("vkCreateGraphicsPipelines(depthStencil)",
                          reinterpret_cast<u64>(hold.depth_stencil.pNext), 2);
        hold.depth_stencil.sType = hold.depth_stencil.sType
                                       ? hold.depth_stencil.sType
                                       : VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        hold.depth_stencil.pNext = nullptr;
        hold.has_depth_stencil = true;
    }
    if (g.pColorBlendState) {
        if (!translate_color_blend_state(g.pColorBlendState, hold.color_blend, err)) return false;
        hold.has_color_blend = true;
    }
    if (g.pDynamicState) {
        if (!translate_dynamic_state(g.pDynamicState, hold.dynamic_state, err)) return false;
        hold.has_dynamic_state = true;
    }
    VkGraphicsPipelineCreateInfo& h = hold.h;
    h.sType = g.sType ? g.sType : VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    h.pNext = nullptr;
    h.flags = g.flags;
    h.stageCount = static_cast<u32>(hold.stage_infos.size());
    h.pStages = hold.stage_infos.empty() ? nullptr : hold.stage_infos.data();
    h.pVertexInputState = hold.has_vertex_input ? &hold.vertex_input.h : nullptr;
    h.pInputAssemblyState = hold.has_input_assembly ? &hold.input_assembly : nullptr;
    h.pTessellationState = hold.has_tessellation ? &hold.tessellation : nullptr;
    h.pViewportState = hold.has_viewport ? &hold.viewport.h : nullptr;
    h.pRasterizationState = hold.has_raster ? &hold.raster : nullptr;
    h.pMultisampleState = hold.has_multisample ? &hold.multisample.h : nullptr;
    h.pDepthStencilState = hold.has_depth_stencil ? &hold.depth_stencil : nullptr;
    h.pColorBlendState = hold.has_color_blend ? &hold.color_blend.h : nullptr;
    h.pDynamicState = hold.has_dynamic_state ? &hold.dynamic_state.h : nullptr;
    h.layout = g.layout;
    h.renderPass = g.renderPass;
    h.subpass = g.subpass;
    h.basePipelineHandle = g.basePipelineHandle;
    h.basePipelineIndex = g.basePipelineIndex;
    return true;
}

static bool is_swapchain_render_pass(u64 rp) {
    auto it = g_state.render_passes.find(rp);
    if (it == g_state.render_passes.end()) return false;
    for (const RenderPassAttachmentRecord& a : it->second.attachments) {
        if (a.format == 43) return true;  // R8G8B8A8_SRGB swapchain
    }
    return false;
}

static bool is_ui_render_pass(u64 rp) {
    auto it = g_state.render_passes.find(rp);
    if (it == g_state.render_passes.end()) return false;
    for (const RenderPassAttachmentRecord& a : it->second.attachments) {
        if (a.format == 43 || a.format == 127) return true;  // swapchain SRGB or S8_UINT stencil
    }
    return false;
}

// variant: 0=original, 1=blend off, 2=cull off, 3=depth off, 4=stencil off, 5=all
static void apply_pipe_variant(GraphicsPipeHold& h, int variant) {
    const bool no_blend = (variant == 1 || variant == 5);
    const bool no_cull = (variant == 2 || variant == 5);
    const bool no_depth = (variant == 3 || variant == 5);
    const bool no_stencil = (variant == 4 || variant == 5);
    if (no_cull && h.has_raster) {
        h.raster.cullMode = 0;
        h.raster.depthClampEnable = 0;
        h.raster.rasterizerDiscardEnable = 0;
        h.raster.polygonMode = 0;
    }
    if (h.has_depth_stencil) {
        if (no_depth) {
            h.depth_stencil.depthTestEnable = 0;
            h.depth_stencil.depthWriteEnable = 0;
            h.depth_stencil.depthBoundsTestEnable = 0;
        }
        if (no_stencil) h.depth_stencil.stencilTestEnable = 0;
    }
    if (no_blend && h.has_color_blend) {
        h.color_blend.h.logicOpEnable = 0;
        for (auto& att : h.color_blend.attachments) {
            att.blendEnable = 0;
            att.colorWriteMask = 0xf;
        }
    }
    if (variant == 5 && h.has_dynamic_state) {
        auto& st = h.dynamic_state.states;
        st.erase(std::remove_if(st.begin(), st.end(), [](i32 v) {
            return v == 1000267000 || (v >= 1000267006 && v <= 1000267012);
        }), st.end());
        h.dynamic_state.h.dynamicStateCount = static_cast<u32>(st.size());
        h.dynamic_state.h.pDynamicStates = st.empty() ? nullptr : st.data();
    }
}

static i32 host_create_graphics_pipelines_guarded(VkDevice dev, VkPipelineCache cache, u32 count,
                                                  const VkGraphicsPipelineCreateInfo* infos,
                                                  VkPipeline* out, u32* exc_code) {
    *exc_code = 0;
    __try {
        return g_state.vk.CreateGraphicsPipelines(dev, cache, count, infos, nullptr, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *exc_code = static_cast<u32>(GetExceptionCode());
        return VK_ERROR_INITIALIZATION_FAILED;
    }
}

static u64 h_vk_create_graphics_pipelines(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkPipelineCache cache = a[1];
    const u32 count = static_cast<u32>(a[2]);
    const u64 pcreate = a[3], palloc = a[4], ppipelines = a[5];
    if (!dev || !pcreate || !ppipelines) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfos/pPipelines]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_palloc_ignored("vkCreateGraphicsPipelines", palloc);
    if (count == 0 || count > 64) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [invalid createInfoCount=" +
                 std::to_string(count) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<GGraphicsPipelineCreateInfo> gcis(count);
    if (!g_read_bytes(pcreate, gcis.data(), gcis.size() * sizeof(GGraphicsPipelineCreateInfo))) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pCreateInfos]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (g_state.call_counts[name] <= 3) {
        const GGraphicsPipelineCreateInfo& g0 = gcis[0];
        vkb_logf("VKBRIDGE",
                 "vkCreateGraphicsPipelines guest[0]: flags=0x%x stages=%u pStages=0x%llx vi=0x%llx ia=0x%llx "
                 "tess=0x%llx vp=0x%llx raster=0x%llx ms=0x%llx ds=0x%llx cb=0x%llx dyn=0x%llx layout=0x%llx "
                 "renderPass=0x%llx subpass=%u baseHandle=0x%llx baseIndex=%d",
                 g0.flags, g0.stageCount, static_cast<unsigned long long>(g0.pStages),
                 static_cast<unsigned long long>(g0.pVertexInputState),
                 static_cast<unsigned long long>(g0.pInputAssemblyState),
                 static_cast<unsigned long long>(g0.pTessellationState),
                 static_cast<unsigned long long>(g0.pViewportState),
                 static_cast<unsigned long long>(g0.pRasterizationState),
                 static_cast<unsigned long long>(g0.pMultisampleState),
                 static_cast<unsigned long long>(g0.pDepthStencilState),
                 static_cast<unsigned long long>(g0.pColorBlendState),
                 static_cast<unsigned long long>(g0.pDynamicState),
                 static_cast<unsigned long long>(g0.layout),
                 static_cast<unsigned long long>(g0.renderPass), g0.subpass,
                 static_cast<unsigned long long>(g0.basePipelineHandle), g0.basePipelineIndex);
    }
    std::vector<GraphicsPipeHold> holds(count);
    std::vector<VkGraphicsPipelineCreateInfo> host(count);
    for (u32 i = 0; i < count; ++i) {
        std::string err;
        if (!translate_graphics_pipeline(gcis[i], holds[i], err)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_ERROR_INITIALIZATION_FAILED(-3) [createInfo[" + std::to_string(i) +
                     "]: " + err + "]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        // Stencil-only fix (NOTES 19.41): UI/overlay pipelines of the swapchain /
        // stencil-attachment render pass enable the stencil test against the
        // S8_UINT attachment; if that test rejects fragments the whole UI
        // (dialog, HUD) is discarded -> invisible UI / black screen. Force
        // stencilTestEnable=VK_FALSE on those pipelines only (blend, cull and
        // depth stay untouched). Enabled by default; PB_STENCIL_FIX=0 disables.
        {
            static int stencil_fix_env = -1;
            if (stencil_fix_env < 0) {
                const char* e = getenv("PB_STENCIL_FIX");
                stencil_fix_env = (!e || e[0] != '0') ? 1 : 0;
            }
            if (stencil_fix_env && holds[i].has_depth_stencil && is_ui_render_pass(gcis[i].renderPass)) {
                holds[i].depth_stencil.stencilTestEnable = 0;
                holds[i].depth_stencil.depthBoundsTestEnable = 0;
            }
        }
        if (getenv("PB_DEBUG_BLEND")) {
            // Diagnostic (NOTES 19.36): force opaque writes, no culling, no depth
            // test/write, no stencil, no logic op and fill polygons so the game's
            // own fragment colours are visible even if blend/depth/cull hide them.
            static bool dbg_blend_logged = false;
            if (!dbg_blend_logged) {
                dbg_blend_logged = true;
                vkb_logf("VKBRIDGE", "PB_DEBUG_BLEND active: forcing blendEnable=0, "
                                     "colorWriteMask=0xf, cullMode=NONE, depthTest/Write=0, "
                                     "stencilTest=0, logicOp=0, polygonMode=FILL, and stripping "
                                     "dynamic cull/depth/stencil states");
            }
            if (holds[i].has_raster) {
                holds[i].raster.cullMode = 0;            // VK_CULL_MODE_NONE
                holds[i].raster.depthClampEnable = 0;
                holds[i].raster.rasterizerDiscardEnable = 0;
                holds[i].raster.polygonMode = 0;         // VK_POLYGON_MODE_FILL
                holds[i].raster.depthBiasEnable = 0;
            }
            if (holds[i].has_depth_stencil) {
                holds[i].depth_stencil.depthTestEnable = 0;
                holds[i].depth_stencil.depthWriteEnable = 0;
                holds[i].depth_stencil.depthBoundsTestEnable = 0;
                holds[i].depth_stencil.stencilTestEnable = 0;
            }
            if (holds[i].has_color_blend) {
                holds[i].color_blend.h.logicOpEnable = 0;
                for (auto& att : holds[i].color_blend.attachments) {
                    att.blendEnable = 0;
                    att.colorWriteMask = 0xf;
                }
            }
            if (holds[i].has_dynamic_state) {
                // Vulkan 1.3 dynamic states that would override the forced static
                // values above: cullMode(1000267000), depthTestEnable(1000267006),
                // depthWriteEnable(1000267007), depthCompareOp(1000267008),
                // depthBoundsTestEnable(1000267009), stencilTestEnable(1000267010),
                // stencilOp(1000267011), rasterizerDiscardEnable(1000267012).
                auto& st = holds[i].dynamic_state.states;
                st.erase(std::remove_if(st.begin(), st.end(), [](i32 v) {
                    return v == 1000267000 || (v >= 1000267006 && v <= 1000267012);
                }), st.end());
                holds[i].dynamic_state.h.dynamicStateCount = static_cast<u32>(st.size());
                holds[i].dynamic_state.h.pDynamicStates = st.empty() ? nullptr : st.data();
            }
        }
        host[i] = holds[i].h;
    }
    if (g_state.call_counts[name] <= 3) {
        const GraphicsPipeHold& h0 = holds[0];
        vkb_logf("VKBRIDGE",
                 "vkCreateGraphicsPipelines state[0]: dyn=%u vi_attrs=%u vi_bindings=%u "
                 "cull=0x%x front=0x%x depthTest=%u depthWrite=%u depthCompare=%u "
                 "blendAttachments=%zu blend0Enable=%u blend0Mask=0x%x "
                 "blend0Src=0x%x blend0Dst=0x%x stages=%zu",
                 h0.has_dynamic_state ? h0.dynamic_state.h.dynamicStateCount : 0,
                 h0.has_vertex_input ? h0.vertex_input.h.vertexAttributeDescriptionCount : 0,
                 h0.has_vertex_input ? h0.vertex_input.h.vertexBindingDescriptionCount : 0,
                 h0.has_raster ? h0.raster.cullMode : 0,
                 h0.has_raster ? h0.raster.frontFace : 0,
                 h0.has_depth_stencil ? h0.depth_stencil.depthTestEnable : 0,
                 h0.has_depth_stencil ? h0.depth_stencil.depthWriteEnable : 0,
                 h0.has_depth_stencil ? h0.depth_stencil.depthCompareOp : 0,
                 h0.has_color_blend ? h0.color_blend.h.attachmentCount : 0,
                 (h0.has_color_blend && !h0.color_blend.attachments.empty())
                     ? h0.color_blend.attachments[0].blendEnable : 0,
                 (h0.has_color_blend && !h0.color_blend.attachments.empty())
                     ? h0.color_blend.attachments[0].colorWriteMask : 0,
                 (h0.has_color_blend && !h0.color_blend.attachments.empty())
                     ? h0.color_blend.attachments[0].srcColorBlendFactor : 0,
                 (h0.has_color_blend && !h0.color_blend.attachments.empty())
                     ? h0.color_blend.attachments[0].dstColorBlendFactor : 0,
                 h0.stages.size());
    }
    std::vector<VkPipeline> out(count, 0);
    u32 host_exc = 0;
    i32 res = host_create_graphics_pipelines_guarded(dev, cache, count, host.data(), out.data(),
                                                     &host_exc);
    if (host_exc) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [host exception 0x" + fmt_hex(host_exc).substr(2) +
                 " inside host vkCreateGraphicsPipelines]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (res == VK_SUCCESS) {
        if (!g_write_bytes(ppipelines, out.data(), out.size() * sizeof(u64))) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_SUCCESS but could not write pPipelines=" + fmt_hex(ppipelines));
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    if (res == VK_SUCCESS && getenv("PB_DEBUG_VARIANTS")) {
        for (u32 i = 0; i < count; ++i) {
            if (!out[i]) continue;
            const GraphicsPipeHold& o = holds[i];
            std::vector<u64> handles(1, out[i]);
            for (int v = 1; v <= 5; ++v) {
                GraphicsPipeHold vh;
                std::string verr;
                if (!translate_graphics_pipeline(gcis[i], vh, verr)) { handles.push_back(0); continue; }
                apply_pipe_variant(vh, v);
                VkPipeline vp = 0;
                u32 vexc = 0;
                i32 vres = host_create_graphics_pipelines_guarded(dev, cache, 1, &vh.h, &vp, &vexc);
                handles.push_back((vres == VK_SUCCESS && !vexc) ? vp : 0);
            }
            g_state.pipe_variants[out[i]] = handles;
            const auto& atts = o.has_color_blend ? o.color_blend.attachments : std::vector<VkPipelineColorBlendAttachmentState>{};
            vkb_logf("VKBRIDGE",
                     "PB_DEBUG_VARIANTS pipe=0x%llx state: cull=%d front=%d depthTest=%d depthWrite=%d "
                     "depthCmp=%d stencilTest=%d blend0=%d mask=0x%x src=%d dst=%d attCount=%u | "
                     "variants=[0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx]",
                     static_cast<unsigned long long>(out[i]),
                     o.has_raster ? static_cast<int>(o.raster.cullMode) : -1,
                     o.has_raster ? static_cast<int>(o.raster.frontFace) : -1,
                     o.has_depth_stencil ? static_cast<int>(o.depth_stencil.depthTestEnable) : -1,
                     o.has_depth_stencil ? static_cast<int>(o.depth_stencil.depthWriteEnable) : -1,
                     o.has_depth_stencil ? static_cast<int>(o.depth_stencil.depthCompareOp) : -1,
                     o.has_depth_stencil ? static_cast<int>(o.depth_stencil.stencilTestEnable) : -1,
                     atts.empty() ? -1 : static_cast<int>(atts[0].blendEnable),
                     atts.empty() ? 0u : atts[0].colorWriteMask,
                     atts.empty() ? -1 : static_cast<int>(atts[0].srcColorBlendFactor),
                     atts.empty() ? -1 : static_cast<int>(atts[0].dstColorBlendFactor),
                     static_cast<unsigned>(atts.size()),
                     static_cast<unsigned long long>(handles[0]),
                     static_cast<unsigned long long>(handles[1]),
                     static_cast<unsigned long long>(handles[2]),
                     static_cast<unsigned long long>(handles[3]),
                     static_cast<unsigned long long>(handles[4]),
                     static_cast<unsigned long long>(handles[5]));
        }
    }
    std::string pdesc = "[";
    for (size_t i = 0; i < out.size(); ++i) {
        if (i) pdesc += ", ";
        pdesc += fmt_hex(out[i]);
    }
    pdesc += "]";
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkPipeline(s)=" + pdesc + " cache=" + fmt_hex(cache) +
             " count=" + std::to_string(count) + " stages=" +
             std::to_string(holds[0].stages.size()) + " layout=" + fmt_hex(holds[0].h.layout) +
             " renderPass=" + fmt_hex(holds[0].h.renderPass) + " subpass=" +
             std::to_string(holds[0].h.subpass) + " [bridge]", 60);
    return ret_i32(res);
}

struct ComputePipeHold {
    StageHold stage;
    VkComputePipelineCreateInfo h{};
};

static u64 h_vk_create_compute_pipelines(const std::string& name, const u64* a, u64 lr) {
    const VkDevice dev = a[0];
    const VkPipelineCache cache = a[1];
    const u32 count = static_cast<u32>(a[2]);
    const u64 pcreate = a[3], palloc = a[4], ppipelines = a[5];
    if (!dev || !pcreate || !ppipelines) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [NULL VkDevice/pCreateInfos/pPipelines]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (!known_device(dev)) {
        VKB_LOG_CALL(name.c_str(), a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unknown VkDevice handle]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    log_palloc_ignored("vkCreateComputePipelines", palloc);
    if (count == 0 || count > 64) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [invalid createInfoCount=" +
                 std::to_string(count) + "]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<GComputePipelineCreateInfo> gcis(count);
    if (!g_read_bytes(pcreate, gcis.data(), gcis.size() * sizeof(GComputePipelineCreateInfo))) {
        VKB_LOG_CALL(name.c_str(), a, lr,
                 "-> VK_ERROR_INITIALIZATION_FAILED(-3) [unreadable pCreateInfos]");
        return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    std::vector<ComputePipeHold> holds(count);
    std::vector<VkComputePipelineCreateInfo> host(count);
    for (u32 i = 0; i < count; ++i) {
        const GComputePipelineCreateInfo& g = gcis[i];
        log_pnext_dropped("vkCreateComputePipelines", g.pNext, 2);
        ComputePipeHold& hold = holds[i];
        std::string err;
        if (!translate_shader_stage(g.stage, hold.stage, err)) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_ERROR_INITIALIZATION_FAILED(-3) [createInfo[" + std::to_string(i) +
                     "]: " + err + "]");
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
        hold.h.sType = g.sType ? g.sType : VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        hold.h.pNext = nullptr;
        hold.h.flags = g.flags;
        hold.h.stage = hold.stage.h;
        hold.h.layout = g.layout;
        hold.h.basePipelineHandle = g.basePipelineHandle;
        hold.h.basePipelineIndex = g.basePipelineIndex;
        host[i] = hold.h;
    }
    std::vector<VkPipeline> out(count, 0);
    i32 res = g_state.vk.CreateComputePipelines(dev, cache, count, host.data(), nullptr, out.data());
    if (res == VK_SUCCESS) {
        if (!g_write_bytes(ppipelines, out.data(), out.size() * sizeof(u64))) {
            VKB_LOG_CALL(name.c_str(), a, lr,
                     "-> VK_SUCCESS but could not write pPipelines=" + fmt_hex(ppipelines));
            return ret_i32(VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    VKB_LOG_CALL(name.c_str(), a, lr,
             "-> " + res_name(res) + "; VkPipeline=" + fmt_hex(out.empty() ? 0 : out[0]) +
             " cache=" + fmt_hex(cache) + " count=" + std::to_string(count) + " layout=" +
             fmt_hex(holds[0].h.layout) + " stage=" + std::to_string(holds[0].stage.h.stage) +
             " entry='" + holds[0].stage.name + "' [bridge]", 40);
    return ret_i32(res);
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
        VKB_LOG_CALL(name.c_str(), a, lr, tail);
    } else {
        VKB_LOG_CALL(name.c_str(), a, lr, tail);
    }
    return ret;
}

static u64 h_vk_get_device_proc_addr(const std::string& name, const u64* a, u64 lr) {
    return proc_addr_common(name, a, lr, true);
}

static u64 h_vk_get_instance_proc_addr(const std::string& name, const u64* a, u64 lr) {
    return proc_addr_common(name, a, lr, false);
}

struct VkbDispatchEntry { const char* name; u64 (*fn)(const std::string&, const u64*, u64); };
static const VkbDispatchEntry kVkbTable[] = {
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
        {"vkCreateCommandPool", h_vk_create_command_pool},
        {"vkAllocateCommandBuffers", h_vk_allocate_command_buffers},
        {"vkBeginCommandBuffer", h_vk_begin_command_buffer},
        {"vkEndCommandBuffer", h_vk_end_command_buffer},
        {"vkResetCommandBuffer", h_vk_reset_command_buffer},
        {"vkCreateFence", h_vk_create_fence},
        {"vkCreateSemaphore", h_vk_create_semaphore},
        {"vkWaitForFences", h_vk_wait_for_fences},
        {"vkResetFences", h_vk_reset_fences},
        {"vkGetFenceStatus", h_vk_get_fence_status},
        {"vkDeviceWaitIdle", h_vk_device_wait_idle},
        {"vkCreateShaderModule", h_vk_create_shader_module},
        {"vkDestroyShaderModule", h_vk_destroy_shader_module},
        {"vkDestroySurfaceKHR", h_vk_destroy_surface},
        {"vkQueueSubmit", h_vk_queue_submit},
        {"vkQueuePresentKHR", h_vk_queue_present},
        {"vkAcquireNextImageKHR", h_vk_acquire_next_image},
        {"vkCreateDescriptorSetLayout", h_vk_create_descriptor_set_layout},
        {"vkCreatePipelineLayout", h_vk_create_pipeline_layout},
        {"vkCreateDescriptorPool", h_vk_create_descriptor_pool},
        {"vkAllocateDescriptorSets", h_vk_allocate_descriptor_sets},
        {"vkUpdateDescriptorSets", h_vk_update_descriptor_sets},
        {"vkCreatePipelineCache", h_vk_create_pipeline_cache},
        {"vkGetPipelineCacheData", h_vk_get_pipeline_cache_data},
        {"vkCreateRenderPass", h_vk_create_render_pass},
        {"vkCreateFramebuffer", h_vk_create_framebuffer},
        {"vkCreateImage", h_vk_create_image},
        {"vkCreateImageView", h_vk_create_image_view},
        {"vkCreateSampler", h_vk_create_sampler},
        {"vkCreateBuffer", h_vk_create_buffer},
        {"vkGetBufferMemoryRequirements", h_vk_get_buffer_memory_requirements},
        {"vkGetImageMemoryRequirements", h_vk_get_image_memory_requirements},
        {"vkBindBufferMemory", h_vk_bind_buffer_memory},
        {"vkBindImageMemory", h_vk_bind_image_memory},
        {"vkDestroyBuffer", h_vk_destroy_buffer},
        {"vkDestroyImage", h_vk_destroy_image},
        {"vkDestroyImageView", h_vk_destroy_image_view},
        {"vkDestroyFramebuffer", h_vk_destroy_framebuffer},
        {"vkDestroyRenderPass", h_vk_destroy_render_pass},
        {"vkDestroySampler", h_vk_destroy_sampler},
        {"vkCreateQueryPool", h_vk_create_query_pool},
        {"vkGetQueryPoolResults", h_vk_get_query_pool_results},
        {"vkCmdBeginRenderPass", h_vk_cmd_begin_render_pass},
        {"vkCmdEndRenderPass", h_vk_cmd_end_render_pass},
        {"vkCmdNextSubpass", h_vk_cmd_next_subpass},
        {"vkCmdBindPipeline", h_vk_cmd_bind_pipeline},
        {"vkCmdBindDescriptorSets", h_vk_cmd_bind_descriptor_sets},
        {"vkCmdBindVertexBuffers", h_vk_cmd_bind_vertex_buffers},
        {"vkCmdBindIndexBuffer", h_vk_cmd_bind_index_buffer},
        {"vkCmdSetViewport", h_vk_cmd_set_viewport},
        {"vkCmdSetScissor", h_vk_cmd_set_scissor},
        {"vkCmdPushConstants", h_vk_cmd_push_constants},
        {"vkCmdDraw", h_vk_cmd_draw},
        {"vkCmdDrawIndexed", h_vk_cmd_draw_indexed},
        {"vkCmdDrawIndexedIndirect", h_vk_cmd_draw_indexed_indirect},
        {"vkCmdDispatch", h_vk_cmd_dispatch},
        {"vkCmdPipelineBarrier", h_vk_cmd_pipeline_barrier},
        {"vkCmdCopyBuffer", h_vk_cmd_copy_buffer},
        {"vkCmdCopyBufferToImage", h_vk_cmd_copy_buffer_to_image},
        {"vkCmdCopyImage", h_vk_cmd_copy_image},
        {"vkCmdCopyImageToBuffer", h_vk_cmd_copy_image_to_buffer},
        {"vkCmdBlitImage", h_vk_cmd_blit_image},
        {"vkCmdClearColorImage", h_vk_cmd_clear_color_image},
        {"vkCmdClearDepthStencilImage", h_vk_cmd_clear_depth_stencil_image},
        {"vkCmdFillBuffer", h_vk_cmd_fill_buffer},
        {"vkCmdResetQueryPool", h_vk_cmd_reset_query_pool},
        {"vkCmdWriteTimestamp", h_vk_cmd_write_timestamp},
        {"vkCreateGraphicsPipelines", h_vk_create_graphics_pipelines},
    {"vkCreateComputePipelines", h_vk_create_compute_pipelines},
};
static constexpr int kVkbTableCount = static_cast<int>(sizeof(kVkbTable) / sizeof(kVkbTable[0]));

static const int* vkb_sorted_slots() {
    static int sorted[kVkbTableCount];
    static bool built = false;
    if (!built) {
        for (int i = 0; i < kVkbTableCount; ++i) sorted[i] = i;
        std::sort(sorted, sorted + kVkbTableCount, [](int a, int b) {
            return strcmp(kVkbTable[a].name, kVkbTable[b].name) < 0;
        });
        built = true;
    }
    return sorted;
}

static int find_vkb_slot(const char* name) {
    if (!name) return -1;
    const int* sorted = vkb_sorted_slots();
    int lo = 0, hi = kVkbTableCount - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) >> 1;
        const int cmp = strcmp(name, kVkbTable[sorted[mid]].name);
        if (cmp == 0) return sorted[mid];
        if (cmp < 0) hi = mid - 1;
        else lo = mid + 1;
    }
    return -1;
}

static int prof_lookup_slot(const char* name) {
    return find_vkb_slot(name);
}

static u64 dispatch_impl(const std::string& name, const u64* a, u64 lr) {
    const int slot = find_vkb_slot(name.c_str());
    if (slot >= 0) return kVkbTable[slot].fn(name, a, lr);
    return handle_unknown(name, a, lr);
}

extern "C" __declspec(dllexport) void vkb_prof_add_guest_time(double guest_ms, double sync_ms) {
    if (!g_prof.enabled) return;
    if (guest_ms > 0.0) {
        g_prof.ext_guest_ns.fetch_add(static_cast<u64>(guest_ms * 1e6), std::memory_order_relaxed);
    }
    if (sync_ms > 0.0) {
        g_prof.ext_sync_ns.fetch_add(static_cast<u64>(sync_ms * 1e6), std::memory_order_relaxed);
    }
}

// Sum of per-thread guest busy times (e.g. sum of Dynarmic worker Jit::Run ns).
extern "C" __declspec(dllexport) void vkb_prof_add_guest_cpu_sum(double cpu_ms) {
    if (!g_prof.enabled || cpu_ms <= 0.0) return;
    g_prof.ext_guest_cpu_sum_ns.fetch_add(static_cast<u64>(cpu_ms * 1e6), std::memory_order_relaxed);
}

extern "C" __declspec(dllexport) void vkb_prof_frame_boundary(void) {
    if (!g_prof.enabled) return;
    std::lock_guard<std::recursive_mutex> lk(g_vkb_mutex);
    prof_close_frame_locked();
    if (g_prof.window_frames >= static_cast<u64>(g_prof.every)) {
        prof_flush_window_locked(false);
    }
}

extern "C" __declspec(dllexport) void vkb_prof_flush(void) {
    if (!g_prof.enabled) return;
    std::lock_guard<std::recursive_mutex> lk(g_vkb_mutex);
    prof_flush_window_locked(false);
}

extern "C" __declspec(dllexport) void vkb_prof_get_last(double* out4) {
    if (!out4) return;
    for (int i = 0; i < 4; ++i) out4[i] = g_prof.last_avg[i];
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

extern "C" __declspec(dllexport) void vkb_show_window(int show) {
    if (!g_state.hwnd) return;
    if (show) {
        SetWindowTextW(g_state.hwnd, L"PaymeBack 3 Native Runtime - Creator: y.as95 (Discord)");
        ShowWindow(g_state.hwnd, SW_SHOW);
        UpdateWindow(g_state.hwnd);
        SetForegroundWindow(g_state.hwnd);
        g_state.window_closed = false;
        vkb_logf("VKBRIDGE", "window shown: hwnd=0x%llx size=%ux%u",
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_state.hwnd)),
                 g_state.win_width, g_state.win_height);
    } else {
        ShowWindow(g_state.hwnd, SW_HIDE);
    }
}

extern "C" __declspec(dllexport) void vkb_set_loading(int percent, const char* status) {
    g_loading_pct = (percent < 0) ? -1 : std::min(100, std::max(0, percent));
    if (status && *status) {
        int n = MultiByteToWideChar(CP_UTF8, 0, status, -1, nullptr, 0);
        if (n > 0) {
            std::wstring ws(static_cast<size_t>(n - 1), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, status, -1, ws.data(), n);
            g_loading_status = ws;
        }
    }
    if (g_loading_pct < 0) {
        if (g_state.hwnd) InvalidateRect(g_state.hwnd, nullptr, TRUE);
    } else {
        vkb_draw_loading_now();
    }
}

extern "C" __declspec(dllexport) int vkb_pump_messages(void) {
    if (!g_state.hwnd) return 1;
    MSG msg;
    int pumped = 0;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            g_state.window_closed = true;
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (++pumped >= 256) break;
    }
    if (g_loading_pct >= 0 && GetTickCount() - g_loading_last_draw >= 150) {
        vkb_draw_loading_now();
    }
    return g_state.window_closed ? 1 : 0;
}

// Drain queued window input events. Each event is 4 ints: type, x, y, extra.
// type: 0 LMB down, 1 LMB up, 2 LMB drag move, 3 RMB down, 4 RMB up,
//       5 wheel (extra=delta), 6 key down (extra=VK), 7 key up (extra=VK).
extern "C" __declspec(dllexport) int vkb_poll_input(int* out, int max_events) {
    if (!out || max_events <= 0) return 0;
    int n = 0;
    while (n < max_events && !g_state.input_queue.empty()) {
        BridgeState::InputEvent e = g_state.input_queue.front();
        g_state.input_queue.erase(g_state.input_queue.begin());
        out[n * 4 + 0] = e.type;
        out[n * 4 + 1] = e.x;
        out[n * 4 + 2] = e.y;
        out[n * 4 + 3] = e.extra;
        ++n;
    }
    return n;
}

extern "C" __declspec(dllexport) void vkb_client_size(int* w, int* h) {
    int cw = g_state.client_w, ch = g_state.client_h;
    if (g_state.hwnd) {
        RECT rc{};
        if (GetClientRect(g_state.hwnd, &rc)) {
            cw = rc.right - rc.left;
            ch = rc.bottom - rc.top;
        }
    }
    if (w) *w = cw ? cw : static_cast<int>(g_state.win_width);
    if (h) *h = ch ? ch : static_cast<int>(g_state.win_height);
}

// Capture the current client area of the bridge window to a 24-bit BMP file
// (GDI BitBlt from the screen; the Vulkan swapchain is presented to the DWM, so
// this records what the user actually sees in the window). Returns 1 on success.
extern "C" __declspec(dllexport) int vkb_capture_window(const char* path) {
    if (!path || !*path || !g_state.hwnd) return 0;
    RECT rc{};
    if (!GetClientRect(g_state.hwnd, &rc)) return 0;
    const int w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return 0;
    POINT pt{0, 0};
    if (!ClientToScreen(g_state.hwnd, &pt)) return 0;
    HDC screen = GetDC(nullptr);
    if (!screen) return 0;
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;  // top-down DIB
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        return 0;
    }
    HGDIOBJ old = SelectObject(mem, bmp);
    BOOL ok = BitBlt(mem, 0, 0, w, h, screen, pt.x, pt.y, SRCCOPY | CAPTUREBLT);
    GdiFlush();
    SelectObject(mem, old);
    int written = 0;
    if (ok) {
        const int row_in = w * 4;
        const int row_out = (w * 3 + 3) & ~3;
        const u32 img_size = static_cast<u32>(row_out) * static_cast<u32>(h);
        BITMAPFILEHEADER fh{};
        fh.bfType = 0x4D42;  // 'BM'
        fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
        fh.bfSize = fh.bfOffBits + img_size;
        BITMAPINFOHEADER ih{};
        ih.biSize = sizeof(BITMAPINFOHEADER);
        ih.biWidth = w;
        ih.biHeight = h;  // bottom-up rows
        ih.biPlanes = 1;
        ih.biBitCount = 24;
        ih.biCompression = BI_RGB;
        ih.biSizeImage = img_size;
        FILE* f = nullptr;
        if (fopen_s(&f, path, "wb") == 0 && f) {
            fwrite(&fh, sizeof(fh), 1, f);
            fwrite(&ih, sizeof(ih), 1, f);
            std::vector<u8> row(static_cast<size_t>(row_out));
            const u8* src = static_cast<const u8*>(bits);
            for (int y = h - 1; y >= 0; --y) {
                const u8* s = src + static_cast<size_t>(y) * row_in;
                for (int x = 0; x < w; ++x) {
                    row[x * 3 + 0] = s[x * 4 + 0];  // B
                    row[x * 3 + 1] = s[x * 4 + 1];  // G
                    row[x * 3 + 2] = s[x * 4 + 2];  // R
                }
                fwrite(row.data(), 1, row.size(), f);
            }
            fclose(f);
            written = 1;
        }
    }
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    if (written) {
        vkb_logf("VKBRIDGE", "captured window %dx%d at (%ld,%ld) -> %s", w, h, pt.x, pt.y, path);
    } else {
        vkb_logf("VKBRIDGE", "window capture failed (BitBlt ok=%d, path=%s)", static_cast<int>(ok), path);
    }
    return written;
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
    {
        const char* la = getenv("PB_VK_LOG_ALL");
        g_log_all = (la && *la && la[0] != '0');
    }
    {
        const char* ew = getenv("PB_WINDOW_W");
        const char* eh = getenv("PB_WINDOW_H");
        bool sized = false;
        if (ew && *ew) {
            long v = atol(ew);
            if (v >= 320 && v <= 8192) { width = static_cast<u32>(v); sized = true; }
        }
        if (eh && *eh) {
            long v = atol(eh);
            if (v >= 240 && v <= 8192) { height = static_cast<u32>(v); sized = true; }
        }
        if (sized) {
            // Treat PB_WINDOW_W/H as the desired client size; grow the outer
            // window to fit borders so the Vulkan surface matches the request.
            RECT rc{0, 0, static_cast<long>(width ? width : 1280), static_cast<long>(height ? height : 720)};
            AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
            width = static_cast<u32>(rc.right - rc.left);
            height = static_cast<u32>(rc.bottom - rc.top);
        }
    }
    if (!create_test_window(width, height)) {
        if (g_state.vk.mod) {
            FreeLibrary(g_state.vk.mod);
            g_state.vk = HostVk{};
        }
        return 0;
    }
    g_state.initialized = true;
    if (g_prof.enabled && !g_prof.csv) {
        FILE* f = nullptr;
        if (fopen_s(&f, g_prof.path.c_str(), "ab") == 0 && f) {
            fseek(f, 0, SEEK_END);
            if (ftell(f) == 0) prof_write_header(f);
            fflush(f);
            g_prof.csv = f;
        }
    }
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
    size_t swapchains_live = g_state.swapchains.size();
    size_t allocations_live = g_state.allocations.size();
    size_t mirrors_pooled = g_state.mirror_pool.size();

    if (g_prof.enabled) {
        std::lock_guard<std::recursive_mutex> lk(g_vkb_mutex);
        prof_flush_window_locked(true);
    }
    // Populate full call_counts from the fast per-slot array for known entries
    // that were skipped when PB_VK_QUIET=1 suppressed map updates.
    for (int s = 0; s < kProfMaxSlots && s < kVkbTableCount; ++s) {
        if (g_prof.all_cnt[s]) {
            const std::string nm = kVkbTable[s].name;
            if (g_state.call_counts.find(nm) == g_state.call_counts.end()) {
                g_state.call_counts[nm] = g_prof.all_cnt[s];
            }
        }
    }
    memset(g_prof.all_cnt, 0, sizeof(g_prof.all_cnt));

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

    if (g_state.vk.DeviceWaitIdle) {
        for (u64 d : g_state.devices) {
            try { g_state.vk.DeviceWaitIdle(d); } catch (...) {}
        }
    }
    release_all_aux();
    release_all_staging();
    if (g_state.vk.DestroySwapchainKHR) {
        for (const SwapchainRecord& sw : g_state.swapchains) {
            try { g_state.vk.DestroySwapchainKHR(sw.device, sw.handle, nullptr); } catch (...) {}
        }
    }
    if (g_state.vk.FreeMemory) {
        for (const MemoryRecord& m : g_state.allocations) {
            if (m.host_mapped && g_state.vk.UnmapMemory) {
                try { g_state.vk.UnmapMemory(m.device, m.handle); } catch (...) {}
            }
            try { g_state.vk.FreeMemory(m.device, m.handle, nullptr); } catch (...) {}
        }
    }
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
    vkb_logf("VKBRIDGE",
             "SUMMARY: format queries=%llu; memory-properties queries=%llu; swapchains created=%llu "
             "(live at shutdown=%zu, images returned=%llu); memory allocations created=%llu freed=%llu "
             "(live at shutdown=%zu, total=%llu bytes); mappings=%llu (%llu bytes); unmaps=%llu; "
             "flushes=%llu (%llu bytes); invalidations=%llu (%llu bytes); fault-info calls=%llu; pooled mirrors=%zu",
             static_cast<unsigned long long>(g_state.format_queries_total),
             static_cast<unsigned long long>(g_state.memory_props_queries_total),
             static_cast<unsigned long long>(g_state.swapchains_created_total), swapchains_live,
             static_cast<unsigned long long>(g_state.swapchain_images_returned_total),
             static_cast<unsigned long long>(g_state.allocations_created_total),
             static_cast<unsigned long long>(g_state.allocations_freed_total), allocations_live,
             static_cast<unsigned long long>(g_state.allocation_bytes_total),
             static_cast<unsigned long long>(g_state.map_calls_total),
             static_cast<unsigned long long>(g_state.map_bytes_total),
             static_cast<unsigned long long>(g_state.unmap_calls_total),
             static_cast<unsigned long long>(g_state.flushes_total),
             static_cast<unsigned long long>(g_state.flushed_bytes_total),
             static_cast<unsigned long long>(g_state.invalidations_total),
             static_cast<unsigned long long>(g_state.invalidated_bytes_total),
             static_cast<unsigned long long>(g_state.fault_info_calls_total), mirrors_pooled);
    if (g_state.astc_images_substituted_total || g_state.astc_views_substituted_total ||
        g_state.astc_copies_decoded_total || g_state.astc_deferred_copies_total ||
        g_state.astc_skipped_copies_total) {
        vkb_logf("VKBRIDGE",
                 "SUMMARY: ASTC->RGBA8 images substituted=%llu; views substituted=%llu; copies decoded=%llu; "
                 "copies deferred to submit=%llu; deferred uploads completed=%llu; skipped=%llu; "
                 "upload failures=%llu; blocks decoded=%llu; decode failures=%llu; staging bytes=%llu",
                 static_cast<unsigned long long>(g_state.astc_images_substituted_total),
                 static_cast<unsigned long long>(g_state.astc_views_substituted_total),
                 static_cast<unsigned long long>(g_state.astc_copies_decoded_total),
                 static_cast<unsigned long long>(g_state.astc_deferred_copies_total),
                 static_cast<unsigned long long>(g_state.astc_deferred_uploads_total),
                 static_cast<unsigned long long>(g_state.astc_skipped_copies_total),
                 static_cast<unsigned long long>(g_state.astc_upload_failures_total),
                 static_cast<unsigned long long>(g_state.astc_blocks_decoded_total),
                 static_cast<unsigned long long>(g_state.astc_decode_failures_total),
                 static_cast<unsigned long long>(g_state.astc_staging_bytes_total));
    }

    g_state.instance = 0;
    g_state.physical_devices.clear();
    g_state.surfaces.clear();
    g_state.devices.clear();
    g_state.swapchains.clear();
    g_state.allocations.clear();
    g_state.images.clear();
    g_state.buffers.clear();
    g_state.mirror_pool.clear();
    g_state.host_astc_ldr = false;
    g_state.astc_images_substituted_total = 0;
    g_state.astc_views_substituted_total = 0;
    g_state.astc_copies_decoded_total = 0;
    g_state.astc_blocks_decoded_total = 0;
    g_state.astc_decode_failures_total = 0;
    g_state.astc_staging_bytes_total = 0;
    g_state.astc_deferred_copies_total = 0;
    g_state.astc_deferred_uploads_total = 0;
    g_state.astc_skipped_copies_total = 0;
    g_state.astc_upload_failures_total = 0;
    g_state.cmd_pools.clear();
    g_state.cmd_buffers.clear();
    g_state.format_queries_total = 0;
    g_state.memory_props_queries_total = 0;
    g_state.swapchains_created_total = 0;
    g_state.swapchain_images_returned_total = 0;
    g_state.allocations_created_total = 0;
    g_state.allocations_freed_total = 0;
    g_state.allocation_bytes_total = 0;
    g_state.map_calls_total = 0;
    g_state.map_bytes_total = 0;
    g_state.unmap_calls_total = 0;
    g_state.flushes_total = 0;
    g_state.flushed_bytes_total = 0;
    g_state.invalidations_total = 0;
    g_state.invalidated_bytes_total = 0;
    g_state.fault_info_calls_total = 0;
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

static int dispatch_common(const char* name, const u64* args, u32 argc, u64 lr,
                           void* guest_mem, u64 guest_base, u64 guest_size, u64* out_ret) {
    if (!out_ret) return -1;
    *out_ret = ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    if (!name) return -1;
    if (!g_state.initialized) {
        vkb_logf("VKBRIDGE", "ERROR vkb_dispatch(%s) called before vkb_init", name);
        return -1;
    }
    u64 a[16] = {0};
    if (args) {
        u32 n = argc > 16 ? 16 : argc;
        if (n) memcpy(a, args, static_cast<size_t>(n) * sizeof(u64));
    }

    // Lock serializes concurrent guest threads on bridge state (g_state maps are
    // not thread-safe). Lock acquisition time is measured into t_sync_ms.
    std::unique_lock<std::recursive_mutex> lk(g_vkb_mutex, std::defer_lock);
    if (g_prof.enabled) {
        const ProfClock::time_point tl0 = ProfClock::now();
        lk.lock();
        g_prof.cur_lock_ns += static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(ProfClock::now() - tl0).count());
        if (!g_prof.sync_slots_init) {
            g_prof.sync_slots[0] = static_cast<u32>(prof_lookup_slot("vkWaitForFences"));
            g_prof.sync_slots[1] = static_cast<u32>(prof_lookup_slot("vkQueueSubmit"));
            g_prof.sync_slots[2] = static_cast<u32>(prof_lookup_slot("vkQueuePresentKHR"));
            g_prof.sync_slots[3] = static_cast<u32>(prof_lookup_slot("vkAcquireNextImageKHR"));
            for (int i = 0; i < kProfMaxSlots && i < kVkbTableCount; ++i) {
                g_prof.slot_names[i] = kVkbTable[i].name;
            }
            g_prof.sync_slots_init = true;
            static bool prof_tick_started = false;
            if (!prof_tick_started) {
                prof_tick_started = true;
                int tick_ms = 5000;
                if (const char* te = getenv("PB_PROF_TICK_MS")) tick_ms = atoi(te);
                if (tick_ms > 0) {
                    std::thread([tick_ms]() {
                        for (;;) {
                            Sleep(static_cast<DWORD>(tick_ms));
                            std::lock_guard<std::recursive_mutex> plk(g_vkb_mutex);
                            if (!g_prof.enabled || !g_prof.csv) continue;
                            if (g_state.present_frames != g_prof.present_total) {
                                prof_close_frame_locked();
                            }
                            prof_flush_window_locked(false);
                        }
                    }).detach();
                }
            }
        }
    } else {
        lk.lock();
    }

    g_state.g_mem = static_cast<u8*>(guest_mem);
    g_state.g_base = guest_base;
    g_state.g_size = guest_size;

    const int slot = find_vkb_slot(name);
    if (slot >= 0) {
        g_prof.all_cnt[slot]++;
    }
    if (slot < 0 || !vk_quiet_logs()) {
        g_state.call_counts[name]++;
    }

    u64 ret = ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    const bool prof_t = g_prof.enabled;
    const ProfClock::time_point tc0 = prof_t ? ProfClock::now() : ProfClock::time_point{};
    try {
        if (slot >= 0) {
            static thread_local std::string tls_name;
            tls_name.assign(name);
            ret = kVkbTable[slot].fn(tls_name, a, lr);
        } else {
            static thread_local std::string tls_name_u;
            tls_name_u.assign(name);
            ret = handle_unknown(tls_name_u, a, lr);
        }
    } catch (...) {
        vkb_logf("VKBRIDGE", "ERROR while handling %s: unknown C++ exception", name);
        ret = ret_i32(VK_ERROR_INITIALIZATION_FAILED);
    }
    if (prof_t) {
        const u64 call_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(ProfClock::now() - tc0).count());
        if (slot >= 0 && slot < kProfMaxSlots) {
            g_prof.slot_ns[slot] += call_ns;
            g_prof.slot_cnt[slot]++;
        }
        if (slot >= 0 && prof_is_sync_slot(static_cast<u32>(slot))) {
            g_prof.cur_bridge_sync_ns += call_ns;
        } else {
            g_prof.cur_bridge_cpu_ns += call_ns;
        }
    }
    *out_ret = ret;
    return 0;
}

extern "C" __declspec(dllexport) int vkb_dispatch(const char* name, const u64 args[8], u64 lr,
                                                   void* guest_mem, u64 guest_base, u64 guest_size,
                                                   u64* out_ret) {
    return dispatch_common(name, args, 8, lr, guest_mem, guest_base, guest_size, out_ret);
}

extern "C" __declspec(dllexport) int vkb_dispatch_args(const char* name, const u64* args, u32 argc,
                                                       u64 lr, void* guest_mem, u64 guest_base,
                                                       u64 guest_size, u64* out_ret) {
    return dispatch_common(name, args, argc, lr, guest_mem, guest_base, guest_size, out_ret);
}
