/*
 * create.c - helc_create(): walk inputs, feed the parallel pipeline, write a
 * native .hc archive atomically (temp file + rename).
 */
#include "internal.h"

#include <dirent.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define MAX_DEPTH 256

typedef struct {
    helc_options *o;
    FILE     *out;
    crypt_t   cr;
    hbuf      scratch;
    int       algo, level;
    uint32_t  chunk;
    int       smart, solid;
    hbuf      acc;          /* block being filled; may span several files */
    int       acc_store;
    uint64_t  acc_fbytes;   /* file bytes (not records) inside acc */
    hbuf      rec;          /* scratch for META records */
    char     *cur_arc;      /* entry being read, for progress */
    uint64_t  p_files, p_dirs, p_links;
    size_t    bound;
    codec_tls **tls;
    int       nthreads;
    pipeline *pl;

    /* producer-side counters (producer thread only) */
    uint64_t p_entries, p_raw, p_skipped;
    /* sink-side counters (sink thread only) */
    uint64_t done, total;
    char    *cur;
    uint64_t last_report_ms;
    int      reported_any;

    dev_t skip_dev[2];
    ino_t skip_ino[2];
    int   nskip;
    helc_excl *ex;
} cctx;

/* ------------------------------------------------------------------ */
static void c_work(void *vc, plslot *s, int tid)
{
    cctx *c = vc;
    if (s->type != FT_DATA) return;

    size_t n = s->in.len;
    if (hbuf_reserve(&s->out, DATA_HDR_SIZE + c->bound) != 0) {
        pl_fail(c->pl, HELC_ERR_NOMEM);
        return;
    }
    uint8_t *o = s->out.p;
    int method = s->force_store ? HELC_ALGO_STORE : c->algo;
    size_t clen = 0;
    int used = HELC_ALGO_STORE;

    if (method != HELC_ALGO_STORE &&
        codec_compress(c->tls[tid], method, c->level, c->chunk, s->in.p, n,
                       o + DATA_HDR_SIZE, c->bound, &clen) == 0 && clen < n)
        used = method;
    if (used == HELC_ALGO_STORE) {            /* incompressible: keep raw bytes */
        memcpy(o + DATA_HDR_SIZE, s->in.p, n);
        clen = n;
    }
    o[0] = FT_DATA;
    o[1] = (uint8_t)used;
    put_u32(o + 2, (uint32_t)n);
    put_u32(o + 6, (uint32_t)crc32(0, s->in.p, (uInt)n));
    s->out.len = DATA_HDR_SIZE + clen;
}

static helc_status c_sink(void *vc, plslot *s)
{
    cctx *c = vc;
    helc_status st = frame_write(c->out, &c->cr, &c->scratch, s->out.p, s->out.len, s->type == FT_END);
    if (st != HELC_OK) {
        if (st == HELC_ERR_IO) return fail_errno(c->o, st, "write error", NULL);
        return st;
    }
    int force = 0;
    if (s->type == FT_DATA) {
        c->done += s->raw;
        if (s->name.len) {
            free(c->cur);
            c->cur = strndup((const char *)s->name.p, s->name.len);
        }
    } else {
        force = 1;
    }
    if (c->o->progress) {
        uint64_t now = helc_now_ms();
        if (force || !c->reported_any || now - c->last_report_ms >= 80) {
            c->last_report_ms = now;
            c->reported_any = 1;
            helc_progress p = { c->done, c->total, c->cur ? c->cur : "" };
            if (c->o->progress(&p, c->o->user)) return HELC_ERR_CANCELLED;
        }
    }
    return HELC_OK;
}

/* ------------------------------------------------------------------ */
static int is_skipped(const cctx *c, const struct stat *st)
{
    for (int i = 0; i < c->nskip; i++)
        if (st->st_dev == c->skip_dev[i] && st->st_ino == c->skip_ino[i]) return 1;
    return 0;
}

/* Hand the accumulated block to the pipeline. The buffer is swapped into the
 * slot, so no bytes are copied. */
