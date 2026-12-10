/*
 * test_main.c - libhelc test suite. Links against the static library and
 * pokes at internals (format.h helpers) to forge hostile archives.
 */
#include "../src/internal.h"

#include <archive.h>
#include <archive_entry.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

static int failures, checks;
static const char *cur_test = "";

#define CHECK(cond) do { checks++; if (!(cond)) { failures++; \
    fprintf(stderr, "  FAIL [%s] %s:%d: %s\n", cur_test, __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_ST(expr, want) do { helc_status _s = (expr); checks++; if (_s != (want)) { failures++; \
    fprintf(stderr, "  FAIL [%s] %s:%d: %s -> %s (wanted %s)\n", cur_test, __FILE__, __LINE__, #expr, \
            helc_strerror(_s), helc_strerror(want)); } } while (0)

/* ------------------------------------------------------------------ */
static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void)
{
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return rng_state;
}

static char root[256];

static void sh(const char *fmt, ...)
{
    char cmd[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof cmd, fmt, ap);
    va_end(ap);
    if (system(cmd) != 0) { /* callers check results themselves */ }
}

static void put_file(const char *path, const void *data, size_t n, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) { perror(path); exit(2); }
    const char *p = data;
    while (n) { ssize_t k = write(fd, p, n); if (k <= 0) { perror("write"); exit(2); } p += k; n -= (size_t)k; }
    fchmod(fd, mode);
    close(fd);
}

static void put_random(const char *path, size_t n)
{
    uint8_t *b = malloc(n);
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)rnd();
    put_file(path, b, n, 0644);
    free(b);
}

static void put_text(const char *path, size_t n)
{
    char *b = malloc(n);
    const char *w = "the quick brown fox jumps over the lazy dog. ";
    for (size_t i = 0; i < n; i++) b[i] = w[i % strlen(w)];
    put_file(path, b, n, 0644);
    free(b);
}

static void make_tree(const char *t)
{
    char p[1024];
    sh("mkdir -p '%s/sub/deep' '%s/sp ace' '%s/emptydir'", t, t, t);
    snprintf(p, sizeof p, "%s/empty.txt", t);  put_file(p, "", 0, 0644);
    snprintf(p, sizeof p, "%s/small.txt", t);  put_file(p, "hello\n", 6, 0644);
    snprintf(p, sizeof p, "%s/big.bin", t);    put_random(p, 3 * 1024 * 1024 + 517);
    snprintf(p, sizeof p, "%s/text.txt", t);   put_text(p, 2 * 1024 * 1024 + 11);
    snprintf(p, sizeof p, "%s/photo.jpg", t);  put_text(p, 300000);
    snprintf(p, sizeof p, "%s/sub/deep/\xd9\x86\xd8\xb5-\xd8\xb9\xd8\xb1\xd8\xa8\xd9\x8a.txt", t);
    put_file(p, "marhaba\n", 8, 0644);
    snprintf(p, sizeof p, "%s/sp ace/file name.txt", t); put_file(p, "spaces\n", 7, 0644);
    snprintf(p, sizeof p, "%s/exec.sh", t);    put_file(p, "#!/bin/sh\n", 10, 0755);
    snprintf(p, sizeof p, "%s/ro.txt", t);     put_file(p, "readonly\n", 9, 0444);
    snprintf(p, sizeof p, "%s/link", t);       if (symlink("small.txt", p)) perror("symlink");
    snprintf(p, sizeof p, "%s/dirlink", t);    if (symlink("sub", p)) perror("symlink");

    struct timespec ts[2] = { { 1600000000, 123456789 }, { 1600000000, 123456789 } };
    snprintf(p, sizeof p, "%s/small.txt", t);  utimensat(AT_FDCWD, p, ts, 0);
    snprintf(p, sizeof p, "%s/sub", t);        utimensat(AT_FDCWD, p, ts, 0);
}

static int trees_equal(const char *a, const char *b)
{
    char cmd[2048];
    snprintf(cmd, sizeof cmd, "diff -r --no-dereference '%s' '%s' >/dev/null 2>&1", a, b);
    return system(cmd) == 0;
}

static helc_status create1(const char *src, const char *out, helc_options *o)
{
    const char *in[1] = { src };
    return helc_create(in, 1, out, o, NULL);
}

static void opts_fast(helc_options *o)
{
    helc_options_init(o);
    o->kdf = HELC_KDF_INTERACTIVE;
}

static long file_size(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 ? (long)st.st_size : -1;
}

static uint8_t *slurp(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*n ? *n : 1);
    if (fread(b, 1, *n, f) != *n) { fclose(f); free(b); return NULL; }
    fclose(f);
    return b;
}

static void spit(const char *p, const uint8_t *b, size_t n) { put_file(p, b, n, 0644); }

/* ------------------------------------------------------------------ */
static int count_cb(const helc_entry *e, void *u) { (void)e; (*(int *)u)++; return 0; }

