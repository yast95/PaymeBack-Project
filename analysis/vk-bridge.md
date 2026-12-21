# Opt-in Vulkan bridge: native DLL backend (disabled by default)

Date: 2026-12-21
Base commit: `5365961` (runtime prototype commit); current tree based on `752d56f`
Scope: `runtime/vk_bridge/vk_bridge.cpp` + `runtime/vk_bridge/build.bat` (x64 DLL),
`runtime/vk_bridge.py` (native delegation with Python fallback), and the existing 12-line
`runtime/a64runtime.py` hook behind `--enable-vk-bridge` (default `False`).
Evidence logs: `analysis/vk_bridge_run.log` (flag on, `--call all --timeout 25`, 290 lines) and
`analysis/native_runtime.log` (flag off, `--call all --timeout 25`, 253 lines); local absolute
project paths are redacted to `<project-root>`.

## Result

- `runtime/vk_bridge/build.bat` builds `runtime/vk_bridge/vk_bridge.dll` (402,944 bytes in this
  build) with MSVC 14.51 x64 (`/O2 /EHsc /std:c++17 /W3`) with **zero warnings**. The DLL loads
  the host `vulkan-1.dll` dynamically with `LoadLibraryA` / `GetProcAddress`; no Vulkan SDK,
  emulator or system change is required.
- **29 translated entry points** (24 of the 93 `vk*` symbols the game imports, plus 5 negotiation
  helpers). The current increment completed the format, swapchain and GPU-memory set:
  `vkGetPhysicalDeviceFormatProperties`, `vkGetPhysicalDeviceMemoryProperties`,
  `vkCreateSwapchainKHR`, `vkGetSwapchainImagesKHR`, `vkDestroySwapchainKHR`,
  `vkAllocateMemory`, `vkFreeMemory`, `vkMapMemory`, `vkUnmapMemory`,
  `vkFlushMappedMemoryRanges`, `vkInvalidateMappedMemoryRanges` and the clean
  `vkGetDeviceFaultInfoEXT` stub.
- **Bridge-enabled run (`--enable-vk-bridge`):** exit 0, 290 log lines, backend
  `native vk_bridge.dll`, **20 `vk*` calls over 11 distinct functions, 0 unimplemented `vk*`
  functions hit**. Host `VkInstance`, hidden Win32 window, 1 Win32 surface, 1 host `VkDevice`
  and 1 synthetic proc trampoline (`vkGetDeviceFaultInfoEXT`) were created. All four
  `vkGetPhysicalDeviceFormatProperties` queries now return the real host `VkFormatProperties`
  (12 bytes copied per call). The engine then takes its own graphics-init failure path:
  `ANDROID_ShowUnsupportedDevice(I)V`, then `while (1) sleep(1);`.
- **First wall reached:** the engine's own device/format validation after the four format
  queries, not a missing `vk*` translation. The new memory and swapchain handlers were not
  called by the engine in this run (the final summary records `memory-properties queries=0;
  swapchains created=0; memory allocations created=0; mappings=0; flushes=0; fault-info calls=0`)
  because the engine stops before creating a swapchain or device memory; they are covered by the
  native self-test instead. See "Limits and next increment".
- **Without the flag, behaviour is strictly unchanged:** `vkCreateInstance` still returns
  `VK_ERROR_INCOMPATIBLE_DRIVER (-9)`, `vk_bridge.py` is never imported, and the flag-off log has
  253 lines with no `[VKBRIDGE]` line. After normalising timing fields, its 249 non-summary lines
  are identical to the pre-change baseline; the final summary reports 84 distinct import symbols
  and 288 calls.
- If `runtime/vk_bridge/vk_bridge.dll` is missing or fails to load/init, `runtime/vk_bridge.py`
  logs the exact reason and automatically falls back to the existing pure-Python ctypes
  implementation (8 early handlers). The DLL is optional, not a build prerequisite for the
  runtime.

## Architecture