static helc_status flush_acc(cctx *c)
{
    if (c->acc.len == 0) return HELC_OK;
    plslot *s = pl_acquire(c->pl);
    if (!s) return pl_error(c->pl);
    hbuf tmp = s->in;
    s->in = c->acc;
    c->acc = tmp;
    c->acc.len = 0;
    s->type = FT_DATA;
    s->raw = c->acc_fbytes;
    c->acc_fbytes = 0;
    s->force_store = c->acc_store;
    if (c->cur_arc) {
        size_t n = strlen(c->cur_arc);
        if (hbuf_reserve(&s->name, n + 1) == 0) { memcpy(s->name.p, c->cur_arc, n); s->name.len = n; }
    }
    pl_submit(c->pl, s);
    return HELC_OK;
}

/* Append bytes to the stream, flushing every time a block fills up. */
static helc_status acc_append(cctx *c, const void *data, size_t n)
{
    const uint8_t *p = data;
    while (n) {
        if (hbuf_reserve(&c->acc, c->chunk) != 0) { pl_fail(c->pl, HELC_ERR_NOMEM); return HELC_ERR_NOMEM; }
        size_t room = c->chunk - c->acc.len;
        size_t k = n < room ? n : room;
        memcpy(c->acc.p + c->acc.len, p, k);
        c->acc.len += k;
        p += k;
        n -= k;
        if (c->acc.len == c->chunk) {
            helc_status r = flush_acc(c);
            if (r != HELC_OK) return r;
        }
    }
    return HELC_OK;
}

/* Entry records are part of the compressed stream, just like in tar. */
static helc_status emit_meta(cctx *c, const char *arc, int kind, const struct stat *st, const char *link)
{
    meta_t m;
    memset(&m, 0, sizeof m);
    m.kind = kind;
    m.mode = st->st_mode & 07777;
    m.mtime_sec = st->st_mtim.tv_sec;
    m.mtime_nsec = (uint32_t)st->st_mtim.tv_nsec;
    m.size = (kind == HELC_ENTRY_FILE) ? (uint64_t)st->st_size : 0;
    m.path = arc;
    m.path_len = (uint32_t)strlen(arc);
    m.link = link;
    m.link_len = link ? (uint32_t)strlen(link) : 0;
    helc_status r = meta_encode(&c->rec, &m);
    if (r != HELC_OK) { pl_fail(c->pl, r); return r; }
    if (c->acc.len == 0) c->acc_store = 0;          /* records are always compressible */
    free(c->cur_arc);
    c->cur_arc = strdup(arc);
    r = acc_append(c, c->rec.p, c->rec.len);
    if (r != HELC_OK) return r;
    c->p_entries++;
    if (kind == HELC_ENTRY_FILE) c->p_files++;
    else if (kind == HELC_ENTRY_DIR) c->p_dirs++;
    else c->p_links++;
    return HELC_OK;
}