static void test_roundtrip_algos(void)
{
    cur_test = "roundtrip";
    char src[300], arc[300], out[300], o2[320];
    snprintf(src, sizeof src, "%s/tree", root);
    make_tree(src);
    snprintf(arc, sizeof arc, "%s/rt.hc", root);
    snprintf(out, sizeof out, "%s/rt_out", root);

    static const helc_algo algos[] = { HELC_ALGO_STORE, HELC_ALGO_ZSTD, HELC_ALGO_DEFLATE,
                                       HELC_ALGO_BZIP2, HELC_ALGO_XZ };
    static const int threads[] = { 1, 4 };
    for (size_t a = 0; a < 5; a++)
        for (size_t t = 0; t < 2; t++) {
            helc_options o;
            opts_fast(&o);
            o.algo = algos[a];
            o.threads = threads[t];
            o.chunk_size = 64 * 1024;            /* many chunks -> exercises ordering */
            o.overwrite = 1;
            helc_stats st;
            const char *in[1] = { src };
            CHECK_ST(helc_create(in, 1, arc, &o, &st), HELC_OK);
            CHECK(st.files == 9 && st.dirs == 5 && st.symlinks == 2);

            helc_options v;
            opts_fast(&v);
            v.threads = threads[1 - t];
            CHECK_ST(helc_test(arc, &v, NULL), HELC_OK);

            int n = 0;
            CHECK_ST(helc_list(arc, &v, count_cb, &n, NULL), HELC_OK);
            CHECK(n == 16);

            sh("rm -rf '%s'", out);
            CHECK_ST(helc_extract(arc, out, &v, NULL), HELC_OK);
            snprintf(o2, sizeof o2, "%s/tree", out);
            CHECK(trees_equal(src, o2));
        }

    /* metadata survives */
    char p1[400], p2[400];
    struct stat a, b;
    snprintf(p1, sizeof p1, "%s/small.txt", src);
    snprintf(p2, sizeof p2, "%s/tree/small.txt", out);
    CHECK(stat(p1, &a) == 0 && stat(p2, &b) == 0);
    CHECK(a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec);
    snprintf(p2, sizeof p2, "%s/tree/exec.sh", out);
    CHECK(stat(p2, &b) == 0 && (b.st_mode & 0777) == 0755);
    snprintf(p2, sizeof p2, "%s/tree/ro.txt", out);
    CHECK(stat(p2, &b) == 0 && (b.st_mode & 0777) == 0444);
    snprintf(p1, sizeof p1, "%s/sub", src);
    snprintf(p2, sizeof p2, "%s/tree/sub", out);
    CHECK(stat(p1, &a) == 0 && stat(p2, &b) == 0 && a.st_mtim.tv_sec == b.st_mtim.tv_sec);
    char lt[64];
    snprintf(p2, sizeof p2, "%s/tree/link", out);
    ssize_t k = readlink(p2, lt, sizeof lt - 1);
    CHECK(k == 9 && !strncmp(lt, "small.txt", 9));

    /* defaults (4 MiB chunk, auto threads) */
    helc_options d;
    opts_fast(&d);
    d.overwrite = 1;
    CHECK_ST(create1(src, arc, &d), HELC_OK);
    sh("rm -rf '%s'", out);
    CHECK_ST(helc_extract(arc, out, &d, NULL), HELC_OK);
    snprintf(o2, sizeof o2, "%s/tree", out);
    CHECK(trees_equal(src, o2));
}

static void test_deterministic_and_smart(void)
{
    cur_test = "determinism";
    char src[300], a1[300], a2[300];
    snprintf(src, sizeof src, "%s/tree", root);
    snprintf(a1, sizeof a1, "%s/d1.hc", root);
    snprintf(a2, sizeof a2, "%s/d2.hc", root);
    helc_options o;
    opts_fast(&o);
    o.threads = 1; o.chunk_size = 128 * 1024; o.overwrite = 1;
    CHECK_ST(create1(src, a1, &o), HELC_OK);
    o.threads = 7;
    CHECK_ST(create1(src, a2, &o), HELC_OK);
    size_t n1, n2;
    uint8_t *b1 = slurp(a1, &n1), *b2 = slurp(a2, &n2);
    CHECK(b1 && b2 && n1 == n2 && !memcmp(b1, b2, n1));
    free(b1); free(b2);

    /* smart store: .jpg is kept raw, so the archive gets bigger than with smart off */
    char one[400], s1[300], s2[300];
    snprintf(one, sizeof one, "%s/photo.jpg", src);
    snprintf(s1, sizeof s1, "%s/smart1.hc", root);
    snprintf(s2, sizeof s2, "%s/smart0.hc", root);
    o.smart_store = 1; CHECK_ST(create1(one, s1, &o), HELC_OK);
    o.smart_store = 0; CHECK_ST(create1(one, s2, &o), HELC_OK);
    CHECK(file_size(s1) > file_size(s2) * 3);
}

static void test_encryption(void)
{
    cur_test = "encryption";
    char src[300], arc[300], out[300], o2[320];
    snprintf(src, sizeof src, "%s/tree", root);
    snprintf(arc, sizeof arc, "%s/enc.hc", root);
    snprintf(out, sizeof out, "%s/enc_out", root);

    helc_options o;
    opts_fast(&o);
    o.password = "p\xc3\xa4ss w\xc3\xb6rd \xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7";
    o.overwrite = 1;
    o.chunk_size = 256 * 1024;
    CHECK_ST(create1(src, arc, &o), HELC_OK);

    helc_info info;
    CHECK_ST(helc_probe(arc, &info), HELC_OK);
    CHECK(info.is_native && info.encrypted);

    /* nothing readable in the ciphertext: no names, no contents */
    size_t n;
    uint8_t *raw = slurp(arc, &n);
    CHECK(raw != NULL);
    CHECK(!memmem(raw, n, "small.txt", 9));
    CHECK(!memmem(raw, n, "the quick brown fox", 19));
    free(raw);

    helc_options v;
    opts_fast(&v);
    CHECK_ST(helc_test(arc, &v, NULL), HELC_ERR_PASSWORD_REQUIRED);
    v.password = "wrong";
    CHECK_ST(helc_test(arc, &v, NULL), HELC_ERR_BAD_PASSWORD);
    CHECK_ST(helc_extract(arc, out, &v, NULL), HELC_ERR_BAD_PASSWORD);
    v.password = o.password;
    CHECK_ST(helc_test(arc, &v, NULL), HELC_OK);
    sh("rm -rf '%s'", out);
    CHECK_ST(helc_extract(arc, out, &v, NULL), HELC_OK);
    snprintf(o2, sizeof o2, "%s/tree", out);
    CHECK(trees_equal(src, o2));

    int cnt = 0;
    CHECK_ST(helc_list(arc, &v, count_cb, &cnt, NULL), HELC_OK);
    CHECK(cnt == 16);

    /* two encryptions of the same data differ (random salt + nonce) */
    char arc2[300];
    snprintf(arc2, sizeof arc2, "%s/enc2.hc", root);
    CHECK_ST(create1(src, arc2, &o), HELC_OK);
    size_t n1, n2;
    uint8_t *b1 = slurp(arc, &n1), *b2 = slurp(arc2, &n2);
    CHECK(b1 && b2 && (n1 != n2 || memcmp(b1, b2, n1) != 0));
    free(b1); free(b2);

    helc_options e;
    opts_fast(&e);
    e.password = "";
    CHECK_ST(create1(src, arc2, &e), HELC_ERR_INVALID_ARG);
}

