"""Isolated, opt-in Vulkan bridge prototype for the aarch64 runtime.

Only imported and activated when runtime/a64runtime.py is started with
--enable-vk-bridge. Without that flag this module is never loaded and the
runtime keeps returning VK_ERROR_INCOMPATIBLE_DRIVER(-9) for every vk* call.

Scope of this first prototype:
  * load the host vulkan-1.dll in-process (user mode, nothing installed)
  * enable VK_LAYER_KHRONOS_validation only if the host provides it
  * translate guest (Unicorn aarch64) <-> host (ctypes) structures for the
    initial instance / physical-device query entry points
  * replace VK_KHR_android_surface / vkCreateAndroidSurfaceKHR with
    VK_KHR_win32_surface / vkCreateWin32SurfaceKHR on a hidden Win32 test
    window
  * for every other vk* call: log the exact name and raw guest arguments,
    then return a Vulkan error (or 0 for void / pointer-returning calls)
    without crashing the process

Nothing here is a complete Vulkan implementation. It is a measurement tool.

FROZEN FALLBACK (2026-12-21): the pure-Python translation below is frozen as a
minimal fallback only. It implements 8 early entry points so the bridge still
does something useful when the native DLL is missing, and returns clean
Vulkan errors for everything else. Do NOT add new vk* handlers here and do
not port the native handler set to Python: all new vk* translations go in
runtime/vk_bridge/vk_bridge.cpp (29 handlers) only. Keeping two
implementations in sync is exactly the duplication this freeze removes.
"""
from __future__ import annotations

import ctypes
import traceback
from ctypes import wintypes
from pathlib import Path

# ---------------------------------------------------------------------------
# Vulkan constants
# ---------------------------------------------------------------------------
VK_SUCCESS = 0
VK_INCOMPLETE = 5
VK_ERROR_INITIALIZATION_FAILED = -1
VK_ERROR_LAYER_NOT_PRESENT = -6
VK_ERROR_EXTENSION_NOT_PRESENT = -7

_RESULT_NAMES = {
    0: "VK_SUCCESS",
    1: "VK_NOT_READY",
    2: "VK_TIMEOUT",
    5: "VK_INCOMPLETE",
    -1: "VK_ERROR_INITIALIZATION_FAILED",
    -2: "VK_ERROR_OUT_OF_HOST_MEMORY",
    -3: "VK_ERROR_OUT_OF_DEVICE_MEMORY",
    -4: "VK_ERROR_DEVICE_LOST",
    -5: "VK_ERROR_MEMORY_MAP_FAILED",
    -6: "VK_ERROR_LAYER_NOT_PRESENT",
    -7: "VK_ERROR_EXTENSION_NOT_PRESENT",
    -8: "VK_ERROR_FEATURE_NOT_PRESENT",
    -9: "VK_ERROR_INCOMPATIBLE_DRIVER",
    -10: "VK_ERROR_TOO_MANY_OBJECTS",
    -11: "VK_ERROR_FORMAT_NOT_SUPPORTED",
    -12: "VK_ERROR_FRAGMENTED_POOL",
    -1000000000: "VK_ERROR_SURFACE_LOST_KHR",
    -1000000001: "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR",
    -1000001004: "VK_ERROR_OUT_OF_DATE_KHR",
}

VK_STRUCTURE_TYPE_APPLICATION_INFO = 0
VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1
VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR = 1000008000
VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR = 1000009000

VALIDATION_LAYER = "VK_LAYER_KHRONOS_validation"

# Functions whose Vulkan return type is not VkResult. Unknown calls to these
# must not receive a "negative pointer" (that would crash the guest if used).
VOID_RETURNING = {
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
    "vkDestroyShaderModule", "vkDestroySurfaceKHR", "vkDestroySwapchainKHR",
    "vkGetDeviceQueue", "vkGetPhysicalDeviceFormatProperties",
    "vkGetPhysicalDeviceMemoryProperties", "vkGetBufferMemoryRequirements",
    "vkGetImageMemoryRequirements", "vkFreeMemory", "vkUnmapMemory",
    "vkUpdateDescriptorSets",
}
POINTER_RETURNING = {"vkMapMemory", "vkGetDeviceProcAddr"}

# ---------------------------------------------------------------------------
# ctypes types and Vulkan structures (host x64 and guest aarch64 share the
# same 8-byte pointer alignment, so the same layouts are used for both)
# ---------------------------------------------------------------------------
u8 = ctypes.c_uint8
u32 = ctypes.c_uint32
i32 = ctypes.c_int32
u64 = ctypes.c_uint64
f32 = ctypes.c_float
usz = ctypes.c_size_t
BOOL32 = ctypes.c_uint32


class VkApplicationInfo(ctypes.Structure):
    _fields_ = [
        ("sType", u32), ("pNext", u64), ("pApplicationName", u64),
        ("applicationVersion", u32), ("pEngineName", u64),
        ("engineVersion", u32), ("apiVersion", u32),
    ]


class VkInstanceCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", u32), ("pNext", u64), ("flags", u32),
        ("pApplicationInfo", u64), ("enabledLayerCount", u32),
        ("ppEnabledLayerNames", u64), ("enabledExtensionCount", u32),
        ("ppEnabledExtensionNames", u64),
    ]


class VkLayerProperties(ctypes.Structure):
    _fields_ = [
        ("layerName", ctypes.c_char * 256), ("specVersion", u32),
        ("implementationVersion", u32), ("description", ctypes.c_char * 256),
    ]


class VkExtensionProperties(ctypes.Structure):
    _fields_ = [("extensionName", ctypes.c_char * 256), ("specVersion", u32)]


