# Native user-mode aarch64 runtime prototype — what runs, where it stops

Date: 2026-12-21
Scope: local package `extracted/arm64/lib/arm64-v8a/libpayback3.so` (aarch64, 6,133,608 B) driven directly
on this Windows x86_64 PC with no emulator and no VM.
Tooling: `runtime/a64runtime.py` on Python 3.14 with Unicorn Engine 2.1.4 (pip package, see `requirements.txt`),
Capstone 5.0.7 for disassembly (`runtime/disasm.py`).
Canonical run log: `analysis/native_runtime.log` (overwritten by every run).

## Short answer

The prototype executes the title's real aarch64 engine code in user mode on the PC: ELF load and relocation,
`.init_array`, `JNI_OnLoad` (registration of the 24 GameActivity natives), `initializeNativeCode`, the full
GameActivity lifecycle sequence, the engine's own start-up inside `APP_CMD_INIT_WINDOW`, phrase asset loading,
audio init attempt and the entry into graphics init. **It stops at the graphics wall**: the engine calls
`vkCreateInstance`; the prototype has no Vulkan implementation and returns
`VK_ERROR_INCOMPATIBLE_DRIVER (-9)`; the engine then calls the Java callback
`ANDROID_ShowUnsupportedDevice(I)V` and parks itself forever in `while (1) sleep(1);`.

Nothing is rendered, no window is shown, and the game is **not playable** through this prototype. It is an
analysis instrument that proves the native engine runs on the host CPU under emulation-in-software and
pinpoints exactly which platform services a real no-emulator port would have to provide (Vulkan first).

## How to run

```
cd <project-root>
python runtime\a64runtime.py --call all --timeout 25
```

Options: `--call init_array|JNI_OnLoad|initializeNativeCode|all`, `--only N` (single `.init_array` entry),
`--no-lifecycle` (stop after `initializeNativeCode`), `--trace`, `--timeout S`.
Run outputs go to `analysis/native_runtime.log`; the run creates only `.runtime-data/files` and
`.runtime-data/obb` inside the project (ignored by git). Disassembly helper:
`python runtime\disasm.py <runtime_va_hex> [count] [before]` (e.g. `0x401131b0 16`).

## What the prototype implements

- **ELF loader**: manual ELF64 parse of `libpayback3.so`, maps every `PT_LOAD` at `0x40000000` (including the
  ~78 MB BSS segment), applies 2,948 `RELA` relocations (`RELATIVE`, `GLOB_DAT`, `JUMP_SLOT`, `ABS64`,
  `IRELATIVE`) and the 4,548 entries of the Android packed relative table (`DT_ANDROID_RELR`,
  `0x6fffe000`, `0x6fffe001`, `0x6fffe003`). `RELR` matters: without it every relative pointer in
  `.data.rel.ro` (including the 24-entry GameActivity JNI method table) stays unrelocated.
- **Import thunks**: 354 undefined symbols bound to 16-byte `ret` thunks at `0x10000000`, intercepted by a
  Unicorn code hook and dispatched to Python handlers (bionic libc/libm/libdl/liblog, JNIInvokeInterface and
  JNIEnv tables, `AAsset*`, `ALooper*`, `ANativeWindow*`, `AConfiguration*`, OpenSLES, Vulkan, zlib, pthread,
  stdio). Every unhandled import logs `[UNIMPL] <name>` and returns 0; in the final run 84 distinct import
  symbols (288 calls) were exercised and none fell through to that fallback.
- **Fake Java VM / JNIEnv**: 233-slot JNIEnv table plus a 8-slot JavaVM table; class/method/field tokens,
  fake strings (`NewStringUTF`, `GetStringUTFChars`), `RegisterNatives` recording (the 21 `PaybackActivity`
  natives plus 24 GameActivity natives). `Call*Method*` Java callbacks return neutral values (0 / 0.0f) and
  are logged with their resolved method name and signature (method names tracked from `GetMethodID`).