static void test_tamper_and_truncate(void)
{
    cur_test = "tamper";
    char src[300], arc[300], bad[300], out[300];
    snprintf(src, sizeof src, "%s/small", root);
    sh("mkdir -p '%s/d'", src);
    char p[400];
    snprintf(p, sizeof p, "%s/a.txt", src); put_text(p, 9000);
    snprintf(p, sizeof p, "%s/d/b.bin", src); put_random(p, 5000);
    snprintf(p, sizeof p, "%s/c", src); if (symlink("a.txt", p)) perror("symlink");
    snprintf(arc, sizeof arc, "%s/t.hc", root);
    snprintf(bad, sizeof bad, "%s/t_bad.hc", root);
    snprintf(out, sizeof out, "%s/t_out", root);

    helc_options o;
    opts_fast(&o);
    o.chunk_size = 4096; o.overwrite = 1; o.threads = 2;
    CHECK_ST(create1(src, arc, &o), HELC_OK);
    size_t n;
    uint8_t *good = slurp(arc, &n);
    CHECK(good && n > 100);

    /* flipping ANY single byte of a plain archive must be detected */
    int undetected = 0;
    for (size_t i = 0; i < n; i++) {
        good[i] ^= 0x5a;
        spit(bad, good, n);
        good[i] ^= 0x5a;
        helc_options v; opts_fast(&v); v.threads = 2;
        if (helc_test(bad, &v, NULL) == HELC_OK) undetected++;
    }
    CHECK(undetected == 0);

    /* every truncation must be detected */
    int trunc_ok = 0;
    for (size_t len = 0; len < n; len++) {
        spit(bad, good, len);
        helc_options v; opts_fast(&v); v.threads = 2;
        if (helc_test(bad, &v, NULL) == HELC_OK) trunc_ok++;
    }
    CHECK(trunc_ok == 0);

    /* trailing garbage is rejected too */
    uint8_t *more = malloc(n + 1);
    memcpy(more, good, n); more[n] = 0;
    spit(bad, more, n + 1);
    { helc_options v; opts_fast(&v); CHECK(helc_test(bad, &v, NULL) != HELC_OK); }
    free(more);

    /* a failed extract must not leave a half-checked success */
    good[n / 2] ^= 0xff;
    spit(bad, good, n);
    good[n / 2] ^= 0xff;
    sh("rm -rf '%s'", out);
    { helc_options v; opts_fast(&v); CHECK(helc_extract(bad, out, &v, NULL) != HELC_OK); }

    /* encrypted: sampled flips + truncations (key derivation makes each run slow) */
    helc_options eo;
    opts_fast(&eo);
    eo.chunk_size = 4096; eo.overwrite = 1; eo.password = "secret";
    char earc[300];
    snprintf(earc, sizeof earc, "%s/te.hc", root);
    CHECK_ST(create1(src, earc, &eo), HELC_OK);
    size_t en;
    uint8_t *eg = slurp(earc, &en);
    int eundetected = 0, runs = 0;
    size_t step = en / 24 + 1;
    for (size_t i = 0; i < en; i += step, runs++) {
        eg[i] ^= 1;
        spit(bad, eg, en);
        eg[i] ^= 1;
        helc_options v; opts_fast(&v); v.password = "secret";
        if (helc_test(bad, &v, NULL) == HELC_OK) eundetected++;
    }
    /* cut right before the final frame: a stream with its end chopped off */
    for (size_t len = en - 1; len > en - 40 && len > 100; len -= 13, runs++) {
        spit(bad, eg, len);
        helc_options v; opts_fast(&v); v.password = "secret";
        if (helc_test(bad, &v, NULL) == HELC_OK) eundetected++;
    }
    CHECK(eundetected == 0 && runs > 20);
    free(eg);
    free(good);
}

/* ------------------------------------------------------------------ */
/* Forged archives                                                     */
/* ------------------------------------------------------------------ */
typedef struct { FILE *f; hbuf scratch; hbuf stream; size_t split; } forge_t;

static void forge_write_frame(forge_t *g, const void *raw, size_t n, uint32_t declared_len)
{
    uint8_t *b = malloc(DATA_HDR_SIZE + n);
    b[0] = FT_DATA; b[1] = 0;
    put_u32(b + 2, declared_len);
    put_u32(b + 6, (uint32_t)crc32(0, raw, (uInt)n));
    memcpy(b + DATA_HDR_SIZE, raw, n);
    frame_write(g->f, NULL, &g->scratch, b, DATA_HDR_SIZE + n, 0);
    free(b);
}

/* write the pending stream as stored DATA frames of g->split bytes */
static void forge_flush(forge_t *g)
{
    for (size_t off = 0; off < g->stream.len; off += g->split) {
        size_t n = g->stream.len - off < g->split ? g->stream.len - off : g->split;
        forge_write_frame(g, g->stream.p + off, n, (uint32_t)n);
    }
    g->stream.len = 0;
}