```
runtime/a64runtime.py  (unchanged flag-off path)
        |  --enable-vk-bridge only
        v
runtime/vk_bridge.py   (ctypes.CDLL of the optional DLL)
        |  vkb_dispatch(name, args[8], lr, guest_mem, guest_base, guest_size, out_ret)
        v
runtime/vk_bridge/vk_bridge.dll  (C++ x64, user mode)
        |  LoadLibraryA("vulkan-1.dll") + GetProcAddress
        v
host vulkan-1.dll  ->  NVIDIA GeForce GTX 1650
```

### DLL C API

| Export | Purpose |
|---|---|
| `vkb_init(uint32_t width, uint32_t height)` | loads host Vulkan, creates a hidden 1280x720 Win32 window, probes host layers/extensions and validation-layer availability |
| `vkb_shutdown(void)` | destroys tracked host swapchains, unmaps and frees tracked host allocations, then destroys host devices, Win32 surfaces, the host instance and the hidden window; logs the summary counters and resets bridge state |
| `vkb_dispatch(const char* name, const uint64_t args[8], uint64_t lr, void* guest_mem, uint64_t guest_base, uint64_t guest_size, uint64_t* out_ret)` | translates guest pointers and executes one native Vulkan call |
| `vkb_set_log_callback` | Python logging callback |
| `vkb_set_trampoline_allocator` | Python allocator for synthetic guest-space proc addresses |
| `vkb_set_guest_allocator` | Python allocator (`size`, `align` -> guest address) for `vkMapMemory` guest mirrors, backed by `Runtime.alloc` in the existing guest heap |
| `vkb_set_memory_callbacks`, `vkb_add_guest_region` | sparse guest memory read/write callbacks and region validation |

### Guest memory without remapping

The runtime's Unicorn memory is sparse (stub, TLS, fake-object, image, heap, stack and sentinel
regions). The DLL therefore supports two modes:

1. A flat host-visible guest buffer passed as `guest_mem/guest_base/guest_size` (kept for a
   future contiguous mapping).
2. **Used here:** Python registers `uc.mem_regions()` with `vkb_add_guest_region` and installs
   `vkb_set_memory_callbacks`, whose callbacks call `Runtime.rd` / `Runtime.wr`. The DLL reads
   and writes guest structures through these callbacks and validates every access against the
   registered regions. No Unicorn mapping is changed, so the flag-off path and the existing
   runtime are untouched.

### Guest mirrors for `vkMapMemory`

A raw x64 host mapping pointer can never be returned into Unicorn, so mapped device memory is
served through a guest-heap mirror:

- Python registers `vkb_set_guest_allocator`; the callback calls `Runtime.alloc(size, align)` in
  the existing guest heap (`0x50000000`..`0x5fffffff`, 256 MB) and returns 0 on failure.
- `vkMapMemory` maps the whole host allocation internally
  (`vkMapMemory(dev, mem, 0, allocationSize, flags, &host_ptr)`) and keeps `host_ptr` inside the
  DLL (logged as "not exposed"). It allocates a mirror for the requested `offset/size` window
  (`VK_WHOLE_SIZE` means `allocationSize - offset`), copies host -> guest through the write
  callback, and writes the mirror address to guest `ppData`. Double maps and out-of-range
  requests return `VK_ERROR_MEMORY_MAP_FAILED (-5)`; a missing allocator or exhausted heap
  returns `VK_ERROR_OUT_OF_HOST_MEMORY (-1)` and rolls back a newly created host mapping.
- `vkFlushMappedMemoryRanges` validates every range against the tracked allocation and mapped
  window, copies guest mirror -> host mapping through the read callback, then calls the host
  flush. `vkInvalidateMappedMemoryRanges` calls the host invalidate, then copies host -> guest.
  Ranges that refer to unmapped memory are rejected with `VK_ERROR_MEMORY_MAP_FAILED (-5)`.
- `vkUnmapMemory` syncs guest mirror -> host, calls host `vkUnmapMemory`, and returns the mirror
  block to an internal size-class pool for reuse. `vkFreeMemory` performs the same sync/unmap
  when the allocation is still mapped, releases the mirror, and frees the host memory.
- `vkb_shutdown` unmaps and frees any live tracked allocations and destroys live tracked
  swapchains before destroying devices. Mirror blocks are only reused inside the process; the
  bump-allocated guest heap is not reclaimed, matching `Runtime.alloc` semantics.

