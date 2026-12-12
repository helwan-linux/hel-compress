/*
 * extract.c - helc_extract / helc_test / helc_list / helc_probe.
 *
 * Native archives use the same ordered pipeline as creation:
 *   reader+decryptor (caller thread) -> decompress workers -> in-order writer
 */
#include "internal.h"

#include <strings.h>
#include <sys/stat.h>

#include <errno.h>
#include <stdlib.h>
#include <unistd.h>
#include <zlib.h>

typedef struct {
    helc_options *o;
    fsx      *fs;
    int       dry;
    uint32_t  chunk;
    codec_tls **tls;
    pipeline *pl;
    uint64_t  max_bytes;

    /* written by the producer, read by the sink (progress) */
    uint64_t  read_pos;
    uint64_t  file_size;

    /* sink state. The decompressed stream is: record, file bytes, record, ... */
    hbuf      pb;                 /* partially received META record */
    int       active, fd;         /* a file is currently receiving bytes */
    uint64_t  remain;
    uint32_t  cur_mode, cur_mtn;
    int64_t   cur_mt;
    uint64_t  entries, data_bytes;
    uint64_t  files, dirs, links, skipped;
    dirlist_t dirmeta;
    char     *cur_name;
    uint64_t  last_report_ms;
    int       reported_any;
    int       got_end;
    int       filter;             /* honour o->only for this run */
    helc_list_cb list_cb;         /* list mode */
    void     *list_user;
    int       list_stop;
} xctx;

/* ------------------------------------------------------------------ */
static void x_work(void *vx, plslot *s, int tid)
{
    xctx *x = vx;
    if (s->type != FT_DATA) return;
    const uint8_t *b = s->in.p;
    size_t n = s->in.len;
    if (n < DATA_HDR_SIZE) goto bad;
    int method = b[1];
    uint32_t rawlen = get_u32(b + 2);
    uint32_t crc = get_u32(b + 6);
    if (method > HELC_ALGO_XZ || rawlen == 0 || rawlen > x->chunk) goto bad;
    if (hbuf_reserve(&s->out, rawlen) != 0) { pl_fail(x->pl, HELC_ERR_NOMEM); return; }
    if (codec_decompress(x->tls[tid], method, b + DATA_HDR_SIZE, n - DATA_HDR_SIZE, s->out.p, rawlen) != 0)
        goto bad;
#ifndef HELC_FUZZING
    if (crc != (uint32_t)crc32(0, s->out.p, rawlen)) goto bad;
#else
    (void)crc;
#endif
    s->out.len = rawlen;
    return;
bad:
    fail(x->o, HELC_ERR_CORRUPT, "a data block failed to decompress or its checksum does not match");
    pl_fail(x->pl, HELC_ERR_CORRUPT);
}

static helc_status finish_file(xctx *x)
{
    helc_status r = HELC_OK;
    x->active = 0;
    if (x->fd >= 0) {
        int fd = x->fd;
        x->fd = -1;
        if (fsx_finish_file(x->fs, fd, x->cur_mode, x->cur_mt, x->cur_mtn) != 0)
            r = fail_errno(x->o, HELC_ERR_IO, "write error", x->cur_name);
    }
    return r;
}

