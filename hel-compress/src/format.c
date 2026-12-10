/*
 * format.c - the .hc container: header, optional authenticated encryption,
 * framing and entry metadata. The byte layout is documented in docs/FORMAT.md.
 */
#include "internal.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <zlib.h>

/* Bounds accepted when reading an archive: protects against hostile headers
 * that would make us allocate gigabytes during key derivation. */
#define KDF_MAX_OPS      12u
#define KDF_MAX_MEM_KIB  (2u * 1024 * 1024)   /* 2 GiB */

/* ------------------------------------------------------------------ */
/* Header                                                              */
/* ------------------------------------------------------------------ */
void hdr_encode(const hdr_t *h, uint8_t out[HELC_HDR_SIZE])
{
    memset(out, 0, HELC_HDR_SIZE);
    memcpy(out, HELC_MAGIC, HELC_MAGIC_LEN);
    put_u16(out + 8, h->version);
    put_u16(out + 10, h->flags);
    put_u32(out + 12, h->chunk_size);
    put_u32(out + 16, h->kdf_ops);
    put_u32(out + 20, h->kdf_mem_kib);
    memcpy(out + 24, h->salt, 16);
    memcpy(out + 40, h->ss, sizeof h->ss);
    put_u32(out + 64, (uint32_t)crc32(0, out, 64));
}

helc_status hdr_decode(const uint8_t in[HELC_HDR_SIZE], hdr_t *h)
{
    if (memcmp(in, HELC_MAGIC, HELC_MAGIC_LEN) != 0) return HELC_ERR_FORMAT;
    if (get_u32(in + 64) != (uint32_t)crc32(0, in, 64)) return HELC_ERR_CORRUPT;
    h->version = get_u16(in + 8);
    h->flags = get_u16(in + 10);
    h->chunk_size = get_u32(in + 12);
    h->kdf_ops = get_u32(in + 16);
    h->kdf_mem_kib = get_u32(in + 20);
    memcpy(h->salt, in + 24, 16);
    memcpy(h->ss, in + 40, sizeof h->ss);
    if (h->version == 0 || h->version > HELC_FORMAT_VER) return HELC_ERR_UNSUPPORTED;
    if (h->flags & ~HELC_FLAG_ENCRYPTED) return HELC_ERR_UNSUPPORTED;
    if (h->chunk_size < HELC_MIN_CHUNK || h->chunk_size > HELC_MAX_CHUNK) return HELC_ERR_CORRUPT;
    if (h->flags & HELC_FLAG_ENCRYPTED) {
        if (h->kdf_ops < 1 || h->kdf_ops > KDF_MAX_OPS) return HELC_ERR_CORRUPT;
        if (h->kdf_mem_kib < 8 || h->kdf_mem_kib > KDF_MAX_MEM_KIB) return HELC_ERR_CORRUPT;
    }
    return HELC_OK;
}

/* ------------------------------------------------------------------ */
/* Encryption: Argon2id -> XChaCha20-Poly1305 secretstream             */
/* ------------------------------------------------------------------ */
static int derive_key(crypt_t *c, const char *pw, const hdr_t *h)
{
    if (sodium_init() < 0) return -1;
    return crypto_pwhash(c->key, sizeof c->key, pw, strlen(pw), h->salt,
                         h->kdf_ops, (size_t)h->kdf_mem_kib * 1024u,
                         crypto_pwhash_ALG_ARGON2ID13);
}