### Synthetic proc addresses

`vkGetDeviceProcAddr` and `vkGetInstanceProcAddr` never return raw x64 host pointers. For every
requested `vk*` name the DLL calls the Python trampoline allocator, which uses
`Runtime.new_thunk("import", name)`. The returned address is inside the guest STUB range, is
cached per name in the DLL, and routes back through the existing `_h_import` hook to
`VulkanBridge.call` with the exact requested name. Invalid handles or non-`vk*` names return
`NULL`.

### pNext translation

The DLL walks a guest pNext chain by reading the 32-bit `sType` at `+0` and the 64-bit `pNext`
at `+8`. Structs with a known identical layout are copied into host memory and re-linked;
currently `VkPhysicalDeviceFeatures2` (240 bytes, sType `1000059000`). Unknown sTypes are logged
and dropped while the walk continues. In the observed run the engine passed sType `1000341000`
(`VkPhysicalDeviceFaultFeaturesEXT`) on `vkCreateDevice`; it was logged and dropped, and the
host device was still created successfully. Guest pNext chains on `vkCreateSwapchainKHR` and
`vkAllocateMemory` are likewise walked, logged and dropped.

## Build

```
runtime\vk_bridge\build.bat
```

`build.bat` tries, in order: `cl` already on `PATH`; `vswhere.exe`; known Visual Studio 18
BuildTools and 2022 locations (`vcvars64.bat`); then `g++`; then `clang++`. It builds an x64
`vk_bridge.dll` next to the source and fails loudly with the compiler output if no toolchain or
compilation succeeds. The last MSVC build (`runtime/vk_bridge/build.log`) contains only the
`vk_bridge.cpp` compile line and the `.lib`/`.exp` link line, with no warnings. Local binaries,
object files and `build.log` are ignored by `runtime/vk_bridge/.gitignore`; the source and build
script are the tracked artefacts.

## Implemented functions

All structure sizes are asserted with `static_assert` at compile time against the x64 Vulkan
ABI: `VkApplicationInfo` 48, `VkInstanceCreateInfo` 64, `VkLayerProperties` 520,
`VkExtensionProperties` 260, `VkSurfaceCapabilitiesKHR` 52, `VkSurfaceFormatKHR` 8,
`VkDeviceQueueCreateInfo` 40, `VkDeviceCreateInfo` 72, `VkPhysicalDeviceFeatures` 220,
`VkPhysicalDeviceFeatures2` 240, `VkPhysicalDeviceLimits` 504,
`VkPhysicalDeviceSparseProperties` 20, `VkPhysicalDeviceProperties` 824,
`VkQueueFamilyProperties` 24, `VkAndroidSurfaceCreateInfoKHR` 32,
`VkWin32SurfaceCreateInfoKHR` 40, `VkFormatProperties` 12, `VkMemoryType` 8, `VkMemoryHeap` 16,
`VkPhysicalDeviceMemoryProperties` 520, `VkSwapchainCreateInfoKHR` 104 (plus the guest view
`GSwapchainCreateInfoKHR` 104), `VkMemoryAllocateInfo` 32 (guest view 32),
`VkMappedMemoryRange` 40 (guest view 40), `VkDeviceFaultCountsEXT` 32 and
`VkDeviceFaultInfoEXT` 296, plus key offsets (`pNext`, extension lists, features,
limits/sparse properties, memory-property heap count/heaps, swapchain surface/queue indices/
oldSwapchain, allocation size/type index, mapped-range memory/offset/size, fault-info
description/address infos).

