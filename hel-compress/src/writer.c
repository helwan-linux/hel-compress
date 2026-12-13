/*
 * writer.c - creation of every non-native format: zip, 7z, tar.*, cpio.*, iso,
 * xar, shar, ar, single-file compressors (libarchive), rar / squashfs / brotli
 * (external programs) - plus the optional encryption layer (zip AES, 7z/rar AES,
 * .hce seal, gpg). Output is always staged in a private directory and renamed
 * into place only when complete.
 */
#include "internal.h"

#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <langinfo.h>
#include <locale.h>
#include <strings.h>
#include <unistd.h>

#define MAX_SKIP 8

typedef struct {
    helc_options *o;
    helc_stats *st;
    uint64_t total, done, last_ms;
    int reported;
    dev_t skip_dev[MAX_SKIP];
    ino_t skip_ino[MAX_SKIP];
    int nskip;
    helc_excl *ex;
    char **xl;            /* topmost excluded paths, per current input, relative to the input's parent */
    int nxl;
} wctx;

static int is_skipped(const wctx *c, dev_t d, ino_t i)
{
    for (int k = 0; k < c->nskip; k++)
        if (c->skip_dev[k] == d && c->skip_ino[k] == i) return 1;
    return 0;
}
static void add_skip(wctx *c, const char *path)
{
    struct stat s;
    if (c->nskip < MAX_SKIP && lstat(path, &s) == 0) {
        c->skip_dev[c->nskip] = s.st_dev;
        c->skip_ino[c->nskip++] = s.st_ino;
    }
}

static int report(wctx *c, const char *cur)
{
    if (!c->o->progress) return 0;
    uint64_t now = helc_now_ms();
    if (c->reported && now - c->last_ms < 80) return 0;
    c->reported = 1;
    c->last_ms = now;
    helc_progress p = { c->done, c->total, cur };
    return c->o->progress(&p, c->o->user);
}

/* ------------------------------------------------------------------ */
/* scanning (sizes for progress, counts for tool-made archives)        */
/* ------------------------------------------------------------------ */
static __thread uint64_t sc_files, sc_dirs, sc_links, sc_bytes;
static int scan_cb(const char *p, const struct stat *sb, int flag, struct FTW *f)
{
    (void)p; (void)f;
    if (S_ISREG(sb->st_mode)) { sc_files++; sc_bytes += (uint64_t)sb->st_size; }
    else if (S_ISDIR(sb->st_mode)) sc_dirs++;
    else if (S_ISLNK(sb->st_mode)) sc_links++;
    (void)flag;
    return 0;
}
static int scan_x(void *u, const char *fs, const char *arc, const struct stat *sb, int excluded)
{
    (void)u; (void)fs; (void)arc;
    if (excluded) return 0;
    if (S_ISREG(sb->st_mode)) { sc_files++; sc_bytes += (uint64_t)sb->st_size; }
    else if (S_ISDIR(sb->st_mode)) sc_dirs++;
    else if (S_ISLNK(sb->st_mode)) sc_links++;
    return 0;
}
static void scan(const char *path, const char *top, helc_excl *ex, helc_stats *st, uint64_t *bytes)
{
    sc_files = sc_dirs = sc_links = sc_bytes = 0;
    if (ex) helc_excl_walk(ex, path, top, scan_x, NULL);
    else nftw(path, scan_cb, 32, FTW_PHYS);
    st->files += sc_files;
    st->dirs += sc_dirs;
    st->symlinks += sc_links;
    *bytes += sc_bytes;
}

/* ------------------------------------------------------------------ */
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static helc_status la_error(helc_options *o, struct archive *a, const char *what, const char *path)
{
    const char *m = archive_error_string(a);
    if (path) fail(o, HELC_ERR_IO, "%s: %s%s%s", what, path, m ? ": " : "", m ? m : "");
    else fail(o, HELC_ERR_IO, "%s%s%s", what, m ? ": " : "", m ? m : "");
    return HELC_ERR_IO;
}

static int add_filter(struct archive *w, const char *name)
{
    if (!strcmp(name, "gzip")) return archive_write_add_filter_gzip(w);
    if (!strcmp(name, "bzip2")) return archive_write_add_filter_bzip2(w);
    if (!strcmp(name, "xz")) return archive_write_add_filter_xz(w);
    if (!strcmp(name, "lzma")) return archive_write_add_filter_lzma(w);
    if (!strcmp(name, "zstd")) return archive_write_add_filter_zstd(w);
    if (!strcmp(name, "lz4")) return archive_write_add_filter_lz4(w);
    if (!strcmp(name, "lzip")) return archive_write_add_filter_lzip(w);
    if (!strcmp(name, "lzop")) return archive_write_add_filter_lzop(w);
    if (!strcmp(name, "compress")) return archive_write_add_filter_compress(w);
    if (!strcmp(name, "lrzip")) return archive_write_add_filter_lrzip(w);
    return ARCHIVE_FATAL;
}