helc_status crypt_setup_encrypt(crypt_t *c, const char *pw, helc_kdf kdf, hdr_t *h)
{
    memset(c, 0, sizeof *c);
    if (!pw || !*pw) return HELC_ERR_INVALID_ARG;
    if (sodium_init() < 0) return HELC_ERR_CRYPTO;
    switch (kdf) {
    case HELC_KDF_INTERACTIVE:
        h->kdf_ops = crypto_pwhash_OPSLIMIT_INTERACTIVE;
        h->kdf_mem_kib = (uint32_t)(crypto_pwhash_MEMLIMIT_INTERACTIVE / 1024);
        break;
    case HELC_KDF_SENSITIVE:
        h->kdf_ops = crypto_pwhash_OPSLIMIT_SENSITIVE;
        h->kdf_mem_kib = (uint32_t)(crypto_pwhash_MEMLIMIT_SENSITIVE / 1024);
        break;
    default:
        h->kdf_ops = crypto_pwhash_OPSLIMIT_MODERATE;
        h->kdf_mem_kib = (uint32_t)(crypto_pwhash_MEMLIMIT_MODERATE / 1024);
        break;
    }
    h->flags |= HELC_FLAG_ENCRYPTED;
    randombytes_buf(h->salt, sizeof h->salt);
    if (derive_key(c, pw, h) != 0) return HELC_ERR_CRYPTO;
    if (crypto_secretstream_xchacha20poly1305_init_push(&c->st, h->ss, c->key) != 0)
        return HELC_ERR_CRYPTO;
    hdr_encode(h, c->hdr_ad);
    c->enabled = 1;
    c->first = 1;
    return HELC_OK;
}

helc_status crypt_setup_decrypt(crypt_t *c, const char *pw, const hdr_t *h)
{
    memset(c, 0, sizeof *c);
    if (!pw) return HELC_ERR_PASSWORD_REQUIRED;
    if (derive_key(c, pw, h) != 0) return HELC_ERR_CRYPTO;   /* usually out of memory */
    if (crypto_secretstream_xchacha20poly1305_init_pull(&c->st, h->ss, c->key) != 0)
        return HELC_ERR_CRYPTO;
    hdr_encode(h, c->hdr_ad);
    c->enabled = 1;
    c->first = 1;
    return HELC_OK;
}

void crypt_wipe(crypt_t *c)
{
    sodium_memzero(c, sizeof *c);
}

/* ------------------------------------------------------------------ */
/* Frames                                                              */
/* ------------------------------------------------------------------ */
helc_status frame_write(FILE *f, crypt_t *c, hbuf *scratch,
                        const uint8_t *body, size_t n, int final)
{
    uint8_t lenb[4], crcb[4];
    if (n == 0 || n > UINT32_MAX - 64) return HELC_ERR_INVALID_ARG;

    if (c && c->enabled) {
        size_t clen_max = n + crypto_secretstream_xchacha20poly1305_ABYTES;
        if (hbuf_reserve(scratch, clen_max) != 0) return HELC_ERR_NOMEM;
        unsigned long long clen = 0;
        unsigned char tag = final ? crypto_secretstream_xchacha20poly1305_TAG_FINAL
                                  : crypto_secretstream_xchacha20poly1305_TAG_MESSAGE;
        const uint8_t *ad = c->first ? c->hdr_ad : NULL;
        if (crypto_secretstream_xchacha20poly1305_push(&c->st, scratch->p, &clen, body, n,
                                                       ad, ad ? HELC_HDR_SIZE : 0, tag) != 0)
            return HELC_ERR_CRYPTO;
        c->first = 0;
        put_u32(lenb, (uint32_t)clen);
        if (fwrite(lenb, 1, 4, f) != 4 || fwrite(scratch->p, 1, clen, f) != clen) return HELC_ERR_IO;
        return HELC_OK;
    }

    put_u32(lenb, (uint32_t)n);
    put_u32(crcb, (uint32_t)crc32(0, body, (uInt)n));
    if (fwrite(lenb, 1, 4, f) != 4 || fwrite(body, 1, n, f) != n || fwrite(crcb, 1, 4, f) != 4)
        return HELC_ERR_IO;
    return HELC_OK;
}