| Function | Translation |
|---|---|
| `vkEnumerateInstanceVersion` | host call; writes 32-bit version to guest `pApiVersion` |
| `vkEnumerateInstanceExtensionProperties` | count pass, then 260-byte entries; guest view replaces host `VK_KHR_win32_surface` with `VK_KHR_android_surface`; short buffer returns `VK_INCOMPLETE` |
| `vkCreateInstance` | parses guest `VkInstanceCreateInfo` / `VkApplicationInfo`; substitutes `VK_KHR_android_surface` -> `VK_KHR_win32_surface`, ensures `VK_KHR_surface`; appends `VK_LAYER_KHRONOS_validation` only if present; writes host instance |
| `vkCreateAndroidSurfaceKHR` | builds `VkWin32SurfaceCreateInfoKHR` on the internal hidden HWND and calls host `vkCreateWin32SurfaceKHR`; writes host surface |
| `vkEnumeratePhysicalDevices` | count and list passes; host handles stored as 64-bit guest values; logs device properties |
| `vkGetPhysicalDeviceProperties` | copies the 824-byte host structure into guest memory |
| `vkGetPhysicalDeviceFeatures` | copies the 220-byte, 55-flag structure; logs enabled feature names |
| `vkGetPhysicalDeviceQueueFamilyProperties` | count and list passes; 24-byte entries |
| `vkEnumerateDeviceExtensionProperties` | count pass, then 260-byte `VkExtensionProperties` entries; returns `VK_INCOMPLETE` when the guest capacity is smaller than the host count |
| `vkGetPhysicalDeviceSurfaceSupportKHR` | host call; writes 32-bit `VkBool32` |
| `vkGetPhysicalDeviceSurfaceCapabilitiesKHR` | copies the 52-byte host structure |
| `vkGetPhysicalDeviceSurfaceFormatsKHR` | count/list; 8-byte entries; `VK_INCOMPLETE` for short buffers |
| `vkGetPhysicalDeviceSurfacePresentModesKHR` | count/list; 32-bit entries; `VK_INCOMPLETE` for short buffers |
| `vkCreateDevice` | translates `VkDeviceCreateInfo`, `pQueueCreateInfos` (priorities copied), layer/extension name arrays and the known pNext chain; writes host device |
| `vkGetDeviceQueue` | host call; writes host queue to guest `pQueue` |
| `vkGetDeviceProcAddr` | synthetic guest trampoline per requested name; no host pointers |
| `vkGetInstanceProcAddr` | synthetic guest trampoline per requested name; no host pointers |
| `vkGetPhysicalDeviceFormatProperties` | host call; copies the 12-byte `VkFormatProperties` (three `uint32_t` feature masks) to guest memory and logs the queried format with its three masks |
| `vkGetPhysicalDeviceMemoryProperties` | host call; copies the 520-byte `VkPhysicalDeviceMemoryProperties` and logs the memory types (flags, heap index) and heaps (size, flags) |
| `vkCreateSwapchainKHR` | validates the device and known surface, translates guest `VkSwapchainCreateInfoKHR` (queue-family indices copied; guest pNext dropped/logged; unknown `oldSwapchain` replaced with `NULL`), creates the host swapchain on the Win32 surface, writes the host handle and tracks it |
| `vkGetSwapchainImagesKHR` | count pass when `pSwapchainImages == NULL`; list pass writes host image handles as 64-bit guest values; returns `VK_INCOMPLETE` for a short buffer; rejects unknown device/swapchain pairs |
| `vkDestroySwapchainKHR` | host destroy; erases the tracked swapchain; unknown pairs are logged and skipped |
| `vkAllocateMemory` | translates `VkMemoryAllocateInfo` (guest pNext dropped/logged); writes host `VkDeviceMemory`; tracks device, handle, size and memory type index |
| `vkFreeMemory` | syncs guest mirror -> host and unmaps if still mapped, releases the mirror, calls host free, erases the tracked allocation |
| `vkMapMemory` | host maps the whole allocation internally; returns a guest-heap mirror (host pointer never exposed); handles `VK_WHOLE_SIZE`, rejects double maps and out-of-range windows |
| `vkUnmapMemory` | syncs guest mirror -> host, calls host unmap, returns the mirror block to the pool |
| `vkFlushMappedMemoryRanges` | validates each range against tracked allocations/mapped windows, copies guest mirror -> host, calls host flush |
| `vkInvalidateMappedMemoryRanges` | validates each range, calls host invalidate, copies host -> guest mirror |
| `vkGetDeviceFaultInfoEXT` | clean stub: writes `addressInfoCount=0`, `vendorInfoCount=0`, `vendorBinarySize=0`; zeroes the `VkDeviceFaultInfoEXT` body while preserving `sType`/`pNext`; returns `VK_SUCCESS` |

