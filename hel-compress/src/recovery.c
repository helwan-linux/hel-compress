/*
 * recovery.c - recovery records: Reed-Solomon erasure coding over GF(256).
 *
 * The archive is viewed as k equal "data shards" of B bytes (the last one zero padded).
 * m parity shards are computed with a Cauchy matrix, so ANY m damaged shards (data or parity)
 * can be rebuilt. Every shard has a CRC32 in the sidecar, which tells us which ones are
 * damaged (an erasure code needs to know the positions).
 *
 * Sidecar "<archive>.hcr":   head | parity (m*B) | head | u32 headlen
 *   head = magic(8) ver(4) file_size(8) B(4) k(2) m(2) crc[k+m](4 each) headcrc(4)
 * The head is stored twice so that damage to one copy does not lose the record.
 */
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define RS_MAGIC "\x89HELR\r\n\x1a"
#define RS_VER 1
#define STRIP (64u * 1024)
#define RS_MAXK 128
#define RS_FIXED 26             /* magic 8 + ver 4 + size 8 + B 4 + k 2 + m 2 */

static uint8_t gf_exp[512], gf_log[256];
static uint8_t gf_mul_t[256][256];
static int gf_ready;

static void gf_init(void)
{
    if (gf_ready) return;
    int x = 1;
    for (int i = 0; i < 255; i++) {
        gf_exp[i] = (uint8_t)x;
        gf_log[x] = (uint8_t)i;
        x <<= 1;
        if (x & 0x100) x ^= 0x11d;
    }
    for (int i = 255; i < 512; i++) gf_exp[i] = gf_exp[i - 255];
    for (int a = 0; a < 256; a++)
        for (int b = 0; b < 256; b++)
            gf_mul_t[a][b] = (a && b) ? gf_exp[gf_log[a] + gf_log[b]] : 0;
    gf_ready = 1;
}
static uint8_t gf_inv(uint8_t a) { return gf_exp[255 - gf_log[a]]; }

static void mul_acc(uint8_t *dst, const uint8_t *src, uint8_t c, size_t n)
{
    if (!c) return;
    if (c == 1) { for (size_t i = 0; i < n; i++) dst[i] ^= src[i]; return; }
    const uint8_t *t = gf_mul_t[c];
    for (size_t i = 0; i < n; i++) dst[i] ^= t[src[i]];
}

/* Cauchy coefficient of parity row i for data shard j (m parity rows) */
static uint8_t coef(int m, int i, int j) { return gf_inv((uint8_t)(i ^ (m + j))); }

typedef struct {
    uint64_t size;
    uint32_t B;
    int k, m;
    uint32_t *crc;          /* k + m */
    size_t headlen;
} rhead;

void helc_recovery_path(const char *archive, char *out, size_t cap) { snprintf(out, cap, "%s.hcr", archive); }
int rs_sidecar_exists(const char *archive)
{
    char p[4200];
    helc_recovery_path(archive, p, sizeof p);
    return access(p, R_OK) == 0;
}

static size_t head_len(int k, int m) { return RS_FIXED + 4u * (size_t)(k + m) + 4; }

static void head_encode(const rhead *h, uint8_t *b)
{
    memcpy(b, RS_MAGIC, 8);
    put_u32(b + 8, RS_VER);
    put_u64(b + 12, h->size);
    put_u32(b + 20, h->B);
    b[24] = (uint8_t)h->k; b[25] = (uint8_t)h->m;           /* k, m <= 255 */
    for (int i = 0; i < h->k + h->m; i++) put_u32(b + RS_FIXED + 4 * i, h->crc[i]);
    size_t n = RS_FIXED + 4u * (size_t)(h->k + h->m);
    put_u32(b + n, (uint32_t)crc32(0, b, (uInt)n));
}