static int set_format(struct archive *w, const char *base)
{
    if (!strcmp(base, "tar")) return archive_write_set_format_pax_restricted(w);
    if (!strcmp(base, "zip")) return archive_write_set_format_zip(w);
    if (!strcmp(base, "7z")) return archive_write_set_format_7zip(w);
    if (!strcmp(base, "cpio")) return archive_write_set_format_cpio_newc(w);
    if (!strcmp(base, "xar")) return archive_write_set_format_xar(w);
    if (!strcmp(base, "iso")) return archive_write_set_format_iso9660(w);
    if (!strcmp(base, "shar")) return archive_write_set_format_shar_dump(w);
    if (!strcmp(base, "ar")) return archive_write_set_format_ar_svr4(w);
    if (!strcmp(base, "raw")) return archive_write_set_format_raw(w);
    return ARCHIVE_FATAL;
}

static void set_level(struct archive *w, const char *filter, int level, int threads)
{
    char buf[16];
    if (level > 0) {
        int lv = !strcmp(filter, "zstd") ? clampi(level, 1, 22) : clampi(level, 1, 9);
        snprintf(buf, sizeof buf, "%d", lv);
        archive_write_set_filter_option(w, NULL, "compression-level", buf);
    }
    if (!strcmp(filter, "zstd") || !strcmp(filter, "xz")) {
        snprintf(buf, sizeof buf, "%d", threads);
        archive_write_set_filter_option(w, NULL, "threads", buf);
    }
}