static helc_status add_file(cctx *c, const char *fspath, const char *arc)
{
    int fd = open(fspath, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return fail_errno(c->o, HELC_ERR_IO, "cannot read", fspath);
    struct stat st;
    if (fstat(fd, &st) != 0) {
        helc_status r = fail_errno(c->o, HELC_ERR_IO, "cannot stat", fspath);
        close(fd);
        return r;
    }
    if (!S_ISREG(st.st_mode) || is_skipped(c, &st)) {
        close(fd);
        if (!S_ISREG(st.st_mode)) c->p_skipped++;
        return HELC_OK;
    }
    helc_status r = emit_meta(c, arc, HELC_ENTRY_FILE, &st, NULL);
    if (r != HELC_OK) { close(fd); return r; }

    uint64_t remaining = (uint64_t)st.st_size;
    int store = c->smart && helc_has_compressed_ext(arc);
    if (remaining) {
        /* a block is either all "store" or all "compress": a precompressed file
         * never shares a block with compressible data */
        if (c->acc.len && c->acc_store != store) {
            r = flush_acc(c);
            if (r != HELC_OK) { close(fd); return r; }
        }
        c->acc_store = store;
    }
    while (remaining) {
        if (hbuf_reserve(&c->acc, c->chunk) != 0) {
            pl_fail(c->pl, HELC_ERR_NOMEM);
            close(fd);
            return HELC_ERR_NOMEM;
        }
        size_t room = c->chunk - c->acc.len;
        size_t want = remaining < room ? (size_t)remaining : room;
        size_t got = 0;
        while (got < want) {
            ssize_t k = read(fd, c->acc.p + c->acc.len + got, want - got);
            if (k < 0 && errno == EINTR) continue;
            if (k < 0) {
                r = fail_errno(c->o, HELC_ERR_IO, "read error", fspath);
                pl_fail(c->pl, r);
                close(fd);
                return r;
            }
            if (k == 0) {
                r = fail(c->o, HELC_ERR_IO, "%s: file shrank while being archived", fspath);
                pl_fail(c->pl, r);
                close(fd);
                return r;
            }
            got += (size_t)k;
        }
        c->acc.len += want;
        c->acc_fbytes += want;
        c->p_raw += want;
        remaining -= want;
        if (c->acc.len == c->chunk) {
            r = flush_acc(c);
            if (r != HELC_OK) { close(fd); return r; }
        }
    }
    if (!c->solid || store) {
        r = flush_acc(c);                      /* non-solid: every file ends its block */
        if (r != HELC_OK) { close(fd); return r; }
    }
    close(fd);
    return HELC_OK;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static helc_status add_tree(cctx *c, const char *fspath, const char *arc, int depth)
{
    if (depth > MAX_DEPTH) return fail(c->o, HELC_ERR_LIMIT, "%s: directories nested too deeply", fspath);
    if (strlen(arc) > HELC_MAX_PATH) return fail(c->o, HELC_ERR_INVALID_ARG, "%s: path too long", arc);

    struct stat st;
    if (lstat(fspath, &st) != 0) return fail_errno(c->o, HELC_ERR_IO, "cannot stat", fspath);
    if (is_skipped(c, &st)) return HELC_OK;
    if (depth > 0 && c->ex && helc_excl_match(c->ex, arc, S_ISDIR(st.st_mode))) return HELC_OK;

    if (S_ISREG(st.st_mode)) return add_file(c, fspath, arc);

    if (S_ISLNK(st.st_mode)) {
        char target[HELC_MAX_PATH + 1];
        ssize_t n = readlink(fspath, target, HELC_MAX_PATH);
        if (n < 1) return fail_errno(c->o, HELC_ERR_IO, "cannot read link", fspath);
        target[n] = 0;
        return emit_meta(c, arc, HELC_ENTRY_SYMLINK, &st, target);
    }

    if (!S_ISDIR(st.st_mode)) { c->p_skipped++; return HELC_OK; }

    helc_status r = emit_meta(c, arc, HELC_ENTRY_DIR, &st, NULL);
    if (r != HELC_OK) return r;

    DIR *d = opendir(fspath);
    if (!d) return fail_errno(c->o, HELC_ERR_IO, "cannot open directory", fspath);
    size_t xmark = c->ex ? helc_excl_mark(c->ex) : 0;
    if (c->ex && c->o->gitignore) {
        char *gi = NULL;
        if (asprintf(&gi, "%s/.gitignore", fspath) >= 0) { helc_excl_load(c->ex, gi, arc); free(gi); }
    }
    char **names = NULL;
    size_t n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 32;
            char **nn = realloc(names, nc * sizeof *nn);
            if (!nn) { r = HELC_ERR_NOMEM; break; }
            names = nn;
            cap = nc;
        }
        names[n] = strdup(de->d_name);
        if (!names[n]) { r = HELC_ERR_NOMEM; break; }
        n++;
    }
    closedir(d);
    if (r == HELC_OK) {
        if (n > 1) qsort(names, n, sizeof *names, cmp_str);   /* reproducible archives */
        for (size_t i = 0; i < n && r == HELC_OK; i++) {
            char *cf = NULL, *ca = NULL;
            if (asprintf(&cf, "%s/%s", fspath, names[i]) < 0 ||
                asprintf(&ca, "%s/%s", arc, names[i]) < 0) {
                free(cf);
                r = HELC_ERR_NOMEM;
                break;
            }
            r = add_tree(c, cf, ca, depth + 1);
            free(cf);
            free(ca);
        }
    }
    for (size_t i = 0; i < n; i++) free(names[i]);
    free(names);
    if (c->ex) helc_excl_pop(c->ex, xmark);
    return r;
}