- **Cooperative single-CPU thread scheduler**: the engine uses real pthreads (GameActivity's
  `android_app_entry` worker, an audio polling worker). The runtime gives each thread its own stack, TLS
  (`TPIDR_EL0`), saved x0-x30/SP/NZCV/Q0-Q31 and context-switches on blocking calls: mutexes (owner queue),
  condition variables with timed waits, `pthread_join`, `pthread_once` (init runs on a helper thread),
  thread-specific keys, semaphores, cooperative `sleep`/`usleep`/`nanosleep` (parks the thread, others run).
- **ALooper + pipes**: `pipe`/`pipe2`, `eventfd`, `fcntl`, `read`, `write`, `poll` are emulated in process;
  `ALooper_prepare/forThread/addFd/removeFd/wake/pollOnce/pollAll` implement fd readiness and blocking with
  timeout, which is how GameActivity's command pipe delivers `APP_CMD_INIT_WINDOW`, `APP_CMD_TERM_WINDOW`, etc.
- **Assets**: `AAssetManager_open` reads `extracted/assets/<path>` (relative paths only), `AAsset_read/seek64`,
  `funopen`/`fopen`/`fread`/`fseek`/`ftell`/`fgets`/`fclose` are backed by those asset buffers or by real
  host files under the project.
- **Stubs with explicit degraded semantics** (all logged): Vulkan `vk*` returns
  `VK_ERROR_INCOMPATIBLE_DRIVER (-9)`; `slCreateEngine` returns `SL_RESULT_CONTENT_UNSUPPORTED (9)`;
  `ANativeWindow_*` returns a fake 2400x1080 window token; Android configuration getters return zeroes;
  network syscalls fail; Java callbacks return 0.

## Observed execution (final `--call all` run, `analysis/native_runtime.log`)

| Stage | Result |
|---|---|
| Load | `libpayback3.so` mapped at `0x40000000`; 2,948 RELA + 4,548 RELR applied; 2,756 defined symbols, 354 undefined |
| `.init_array` (10 entries) | all 10 return to their caller |
| `JNI_OnLoad(JavaVM*, NULL)` | returns `0x10006` (JNI 1.6); `FindClass('net/apex_designs/pb3/PaybackActivity')`, 21 x `RegisterNatives` (1 method each) |
| `initializeNativeCode(...)` | returns a non-null handle (`0x50003c70` in this run); logs `GameActivity: SDK version: 33`; creates `threaded_app: 0x50003c70`; spawns `android_app_entry` (worker thread); sets up two pipes and its looper |
| `setInputConnectionNative` | returns |
| `onStartNative` | worker processes `Start`, `activityState=11`; returns |
| `onResumeNative` | worker processes `Resume`, `activityState=12`; returns |
| `onSurfaceCreatedNative` | worker receives `NativeWindowCreated` + `APP_CMD_INIT_WINDOW` (after `ANativeWindow_fromSurface` returns a fake window) and runs engine start-up (see below); returns after ~0.7 s |
| `onSurfaceChangedNative` | worker receives `NativeWindowDestroyed`/`NativeWindowCreated` commands; `PB2: game thread busy, not waiting any longer for APP_CMD_*`; returns |
| `onWindowFocusChangedNative` | worker processes `WindowFocusChanged`; returns |
| `onWindowInsetsChangedNative` | 3 static Java int calls (`captionBar`, `displayCutout`, `ime`), `WindowInsetsChanged`; returns |
| Summary | 84 distinct import thunks, 288 calls; 21 distinct JNIEnv calls, 15,837 calls (`GetMethodID` x3985, `DeleteLocalRef` x3905, `CallVoidMethodV` x3904, `NewStringUTF` x3901, ...) |

### What the engine does inside `APP_CMD_INIT_WINDOW`

1. Reads `ANativeWindow` size (fake 2400x1080) and Java callbacks (`getCacheDir`, `getPackageCodePath`,
   `ANDROID_GetLargestScreen`, `ANDROID_ResetState`, `ANDROID_getScreenDensity`, `ANDROID_getScreenPPI`).
