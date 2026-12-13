/*
 * recovery.c - recovery records: Reed-Solomon erasure coding over GF(256), version 2.
 *
 * The archive is cut into N blocks of B bytes (the last one zero padded). Blocks are dealt into
 * S "stripes" round-robin (stripe s holds blocks s, s+S, s+2S ...), each stripe holding at most
 * `kmax` blocks. Every stripe gets its own Cauchy Reed-Solomon parity: m_s = ceil(k_s * pct / 100)
 * parity blocks, so ANY m_s damaged blocks of that stripe (data or parity) can be rebuilt.
 * Because neighbouring blocks belong to different stripes, a burst of damage (a bad sector run,
 * a truncated download) is spread over many stripes and costs each only a block or two: with
 * 5% redundancy a damaged run of about 5% of the whole file can be repaired, not only
 * "5% of the blocks anywhere".
 * Every block has a CRC32 in the sidecar so we know which blocks are damaged (an erasure code
 * needs the positions).
 *
 * Sidecar "<archive>.hcr":   head | parity blocks (stripe after stripe) | head | u32 headlen
 *   head = magic(8) ver(4) file_size(8) B(4) pct(2) kmax(2) crc[N+P](4 each) headcrc(4)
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
#define RS_VER 2
#define RS_FIXED 28             /* magic 8 + ver 4 + size 8 + B 4 + pct 2 + kmax 2 */
#define RS_MAXN (1u << 22)      /* sanity bound on the block count */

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
    int pct, kmax;
    uint64_t N;             /* data blocks */
    uint32_t S;             /* stripes */
    uint64_t P;             /* parity blocks */
    uint32_t *crc;          /* N + P */
    uint32_t *pbase;        /* first parity index of each stripe */
    size_t headlen;
} rhead;

static void rh_free(rhead *h) { free(h->crc); free(h->pbase); h->crc = NULL; h->pbase = NULL; }

/* blocks in stripe s */
static int stripe_k(const rhead *h, uint32_t s) { return (int)((h->N - s + h->S - 1) / h->S); }
static int stripe_m(int k, int pct)
{
    int m = (k * pct + 99) / 100;
    if (m < 1) m = 1;
    if (m > 255 - k) m = 255 - k;
    return m;
}

/* derive N, S, P, pbase from size/B/pct/kmax */
static int geometry(rhead *h)
{
    if (h->B == 0 || h->size == 0 || h->kmax < 1 || h->kmax > 254 || h->pct < 1 || h->pct > 100) return -1;
    h->N = (h->size + h->B - 1) / h->B;
    if (h->N > RS_MAXN) return -1;
    h->S = (uint32_t)((h->N + (uint64_t)h->kmax - 1) / (uint64_t)h->kmax);
    h->pbase = malloc(sizeof(uint32_t) * ((size_t)h->S + 1));
    if (!h->pbase) return -1;
    uint64_t p = 0;
    for (uint32_t s = 0; s < h->S; s++) {
        h->pbase[s] = (uint32_t)p;
        p += (uint64_t)stripe_m(stripe_k(h, s), h->pct);
    }
    h->pbase[h->S] = (uint32_t)p;
    h->P = p;
    h->headlen = RS_FIXED + 4u * (size_t)(h->N + h->P) + 4;
    return 0;
}

static void choose_params(rhead *h, int percent)
{
    uint32_t B = 4096;
    while (B < (4u << 20) && h->size / B > 131072u) B <<= 1;
    h->B = B;
    h->pct = percent;
    int kmax = 255 * 100 / (100 + percent);
    if (kmax > 200) kmax = 200;
    if (kmax < 1) kmax = 1;
    h->kmax = kmax;
}

void helc_recovery_path(const char *archive, char *out, size_t cap) { snprintf(out, cap, "%s.hcr", archive); }
int rs_sidecar_exists(const char *archive)
{
    char p[4200];
    helc_recovery_path(archive, p, sizeof p);
    return access(p, R_OK) == 0;
}