static int head_decode(const uint8_t *b, size_t avail, rhead *h)
{
    if (avail < RS_FIXED + 4 || memcmp(b, RS_MAGIC, 8) != 0 || get_u32(b + 8) != RS_VER) return -1;
    h->size = get_u64(b + 12);
    h->B = get_u32(b + 20);
    h->k = b[24]; h->m = b[25];
    if (h->k < 1 || h->m < 1 || h->k + h->m > 255 || h->B == 0 || h->size == 0) return -1;
    size_t n = RS_FIXED + 4u * (size_t)(h->k + h->m);
    if (avail < n + 4 || get_u32(b + n) != (uint32_t)crc32(0, b, (uInt)n)) return -1;
    h->crc = malloc(sizeof(uint32_t) * (size_t)(h->k + h->m));
    if (!h->crc) return -1;
    for (int i = 0; i < h->k + h->m; i++) h->crc[i] = get_u32(b + RS_FIXED + 4 * i);
    h->headlen = n + 4;
    if ((uint64_t)h->B * (uint64_t)h->k < h->size || (uint64_t)h->B * (uint64_t)(h->k - 1) >= h->size) { free(h->crc); h->crc = NULL; return -1; }
    return 0;
}

static ssize_t pread_full(int fd, void *buf, size_t n, uint64_t off)
{
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, (uint8_t *)buf + got, n - got, (off_t)(off + got));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -1;
        if (r == 0) break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}
static int pwrite_full(int fd, const void *buf, size_t n, uint64_t off)
{
    size_t done = 0;
    while (done < n) {
        ssize_t w = pwrite(fd, (const uint8_t *)buf + done, n - done, (off_t)(off + done));
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        done += (size_t)w;
    }
    return 0;
}

/* read data strip of shard j at offset off (zero padded past EOF of the declared size) */
static int read_strip(int fd, const rhead *h, int j, uint32_t off, uint32_t len, uint8_t *dst)
{
    memset(dst, 0, len);
    uint64_t pos = (uint64_t)j * h->B + off;
    if (pos >= h->size) return 0;
    size_t want = len;
    if (pos + want > h->size) want = (size_t)(h->size - pos);
    ssize_t r = pread_full(fd, dst, want, pos);
    return r < 0 ? -1 : 0;           /* short read: stays zero => CRC mismatch => shard is bad */
}

static int progress(helc_options *o, uint64_t done, uint64_t total, const char *what)
{
    if (!o || !o->progress) return 0;
    helc_progress p = { done, total, what };
    return o->progress(&p, o->user);
}