2. Opens/creates `<filesDir>/device_id` on the host through `fopen`.
3. Opens two assets through `AAssetManager_open` + `funopen`:
   `Data/Additional/Phrases_data.dat` (114,268 B) and `Data/Additional/Phrases_main.dat` (19,358 B).
4. Loops over the phrase table: `ANDROID_ResetPhrases(I)V` then `ANDROID_StorePhrase(ILjava/lang/String;)V`
   about 3,900 times (each with `NewStringUTF` + local ref cleanup).
5. Tries `<filesDir>/receivedURL.dat` (absent).
6. Audio: `slCreateEngine` returns 9 -> the engine degrades (no crash) and spawns a worker thread
   (`start=0x40113f00`) that loops on `usleep(10666)` with a tick-difference check (`cmp x8, #0x1f4`).
7. Graphics: calls `vkCreateInstance` (PLT `0x405b4380`); the stub returns -9. At `0x40179edc`
   (`cbnz w0`) the engine takes its error path `0x4017a0dc`: it calls its error reporter
   `0x4010d2e4` -> `CallVoidMethodV(env, activity, methodID 0x1330, ...)` where methodID `0x1330` resolves to
   `ANDROID_ShowUnsupportedDevice(I)V`, then falls into `0x401131e0`: `mov w0, #1; bl sleep; b 0x401131e0`
   (`while (1) sleep(1);`). The Java side of that callback (`PaybackActivity.java` line 2479) sets
   `mUnsupportedDevice = true`, shows an "Unsupported device" `AlertDialog` and exits on OK.
   Not reached at all: `vkCreateDevice`, `vkCreateAndroidSurfaceKHR`, `vkGetPhysicalDeviceProperties`,
   `vkCreateQueryPool`, shader/pipeline/swapchain setup.

## The wall and what a no-emulator port would still need

The first hard blocker is **Vulkan**. The engine is Vulkan-only (no GLES fallback; `libGLESv2`/`libEGL` are
not imported). Passing it inside this prototype would mean writing a Vulkan ABI bridge: every `VkInstance`,
`VkPhysicalDevice`, `VkDevice`, `VkQueue`, `VkSwapchainKHR` (needs a real Win32 surface and an
`ANativeWindow` -> `HWND` bridge), render pass, pipeline, descriptor set, buffer/image, command buffer and
shader call would have to marshal emulated-ARM64 memory to a host Vulkan implementation (the machine has a
GTX 1650 with a Vulkan driver) and back — functionally a Vulkan translation layer. After that, the same
prototype would still lack: OpenSLES audio output (engine currently degrades to no audio), touch/key input
injection through the looper, Android configuration values, and a Java-side callback shim
(`ANDROID_GetLargestScreen`, `ANDROID_ResetPhrases/StorePhrase`, cloud save / Play Games / billing / ads
callbacks, etc.). That is a multi-month compatibility-layer project, not a switch to flip.

Realistic options remain:

1. **Enable hardware acceleration for the Android emulator** (Windows Hypervisor Platform or AEHD, needs
   Administrator) and run `play_on_pc.cmd` — the prepared path that runs the same ARM64 code with a real
   Android framework, real Vulkan (gfxstream) and audio.
2. **Third-party x86_64 emulator with ARM translation** (BlueStacks 5, GameLoop, LDPlayer 9): install the
   XAPK directly.
3. Keep this prototype as a research/analysis tool; it is deterministic and fast enough (~1 s per run) to
   test shim hypotheses, but it does not make the title playable by itself.

## Opt-in Vulkan bridge: native DLL backend (later addition)

An isolated, disabled-by-default Vulkan bridge (`runtime/vk_bridge.py`, flag `--enable-vk-bridge`)
now loads an optional native x64 helper, `runtime/vk_bridge/vk_bridge.dll`, and delegates every
`vk*` call to its `vkb_dispatch` entry point. The DLL loads the host `vulkan-1.dll` dynamically,
creates a hidden 1280x720 Win32 window, translates Android surfaces to Win32 surfaces, and
implements the instance, physical-device, device-extension, surface-query, `vkCreateDevice`,
`vkGetDeviceQueue` and proc-address calls. Guest memory is accessed through Python read/write
callbacks over the existing sparse Unicorn regions, and `vkGetDeviceProcAddr` /
`vkGetInstanceProcAddr` return synthetic guest-space trampolines that route back through
`vk_bridge.py`; no raw host pointers reach the guest.