class VkPhysicalDeviceLimits(ctypes.Structure):
    _fields_ = [
        ("maxImageDimension1D", u32), ("maxImageDimension2D", u32),
        ("maxImageDimension3D", u32), ("maxImageDimensionCube", u32),
        ("maxImageArrayLayers", u32), ("maxTexelBufferElements", u32),
        ("maxUniformBufferRange", u32), ("maxStorageBufferRange", u32),
        ("maxPushConstantsSize", u32), ("maxMemoryAllocationCount", u32),
        ("maxSamplerAllocationCount", u32), ("bufferImageGranularity", u64),
        ("sparseAddressSpaceSize", u64), ("maxBoundDescriptorSets", u32),
        ("maxPerStageDescriptorSamplers", u32),
        ("maxPerStageDescriptorUniformBuffers", u32),
        ("maxPerStageDescriptorStorageBuffers", u32),
        ("maxPerStageDescriptorSampledImages", u32),
        ("maxPerStageDescriptorStorageImages", u32),
        ("maxPerStageDescriptorInputAttachments", u32),
        ("maxPerStageResources", u32), ("maxDescriptorSetSamplers", u32),
        ("maxDescriptorSetUniformBuffers", u32),
        ("maxDescriptorSetUniformBuffersDynamic", u32),
        ("maxDescriptorSetStorageBuffers", u32),
        ("maxDescriptorSetStorageBuffersDynamic", u32),
        ("maxDescriptorSetSampledImages", u32),
        ("maxDescriptorSetStorageImages", u32),
        ("maxDescriptorSetInputAttachments", u32),
        ("maxVertexInputAttributes", u32), ("maxVertexInputBindings", u32),
        ("maxVertexInputAttributeOffset", u32),
        ("maxVertexInputBindingStride", u32),
        ("maxVertexOutputComponents", u32),
        ("maxTessellationGenerationLevel", u32),
        ("maxTessellationPatchSize", u32),
        ("maxTessellationControlPerVertexInputComponents", u32),
        ("maxTessellationControlPerVertexOutputComponents", u32),
        ("maxTessellationControlPerPatchOutputComponents", u32),
        ("maxTessellationControlTotalOutputComponents", u32),
        ("maxTessellationEvaluationInputComponents", u32),
        ("maxTessellationEvaluationOutputComponents", u32),
        ("maxGeometryShaderInvocations", u32),
        ("maxGeometryInputComponents", u32), ("maxGeometryOutputComponents", u32),
        ("maxGeometryOutputVertices", u32),
        ("maxGeometryTotalOutputComponents", u32),
        ("maxFragmentInputComponents", u32), ("maxFragmentOutputAttachments", u32),
        ("maxFragmentDualSrcAttachments", u32),
        ("maxFragmentCombinedOutputResources", u32),
        ("maxComputeSharedMemorySize", u32), ("maxComputeWorkGroupCount", u32 * 3),
        ("maxComputeWorkGroupInvocations", u32), ("maxComputeWorkGroupSize", u32 * 3),
        ("subPixelPrecisionBits", u32), ("subTexelPrecisionBits", u32),
        ("mipmapPrecisionBits", u32), ("maxDrawIndexedIndexValue", u32),
        ("maxDrawIndirectCount", u32), ("maxSamplerLodBias", f32),
        ("maxSamplerAnisotropy", f32), ("maxViewports", u32),
        ("maxViewportDimensions", u32 * 2), ("viewportBoundsRange", f32 * 2),
        ("viewportSubPixelBits", u32), ("minMemoryMapAlignment", usz),
        ("minTexelBufferOffsetAlignment", u64),
        ("minUniformBufferOffsetAlignment", u64),
        ("minStorageBufferOffsetAlignment", u64), ("minTexelOffset", i32),
        ("maxTexelOffset", u32), ("minTexelGatherOffset", i32),
        ("maxTexelGatherOffset", u32), ("minInterpolationOffset", f32),
        ("maxInterpolationOffset", f32), ("subPixelInterpolationOffsetBits", u32),
        ("maxFramebufferWidth", u32), ("maxFramebufferHeight", u32),
        ("maxFramebufferLayers", u32), ("framebufferColorSampleCounts", u32),
        ("framebufferDepthSampleCounts", u32),
        ("framebufferStencilSampleCounts", u32),
        ("framebufferNoAttachmentsSampleCounts", u32),
        ("maxColorAttachments", u32), ("sampledImageColorSampleCounts", u32),
        ("sampledImageIntegerSampleCounts", u32),
        ("sampledImageDepthSampleCounts", u32),
        ("sampledImageStencilSampleCounts", u32),
        ("storageImageSampleCounts", u32), ("maxSampleMaskWords", u32),
        ("timestampComputeAndGraphics", BOOL32), ("timestampPeriod", f32),
        ("maxClipDistances", u32), ("maxCullDistances", u32),
        ("maxCombinedClipAndCullDistances", u32), ("discreteQueuePriorities", u32),
        ("pointSizeRange", f32 * 2), ("lineWidthRange", f32 * 2),
        ("pointSizeGranularity", f32), ("lineWidthGranularity", f32),
        ("strictLines", BOOL32), ("standardSampleLocations", BOOL32),
        ("optimalBufferCopyOffsetAlignment", u64),
        ("optimalBufferCopyRowPitchAlignment", u64), ("nonCoherentAtomSize", u64),
    ]


class VkPhysicalDeviceSparseProperties(ctypes.Structure):
    _fields_ = [
        ("residencyStandard2DBlockShape", BOOL32),
        ("residencyStandard2DMultisampleBlockShape", BOOL32),
        ("residencyStandard3DBlockShape", BOOL32),
        ("residencyAlignedMipSize", BOOL32),
        ("residencyNonResidentStrict", BOOL32),
    ]


class VkPhysicalDeviceProperties(ctypes.Structure):
    _fields_ = [
        ("apiVersion", u32), ("driverVersion", u32), ("vendorID", u32),
        ("deviceID", u32), ("deviceType", u32),
        ("deviceName", ctypes.c_char * 256), ("pipelineCacheUUID", u8 * 16),
        ("limits", VkPhysicalDeviceLimits),
        ("sparseProperties", VkPhysicalDeviceSparseProperties),
    ]


FEATURE_NAMES = [
    "robustBufferAccess", "fullDrawIndexUint32", "imageCubeArray", "independentBlend",
    "geometryShader", "tessellationShader", "sampleRateShading", "dualSrcBlend",
    "logicOp", "multiDrawIndirect", "drawIndirectFirstInstance", "depthClamp",
    "depthBiasClamp", "fillModeNonSolid", "depthBounds", "wideLines", "largePoints",
    "alphaToOne", "multiViewport", "samplerAnisotropy", "textureCompressionETC2",
    "textureCompressionASTC_LDR", "textureCompressionBC", "occlusionQueryPrecise",
    "pipelineStatisticsQuery", "vertexPipelineStoresAndAtomics",
    "fragmentStoresAndAtomics", "shaderTessellationAndGeometryPointSize",
    "shaderImageGatherExtended", "shaderStorageImageExtendedFormats",
    "shaderStorageImageMultisample", "shaderStorageImageReadWithoutFormat",
    "shaderStorageImageWriteWithoutFormat",
    "shaderUniformBufferArrayDynamicIndexing",
    "shaderSampledImageArrayDynamicIndexing",
    "shaderStorageBufferArrayDynamicIndexing",
    "shaderStorageImageArrayDynamicIndexing", "shaderClipDistance",
    "shaderCullDistance", "shaderFloat64", "shaderInt64", "shaderInt16",
    "shaderResourceResidency", "shaderResourceMinLod", "sparseBinding",
    "sparseResidencyBuffer", "sparseResidencyImage2D", "sparseResidencyImage3D",
    "sparseResidency2Samples", "sparseResidency4Samples", "sparseResidency8Samples",
    "sparseResidency16Samples", "sparseResidencyAliased", "variableMultisampleRate",
    "inheritedQueries",
]


class VkPhysicalDeviceFeatures(ctypes.Structure):
    _fields_ = [(n, BOOL32) for n in FEATURE_NAMES]


class VkExtent3D(ctypes.Structure):
    _fields_ = [("width", u32), ("height", u32), ("depth", u32)]


class VkQueueFamilyProperties(ctypes.Structure):
    _fields_ = [
        ("queueFlags", u32), ("queueCount", u32), ("timestampValidBits", u32),
        ("minImageTransferGranularity", VkExtent3D),
    ]


class VkAndroidSurfaceCreateInfoKHR(ctypes.Structure):
    _fields_ = [("sType", u32), ("pNext", u64), ("flags", u32), ("window", u64)]


# ---- host-only structures (ctypes-friendly pointer fields) ----------------
class HApplicationInfo(ctypes.Structure):
    _fields_ = [
        ("sType", u32), ("pNext", ctypes.c_void_p), ("pApplicationName", ctypes.c_char_p),
        ("applicationVersion", u32), ("pEngineName", ctypes.c_char_p),
        ("engineVersion", u32), ("apiVersion", u32),
    ]


class HInstanceCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", u32), ("pNext", ctypes.c_void_p), ("flags", u32),
        ("pApplicationInfo", ctypes.POINTER(HApplicationInfo)),
        ("enabledLayerCount", u32), ("ppEnabledLayerNames", ctypes.POINTER(ctypes.c_char_p)),
        ("enabledExtensionCount", u32),
        ("ppEnabledExtensionNames", ctypes.POINTER(ctypes.c_char_p)),
    ]


class HWin32SurfaceCreateInfoKHR(ctypes.Structure):
    _fields_ = [
        ("sType", u32), ("pNext", ctypes.c_void_p), ("flags", u32),
        ("hinstance", ctypes.c_void_p), ("hwnd", ctypes.c_void_p),
    ]


def _require_size(cls: type[ctypes.Structure], expected: int) -> None:
    got = ctypes.sizeof(cls)
    if got != expected:
        raise RuntimeError(f"{cls.__name__}: ctypes size {got} != Vulkan ABIs size {expected}")


for _cls, _size in (
    (VkApplicationInfo, 48), (VkInstanceCreateInfo, 64), (VkLayerProperties, 520),
    (VkExtensionProperties, 260), (VkPhysicalDeviceLimits, 504),
    (VkPhysicalDeviceSparseProperties, 20), (VkPhysicalDeviceProperties, 824),
    (VkPhysicalDeviceFeatures, 220), (VkQueueFamilyProperties, 24),
    (VkAndroidSurfaceCreateInfoKHR, 32), (HApplicationInfo, 48),
    (HInstanceCreateInfo, 64), (HWin32SurfaceCreateInfoKHR, 40),
):
    _require_size(_cls, _size)
if len(FEATURE_NAMES) != 55:
    raise RuntimeError("VkPhysicalDeviceFeatures must have exactly 55 booleans")