helc_status frame_read(FILE *f, crypt_t *c, size_t max_body, hbuf *body,
                       hbuf *scratch, int skip_data, int *is_final)
{
    uint8_t lenb[4], crcb[4];
    size_t got = fread(lenb, 1, 4, f);
    if (got != 4) return ferror(f) ? HELC_ERR_IO : HELC_ERR_TRUNCATED;
    uint32_t len = get_u32(lenb);
    *is_final = 0;

    if (c && c->enabled) {
        const size_t ab = crypto_secretstream_xchacha20poly1305_ABYTES;
        if (len < ab + 1 || len > max_body + ab) return HELC_ERR_CORRUPT;
        if (hbuf_reserve(scratch, len) != 0 || hbuf_reserve(body, len) != 0) return HELC_ERR_NOMEM;
        if (fread(scratch->p, 1, len, f) != len) return ferror(f) ? HELC_ERR_IO : HELC_ERR_TRUNCATED;
        unsigned long long mlen = 0;
        unsigned char tag = 0;
        const uint8_t *ad = c->first ? c->hdr_ad : NULL;
        if (crypto_secretstream_xchacha20poly1305_pull(&c->st, body->p, &mlen, &tag, scratch->p, len,
                                                       ad, ad ? HELC_HDR_SIZE : 0) != 0)
            return c->first ? HELC_ERR_BAD_PASSWORD : HELC_ERR_CORRUPT;
        c->first = 0;
        if (tag == crypto_secretstream_xchacha20poly1305_TAG_FINAL) *is_final = 1;
        else if (tag != crypto_secretstream_xchacha20poly1305_TAG_MESSAGE) return HELC_ERR_CORRUPT;
        body->len = (size_t)mlen;
        return HELC_OK;
    }

    if (len < 1 || len > max_body) return HELC_ERR_CORRUPT;
    if (hbuf_reserve(body, len) != 0) return HELC_ERR_NOMEM;

    if (skip_data) {
        int t = fgetc(f);
        if (t == EOF) return ferror(f) ? HELC_ERR_IO : HELC_ERR_TRUNCATED;
        if (t == FT_DATA) {
            if (fseeko(f, (off_t)(len - 1) + 4, SEEK_CUR) != 0) return HELC_ERR_IO;
            body->len = 0;
            return HELC_OK;
        }
        body->p[0] = (uint8_t)t;
        if (len > 1 && fread(body->p + 1, 1, len - 1, f) != len - 1)
            return ferror(f) ? HELC_ERR_IO : HELC_ERR_TRUNCATED;
    } else if (fread(body->p, 1, len, f) != len) {
        return ferror(f) ? HELC_ERR_IO : HELC_ERR_TRUNCATED;
    }
    if (fread(crcb, 1, 4, f) != 4) return ferror(f) ? HELC_ERR_IO : HELC_ERR_TRUNCATED;
#ifndef HELC_FUZZING
    if (get_u32(crcb) != (uint32_t)crc32(0, body->p, (uInt)len)) return HELC_ERR_CORRUPT;
#endif
    body->len = len;
    *is_final = (body->p[0] == FT_END);
    return HELC_OK;
}

/* ------------------------------------------------------------------ */
/* Reader                                                              */
/* ------------------------------------------------------------------ */
helc_status rd_open(rd_t *r, const char *path, const char *password, helc_options *o)
{
    memset(r, 0, sizeof *r);
    r->f = fopen(path, "rb");
    if (!r->f) return fail_errno(o, HELC_ERR_IO, "cannot open", path);
    setvbuf(r->f, NULL, _IOFBF, 1 << 20);

    struct stat st;
    if (fstat(fileno(r->f), &st) == 0) r->file_size = (uint64_t)st.st_size;

    uint8_t raw[HELC_HDR_SIZE];
    size_t got = fread(raw, 1, sizeof raw, r->f);
    helc_status s;
    if (got < HELC_MAGIC_LEN || memcmp(raw, HELC_MAGIC, HELC_MAGIC_LEN) != 0) {
        s = HELC_ERR_FORMAT;
        goto err;
    }
    if (got < sizeof raw) { s = HELC_ERR_TRUNCATED; goto err; }
    s = hdr_decode(raw, &r->hdr);
    if (s != HELC_OK) goto err;
    r->max_body = (size_t)r->hdr.chunk_size + HELC_META_SLACK;

    if (r->hdr.flags & HELC_FLAG_ENCRYPTED) {
        if (!password || !*password) { s = HELC_ERR_PASSWORD_REQUIRED; goto err; }
        s = crypt_setup_decrypt(&r->cr, password, &r->hdr);
        if (s != HELC_OK) {
            if (s == HELC_ERR_CRYPTO) fail(o, s, "key derivation failed (not enough memory?)");
            goto err;
        }
    }
    return HELC_OK;
err:
    fclose(r->f);
    r->f = NULL;
    crypt_wipe(&r->cr);
    return s;
}