/* ------------------------------------------------------------------ */
helc_status helc_protect(const char *archive, int percent, helc_options *o)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    gf_init();
    if (!archive || percent < 1 || percent > 100) return fail(o, HELC_ERR_INVALID_ARG, "recovery percent must be 1..100");
    int fd = open(archive, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail_errno(o, HELC_ERR_IO, "cannot open", archive);
    struct stat sb;
    if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_size == 0) {
        close(fd);
        return fail(o, HELC_ERR_INVALID_ARG, "not a non-empty regular file: %s", archive);
    }
    rhead h = {0};
    h.size = (uint64_t)sb.st_size;
    uint64_t k = (h.size + 4095) / 4096;
    if (k > RS_MAXK) k = RS_MAXK;
    h.k = (int)k;
    h.B = (uint32_t)((h.size + k - 1) / k);
    if (h.B < 1) h.B = 1;
    int m = (h.k * percent + 99) / 100;
    if (m < 1) m = 1;
    if (m > 255 - h.k) m = 255 - h.k;
    h.m = m;
    h.crc = calloc((size_t)(h.k + h.m), sizeof(uint32_t));
    h.headlen = head_len(h.k, h.m);
    uint8_t *data = malloc((size_t)h.k * STRIP), *par = malloc((size_t)h.m * STRIP);
    uint8_t *hb = malloc(h.headlen);
    if (!h.crc || !data || !par || !hb) { free(h.crc); free(data); free(par); free(hb); close(fd); return HELC_ERR_NOMEM; }

    char path[4200], tmp[4300];
    helc_recovery_path(archive, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp-XXXXXX", path);
    int out = mkstemp(tmp);
    helc_status rc = HELC_OK;
    if (out < 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot create", path); goto done; }

    uint64_t work = 0, total = (uint64_t)h.B * (uint64_t)h.k;
    for (uint32_t off = 0; off < h.B && rc == HELC_OK; off += STRIP) {
        uint32_t len = h.B - off < STRIP ? h.B - off : STRIP;
        for (int j = 0; j < h.k; j++) {
            if (read_strip(fd, &h, j, off, len, data + (size_t)j * STRIP) != 0) { rc = fail_errno(o, HELC_ERR_IO, "read error", archive); break; }
            h.crc[j] = (uint32_t)crc32(h.crc[j], data + (size_t)j * STRIP, len);
        }
        if (rc != HELC_OK) break;
        memset(par, 0, (size_t)h.m * STRIP);
        for (int i = 0; i < h.m; i++)
            for (int j = 0; j < h.k; j++)
                mul_acc(par + (size_t)i * STRIP, data + (size_t)j * STRIP, coef(h.m, i, j), len);
        for (int i = 0; i < h.m; i++) {
            h.crc[h.k + i] = (uint32_t)crc32(h.crc[h.k + i], par + (size_t)i * STRIP, len);
            if (pwrite_full(out, par + (size_t)i * STRIP, len, h.headlen + (uint64_t)i * h.B + off) != 0) { rc = fail_errno(o, HELC_ERR_IO, "write error", path); break; }
        }
        work += (uint64_t)len * (uint64_t)h.k;
        if (rc == HELC_OK && progress(o, work, total, "recovery")) rc = HELC_ERR_CANCELLED;
    }
    if (rc == HELC_OK) {
        head_encode(&h, hb);
        uint64_t tail = h.headlen + (uint64_t)h.m * h.B;
        uint8_t hl[4];
        put_u32(hl, (uint32_t)h.headlen);
        if (pwrite_full(out, hb, h.headlen, 0) != 0 || pwrite_full(out, hb, h.headlen, tail) != 0 ||
            pwrite_full(out, hl, 4, tail + h.headlen) != 0 || fsync(out) != 0)
            rc = fail_errno(o, HELC_ERR_IO, "write error", path);
    }
    close(out);
    if (rc == HELC_OK) {
        chmod(tmp, 0644);
        if (rename(tmp, path) != 0) rc = fail_errno(o, HELC_ERR_IO, "cannot create", path);
    }
    if (rc != HELC_OK) unlink(tmp);
done:
    free(h.crc); free(data); free(par); free(hb);
    close(fd);
    return rc;
}

/* ------------------------------------------------------------------ */
static helc_status load_head(const char *archive, rhead *h, int *sfd, helc_options *o)
{
    char path[4200];
    helc_recovery_path(archive, path, sizeof path);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail(o, HELC_ERR_IO, "no recovery record found (%s)", path);
    struct stat sb;
    if (fstat(fd, &sb) != 0) { close(fd); return HELC_ERR_IO; }
    size_t cap = 4u + RS_FIXED + 4u * 255 + 4;
    uint8_t *b = malloc(cap);
    if (!b) { close(fd); return HELC_ERR_NOMEM; }
    memset(h, 0, sizeof *h);
    ssize_t n = pread_full(fd, b, cap, 0);
    int ok = n > 0 && head_decode(b, (size_t)n, h) == 0;
    if (ok && (uint64_t)sb.st_size < h->headlen + (uint64_t)h->m * h->B) { free(h->crc); h->crc = NULL; ok = 0; }
    if (!ok && sb.st_size > 8) {                      /* try the copy at the end */
        uint8_t hl[4];
        if (pread_full(fd, hl, 4, (uint64_t)sb.st_size - 4) == 4) {
            uint32_t L = get_u32(hl);
            if (L >= RS_FIXED + 8 && L <= cap && (uint64_t)L + 4 <= (uint64_t)sb.st_size) {
                n = pread_full(fd, b, L, (uint64_t)sb.st_size - 4 - L);
                if (n == (ssize_t)L && head_decode(b, L, h) == 0) ok = 1;
            }
        }
    }
    free(b);
    if (!ok) { close(fd); return fail(o, HELC_ERR_CORRUPT, "the recovery record itself is damaged beyond use"); }
    *sfd = fd;
    return HELC_OK;
}

/* flags[i] = 1 if shard i (data 0..k-1, parity k..k+m-1) is damaged */
static helc_status scan(int afd, int sfd, const rhead *h, uint8_t *flags, helc_options *o, int *bad_d, int *bad_p)
{
    uint32_t *c = calloc((size_t)(h->k + h->m), sizeof(uint32_t));
    uint8_t *buf = malloc(STRIP);
    if (!c || !buf) { free(c); free(buf); return HELC_ERR_NOMEM; }
    helc_status rc = HELC_OK;
    uint64_t done = 0, total = (uint64_t)h->B * (uint64_t)(h->k + h->m);
    for (int s = 0; s < h->k + h->m && rc == HELC_OK; s++) {
        for (uint32_t off = 0; off < h->B; off += STRIP) {
            uint32_t len = h->B - off < STRIP ? h->B - off : STRIP;
            if (s < h->k) {
                if (read_strip(afd, h, s, off, len, buf) != 0) { rc = HELC_ERR_IO; break; }
            } else {
                memset(buf, 0, len);
                if (pread_full(sfd, buf, len, h->headlen + (uint64_t)(s - h->k) * h->B + off) < 0) { rc = HELC_ERR_IO; break; }
            }
            c[s] = (uint32_t)crc32(c[s], buf, len);
            done += len;
        }
        if (rc == HELC_OK && progress(o, done, total, "verify")) rc = HELC_ERR_CANCELLED;
    }
    *bad_d = *bad_p = 0;
    if (rc == HELC_OK)
        for (int s = 0; s < h->k + h->m; s++) {
            flags[s] = c[s] != h->crc[s];
            if (flags[s]) { if (s < h->k) (*bad_d)++; else (*bad_p)++; }
        }
    free(c); free(buf);
    return rc;
}

helc_status helc_recovery_check(const char *archive, helc_recovery_info *info, helc_options *o)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    gf_init();
    rhead h;
    int sfd;
    helc_status rc = load_head(archive, &h, &sfd, o);
    if (rc != HELC_OK) return rc;
    int afd = open(archive, O_RDONLY | O_CLOEXEC);
    if (afd < 0) { close(sfd); free(h.crc); return fail_errno(o, HELC_ERR_IO, "cannot open", archive); }
    uint8_t *flags = calloc((size_t)(h.k + h.m), 1);
    int bd = 0, bp = 0;
    rc = flags ? scan(afd, sfd, &h, flags, o, &bd, &bp) : HELC_ERR_NOMEM;
    struct stat sb;
    int size_off = fstat(afd, &sb) == 0 && (uint64_t)sb.st_size != h.size;
    if (rc == HELC_OK && info) {
        memset(info, 0, sizeof *info);
        info->file_size = h.size;
        info->block_size = h.B;
        info->data_shards = h.k;
        info->parity_shards = h.m;
        info->bad_data = bd;
        info->bad_parity = bp;
        info->repairable = bd <= h.m - bp;
        if (size_off && bd == 0) info->bad_data = 0;     /* only trailing junk: repair truncates it */
    }
    free(flags); free(h.crc);
    close(afd); close(sfd);
    return rc;
}