That is 29 dispatch entries in `vk_bridge.cpp` (24 of the 93 `vk*` symbols the game imports;
the other 5 — `vkEnumerateInstanceVersion`, `vkEnumerateInstanceExtensionProperties`,
`vkGetInstanceProcAddr`, `vkInvalidateMappedMemoryRanges`, `vkGetDeviceFaultInfoEXT` — are
additions the bridge needs for its own negotiation). `python tools/vk_coverage.py` reports the
same numbers: 29 handlers, 24 covered (25.8%), 69 missing. The 69 still-missing imported symbols
include all 25 `vkCmd*` recording calls, `vkCreateBuffer`/`vkCreateImage` and friends,
`vkCreateRenderPass`/`vkCreateGraphicsPipelines`/`vkCreateShaderModule`/`vkCreateSampler`/
`vkCreateDescriptor*`, `vkQueueSubmit`, `vkAcquireNextImageKHR` and `vkQueuePresentKHR`.

The pure-Python implementation in `runtime/vk_bridge.py` is **frozen as a minimal fallback**
(8 early handlers only, used when the DLL is absent/fails to load). Do not port new handlers
to Python; new `vk*` translations go in `vk_bridge.cpp` only.

Any other `vk*` call logs the exact name, `x0..x7` and `lr` (first 20 calls per unknown
function unthrottled in both the DLL and the Python fallback, so the next missing entry point
is visible in the log), then returns `VK_ERROR_EXTENSION_NOT_PRESENT (-7)` for
`VkResult`-returning functions or `0` for void/pointer-returning functions. Log lines are
throttled per name thereafter. C++ exceptions are caught and converted to
`VK_ERROR_INITIALIZATION_FAILED (-3)` so a bridge bug cannot crash the runtime. Error codes
follow the Vulkan header: `OUT_OF_HOST_MEMORY=-1`, `OUT_OF_DEVICE_MEMORY=-2`,
`INITIALIZATION_FAILED=-3`, `DEVICE_LOST=-4`, `MEMORY_MAP_FAILED=-5`.

## Validation

- `.tmp/vk_native_selftest.py` (not committed) drives the DLL with synthetic sparse guest
  memory and validates **all 29 handlers**: instance version, instance extension
  count/write/short buffer, instance creation, Android->Win32 surface, physical device
  enumeration, properties/features/queue families, device extension count/write/short buffer,
  surface support/capabilities/formats/present modes, `vkCreateDevice` with queue info +
  `VkPhysicalDeviceFeatures2` pNext + an unknown pNext node, `vkGetDeviceQueue`, both
  proc-address functions (synthetic addresses inside the guest STUB range, cached, invalid
  names -> `NULL`), format properties for five formats (`0x7a`, `0x26`, `0x41`, `0x2c`, `0x7e`;
  12-byte output, at least one non-zero mask), memory properties (520-byte output; 6 memory
  types and 3 heaps on this host; host-visible type selection), swapchain creation
  (104-byte info on the hidden Win32 surface, 2 images, `VK_INCOMPLETE` for a 1-slot buffer),
  swapchain image count/list, swapchain destruction (later queries rejected), device memory
  allocation, map -> guest mirror -> flush -> unmap -> remap with `VK_WHOLE_SIZE` (data
  round-trips guest -> host -> guest) -> unmap -> flush on unmapped memory rejected
  (`-5`) -> free -> map after free rejected (`-3`), the `vkGetDeviceFaultInfoEXT` clean stub
  (counts zeroed, `sType` preserved, info body zeroed), unknown fallbacks (`vkQueueSubmit` ->
  `-7`, `vkCmdDraw` -> void, `vkCreateImage` -> `-7`), the shutdown summary, and the
  missing-DLL fallback. Result: **NATIVE SELFTEST PASSED**.
- Flag-off run: exit 0, 253 lines, no `[VKBRIDGE]`, `vkCreateInstance` -> `-9`; the 249
  non-summary lines are identical to the baseline after timing normalisation, and the summary
  reports 84 distinct symbols / 288 calls.