/* Writes every input into one libarchive archive at `stage`. */
static helc_status la_write(const fmt_t *f, const char *const *inputs, const char *const *tops, int n,
                            const char *stage, unsigned enc, wctx *c)
{
    helc_options *o = c->o;
    helc_status rc = HELC_OK;
    struct archive *w = archive_write_new();
    struct archive *disk = archive_read_disk_new();
    struct archive_entry *entry = NULL;
    int fd = -1;
    if (!w || !disk) { rc = HELC_ERR_NOMEM; goto out; }

    if (set_format(w, f->base) < ARCHIVE_WARN) {
        rc = fail(o, HELC_ERR_UNSUPPORTED, "this build of libarchive cannot write %s archives", f->pub.name);
        goto out;
    }
    int threads = o->threads > 0 ? o->threads : helc_default_threads();
    if (f->filter) {
        int r = add_filter(w, f->filter);
        if (r < ARCHIVE_WARN) {
            rc = fail(o, HELC_ERR_UNSUPPORTED, "this build of libarchive cannot write %s compression", f->filter);
            goto out;
        }
        set_level(w, f->filter, o->level, threads);
    }
    char buf[64];
    if (!strcmp(f->base, "zip")) {
        const char *comp = o->algo == HELC_ALGO_STORE ? "store" : "deflate";
        snprintf(buf, sizeof buf, "zip:compression=%s", comp);
        archive_write_set_options(w, buf);
        if (o->level > 0 && o->algo != HELC_ALGO_STORE) {
            snprintf(buf, sizeof buf, "zip:compression-level=%d", clampi(o->level, 1, 9));
            archive_write_set_options(w, buf);
        }
        archive_write_set_options(w, "zip:hdrcharset=UTF-8");
        if (enc) {
            const char *m = enc == HELC_ENC_ZIPCRYPT ? "zipcrypt" : enc == HELC_ENC_AES128 ? "aes128" : "aes256";
            snprintf(buf, sizeof buf, "zip:encryption=%s", m);
            if (archive_write_set_options(w, buf) < ARCHIVE_WARN) {
                rc = fail(o, HELC_ERR_UNSUPPORTED, "this libarchive was built without zip encryption support");
                goto out;
            }
            archive_write_set_passphrase(w, o->password);
        }
    } else if (!strcmp(f->base, "7z")) {
        const char *comp = "lzma2";
        switch (o->algo) {
        case HELC_ALGO_STORE: comp = "copy"; break;
        case HELC_ALGO_DEFLATE: comp = "deflate"; break;
        case HELC_ALGO_BZIP2: comp = "bzip2"; break;
        case HELC_ALGO_LZMA: comp = "lzma1"; break;
        case HELC_ALGO_PPMD: comp = "ppmd"; break;
        default: break;
        }
        snprintf(buf, sizeof buf, "7zip:compression=%s", comp);
        archive_write_set_options(w, buf);
        if (o->level > 0 && o->algo != HELC_ALGO_STORE) {
            snprintf(buf, sizeof buf, "7zip:compression-level=%d", clampi(o->level, 1, 9));
            archive_write_set_options(w, buf);
        }
    } else if (!strcmp(f->base, "tar")) {
        archive_write_set_options(w, "pax:hdrcharset=UTF-8");
        archive_write_set_bytes_in_last_block(w, 1);
    } else if (!strcmp(f->base, "cpio") || !strcmp(f->base, "shar")) {
        archive_write_set_bytes_in_last_block(w, 1);
    }

    fd = open(stage, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot create", stage); goto out; }
    add_skip(c, stage);
    if (archive_write_open_fd(w, fd) != ARCHIVE_OK) { rc = la_error(o, w, "cannot start archive", NULL); goto out; }

    archive_read_disk_set_behavior(disk, ARCHIVE_READDISK_NO_ACL | ARCHIVE_READDISK_NO_XATTR | ARCHIVE_READDISK_NO_FFLAGS);
    archive_read_disk_set_standard_lookup(disk);
    archive_read_disk_set_symlink_physical(disk);
    int raw = !strcmp(f->base, "raw"), nentries = 0;

    for (int i = 0; i < n; i++) {
        char in[PATH_MAX];
        size_t il = strlen(inputs[i]);
        if (il == 0 || il >= sizeof in) { rc = fail(o, HELC_ERR_INVALID_ARG, "bad input path"); goto out; }
        memcpy(in, inputs[i], il + 1);
        while (il > 1 && in[il - 1] == '/') in[--il] = 0;
        if (archive_read_disk_open(disk, in) != ARCHIVE_OK) { rc = la_error(o, disk, "cannot read", in); goto out; }
        const char *top = tops[i];

        for (;;) {
            entry = archive_entry_new();
            int r = archive_read_next_header2(disk, entry);
            if (r == ARCHIVE_EOF) { archive_entry_free(entry); entry = NULL; break; }
            if (r < ARCHIVE_WARN) { rc = la_error(o, disk, "cannot read", in); goto out; }

            const char *p = archive_entry_pathname(entry);
            if (!p) { rc = HELC_ERR_CORRUPT; goto out; }
            mode_t ft = archive_entry_filetype(entry);

            if (archive_entry_dev_is_set(entry) && archive_entry_ino_is_set(entry) &&
                is_skipped(c, (dev_t)archive_entry_dev(entry), (ino_t)archive_entry_ino(entry))) {
                archive_entry_free(entry); entry = NULL;     /* the output itself: skip, do not descend */
                continue;
            }
            /* rewrite "<input>/x" as "<top>/x" */
            size_t pl = strlen(p);
            if (!(pl >= il && !strncmp(p, in, il) && (p[il] == 0 || p[il] == '/'))) { rc = fail(o, HELC_ERR_CORRUPT, "unexpected path %.200s", p); goto out; }
            char *np = NULL;
            if (asprintf(&np, "%s%s", top, p + il) < 0) { rc = HELC_ERR_NOMEM; goto out; }
            archive_entry_copy_pathname(entry, np);
            free(np);
            archive_entry_set_hardlink(entry, NULL);
            if (c->ex && pl > il) {
                if (helc_excl_match(c->ex, archive_entry_pathname(entry), ft == AE_IFDIR)) {
                    archive_entry_free(entry); entry = NULL;      /* excluded: not stored, folders not entered */
                    continue;
                }
            }
            if (c->ex && c->o->gitignore && ft == AE_IFDIR) {
                char *gi = NULL;
                if (asprintf(&gi, "%s/.gitignore", p) >= 0) { helc_excl_load(c->ex, gi, archive_entry_pathname(entry)); free(gi); }
            }

            if (ft == AE_IFDIR) {
                if (archive_read_disk_can_descend(disk)) archive_read_disk_descend(disk);
                if (raw || !strcmp(f->base, "ar")) { rc = fail(o, HELC_ERR_INVALID_ARG, "%s cannot hold folders: use a tar format", f->pub.name); goto out; }
            } else if (ft != AE_IFREG && ft != AE_IFLNK) {
                c->st->skipped++;
                archive_entry_free(entry); entry = NULL;
                continue;
            }
            if (raw && (ft != AE_IFREG || ++nentries > 1)) {
                rc = fail(o, HELC_ERR_INVALID_ARG, "%s holds exactly one regular file: use a tar format for several files or folders", f->pub.name);
                goto out;
            }
            if (!strcmp(f->base, "ar") && (ft != AE_IFREG || strchr(archive_entry_pathname(entry), '/'))) {
                rc = fail(o, HELC_ERR_INVALID_ARG, "ar holds plain files only: use a tar format");
                goto out;
            }
            if (!strcmp(f->base, "7z") && ft == AE_IFLNK) { /* libarchive 7z writer stores links as files with the link text */ }

            r = archive_write_header(w, entry);
            if (r < ARCHIVE_WARN) { rc = la_error(o, w, "cannot add", archive_entry_pathname(entry)); goto out; }

            if (ft == AE_IFREG) {
                c->st->files++;
                const void *b; size_t len; la_int64_t off;
                for (;;) {
                    r = archive_read_data_block(disk, &b, &len, &off);
                    if (r == ARCHIVE_EOF) break;
                    if (r < ARCHIVE_WARN) { rc = la_error(o, disk, "cannot read", p); goto out; }
                    if (archive_write_data(w, b, len) < 0) { rc = la_error(o, w, "write error", NULL); goto out; }
                    c->done += len;
                    c->st->raw_bytes += len;
                    if (report(c, archive_entry_pathname(entry))) { rc = HELC_ERR_CANCELLED; goto out; }
                }
            } else if (ft == AE_IFDIR) c->st->dirs++;
            else c->st->symlinks++;
            if (report(c, archive_entry_pathname(entry))) { rc = HELC_ERR_CANCELLED; goto out; }
            archive_entry_free(entry);
            entry = NULL;
        }
        archive_read_close(disk);
    }
    if (archive_write_close(w) != ARCHIVE_OK) { rc = la_error(o, w, "cannot finish archive", NULL); goto out; }
    if (fsync(fd) != 0) rc = fail_errno(o, HELC_ERR_IO, "write error", stage);
out:
    if (entry) archive_entry_free(entry);
    if (disk) archive_read_free(disk);
    if (w) archive_write_free(w);
    if (fd >= 0) close(fd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* external-program formats                                            */
/* ------------------------------------------------------------------ */
static void split_parent(const char *in, char *parent, size_t pc, char *base, size_t bc)
{
    char rp[PATH_MAX];
    const char *p = realpath(in, rp) ? rp : in;
    /* symlinks as inputs: keep the link's own name, resolve only its directory */
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", in);
    size_t l = strlen(tmp);
    while (l > 1 && tmp[l - 1] == '/') tmp[--l] = 0;
    char *sl = strrchr(tmp, '/');
    if (sl && strcmp(sl + 1, ".") && strcmp(sl + 1, "..") && sl[1]) {
        snprintf(base, bc, "%s", sl + 1);
        *sl = 0;
        char dirrp[PATH_MAX];
        if (realpath(sl == tmp ? "/" : tmp, dirrp)) snprintf(parent, pc, "%s", dirrp);
        else snprintf(parent, pc, "%s", tmp);
    } else if (!sl && strcmp(tmp, ".") && strcmp(tmp, "..")) {
        snprintf(base, bc, "%s", tmp);
        if (!getcwd(parent, pc)) snprintf(parent, pc, ".");
    } else {
        const char *b = strrchr(p, '/');
        snprintf(base, bc, "%s", b ? b + 1 : p);
        snprintf(parent, pc, "%.*s", (int)(b ? (b == p ? 1 : b - p) : 0), p);
    }
}

static helc_status run_checked(const char *const *argv, const char *cwd, const char *stdin_data,
                               helc_options *o, const char *label, int ok_max)
{
    char err[2048], ll[512];
    int code;
    helc_status rc = tool_run(argv, cwd, stdin_data, o, label, err, sizeof err, &code);
    if (rc != HELC_OK) return rc;
    if (code > ok_max) {
        size_t n = strlen(err);
        while (n && (err[n - 1] == '\n' || err[n - 1] == '\r')) err[--n] = 0;
        char *s = strrchr(err, '\n');
        snprintf(ll, sizeof ll, "%.500s", s ? s + 1 : err);
        return fail(o, HELC_ERR_IO, "%s failed (exit %d): %s", label, code, ll);
    }
    return HELC_OK;
}

/* 7z with AES-256 and encrypted names. Input names are added one by one from their own directory. */

/* exclusions for the external programs: the topmost excluded paths of one input,
 * written relative to its parent folder (the program's working directory) */
typedef struct { wctx *c; const char *in; size_t il; const char *base; } xcol;
static int xcol_cb(void *u, const char *fs, const char *arc, const struct stat *st, int excluded)
{
    (void)arc; (void)st;
    xcol *x = u;
    if (!excluded) return 0;
    const char *suf = fs + x->il;
    while (*suf == '/') suf++;
    char *e = NULL;
    if (asprintf(&e, "%s/%s", x->base, suf) < 0) return -1;
    char **nl = realloc(x->c->xl, (size_t)(x->c->nxl + 1) * sizeof *nl);
    if (!nl) { free(e); return -1; }
    x->c->xl = nl;
    nl[x->c->nxl++] = e;
    return 0;
}
static void xl_clear(wctx *c)
{
    for (int i = 0; i < c->nxl; i++) free(c->xl[i]);
    free(c->xl);
    c->xl = NULL;
    c->nxl = 0;
}
static void xl_collect(wctx *c, const char *input, const char *base, const char *top)
{
    xl_clear(c);
    if (!c->ex) return;
    size_t il = strlen(input);
    while (il > 1 && input[il - 1] == '/') il--;
    xcol x = { c, input, il, base };
    helc_excl_walk(c->ex, input, top, xcol_cb, &x);
}

static helc_status tool_7z(const char *const *inputs, const char *const *tops, int n, const char *stage, wctx *c, int encrypted)
{
    helc_options *o = c->o;
    const char *names[] = { "7zz", "7z", "7za", NULL };
    char *tool = tool_find(names);
    if (!tool) return fail(o, HELC_ERR_UNSUPPORTED, "password-protected 7z needs the 7z program (p7zip / 7zip)");
    const char *comp = "lzma2";
    switch (o->algo) {
    case HELC_ALGO_STORE: comp = "copy"; break;
    case HELC_ALGO_DEFLATE: comp = "deflate"; break;
    case HELC_ALGO_BZIP2: comp = "bzip2"; break;
    case HELC_ALGO_LZMA: comp = "lzma"; break;
    case HELC_ALGO_PPMD: comp = "ppmd"; break;
    default: break;
    }
    char m0[32], mx[16], pwl[2200];
    snprintf(m0, sizeof m0, "-m0=%s", comp);
    snprintf(mx, sizeof mx, "-mx=%d", o->level > 0 ? clampi(o->level, 1, 9) : 5);
    if (encrypted) snprintf(pwl, sizeof pwl, "%s\n%s\n", o->password, o->password);
    else pwl[0] = 0;
    char mt[16] = "-mmt=on";
    if (o->threads > 0) snprintf(mt, sizeof mt, "-mmt=%d", clampi(o->threads, 1, 64));
    helc_status rc = HELC_OK;
    for (int i = 0; i < n && rc == HELC_OK; i++) {
        char parent[PATH_MAX], base[PATH_MAX];
        split_parent(inputs[i], parent, sizeof parent, base, sizeof base);
        (void)tops;
        xl_collect(c, inputs[i], base, tops[i]);
        const char **argv = calloc((size_t)c->nxl + 24, sizeof *argv), **argv2 = calloc((size_t)c->nxl + 24, sizeof *argv2);
        char **xs = calloc((size_t)c->nxl + 1, sizeof *xs);
        if (!argv || !argv2 || !xs) { free(argv); free(argv2); free(xs); rc = HELC_ERR_NOMEM; break; }
        int k = 0, k2 = 0;
        argv[k++] = tool; argv[k++] = "a"; argv[k++] = "-t7z"; argv[k++] = "-bd"; argv[k++] = "-bb1"; argv[k++] = "-y";
        if (encrypted) { argv[k++] = "-p"; argv[k++] = "-mhe=on"; }
        for (int q = 0; q < k; q++) argv2[k2++] = argv[q];
        argv[k++] = "-snl";
        for (int q = 0; q < c->nxl; q++) {
            if (asprintf(&xs[q], "-x!%s", c->xl[q]) < 0) xs[q] = NULL;
            else { argv[k++] = xs[q]; }
        }
        argv[k++] = m0; argv[k++] = mx; argv[k++] = mt; argv[k++] = stage; argv[k++] = "--"; argv[k++] = base; argv[k] = NULL;
        for (int q = 0; q < c->nxl; q++) if (xs[q]) argv2[k2++] = xs[q];
        argv2[k2++] = m0; argv2[k2++] = mx; argv2[k2++] = mt; argv2[k2++] = stage; argv2[k2++] = "--"; argv2[k2++] = base; argv2[k2] = NULL;
        char err[1024];
        int code;
        rc = tool_run(argv, parent, encrypted ? pwl : NULL, o, "7z", err, sizeof err, &code);
        if (rc == HELC_OK && code > 1 && strstr(err, "nsupported switch")) {      /* very old p7zip: no -snl */
            rc = run_checked(argv2, parent, encrypted ? pwl : NULL, o, "7z", 1);
        } else if (rc == HELC_OK && code > 1) {
            rc = fail(o, HELC_ERR_IO, "7z failed (exit %d)", code);
        }
        for (int q = 0; q < c->nxl; q++) free(xs[q]);
        free(xs); free(argv); free(argv2);
    }
    xl_clear(c);
    sodium_memzero(pwl, sizeof pwl);
    free(tool);
    return rc;
}

static helc_status tool_rar(const char *const *inputs, int n, const char *stage, int encrypted, wctx *c)
{
    helc_options *o = c->o;
    const char *names[] = { "rar", NULL };
    char *tool = tool_find(names);
    if (!tool) return fail(o, HELC_ERR_UNSUPPORTED, "rar format needs the rar program (non-free)");
    char ml[8], pwl[2200];
    snprintf(ml, sizeof ml, "-m%d", o->algo == HELC_ALGO_STORE ? 0 : o->level > 0 ? clampi((o->level + 1) / 2, 1, 5) : 3);
    if (encrypted) snprintf(pwl, sizeof pwl, "%s\n%s\n", o->password, o->password);
    helc_status rc = HELC_OK;
    for (int i = 0; i < n && rc == HELC_OK; i++) {
        char parent[PATH_MAX], base[PATH_MAX];
        split_parent(inputs[i], parent, sizeof parent, base, sizeof base);
        xl_collect(c, inputs[i], base, base);
        const char **av = calloc((size_t)c->nxl + 20, sizeof *av);
        char **xs = calloc((size_t)c->nxl + 1, sizeof *xs);
        if (!av || !xs) { free(av); free(xs); rc = HELC_ERR_NOMEM; break; }
        int k = 0;
        av[k++] = tool; av[k++] = "a"; av[k++] = "-idc"; av[k++] = "-idd"; av[k++] = "-idp"; av[k++] = "-y";
        av[k++] = "-ma5"; av[k++] = "-r"; av[k++] = "-ol";
        if (encrypted) av[k++] = "-hp";
        av[k++] = ml;
        for (int q = 0; q < c->nxl; q++)
            if (asprintf(&xs[q], "-x%s", c->xl[q]) >= 0) av[k++] = xs[q];
        av[k++] = stage; av[k++] = "--"; av[k++] = base; av[k] = NULL;
        rc = run_checked(av, parent, encrypted ? pwl : NULL, o, "rar", 1);
        for (int q = 0; q < c->nxl; q++) free(xs[q]);
        free(xs); free(av);
    }
    if (encrypted) sodium_memzero(pwl, sizeof pwl);
    xl_clear(c);
    free(tool);
    return rc;
}

static helc_status tool_sqfs(const char *const *inputs, int n, const char *stage, wctx *c)
{
    helc_options *o = c->o;
    const char *names[] = { "mksquashfs", NULL };
    char *tool = tool_find(names);
    if (!tool) return fail(o, HELC_ERR_UNSUPPORTED, "squashfs needs the mksquashfs program (squashfs-tools)");
    const char *comp = "zstd";
    switch (o->algo) {
    case HELC_ALGO_XZ: comp = "xz"; break;
    case HELC_ALGO_DEFLATE: comp = "gzip"; break;
    default: break;
    }
    /* exclusions: absolute paths are unambiguous with several sources */
    char **xs = NULL;
    int nxs = 0;
    for (int i = 0; i < n && c->ex; i++) {
        char parent[PATH_MAX], base[PATH_MAX], rp[PATH_MAX];
        split_parent(inputs[i], parent, sizeof parent, base, sizeof base);
        xl_collect(c, inputs[i], base, base);
        if (!c->nxl) continue;
        if (!realpath(parent, rp)) continue;
        char **nx = realloc(xs, (size_t)(nxs + c->nxl) * sizeof *xs);
        if (!nx) break;
        xs = nx;
        for (int q = 0; q < c->nxl; q++)
            if (asprintf(&xs[nxs], "%s/%s", rp, c->xl[q]) >= 0) nxs++;
    }
    xl_clear(c);
    const char **argv = calloc((size_t)n + 16 + 2 * (size_t)nxs, sizeof *argv);
    if (!argv) { free(tool); return HELC_ERR_NOMEM; }
    int k = 0;
    argv[k++] = tool;
    for (int i = 0; i < n; i++) argv[k++] = inputs[i];
    argv[k++] = stage;
    argv[k++] = "-noappend"; argv[k++] = "-no-progress"; argv[k++] = "-quiet";
    argv[k++] = "-keep-as-directory";
    for (int q = 0; q < nxs; q++) { argv[k++] = "-e"; argv[k++] = xs[q]; }
    if (o->algo == HELC_ALGO_STORE) { argv[k++] = "-noI"; argv[k++] = "-noD"; argv[k++] = "-noF"; argv[k++] = "-noX"; }
    else { argv[k++] = "-comp"; argv[k++] = comp; }
    argv[k] = NULL;
    helc_status rc = run_checked(argv, NULL, NULL, o, "mksquashfs", 0);
    for (int q = 0; q < nxs; q++) free(xs[q]);
    free(xs);
    free(argv);
    free(tool);
    return rc;
}

/* brotli / lrzip: compress a finished file with the external program (more robust than
 * libarchive's pipe-based filter for these) */
static helc_status tool_brotli(const char *prog, const char *in, const char *out, wctx *c)
{
    helc_options *o = c->o;
    if (!strcmp(prog, "brotli") && brotli_native()) return brotli_compress_file(in, out, o->level, o);
    const char *names[] = { prog, NULL };
    char *tool = tool_find(names);
    if (!tool) return fail(o, HELC_ERR_UNSUPPORTED, "this format needs the %s program", prog);
    if (!strcmp(prog, "lrzip")) {
        char lv[8];
        snprintf(lv, sizeof lv, "-L%d", o->level > 0 ? clampi(o->level, 1, 9) : 7);
        char dash[PATH_MAX + 3];
        if (in[0] == '-') { snprintf(dash, sizeof dash, "./%s", in); in = dash; }
        const char *argv[] = { tool, "-q", "-f", lv, "-o", out, in, NULL };
        helc_status rc = run_checked(argv, NULL, NULL, o, "lrzip", 0);
        free(tool);
        return rc;
    }
    char q[16];
    snprintf(q, sizeof q, "--quality=%d", o->level > 0 ? clampi(o->level, 0, 11) : 6);
    char dashfix[PATH_MAX + 3];
    if (in[0] == '-') { snprintf(dashfix, sizeof dashfix, "./%s", in); in = dashfix; }
    const char *argv[] = { tool, "-f", q, "-o", out, in, NULL };
    helc_status rc = run_checked(argv, NULL, NULL, o, "brotli", 0);
    free(tool);
    return rc;
}

/* ------------------------------------------------------------------ */
static helc_status arcname_of2(const char *in, char *out, size_t cap, helc_options *o)
{
    char tmp[PATH_MAX];
    size_t n = strlen(in);
    if (n == 0 || n >= sizeof tmp) return fail(o, HELC_ERR_INVALID_ARG, "bad input path");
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
        snprintf(out, cap, "%s", b2);
        return HELC_OK;
    }
    snprintf(out, cap, "%s", base);
    return HELC_OK;
}

static int algo_allowed(const fmt_t *f, helc_algo a)
{
    if (a == HELC_ALGO_AUTO) return 1;
    if (f->pub.fixed_codec) return 0;
    const char *n = f->pub.name;
    if (!strcmp(n, "zip")) return a == HELC_ALGO_DEFLATE || a == HELC_ALGO_STORE;
    if (!strcmp(n, "7z")) return a != HELC_ALGO_ZSTD;
    if (!strcmp(n, "rar")) return a == HELC_ALGO_STORE;
    if (!strcmp(n, "squashfs")) return a == HELC_ALGO_ZSTD || a == HELC_ALGO_XZ || a == HELC_ALGO_DEFLATE || a == HELC_ALGO_STORE;
    return 0;
}

helc_status writer_create(const fmt_t *f, const char *const *inputs, int n, const char *output,
                          helc_options *o, helc_stats *st)
{
    helc_status rc = HELC_OK;
    /* libarchive converts names through the locale: make sure non-ASCII (Arabic...) names survive in "C" */
    helc_utf8_locale();
    if (!f->pub.available)
        return fail(o, HELC_ERR_UNSUPPORTED, "format %s needs the '%s' program, which is not installed", f->pub.name, f->prog ? f->prog : "?");
    if (!algo_allowed(f, o->algo))
        return fail(o, HELC_ERR_INVALID_ARG, f->pub.fixed_codec
                    ? "format %s has its own compression: -a does not apply (use -l for the level)"
                    : "algorithm %s is not available for format %s", helc_algo_name(o->algo), f->pub.name);
    if (o->password && !*o->password) return fail(o, HELC_ERR_INVALID_ARG, "empty password");
    unsigned enc = 0;
    if (helc_encryption_resolve(f, o->encryption, o->password != NULL, &enc) != 0)
        return fail(o, HELC_ERR_INVALID_ARG, o->password
                    ? "encryption method '%s' cannot be used with format %s"
                    : "encryption method '%s' needs a password", o->encryption ? o->encryption : "auto", f->pub.name);
    if (enc == HELC_ENC_GPG && !tool_exists("gpg")) return fail(o, HELC_ERR_UNSUPPORTED, "gpg is not installed");
    int direct = enc == HELC_ENC_ZIPCRYPT || enc == HELC_ENC_AES128 ||
                 (enc == HELC_ENC_AES256 && !strcmp(f->pub.name, "zip"));     /* handled by the format itself */
    int tool_enc = enc == HELC_ENC_AES256 && !direct;                         /* 7z / rar through their programs */

    char **tops = calloc((size_t)n, sizeof *tops);
    if (!tops) return HELC_ERR_NOMEM;
    char *dir = NULL, *s1 = NULL, *s2 = NULL;
    wctx c;
    memset(&c, 0, sizeof c);
    c.o = o;
    c.st = st;
    c.ex = helc_excl_from_options(o);
    if (!c.ex && (o->n_exclude || o->n_exclude_from || o->exclude_vcs || o->gitignore)) { rc = o->detail[0] ? HELC_ERR_IO : HELC_ERR_NOMEM; goto done; }

    for (int i = 0; i < n && rc == HELC_OK; i++) {
        struct stat sb;
        if (lstat(inputs[i], &sb) != 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot access", inputs[i]); break; }
        char nm[PATH_MAX];
        rc = arcname_of2(inputs[i], nm, sizeof nm, o);
        if (rc != HELC_OK) break;
        for (int j = 0; j < i; j++)
            if (!strcmp(tops[j], nm)) { rc = fail(o, HELC_ERR_INVALID_ARG, "two inputs share the name '%s'", nm); break; }
        if (rc == HELC_OK && !(tops[i] = strdup(nm))) rc = HELC_ERR_NOMEM;
    }
    if (rc != HELC_OK) goto done;

    struct stat ost;
    if (lstat(output, &ost) == 0) {
        if (!o->overwrite) { rc = fail(o, HELC_ERR_EXISTS, "%s already exists", output); goto done; }
        if (S_ISREG(ost.st_mode) && c.nskip < MAX_SKIP) { c.skip_dev[c.nskip] = ost.st_dev; c.skip_ino[c.nskip++] = ost.st_ino; }
    }

    /* private staging directory next to the destination */
    const char *slash = strrchr(output, '/');
    char parent[PATH_MAX];
    if (slash) {
        size_t dl = (size_t)(slash - output);
        if (dl == 0) dl = 1;
        if (dl >= sizeof parent) { rc = fail(o, HELC_ERR_INVALID_ARG, "output path too long"); goto done; }
        memcpy(parent, output, dl);
        parent[dl] = 0;
    } else strcpy(parent, ".");
    if (asprintf(&dir, "%s/.helc-stage-XXXXXX", parent) < 0) { dir = NULL; rc = HELC_ERR_NOMEM; goto done; }
    if (!mkdtemp(dir)) { rc = fail_errno(o, HELC_ERR_IO, "cannot create output", output); free(dir); dir = NULL; goto done; }
    add_skip(&c, dir);
    {
        char absd[PATH_MAX];
        const char *base = realpath(dir, absd) ? absd : dir;
        if (asprintf(&s1, "%s/a.tmp", base) < 0 || asprintf(&s2, "%s/b.tmp", base) < 0) { rc = HELC_ERR_NOMEM; goto cleanup; }
    }

    for (int i = 0; i < n; i++) scan(inputs[i], tops[i], c.ex, st, &c.total);
    st->raw_bytes = 0;                      /* LA writer recounts as it reads */
    uint64_t pre_files = st->files, pre_dirs = st->dirs, pre_links = st->symlinks, pre_bytes = c.total;

    const char *cur = s1;
    int tool_made = 0;
    if (!strcmp(f->pub.name, "7z") && (tool_enc || tool_exists("7z"))) {
        /* libarchive cannot encrypt 7z and writes it single-threaded: use the 7z program when present */
        rc = tool_7z(inputs, (const char *const *)tops, n, s1, &c, tool_enc);
        tool_made = 1;
    } else switch (f->impl) {
    case IMPL_LA:
    case IMPL_TARBR:
    case IMPL_RAW: {
        st->files = st->dirs = st->symlinks = 0;
        if (f->impl == IMPL_TARBR) {
            fmt_t tmpf = *f;
            tmpf.base = "tar"; tmpf.filter = NULL;
            rc = la_write(&tmpf, inputs, (const char *const *)tops, n, s1, 0, &c);
            if (rc == HELC_OK) { rc = tool_brotli(f->prog, s1, s2, &c); unlink(s1); cur = s2; }
        } else {
            rc = la_write(f, inputs, (const char *const *)tops, n, s1, direct ? enc : 0, &c);
        }
        break;
    }
    case IMPL_BR:
        if (n != 1) { rc = fail(o, HELC_ERR_INVALID_ARG, "%s holds exactly one file: use a tar format for several", f->pub.name); break; }
        { struct stat sb; if (stat(inputs[0], &sb) != 0 || !S_ISREG(sb.st_mode)) { rc = fail(o, HELC_ERR_INVALID_ARG, "%s holds exactly one regular file: use a tar format for folders", f->pub.name); break; } }
        rc = tool_brotli(f->prog, inputs[0], s1, &c);
        tool_made = 1;
        break;
    case IMPL_RAR:
        rc = tool_rar(inputs, n, s1, tool_enc, &c);
        tool_made = 1;
        break;
    case IMPL_SQFS:
        rc = tool_sqfs(inputs, n, s1, &c);
        tool_made = 1;
        break;
    default:
        rc = HELC_ERR_INVALID_ARG;
    }
    (void)pre_bytes;
    if (tool_made && rc == HELC_OK) {
        st->files = pre_files; st->dirs = pre_dirs; st->symlinks = pre_links; st->raw_bytes = c.total;
    }
    if (rc != HELC_OK) goto cleanup;

    /* encryption wrappers: seal / gpg */
    if (enc == HELC_ENC_SEAL || enc == HELC_ENC_GPG) {
        const char *next = cur == s1 ? s2 : s1;
        if (enc == HELC_ENC_SEAL) rc = seal_encrypt(cur, next, o->password, o->kdf, o);
        else rc = gpg_encrypt(cur, next, o->password, o);
        if (rc != HELC_OK) goto cleanup;
        unlink(cur);
        cur = next;
    }

    struct stat fs;
    if (stat(cur, &fs) == 0) st->archive_bytes = (uint64_t)fs.st_size;
    mode_t um = umask(0);
    umask(um);
    chmod(cur, 0666 & ~um);
    if (rename(cur, output) != 0) rc = fail_errno(o, HELC_ERR_IO, "cannot finalize", output);

cleanup:
    unlink(s1);
    unlink(s2);
    rmdir(dir);
done:
    helc_excl_free(c.ex);
    free(dir); free(s1); free(s2);
    for (int i = 0; i < n; i++) free(tops[i]);
    free(tops);
    return rc;
}