static void head_encode(const rhead *h, uint8_t *b)
{
    memcpy(b, RS_MAGIC, 8);
    put_u32(b + 8, RS_VER);
    put_u64(b + 12, h->size);
    put_u32(b + 20, h->B);
    b[24] = (uint8_t)(h->pct >> 8); b[25] = (uint8_t)h->pct;
    b[26] = (uint8_t)(h->kmax >> 8); b[27] = (uint8_t)h->kmax;
    size_t n = RS_FIXED + 4u * (size_t)(h->N + h->P);
    for (uint64_t i = 0; i < h->N + h->P; i++) put_u32(b + RS_FIXED + 4 * i, h->crc[i]);
    put_u32(b + n, (uint32_t)crc32(0, b, (uInt)n));
}

/* parse the fixed part, derive the geometry; the caller then checks avail >= headlen */
static int head_fixed(const uint8_t *b, size_t avail, rhead *h)
{
    memset(h, 0, sizeof *h);
    if (avail < RS_FIXED || memcmp(b, RS_MAGIC, 8) != 0 || get_u32(b + 8) != RS_VER) return -1;
    h->size = get_u64(b + 12);
    h->B = get_u32(b + 20);
    h->pct = (b[24] << 8) | b[25];
    h->kmax = (b[26] << 8) | b[27];
    if (geometry(h) != 0) { rh_free(h); return -1; }
    return 0;
}

