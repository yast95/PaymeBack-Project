// Standalone fuzz/stress harness for the ASTC decoder used by the Vulkan bridge.
// Feeds structured and random 128-bit blocks through basisu::astc::decompress
// across all supported block dimensions and both sRGB modes, checking for
// crashes, out-of-range outputs and unexpected success on invalid blocks.
// Build with the MSVC environment from runtime/vk_bridge/build.bat.
#include "../runtime/vk_bridge/astc/astc_decomp.cpp"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>

static uint64_t rng_state = 0x9E3779B97F4A7C15ULL;

static uint64_t xorshift64() {
    uint64_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return rng_state = x;
}

int main(int argc, char** argv) {
    const int iterations = argc > 1 ? atoi(argv[1]) : 200000;
    static const int dims[][2] = {
        {4, 4}, {5, 5}, {6, 6}, {8, 8}, {10, 10}, {12, 12},
        {4, 5}, {5, 4}, {6, 5}, {8, 6}, {10, 5}, {12, 10},
    };
    const int ndim = (int)(sizeof(dims) / sizeof(dims[0]));
    uint8_t block[16];
    uint8_t dst[12 * 12 * 4];

    uint64_t valid = 0, rejected = 0;
    // Sentinel patterns seen in real deferred ASTC readbacks.
    static const uint8_t sentinel_blank[16] = {
        0x00, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00
    };
    for (int k = 0; k < 1000; ++k) {
        if (basisu::astc::decompress(dst, sentinel_blank, (k & 1) != 0, dims[k % ndim][0], dims[k % ndim][1]))
            valid++;
        else
            rejected++;
    }
    if (valid != 0) {
        printf("FAIL: blank sentinel accepted %llu/1000 times\n", (unsigned long long)valid);
        return 1;
    }
    printf("blank sentinel: 1000/1000 rejected\n");

    valid = rejected = 0;
    for (int i = 0; i < iterations; ++i) {
        // Mix: pure random, low-entropy, void-extent-like, and bit-flipped sentinels.
        int mode = i & 3;
        if (mode == 0) {
            for (int b = 0; b < 16; ++b) block[b] = (uint8_t)xorshift64();
        } else if (mode == 1) {
            uint64_t v = xorshift64();
            memcpy(block, &v, 8);
            memcpy(block + 8, &v, 8);
        } else if (mode == 2) {
            memcpy(block, sentinel_blank, 16);
            int nb = (int)(xorshift64() % 16);
            for (int b = 0; b < nb; ++b) block[xorshift64() % 16] ^= (uint8_t)(1u << (xorshift64() % 8));
        } else {
            // Valid void-extent constant-colour block skeleton with random colours.
            memset(block, 0, 16);
            block[0] = 0xFC; block[1] = 0xFD | (uint8_t)(xorshift64() & 0x03);
            for (int b = 4; b < 16; ++b) block[b] = (uint8_t)xorshift64();
        }
        const int w = dims[xorshift64() % ndim][0];
        const int h = dims[xorshift64() % ndim][1];
        const bool srgb = (xorshift64() & 1) != 0;
        memset(dst, 0xAE, sizeof(dst));
        bool ok = basisu::astc::decompress(dst, block, srgb, w, h);
        if (ok) valid++; else rejected++;
        // Every output byte is a uint8 RGBA value; nothing to range-check beyond
        // not writing past the block area (guarded by the 0xAE canary below).
        for (int p = w * h * 4; p < (int)sizeof(dst); ++p) {
            if (dst[p] != 0xAE) {
                printf("FAIL: buffer overrun at %d (block %dx%d) iter %d\n", p, w, h, i);
                return 1;
            }
        }
    }
    printf("ASTC FUZZ PASSED: %d blocks, %llu valid, %llu rejected, 0 crashes, 0 overruns\n",
           iterations, (unsigned long long)valid, (unsigned long long)rejected);
    return 0;
}