/* x->pb holds one complete META record. */
static helc_status handle_record(xctx *x)
{
    meta_t m;
    helc_status r = meta_decode(&x->pb, &m);
    if (r != HELC_OK) return fail(x->o, r, "malformed entry header");
    if (!helc_path_is_safe(m.path, m.path_len))
        return fail(x->o, HELC_ERR_UNSAFE_PATH, "refusing unsafe path in archive: %.200s", m.path);
    x->entries++;
    free(x->cur_name);
    x->cur_name = strdup(m.path);

    if (x->filter && !helc_only_match(x->o, m.path)) {
        /* not selected: file bytes still have to be consumed from the stream and dropped */
        if (m.kind == HELC_ENTRY_FILE) {
            x->active = 1;
            x->fd = -1;
            x->remain = m.size;
            if (x->remain == 0) x->active = 0;
        }
        return HELC_OK;
    }

    if (x->list_cb) {
        helc_entry e = { m.path, (helc_entry_kind)m.kind, m.mode, m.mtime_sec, m.size, m.link };
        if (x->list_cb(&e, x->list_user)) { x->list_stop = 1; return HELC_ERR_CANCELLED; }
    }

    if (m.kind == HELC_ENTRY_DIR) {
        if (!x->dry) {
            if (fsx_mkdir(x->fs, m.path) != 0)
                return fail_errno(x->o, HELC_ERR_IO, "cannot create directory", m.path);
            if (dirlist_add(&x->dirmeta, m.path, m.mode, m.mtime_sec, m.mtime_nsec) != 0)
                return HELC_ERR_NOMEM;
        }
        x->dirs++;
    } else if (m.kind == HELC_ENTRY_SYMLINK) {
        if (!x->dry) {
            int k = fsx_symlink(x->fs, m.path, m.link);
            if (k < 0) return fail_errno(x->o, HELC_ERR_IO, "cannot create symlink", m.path);
            if (k == 1) { x->skipped++; return HELC_OK; }
            fsx_set_symlink_time(x->fs, m.path, m.mtime_sec, m.mtime_nsec);
        }
        x->links++;
    } else {
        x->active = 1;
        x->fd = -1;
        x->remain = m.size;
        x->cur_mode = m.mode;
        x->cur_mt = m.mtime_sec;
        x->cur_mtn = m.mtime_nsec;
        if (!x->dry) {
            int fd = -1;
            int k = fsx_create(x->fs, m.path, &fd);
            if (k < 0) { x->active = 0; return fail_errno(x->o, HELC_ERR_IO, "cannot create file", m.path); }
            if (k == 1) x->skipped++;                 /* exists: bytes are read and dropped */
            else { x->fd = fd; x->files++; }
        } else {
            x->files++;
        }
        if (x->remain == 0) return finish_file(x);
    }
    return HELC_OK;
}

/* Consume one decompressed block: file bytes and META records interleaved,
 * records and files may straddle block boundaries. */
static helc_status do_data(xctx *x, plslot *s)
{
    const uint8_t *src = s->out.p;
    size_t left = s->out.len;
    while (left) {
        if (x->active) {
            size_t n = left < x->remain ? left : (size_t)x->remain;
            if (x->max_bytes && x->data_bytes + n > x->max_bytes)
                return fail(x->o, HELC_ERR_LIMIT, "extracted size exceeds the configured limit");
            if (x->fd >= 0) {
                const uint8_t *w = src;
                size_t rest = n;
                while (rest) {
                    ssize_t k = write(x->fd, w, rest);
                    if (k < 0 && errno == EINTR) continue;
                    if (k < 0) return fail_errno(x->o, HELC_ERR_IO, "write error", x->cur_name);
                    w += k;
                    rest -= (size_t)k;
                }
            }
            x->remain -= n;
            x->data_bytes += n;
            src += n;
            left -= n;
            if (x->remain == 0) {
                helc_status r = finish_file(x);
                if (r != HELC_OK) return r;
            }
            continue;
        }

        /* gather a META record: 34 fixed bytes, then path and link */
        size_t have = x->pb.len, need;
        if (have < META_FIXED_SIZE) {
            need = META_FIXED_SIZE - have;
        } else {
            uint32_t pl = get_u32(x->pb.p + 26), ll = get_u32(x->pb.p + 30);
            if (pl < 1 || pl > HELC_MAX_PATH_READ || ll > HELC_MAX_PATH_READ)
                return fail(x->o, HELC_ERR_CORRUPT, "malformed entry header");
            need = (size_t)META_FIXED_SIZE + pl + ll - have;
        }
        size_t n = left < need ? left : need;
        if (hbuf_reserve(&x->pb, have + n + 2) != 0) return HELC_ERR_NOMEM;
        memcpy(x->pb.p + have, src, n);
        x->pb.len += n;
        src += n;
        left -= n;
        if (x->pb.p[0] != FT_META) return fail(x->o, HELC_ERR_CORRUPT, "malformed entry header");
        if (x->pb.len >= META_FIXED_SIZE) {
            uint32_t pl = get_u32(x->pb.p + 26), ll = get_u32(x->pb.p + 30);
            if (pl < 1 || pl > HELC_MAX_PATH_READ || ll > HELC_MAX_PATH_READ)
                return fail(x->o, HELC_ERR_CORRUPT, "malformed entry header");
            if (x->pb.len == (size_t)META_FIXED_SIZE + pl + ll) {
                helc_status r = handle_record(x);
                x->pb.len = 0;
                if (r != HELC_OK) return r;
            }
        }
    }
    return HELC_OK;
}