static int head_decode(const uint8_t *b, size_t avail, rhead *h)
{
    if (head_fixed(b, avail, h) != 0) return -1;
    if (avail < h->headlen) { rh_free(h); return -1; }
    size_t n = h->headlen - 4;
    if (get_u32(b + n) != (uint32_t)crc32(0, b, (uInt)n)) { rh_free(h); return -1; }
    h->crc = malloc(sizeof(uint32_t) * (size_t)(h->N + h->P));
    if (!h->crc) { rh_free(h); return -1; }
    for (uint64_t i = 0; i < h->N + h->P; i++) h->crc[i] = get_u32(b + RS_FIXED + 4 * i);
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

/* data block j, zero padded past the declared size (a short read stays zero => CRC mismatch) */
static int read_block(int fd, const rhead *h, uint64_t j, uint8_t *dst)
{
    memset(dst, 0, h->B);
    uint64_t pos = j * h->B;
    if (pos >= h->size) return 0;
    size_t want = h->B;
    if (pos + want > h->size) want = (size_t)(h->size - pos);
    return pread_full(fd, dst, want, pos) < 0 ? -1 : 0;
}
static int read_parity(int sfd, const rhead *h, uint64_t p, uint8_t *dst)
{
    memset(dst, 0, h->B);
    return pread_full(sfd, dst, h->B, h->headlen + p * h->B) < 0 ? -1 : 0;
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
    rhead h;
    memset(&h, 0, sizeof h);
    h.size = (uint64_t)sb.st_size;
    choose_params(&h, percent);
    if (geometry(&h) != 0) { close(fd); return fail(o, HELC_ERR_LIMIT, "file too large for a recovery record"); }
    h.crc = calloc((size_t)(h.N + h.P), sizeof(uint32_t));
    uint8_t *hb = malloc(h.headlen);
    uint8_t *data = malloc((size_t)h.kmax * h.B), *par = malloc((size_t)255 * h.B);
    if (!h.crc || !hb || !data || !par) { rh_free(&h); free(hb); free(data); free(par); close(fd); return HELC_ERR_NOMEM; }

    char path[4200], tmp[4300];
    helc_recovery_path(archive, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp-XXXXXX", path);
    int out = mkstemp(tmp);
    helc_status rc = HELC_OK;
    if (out < 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot create", path); goto done; }

    for (uint32_t s = 0; s < h.S && rc == HELC_OK; s++) {
        int k = stripe_k(&h, s), m = (int)(h.pbase[s + 1] - h.pbase[s]);
        for (int j = 0; j < k; j++) {
            uint64_t blk = (uint64_t)s + (uint64_t)j * h.S;
            if (read_block(fd, &h, blk, data + (size_t)j * h.B) != 0) { rc = fail_errno(o, HELC_ERR_IO, "read error", archive); break; }
            h.crc[blk] = (uint32_t)crc32(0, data + (size_t)j * h.B, h.B);
        }
        if (rc != HELC_OK) break;
        memset(par, 0, (size_t)m * h.B);
        for (int i = 0; i < m; i++)
            for (int j = 0; j < k; j++)
                mul_acc(par + (size_t)i * h.B, data + (size_t)j * h.B, coef(m, i, j), h.B);
        for (int i = 0; i < m; i++) {
            uint64_t pi = h.pbase[s] + (uint64_t)i;
            h.crc[h.N + pi] = (uint32_t)crc32(0, par + (size_t)i * h.B, h.B);
            if (pwrite_full(out, par + (size_t)i * h.B, h.B, h.headlen + pi * h.B) != 0) { rc = fail_errno(o, HELC_ERR_IO, "write error", path); break; }
        }
        if (rc == HELC_OK && progress(o, (uint64_t)(s + 1), h.S, "recovery")) rc = HELC_ERR_CANCELLED;
    }
    if (rc == HELC_OK) {
        head_encode(&h, hb);
        uint64_t tail = h.headlen + h.P * h.B;
        uint8_t hl[4];
        put_u32(hl, (uint32_t)h.headlen);
        if (pwrite_full(out, hb, h.headlen, 0) != 0 || pwrite_full(out, hb, h.headlen, tail) != 0 ||
            pwrite_full(out, hl, 4, tail + h.headlen) != 0 || fsync(out) != 0)
            rc = fail_errno(o, HELC_ERR_IO, "write error", path);
    }
    if (out >= 0) close(out);
    if (rc == HELC_OK) {
        chmod(tmp, 0644);
        if (rename(tmp, path) != 0) rc = fail_errno(o, HELC_ERR_IO, "cannot create", path);
    }
    if (rc != HELC_OK && out >= 0) unlink(tmp);
done:
    rh_free(&h); free(hb); free(data); free(par);
    close(fd);
    return rc;
}

/* ------------------------------------------------------------------ */
static helc_status load_head(const char *recbase, rhead *h, int *sfd, helc_options *o)
{
    char path[4200];
    helc_recovery_path(recbase, path, sizeof path);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail(o, HELC_ERR_IO, "no recovery record found (%s)", path);
    struct stat sb;
    if (fstat(fd, &sb) != 0) { close(fd); return HELC_ERR_IO; }
    memset(h, 0, sizeof *h);
    int ok = 0;
    uint8_t fixed[RS_FIXED];
    if (pread_full(fd, fixed, sizeof fixed, 0) == (ssize_t)sizeof fixed && head_fixed(fixed, sizeof fixed, h) == 0) {
        size_t hl = h->headlen;
        rh_free(h);
        uint8_t *b = malloc(hl);
        if (b && pread_full(fd, b, hl, 0) == (ssize_t)hl && head_decode(b, hl, h) == 0 &&
            (uint64_t)sb.st_size >= h->headlen + h->P * h->B) ok = 1;
        else rh_free(h);
        free(b);
    }
    if (!ok && sb.st_size > 8) {                      /* try the copy at the end */
        uint8_t hlb[4];
        if (pread_full(fd, hlb, 4, (uint64_t)sb.st_size - 4) == 4) {
            uint64_t L = get_u32(hlb);
            if (L >= RS_FIXED + 8 && L + 4 <= (uint64_t)sb.st_size) {
                uint8_t *b = malloc((size_t)L);
                if (b && pread_full(fd, b, (size_t)L, (uint64_t)sb.st_size - 4 - L) == (ssize_t)L && head_decode(b, (size_t)L, h) == 0) ok = 1;
                free(b);
            }
        }
    }
    if (!ok) { close(fd); return fail(o, HELC_ERR_CORRUPT, "the recovery record itself is damaged beyond use"); }
    *sfd = fd;
    return HELC_OK;
}

/* flags[i] = 1 if block i (data 0..N-1, parity N..N+P-1) is damaged */
static helc_status scan(int afd, int sfd, const rhead *h, uint8_t *flags, helc_options *o, uint64_t *bad_d, uint64_t *bad_p)
{
    uint8_t *buf = malloc(h->B);
    if (!buf) return HELC_ERR_NOMEM;
    helc_status rc = HELC_OK;
    *bad_d = *bad_p = 0;
    uint64_t tot = h->N + h->P;
    for (uint64_t i = 0; i < tot && rc == HELC_OK; i++) {
        int r = i < h->N ? read_block(afd, h, i, buf) : read_parity(sfd, h, i - h->N, buf);
        if (r != 0) { rc = HELC_ERR_IO; break; }
        flags[i] = (uint32_t)crc32(0, buf, h->B) != h->crc[i];
        if (flags[i]) { if (i < h->N) (*bad_d)++; else (*bad_p)++; }
        if ((i & 255) == 0 && progress(o, i, tot, i < h->N ? "verify" : "verify")) rc = HELC_ERR_CANCELLED;
    }
    free(buf);
    return rc;
}

/* can every stripe rebuild its damaged blocks? also counts spare parity */
static int stripes_ok(const rhead *h, const uint8_t *flags, uint64_t *spare)
{
    int ok = 1;
    uint64_t sp = 0;
    for (uint32_t s = 0; s < h->S; s++) {
        int k = stripe_k(h, s), m = (int)(h->pbase[s + 1] - h->pbase[s]), bd = 0, bp = 0;
        for (int j = 0; j < k; j++) bd += flags[(uint64_t)s + (uint64_t)j * h->S];
        for (int i = 0; i < m; i++) bp += flags[h->N + h->pbase[s] + (uint32_t)i];
        if (bd > m - bp) ok = 0;
        sp += (uint64_t)(m - bp);
    }
    if (spare) *spare = sp;
    return ok;
}

static helc_status check_core(const char *archive, const char *recbase, helc_recovery_info *info, helc_options *o)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    gf_init();
    rhead h;
    int sfd;
    helc_status rc = load_head(recbase, &h, &sfd, o);
    if (rc != HELC_OK) return rc;
    int afd = open(archive, O_RDONLY | O_CLOEXEC);
    if (afd < 0) { close(sfd); rh_free(&h); return fail_errno(o, HELC_ERR_IO, "cannot open", archive); }
    uint8_t *flags = calloc((size_t)(h.N + h.P), 1);
    uint64_t bd = 0, bp = 0, spare = 0;
    rc = flags ? scan(afd, sfd, &h, flags, o, &bd, &bp) : HELC_ERR_NOMEM;
    if (rc == HELC_OK && info) {
        memset(info, 0, sizeof *info);
        info->file_size = h.size;
        info->block_size = h.B;
        info->data_shards = (int)h.N;
        info->parity_shards = (int)h.P;
        info->bad_data = (int)bd;
        info->bad_parity = (int)bp;
        info->repairable = stripes_ok(&h, flags, &spare);
        info->spare_parity = (int)spare;
        info->percent = h.pct;
        info->stripes = (int)h.S;
    }
    free(flags); rh_free(&h);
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

static helc_status repair_core(const char *archive, const char *recbase, helc_options *o, int *fixed)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    gf_init();
    if (fixed) *fixed = 0;
    rhead h;
    int sfd;
    helc_status rc = load_head(recbase, &h, &sfd, o);
    if (rc != HELC_OK) return rc;
    int afd = open(archive, O_RDONLY | O_CLOEXEC);
    if (afd < 0) { close(sfd); rh_free(&h); return fail_errno(o, HELC_ERR_IO, "cannot open", archive); }
    uint8_t *flags = calloc((size_t)(h.N + h.P), 1);
    uint8_t *A = NULL, *Ai = NULL, *data = NULL, *S = NULL, *R = NULL;
    int *E = NULL, *G = NULL;
    uint64_t bd = 0, bp = 0, nfixed = 0;
    int tfd = -1;
    char tmp[4300] = "";
    struct stat sb;
    if (!flags) { rc = HELC_ERR_NOMEM; goto out; }
    rc = scan(afd, sfd, &h, flags, o, &bd, &bp);
    if (rc != HELC_OK) goto out;
    if (fstat(afd, &sb) != 0) { rc = HELC_ERR_IO; goto out; }
    int size_off = (uint64_t)sb.st_size != h.size;
    if (bd == 0 && !size_off) goto out;                   /* nothing to do */
    if (!stripes_ok(&h, flags, NULL)) {
        rc = fail(o, HELC_ERR_CORRUPT, "too much damage: %llu damaged blocks; some part of the file lost more than the record can rebuild", (unsigned long long)bd);
        goto out;
    }
    E = malloc(sizeof(int) * 256); G = malloc(sizeof(int) * 256);
    A = malloc(256 * 256); Ai = malloc(256 * 256);
    data = malloc(h.B); R = malloc(h.B); S = malloc((size_t)255 * h.B);
    if (!E || !G || !A || !Ai || !data || !S || !R) { rc = HELC_ERR_NOMEM; goto out; }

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
    for (uint32_t s = 0; s < h.S && rc == HELC_OK; s++) {
        int k = stripe_k(&h, s), m = (int)(h.pbase[s + 1] - h.pbase[s]), e = 0, ng = 0;
        for (int j = 0; j < k; j++) if (flags[(uint64_t)s + (uint64_t)j * h.S]) E[e++] = j;
        if (e == 0) continue;
        for (int i = 0; i < m && ng < e; i++) if (!flags[h.N + h.pbase[s] + (uint32_t)i]) G[ng++] = i;
        for (int r = 0; r < e; r++)
            for (int c = 0; c < e; c++) A[r * e + c] = coef(m, G[r], E[c]);
        if (gf_invert(A, Ai, e) != 0) { rc = fail(o, HELC_ERR_CORRUPT, "internal error: singular matrix"); goto out; }
        for (int r = 0; r < e; r++)                       /* S_r = parity block, then remove the good data */
            if (read_parity(sfd, &h, h.pbase[s] + (uint64_t)G[r], S + (size_t)r * h.B) != 0) { rc = HELC_ERR_IO; goto out; }
        for (int j = 0; j < k; j++) {
            if (flags[(uint64_t)s + (uint64_t)j * h.S]) continue;
            if (read_block(tfd, &h, (uint64_t)s + (uint64_t)j * h.S, data) != 0) { rc = HELC_ERR_IO; goto out; }
            for (int r = 0; r < e; r++) mul_acc(S + (size_t)r * h.B, data, coef(m, G[r], j), h.B);
        }
        for (int c = 0; c < e; c++) {
            memset(R, 0, h.B);
            for (int r = 0; r < e; r++) mul_acc(R, S + (size_t)r * h.B, Ai[c * e + r], h.B);
            uint64_t blk = (uint64_t)s + (uint64_t)E[c] * h.S, pos = blk * h.B;
            size_t w = h.B;
            if (pos + w > h.size) w = (size_t)(h.size - pos);
            if (pwrite_full(tfd, R, w, pos) != 0) { rc = fail_errno(o, HELC_ERR_IO, "write error", tmp); goto out; }
            nfixed++;
        }
        if (progress(o, (uint64_t)(s + 1), h.S, "repair")) { rc = HELC_ERR_CANCELLED; goto out; }
    }
    if (fsync(tfd) != 0) { rc = fail_errno(o, HELC_ERR_IO, "write error", tmp); goto out; }
    {
        /* verify the rebuilt copy against the recorded checksums before touching the original */
        uint8_t *f2 = calloc((size_t)(h.N + h.P), 1);
        uint64_t b2 = 0, p2 = 0;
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
    if (fixed) *fixed = nfixed > 0 ? (int)nfixed : 1;
out:
    if (tfd >= 0) close(tfd);
    if (tmp[0]) unlink(tmp);
    free(E); free(G); free(A); free(Ai); free(data); free(S); free(R);
    free(flags); rh_free(&h);
    close(afd); close(sfd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* multi-volume sets: the record describes the joined file                */
/* ------------------------------------------------------------------ */
static int vol_split_name(const char *first, char *base, size_t cap, int *width)
{
    size_t n = strlen(first), d = 0;
    while (d < n && first[n - 1 - d] >= '0' && first[n - 1 - d] <= '9') d++;
    if (d < 3 || d >= n || first[n - 1 - d] != '.' || n - d > cap) return -1;
    memcpy(base, first, n - d - 1);
    base[n - d - 1] = 0;
    *width = (int)d;
    return 0;
}

static helc_status vol_join_temp(const char *archive, char *base, size_t bcap, char *joined, size_t jcap, int *width, helc_options *o)
{
    char first[4200];
    if (!vol_first(archive, first, sizeof first)) return fail(o, HELC_ERR_FORMAT, "not a volume set: %s", archive);
    if (vol_split_name(first, base, bcap, width) != 0) return fail(o, HELC_ERR_FORMAT, "unexpected volume name: %s", first);
    snprintf(joined, jcap, "%s.vjoin-XXXXXX", base);
    int fd = mkstemp(joined);
    if (fd < 0) return fail_errno(o, HELC_ERR_IO, "cannot create a temporary file next to", base);
    helc_status rc = vol_join_to_fd(first, fd, o);
    if (rc == HELC_OK && fsync(fd) != 0) rc = fail_errno(o, HELC_ERR_IO, "write error", joined);
    close(fd);
    if (rc != HELC_OK) unlink(joined);
    return rc;
}

helc_status helc_recovery_check(const char *archive, helc_recovery_info *info, helc_options *o)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    if (!helc_is_volume(archive)) return check_core(archive, archive, info, o);
    char base[4200], joined[4300];
    int w;
    helc_status rc = vol_join_temp(archive, base, sizeof base, joined, sizeof joined, &w, o);
    if (rc != HELC_OK) return rc;
    rc = check_core(joined, base, info, o);
    unlink(joined);
    return rc;
}

helc_status helc_repair(const char *archive, helc_options *o, int *fixed)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    if (!helc_is_volume(archive)) return repair_core(archive, archive, o, fixed);

    char base[4200], joined[4300], first[4200];
    int w;
    if (fixed) *fixed = 0;
    helc_status rc = vol_join_temp(archive, base, sizeof base, joined, sizeof joined, &w, o);
    if (rc != HELC_OK) return rc;
    if (!vol_first(archive, first, sizeof first)) { unlink(joined); return HELC_ERR_FORMAT; }
    struct stat ps;
    if (stat(first, &ps) != 0) { unlink(joined); return HELC_ERR_IO; }
    uint64_t part = (uint64_t)ps.st_size;
    int nfix = 0;
    rc = repair_core(joined, base, o, &nfix);
    if (rc != HELC_OK || nfix == 0) { unlink(joined); return rc; }

    /* the joined file is repaired: it replaces the parts (same part size) */
    if (access(base, F_OK) == 0) {
        unlink(joined);
        return fail(o, HELC_ERR_EXISTS, "%s exists: move it aside so the repaired set can be rebuilt", base);
    }
    if (rename(joined, base) != 0) { unlink(joined); return fail_errno(o, HELC_ERR_IO, "cannot create", base); }
    size_t fl = strlen(first);
    for (int i = 1;; i++) {                                 /* remove the old parts */
        char pn[4300];
        snprintf(pn, sizeof pn, "%s", first);
        char num[32];
        snprintf(num, sizeof num, "%0*d", w, i);
        memcpy(pn + fl - (size_t)w, num, strlen(num));
        if (unlink(pn) != 0) break;
    }
    int np = 0;
    helc_options so;
    helc_options_init(&so);
    so.overwrite = 1;
    rc = helc_split(base, part, &so, &np);
    if (rc != HELC_OK) {
        snprintf(o->detail, sizeof o->detail, "repaired data is in %.300s (rebuilding the parts failed: %.150s)", base, so.detail);
        return rc;
    }
    unlink(base);
    if (fixed) *fixed = nfix;
    return HELC_OK;
}
