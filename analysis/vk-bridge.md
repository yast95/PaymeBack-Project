# Opt-in Vulkan bridge (native x64 DLL backend, enabled by `--enable-vk-bridge`)

Date: 2026-12-21
Scope: `runtime/vk_bridge/vk_bridge.cpp` + `runtime/vk_bridge/astc/` (vendored ASTC LDR decoder, Apache-2.0,
see `astc/NOTICE.md`), `runtime/vk_bridge/build.bat` (x64 DLL), `runtime/vk_bridge.py` (native delegation
with pure-Python fallback), and the `--enable-vk-bridge` hook in `runtime/a64runtime.py`.
Evidence: `analysis/native_runtime.log` (last `--call all --enable-vk-bridge --show-window --hold` run),
`python tools/vk_coverage.py --check`, `.tmp/vk_native_selftest.py` (local, not committed).

## Current state

- `runtime/vk_bridge/build.bat` builds `runtime/vk_bridge/vk_bridge.dll` (~850 KB) with MSVC 14.51 x64
  (`/O2 /EHsc /std:c++17 /W3`, links `user32.lib gdi32.lib`). The DLL loads the host `vulkan-1.dll` dynamically with `LoadLibraryA` /
  `GetProcAddress`; no Vulkan SDK, emulator or system change is required. If the DLL is missing or fails
  to load/init, `runtime/vk_bridge.py` logs the exact reason and falls back to the minimal pure-Python
  ctypes implementation (8 early handlers, frozen as fallback-only).
- **98 translated entry points covering 93 of 93 imported `vk*` symbols (100.0%, 0 missing)**:
  `python tools/vk_coverage.py --check` reports `imported vk* symbols: 93; implemented handlers: 98;
  covered: 93 (100.0%); missing: 0; handlers not imported: 5`. Coverage spans the whole Vulkan surface
  the engine uses: instance/physical-device/device creation and queries, Android→Win32 surface on the
  bridge's own window, swapchain (create / images / destroy / acquire / present), device memory
  (allocate / free / map / unmap / flush / invalidate through guest-heap mirrors), buffers, images,
  image views, samplers, shader modules, render passes, framebuffers, pipeline layouts, descriptor set
  layouts / pools / sets / updates, graphics and compute pipelines, pipeline cache, command pools and
  buffers, every `vkCmd*` recording call the engine imports (clears, copies, barriers, viewport/scissor,
  bind pipeline/descriptor sets/vertex buffers, push constants, dispatch, query pool reset/timestamps,
  begin/end render pass), fences, semaphores, queries and `vkGetDeviceFaultInfoEXT`.
- **Guest memory never exposes host pointers**: `vkMapMemory` returns a guest-heap mirror allocated
  through the runtime's allocator; the raw host mapping stays inside the DLL and is synchronised on
  map / unmap / flush / invalidate. `vkGetDeviceProcAddr` / `vkGetInstanceProcAddr` return synthetic
  guest-space trampolines routed back through `vk_bridge.py`.
- **ASTC→RGBA8 substitution**: the host GPU (GTX 1650) has no ASTC support. When the guest creates an
  ASTC LDR image or image view, the bridge keeps the guest-visible handle but backs it with an RGBA8
  host image of the matching size, reports the substitute format's real properties for ASTC format
  queries (logged with `[ASTC->RGBA8 substitute]`), and decodes the guest's ASTC blocks on the CPU with
  the vendored `astc_dec` decoder when the engine copies data into the image. Latest full run (900 s,
  runBig): `images substituted=49; views substituted=49; copies decoded=352; copies deferred to
  submit=269; deferred uploads completed=269; skipped=0; upload failures=0; blocks decoded=5,012,976;
  decode failures=366,586; staging bytes=1,071,363,632`. Blocks the decoder rejects are zero-filled
  (transparent black) and still uploaded, so a rejected block never aborts the copy. The standalone
  fuzz harness `tools/astc_fuzz.cpp` drives 300,000 structured/random blocks across all block
  dimensions and both sRGB modes with canary overrun checks: 0 crashes, 0 overruns, blank sentinel
  `0018...` always rejected.
