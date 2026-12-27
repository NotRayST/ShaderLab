#pragma once

#include <climits>
#include <cstdlib>
#include <cstdint>
#include <cstring>

#include "../third_party/miniz/miniz.h"

// zlib compression hook for stb_image_write using miniz (levels 1-3 for fast lossless png export)
static inline unsigned char *fast_zlib_compress(unsigned char *data, int data_len, int *out_len, int quality) {
    if (!data || data_len < 0 || !out_len) return nullptr;

    const mz_ulong src_len = static_cast<mz_ulong>(data_len);
    const mz_ulong bound = mz_compressBound(src_len);
    if (bound == 0 || bound > static_cast<mz_ulong>(INT_MAX)) return nullptr;

    unsigned char *out = static_cast<unsigned char *>(malloc(bound));
    if (!out) return nullptr;

    int level = MZ_BEST_SPEED;
    if (quality >= 1 && quality <= 3) {
        level = quality;
    }

    mz_ulong comp_len = bound;
    const int rc = mz_compress2(out, &comp_len, data, src_len, level);
    if (rc != MZ_OK || comp_len > static_cast<mz_ulong>(INT_MAX)) {
        free(out);
        return nullptr;
    }

    if (comp_len > 0 && comp_len < bound) {
        unsigned char *shrunk = static_cast<unsigned char *>(realloc(out, comp_len));
        if (shrunk) {
            out = shrunk;
        }
    }

    *out_len = static_cast<int>(comp_len);
    return out;
}

#ifndef STBIW_ZLIB_COMPRESS
#define STBIW_ZLIB_COMPRESS fast_zlib_compress
#endif
