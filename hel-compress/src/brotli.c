/*
 * brotli.c - native brotli (.br, .tar.br) through libbrotli. When the library was not
 * available at build time the callers fall back to the external brotli program.
 */
#include "internal.h"

#ifdef HELC_HAVE_BROTLI
#include <brotli/decode.h>
#include <brotli/encode.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

int brotli_native(void) { return 1; }

#define BUFSZ (256u * 1024)

helc_status brotli_compress_file(const char *in, const char *out, int level, helc_options *o)
{
    FILE *fi = fopen(in, "rb"), *fo = NULL;
    if (!fi) return fail_errno(o, HELC_ERR_IO, "cannot read", in);
    fo = fopen(out, "wb");
    if (!fo) { fclose(fi); return fail_errno(o, HELC_ERR_IO, "cannot write", out); }
    BrotliEncoderState *s = BrotliEncoderCreateInstance(NULL, NULL, NULL);
    uint8_t *ib = malloc(BUFSZ), *ob = malloc(BUFSZ);
    helc_status rc = HELC_OK;
    if (!s || !ib || !ob) { rc = HELC_ERR_NOMEM; goto out; }
    BrotliEncoderSetParameter(s, BROTLI_PARAM_QUALITY, (uint32_t)(level > 0 ? (level > 11 ? 11 : level) : 6));
    BrotliEncoderSetParameter(s, BROTLI_PARAM_LGWIN, 24);
    struct stat sb;
    uint64_t total = fstat(fileno(fi), &sb) == 0 ? (uint64_t)sb.st_size : 0, done = 0;
    int eof = 0;
    while (!eof) {
        size_t n = fread(ib, 1, BUFSZ, fi);
        if (n < BUFSZ) { if (ferror(fi)) { rc = fail_errno(o, HELC_ERR_IO, "read error", in); goto out; } eof = 1; }
        const uint8_t *next = ib;
        size_t avail = n;
        BrotliEncoderOperation op = eof ? BROTLI_OPERATION_FINISH : BROTLI_OPERATION_PROCESS;
        do {
            size_t aout = BUFSZ;
            uint8_t *nout = ob;
            if (!BrotliEncoderCompressStream(s, op, &avail, &next, &aout, &nout, NULL)) { rc = fail(o, HELC_ERR_CRYPTO, "brotli compression failed"); goto out; }
            size_t have = (size_t)(nout - ob);
            if (have && fwrite(ob, 1, have, fo) != have) { rc = fail_errno(o, HELC_ERR_IO, "write error", out); goto out; }
        } while (avail > 0 || BrotliEncoderHasMoreOutput(s));
        done += n;
        if (o->progress) {
            helc_progress p = { done, total, "brotli" };
            if (o->progress(&p, o->user)) { rc = HELC_ERR_CANCELLED; goto out; }
        }
    }
    if (fflush(fo) != 0) rc = fail_errno(o, HELC_ERR_IO, "write error", out);
out:
    if (fclose(fo) != 0 && rc == HELC_OK) rc = fail_errno(o, HELC_ERR_IO, "write error", out);
    fclose(fi);
    if (s) BrotliEncoderDestroyInstance(s);
    free(ib); free(ob);
    return rc;
}

helc_status brotli_decompress_to_fd(const char *in, int out_fd, helc_options *o)
{
    FILE *fi = fopen(in, "rb");
    if (!fi) return fail_errno(o, HELC_ERR_IO, "cannot read", in);
    BrotliDecoderState *s = BrotliDecoderCreateInstance(NULL, NULL, NULL);
    uint8_t *ib = malloc(BUFSZ), *ob = malloc(BUFSZ);
    helc_status rc = HELC_OK;
    if (!s || !ib || !ob) { rc = HELC_ERR_NOMEM; goto out; }
    BrotliDecoderResult r = BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT;
    int eof = 0;
    while (r != BROTLI_DECODER_RESULT_SUCCESS) {
        if (r == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT) {
            if (eof) { rc = fail(o, HELC_ERR_TRUNCATED, "brotli stream is incomplete"); goto out; }
            size_t n = fread(ib, 1, BUFSZ, fi);
            if (n < BUFSZ) { if (ferror(fi)) { rc = fail_errno(o, HELC_ERR_IO, "read error", in); goto out; } eof = 1; }
            const uint8_t *next = ib;
            size_t avail = n;
            for (;;) {
                size_t aout = BUFSZ;
                uint8_t *nout = ob;
                r = BrotliDecoderDecompressStream(s, &avail, &next, &aout, &nout, NULL);
                size_t have = (size_t)(nout - ob);
                const uint8_t *p = ob;
                while (have) {
                    ssize_t w = write(out_fd, p, have);
                    if (w < 0 && errno == EINTR) continue;
                    if (w <= 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot write temporary file", NULL); goto out; }
                    p += w; have -= (size_t)w;
                }
                if (r == BROTLI_DECODER_RESULT_ERROR) { rc = fail(o, HELC_ERR_CORRUPT, "not a valid brotli stream"); goto out; }
                if (r != BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) break;
            }
        } else {
            rc = fail(o, HELC_ERR_CORRUPT, "not a valid brotli stream");
            goto out;
        }
    }
out:
    fclose(fi);
    if (s) BrotliDecoderDestroyInstance(s);
    free(ib); free(ob);
    return rc;
}
#else
int brotli_native(void) { return 0; }
helc_status brotli_compress_file(const char *in, const char *out, int level, helc_options *o)
{ (void)in; (void)out; (void)level; return fail(o, HELC_ERR_UNSUPPORTED, "built without libbrotli"); }
helc_status brotli_decompress_to_fd(const char *in, int out_fd, helc_options *o)
{ (void)in; (void)out_fd; return fail(o, HELC_ERR_UNSUPPORTED, "built without libbrotli"); }
#endif