static int count_cb(void *u, const char *fs, const char *arc, const struct stat *st, int excluded)
{
    (void)fs; (void)arc;
    if (!excluded && S_ISREG(st->st_mode)) *(uint64_t *)u += (uint64_t)st->st_size;
    return 0;
}

static uint64_t count_tree(const char *path, int depth)
{
    struct stat st;
    if (depth > MAX_DEPTH || lstat(path, &st) != 0) return 0;
    if (S_ISREG(st.st_mode)) return (uint64_t)st.st_size;
    if (!S_ISDIR(st.st_mode)) return 0;
    DIR *d = opendir(path);
    if (!d) return 0;
    uint64_t sum = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *child = NULL;
        if (asprintf(&child, "%s/%s", path, de->d_name) < 0) break;
        sum += count_tree(child, depth + 1);
        free(child);
    }
    closedir(d);
    return sum;
}

/* name under which an input is stored: its final path component */
static helc_status arcname_of(const char *in, char *out, size_t cap, helc_options *o)
{
    char tmp[HELC_MAX_PATH + 1];
    size_t n = strlen(in);
    if (n == 0 || n > HELC_MAX_PATH) return fail(o, HELC_ERR_INVALID_ARG, "bad input path");
    memcpy(tmp, in, n + 1);
    while (n > 1 && tmp[n - 1] == '/') tmp[--n] = 0;
    const char *base = strrchr(tmp, '/');
    base = base ? base + 1 : tmp;
    if (!strcmp(base, ".") || !strcmp(base, "..") || !*base) {
        char rp[PATH_MAX];
        if (!realpath(in, rp)) return fail_errno(o, HELC_ERR_IO, "cannot resolve", in);
        const char *b2 = strrchr(rp, '/');
        b2 = b2 ? b2 + 1 : rp;
        if (!*b2) return fail(o, HELC_ERR_INVALID_ARG, "%s: cannot archive the filesystem root", in);
        base = b2;
        snprintf(out, cap, "%s", base);
        return HELC_OK;
    }
    snprintf(out, cap, "%s", base);
    return HELC_OK;
}