- Flag-on run: exit 0, 290 lines, no `[ERROR]`, `[FAULT]`, `[UCERR]`, `[STOP]` or `[UNIMPL]`.

## Bridge-enabled run (`analysis/vk_bridge_run.log`)

Lifecycle and init before graphics are the same as the flag-off run: all `.init_array`
entries, `JNI_OnLoad`, `initializeNativeCode`, `setInputConnectionNative`, `onStartNative`,
`onResumeNative`, `onSurfaceCreatedNative`, `onSurfaceChangedNative`, `onWindowFocusChangedNative`
and `onWindowInsetsChangedNative` return. Inside the second surface phase the engine calls:

| # | Function | Guest LR | Bridge result |
|---|---|---|---|
| 1 | `vkCreateInstance` | `0x40179edc` | `VK_SUCCESS`; host instance with `['VK_KHR_surface','VK_KHR_win32_surface']` |
| 2 | `vkCreateAndroidSurfaceKHR` | `0x40179f10` | host `vkCreateWin32SurfaceKHR` on hidden `hwnd=0xc100d4` -> `VK_SUCCESS` |
| 3 | `vkEnumeratePhysicalDevices` (count) | `0x4016f438` | `VK_SUCCESS`; 1 device |
| 4 | `vkEnumeratePhysicalDevices` (write) | `0x4016f464` | `VK_SUCCESS`; GTX 1650 handle written |
| 5 | `vkEnumerateDeviceExtensionProperties` (count) | `0x4016f4c0` | `VK_SUCCESS`; 264 host extensions |
| 6 | `vkEnumerateDeviceExtensionProperties` (write) | `0x4016f4f4` | `VK_SUCCESS`; 264 entries, includes `VK_KHR_swapchain` |
| 7 | `vkGetPhysicalDeviceQueueFamilyProperties` (count) | `0x4016f554` | 5 families |
| 8 | `vkGetPhysicalDeviceQueueFamilyProperties` (write) | `0x4016f580` | 5 entries written |
| 9 | `vkGetPhysicalDeviceSurfaceSupportKHR` | `0x4016f5d8` | `VK_SUCCESS`; family 0 supported |
| 10 | `vkEnumerateDeviceExtensionProperties` (count) | `0x4016f8b4` | `VK_SUCCESS`; 264 |
| 11 | `vkEnumerateDeviceExtensionProperties` (write) | `0x4016f8e8` | `VK_SUCCESS`; 264 entries |
| 12 | `vkGetPhysicalDeviceFeatures` | `0x4016fa9c` | 220 bytes; 53/55 features true |
| 13 | `vkCreateDevice` | `0x4016facc` | `VK_SUCCESS`; host device, 1 queue family 0 |
| 14 | `vkGetDeviceProcAddr("vkGetDeviceFaultInfoEXT")` | `0x4016fb28` | synthetic guest trampoline `0x100024b0` (not a host pointer) |
| 15 | `vkGetPhysicalDeviceProperties` | `0x4016fc68` | 824 bytes written |
| 16 | `vkGetPhysicalDeviceFormatProperties` (format `0x7a`) | `0x4016fc78` | void; 12 bytes written: linear `0x1dd03`, optimal `0x1dd83`, buffer `0x58` |
| 17 | `vkGetPhysicalDeviceFormatProperties` (format `0x26`) | `0x4016fc88` | void; 12 bytes written: linear `0x1dd03`, optimal `0x1dd83`, buffer `0x20000058` |
| 18 | `vkGetPhysicalDeviceProperties` | `0x4016fd34` | 824 bytes written |
| 19 | `vkGetPhysicalDeviceFormatProperties` (format `0x41`) | `0x4016fdd8` | void; 12 bytes written: linear `0x0`, optimal `0x0`, buffer `0x40` |
| 20 | `vkGetPhysicalDeviceFormatProperties` (format `0x40`) | `0x4016fde8` | void; 12 bytes written: linear `0x1dd03`, optimal `0x1dd83`, buffer `0x20000058`; engine then enters the fatal sleep loop |

Formats tested by `vkGetPhysicalDeviceFormatProperties` (GTX 1650, host Vulkan 1.4.357):