static forge_t forge_open(const char *path, uint32_t chunk)
{
    forge_t g = { fopen(path, "wb"), { 0 }, { 0 }, chunk };
    hdr_t h;
    memset(&h, 0, sizeof h);
    h.version = HELC_FORMAT_VER;
    h.chunk_size = chunk;
    uint8_t hb[HELC_HDR_SIZE];
    hdr_encode(&h, hb);
    fwrite(hb, 1, sizeof hb, g.f);
    return g;
}

static void forge_bytes(forge_t *g, const void *data, size_t n)
{
    hbuf_reserve(&g->stream, g->stream.len + n);
    memcpy(g->stream.p + g->stream.len, data, n);
    g->stream.len += n;
}

static void forge_meta(forge_t *g, int kind, const char *path, uint64_t size, const char *link)
{
    hbuf b = { 0 };
    meta_t m;
    memset(&m, 0, sizeof m);
    m.kind = kind; m.mode = 0644; m.size = size;
    m.path = path; m.path_len = (uint32_t)strlen(path);
    m.link = link; m.link_len = link ? (uint32_t)strlen(link) : 0;
    meta_encode(&b, &m);
    forge_bytes(g, b.p, b.len);
    hbuf_free(&b);
}

/* a DATA frame whose declared length may lie */
static void forge_data(forge_t *g, const void *raw, size_t n, uint32_t declared_len)
{
    forge_flush(g);
    forge_write_frame(g, raw, n, declared_len);
}

static void forge_close(forge_t *g)
{
    forge_flush(g);
    fclose(g->f);
    hbuf_free(&g->scratch);
    hbuf_free(&g->stream);
}

static void forge_end(forge_t *g, uint64_t entries, uint64_t raw)
{
    forge_flush(g);
    uint8_t b[17];
    b[0] = FT_END;
    put_u64(b + 1, entries);
    put_u64(b + 9, raw);
    frame_write(g->f, NULL, &g->scratch, b, 17, 0);
    forge_close(g);
}

static void test_hostile_native(void)
{
    cur_test = "hostile";
    char arc[300], out[300], outside[300], chk[400];
    snprintf(arc, sizeof arc, "%s/evil.hc", root);
    snprintf(out, sizeof out, "%s/evil_out", root);
    snprintf(outside, sizeof outside, "%s/outside", root);
    sh("rm -rf '%s' '%s'; mkdir -p '%s'", out, outside, outside);
    helc_options o;
    opts_fast(&o);
    o.overwrite = 1;

    static const char *bad_paths[] = { "../evil.txt", "/etc/evil.txt", "a/../../evil.txt", "..", "./.", "a/b/../../../evil.txt" };
    for (size_t i = 0; i < sizeof bad_paths / sizeof *bad_paths; i++) {
        forge_t g = forge_open(arc, 4096);
        forge_meta(&g, HELC_ENTRY_FILE, bad_paths[i], 3, NULL);
        forge_bytes(&g, "abc", 3);
        forge_end(&g, 1, 3);
        CHECK_ST(helc_extract(arc, out, &o, NULL), HELC_ERR_UNSAFE_PATH);
        CHECK_ST(helc_test(arc, &o, NULL), HELC_ERR_UNSAFE_PATH);
    }
    snprintf(chk, sizeof chk, "%s/evil.txt", root);
    CHECK(access(chk, F_OK) != 0);
    CHECK(access("/etc/evil.txt", F_OK) != 0);

    /* symlink planted first, then a file written "through" it */
    forge_t g = forge_open(arc, 4096);
    forge_meta(&g, HELC_ENTRY_SYMLINK, "jump", 0, outside);
    forge_meta(&g, HELC_ENTRY_FILE, "jump/pwned.txt", 3, NULL);
    forge_bytes(&g, "abc", 3);
    forge_end(&g, 2, 3);
    CHECK(helc_extract(arc, out, &o, NULL) != HELC_OK);
    snprintf(chk, sizeof chk, "%s/pwned.txt", outside);
    CHECK(access(chk, F_OK) != 0);

    /* same trick with a directory symlink and a plain directory entry */
    g = forge_open(arc, 4096);
    forge_meta(&g, HELC_ENTRY_SYMLINK, "jump2", 0, outside);
    forge_meta(&g, HELC_ENTRY_DIR, "jump2/newdir", 0, NULL);
    forge_end(&g, 2, 0);
    CHECK(helc_extract(arc, out, &o, NULL) != HELC_OK);
    snprintf(chk, sizeof chk, "%s/newdir", outside);
    CHECK(access(chk, F_OK) != 0);

    /* a symlink already on disk in the destination is not followed either */
    sh("rm -rf '%s'; mkdir -p '%s'; ln -s '%s' '%s/pre'", out, out, outside, out);
    g = forge_open(arc, 4096);
    forge_meta(&g, HELC_ENTRY_FILE, "pre/pwned2.txt", 3, NULL);
    forge_bytes(&g, "abc", 3);
    forge_end(&g, 1, 3);
    CHECK(helc_extract(arc, out, &o, NULL) != HELC_OK);
    snprintf(chk, sizeof chk, "%s/pwned2.txt", outside);
    CHECK(access(chk, F_OK) != 0);

    /* lying about sizes: decompression-bomb style */
    sh("rm -rf '%s'", out);
    g = forge_open(arc, 4096);                      /* data larger than the file claims */
    forge_meta(&g, HELC_ENTRY_FILE, "f", 2, NULL);
    forge_bytes(&g, "abc", 3);
    forge_end(&g, 1, 3);
    CHECK_ST(helc_test(arc, &o, NULL), HELC_ERR_CORRUPT);

    g = forge_open(arc, 4096);                      /* file shorter than declared */
    forge_meta(&g, HELC_ENTRY_FILE, "f", 100, NULL);
    forge_bytes(&g, "abc", 3);
    forge_end(&g, 1, 3);
    CHECK_ST(helc_test(arc, &o, NULL), HELC_ERR_CORRUPT);

    g = forge_open(arc, 4096);                      /* block claims more than chunk size */
    uint8_t big[5000];
    memset(big, 'x', sizeof big);
    forge_meta(&g, HELC_ENTRY_FILE, "f", 5000, NULL);
    forge_data(&g, big, sizeof big, 5000);
    forge_end(&g, 1, 5000);
    CHECK_ST(helc_test(arc, &o, NULL), HELC_ERR_CORRUPT);

    g = forge_open(arc, 4096);                      /* trailer lies about contents */
    forge_meta(&g, HELC_ENTRY_FILE, "f", 3, NULL);
    forge_bytes(&g, "abc", 3);
    forge_end(&g, 5, 3);
    CHECK_ST(helc_test(arc, &o, NULL), HELC_ERR_CORRUPT);

    g = forge_open(arc, 4096);                      /* data with no file */
    forge_bytes(&g, "abc", 3);
    forge_end(&g, 0, 3);
    CHECK_ST(helc_test(arc, &o, NULL), HELC_ERR_CORRUPT);

    g = forge_open(arc, 4096);                      /* missing END frame */
    forge_meta(&g, HELC_ENTRY_FILE, "f", 3, NULL);
    forge_bytes(&g, "abc", 3);
    forge_close(&g);
    CHECK_ST(helc_test(arc, &o, NULL), HELC_ERR_TRUNCATED);

    /* sanity: the forging helpers themselves produce a valid archive */
    g = forge_open(arc, 4096);
    forge_meta(&g, HELC_ENTRY_FILE, "ok/f.txt", 3, NULL);
    forge_bytes(&g, "abc", 3);
    forge_end(&g, 1, 3);
    sh("rm -rf '%s'", out);
    CHECK_ST(helc_extract(arc, out, &o, NULL), HELC_OK);
    snprintf(chk, sizeof chk, "%s/ok/f.txt", out);
    CHECK(file_size(chk) == 3);

    /* hostile KDF parameters are rejected before any memory is allocated */
    hdr_t h;
    memset(&h, 0, sizeof h);
    h.version = 1; h.flags = HELC_FLAG_ENCRYPTED; h.chunk_size = 4096;
    h.kdf_ops = 3; h.kdf_mem_kib = 0xFFFFFFFFu;
    uint8_t hb[HELC_HDR_SIZE];
    hdr_encode(&h, hb);
    hdr_t back;
    CHECK(hdr_decode(hb, &back) == HELC_ERR_CORRUPT);
    h.kdf_mem_kib = 65536; h.kdf_ops = 1000;
    hdr_encode(&h, hb);
    CHECK(hdr_decode(hb, &back) == HELC_ERR_CORRUPT);
    h.version = 99; h.kdf_ops = 3;
    hdr_encode(&h, hb);
    CHECK(hdr_decode(hb, &back) == HELC_ERR_UNSUPPORTED);
}