/* ------------------------------------------------------------------ */
static helc_status create_core(const char *const *inputs, int n_inputs, const char *output,
                               helc_options *o, helc_stats *stats)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    helc_stats dummy;
    if (!stats) stats = &dummy;
    memset(stats, 0, sizeof *stats);

    if (!inputs || n_inputs < 1 || !output || !*output)
        return fail(o, HELC_ERR_INVALID_ARG, "nothing to archive");
    if (o->format && *o->format) {
        const fmt_t *f = fmt_lookup(o->format);
        if (!f) return fail(o, HELC_ERR_INVALID_ARG, "unknown format '%s'", o->format);
        if (f->impl != IMPL_NATIVE) return writer_create(f, inputs, n_inputs, output, o, stats);
    }
    if (o->encryption && *o->encryption && strcasecmp(o->encryption, "auto") && strcasecmp(o->encryption, "native"))
        return fail(o, HELC_ERR_INVALID_ARG, "encryption method '%s' cannot be used with format hc", o->encryption);
    if (o->algo != HELC_ALGO_AUTO && ((int)o->algo < 0 || o->algo > HELC_ALGO_XZ))
        return fail(o, HELC_ERR_INVALID_ARG, "unknown algorithm");
    if (o->password && !*o->password)
        return fail(o, HELC_ERR_INVALID_ARG, "empty password");

    /* xz benefits from a longer history: 16 MiB blocks give ~3% smaller archives than 4 MiB */
    uint32_t chunk = o->chunk_size ? o->chunk_size : (o->algo == HELC_ALGO_XZ ? 16u << 20 : HELC_DEFAULT_CHUNK);
    if (chunk < HELC_MIN_CHUNK || chunk > HELC_MAX_CHUNK)
        return fail(o, HELC_ERR_INVALID_ARG, "chunk size must be between 4 KiB and 256 MiB");
    int threads = o->threads > 0 ? o->threads : helc_default_threads();
    if (threads > 64) threads = 64;

    /* top-level names, validated before we touch the disk */
    char **tops = calloc((size_t)n_inputs, sizeof *tops);
    if (!tops) return HELC_ERR_NOMEM;
    helc_status rc = HELC_OK;
    for (int i = 0; i < n_inputs && rc == HELC_OK; i++) {
        struct stat st;
        if (lstat(inputs[i], &st) != 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot access", inputs[i]); break; }
        char nm[HELC_MAX_PATH + 1];
        rc = arcname_of(inputs[i], nm, sizeof nm, o);
        if (rc != HELC_OK) break;
        for (int j = 0; j < i; j++)
            if (!strcmp(tops[j], nm)) { rc = fail(o, HELC_ERR_INVALID_ARG, "two inputs share the name '%s'", nm); break; }
        if (rc == HELC_OK && !(tops[i] = strdup(nm))) rc = HELC_ERR_NOMEM;
    }
    if (rc != HELC_OK) goto done_names;

    cctx c;
    memset(&c, 0, sizeof c);
    c.o = o;
    c.ex = helc_excl_from_options(o);
    if (!c.ex && (o->n_exclude || o->n_exclude_from || o->exclude_vcs || o->gitignore)) { rc = o->detail[0] ? HELC_ERR_IO : HELC_ERR_NOMEM; goto done_names; }
    c.algo = o->algo == HELC_ALGO_AUTO ? HELC_ALGO_ZSTD : (int)o->algo;
    c.level = codec_clamp_level(c.algo, o->level);
    c.chunk = chunk;
    c.smart = o->smart_store;
    c.solid = o->solid;
    c.bound = codec_bound(chunk);
    c.nthreads = threads;

    struct stat ost;
    if (lstat(output, &ost) == 0) {
        if (!o->overwrite) {
            rc = fail(o, HELC_ERR_EXISTS, "%s already exists", output);
            goto done_names;
        }
        if (S_ISREG(ost.st_mode)) {
            c.skip_dev[c.nskip] = ost.st_dev;
            c.skip_ino[c.nskip++] = ost.st_ino;
        }
    }

    /* temp file next to the destination, renamed on success */
    const char *slash = strrchr(output, '/');
    char dir[PATH_MAX];
    if (slash) {
        size_t dl = (size_t)(slash - output);
        if (dl == 0) dl = 1;
        if (dl >= sizeof dir) { rc = fail(o, HELC_ERR_INVALID_ARG, "output path too long"); goto done_names; }
        memcpy(dir, output, dl);
        dir[dl] = 0;
    } else {
        strcpy(dir, ".");
    }
    char *tmp = NULL;
    if (asprintf(&tmp, "%s/.%s.XXXXXX", dir, slash ? slash + 1 : output) < 0) { rc = HELC_ERR_NOMEM; goto done_names; }
    int fd = mkstemp(tmp);
    if (fd < 0) {
        rc = fail_errno(o, HELC_ERR_IO, "cannot create output", output);
        free(tmp);
        goto done_names;
    }
    struct stat tst;
    if (fstat(fd, &tst) == 0) {
        c.skip_dev[c.nskip] = tst.st_dev;
        c.skip_ino[c.nskip++] = tst.st_ino;
    }
    c.out = fdopen(fd, "wb");
    if (!c.out) { close(fd); unlink(tmp); free(tmp); rc = HELC_ERR_IO; goto done_names; }
    setvbuf(c.out, NULL, _IOFBF, 1 << 20);

    /* header (+ key derivation, which can take a second on purpose) */
    hdr_t h;
    memset(&h, 0, sizeof h);
    h.version = HELC_FORMAT_VER;
    h.chunk_size = chunk;
    if (o->password) {
        rc = crypt_setup_encrypt(&c.cr, o->password, o->kdf, &h);
        if (rc != HELC_OK) {
            if (rc == HELC_ERR_CRYPTO) fail(o, rc, "key derivation failed (not enough memory?)");
            goto fail_out;
        }
    }
    uint8_t hb[HELC_HDR_SIZE];
    hdr_encode(&h, hb);
    if (fwrite(hb, 1, sizeof hb, c.out) != sizeof hb) { rc = fail_errno(o, HELC_ERR_IO, "write error", output); goto fail_out; }

    if (o->progress) {
        for (int i = 0; i < n_inputs; i++) {
            if (c.ex) helc_excl_walk(c.ex, inputs[i], tops[i], count_cb, &c.total);
            else c.total += count_tree(inputs[i], 0);
        }
    }

    c.tls = calloc((size_t)threads, sizeof *c.tls);
    if (!c.tls) { rc = HELC_ERR_NOMEM; goto fail_out; }
    for (int i = 0; i < threads; i++)
        if (!(c.tls[i] = codec_tls_new())) { rc = HELC_ERR_NOMEM; goto fail_tls; }

    c.pl = pl_new(threads, c_work, c_sink, &c);
    if (!c.pl) { rc = HELC_ERR_NOMEM; goto fail_tls; }

    helc_status pr = HELC_OK;
    for (int i = 0; i < n_inputs && pr == HELC_OK; i++)
        pr = add_tree(&c, inputs[i], tops[i], 0);

    if (pr == HELC_OK) pr = flush_acc(&c);
    if (pr == HELC_OK) {
        plslot *s = pl_acquire(c.pl);
        if (!s) {
            pr = pl_error(c.pl);
        } else if (hbuf_reserve(&s->out, 17) != 0) {
            pr = HELC_ERR_NOMEM;
            pl_fail(c.pl, pr);
        } else {
            s->out.p[0] = FT_END;
            put_u64(s->out.p + 1, c.p_entries);
            put_u64(s->out.p + 9, c.p_raw);
            s->out.len = 17;
            s->type = FT_END;
            pl_submit(c.pl, s);
        }
    }
    if (pr != HELC_OK) pl_fail(c.pl, pr);
    rc = pl_finish(c.pl);        /* joins threads; first error wins */

    if (rc == HELC_OK) {
        if (fflush(c.out) != 0 || fsync(fileno(c.out)) != 0) {
            rc = fail_errno(o, HELC_ERR_IO, "write error", output);
        } else {
            off_t sz = ftello(c.out);
            stats->archive_bytes = sz > 0 ? (uint64_t)sz : 0;
            mode_t um = umask(0);
            umask(um);
            fchmod(fileno(c.out), 0666 & ~um);
        }
    }

fail_tls:
    for (int i = 0; i < threads; i++) codec_tls_free(c.tls[i]);
    free(c.tls);
fail_out:
    if (fclose(c.out) != 0 && rc == HELC_OK) rc = fail_errno(o, HELC_ERR_IO, "write error", output);
    if (rc == HELC_OK && rename(tmp, output) != 0) rc = fail_errno(o, HELC_ERR_IO, "cannot finalize", output);
    if (rc != HELC_OK) unlink(tmp);
    free(tmp);

    stats->files = c.p_files;
    stats->dirs = c.p_dirs;
    stats->symlinks = c.p_links;
    stats->skipped = c.p_skipped;
    stats->raw_bytes = c.p_raw;
    free(c.cur);
    free(c.cur_arc);
    helc_excl_free(c.ex);
    hbuf_free(&c.rec);
    hbuf_free(&c.acc);
    hbuf_free(&c.scratch);
    crypt_wipe(&c.cr);

done_names:
    for (int i = 0; i < n_inputs; i++) free(tops[i]);
    free(tops);
    return rc;
}

/* Public entry: build the archive, then the optional recovery record and volume split. */
helc_status helc_create(const char *const *inputs, int n_inputs, const char *output,
                        helc_options *o, helc_stats *stats)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    if (o->recovery < 0 || o->recovery > 100) return fail(o, HELC_ERR_INVALID_ARG, "recovery percent must be 0..100");
    if (o->split_size && o->split_size < 1024) return fail(o, HELC_ERR_INVALID_ARG, "volume size must be at least 1 KiB");
    helc_status rc = create_core(inputs, n_inputs, output, o, stats);
    if (rc != HELC_OK) return rc;
    if (o->recovery > 0) {
        rc = helc_protect(output, o->recovery, o);
        if (rc != HELC_OK) { unlink(output); return rc; }
    }
    if (o->split_size) {
        struct stat sb;
        if (stat(output, &sb) == 0 && (uint64_t)sb.st_size > o->split_size) {
            rc = helc_split(output, o->split_size, o, NULL);
            if (rc != HELC_OK) return rc;
            unlink(output);
        } else if (stat(output, &sb) == 0) {
            /* smaller than one part: keep a single file; it needs no .001 suffix */
        }
    }
    return HELC_OK;
}
