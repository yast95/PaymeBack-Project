# Opt-in Vulkan bridge: native DLL backend (disabled by default)

Date: 2026-12-21
Base commit: `5365961` (runtime prototype commit)
Scope: `runtime/vk_bridge/vk_bridge.cpp` + `runtime/vk_bridge/build.bat` (new x64 DLL),
`runtime/vk_bridge.py` (native delegation with Python fallback), and the existing 12-line
`runtime/a64runtime.py` hook behind `--enable-vk-bridge` (default `False`).
Evidence logs: `analysis/vk_bridge_run.log` (flag on, `--call all --timeout 25`) and
`analysis/native_runtime.log` (flag off, last default run).

> **Update (2026-12-21, Windows rerun of the 29-handler build):** `runtime/vk_bridge/vk_bridge.cpp`
> was rebuilt with MSVC 14.51 x64 (`runtime/vk_bridge/build.bat`) and the documented command was
> run on the Windows host with the local `extracted/` copy:
> `python runtime/a64runtime.py --call all --timeout 25 --enable-vk-bridge` (exit 0, backend
> `native vk_bridge.dll`). Result: **20 `vk*` calls through the bridge over 11 distinct
> functions, 0 unimplemented `vk*` functions hit**; host `VkInstance`, hidden Win32 window,
> 1 Win32 surface and 1 host `VkDevice` were created. The engine still takes its graphics-init
> failure path after the four `vkGetPhysicalDeviceFormatProperties` queries (formats `0x7a`,
> `0x26`, `0x41`, `0x40`): `[FATAL] engine entered fatal sleep loop ... ANDROID_ShowUnsupportedDevice(I)V`.
> **No missing `vk*` entry point was reached.** The next wall is therefore *not* a missing
> translation: it is the engine's own format/feature validation, which rejects the host's
> answers (format `0x41` returns `linearTilingFeatures=0x0 optimalTilingFeatures=0x0`, and the
> engine's check around `0x4016fe64`..`0x4016fe98` branches to the fatal path `0x401131b0`).
> `analysis/vk_bridge_run.log` now holds this 29-handler run (paths redacted to
> `<project-root>`); the 17-handler evidence it replaced is superseded.

## Result

- `runtime/vk_bridge/build.bat` builds `runtime/vk_bridge/vk_bridge.dll` with MSVC 14.51
  (x64, `/O2 /EHsc /std:c++17`) with no warnings. The DLL loads the host `vulkan-1.dll`
  dynamically with `LoadLibraryA` / `GetProcAddress`; no Vulkan SDK, emulator or system change
  is required.
- With `--enable-vk-bridge`, the engine's graphics initialisation now reaches host
  `vkCreateDevice`, `vkGetDeviceQueue` is available, and `vkGetDeviceProcAddr` returns a
  synthetic guest-space trampoline for `vkGetDeviceFaultInfoEXT`. The bridge made **20 vk\*
  calls over 11 distinct functions** in this run.
- **First wall reached in this pass (17-handler build, now superseded):**
  `vkGetPhysicalDeviceFormatProperties` (first call at guest LR `0x4016fc78`, format `0x7a`).
  It was outside that build's function set, so the DLL logged it and returned `void` without
  writing `VkFormatProperties`. After four such queries the engine took its graphics-init
  failure path: `ANDROID_ShowUnsupportedDevice(I)V` on the activity, then
  `while (1) sleep(1);`. No rendering, no window output; the title is still not playable
  through this prototype. That function — and 11 more — are implemented in the current code.
  The 2026-12-21 Windows rerun of the 29-handler build hit **0 unimplemented `vk*`
  functions**: the engine still takes the same failure path after the four format queries,
  so the current wall is its own format/feature validation (see the Update note above and
  "Limits and next increment").
- Without the flag, behaviour is strictly unchanged: `vkCreateInstance` still returns
  `VK_ERROR_INCOMPATIBLE_DRIVER (-9)`, `vk_bridge.py` is never imported, and the flag-off log
  has 253 lines with no `[VKBRIDGE]` line. Functional lines match the pre-change baseline;
  only timing-dependent import counts in the final summary vary between runs (84 distinct
  symbols, 288-293 calls; one extra pthread lock/unlock, `clock_gettime` and `memset` on slower
  runs).
- If `runtime/vk_bridge/vk_bridge.dll` is missing or fails to load/init, `runtime/vk_bridge.py`
  logs the exact reason and automatically falls back to the existing pure-Python ctypes
  implementation. The DLL is optional, not a build prerequisite for the runtime.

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
| `vkb_shutdown(void)` | destroys host devices, Win32 surfaces, host instance and the hidden window; logs the summary |
| `vkb_dispatch(const char* name, const uint64_t args[8], uint64_t lr, void* guest_mem, uint64_t guest_base, uint64_t guest_size, uint64_t* out_ret)` | translates guest pointers and executes one native Vulkan call |
| `vkb_set_log_callback`, `vkb_set_trampoline_allocator`, `vkb_set_memory_callbacks`, `vkb_add_guest_region` | Python-side hooks for logging, synthetic guest addresses, sparse guest memory and region validation |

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
host device was still created successfully.

## Build

```
runtime\vk_bridge\build.bat
```

`build.bat` tries, in order: `cl` already on `PATH`; `vswhere.exe`; known Visual Studio 18
BuildTools and 2022 locations (`vcvars64.bat`); then `g++`; then `clang++`. It builds an x64
`vk_bridge.dll` next to the source and fails loudly with the compiler output if no toolchain or
compilation succeeds. Local binaries, object files and `build.log` are ignored by
`runtime/vk_bridge/.gitignore`; the source and build script are the tracked artefacts.

## Implemented functions

All structure sizes are asserted with `static_assert` at compile time against the x64 Vulkan
ABI (`VkApplicationInfo` 48, `VkInstanceCreateInfo` 64, `VkLayerProperties` 520,
`VkExtensionProperties` 260, `VkSurfaceCapabilitiesKHR` 52, `VkSurfaceFormatKHR` 8,
`VkDeviceQueueCreateInfo` 40, `VkDeviceCreateInfo` 72, `VkPhysicalDeviceFeatures` 220,
`VkPhysicalDeviceFeatures2` 240, `VkPhysicalDeviceLimits` 504,
`VkPhysicalDeviceSparseProperties` 20, `VkPhysicalDeviceProperties` 824,
`VkQueueFamilyProperties` 24, `VkAndroidSurfaceCreateInfoKHR` 32,
`VkWin32SurfaceCreateInfoKHR` 40, plus the guest views).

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
| `vkGetPhysicalDeviceFormatProperties` | host call; copies the 12-byte `VkFormatProperties` to guest memory (added after the recorded run, where it was the wall) |
| `vkGetPhysicalDeviceMemoryProperties` | host call; copies `VkPhysicalDeviceMemoryProperties` (520 bytes) to guest memory |
| `vkCreateSwapchainKHR` | translates guest `VkSwapchainCreateInfoKHR` to a host Win32-surface swapchain (guest `pNext` dropped/logged, unknown `oldSwapchain` replaced with `NULL`); writes host swapchain |
| `vkGetSwapchainImagesKHR` | count/list passes; writes host image handles as guest values |
| `vkDestroySwapchainKHR` | host destroy; erases the tracked swapchain |
| `vkAllocateMemory` | translates `VkMemoryAllocateInfo` (guest `pNext` dropped/logged); writes host `VkDeviceMemory` |
| `vkFreeMemory` | host free; erases the tracked allocation (guest-memory-backed mappings handled) |
| `vkMapMemory` | host map; guest-memory-backed path for sparse Unicorn memory |
| `vkUnmapMemory` | host unmap; flushes guest-backed writes back through the memory callbacks |
| `vkFlushMappedMemoryRanges` | forwards flush ranges to the host where applicable |
| `vkInvalidateMappedMemoryRanges` | forwards invalidate ranges to the host where applicable |
| `vkGetDeviceFaultInfoEXT` | clean stub: `addressInfoCount=0`, `vendorInfoCount=0`, `vendorBinarySize=0` |

That is 29 dispatch entries in `vk_bridge.cpp` (24 of the 93 `vk*` symbols the game imports;
the other 5 — `vkEnumerateInstanceVersion`, `vkEnumerateInstanceExtensionProperties`,
`vkGetInstanceProcAddr`, `vkInvalidateMappedMemoryRanges`, `vkGetDeviceFaultInfoEXT` — are
additions the bridge needs for its own negotiation). The 69 still-missing imported symbols
include all 25 `vkCmd*` recording calls, `vkCreateBuffer`/`vkCreateImage` and friends,
`vkCreateRenderPass`/`vkCreateGraphicsPipelines`/`vkCreateShaderModule`/`vkCreateSampler`/
`vkCreateDescriptor*`, `vkQueueSubmit`, `vkAcquireNextImageKHR` and `vkQueuePresentKHR`.

The pure-Python implementation in `runtime/vk_bridge.py` is **frozen as a minimal fallback**
(8 early handlers only, used when the DLL is absent/fails to load). Do not port new handlers
to Python; new `vk*` translations go in `vk_bridge.cpp` only.

Any other `vk*` call logs the exact name, `x0..x7` and `lr` (first 20 calls per unknown
function unthrottled, so the next missing entry point is visible in the log), then returns
`VK_ERROR_EXTENSION_NOT_PRESENT (-7)` for `VkResult`-returning functions or `0` for
void/pointer-returning functions. Log lines are throttled per name thereafter. C++
exceptions are caught and converted to `VK_ERROR_INITIALIZATION_FAILED (-1)` so a bridge bug
cannot crash the runtime.

## Validation

- `.tmp/vk_native_selftest.py` (not committed) drives the DLL with synthetic sparse guest
  memory and validates all 17 handlers *of that build* (the 12 newer handlers in the table
  above postdate this self-test and still need equivalent coverage): version, instance extension count/write/short buffer,
  instance creation, Android->Win32 surface, physical device enumeration, properties/features/
  queue families, device extension count/write/short buffer, surface support/capabilities/
  formats/present modes, `vkCreateDevice` with queue info + `VkPhysicalDeviceFeatures2` pNext +
  an unknown pNext node, `vkGetDeviceQueue`, both proc-address functions (synthetic addresses
  inside the guest STUB range, cached, invalid names -> `NULL`), unknown fallbacks, shutdown,
  and the missing-DLL fallback. Result: **NATIVE SELFTEST PASSED**.
- Flag-off run: exit 0, 253 lines, no `[VKBRIDGE]`, `vkCreateInstance` -> `-9`; normalised
  comparison to the baseline is identical except timing-dependent summary counts as noted
  above.
- Flag-on run: exit 0, 288 lines, no `[ERROR]`, `[FAULT]`, `[UCERR]` or `[STOP]`.

## Bridge-enabled run (`analysis/vk_bridge_run.log`)

Lifecycle and init before graphics are the same as the flag-off run: all `.init_array`
entries, `JNI_OnLoad`, `initializeNativeCode`, `setInputConnectionNative`, `onStartNative`,
`onResumeNative`, `onSurfaceCreatedNative`, `onSurfaceChangedNative`, `onWindowFocusChangedNative`
and `onWindowInsetsChangedNative` return. Inside the second surface phase the engine calls:

| # | Function | Guest LR | Bridge result |
|---|---|---|---|
| 1 | `vkCreateInstance` | `0x40179edc` | `VK_SUCCESS`; host instance with `['VK_KHR_surface','VK_KHR_win32_surface']` |
| 2 | `vkCreateAndroidSurfaceKHR` | `0x40179f10` | host `vkCreateWin32SurfaceKHR` on hidden `hwnd=0x17062e` -> `VK_SUCCESS` |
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
| 16 | `vkGetPhysicalDeviceFormatProperties` (format `0x7a`) | `0x4016fc78` | **wall:** not implemented -> void, no output written |
| 17 | `vkGetPhysicalDeviceFormatProperties` (format `0x26`) | `0x4016fc88` | void, no output written |
| 18 | `vkGetPhysicalDeviceProperties` | `0x4016fd34` | 824 bytes written |
| 19 | `vkGetPhysicalDeviceFormatProperties` (format `0x41`) | `0x4016fdd8` | void, no output written (fourth call suppressed by the per-name log limit) |
| 20 | `vkGetPhysicalDeviceFormatProperties` (fourth call) | not logged | void; engine then enters the fatal sleep loop |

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
1 unimplemented function (`vkGetPhysicalDeviceFormatProperties`).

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
  ANDROID_ShowUnsupportedDevice(I)V`. Format `0x41` comes back from the host with
  `linearTilingFeatures=0x0 optimalTilingFeatures=0x0`; the engine's check around
  `0x4016fe64`..`0x4016fe98` branches to the fatal path `0x401131b0` when it is unsatisfied.
  So the next increment is to find which format/feature answer the engine rejects (log the
  values the engine compares, or return a supported substitute for `0x41`), not to add a new
  `vk*` handler. The 17-handler wall `vkGetPhysicalDeviceFormatProperties` is implemented now.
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

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · moved the validated Vulkan translations into a native x64 DLL, added the next device/surface/proc-address handlers, built and self-tested the DLL, and documented both run modes and the new first wall

AI assistance: Arena.ai agent · 2026-12-21 hygiene pass: corrected this document to the current
29-handler code, attempted both run modes in a Linux sandbox (blocked before Vulkan: no local
`extracted/` copy, Windows-only bridge/DLL), redacted absolute paths in the retained logs, and
recorded the exact Windows rerun needed to determine the new first wall