static helc_status x_sink(void *vx, plslot *s)
{
    xctx *x = vx;
    helc_status r = HELC_OK;
    int force = 0;

    switch (s->type) {
    case FT_DATA: r = do_data(x, s); break;
    case FT_END:
        if (x->active || x->pb.len)
            return fail(x->o, HELC_ERR_CORRUPT, "archive ends in the middle of an entry");
        if (s->in.len != 17 ||
            get_u64(s->in.p + 1) != x->entries || get_u64(s->in.p + 9) != x->data_bytes)
            return fail(x->o, HELC_ERR_CORRUPT, "archive trailer does not match its contents");
        x->got_end = 1;
        force = 1;
        break;
    default:
        return HELC_ERR_CORRUPT;
    }
    if (r != HELC_OK) return r;

    if (x->o->progress) {
        uint64_t now = helc_now_ms();
        if (force || !x->reported_any || now - x->last_report_ms >= 80) {
            x->last_report_ms = now;
            x->reported_any = 1;
            uint64_t pos = __atomic_load_n(&x->read_pos, __ATOMIC_RELAXED);
            helc_progress p = { force ? x->file_size : pos, x->file_size, x->cur_name ? x->cur_name : "" };
            if (x->o->progress(&p, x->o->user)) return HELC_ERR_CANCELLED;
        }
    }
    return HELC_OK;
}

static void describe_status(helc_options *o, helc_status s)
{
    if (o->detail[0]) return;
    switch (s) {
    case HELC_ERR_TRUNCATED:    fail(o, s, "unexpected end of archive"); break;
    case HELC_ERR_BAD_PASSWORD: fail(o, s, "wrong password, or the archive header was modified"); break;
    case HELC_ERR_CORRUPT:      fail(o, s, "data is damaged or has been modified"); break;
    default: break;
    }
}