static void test_path_safety(void)
{
    cur_test = "paths";
    CHECK(helc_path_is_safe("a", 1));
    CHECK(helc_path_is_safe("a/b/c.txt", 9));
    CHECK(helc_path_is_safe("./a", 3));
    CHECK(helc_path_is_safe("a/./b", 5));
    CHECK(helc_path_is_safe("a..b/..c/d..", 12));
    CHECK(!helc_path_is_safe("", 0));
    CHECK(!helc_path_is_safe("/", 1));
    CHECK(!helc_path_is_safe("/abs", 4));
    CHECK(!helc_path_is_safe("..", 2));
    CHECK(!helc_path_is_safe("../a", 4));
    CHECK(!helc_path_is_safe("a/..", 4));
    CHECK(!helc_path_is_safe("a/../b", 6));
    CHECK(!helc_path_is_safe(".", 1));
    CHECK(!helc_path_is_safe("./", 2));
    CHECK(!helc_path_is_safe("a\0b", 3));
    CHECK(helc_has_compressed_ext("x/photo.JPG"));
    CHECK(!helc_has_compressed_ext("x.d/readme"));
    CHECK(!helc_has_compressed_ext("notes.txt"));
}

/* ------------------------------------------------------------------ */
static void foreign_add(struct archive *a, const char *path, int type, const char *data, const char *link)
{
    struct archive_entry *e = archive_entry_new();
    archive_entry_set_pathname(e, path);
    archive_entry_set_filetype(e, type);
    archive_entry_set_perm(e, type == AE_IFDIR ? 0755 : 0644);
    archive_entry_set_mtime(e, 1600000000, 0);
    if (type == AE_IFLNK) archive_entry_set_symlink(e, link);
    if (type == AE_IFREG) archive_entry_set_size(e, (la_int64_t)strlen(data));
    archive_write_header(a, e);
    if (type == AE_IFREG) archive_write_data(a, data, strlen(data));
    archive_entry_free(e);
}

static void make_foreign(const char *path, int fmt, int evil)
{
    struct archive *a = archive_write_new();
    if (fmt == 0) { archive_write_add_filter_gzip(a); archive_write_set_format_pax_restricted(a); }
    else if (fmt == 1) archive_write_set_format_zip(a);
    else archive_write_set_format_7zip(a);
    archive_write_open_filename(a, path);
    foreign_add(a, "d/", AE_IFDIR, NULL, NULL);
    foreign_add(a, "d/a.txt", AE_IFREG, "alpha\n", NULL);
    foreign_add(a, "b.txt", AE_IFREG, "bravo\n", NULL);
    if (fmt != 2) foreign_add(a, "ln", AE_IFLNK, NULL, "b.txt");
    if (evil == 1) foreign_add(a, "../evil.txt", AE_IFREG, "pwn\n", NULL);
    if (evil == 2) { foreign_add(a, "jump", AE_IFLNK, NULL, "/tmp"); foreign_add(a, "jump/evil2.txt", AE_IFREG, "pwn\n", NULL); }
    archive_write_close(a);
    archive_write_free(a);
}