| VkFormat | Log label | `linearTilingFeatures` | `optimalTilingFeatures` | `bufferFeatures` |
|---|---|---|---|---|
| `0x7a` (122) | raw hex/decimal | `0x1dd03` | `0x1dd83` | `0x58` |
| `0x26` (38) | `VK_FORMAT_R8G8B8A8_SNORM` | `0x1dd03` | `0x1dd83` | `0x20000058` |
| `0x41` (65) | raw hex/decimal | `0x0` | `0x0` | `0x40` |
| `0x40` (64) | raw hex/decimal | `0x1dd03` | `0x1dd83` | `0x20000058` |

New functions called in order during this game run: only
`vkGetPhysicalDeviceFormatProperties` (4 calls, rows 16, 17, 19, 20). The other new handlers
(`vkGetPhysicalDeviceMemoryProperties`, `vkCreateSwapchainKHR`, `vkGetSwapchainImagesKHR`,
`vkDestroySwapchainKHR`, `vkAllocateMemory`, `vkFreeMemory`, `vkMapMemory`, `vkUnmapMemory`,
`vkFlushMappedMemoryRanges`, `vkInvalidateMappedMemoryRanges`, `vkGetDeviceFaultInfoEXT`) were
not reached by the engine; `vkGetDeviceFaultInfoEXT` was only queried through
`vkGetDeviceProcAddr`.

Engine requests:

- Instance extensions: `['VK_KHR_surface','VK_KHR_android_surface']`; host gets
  `['VK_KHR_surface','VK_KHR_win32_surface']`.
- Device extensions: `['VK_KHR_swapchain','VK_EXT_device_fault']`.
- Device pNext: sType `1000341000` (`VkPhysicalDeviceFaultFeaturesEXT`), logged and dropped.
- Names passed to `vkGetDeviceProcAddr`: `vkGetDeviceFaultInfoEXT` (x1).
- `VK_LAYER_KHRONOS_validation`: absent on this host; the bridge logs that and continues
  without error.

Bridge summary: 20 calls over 11 distinct functions
(`vkEnumerateDeviceExtensionProperties` x4, `vkGetPhysicalDeviceFormatProperties` x4,
`vkEnumeratePhysicalDevices` x2, `vkGetPhysicalDeviceProperties` x2,
`vkGetPhysicalDeviceQueueFamilyProperties` x2, `vkCreateAndroidSurfaceKHR` x1,
`vkCreateDevice` x1, `vkCreateInstance` x1, `vkGetDeviceProcAddr` x1,
`vkGetPhysicalDeviceFeatures` x1, `vkGetPhysicalDeviceSurfaceSupportKHR` x1); host instance
created, hidden window created, 1 Win32 surface, 1 host device, 1 synthetic proc trampoline,
0 unimplemented functions. The new shutdown counter line reports: format queries=4,
memory-properties queries=0, swapchains created=0, memory allocations created=0, mappings=0,
flushes=0, invalidations=0, fault-info calls=0.

## Host state observed

- Host instance API version: `1.4.357` (`0x404165`).
- Physical device: `NVIDIA GeForce GTX 1650`, type 2 (discrete), apiVersion `1.4.357`,
  driverVersion `0x9b438000`, vendorID `0x10de`, deviceID `0x2188`.
- Validation layer `VK_LAYER_KHRONOS_validation`: absent (host layers:
  `VK_LAYER_NV_optimus`, `VK_LAYER_NV_present`, `VK_LAYER_OBS_HOOK`,
  `VK_LAYER_MEDIASDK_HOOK`, `VK_LAYER_VALVE_steam_overlay`,
  `VK_LAYER_VALVE_steam_fossilize`, `VK_LAYER_WEOBS_HOOK`).
- Host instance extensions: 20, including `VK_KHR_surface` and `VK_KHR_win32_surface`.
- Host device extensions: 264, including `VK_KHR_swapchain`, `VK_EXT_device_fault`,
  Win32 external memory/fence/semaphore extensions and swapchain maintenance extensions.
- Host memory properties (from the self-test): 6 memory types, 3 heaps; type 3 is host-visible
  (`flags=0x6`, heap 1).

## Limits and next increment