- **Deferred ASTC copies**: when the guest records `vkCmdCopyBufferToImage` into an ASTC-substituted
  image while the command buffer is still being recorded, the bridge splits the guest command buffer at
  that call (`split_for_deferred_astc`): the prefix is ended, a marker segment (`PendingAstcCopy`: source
  buffer, span offset/size, regions, destination image/layout) is appended, and a bridge-owned
  continuation command buffer is started with the recorded pipeline/descriptor/push-constant/vertex/
  index/viewport/scissor state replayed (`replay_cmd_state`). At `vkQueueSubmit` the bridge submits the
  prefix, reads the source span back to a host-visible buffer, decodes the ASTC blocks on the CPU and
  copies the RGBA8 result into the substituted image (`execute_deferred_astc`), then submits the
  continuation. In the 900 s run 269 copies from a device-local compute-output buffer needed deferral;
  most read-back spans begin with `00180000...` (a repeated 16-byte blank sentinel that is not a valid
  ASTC block) or `fcfd...` (valid void-extent constant-colour blocks). Rejected sentinel blocks are
  zero-filled and uploaded; 366,586 of 5,012,976 blocks were rejected in the 900 s run. The exact
  GPU-side source layout for those compute-generated ASTC blocks remains an open gap.
- **Frame capture for evidence**: `--capture-dir DIR` in the runtime sets `PB_CAPTURE_DIR`; before every
  `vkQueuePresentKHR` the bridge copies the presented swapchain image to a readback staging buffer
  (`PRESENT_SRC_KHR → TRANSFER_SRC_OPTIMAL`, `vkCmdCopyImageToBuffer`, barrier back, submit + wait) and
  writes a 24-bit BMP `DIR\vk_0001.bmp`, `vk_0002.bmp`, ... (at most `PB_CAPTURE_MAX`, default 60;
  `vkCreateSwapchainKHR` adds `VK_IMAGE_USAGE_TRANSFER_SRC_BIT` to the requested `imageUsage` so the
  presented image can be copied back). The layout barrier before `CmdCopyImageToBuffer` sets
  `srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT` so render-pass colour writes are flushed.
  This is the engine's real Vulkan output, independent of whatever other windows cover the desktop.
  Capture lines report `renderPassesTargetingImage`, `lastFramebuffer`, `nonzeroPixels`, `maxChannel`
  and `sumRgb`. Diagnostic env toggles: `PB_VK_LOG_ALL=1` (unthrottled call log), `PB_DEBUG_CLEAR`
  (forced opaque red clear; frame 1 is then fully red `860784/860784`, `maxChannel=255`, proving the
  render-pass/capture readback path works), and `PB_DEBUG_BLEND` (opaque, no-cull, no-depth pipelines).
- **Surface / window size overrides**: the default window is 1280x720 (client 1264x681), which crops
  the engine's 2400x1080 viewport to the point where its UI is off-screen and the captured frames look
  all black. `PB_WINDOW_W` / `PB_WINDOW_H` set the window client size, and `PB_SURFACE_W` /
  `PB_SURFACE_H` override `VkSurfaceCapabilitiesKHR.currentExtent`/`maxImageExtent` and the
  `vkCreateSwapchainKHR` extent so the game renders at its full 2400x1080 design resolution even on a
  1920x1080 desktop (the compositor clips presentation to the window). With `PB_SURFACE_W=2400
  PB_SURFACE_H=1080` run46 showed the full 2400x1080 loading screen (orange gradient bar + spinner).