/* Gauss-Jordan inverse of an e x e matrix in GF(256). Returns 0 on success. */
static int gf_invert(uint8_t *a, uint8_t *inv, int e)
{
    memset(inv, 0, (size_t)e * e);
    for (int i = 0; i < e; i++) inv[i * e + i] = 1;
    for (int c = 0; c < e; c++) {
        int p = c;
        while (p < e && !a[p * e + c]) p++;
        if (p == e) return -1;
        if (p != c)
            for (int x = 0; x < e; x++) {
                uint8_t t = a[p * e + x]; a[p * e + x] = a[c * e + x]; a[c * e + x] = t;
                t = inv[p * e + x]; inv[p * e + x] = inv[c * e + x]; inv[c * e + x] = t;
            }
        uint8_t iv = gf_inv(a[c * e + c]);
        for (int x = 0; x < e; x++) { a[c * e + x] = gf_mul_t[iv][a[c * e + x]]; inv[c * e + x] = gf_mul_t[iv][inv[c * e + x]]; }
        for (int r = 0; r < e; r++) {
            uint8_t f = a[r * e + c];
            if (r == c || !f) continue;
            for (int x = 0; x < e; x++) { a[r * e + x] ^= gf_mul_t[f][a[c * e + x]]; inv[r * e + x] ^= gf_mul_t[f][inv[c * e + x]]; }
        }
    }
    return 0;
}