static void test_foreign(void)
{
    cur_test = "foreign";
    static const char *names[] = { "t.tar.gz", "t.zip", "t.7z" };
    for (int f = 0; f < 3; f++) {
        char arc[300], out[300], p[400];
        snprintf(arc, sizeof arc, "%s/%s", root, names[f]);
        snprintf(out, sizeof out, "%s/f_out%d", root, f);
        make_foreign(arc, f, 0);
        sh("rm -rf '%s'", out);
        helc_options o;
        opts_fast(&o);
        helc_info info;
        CHECK_ST(helc_probe(arc, &info), HELC_OK);
        CHECK(!info.is_native);
        int n = 0;
        CHECK_ST(helc_list(arc, &o, count_cb, &n, NULL), HELC_OK);
        CHECK(n == (f == 2 ? 3 : 4));
        CHECK_ST(helc_test(arc, &o, NULL), HELC_OK);
        CHECK_ST(helc_extract(arc, out, &o, NULL), HELC_OK);
        snprintf(p, sizeof p, "%s/d/a.txt", out);
        size_t sz;
        uint8_t *b = slurp(p, &sz);
        CHECK(b && sz == 6 && !memcmp(b, "alpha\n", 6));
        free(b);
        if (f != 2) {
            char lt[32];
            snprintf(p, sizeof p, "%s/ln", out);
            CHECK(readlink(p, lt, sizeof lt) == 5);
        }
        struct stat st;
        snprintf(p, sizeof p, "%s/b.txt", out);
        CHECK(stat(p, &st) == 0 && st.st_mtim.tv_sec == 1600000000);
    }

    /* hostile foreign archives */
    for (int evil = 1; evil <= 2; evil++) {
        char arc[300], out[300], chk[400];
        snprintf(arc, sizeof arc, "%s/evil%d.tar", root, evil);
        snprintf(out, sizeof out, "%s/evilf_out", root);
        make_foreign(arc, 0, evil);
        sh("rm -rf '%s' /tmp/evil2.txt", out);
        helc_options o;
        opts_fast(&o);
        CHECK(helc_extract(arc, out, &o, NULL) != HELC_OK);
        snprintf(chk, sizeof chk, "%s/evil.txt", root);
        CHECK(access(chk, F_OK) != 0);
        CHECK(access("/tmp/evil2.txt", F_OK) != 0);
    }

    /* garbage and empty files are not archives */
    char junk[300];
    snprintf(junk, sizeof junk, "%s/junk.bin", root);
    put_random(junk, 5000);
    helc_options o;
    opts_fast(&o);
    CHECK_ST(helc_test(junk, &o, NULL), HELC_ERR_FORMAT);
    put_file(junk, "", 0, 0644);
    CHECK_ST(helc_test(junk, &o, NULL), HELC_ERR_FORMAT);
    /* one-word text files (like /etc/hostname) must not be mistaken for mtree archives */
    static const char *const words[] = { "Helwan\n", "localhost\n", "hostname uid=0\n", "/set type=file\n" };
    for (size_t i = 0; i < sizeof words / sizeof *words; i++) {
        put_file(junk, words[i], strlen(words[i]), 0644);
        CHECK_ST(helc_test(junk, &o, NULL), HELC_ERR_FORMAT);
        helc_info inf;
        CHECK(helc_probe(junk, &inf) != HELC_OK);
    }
    CHECK_ST(helc_test("/nonexistent/file.hc", &o, NULL), HELC_ERR_IO);
}

/* ------------------------------------------------------------------ */
static void test_overwrite_and_self_inclusion(void)
{
    cur_test = "overwrite";
    char src[300], arc[300], out[300], p[400];
    snprintf(src, sizeof src, "%s/ow", root);
    sh("rm -rf '%s'; mkdir -p '%s'", src, src);
    snprintf(p, sizeof p, "%s/f1.txt", src); put_text(p, 1000);
    snprintf(p, sizeof p, "%s/f2.txt", src); put_text(p, 2000);
    snprintf(arc, sizeof arc, "%s/ow.hc", root);
    snprintf(out, sizeof out, "%s/ow_out", root);
    sh("rm -f '%s'; rm -rf '%s'", arc, out);

    helc_options o;
    opts_fast(&o);
    CHECK_ST(create1(src, arc, &o), HELC_OK);
    CHECK_ST(create1(src, arc, &o), HELC_ERR_EXISTS);
    o.overwrite = 1;
    CHECK_ST(create1(src, arc, &o), HELC_OK);

    helc_options x;
    opts_fast(&x);
    helc_stats st;
    CHECK_ST(helc_extract(arc, out, &x, &st), HELC_OK);
    CHECK(st.files == 2 && st.skipped == 0);
    snprintf(p, sizeof p, "%s/ow/f1.txt", out);
    put_file(p, "changed", 7, 0644);
    CHECK_ST(helc_extract(arc, out, &x, &st), HELC_OK);          /* default: keep existing */
    CHECK(st.skipped == 2 && file_size(p) == 7);
    x.overwrite = 1;
    CHECK_ST(helc_extract(arc, out, &x, &st), HELC_OK);          /* --force restores */
    CHECK(st.skipped == 0 && file_size(p) == 1000);

    /* archive written inside the tree it archives must not contain itself */
    char inner[400];
    snprintf(inner, sizeof inner, "%s/inside.hc", src);
    CHECK_ST(create1(src, inner, &o), HELC_OK);
    CHECK_ST(create1(src, inner, &o), HELC_OK);                  /* second run: old one exists */
    int n = 0;
    CHECK_ST(helc_list(inner, &x, count_cb, &n, NULL), HELC_OK);
    CHECK(n == 3);                                               /* dir + two files */
    snprintf(p, sizeof p, "%s/inside.hc", src);
    unlink(p);

    /* limit */
    char big[400], barc[400], bout[400];
    snprintf(big, sizeof big, "%s/bomb.txt", root);
    put_text(big, 8 * 1024 * 1024);
    snprintf(barc, sizeof barc, "%s/bomb.hc", root);
    snprintf(bout, sizeof bout, "%s/bomb_out", root);
    sh("rm -rf '%s'", bout);
    CHECK_ST(create1(big, barc, &o), HELC_OK);
    CHECK(file_size(barc) < 200000);
    helc_options lim;
    opts_fast(&lim);
    lim.max_bytes = 1024 * 1024;
    CHECK_ST(helc_extract(barc, bout, &lim, NULL), HELC_ERR_LIMIT);
}