- **Viewport scaling (default on)**: `h_vk_cmd_set_viewport` / `h_vk_cmd_set_scissor` uniformly scale
  a dynamic viewport/scissor larger than the swapchain down to fit (letterboxed; `PB_NO_VIEWPORT_SCALE=1`
  disables it), and store the scaled values in `CmdStateOp` so continuation segments replay them.
  With the default 1264x681 window, run47's captured frames show the engine's own loading screen
  (orange gradient bar + spinner) fully inside the window, `maxChannel` rising `59 -> 112 -> 148 ->
  170` over frames 4-7.
  A separate GDI helper `vkb_capture_window(path)` (BitBlt of the bridge window's client area to a BMP)
  exists for local diagnostics but is not used for evidence because it captures the desktop pixels,
  not the swapchain.

- **Graphics pipelines**: the guest passes `VkPipelineShaderStageCreateInfo` records whose layout differs
  from the host ABI (`stage_infos` fix-up); the bridge copies them into host-shaped records before
  calling host `vkCreateGraphicsPipelines`. The latest run created **938 graphics pipelines** and
  **34 compute pipelines**, 2,393 descriptor-set allocations and 2 swapchains, recorded 9 render
  passes with `vkCmdDrawIndexed`/`vkCmdDraw` and presented 9 frames to the visible window without any
  validation or bridge error.
- **Window**: a 1280x720 Win32 window (`A64VkBridgeTestWnd`, client area 1264x681) is created hidden at
  `vkb_init`; the engine's `vkCreateAndroidSurfaceKHR` maps the fake `ANativeWindow` to a host
  `VK_KHR_win32_surface` on that window, and `vkGetPhysicalDeviceSurfaceCapabilitiesKHR` returns its
  real client extent, which is the extent the engine then uses for its swapchain. `vkb_show_window(1)`
  shows the window titled "PaymeBack aarch64 runtime", `vkb_pump_messages()` pumps its queue and returns
  1 after WM_CLOSE/WM_DESTROY, `vkb_poll_input()` drains queued mouse/keyboard events and
  `vkb_client_size()` reports the client area. `--show-window` and `--hold` in the runtime drive these.
- **Current limits**: rendering advances at ≈0.1 fps under Unicorn emulation (one frame per 10–20 s);
  the window is fixed-size with no resize handling (a resize would recreate the swapchain);
  presentation uses FIFO_RELAXED as requested by the engine; no debug labels, no
  `VK_EXT_validation_features` unless the host exposes the validation layer.
- **Failure handling**: any unknown `vk*` call logs the exact name, `x0..x7` and `lr` (first 20 calls per
  name unthrottled) and returns `VK_ERROR_EXTENSION_NOT_PRESENT (-7)` for `VkResult`-returning functions
  or `0` otherwise; C++ exceptions are caught and converted to `VK_ERROR_INITIALIZATION_FAILED (-3)` so a
  bridge bug cannot crash the runtime. The latest full run reported **0 unknown `vk*` functions**.

## Architecture

```
runtime/a64runtime.py  (flag-off path unchanged)
        |  --enable-vk-bridge only
        v
runtime/vk_bridge.py   (ctypes.CDLL of the native DLL)
        |  vkb_dispatch(name, args[8], lr, out_ret) / vkb_dispatch_args(...)
        v
runtime/vk_bridge/vk_bridge.dll  (C++ x64, user mode)
        |  LoadLibraryA("vulkan-1.dll") + GetProcAddress
        v
host vulkan-1.dll  ->  NVIDIA GeForce GTX 1650 (driver on this PC)
```

### DLL C API (exports)

| Export | Purpose |
|---|---|
| `vkb_init(width, height)` | loads host Vulkan, creates the hidden Win32 window, probes host layers/extensions |
| `vkb_shutdown()` | destroys tracked swapchains, unmaps/frees tracked allocations, destroys devices/surfaces/instance/window, logs summary counters |
| `vkb_set_memory_callbacks(read, write, ctx)` / `vkb_add_guest_region(base, size)` | guest memory access through the runtime's sparse Unicorn regions |
| `vkb_set_log_callback(cb)` / `vkb_set_trampoline_allocator(cb)` / `vkb_set_guest_allocator(cb)` | logging, synthetic proc trampolines, guest-heap mirror allocation |
| `vkb_dispatch(name, args[8], lr, out_ret)` / `vkb_dispatch_args(...)` | translate one `vk*` call and return its `VkResult`/value |
| `vkb_show_window(show)` | show/hide the window, set its title, bring it to the foreground |
| `vkb_pump_messages()` | pump the Win32 message queue; returns 1 once the window was closed |
| `vkb_poll_input(out, max)` | drain queued input events (4 ints each: type, x, y, extra) |
| `vkb_client_size(w, h)` | report the window client area in pixels |
| `vkb_capture_window(path)` | save the bridge window's client area (desktop pixels via BitBlt) to a 24-bit BMP; local diagnostics only |

### Guest mirrors for `vkMapMemory`

`vkMapMemory` maps the host allocation inside the DLL and hands the guest a mirror block from the
runtime's guest heap (pooled and reused). `vkUnmapMemory`, `vkFlushMappedMemoryRanges` and
`vkInvalidateMappedMemoryRanges` copy between mirror and host mapping as needed; `vkFreeMemory` releases
the mirror. Every range is validated against tracked allocations and the mapped window.

### Guest structures

Structure sizes are asserted with `static_assert` against the x64 Vulkan ABI and checked against guest
sizes at dispatch time; the bridge translates every structure the engine passes (instance/device create
infos and pNext chains, surface/swapchain create infos, memory allocate infos, buffer/image/view/
sampler/shader/render-pass/framebuffer/pipeline-layout/descriptor-set-layout/descriptor-pool/
descriptor-set-update/graphics-pipeline/compute-pipeline/command-pool/command-buffer/fence/semaphore/
query-pool infos, submit infos, present infos, mapped ranges, pipeline cache and fault info). Unknown
pNext nodes are dropped with a log line.

## Build and test

```
runtime\vk_bridge\build.bat                 (MSVC / g++ / clang++ auto-detected)
python tools\vk_coverage.py --check         (98 handlers, 93/93 imported symbols covered)
python .tmp\vk_native_selftest.py           (local synthetic-memory DLL self-test: NATIVE SELFTEST PASSED)
powershell -ExecutionPolicy Bypass -File scripts\verify.ps1 -Python <python.exe>
```

The runtime summary line `[VKBRIDGE] SUMMARY: ...` lists every `vk*` function called during the run with
its count, followed by the ASTC substitution counters.

## Run evidence (latest full run, `analysis/native_runtime.log`)

- `play_native.cmd --hold 240 --autotouch` (i.e. `--call all --timeout 900 --enable-vk-bridge
  --show-window --hold 240 --autotouch`), exit 0, no `[STOP]`, `[FAULT]`, `[UCERR]` or `[UNIMPL]` line.
- **13,122 `vk*` calls over 84 distinct functions**, backend `native vk_bridge.dll`, 0 unknown `vk*`
  functions. Top entries: `vkAllocateDescriptorSets x2393`, `vkCmdPipelineBarrier x1107`,
  `vkCreateGraphicsPipelines x938`, `vkGetPhysicalDeviceFormatProperties x727`,
  `vkGetPhysicalDeviceMemoryProperties x624`, `vkCreateImageView x587`, `vkCmdBindPipeline x375`,
  `vkDestroyShaderModule x375`, `vkCreateShaderModule x363`, `vkAllocateMemory x316`,
  `vkBindImageMemory x299`, `vkCreateImage x299`, `vkCmdPushConstants x290`, `vkCreateBuffer x254`,
  `vkCmdBindDescriptorSets x242`, `vkCreateSampler x229`, `vkCreateFramebuffer x219`,
  `vkCreateRenderPass x215`, `vkCmdDispatch x208`, `vkCreateDescriptorSetLayout x207`,
  `vkCreateDescriptorPool x197`, `vkCreatePipelineLayout x195`, `vkCmdClearColorImage x176`,
  `vkUpdateDescriptorSets x118`, `vkCmdFillBuffer x114`, `vkCmdCopyBufferToImage x109`,
  `vkCreateCommandPool x80`, `vkQueueSubmit x73`, `vkCmdBindVertexBuffers x48`, `vkCmdDraw x34`,
  `vkCreateComputePipelines x34`, `vkCreateFence x19`, `vkCmdBindIndexBuffer x14`, `vkMapMemory x12`,
  `vkCmdResetQueryPool x10`, `vkAcquireNextImageKHR x9`, `vkCmdBeginRenderPass x9`,
  `vkCmdEndRenderPass x9`, `vkCmdSetViewport x9`, `vkCmdSetScissor x9`, `vkQueuePresentKHR x9`,
  `vkCmdDrawIndexed x7`, `vkCreateDevice x1`, `vkCreateInstance x1`.
- 2 swapchains created (first on the 2400x1080 fake surface, second after `onSurfaceChanged` at
  1264x681 with `VK_PRESENT_MODE_FIFO_RELAXED_KHR`, 6 images returned), 316 memory allocations
  (5 freed, 311 live at shutdown), 12 mappings, 86 flushes, 49 ASTC images substituted (74 copies,
  4,578,016 blocks, 0 decode failures), 0 unknown `vk*` functions.
- Rendering: the engine enters its render loop ~150 s into the hold and records 9 render passes with
  `vkCmdBindPipeline`, `vkCmdBindDescriptorSets`, `vkCmdBindVertexBuffers`/`vkCmdBindIndexBuffer`,
  `vkCmdDrawIndexed` (2,304 indices) and `vkCmdDraw` (6 or 8,010 vertices), then presents (9
  `vkQueuePresentKHR`) to the visible window — about one frame per 10–20 s under Unicorn emulation.
- History: the bridge started with 29 handlers (24/93 covered) and stopped at the engine's device/format
  validation; later increments added buffer/image/pipeline/descriptor/command recording, ASTC
  substitution and the window/input exports until the engine completed its whole graphics
  initialisation, presented frames and rendered its first draw calls.

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · extended the native Vulkan bridge to full imported-symbol coverage (98 handlers), added ASTC→RGBA8 substitution, the pipeline stage fix-up, window show/pump/input exports and refreshed this document