helc_status helc_repair(const char *archive, helc_options *o, int *fixed)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    gf_init();
    if (fixed) *fixed = 0;
    rhead h;
    int sfd;
    helc_status rc = load_head(archive, &h, &sfd, o);
    if (rc != HELC_OK) return rc;
    int afd = open(archive, O_RDONLY | O_CLOEXEC);
    if (afd < 0) { close(sfd); free(h.crc); return fail_errno(o, HELC_ERR_IO, "cannot open", archive); }
    uint8_t *flags = calloc((size_t)(h.k + h.m), 1);
    uint8_t *A = NULL, *Ai = NULL, *data = NULL, *S = NULL, *R = NULL;
    int *E = NULL, *G = NULL;
    int bd = 0, bp = 0, tfd = -1;
    char tmp[4300] = "";
    struct stat sb;
    if (!flags) { rc = HELC_ERR_NOMEM; goto out; }
    rc = scan(afd, sfd, &h, flags, o, &bd, &bp);
    if (rc != HELC_OK) goto out;
    if (fstat(afd, &sb) != 0) { rc = HELC_ERR_IO; goto out; }
    int size_off = (uint64_t)sb.st_size != h.size;
    if (bd == 0 && !size_off) goto out;                   /* nothing to do */
    int e = bd;
    int good_par = h.m - bp;
    if (e > good_par) {
        rc = fail(o, HELC_ERR_CORRUPT, "too much damage: %d damaged blocks, but the record can only rebuild %d", e, good_par);
        goto out;
    }
    E = malloc(sizeof(int) * (size_t)(e + 1));
    G = malloc(sizeof(int) * (size_t)(e + 1));
    A = malloc((size_t)(e + 1) * (size_t)(e + 1));
    Ai = malloc((size_t)(e + 1) * (size_t)(e + 1));
    data = malloc(STRIP);
    S = malloc((size_t)(e + 1) * STRIP);
    R = malloc(STRIP);
    if (!E || !G || !A || !Ai || !data || !S || !R) { rc = HELC_ERR_NOMEM; goto out; }
    int ne = 0, ng = 0;
    for (int j = 0; j < h.k; j++) if (flags[j]) E[ne++] = j;
    for (int i = 0; i < h.m && ng < e; i++) if (!flags[h.k + i]) G[ng++] = i;
    if (e > 0) {
        for (int r = 0; r < e; r++)
            for (int c = 0; c < e; c++) A[r * e + c] = coef(h.m, G[r], E[c]);
        if (gf_invert(A, Ai, e) != 0) { rc = fail(o, HELC_ERR_CORRUPT, "internal error: singular matrix"); goto out; }
    }

    /* work on a copy; the original is replaced only after the copy verifies */
    snprintf(tmp, sizeof tmp, "%s.repair-XXXXXX", archive);
    tfd = mkstemp(tmp);
    if (tfd < 0) { tmp[0] = 0; rc = fail_errno(o, HELC_ERR_IO, "cannot create temporary file next to", archive); goto out; }
    {
        uint8_t *cb = malloc(1u << 20);
        if (!cb) { rc = HELC_ERR_NOMEM; goto out; }
        uint64_t left = h.size < (uint64_t)sb.st_size ? h.size : (uint64_t)sb.st_size, at = 0;
        while (left) {
            size_t w = left < (1u << 20) ? (size_t)left : (1u << 20);
            ssize_t r = pread_full(afd, cb, w, at);
            if (r <= 0) break;
            if (pwrite_full(tfd, cb, (size_t)r, at) != 0) { rc = fail_errno(o, HELC_ERR_IO, "write error", tmp); break; }
            at += (uint64_t)r; left -= (uint64_t)r;
        }
        free(cb);
        if (rc != HELC_OK) goto out;
        if (ftruncate(tfd, (off_t)h.size) != 0) { rc = fail_errno(o, HELC_ERR_IO, "write error", tmp); goto out; }
    }
    uint64_t work = 0, total = (uint64_t)h.B * (uint64_t)h.k;
    for (uint32_t off = 0; e > 0 && off < h.B && rc == HELC_OK; off += STRIP) {
        uint32_t len = h.B - off < STRIP ? h.B - off : STRIP;
        for (int r = 0; r < e; r++) {                    /* S_r = parity strip */
            memset(S + (size_t)r * STRIP, 0, len);
            if (pread_full(sfd, S + (size_t)r * STRIP, len, h.headlen + (uint64_t)G[r] * h.B + off) < 0) { rc = HELC_ERR_IO; goto out; }
        }
        for (int j = 0; j < h.k; j++) {
            if (flags[j]) continue;
            if (read_strip(tfd, &h, j, off, len, data) != 0) { rc = HELC_ERR_IO; goto out; }
            for (int r = 0; r < e; r++) mul_acc(S + (size_t)r * STRIP, data, coef(h.m, G[r], j), len);
        }
        for (int c = 0; c < e; c++) {
            memset(R, 0, len);
            for (int r = 0; r < e; r++) mul_acc(R, S + (size_t)r * STRIP, Ai[c * e + r], len);
            uint64_t pos = (uint64_t)E[c] * h.B + off;
            if (pos < h.size) {
                size_t w = len;
                if (pos + w > h.size) w = (size_t)(h.size - pos);
                if (pwrite_full(tfd, R, w, pos) != 0) { rc = fail_errno(o, HELC_ERR_IO, "write error", tmp); goto out; }
            }
        }
        work += (uint64_t)len * (uint64_t)h.k;
        if (progress(o, work, total, "repair")) { rc = HELC_ERR_CANCELLED; goto out; }
    }
    if (fsync(tfd) != 0) { rc = fail_errno(o, HELC_ERR_IO, "write error", tmp); goto out; }
    {
        /* verify the rebuilt copy against the recorded checksums before touching the original */
        uint8_t *f2 = calloc((size_t)(h.k + h.m), 1);
        int b2 = 0, p2 = 0;
        rc = f2 ? scan(tfd, sfd, &h, f2, o, &b2, &p2) : HELC_ERR_NOMEM;
        free(f2);
        if (rc == HELC_OK && b2 != 0) rc = fail(o, HELC_ERR_CORRUPT, "repair failed verification; original left untouched");
        if (rc != HELC_OK) goto out;
    }
    fchmod(tfd, sb.st_mode & 07777);
    close(tfd);
    tfd = -1;
    if (rename(tmp, archive) != 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot replace", archive); goto out; }
    tmp[0] = 0;
    if (fixed) *fixed = e > 0 ? e : 1;
out:
    if (tfd >= 0) close(tfd);
    if (tmp[0]) unlink(tmp);
    free(E); free(G); free(A); free(Ai); free(data); free(S); free(R);
    free(flags); free(h.crc);
    close(afd); close(sfd);
    return rc;
}
