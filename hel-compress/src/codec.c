#include "internal.h"

#include <bzlib.h>
#include <lzma.h>
#include <stdlib.h>
#include <zlib.h>
#include <zstd.h>

/* method ids are stored in the archive: 0 store, 1 zstd, 2 deflate, 3 bzip2, 4 xz */

struct codec_tls {
    ZSTD_CCtx *cc;
    ZSTD_DCtx *dc;
};

codec_tls *codec_tls_new(void)
{
    codec_tls *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->cc = ZSTD_createCCtx();
    t->dc = ZSTD_createDCtx();
    if (!t->cc || !t->dc) { codec_tls_free(t); return NULL; }
    return t;
}

void codec_tls_free(codec_tls *t)
{
    if (!t) return;
    ZSTD_freeCCtx(t->cc);
    ZSTD_freeDCtx(t->dc);
    free(t);
}

size_t codec_bound(size_t chunk)
{
    size_t b = ZSTD_compressBound(chunk);
    size_t z = compressBound((uLong)chunk);
    size_t bz = chunk + chunk / 100 + 700;
    size_t xz = lzma_stream_buffer_bound(chunk);
    if (z > b) b = z;
    if (bz > b) b = bz;
    if (xz > b) b = xz;
    return b + 64;
}

int codec_default_level(int method)
{
    switch (method) {
    case HELC_ALGO_ZSTD:    return 3;
    case HELC_ALGO_DEFLATE: return 6;
    case HELC_ALGO_BZIP2:   return 9;
    case HELC_ALGO_XZ:      return 6;
    }
    return 0;
}

int codec_clamp_level(int method, int level)
{
    int lo = 1, hi = 1;
    switch (method) {
    case HELC_ALGO_ZSTD:    lo = 1; hi = ZSTD_maxCLevel(); break;
    case HELC_ALGO_DEFLATE: lo = 1; hi = 9; break;
    case HELC_ALGO_BZIP2:   lo = 1; hi = 9; break;
    case HELC_ALGO_XZ:      lo = 1; hi = 9; break;
    default: return 0;
    }
    if (level == 0) return codec_default_level(method);
    if (level < lo) return lo;
    if (level > hi) return hi;
    return level;
}

int codec_compress(codec_tls *t, int method, int level, uint32_t chunk,
                   const uint8_t *in, size_t n, uint8_t *out, size_t cap, size_t *outlen)
{
    switch (method) {
    case HELC_ALGO_ZSTD: {
        size_t r = ZSTD_compressCCtx(t->cc, out, cap, in, n, level);
        if (ZSTD_isError(r)) return -1;
        *outlen = r;
        return 0;
    }
    case HELC_ALGO_DEFLATE: {
        uLongf dl = (uLongf)cap;
        if (compress2(out, &dl, in, (uLong)n, level) != Z_OK) return -1;
        *outlen = dl;
        return 0;
    }
    case HELC_ALGO_BZIP2: {
        unsigned int dl = (unsigned int)cap;
        if (BZ2_bzBuffToBuffCompress((char *)out, &dl, (char *)(uintptr_t)in,
                                     (unsigned int)n, level, 0, 0) != BZ_OK)
            return -1;
        *outlen = dl;
        return 0;
    }
    case HELC_ALGO_XZ: {
        lzma_options_lzma opt;
        if (lzma_lzma_preset(&opt, (uint32_t)level)) return -1;
        /* A dictionary larger than the chunk is wasted memory per thread. */
        uint32_t want = chunk < LZMA_DICT_SIZE_MIN ? LZMA_DICT_SIZE_MIN : chunk;
        if (opt.dict_size > want) opt.dict_size = want;
        lzma_filter f[2] = { { LZMA_FILTER_LZMA2, &opt }, { LZMA_VLI_UNKNOWN, NULL } };
        size_t pos = 0;
        if (lzma_stream_buffer_encode(f, LZMA_CHECK_NONE, NULL, in, n, out, &pos, cap) != LZMA_OK)
            return -1;
        *outlen = pos;
        return 0;
    }
    }
    return -1;
}

int codec_decompress(codec_tls *t, int method, const uint8_t *in, size_t n,
                     uint8_t *out, size_t expected)
{
    switch (method) {
    case HELC_ALGO_STORE:
        if (n != expected) return -1;
        memcpy(out, in, n);
        return 0;
    case HELC_ALGO_ZSTD: {
        size_t r = ZSTD_decompressDCtx(t->dc, out, expected, in, n);
        return (!ZSTD_isError(r) && r == expected) ? 0 : -1;
    }
    case HELC_ALGO_DEFLATE: {
        z_stream zs;
        memset(&zs, 0, sizeof zs);
        if (inflateInit(&zs) != Z_OK) return -1;
        zs.next_in = (Bytef *)(uintptr_t)in;
        zs.avail_in = (uInt)n;
        zs.next_out = out;
        zs.avail_out = (uInt)expected;
        int r = inflate(&zs, Z_FINISH);
        int ok = (r == Z_STREAM_END && zs.total_out == expected && zs.avail_in == 0);
        inflateEnd(&zs);
        return ok ? 0 : -1;
    }
    case HELC_ALGO_BZIP2: {
        unsigned int dl = (unsigned int)expected;
        if (BZ2_bzBuffToBuffDecompress((char *)out, &dl, (char *)(uintptr_t)in,
                                       (unsigned int)n, 0, 0) != BZ_OK)
            return -1;
        return dl == expected ? 0 : -1;
    }
    case HELC_ALGO_XZ: {
        uint64_t memlimit = 256ull << 20;
        size_t ip = 0, op = 0;
        if (lzma_stream_buffer_decode(&memlimit, 0, NULL, in, &ip, n, out, &op, expected) != LZMA_OK)
            return -1;
        return (op == expected && ip == n) ? 0 : -1;
    }
    }
    return -1;
}