static int cancel_cb(const helc_progress *p, void *u) { (void)p; (*(int *)u)++; return 1; }


static void test_solid(void)
{
    cur_test = "solid";
    char src[300], arc[300], arc2[300], out[300], o2[400], p[400];
    snprintf(src, sizeof src, "%s/solid", root);
    sh("rm -rf '%s'; mkdir -p '%s/d'", src, src);
    /* sizes straddling the 4096-byte block boundary, empty files, and
     * already-compressed names that must not share a block with text */
    static const size_t sizes[] = { 0, 1, 4095, 4096, 4097, 8191, 8192, 8193, 100, 0, 12288, 3 };
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        snprintf(p, sizeof p, "%s/d/f%02zu%s", src, i, i % 5 == 3 ? ".jpg" : ".txt");
        if (i % 2) put_random(p, sizes[i]); else put_text(p, sizes[i]);
    }
    snprintf(arc, sizeof arc, "%s/solid.hc", root);
    snprintf(arc2, sizeof arc2, "%s/solid_off.hc", root);
    snprintf(out, sizeof out, "%s/solid_out", root);

    for (int enc = 0; enc < 2; enc++)
        for (int threads = 1; threads <= 4; threads += 3) {
            helc_options o;
            opts_fast(&o);
            o.chunk_size = 4096; o.threads = threads; o.overwrite = 1;
            if (enc) o.password = "pw";
            CHECK_ST(create1(src, arc, &o), HELC_OK);
            sh("rm -rf '%s'", out);
            CHECK_ST(helc_extract(arc, out, &o, NULL), HELC_OK);
            snprintf(o2, sizeof o2, "%s/solid", out);
            CHECK(trees_equal(src, o2));
        }

    /* many tiny similar files: solid must beat per-file blocks by a wide margin */
    char many[300];
    snprintf(many, sizeof many, "%s/tiny", root);
    sh("rm -rf '%s'; mkdir -p '%s'", many, many);
    for (int d = 0; d < 10; d++) {
        snprintf(p, sizeof p, "%s/d%d", many, d);
        mkdir(p, 0755);
        for (int i = 0; i < 100; i++) {
            char f[512], content[64];
            snprintf(f, sizeof f, "%s/file%03d.txt", p, i);
            int len = snprintf(content, sizeof content, "file %d in %d\n", i, d);
            put_file(f, content, (size_t)len, 0644);
        }
    }
    helc_options o;
    opts_fast(&o);
    o.overwrite = 1;
    CHECK_ST(create1(many, arc, &o), HELC_OK);
    o.solid = 0;
    CHECK_ST(create1(many, arc2, &o), HELC_OK);
    CHECK(file_size(arc) * 10 < file_size(arc2));   /* records are compressed with the data */
    helc_options v;
    opts_fast(&v);
    CHECK_ST(helc_test(arc2, &v, NULL), HELC_OK);   /* both layouts read the same way */
    sh("rm -rf '%s'", out);
    CHECK_ST(helc_extract(arc, out, &v, NULL), HELC_OK);
    snprintf(o2, sizeof o2, "%s/tiny", out);
    CHECK(trees_equal(many, o2));

    /* forged: records and bytes interleaved, blocks cut at awkward places so that
     * records straddle frames (7-byte frames), plus an empty file in the middle */
    snprintf(arc, sizeof arc, "%s/span.hc", root);
    for (size_t split = 1; split <= 40; split += (split < 8 ? 1 : 13)) {
        forge_t g = forge_open(arc, 4096);
        g.split = split;
        forge_meta(&g, HELC_ENTRY_FILE, "a", 2, NULL);
        forge_bytes(&g, "xx", 2);
        forge_meta(&g, HELC_ENTRY_FILE, "b", 0, NULL);
        forge_meta(&g, HELC_ENTRY_FILE, "c", 3, NULL);
        forge_bytes(&g, "yyy", 3);
        forge_end(&g, 3, 5);
        sh("rm -rf '%s'", out);
        CHECK_ST(helc_extract(arc, out, &v, NULL), HELC_OK);
        snprintf(p, sizeof p, "%s/c", out);
        size_t n;
        uint8_t *b = slurp(p, &n);
        CHECK(b && n == 3 && !memcmp(b, "yyy", 3));
        free(b);
        snprintf(p, sizeof p, "%s/b", out);
        CHECK(file_size(p) == 0);
    }

    /* forged: one byte too many after the last file */
    forge_t g = forge_open(arc, 4096);
    forge_meta(&g, HELC_ENTRY_FILE, "a", 2, NULL);
    forge_bytes(&g, "xx", 2);
    forge_meta(&g, HELC_ENTRY_FILE, "c", 3, NULL);
    forge_bytes(&g, "yyyz", 4);
    forge_end(&g, 2, 5);
    CHECK_ST(helc_test(arc, &v, NULL), HELC_ERR_CORRUPT);

    /* forged: record header claiming a gigantic path never allocates */
    g = forge_open(arc, 4096);
    {
        hbuf b = { 0 };
        meta_t m;
        memset(&m, 0, sizeof m);
        m.kind = HELC_ENTRY_FILE; m.path = "x"; m.path_len = 1;
        meta_encode(&b, &m);
        put_u32(b.p + 26, 0x7fffffffu);
        forge_bytes(&g, b.p, b.len);
        hbuf_free(&b);
    }
    forge_end(&g, 1, 0);
    CHECK_ST(helc_test(arc, &v, NULL), HELC_ERR_CORRUPT);
}