/* Shared by extract (dry=0) and test (dry=1). */
static helc_status native_run(const char *archive, const char *outdir, int dry,
                              helc_options *o, helc_stats *st, helc_list_cb lcb, void *luser)
{
    rd_t r;
    helc_status rc = rd_open(&r, archive, o->password, o);
    if (rc != HELC_OK) { describe_status(o, rc); return rc; }

    xctx x;
    memset(&x, 0, sizeof x);
    x.o = o;
    x.dry = dry;
    x.chunk = r.hdr.chunk_size;
    x.max_bytes = o->max_bytes;
    x.fd = -1;
    x.list_cb = lcb;
    x.list_user = luser;
    x.file_size = r.file_size;
    x.filter = o->n_only > 0 && (!dry || lcb);

    if (!dry) {
        int err = 0;
        x.fs = fsx_open(outdir, o->overwrite, &err);
        if (!x.fs) {
            errno = err;
            rc = fail_errno(o, HELC_ERR_IO, "cannot open output directory", outdir);
            rd_close(&r);
            return rc;
        }
    }

    int threads = o->threads > 0 ? o->threads : helc_default_threads();
    if (threads > 64) threads = 64;
    x.tls = calloc((size_t)threads, sizeof *x.tls);
    if (!x.tls) { rc = HELC_ERR_NOMEM; goto out; }
    for (int i = 0; i < threads; i++)
        if (!(x.tls[i] = codec_tls_new())) { rc = HELC_ERR_NOMEM; goto out_tls; }

    x.pl = pl_new(threads, x_work, x_sink, &x);
    if (!x.pl) { rc = HELC_ERR_NOMEM; goto out_tls; }

    for (;;) {
        plslot *s = pl_acquire(x.pl);
        if (!s) break;
        int final = 0;
        helc_status fr = rd_next(&r, &s->in, 0, &final);
        if (fr != HELC_OK) {
            describe_status(o, fr);
            pl_fail(x.pl, fr);
            break;
        }
        uint8_t t = s->in.p[0];
        if (t != FT_META && t != FT_DATA && t != FT_END) {
            fail(o, HELC_ERR_CORRUPT, "unknown block type");
            pl_fail(x.pl, HELC_ERR_CORRUPT);
            break;
        }
        s->type = t;
        long pos = ftell(r.f);
        if (pos > 0) __atomic_store_n(&x.read_pos, (uint64_t)pos, __ATOMIC_RELAXED);
        pl_submit(x.pl, s);
        if (final) break;
    }
    rc = pl_finish(x.pl);
    if (rc == HELC_ERR_CANCELLED && x.list_stop) rc = HELC_OK;      /* caller stopped the listing */
    else if (rc == HELC_OK && !x.got_end) rc = HELC_ERR_TRUNCATED;
    if (rc == HELC_OK && !dry) dirlist_apply(&x.dirmeta, x.fs);

out_tls:
    for (int i = 0; i < threads; i++) codec_tls_free(x.tls[i]);
    free(x.tls);
out:
    if (rc != HELC_OK) {
        describe_status(o, rc);
    }
    if (st) {
        st->files = x.files;
        st->dirs = x.dirs;
        st->symlinks = x.links;
        st->skipped = x.skipped;
        st->raw_bytes = x.data_bytes;
        st->archive_bytes = r.file_size;
    }
    if (x.fd >= 0) close(x.fd);
    hbuf_free(&x.pb);
    free(x.cur_name);
    dirlist_free(&x.dirmeta);
    fsx_close(x.fs);
    rd_close(&r);
    return rc;
}

/* ------------------------------------------------------------------ */
static int is_native(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char m[HELC_MAGIC_LEN];
    size_t n = fread(m, 1, sizeof m, f);
    fclose(f);
    return n == sizeof m && memcmp(m, HELC_MAGIC, HELC_MAGIC_LEN) == 0;
}

/* gpg symmetric files: .gpg / .pgp starting with an OpenPGP symmetric-key packet */
static int is_gpg(const char *path)
{
    size_t n = strlen(path);
    int ext = (n > 4 && !strcasecmp(path + n - 4, ".gpg")) || (n > 4 && !strcasecmp(path + n - 4, ".pgp"));
    if (!ext) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    int b = fgetc(f);
    fclose(f);
    return b == 0x8c || b == 0xc3;
}

/* the content of a single compressed file that is not itself an archive (name.br -> name) */
static helc_status single_file_run(foreign_mode mode, int fd, const char *name, const char *outdir,
                                   helc_options *o, helc_list_cb cb, void *user, helc_stats *st)
{
    struct stat sb;
    if (fstat(fd, &sb) != 0) return fail_errno(o, HELC_ERR_IO, "cannot read", NULL);
    st->files = 1;
    st->raw_bytes = (uint64_t)sb.st_size;
    if (mode == FOREIGN_TEST) return HELC_OK;
    if (mode == FOREIGN_LIST) {
        helc_entry he;
        memset(&he, 0, sizeof he);
        he.path = name; he.kind = HELC_ENTRY_FILE; he.mode = 0644; he.size = (uint64_t)sb.st_size;
        cb(&he, user);
        return HELC_OK;
    }
    int err = 0;
    fsx *fs = fsx_open(outdir, o->overwrite, &err);
    if (!fs) { errno = err; return fail_errno(o, HELC_ERR_IO, "cannot open output directory", outdir); }
    int ofd = -1;
    helc_status rc = HELC_OK;
    int k = fsx_create(fs, name, &ofd);
    if (k < 0) rc = fail_errno(o, HELC_ERR_IO, "cannot create file", name);
    else if (k == 1) { st->skipped++; st->files = 0; }
    else {
        char buf[65536];
        off_t pos = 0;
        for (;;) {
            ssize_t n = pread(fd, buf, sizeof buf, pos);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) { rc = fail_errno(o, HELC_ERR_IO, "read error", NULL); break; }
            if (n == 0) break;
            pos += n;
            const char *p = buf;
            ssize_t left = n;
            while (left) {
                ssize_t w = write(ofd, p, (size_t)left);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) { rc = fail_errno(o, HELC_ERR_IO, "write error", name); break; }
                p += w; left -= w;
            }
            if (rc != HELC_OK) break;
        }
        if (rc != HELC_OK) close(ofd);
        else if (fsx_finish_file(fs, ofd, 0644, sb.st_mtime, 0) != 0) rc = fail_errno(o, HELC_ERR_IO, "write error", name);
    }
    fsx_close(fs);
    return rc;
}