def _fmt_version(v: int) -> str:
    return f"{(v >> 22) & 0x7F}.{(v >> 12) & 0x3FF}.{v & 0xFFF} (0x{v:x})"


def _res_name(res: int) -> str:
    return f"{_RESULT_NAMES.get(res, 'VK_ERROR')}({res})"


# ----- Win32 helpers --------------------------------------------------------
WNDPROC = ctypes.WINFUNCTYPE(ctypes.c_ssize_t, wintypes.HWND, wintypes.UINT,
                             wintypes.WPARAM, wintypes.LPARAM)


class WNDCLASSEXW(ctypes.Structure):
    _fields_ = [
        ("cbSize", wintypes.UINT),
        ("style", wintypes.UINT),
        ("lpfnWndProc", WNDPROC),
        ("cbClsExtra", ctypes.c_int),
        ("cbWndExtra", ctypes.c_int),
        ("hInstance", wintypes.HINSTANCE),
        ("hIcon", wintypes.HICON),
        ("hCursor", wintypes.HANDLE),
        ("hbrBackground", wintypes.HBRUSH),
        ("lpszMenuName", wintypes.LPCWSTR),
        ("lpszClassName", wintypes.LPCWSTR),
        ("hIconSm", wintypes.HICON),
    ]


class VulkanBridge:
    """Translate the first Vulkan initialisation calls to host vulkan-1.dll."""

    def __init__(self, rt, log) -> None:
        self.rt = rt
        self.log = log
        self.available = False
        self.load_error: str | None = None
        self.closed = False
        self.dll = None
        self.native = False
        self.native_dll = None
        self.native_dll_path = Path(__file__).resolve().parent / "vk_bridge" / "vk_bridge.dll"
        # Hot-path caches for the native dispatch (every vk* import call goes through
        # VulkanBridge.call): ctypes attribute lookup and name encoding are surprisingly
        # expensive per call, so resolve them once.
        self._vk_dispatch = None
        self._vk_dispatch_args = None
        self._vk_name_bytes: dict[str, bytes] = {}
        self._vk_arr_types: dict[int, type] = {}
        self._vk_out = u64(0)
        self._vk_out_ref = ctypes.byref(self._vk_out)
        self._cb_log = None
        self._cb_tramp = None
        self._cb_read = None
        self._cb_write = None

        self.call_names: dict[str, int] = {}
        self.unknown_names: set[str] = set()
        self.instance: int = 0
        self.physical_devices: list[int] = []
        self.surfaces: list[tuple[int, int]] = []

        self.host_api_version = 0
        self.host_layers: list[str] = []
        self.validation_available = False
        self.host_instance_exts: list[tuple[str, int]] = []

        # Win32 test window state (created on first surface request)
        self.hwnd = 0
        self.hinstance = 0
        self._user32 = None
        self._wndproc = None
        self.win_class_name = "A64VkBridgeTestWnd"

        if self._try_native():
            return

        try:
            self.dll = ctypes.WinDLL("vulkan-1.dll")
        except OSError as exc:
            self.load_error = str(exc)
            self.log.log("VKBRIDGE", f"enabled (--enable-vk-bridge) but vulkan-1.dll failed to load: {exc}")
            return

        self._configure_host_functions()
        self.available = True

        ver = u32(0)
        fn = getattr(self.dll, "vkEnumerateInstanceVersion", None)
        if fn is not None:
            res = fn(ctypes.byref(ver))
            if res != 0:
                ver.value = 0x00400000
        else:
            ver.value = 0x00400000
        self.host_api_version = ver.value

        self.host_layers = self._host_layer_names()
        self.validation_available = VALIDATION_LAYER in self.host_layers
        res, exts = self._host_instance_extensions(None)
        self.host_instance_exts = exts if res == 0 else []
        self.host_ext_names = [n for n, _ in self.host_instance_exts]

        self.log.log("VKBRIDGE", "enabled (--enable-vk-bridge): host vulkan-1.dll loaded in-process")
        self.log.log("VKBRIDGE", f"host instance apiVersion={_fmt_version(self.host_api_version)}")
        if self.validation_available:
            self.log.log("VKBRIDGE", f"validation layer {VALIDATION_LAYER} is available and will be enabled on vkCreateInstance")
        else:
            self.log.log("VKBRIDGE", f"validation layer {VALIDATION_LAYER} is NOT available on this host; continuing without it "
                                      f"(host layers: {self.host_layers})")
        self.log.log("VKBRIDGE", f"host instance extensions ({len(self.host_ext_names)}): {self.host_ext_names}")
        if "VK_KHR_win32_surface" not in self.host_ext_names:
            self.log.log("VKBRIDGE", "WARNING: host does not list VK_KHR_win32_surface; Android->Win32 surface bridge may fail")

    # ------------------------------------------------------------ native window
    def show_window(self, show: bool = True) -> bool:
        """Show or hide the bridge's Win32 window (native backend only)."""
        dll = self.native_dll
        if dll is None or not hasattr(dll, "vkb_show_window"):
            return False
        try:
            dll.vkb_show_window.argtypes = [ctypes.c_int]
            dll.vkb_show_window.restype = None
            dll.vkb_show_window(1 if show else 0)
            return True
        except Exception as exc:  # noqa: BLE001
            self.log.log("VKBRIDGE", f"ERROR vkb_show_window failed: {exc!r}")
            return False

    def capture_window(self, path: str) -> bool:
        """Save the bridge window's client area to a 24-bit BMP (GDI screen capture)."""
        dll = self.native_dll
        if dll is None or not hasattr(dll, "vkb_capture_window"):
            return False
        try:
            dll.vkb_capture_window.argtypes = [ctypes.c_char_p]
            dll.vkb_capture_window.restype = ctypes.c_int
            return bool(dll.vkb_capture_window(str(path).encode("utf-8")))
        except Exception as exc:  # noqa: BLE001
            self.log.log("VKBRIDGE", f"ERROR vkb_capture_window failed: {exc!r}")
            return False

    def pump_messages(self) -> bool:
        """Pump pending Win32 messages; returns True when the window was closed."""
        dll = self.native_dll
        if dll is None or not hasattr(dll, "vkb_pump_messages"):
            return False
        try:
            dll.vkb_pump_messages.argtypes = []
            dll.vkb_pump_messages.restype = ctypes.c_int
            return bool(dll.vkb_pump_messages())
        except Exception:  # noqa: BLE001
            return False

    def set_loading(self, percent: int, text: str = "") -> None:
        """Show (0..100) or hide (-1) the native loading/charging bar overlay."""
        dll = self.native_dll
        if dll is None or not hasattr(dll, "vkb_set_loading"):
            return
        try:
            fn = dll.vkb_set_loading
            fn.argtypes = [ctypes.c_int, ctypes.c_char_p]
            fn.restype = None
            fn(int(percent), text.encode("utf-8", "replace"))
        except Exception:  # noqa: BLE001
            pass

    def poll_input(self) -> list[tuple[int, int, int, int]]:
        """Drain queued window input events as (type, x, y, extra) tuples.

        type: 0 LMB down, 1 LMB up, 2 LMB drag move, 3 RMB down, 4 RMB up,
              5 wheel (extra=delta), 6 key down (extra=VK), 7 key up (extra=VK).
        """
        dll = self.native_dll
        if dll is None or not hasattr(dll, "vkb_poll_input"):
            return []
        try:
            dll.vkb_poll_input.argtypes = [ctypes.POINTER(ctypes.c_int), ctypes.c_int]
            dll.vkb_poll_input.restype = ctypes.c_int
            buf = (ctypes.c_int * 256)()
            n = int(dll.vkb_poll_input(buf, 64))
            return [(buf[i * 4], buf[i * 4 + 1], buf[i * 4 + 2], buf[i * 4 + 3]) for i in range(max(0, min(n, 64)))]
        except Exception:  # noqa: BLE001
            return []

    def client_size(self) -> tuple[int, int]:
        """Current Win32 window client size (width, height)."""
        dll = self.native_dll
        if dll is None or not hasattr(dll, "vkb_client_size"):
            return (0, 0)
        try:
            dll.vkb_client_size.argtypes = [ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int)]
            dll.vkb_client_size.restype = None
            w, h = ctypes.c_int(0), ctypes.c_int(0)
            dll.vkb_client_size(ctypes.byref(w), ctypes.byref(h))
            return (int(w.value), int(h.value))
        except Exception:  # noqa: BLE001
            return (0, 0)

    # ------------------------------------------------------------ native backend
    def _try_native(self) -> bool:
        """Load runtime/vk_bridge/vk_bridge.dll and delegate to vkb_dispatch.

        Returns True when the native backend is active; on any failure the
        reason is logged and the existing pure-Python ctypes implementation is
        used instead.
        """
        path = self.native_dll_path
        if not path.is_file():
            self.load_error = f"native DLL not found: {path}"
            self.log.log("VKBRIDGE", f"native backend unavailable ({self.load_error}); "
                                      f"falling back to pure-Python ctypes implementation")
            return False
        try:
            dll = ctypes.CDLL(str(path))
            self.native_dll = dll

            LOG_CB = ctypes.CFUNCTYPE(None, ctypes.c_char_p, ctypes.c_char_p)
            TRAMP_CB = ctypes.CFUNCTYPE(u64, ctypes.c_char_p)
            MEM_READ_CB = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, u64, ctypes.c_void_p, ctypes.c_size_t)
            MEM_WRITE_CB = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, u64, ctypes.c_void_p, ctypes.c_size_t)
            GUEST_ALLOC_CB = ctypes.CFUNCTYPE(u64, u64, u64)

            def on_log(cat, msg):
                c = cat.decode("utf-8", "replace") if isinstance(cat, (bytes, bytearray)) else str(cat or "")
                m = msg.decode("utf-8", "replace") if isinstance(msg, (bytes, bytearray)) else str(msg or "")
                self.log.log(c or "VKBRIDGE", m)

            def on_tramp(name):
                try:
                    nm = name.decode("utf-8", "replace") if isinstance(name, (bytes, bytearray)) else str(name)
                    return int(self.rt.new_thunk("import", nm))
                except Exception as exc:  # noqa: BLE001
                    self.log.log("VKBRIDGE", f"ERROR allocating synthetic guest trampoline: {exc!r}")
                    return 0

            def on_read(ctx, addr, dst, length):
                try:
                    n = int(length)
                    data = self.rt.rd(int(addr), n)
                    if len(data) != n:
                        return 0
                    ctypes.memmove(dst, data, n)
                    return 1
                except Exception:  # noqa: BLE001
                    return 0

            def on_write(ctx, addr, src, length):
                try:
                    n = int(length)
                    data = ctypes.string_at(src, n)
                    self.rt.wr(int(addr), data)
                    return 1
                except Exception:  # noqa: BLE001
                    return 0

            def on_guest_alloc(size, align):
                """Allocate a Unicorn-addressable mirror for vkMapMemory in the guest heap."""
                try:
                    n = int(size)
                    a = int(align) if int(align) > 0 else 16
                    a = max(16, min(a, 65536))
                    a = 1 << (a - 1).bit_length()
                    addr = int(self.rt.alloc(n, a))
                    return addr if addr else 0
                except Exception as exc:  # noqa: BLE001
                    self.log.log("VKBRIDGE", f"ERROR allocating guest memory mirror for vkMapMemory: {exc!r}")
                    return 0

            self._cb_log = LOG_CB(on_log)
            self._cb_tramp = TRAMP_CB(on_tramp)
            self._cb_read = MEM_READ_CB(on_read)
            self._cb_write = MEM_WRITE_CB(on_write)
            self._cb_guest_alloc = GUEST_ALLOC_CB(on_guest_alloc)

            dll.vkb_set_log_callback.argtypes = [LOG_CB]
            dll.vkb_set_log_callback.restype = None
            dll.vkb_set_trampoline_allocator.argtypes = [TRAMP_CB]
            dll.vkb_set_trampoline_allocator.restype = None
            dll.vkb_set_guest_allocator.argtypes = [GUEST_ALLOC_CB]
            dll.vkb_set_guest_allocator.restype = None
            dll.vkb_set_memory_callbacks.argtypes = [MEM_READ_CB, MEM_WRITE_CB, ctypes.c_void_p]
            dll.vkb_set_memory_callbacks.restype = None
            dll.vkb_add_guest_region.argtypes = [u64, u64]
            dll.vkb_add_guest_region.restype = None
            dll.vkb_init.argtypes = [u32, u32]
            dll.vkb_init.restype = ctypes.c_int
            dll.vkb_shutdown.argtypes = []
            dll.vkb_shutdown.restype = None
            dll.vkb_dispatch.argtypes = [ctypes.c_char_p, ctypes.POINTER(u64), u64,
                                         ctypes.c_void_p, u64, u64, ctypes.POINTER(u64)]
            dll.vkb_dispatch.restype = ctypes.c_int
            if hasattr(dll, "vkb_dispatch_args"):
                dll.vkb_dispatch_args.argtypes = [ctypes.c_char_p, ctypes.POINTER(u64), u32, u64,
                                                  ctypes.c_void_p, u64, u64, ctypes.POINTER(u64)]
                dll.vkb_dispatch_args.restype = ctypes.c_int

            dll.vkb_set_log_callback(self._cb_log)
            dll.vkb_set_trampoline_allocator(self._cb_tramp)
            dll.vkb_set_guest_allocator(self._cb_guest_alloc)
            dll.vkb_set_memory_callbacks(self._cb_read, self._cb_write, None)
            region_count = 0
            for reg in self.rt.uc.mem_regions():
                begin, end = int(reg[0]), int(reg[1])
                if end >= begin:
                    dll.vkb_add_guest_region(begin, end - begin + 1)
                    region_count += 1
            # C++ fast guest heap pages live above SENTINEL and are committed
            # directly in a64_jit.dll (not via uc.mem_map), so register the range
            # explicitly for vk_bridge region_ok/raw_write validation.
            fh_range = getattr(self.rt, "_fast_heap_range", None)
            if fh_range is not None:
                dll.vkb_add_guest_region(int(fh_range[0]), int(fh_range[1]))
                region_count += 1
            if dll.vkb_init(1280, 720) != 1:
                self.load_error = "vkb_init returned failure (see VKBRIDGE log lines above)"
                self.log.log("VKBRIDGE", f"native backend init failed ({self.load_error}); "
                                          f"falling back to pure-Python ctypes implementation")
                self.native_dll = None
                return False

            self._vk_dispatch = getattr(dll, "vkb_dispatch", None)
            self._vk_dispatch_args = getattr(dll, "vkb_dispatch_args", None)
            # Native C memory callbacks for vk_bridge raw_read/raw_write: the
            # Dynarmic backend can route guest reads/writes straight to its own
            # page-checked arena accessors without a Python round-trip.
            if os.environ.get("PB_VK_NATIVE_MEM", "1").strip() not in ("", "0"):
                try:
                    mk = getattr(self.rt.uc, "native_vk_mem_callbacks", None)
                    if mk is not None:
                        nr, nw, nctx = mk(MEM_READ_CB, MEM_WRITE_CB)
                        if nr is not None and nw is not None:
                            self._cb_native_read = nr
                            self._cb_native_write = nw
                            dll.vkb_set_memory_callbacks(nr, nw, nctx)
                except Exception as exc:  # noqa: BLE001
                    self.log.log("VKBRIDGE", f"native memory callbacks unavailable ({exc!r}); using Python callbacks")
            self.native = True
            self.available = True
            self.log.log("VKBRIDGE", f"enabled (--enable-vk-bridge): backend=native "
                                     f"({path.name}, guest regions={region_count}); "
                                     f"vk* calls delegated to vkb_dispatch")
            return True
        except Exception as exc:  # noqa: BLE001
            self.load_error = f"{type(exc).__name__}: {exc}"
            self.log.log("VKBRIDGE", f"native backend load/setup failed ({self.load_error}); "
                                      f"falling back to pure-Python ctypes implementation")
            self.native = False
            self.native_dll = None
            return False

    # ------------------------------------------------------------ host setup
    def _configure_host_functions(self) -> None:
        dll = self.dll
        dll.vkEnumerateInstanceVersion.argtypes = [ctypes.POINTER(u32)]
        dll.vkEnumerateInstanceVersion.restype = i32
        dll.vkEnumerateInstanceLayerProperties.argtypes = [ctypes.POINTER(u32), ctypes.POINTER(VkLayerProperties)]
        dll.vkEnumerateInstanceLayerProperties.restype = i32
        dll.vkEnumerateInstanceExtensionProperties.argtypes = [
            ctypes.c_char_p, ctypes.POINTER(u32), ctypes.POINTER(VkExtensionProperties)]
        dll.vkEnumerateInstanceExtensionProperties.restype = i32
        dll.vkCreateInstance.argtypes = [ctypes.POINTER(HInstanceCreateInfo), ctypes.c_void_p, ctypes.POINTER(u64)]
        dll.vkCreateInstance.restype = i32
        dll.vkEnumeratePhysicalDevices.argtypes = [u64, ctypes.POINTER(u32), ctypes.POINTER(u64)]
        dll.vkEnumeratePhysicalDevices.restype = i32
        dll.vkGetPhysicalDeviceProperties.argtypes = [u64, ctypes.POINTER(VkPhysicalDeviceProperties)]
        dll.vkGetPhysicalDeviceProperties.restype = None
        dll.vkGetPhysicalDeviceFeatures.argtypes = [u64, ctypes.POINTER(VkPhysicalDeviceFeatures)]
        dll.vkGetPhysicalDeviceFeatures.restype = None
        dll.vkGetPhysicalDeviceQueueFamilyProperties.argtypes = [
            u64, ctypes.POINTER(u32), ctypes.POINTER(VkQueueFamilyProperties)]
        dll.vkGetPhysicalDeviceQueueFamilyProperties.restype = None
        dll.vkCreateWin32SurfaceKHR.argtypes = [
            u64, ctypes.POINTER(HWin32SurfaceCreateInfoKHR), ctypes.c_void_p, ctypes.POINTER(u64)]
        dll.vkCreateWin32SurfaceKHR.restype = i32
        dll.vkDestroySurfaceKHR.argtypes = [u64, u64, ctypes.c_void_p]
        dll.vkDestroySurfaceKHR.restype = None
        dll.vkDestroyInstance.argtypes = [u64, ctypes.c_void_p]
        dll.vkDestroyInstance.restype = None

    def _host_layer_names(self) -> list[str]:
        try:
            cnt = u32(0)
            res = self.dll.vkEnumerateInstanceLayerProperties(ctypes.byref(cnt), None)
            if res != 0 or cnt.value == 0:
                return []
            buf = (VkLayerProperties * cnt.value)()
            res = self.dll.vkEnumerateInstanceLayerProperties(ctypes.byref(cnt), buf)
            if res not in (VK_SUCCESS, VK_INCOMPLETE):
                return []
            return [buf[i].layerName.decode("utf-8", "replace") for i in range(min(cnt.value, len(buf)))]
        except Exception as exc:  # noqa: BLE001
            self.log.log("VKBRIDGE", f"host vkEnumerateInstanceLayerProperties failed: {exc!r}")
            return []

    def _host_instance_extensions(self, layer_name: bytes | None) -> tuple[int, list[tuple[str, int]]]:
        cnt = u32(0)
        res = self.dll.vkEnumerateInstanceExtensionProperties(layer_name, ctypes.byref(cnt), None)
        if res != 0 or cnt.value == 0:
            return res, []
        buf = (VkExtensionProperties * cnt.value)()
        res = self.dll.vkEnumerateInstanceExtensionProperties(layer_name, ctypes.byref(cnt), buf)
        if res not in (VK_SUCCESS, VK_INCOMPLETE):
            return res, []
        out = [(buf[i].extensionName.decode("utf-8", "replace"), buf[i].specVersion)
               for i in range(min(cnt.value, len(buf)))]
        return res, out

    def _guest_instance_extensions(self, host_exts: list[tuple[str, int]]) -> list[tuple[str, int]]:
        """Present the host list as seen by an Android guest."""
        out: list[tuple[str, int]] = []
        substituted = False
        for name, ver in host_exts:
            if name == "VK_KHR_win32_surface":
                out.append(("VK_KHR_android_surface", ver))  # specVersion 6 on desktop hosts
                substituted = True
            elif name == "VK_KHR_android_surface":
                continue
            else:
                out.append((name, ver))
        if not substituted and "VK_KHR_surface" in [n for n, _ in out]:
            out.append(("VK_KHR_android_surface", 6))
        return out

    # ------------------------------------------------------------ Win32 window
    def _ensure_test_window(self) -> int:
        if self.hwnd:
            return self.hwnd
        try:
            user32 = ctypes.WinDLL("user32", use_last_error=True)
            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
            user32.DefWindowProcW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
            user32.DefWindowProcW.restype = ctypes.c_ssize_t
            user32.RegisterClassExW.argtypes = [ctypes.POINTER(WNDCLASSEXW)]
            user32.RegisterClassExW.restype = wintypes.ATOM
            user32.UnregisterClassW.argtypes = [wintypes.LPCWSTR, wintypes.HINSTANCE]
            user32.UnregisterClassW.restype = wintypes.BOOL
            user32.CreateWindowExW.argtypes = [
                wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD,
                ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                wintypes.HWND, wintypes.HMENU, wintypes.HINSTANCE, wintypes.LPVOID]
            user32.CreateWindowExW.restype = wintypes.HWND
            user32.DestroyWindow.argtypes = [wintypes.HWND]
            user32.DestroyWindow.restype = wintypes.BOOL
            kernel32.GetModuleHandleW.argtypes = [wintypes.LPCWSTR]
            kernel32.GetModuleHandleW.restype = wintypes.HMODULE

            hinst = kernel32.GetModuleHandleW(None)
            if not hinst:
                self.log.log("VKBRIDGE", f"GetModuleHandleW(NULL) failed (err={ctypes.get_last_error()})")
                return 0

            def _wndproc(hwnd, msg, wparam, lparam):
                return user32.DefWindowProcW(hwnd, msg, wparam, lparam)

            self._wndproc = WNDPROC(_wndproc)
            wc = WNDCLASSEXW()
            wc.cbSize = ctypes.sizeof(WNDCLASSEXW)
            wc.style = 0x0002 | 0x0001 | 0x0020  # CS_HREDRAW | CS_VREDRAW | CS_OWNDC
            wc.lpfnWndProc = self._wndproc
            wc.hInstance = hinst
            wc.lpszClassName = self.win_class_name
            atom = user32.RegisterClassExW(ctypes.byref(wc))
            if not atom and ctypes.get_last_error() != 1410:  # ERROR_CLASS_ALREADY_EXISTS
                self.log.log("VKBRIDGE", f"RegisterClassExW failed (err={ctypes.get_last_error()})")
                return 0

            hwnd = user32.CreateWindowExW(
                0, self.win_class_name, "aarch64 VK bridge test window",
                0x00CF0000,  # WS_OVERLAPPEDWINDOW, never shown (hidden test window)
                0, 0, 1280, 720, None, None, hinst, None)
            if not hwnd:
                self.log.log("VKBRIDGE", f"CreateWindowExW failed (err={ctypes.get_last_error()})")
                return 0
            self._user32 = user32
            self.hinstance = int(hinst)
            self.hwnd = int(hwnd)
            self.log.log("VKBRIDGE", f"created hidden Win32 test window hwnd=0x{self.hwnd:x} "
                                      f"hinstance=0x{self.hinstance:x} size=1280x720 class={self.win_class_name}")
            return self.hwnd
        except Exception as exc:  # noqa: BLE001
            self.log.log("VKBRIDGE", f"Win32 test window creation failed: {exc!r}")
            return 0

    # ------------------------------------------------------------ guest memory helpers
    def _read_cstr(self, addr: int, maxlen: int = 4096) -> str:
        if not addr:
            return ""
        out = bytearray()
        while len(out) < maxlen:
            chunk = self.rt.rd(addr + len(out), min(64, maxlen - len(out)))
            if not chunk:
                break
            z = chunk.find(b"\x00")
            if z >= 0:
                out += chunk[:z]
                break
            out += chunk
        return bytes(out).decode("utf-8", "replace")

    def _read_str_list(self, ptr: int, count: int) -> list[str]:
        if not ptr or count <= 0:
            return []
        out: list[str] = []
        for i in range(min(count, 256)):
            p = self.rt.rd64(ptr + 8 * i)
            out.append(self._read_cstr(p))
        return out

    def _walk_pnext(self, ptr: int) -> list[str]:
        out: list[str] = []
        seen: set[int] = set()
        for _ in range(16):
            if not ptr or ptr in seen:
                break
            seen.add(ptr)
            try:
                st = self.rt.rd32(ptr)
                nxt = self.rt.rd64(ptr + 8)
            except Exception:  # noqa: BLE001
                out.append("unreadable")
                break
            out.append(f"sType={st}")
            ptr = nxt
        return out

    def _log_call(self, name: str, args: list[int], lr: int, tail: str,
                  limit: int = 0, key: str | None = None) -> None:
        raw = ", ".join(f"x{i}=0x{args[i]:x}" for i in range(6))
        self.log.log("VULKAN", f"{name}({raw}) lr=0x{lr:x} {tail}", limit, key or name)

    # ------------------------------------------------------------ dispatch
    def call(self, name: str, args: list[int], lr: int) -> int:
        """Handle one imported vk* thunk call; returns the guest x0 value."""
        names = self.call_names
        names[name] = names.get(name, 0) + 1
        if getattr(self, "_vk_lr_on", None) is None:
            import os as _os
            self._vk_lr_on = _os.environ.get("PB_VK_LR", "").strip() not in ("", "0")
            self._vk_lr_hist = {}
            self._vk_lr_next = {}
        if self._vk_lr_on:
            import time as _t
            rva = (lr - 0x40000000) if 0x40000000 <= lr < 0x50000000 else lr
            h = self._vk_lr_hist.get(name)
            if h is None:
                h = self._vk_lr_hist[name] = {}
            h[rva] = h.get(rva, 0) + 1
            now = _t.time()
            if now >= self._vk_lr_next.get(name, 0.0):
                self._vk_lr_next[name] = now + 20.0
                top = sorted(h.items(), key=lambda kv: -kv[1])[:8]
                tot = sum(h.values())
                self.log.log("VKLR", f"{name} total={tot} top_lr_rva: "
                                     + ", ".join(f"0x{k:x}:{v}" for k, v in top))
        if self.native:
            try:
                argc = len(args)
                if argc > 16:
                    argc = 16
                n = argc if argc > 8 else 8
                nb = self._vk_name_bytes.get(name)
                if nb is None:
                    nb = name.encode("utf-8")
                    self._vk_name_bytes[name] = nb
                atype = self._vk_arr_types.get(n)
                if atype is None:
                    atype = u64 * n
                    self._vk_arr_types[n] = atype
                if argc == n:
                    arr = atype(*args)
                elif argc < n:
                    arr = atype(*args, *([0] * (n - argc)))
                else:
                    arr = atype(*args[:n])
                out = self._vk_out
                out.value = 0
                lrv = lr & 0xFFFFFFFFFFFFFFFF
                da = self._vk_dispatch_args
                if da is not None:
                    rc = da(nb, arr, argc, lrv, None, 0, 0, self._vk_out_ref)
                else:
                    rc = self._vk_dispatch(nb, arr, lrv, None, 0, 0, self._vk_out_ref)
                if rc != 0:
                    self.log.log("VKBRIDGE", f"ERROR native vkb_dispatch({name}) returned status {rc}")
                    return VK_ERROR_INITIALIZATION_FAILED & 0xFFFFFFFF
                return out.value & 0xFFFFFFFF
            except Exception as exc:  # noqa: BLE001
                tb = traceback.format_exc().splitlines()
                self.log.log("VKBRIDGE", f"ERROR while calling native vkb_dispatch({name}): {exc!r} "
                                         f"({tb[-1] if tb else ''})")
                return VK_ERROR_INITIALIZATION_FAILED & 0xFFFFFFFF
        try:
            if not self.available:
                self._log_call(name, args, lr,
                               f"-> VK_ERROR_INITIALIZATION_FAILED(-1) [vk_bridge unavailable: {self.load_error}]",
                               5, "unavail:" + name)
                return VK_ERROR_INITIALIZATION_FAILED & 0xFFFFFFFF
            fn = HANDLERS.get(name)
            if fn is None:
                res = self._unknown(name, args, lr)
            else:
                res = fn(self, name, args, lr)
            return int(res) & 0xFFFFFFFF
        except Exception as exc:  # noqa: BLE001
            tb = traceback.format_exc().splitlines()
            self.log.log("VKBRIDGE", f"ERROR while handling {name}: {exc!r} ({tb[-1] if tb else ''})")
            return VK_ERROR_INITIALIZATION_FAILED & 0xFFFFFFFF

    def _unknown(self, name: str, args: list[int], lr: int) -> int:
        self.unknown_names.add(name)
        raw = ", ".join(f"x{i}=0x{args[i]:x}" for i in range(8))
        if name in POINTER_RETURNING:
            self.log.log("VULKAN", f"{name}({raw}) lr=0x{lr:x} -> NULL (pointer return; not implemented in vk_bridge)",
                         20, "unknown:" + name)
            return 0
        if name in VOID_RETURNING:
            self.log.log("VULKAN", f"{name}({raw}) lr=0x{lr:x} -> void (not implemented in vk_bridge)",
                         20, "unknown:" + name)
            return 0
        self.log.log("VULKAN", f"{name}({raw}) lr=0x{lr:x} -> VK_ERROR_EXTENSION_NOT_PRESENT(-7) "
                               "(not implemented in vk_bridge)", 20, "unknown:" + name)
        return VK_ERROR_EXTENSION_NOT_PRESENT

    # ------------------------------------------------------------ translated entry points
    def _vk_enumerate_instance_version(self, name: str, a: list[int], lr: int) -> int:
        if not a[0]:
            self._log_call(name, a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [pApiVersion is NULL]")
            return VK_ERROR_INITIALIZATION_FAILED
        ver = u32(0)
        res = self.dll.vkEnumerateInstanceVersion(ctypes.byref(ver))
        if res == VK_SUCCESS:
            self.rt.wr32(a[0], ver.value)
        self._log_call(name, a, lr, f"-> {_res_name(res)}; apiVersion={_fmt_version(ver.value)} [bridge]")
        return res

    def _vk_enumerate_instance_extensions(self, name: str, a: list[int], lr: int) -> int:
        layer = self._read_cstr(a[0]) if a[0] else None
        if not a[1]:
            self._log_call(name, a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [pPropertyCount is NULL]")
            return VK_ERROR_INITIALIZATION_FAILED
        res, host_exts = self._host_instance_extensions(layer.encode() if layer is not None else None)
        if res != VK_SUCCESS:
            self._log_call(name, a, lr, f"-> {_res_name(res)} [layer={layer!r}] [bridge]")
            return res
        entries = self._guest_instance_extensions(host_exts) if layer is None else host_exts
        pcount, pprops = a[1], a[2]
        if not pprops:
            self.rt.wr32(pcount, len(entries))
            self._log_call(name, a, lr, f"-> VK_SUCCESS; count={len(entries)} "
                                        f"[guest view: {'VK_KHR_android_surface' in [e[0] for e in entries]}] [bridge]")
            return VK_SUCCESS
        cap = self.rt.rd32(pcount)
        n = min(cap, len(entries))
        for i in range(n):
            entry = VkExtensionProperties()
            entry.extensionName = entries[i][0].encode("utf-8")[:255]
            entry.specVersion = entries[i][1]
            self.rt.wr(pprops + i * ctypes.sizeof(VkExtensionProperties),
                       ctypes.string_at(ctypes.byref(entry), ctypes.sizeof(entry)))
        self.rt.wr32(pcount, n)
        out_res = VK_SUCCESS if n == len(entries) else VK_INCOMPLETE
        self._log_call(name, a, lr, f"-> {_res_name(out_res)}; wrote {n}/{len(entries)} entries "
                                    f"(capacity={cap}, layer={layer!r}) [bridge]")
        return out_res

    def _vk_create_instance(self, name: str, a: list[int], lr: int) -> int:
        pcreate, palloc, pinst = a[0], a[1], a[2]
        if not pcreate or not pinst:
            self._log_call(name, a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL createInfo or pInstance]")
            return VK_ERROR_INITIALIZATION_FAILED
        ci = VkInstanceCreateInfo.from_buffer_copy(self.rt.rd(pcreate, ctypes.sizeof(VkInstanceCreateInfo)))
        layers = self._read_str_list(ci.ppEnabledLayerNames, ci.enabledLayerCount)
        exts = self._read_str_list(ci.ppEnabledExtensionNames, ci.enabledExtensionCount)
        pnext_types = self._walk_pnext(ci.pNext)

        app_bytes_name = b""
        engine_bytes = b""
        gapp = None
        if ci.pApplicationInfo:
            gapp = VkApplicationInfo.from_buffer_copy(
                self.rt.rd(ci.pApplicationInfo, ctypes.sizeof(VkApplicationInfo)))
            app_bytes_name = self._read_cstr(gapp.pApplicationName).encode("utf-8")
            engine_bytes = self._read_cstr(gapp.pEngineName).encode("utf-8")

        self.log.log("VKBRIDGE", f"vkCreateInstance guest input: sType={ci.sType} flags=0x{ci.flags:x} "
                                  f"app=<set, {len(app_bytes_name)} bytes> appVersion={gapp.applicationVersion if gapp else 0} "
                                  f"engine=<set, {len(engine_bytes)} bytes> engineVersion={gapp.engineVersion if gapp else 0} "
                                  f"apiVersion={_fmt_version(gapp.apiVersion if gapp else 0)} "
                                  f"layers={layers} extensions={exts} pNext=[{', '.join(pnext_types)}]")
        if palloc:
            self.log.log("VKBRIDGE", f"vkCreateInstance: guest pAllocator=0x{palloc:x} ignored (host callbacks cannot be marshalled)")

        host_layers = list(layers)
        if self.validation_available:
            if VALIDATION_LAYER not in host_layers:
                host_layers.append(VALIDATION_LAYER)
                self.log.log("VKBRIDGE", f"vkCreateInstance: enabled available validation layer {VALIDATION_LAYER}")
        else:
            self.log.log("VKBRIDGE", f"vkCreateInstance: validation layer {VALIDATION_LAYER} unavailable; continuing without it")

        host_exts: list[str] = []
        changes: list[str] = []
        for e in exts:
            if e == "VK_KHR_android_surface":
                if "VK_KHR_win32_surface" not in host_exts:
                    host_exts.append("VK_KHR_win32_surface")
                changes.append("VK_KHR_android_surface -> VK_KHR_win32_surface")
            else:
                host_exts.append(e)
        # The prototype creates a Win32 surface from vkCreateAndroidSurfaceKHR,
        # so the corresponding surface extensions must be enabled on the host.
        for needed in ("VK_KHR_surface", "VK_KHR_win32_surface"):
            if needed not in host_exts and needed in self.host_ext_names:
                host_exts.insert(0, needed)
                changes.append(f"+{needed}")
        if changes:
            self.log.log("VKBRIDGE", f"vkCreateInstance: extension translation: {changes}; host extensions={host_exts}")

        missing = [e for e in host_exts if e not in self.host_ext_names]
        if missing:
            self.log.log("VKBRIDGE", f"vkCreateInstance: WARNING host lacks requested extensions {missing}; "
                                      "letting the host loader answer")

        h_app = HApplicationInfo()
        app_ptr = None
        if gapp is not None:
            h_app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO
            h_app.pNext = None
            h_app.pApplicationName = app_bytes_name or None
            h_app.applicationVersion = gapp.applicationVersion
            h_app.pEngineName = engine_bytes or None
            h_app.engineVersion = gapp.engineVersion
            h_app.apiVersion = gapp.apiVersion
            app_ptr = ctypes.pointer(h_app)

        layer_bytes = [s.encode("utf-8") for s in host_layers]
        ext_bytes = [s.encode("utf-8") for s in host_exts]
        layer_arr = (ctypes.c_char_p * len(layer_bytes))(*layer_bytes) if layer_bytes else None
        ext_arr = (ctypes.c_char_p * len(ext_bytes))(*ext_bytes) if ext_bytes else None

        h_ci = HInstanceCreateInfo()
        h_ci.sType = ci.sType or VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
        h_ci.pNext = None  # guest pNext chain (host callback structs) is not forwarded
        h_ci.flags = ci.flags
        h_ci.pApplicationInfo = app_ptr
        h_ci.enabledLayerCount = len(layer_bytes)
        h_ci.ppEnabledLayerNames = ctypes.cast(layer_arr, ctypes.POINTER(ctypes.c_char_p)) if layer_arr is not None else None
        h_ci.enabledExtensionCount = len(ext_bytes)
        h_ci.ppEnabledExtensionNames = ctypes.cast(ext_arr, ctypes.POINTER(ctypes.c_char_p)) if ext_arr is not None else None

        inst = u64(0)
        res = self.dll.vkCreateInstance(ctypes.byref(h_ci), None, ctypes.byref(inst))
        if res == VK_SUCCESS and inst.value:
            self.rt.wr64(pinst, inst.value)
            self.instance = int(inst.value)
        self._log_call(name, a, lr,
                       f"-> {_res_name(res)}; host VkInstance=0x{inst.value:x} enabled_layers={host_layers} "
                       f"enabled_extensions={host_exts} [bridge]")
        return res

    def _vk_enumerate_physical_devices(self, name: str, a: list[int], lr: int) -> int:
        instance, pcount, pdevs = a[0], a[1], a[2]
        if not instance or not pcount:
            self._log_call(name, a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL instance or pPhysicalDeviceCount]")
            return VK_ERROR_INITIALIZATION_FAILED
        if not pdevs:
            cnt = u32(0)
            res = self.dll.vkEnumeratePhysicalDevices(instance, ctypes.byref(cnt), None)
            if res == VK_SUCCESS:
                self.rt.wr32(pcount, cnt.value)
            self._log_call(name, a, lr, f"-> {_res_name(res)}; host physical device count={cnt.value} [bridge]")
            return res
        cap = self.rt.rd32(pcount)
        buf = (u64 * max(cap, 1))()
        cnt = u32(cap)
        res = self.dll.vkEnumeratePhysicalDevices(
            instance, ctypes.byref(cnt), buf if cap > 0 else None)
        if res not in (VK_SUCCESS, VK_INCOMPLETE):
            self._log_call(name, a, lr, f"-> {_res_name(res)} (capacity={cap}) [bridge]")
            return res
        written = min(cnt.value, cap)
        for i in range(written):
            self.rt.wr64(pdevs + 8 * i, int(buf[i]))
        self.rt.wr32(pcount, written)
        self.physical_devices = [int(buf[i]) for i in range(written)]
        self._log_call(name, a, lr,
                       f"-> {_res_name(res)}; wrote {written} physical device(s) "
                       f"{[hex(h) for h in self.physical_devices]} (capacity={cap}) [bridge]")
        for h in self.physical_devices[:4]:
            try:
                props = VkPhysicalDeviceProperties()
                self.dll.vkGetPhysicalDeviceProperties(h, ctypes.byref(props))
                self.log.log("VKBRIDGE", f"host physical device 0x{h:x}: name={props.deviceName.decode('utf-8', 'replace')!r} "
                                          f"type={props.deviceType} apiVersion={_fmt_version(props.apiVersion)} "
                                          f"driverVersion=0x{props.driverVersion:x} vendorID=0x{props.vendorID:x} "
                                          f"deviceID=0x{props.deviceID:x}")
            except Exception as exc:  # noqa: BLE001
                self.log.log("VKBRIDGE", f"could not query properties for device 0x{h:x}: {exc!r}")
        return res

    def _vk_get_physical_device_properties(self, name: str, a: list[int], lr: int) -> int:
        phys, pprops = a[0], a[1]
        if not phys or not pprops:
            self._log_call(name, a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pProperties]")
            return VK_ERROR_INITIALIZATION_FAILED
        props = VkPhysicalDeviceProperties()
        self.dll.vkGetPhysicalDeviceProperties(phys, ctypes.byref(props))
        self.rt.wr(pprops, ctypes.string_at(ctypes.byref(props), ctypes.sizeof(props)))
        pname = props.deviceName.decode("utf-8", "replace")
        self._log_call(name, a, lr,
                       f"-> void; copied {ctypes.sizeof(props)} bytes: deviceName={pname!r} deviceType={props.deviceType} "
                       f"apiVersion={_fmt_version(props.apiVersion)} driverVersion=0x{props.driverVersion:x} "
                       f"vendorID=0x{props.vendorID:x} deviceID=0x{props.deviceID:x} "
                       f"maxImageDimension2D={props.limits.maxImageDimension2D} "
                       f"maxPushConstantsSize={props.limits.maxPushConstantsSize} [bridge]")
        return 0

    def _vk_get_physical_device_features(self, name: str, a: list[int], lr: int) -> int:
        phys, pfeat = a[0], a[1]
        if not phys or not pfeat:
            self._log_call(name, a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pFeatures]")
            return VK_ERROR_INITIALIZATION_FAILED
        feats = VkPhysicalDeviceFeatures()
        self.dll.vkGetPhysicalDeviceFeatures(phys, ctypes.byref(feats))
        self.rt.wr(pfeat, ctypes.string_at(ctypes.byref(feats), ctypes.sizeof(feats)))
        enabled = [n for n in FEATURE_NAMES if getattr(feats, n)]
        self._log_call(name, a, lr,
                       f"-> void; copied {ctypes.sizeof(feats)} bytes: {len(enabled)}/55 enabled: {enabled} [bridge]")
        return 0

    def _vk_get_physical_device_queue_family_properties(self, name: str, a: list[int], lr: int) -> int:
        phys, pcount, pprops = a[0], a[1], a[2]
        if not phys or not pcount:
            self._log_call(name, a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL handle or pQueueFamilyPropertyCount]")
            return VK_ERROR_INITIALIZATION_FAILED
        if not pprops:
            cnt = u32(0)
            self.dll.vkGetPhysicalDeviceQueueFamilyProperties(phys, ctypes.byref(cnt), None)
            self.rt.wr32(pcount, cnt.value)
            self._log_call(name, a, lr, f"-> void; count={cnt.value} [bridge]")
            return 0
        cap = self.rt.rd32(pcount)
        buf = (VkQueueFamilyProperties * max(cap, 1))()
        cnt = u32(cap)
        self.dll.vkGetPhysicalDeviceQueueFamilyProperties(phys, ctypes.byref(cnt), buf if cap > 0 else None)
        written = min(cnt.value, cap)
        if written:
            self.rt.wr(pprops, ctypes.string_at(ctypes.addressof(buf), written * ctypes.sizeof(VkQueueFamilyProperties)))
        self.rt.wr32(pcount, written)
        fams = []
        for i in range(written):
            f = buf[i]
            fams.append(f"{{flags=0x{f.queueFlags:x} queues={f.queueCount} timestampBits={f.timestampValidBits} "
                        f"granularity={f.minImageTransferGranularity.width}x{f.minImageTransferGranularity.height}x"
                        f"{f.minImageTransferGranularity.depth}}}")
        self._log_call(name, a, lr,
                       f"-> void; wrote {written} queue family/families (capacity={cap}): [{', '.join(fams)}] [bridge]")
        return 0

    def _vk_create_android_surface(self, name: str, a: list[int], lr: int) -> int:
        instance, pci, palloc, psurf = a[0], a[1], a[2], a[3]
        if not instance or not psurf:
            self._log_call(name, a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [NULL instance or pSurface]")
            return VK_ERROR_INITIALIZATION_FAILED
        guest_window = 0
        if pci:
            try:
                gci = VkAndroidSurfaceCreateInfoKHR.from_buffer_copy(
                    self.rt.rd(pci, ctypes.sizeof(VkAndroidSurfaceCreateInfoKHR)))
                guest_window = gci.window
                self.log.log("VKBRIDGE", f"vkCreateAndroidSurfaceKHR guest info: sType={gci.sType} flags=0x{gci.flags:x} "
                                          f"ANativeWindow=0x{guest_window:x} (guest native window is not used)")
            except Exception as exc:  # noqa: BLE001
                self.log.log("VKBRIDGE", f"vkCreateAndroidSurfaceKHR: could not read guest createInfo: {exc!r}")
        if palloc:
            self.log.log("VKBRIDGE", f"vkCreateAndroidSurfaceKHR: guest pAllocator=0x{palloc:x} ignored")
        hwnd = self._ensure_test_window()
        if not hwnd:
            self._log_call(name, a, lr, "-> VK_ERROR_INITIALIZATION_FAILED(-1) [no Win32 test window]")
            return VK_ERROR_INITIALIZATION_FAILED
        h_ci = HWin32SurfaceCreateInfoKHR()
        h_ci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR
        h_ci.pNext = None
        h_ci.flags = 0
        h_ci.hinstance = ctypes.c_void_p(self.hinstance)
        h_ci.hwnd = ctypes.c_void_p(hwnd)
        surface = u64(0)
        res = self.dll.vkCreateWin32SurfaceKHR(instance, ctypes.byref(h_ci), None, ctypes.byref(surface))
        if res == VK_SUCCESS and surface.value:
            self.rt.wr64(psurf, surface.value)
            self.surfaces.append((instance, int(surface.value)))
        self._log_call(name, a, lr,
                       f"-> substituted host vkCreateWin32SurfaceKHR(instance=0x{instance:x}, hwnd=0x{hwnd:x}, "
                       f"hinstance=0x{self.hinstance:x}) -> {_res_name(res)}; VkSurfaceKHR=0x{surface.value:x} [bridge]")
        return res

    # ------------------------------------------------------------ shutdown / report
    def close(self) -> None:
        if self.closed:
            return
        self.closed = True
        try:
            if self.native and self.native_dll is not None:
                try:
                    self.native_dll.vkb_shutdown()
                except Exception as exc:  # noqa: BLE001
                    self.log.log("VKBRIDGE", f"ERROR during native bridge shutdown: {exc!r}")
                self.native = False
                # vkb_shutdown logs the native SUMMARY lines including proc queries.
                return
            if self.available:
                for instance, surface in self.surfaces:
                    try:
                        self.dll.vkDestroySurfaceKHR(instance, surface, None)
                    except Exception:  # noqa: BLE001
                        pass
                if self.instance:
                    try:
                        self.dll.vkDestroyInstance(self.instance, None)
                    except Exception:  # noqa: BLE001
                        pass
                if self.hwnd and self._user32 is not None:
                    try:
                        self._user32.DestroyWindow(self.hwnd)
                        self._user32.UnregisterClassW(self.win_class_name, self.hinstance)
                    except Exception:  # noqa: BLE001
                        pass
            calls = ", ".join(f"{k} x{v}" for k, v in sorted(self.call_names.items(), key=lambda kv: (-kv[1], kv[0])))
            total = sum(self.call_names.values())
            self.log.log("VKBRIDGE", f"SUMMARY: {total} vk* calls through the bridge over {len(self.call_names)} distinct functions: {calls or '(none)'}")
            self.log.log("VKBRIDGE", f"SUMMARY: host VkInstance={'created' if self.instance else 'not created'}; "
                                      f"hidden Win32 window={'created' if self.hwnd else 'not created'}; "
                                      f"Win32 surfaces created={len(self.surfaces)}; "
                                      f"unimplemented vk* functions hit ({len(self.unknown_names)}): {sorted(self.unknown_names)}")
        except Exception as exc:  # noqa: BLE001
            self.log.log("VKBRIDGE", f"ERROR during bridge shutdown: {exc!r}")


# FROZEN fallback handler set (8 entries). Do not extend — see the module
# docstring. New vk* entry points belong in runtime/vk_bridge/vk_bridge.cpp.
HANDLERS = {
    "vkEnumerateInstanceVersion": VulkanBridge._vk_enumerate_instance_version,
    "vkEnumerateInstanceExtensionProperties": VulkanBridge._vk_enumerate_instance_extensions,
    "vkCreateInstance": VulkanBridge._vk_create_instance,
    "vkEnumeratePhysicalDevices": VulkanBridge._vk_enumerate_physical_devices,
    "vkGetPhysicalDeviceProperties": VulkanBridge._vk_get_physical_device_properties,
    "vkGetPhysicalDeviceFeatures": VulkanBridge._vk_get_physical_device_features,
    "vkGetPhysicalDeviceQueueFamilyProperties": VulkanBridge._vk_get_physical_device_queue_family_properties,
    "vkCreateAndroidSurfaceKHR": VulkanBridge._vk_create_android_surface,
}