- 29 functions are translated (table above). Still not translated: buffer/image creation and
  views, render passes, framebuffers, pipelines, shaders, samplers, descriptor pools/sets,
  command pools/buffers and every `vkCmd*` recording call, fences/semaphores, query pools,
  and the submit/acquire/present path — so nothing is ever drawn or presented.
- **The first wall after the 29 handlers is the engine's own validation, not a missing `vk*`
  translation.** The 2026-12-21 Windows rerun (exit 0, `backend=native vk_bridge.dll`) made
  20 `vk*` calls over 11 distinct functions and hit **0 unimplemented `vk*` functions**
  (`[VKBRIDGE] SUMMARY: ... unimplemented vk* functions hit (0): []`). After the four
  `vkGetPhysicalDeviceFormatProperties` queries (formats `0x7a`, `0x26`, `0x41`, `0x40`) the
  engine takes its graphics-init failure path: `[FATAL] engine entered fatal sleep loop ...
  ANDROID_ShowUnsupportedDevice(I)V`. The engine's check around `0x4016fe64`..`0x4016fe98`
  branches to `0x401131b0`, which calls its error reporter and parks in `sleep(1)`; that check
  combines values the engine stored from `vkGetPhysicalDeviceProperties`/features with the
  `bufferFeatures` returned for format `0x40` (bit 6, `0x40`, is set). Format `0x41` comes back
  from the host with `linearTilingFeatures=0x0 optimalTilingFeatures=0x0 bufferFeatures=0x40`,
  the only queried format with no tiling features. Which exact comparison the engine rejects has
  not been isolated yet. So the next increment is to identify that rejected answer (log the
  values the engine compares, or return a supported substitute for `0x41` if the check is about
  that format), not to add a new `vk*` handler. The swapchain and memory handlers implemented in
  this increment become reachable only after the engine accepts these device/format answers.
  To reproduce:

  ```
  pip install -r requirements.txt
  runtime\vk_bridge\build.bat
  python runtime\a64runtime.py --call all --timeout 25
  copy analysis\native_runtime.log analysis\native_runtime_flagoff.log
  python runtime\a64runtime.py --call all --timeout 25 --enable-vk-bridge
  copy analysis\native_runtime.log analysis\vk_bridge_run.log
  ```

  If a future run does hit a missing entry point, it shows up as the first
  `[VULKAN] ... (not implemented in vk_bridge)` line (full `x0..x7`/`lr` for the first 20
  calls per unknown name) and in the `[VKBRIDGE] SUMMARY: ... unimplemented vk* functions hit`
  line at shutdown. Implement that function next, in `vk_bridge.cpp` only (the Python fallback
  stays frozen), then rerun.
- The engine passed a device pNext structure (`VkPhysicalDeviceFaultFeaturesEXT`) that is
  currently dropped; enabling it would require translating that layout and checking host
  support.
- Surface presentation still uses a hidden 1280x720 test window, unrelated to the fake
  2400x1080 `ANativeWindow`; nothing is displayed.
- The bridge runs inside the cooperative single-CPU runtime, so host Vulkan calls block all
  guest threads for their duration.
- Guest mirrors consume the bump-allocated guest heap (`Runtime.alloc`); the runtime never
  reclaims them. The self-test's 4 KB mapping and the current game run (0 mappings) are far
  below the 256 MB heap limit, but a long-running renderer would need either fewer mappings or
  a reusable guest mirror pool inside the runtime.

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · moved the validated Vulkan translations into a native x64 DLL, added the next device/surface/proc-address handlers, built and self-tested the DLL, and documented both run modes and the new first wall

AI assistance: Arena.ai agent · 2026-12-21 hygiene pass: corrected this document to the current
29-handler code, attempted both run modes in a Linux sandbox (blocked before Vulkan: no local
`extracted/` copy, Windows-only bridge/DLL), redacted absolute paths in the retained logs, and
recorded the exact Windows rerun needed to determine the new first wall

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · completed the swapchain/GPU-memory pass (shutdown cleanup, guest-heap mirrors for vkMapMemory, summary counters, fault-info stub, 20-call unknown throttle), rebuilt and self-tested the 29-handler DLL, and refreshed both run logs and this document