The bridge now translates 29 entry points. Beyond the instance, physical-device,
device-extension, surface-query, `vkCreateDevice`, `vkGetDeviceQueue` and proc-address calls,
it implements `vkGetPhysicalDeviceFormatProperties` (12-byte `VkFormatProperties`),
`vkGetPhysicalDeviceMemoryProperties` (520-byte structure), `vkCreateSwapchainKHR` /
`vkGetSwapchainImagesKHR` / `vkDestroySwapchainKHR` on the hidden Win32 surface,
`vkAllocateMemory` / `vkFreeMemory` / `vkMapMemory` / `vkUnmapMemory` /
`vkFlushMappedMemoryRanges` / `vkInvalidateMappedMemoryRanges` (mapped memory is served through
a guest-heap mirror allocated with `Runtime.alloc`; the raw x64 host pointer stays inside the
DLL), and a clean `vkGetDeviceFaultInfoEXT` stub (zero fault counts and zeroed info body,
`VK_SUCCESS`). The 2026-12-21 Windows rerun made 20 `vk*` calls over 11 distinct functions and
hit **0 unimplemented `vk*` functions**; all four format queries now return the real host
feature masks (`0x7a`: linear `0x1dd03`, optimal `0x1dd83`, buffer `0x58`; `0x26`: `0x1dd03` /
`0x1dd83` / `0x20000058`; `0x41`: `0x0` / `0x0` / `0x40`; `0x40`: `0x1dd03` / `0x1dd83` /
`0x20000058`). The engine still calls `ANDROID_ShowUnsupportedDevice` and parks in `sleep(1)`
after those queries, so the current wall is the engine's own device/format validation, not a
missing translation. The engine did not reach the swapchain or device-memory calls in this run
(they are covered by the native self-test, which passes all 29 handlers). If the DLL is absent
or fails to load, `runtime/vk_bridge.py` logs the exact reason and falls back to the
pure-Python ctypes implementation. Details, the full ordered call list and both run logs:
`analysis/vk-bridge.md`, `analysis/vk_bridge_run.log`. Without the flag the runtime behaviour
is unchanged.

## Artefacts added in this pass

| Path | What |
|---|---|
| `runtime/a64runtime.py` | user-mode aarch64 runtime prototype (ELF load + RELR, import/JNI/POSIX/ALooper shims, cooperative thread scheduler, GameActivity lifecycle driver) |
| `runtime/disasm.py` | small Capstone disassembly helper for runtime addresses in `libpayback3.so` |
| `runtime/vk_bridge.py` | opt-in Vulkan bridge: native DLL delegation with callbacks (including the guest mirror allocator) and pure-Python fallback |
| `runtime/vk_bridge/vk_bridge.cpp` | native x64 Vulkan bridge (29 translated entry points, guest-memory marshalling, guest-heap mirrors for `vkMapMemory`, synthetic proc addresses) |
| `runtime/vk_bridge/build.bat` | x64 build script with MSVC / g++ / clang++ auto-detection |
| `analysis/native_runtime.log` | full log of the last `--call all` run (tracked evidence) |
| `analysis/native-runtime.md` | this document |
| `.gitignore` | added `.runtime-data/`, `__pycache__/`, `analysis/native_runtime.out` |

`runtime/a64runtime.py` needs the local copy of `extracted/` (library + assets) and the Python
packages in `requirements.txt` (Unicorn 2.1.4, Capstone 5.0.7), installed with
`pip install -r requirements.txt`; they are not committed (`tools/pylib/` is a gitignored local
install target only; see `AGENTS.md` and `NOTICE`).

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · wrote the user-mode aarch64 runtime prototype and documented its execution trace and Vulkan blocker

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · completed the swapchain/GPU-memory bridge increment, rebuilt and self-tested the 29-handler DLL, and refreshed both run logs and the runtime documentation