static helc_status run_any(foreign_mode mode, const char *path, const char *outdir, helc_options *o,
                           helc_list_cb cb, void *user, helc_stats *st, int depth)
{
    char first[4200];
    if (depth == 0 && vol_first(path, first, sizeof first)) {
        int fd = anon_tmpfile();
        if (fd < 0) return fail_errno(o, HELC_ERR_IO, "cannot create temporary file", NULL);
        helc_progress_cb keep = o->progress;
        if (mode == FOREIGN_LIST) o->progress = NULL;
        helc_status rc = vol_join_to_fd(first, fd, o);
        if (rc == HELC_OK) {
            char inner[64];
            snprintf(inner, sizeof inner, "/proc/self/fd/%d", fd);
            rc = run_any(mode, inner, outdir, o, cb, user, st, depth + 1);
            struct stat vs;
            if (fstat(fd, &vs) == 0) st->archive_bytes = (uint64_t)vs.st_size;
        }
        o->progress = keep;
        close(fd);
        return rc;
    }
    if (is_native(path)) {
        if (mode == FOREIGN_EXTRACT) return native_run(path, outdir, 0, o, st, NULL, NULL);
        if (mode == FOREIGN_TEST) return native_run(path, NULL, 1, o, st, NULL, NULL);
        /* Entry records live inside the compressed stream, so listing decompresses it
         * (a dry run that reports each record) and stops early if the callback asks. */
        helc_progress_cb keep = o->progress;
        o->progress = NULL;
        helc_status rc = native_run(path, NULL, 1, o, st, cb, user);
        o->progress = keep;
        return rc;
    }
    int sealed = seal_is_sealed(path);
    if (sealed || is_gpg(path)) {
        if (depth > 0) return fail(o, HELC_ERR_FORMAT, "nested encrypted wrappers are not supported");
        if (!o->password) return HELC_ERR_PASSWORD_REQUIRED;
        int fd = anon_tmpfile();
        if (fd < 0) return fail_errno(o, HELC_ERR_IO, "cannot create temporary file", NULL);
        helc_status rc = sealed ? seal_decrypt_to_fd(path, fd, o->password, o) : gpg_decrypt_to_fd(path, fd, o->password, o);
        if (rc == HELC_OK) {
            char inner[64];
            snprintf(inner, sizeof inner, "/proc/self/fd/%d", fd);
            helc_progress_cb keep = o->progress;
            if (mode == FOREIGN_LIST) o->progress = NULL;
            rc = run_any(mode, inner, outdir, o, cb, user, st, depth + 1);
            o->progress = keep;
            struct stat os;
            if (stat(path, &os) == 0) st->archive_bytes = (uint64_t)os.st_size;
        }
        close(fd);
        return rc;
    }
    {
        size_t pn = strlen(path);
        if (pn > 3 && !strcasecmp(path + pn - 3, ".br")) {
            if (depth > 0) return fail(o, HELC_ERR_FORMAT, "nested wrappers are not supported");
            int fd = anon_tmpfile();
            if (fd < 0) return fail_errno(o, HELC_ERR_IO, "cannot create temporary file", NULL);
            helc_status rc = br_decompress_to_fd(path, fd, o);
            if (rc == HELC_OK) {
                char inner[64];
                snprintf(inner, sizeof inner, "/proc/self/fd/%d", fd);
                if (is_native(inner) || foreign_probe(inner) == HELC_OK) {
                    rc = run_any(mode, inner, outdir, o, cb, user, st, depth + 1);
                } else {
                    const char *b = strrchr(path, '/');
                    char name[512];
                    snprintf(name, sizeof name, "%s", b ? b + 1 : path);
                    name[strlen(name) - 3] = 0;
                    if (!*name) snprintf(name, sizeof name, "data");
                    rc = single_file_run(mode, fd, name, outdir, o, cb, user, st);
                }
                struct stat os;
                if (stat(path, &os) == 0) st->archive_bytes = (uint64_t)os.st_size;
            }
            close(fd);
            return rc;
        }
    }
    if (ext_is_squashfs(path) || (ext_is_7z_or_rar(path) && ext_archive_encrypted(path)))
        return ext_run(mode, path, outdir, o, cb, user, st);
    return foreign_run(mode, path, outdir, o, cb, user, st);
}

