Patched local Unicorn 2.1.4 DLL (Windows x64, ARM64-only build)
==============================================================

This file (`unicorn.dll`) is a custom build of upstream Unicorn 2.1.4
(https://github.com/unicorn-engine/unicorn, tag 2.1.4, GPLv2) built with MSVC
(VS 18 Community) on this PC to fix fatal crashes on Windows 10 (19045).

It is ALREADY installed into the `py -3` (Python 3.14) package at:
  C:\Users\Ramzz\AppData\Local\Python\pythoncore-3.14-64\Lib\site-packages\unicorn\lib\unicorn.dll
(original upstream wheel DLL backed up next to it as `unicorn.dll.orig`).

Three local patches applied to Unicorn 2.1.4 source:
1. `qemu/accel/tcg/translate-all.c` (`alloc_code_gen_buffer`):
   Commit the JIT code buffer eagerly (`MEM_RESERVE | MEM_COMMIT`) instead of lazy
   commit via a hand-written machine-code SEH trampoline registered with
   `AddVectoredExceptionHandler`. Windows CFG/fast-fail rejected that trampoline
   (0xC0000409, exit code 127) as soon as `uc_emu_start` ran.
2. `qemu/util/simple-jmp-win64.asm` + `qemu/include/sysemu/os-win32.h`:
   Use a direct register-saving setjmp/longjmp pair (`uc_simple_setjmp` /
   `uc_simple_longjmp`) instead of UCRT `_setjmp`/`longjmp`, avoiding UCRT stack
   unwinding (`RtlUnwindEx`) across JIT-generated code.
3. `qemu/tcg/tcg-op-gvec.c` (`choose_vector_type`):
   Return 0 so TCG `gvec` operations (like NEON `dup v0.2d, x8`) use scalar i64
   expansion instead of TCG vector temporary slots, which faulted with a host
   read at 0xFFFFFFFFFFFFFFFF on this Windows build.

Build flags (LTCG build, ~12-15% faster game startup than plain /O2):
`CMAKE_C_FLAGS="/GS- /O2 /Ob2 /Oi /Ot /GL"`,
`CMAKE_CXX_FLAGS="/GS- /O2 /Ob2 /Oi /Ot /GL /EHsc"`,
`CMAKE_SHARED_LINKER_FLAGS="/LTCG"`, `CMAKE_STATIC_LINKER_FLAGS="/LTCG"`,
`UNICORN_ARCH=aarch64`, `BUILD_SHARED_LIBS=ON`.
(The earlier non-LTCG DLL is kept here as `unicorn_noltcg.dll.bak`.)

To reinstall after running `pip install --force-reinstall unicorn==2.1.4`:
  copy /Y tools\unicorn_local\unicorn.dll "C:\Users\Ramzz\AppData\Local\Python\pythoncore-3.14-64\Lib\site-packages\unicorn\lib\unicorn.dll"

Code signing:
- `play_native.exe` and `runtime/vk_bridge/vk_bridge.dll` are signed with the
  self-signed Authenticode certificate `CN=y.as95` (thumbprint
  5184AC4DE94718CE3819022B101360049D46D2AC) in `Cert:\CurrentUser\My` and its public
  key added to `Cert:\CurrentUser\Root` for local trust.
- Self-signed signing proves publisher name `y.as95` and file integrity on this PC,
  but Microsoft SmartScreen may still show a blue prompt ("More info" -> "Run anyway")
  because SmartScreen only trusts paid EV/CA certificates or reputation.
