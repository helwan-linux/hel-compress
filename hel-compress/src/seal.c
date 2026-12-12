/*
 * seal.c - the .hce wrapper: encrypts ANY file (a tar.zst, a zip, a 7z...) with
 * the same Argon2id + XChaCha20-Poly1305 construction as .hc. Layout:
 * the 68-byte .hc header with magic "\x89HELE\r\n\x1a", then secretstream
 * frames of up to 1 MiB each (u32 length + ciphertext); the last frame carries
 * TAG_FINAL, so truncation is detected. See docs/FORMAT.md.
 */
#include "internal.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define SEAL_MAGIC "\x89HELE\r\n\x1a"
#define SEAL_CHUNK (1u << 20)

int seal_is_sealed(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char m[8];
    size_t n = fread(m, 1, sizeof m, f);
    fclose(f);
    return n == sizeof m && memcmp(m, SEAL_MAGIC, 8) == 0;
}

helc_status seal_encrypt(const char *in, const char *out, const char *pw, helc_kdf kdf, helc_options *o)
{
    FILE *fi = fopen(in, "rb");
    if (!fi) return fail_errno(o, HELC_ERR_IO, "cannot read", in);
    FILE *fo = fopen(out, "wb");
    if (!fo) { fclose(fi); return fail_errno(o, HELC_ERR_IO, "cannot write", out); }

    helc_status rc = HELC_OK;
    crypt_t cr;
    hdr_t h;
    memset(&h, 0, sizeof h);
    h.version = HELC_FORMAT_VER;
    h.chunk_size = SEAL_CHUNK;
    hbuf scratch = { 0 };
    uint8_t *b1 = malloc(SEAL_CHUNK), *b2 = malloc(SEAL_CHUNK);
    memset(&cr, 0, sizeof cr);
    if (!b1 || !b2) { rc = HELC_ERR_NOMEM; goto out; }

    rc = crypt_setup_encrypt(&cr, pw, kdf, &h);
    if (rc != HELC_OK) { if (rc == HELC_ERR_CRYPTO) fail(o, rc, "key derivation failed (not enough memory?)"); goto out; }
    uint8_t hb[HELC_HDR_SIZE];
    hdr_encode(&h, hb);
    memcpy(hb, SEAL_MAGIC, 8);
    put_u32(hb + 64, (uint32_t)crc32(0, hb, 64));
    if (fwrite(hb, 1, sizeof hb, fo) != sizeof hb) { rc = fail_errno(o, HELC_ERR_IO, "write error", out); goto out; }

    struct stat st;
    uint64_t total = fstat(fileno(fi), &st) == 0 ? (uint64_t)st.st_size : 0, done = 0;
    size_t n1 = fread(b1, 1, SEAL_CHUNK, fi);
    if (n1 == 0) { rc = fail(o, HELC_ERR_INVALID_ARG, "nothing to encrypt"); goto out; }
    for (;;) {
        size_t n2 = fread(b2, 1, SEAL_CHUNK, fi);
        if (n2 == 0 && ferror(fi)) { rc = fail_errno(o, HELC_ERR_IO, "read error", in); goto out; }
        int final = n2 == 0;
        rc = frame_write(fo, &cr, &scratch, b1, n1, final);
        if (rc != HELC_OK) { rc = rc == HELC_ERR_IO ? fail_errno(o, rc, "write error", out) : rc; goto out; }
        done += n1;
        if (o->progress) {
            helc_progress pr = { done, total, "encrypting" };
            if (o->progress(&pr, o->user)) { rc = HELC_ERR_CANCELLED; goto out; }
        }
        if (final) break;
        uint8_t *t = b1; b1 = b2; b2 = t;
        n1 = n2;
    }
    if (fflush(fo) != 0 || fsync(fileno(fo)) != 0) rc = fail_errno(o, HELC_ERR_IO, "write error", out);
out:
    if (fclose(fo) != 0 && rc == HELC_OK) rc = fail_errno(o, HELC_ERR_IO, "write error", out);
    fclose(fi);
    crypt_wipe(&cr);
    hbuf_free(&scratch);
    free(b1); free(b2);
    return rc;
}

helc_status seal_decrypt_to_fd(const char *in, int out_fd, const char *pw, helc_options *o)
{
    FILE *fi = fopen(in, "rb");
    if (!fi) return fail_errno(o, HELC_ERR_IO, "cannot read", in);
    helc_status rc;
    crypt_t cr;
    memset(&cr, 0, sizeof cr);
    hbuf body = { 0 }, scratch = { 0 };

    uint8_t raw[HELC_HDR_SIZE];
    if (fread(raw, 1, sizeof raw, fi) != sizeof raw) { rc = HELC_ERR_TRUNCATED; goto out; }
    if (memcmp(raw, SEAL_MAGIC, 8) != 0) { rc = HELC_ERR_FORMAT; goto out; }
    if (get_u32(raw + 64) != (uint32_t)crc32(0, raw, 64)) { rc = HELC_ERR_CORRUPT; goto out; }
    uint8_t tmp[HELC_HDR_SIZE];
    memcpy(tmp, raw, sizeof tmp);
    memcpy(tmp, HELC_MAGIC, 8);
    put_u32(tmp + 64, (uint32_t)crc32(0, tmp, 64));
    hdr_t h;
    rc = hdr_decode(tmp, &h);
    if (rc != HELC_OK) goto out;
    if (!(h.flags & HELC_FLAG_ENCRYPTED) || h.chunk_size != SEAL_CHUNK) { rc = HELC_ERR_CORRUPT; goto out; }
    rc = crypt_setup_decrypt(&cr, pw, &h);
    if (rc != HELC_OK) goto out;

    struct stat st;
    uint64_t total = fstat(fileno(fi), &st) == 0 ? (uint64_t)st.st_size : 0;
    for (;;) {
        int final = 0;
        rc = frame_read(fi, &cr, SEAL_CHUNK, &body, &scratch, 0, &final);
        if (rc != HELC_OK) goto out;
        const uint8_t *p = body.p;
        size_t left = body.len;
        while (left) {
            ssize_t w = write(out_fd, p, left);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot write temporary file", NULL); goto out; }
            p += w; left -= (size_t)w;
        }
        if (o->progress) {
            long pos = ftell(fi);
            helc_progress pr = { pos > 0 ? (uint64_t)pos : 0, total, "decrypting" };
            if (o->progress(&pr, o->user)) { rc = HELC_ERR_CANCELLED; goto out; }
        }
        if (final) break;
    }
    if (fgetc(fi) != EOF) rc = HELC_ERR_CORRUPT;       /* trailing garbage */
out:
    fclose(fi);
    crypt_wipe(&cr);
    hbuf_free(&body);
    hbuf_free(&scratch);
    if (rc == HELC_ERR_BAD_PASSWORD && !o->detail[0]) fail(o, rc, "wrong password, or the file was modified");
    return rc;
}