void rd_close(rd_t *r)
{
    if (r->f) fclose(r->f);
    r->f = NULL;
    hbuf_free(&r->scratch);
    crypt_wipe(&r->cr);
}

helc_status rd_next(rd_t *r, hbuf *body, int skip_data, int *final)
{
    int tagfinal = 0;
    helc_status s = frame_read(r->f, &r->cr, r->max_body, body, &r->scratch, skip_data, &tagfinal);
    if (s != HELC_OK) return s;
    *final = 0;
    if (body->len == 0) return HELC_OK;               /* skipped data frame */
    int is_end = body->p[0] == FT_END;
    if (is_end != (tagfinal != 0)) return HELC_ERR_CORRUPT;
    if (is_end) {
        *final = 1;
        if (fgetc(r->f) != EOF) return HELC_ERR_CORRUPT;  /* trailing garbage */
    }
    return HELC_OK;
}

/* ------------------------------------------------------------------ */
/* META frames                                                         */
/* ------------------------------------------------------------------ */
#define META_FIXED META_FIXED_SIZE

helc_status meta_encode(hbuf *out, const meta_t *m)
{
    size_t total = META_FIXED + m->path_len + m->link_len;
    if (hbuf_reserve(out, total + 2) != 0) return HELC_ERR_NOMEM;
    uint8_t *p = out->p;
    p[0] = FT_META;
    p[1] = (uint8_t)m->kind;
    put_u32(p + 2, m->mode);
    put_u64(p + 6, (uint64_t)m->mtime_sec);
    put_u32(p + 14, m->mtime_nsec);
    put_u64(p + 18, m->size);
    put_u32(p + 26, m->path_len);
    put_u32(p + 30, m->link_len);
    memcpy(p + META_FIXED, m->path, m->path_len);
    if (m->link_len) memcpy(p + META_FIXED + m->path_len, m->link, m->link_len);
    out->len = total;
    return HELC_OK;
}

helc_status meta_decode(hbuf *body, meta_t *m)
{
    if (body->len < META_FIXED || body->p[0] != FT_META) return HELC_ERR_CORRUPT;
    if (hbuf_reserve(body, body->len + 2) != 0) return HELC_ERR_NOMEM;
    uint8_t *p = body->p;
    memset(m, 0, sizeof *m);
    m->kind = p[1];
    m->mode = get_u32(p + 2);
    m->mtime_sec = (int64_t)get_u64(p + 6);
    m->mtime_nsec = get_u32(p + 14);
    m->size = get_u64(p + 18);
    m->path_len = get_u32(p + 26);
    m->link_len = get_u32(p + 30);

    if (m->kind < HELC_ENTRY_FILE || m->kind > HELC_ENTRY_SYMLINK) return HELC_ERR_CORRUPT;
    if (m->path_len < 1 || m->path_len > HELC_MAX_PATH_READ || m->link_len > HELC_MAX_PATH_READ)
        return HELC_ERR_CORRUPT;
    if ((uint64_t)META_FIXED + m->path_len + m->link_len != body->len) return HELC_ERR_CORRUPT;
    if (m->mtime_nsec >= 1000000000u) return HELC_ERR_CORRUPT;
    if (m->size > (uint64_t)INT64_MAX) return HELC_ERR_CORRUPT;
    if (m->kind != HELC_ENTRY_FILE && m->size != 0) return HELC_ERR_CORRUPT;
    if (m->kind == HELC_ENTRY_SYMLINK ? m->link_len < 1 : m->link_len != 0) return HELC_ERR_CORRUPT;

    char *path = (char *)p + META_FIXED;
    if (m->link_len) {
        /* make room for the path's NUL terminator without clobbering the link */
        memmove(path + m->path_len + 1, path + m->path_len, m->link_len);
        m->link = path + m->path_len + 1;
        path[m->path_len + 1 + m->link_len] = 0;
        if (memchr(m->link, 0, m->link_len)) return HELC_ERR_CORRUPT;
    }
    path[m->path_len] = 0;
    m->path = path;
    return HELC_OK;
}