helc_status helc_extract(const char *archive, const char *outdir, helc_options *o, helc_stats *st)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    helc_stats dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof *st);
    o->detail[0] = 0;
    if (!archive || !outdir) return fail(o, HELC_ERR_INVALID_ARG, "missing archive or output directory");
    return run_any(FOREIGN_EXTRACT, archive, outdir, o, NULL, NULL, st, 0);
}

helc_status helc_test(const char *archive, helc_options *o, helc_stats *st)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    helc_stats dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof *st);
    o->detail[0] = 0;
    if (!archive) return fail(o, HELC_ERR_INVALID_ARG, "missing archive");
    return run_any(FOREIGN_TEST, archive, NULL, o, NULL, NULL, st, 0);
}

helc_status helc_list(const char *archive, helc_options *o, helc_list_cb cb, void *user, helc_stats *st)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    helc_stats dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof *st);
    o->detail[0] = 0;
    if (!archive || !cb) return fail(o, HELC_ERR_INVALID_ARG, "missing archive or callback");
    return run_any(FOREIGN_LIST, archive, NULL, o, cb, user, st, 0);
}

helc_status helc_probe(const char *archive, helc_info *info)
{
    memset(info, 0, sizeof *info);
    char vfirst[4200];
    if (vol_first(archive, vfirst, sizeof vfirst)) archive = vfirst;
    FILE *f = fopen(archive, "rb");
    if (!f) return HELC_ERR_IO;
    uint8_t raw[HELC_HDR_SIZE];
    size_t n = fread(raw, 1, sizeof raw, f);
    fclose(f);
    if (n >= HELC_MAGIC_LEN && memcmp(raw, HELC_MAGIC, HELC_MAGIC_LEN) == 0) {
        if (n < sizeof raw) return HELC_ERR_TRUNCATED;
        hdr_t h;
        helc_status s = hdr_decode(raw, &h);
        if (s != HELC_OK) return s;
        info->is_native = 1;
        info->encrypted = (h.flags & HELC_FLAG_ENCRYPTED) ? 1 : 0;
        info->version = h.version;
        info->chunk_size = h.chunk_size;
        return HELC_OK;
    }
    if (n >= 8 && memcmp(raw, "\x89HELE\r\n\x1a", 8) == 0) { info->encrypted = 1; return HELC_OK; }
    if (is_gpg(archive)) { info->encrypted = 1; return HELC_OK; }
    if (ext_is_squashfs(archive)) return HELC_OK;
    if (ext_is_7z_or_rar(archive) && ext_archive_encrypted(archive)) { info->encrypted = 1; return HELC_OK; }
    return foreign_probe(archive);
}
