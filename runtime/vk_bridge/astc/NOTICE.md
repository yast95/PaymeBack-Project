# Third-party notice: ASTC LDR decoder

The files in this directory are vendored from the `astc_dec` project:

- Repository: https://github.com/richgel999/astc_dec
- Commit: `0b45f6c772e34878ebc7f989ba83f753034b49fe`
- License: Apache License 2.0 (see `LICENSE` in this directory)

Upstream `astc_dec` is a single-source-file LDR ASTC decompressor derived from
the drawElements Quality Program (deqp) ASTC utilities, Copyright 2016 The
Android Open Source Project, also licensed under Apache License 2.0. The
upstream README also credits the Basis Universal variant of the same decoder.

## Local changes

- Renamed `astc_decomp.h` to `basisu_astc_decomp.h` so the existing
  `#include "basisu_astc_decomp.h"` in `astc_decomp.cpp` resolves unchanged.
- Added `#include <cstdint>` to the header for standalone MSVC builds.
- `astc_decomp.cpp` is compiled into the native Vulkan bridge and used only to
  decode LDR ASTC blocks when the bridge substitutes an ASTC guest image with
  an RGBA8 host image.

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · integrated the vendored
decoder and the ASTC-to-RGBA8 image substitution in the opt-in Vulkan bridge.