static void test_errors_and_cancel(void)
{
    cur_test = "errors";
    char src[300], arc[300];
    snprintf(src, sizeof src, "%s/tree", root);
    snprintf(arc, sizeof arc, "%s/cancel.hc", root);
    sh("rm -f '%s'", arc);

    helc_options o;
    opts_fast(&o);
    int calls = 0;
    o.progress = cancel_cb;
    o.user = &calls;
    CHECK_ST(create1(src, arc, &o), HELC_ERR_CANCELLED);
    CHECK(calls >= 1);
    CHECK(access(arc, F_OK) != 0);                                /* no partial archive */
    char cmd[600];
    snprintf(cmd, sizeof cmd, "ls -A '%s' | grep -q '^\\.cancel\\.hc\\.'", root);
    CHECK(system(cmd) != 0);                                      /* no temp file left behind */

    helc_options p;
    opts_fast(&p);
    CHECK_ST(create1("/nonexistent/input", arc, &p), HELC_ERR_IO);
    const char *dup[2] = { src, src };
    CHECK_ST(helc_create(dup, 2, arc, &p, NULL), HELC_ERR_INVALID_ARG);
    p.chunk_size = 100;
    CHECK_ST(create1(src, arc, &p), HELC_ERR_INVALID_ARG);
    CHECK_ST(helc_create(NULL, 0, arc, &p, NULL), HELC_ERR_INVALID_ARG);
    CHECK(access(arc, F_OK) != 0);

    /* extraction progress is reported and can be cancelled as well */
    char good[300];
    snprintf(good, sizeof good, "%s/rt.hc", root);
    helc_options x;
    opts_fast(&x);
    calls = 0;
    x.progress = cancel_cb;
    x.user = &calls;
    CHECK_ST(helc_test(good, &x, NULL), HELC_ERR_CANCELLED);
}

static void test_many_files_and_big(void)
{
    cur_test = "scale";
    char src[300], arc[300], out[300], o2[400], p[400];
    snprintf(src, sizeof src, "%s/many", root);
    sh("rm -rf '%s'; mkdir -p '%s'", src, src);
    for (int d = 0; d < 20; d++) {
        snprintf(p, sizeof p, "%s/dir%02d", src, d);
        mkdir(p, 0755);
        for (int i = 0; i < 100; i++) {
            char f[512];
            snprintf(f, sizeof f, "%s/file%03d.txt", p, i);
            char content[64];
            int len = snprintf(content, sizeof content, "file %d in %d\n", i, d);
            put_file(f, content, (size_t)len, 0644);
        }
    }
    snprintf(p, sizeof p, "%s/large.bin", src);
    put_random(p, 10 * 1024 * 1024 + 3);
    snprintf(arc, sizeof arc, "%s/many.hc", root);
    snprintf(out, sizeof out, "%s/many_out", root);
    sh("rm -rf '%s' '%s'", arc, out);

    helc_options o;
    opts_fast(&o);
    o.threads = 8;
    o.chunk_size = 1024 * 1024;
    helc_stats st;
    const char *in[1] = { src };
    CHECK_ST(helc_create(in, 1, arc, &o, &st), HELC_OK);
    CHECK(st.files == 2001 && st.dirs == 21);
    CHECK_ST(helc_extract(arc, out, &o, NULL), HELC_OK);
    snprintf(o2, sizeof o2, "%s/many", out);
    CHECK(trees_equal(src, o2));

    /* several inputs at once */
    char a[300], b[300];
    snprintf(a, sizeof a, "%s/tree/small.txt", root);
    snprintf(b, sizeof b, "%s/many/dir00", root);
    const char *two[2] = { a, b };
    snprintf(arc, sizeof arc, "%s/multi.hc", root);
    CHECK_ST(helc_create(two, 2, arc, &o, NULL), HELC_OK);
    snprintf(out, sizeof out, "%s/multi_out", root);
    sh("rm -rf '%s'", out);
    CHECK_ST(helc_extract(arc, out, &o, NULL), HELC_OK);
    snprintf(p, sizeof p, "%s/small.txt", out);
    CHECK(file_size(p) == 6);
    snprintf(p, sizeof p, "%s/dir00/file099.txt", out);
    CHECK(file_size(p) > 0);
}

/* ------------------------------------------------------------------ */
int main(void)
{
    snprintf(root, sizeof root, "/tmp/helc-test-XXXXXX");
    if (!mkdtemp(root)) { perror("mkdtemp"); return 2; }
    umask(022);
    printf("libhelc %s tests in %s\n", HELC_VERSION_STRING, root);

    struct { const char *name; void (*fn)(void); } tests[] = {
        { "path safety", test_path_safety },
        { "round trips (5 algorithms x 2 thread counts)", test_roundtrip_algos },
        { "determinism + smart store", test_deterministic_and_smart },
        { "encryption", test_encryption },
        { "tamper / truncation detection", test_tamper_and_truncate },
        { "hostile native archives", test_hostile_native },
        { "foreign formats", test_foreign },
        { "overwrite / self-inclusion / limits", test_overwrite_and_self_inclusion },
        { "errors and cancellation", test_errors_and_cancel },
        { "scale", test_many_files_and_big },
        { "solid blocks", test_solid },
    };
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        int before = failures;
        tests[i].fn();
        printf("  %-48s %s\n", tests[i].name, failures == before ? "ok" : "FAILED");
        fflush(stdout);
    }
    printf("%d checks, %d failures\n", checks, failures);
    if (!failures) sh("rm -rf '%s'", root);
    else printf("(leftovers kept in %s)\n", root);
    return failures ? 1 : 0;
}
