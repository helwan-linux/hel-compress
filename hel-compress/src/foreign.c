/*
 * foreign.c - read zip / tar(.gz/.bz2/.xz/.zst) / 7z / rar / iso / cpio ...
 * through libarchive. Entries are written through fsx, so foreign archives get
 * exactly the same path-traversal and symlink protection as native ones.
 */
#include "internal.h"

#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

/* 1 if the file is wrapped in a compression filter (gzip, xz, zstd, ...): only then is it
 * safe to treat it as a single compressed file, otherwise every text file would "open". */
static int has_filter(const char *path)
{
    struct archive *a = archive_read_new();
    if (!a) return 0;
    archive_read_support_filter_all(a);
    archive_read_open_filename(a, path, 64 * 1024);     /* "no formats registered" is expected: only the filters matter */
    int ok = archive_filter_count(a) > 1;
    archive_read_free(a);
    return ok;
}

static struct archive *open_reader(const char *path, const char *password)
{
    struct archive *a = archive_read_new();
    if (!a) return NULL;
    if (has_filter(path)) archive_read_support_format_raw(a);
    /* Explicit list instead of support_format_all(): that also enables "mtree", whose
     * detector accepts any one-word text file (e.g. /etc/hostname) as an archive. */
    archive_read_support_format_tar(a);
    archive_read_support_format_zip(a);
    archive_read_support_format_7zip(a);
    archive_read_support_format_rar(a);
    archive_read_support_format_rar5(a);
    archive_read_support_format_iso9660(a);
    archive_read_support_format_cpio(a);
    archive_read_support_format_ar(a);
    archive_read_support_format_xar(a);
    archive_read_support_format_cab(a);
    archive_read_support_format_lha(a);
    archive_read_support_format_warc(a);
    archive_read_support_filter_all(a);
    if (password && *password) archive_read_add_passphrase(a, password);
    if (archive_read_open_filename(a, path, 64 * 1024) != ARCHIVE_OK) {
        archive_read_free(a);
        return NULL;
    }
    return a;
}

helc_status foreign_probe(const char *path)
{
    if (access(path, R_OK) != 0) return HELC_ERR_IO;
    struct stat pst;
    if (stat(path, &pst) == 0 && pst.st_size == 0) return HELC_ERR_FORMAT;
    struct archive *a = open_reader(path, NULL);
    if (!a) return HELC_ERR_FORMAT;
    struct archive_entry *e;
    int r = archive_read_next_header(a, &e);
    archive_read_free(a);
    return (r == ARCHIVE_OK || r == ARCHIVE_WARN || r == ARCHIVE_EOF) ? HELC_OK : HELC_ERR_FORMAT;
}

static helc_status map_error(struct archive *a, helc_options *o, helc_status dflt)
{
    const char *msg = archive_error_string(a);
    if (msg) {
        if (strstr(msg, "ncorrect passphrase")) return fail(o, HELC_ERR_BAD_PASSWORD, "%s", msg);
        if (strstr(msg, "assphrase required") || strstr(msg, "ncrypted"))
            return fail(o, HELC_ERR_PASSWORD_REQUIRED, "%s", msg);
        fail(o, dflt, "%s", msg);
    }
    return dflt;
}

helc_status foreign_run(foreign_mode mode, const char *path, const char *outdir,
                        helc_options *o, helc_list_cb cb, void *user, helc_stats *st)
{
    helc_utf8_locale();
    struct stat zst;
    if (stat(path, &zst) == 0 && zst.st_size == 0)
        return fail(o, HELC_ERR_FORMAT, "%s: file is empty", path);
    struct archive *a = open_reader(path, o->password);
    if (!a) {
        if (access(path, R_OK) != 0) return fail_errno(o, HELC_ERR_IO, "cannot open", path);
        return fail(o, HELC_ERR_FORMAT, "%s: not a recognised archive", path);
    }

    struct stat fst;
    uint64_t fsize = (stat(path, &fst) == 0) ? (uint64_t)fst.st_size : 0;
    st->archive_bytes = fsize;

    fsx *fs = NULL;
    dirlist_t dirs = { 0 };
    helc_status rc = HELC_OK;
    int fd = -1;
    namedec_t nd = { { 0 } };
    uint64_t last_report = 0;
    int reported = 0;

    if (mode == FOREIGN_EXTRACT) {
        int err = 0;
        fs = fsx_open(outdir, o->overwrite, &err);
        if (!fs) {
            errno = err;
            rc = fail_errno(o, HELC_ERR_IO, "cannot open output directory", outdir);
            goto out;
        }
    }

    for (;;) {
        struct archive_entry *e;
        int r = archive_read_next_header(a, &e);
        if (r == ARCHIVE_EOF) break;
        if (r < ARCHIVE_WARN) { rc = map_error(a, o, HELC_ERR_CORRUPT); goto out; }

        char decoded[2048];
        const char *p = archive_entry_pathname_utf8(e);
        if (!p || !helc_valid_utf8(p)) {
            const char *rawp = archive_entry_pathname(e);
            p = helc_decode_name(&nd, rawp ? rawp : p, o->charset, decoded, sizeof decoded);
        }
        char rawname[1024];
        if (archive_format(a) == ARCHIVE_FORMAT_RAW) {
            /* "report.txt.gz" -> "report.txt" */
            const char *b = strrchr(path, '/');
            b = b ? b + 1 : path;
            snprintf(rawname, sizeof rawname, "%s", b);
            char *dot = strrchr(rawname, '.');
            if (dot && dot != rawname) *dot = 0;
            else snprintf(rawname, sizeof rawname, "data");
            p = rawname;
        }
        if (!p || !*p) { rc = fail(o, HELC_ERR_CORRUPT, "entry without a name"); goto out; }
        if (!strcmp(p, ".") || !strcmp(p, "./")) continue;          /* root of an iso / cpio */
        mode_t ft = archive_entry_filetype(e);
        int64_t size = archive_entry_size_is_set(e) ? (int64_t)archive_entry_size(e) : 0;
        if (size < 0) size = 0;

        if (mode != FOREIGN_TEST && o->n_only > 0 && !helc_only_match(o, p)) {
            archive_read_data_skip(a);
            continue;
        }

        if (mode == FOREIGN_LIST) {
            helc_entry he;
            memset(&he, 0, sizeof he);
            he.path = p;
            he.kind = ft == AE_IFDIR ? HELC_ENTRY_DIR : ft == AE_IFLNK ? HELC_ENTRY_SYMLINK : HELC_ENTRY_FILE;
            he.mode = archive_entry_perm(e);
            he.mtime = archive_entry_mtime(e);
            he.size = (ft == AE_IFREG) ? (uint64_t)size : 0;
            he.link = ft == AE_IFLNK ? (archive_entry_symlink_utf8(e) ? archive_entry_symlink_utf8(e) : archive_entry_symlink(e)) : NULL;
            if (ft == AE_IFREG) { st->files++; st->raw_bytes += he.size; }
            else if (ft == AE_IFDIR) st->dirs++;
            else if (ft == AE_IFLNK) st->symlinks++;
            else { st->skipped++; continue; }
            if (cb(&he, user)) goto out;
            continue;
        }

        if (!helc_path_is_safe(p, strlen(p))) {
            rc = fail(o, HELC_ERR_UNSAFE_PATH, "refusing unsafe path in archive: %.200s", p);
            goto out;
        }

        int64_t mt = archive_entry_mtime(e);
        uint32_t mtn = (uint32_t)archive_entry_mtime_nsec(e);
        if (mtn >= 1000000000u) mtn = 0;
        uint32_t perm = archive_entry_perm(e);

        if (archive_entry_hardlink(e)) { st->skipped++; continue; }

        if (ft == AE_IFDIR) {
            if (fs) {
                if (fsx_mkdir(fs, p) != 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot create directory", p); goto out; }
                if (dirlist_add(&dirs, p, perm, mt, mtn) != 0) { rc = HELC_ERR_NOMEM; goto out; }
            }
            st->dirs++;
        } else if (ft == AE_IFLNK) {
            const char *target = archive_entry_symlink_utf8(e);
            if (!target) target = archive_entry_symlink(e);
            if (!target || !*target) { st->skipped++; continue; }
            if (fs) {
                int k = fsx_symlink(fs, p, target);
                if (k < 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot create symlink", p); goto out; }
                if (k == 1) { st->skipped++; continue; }
                fsx_set_symlink_time(fs, p, mt, mtn);
            }
            st->symlinks++;
        } else if (ft == AE_IFREG) {
            int skip = 0;
            if (fs) {
                int k = fsx_create(fs, p, &fd);
                if (k < 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot create file", p); goto out; }
                if (k == 1) { skip = 1; st->skipped++; fd = -1; }
            }
            const void *buf;
            size_t len;
            la_int64_t off;
            int64_t maxend = 0;
            for (;;) {
                r = archive_read_data_block(a, &buf, &len, &off);
                if (r == ARCHIVE_EOF) break;
                if (r < ARCHIVE_WARN) { rc = map_error(a, o, HELC_ERR_CORRUPT); goto out; }
                if (r == ARCHIVE_WARN) {
                    /* libarchive reports a failed checksum or a wrong size as a warning: when it
                     * happens while reading file data that is damage, not a nuisance */
                    const char *wm = archive_error_string(a);
                    rc = fail(o, HELC_ERR_CORRUPT, "%s: %s", archive_entry_pathname(e) ? archive_entry_pathname(e) : "entry", wm ? wm : "data is damaged");
                    goto out;
                }
                if (o->max_bytes && st->raw_bytes + len > o->max_bytes) {
                    rc = fail(o, HELC_ERR_LIMIT, "extracted size exceeds the configured limit");
                    goto out;
                }
                if (fd >= 0) {
                    const char *q = buf;
                    size_t left = len;
                    la_int64_t at = off;
                    while (left) {
                        ssize_t w = pwrite(fd, q, left, (off_t)at);
                        if (w < 0 && errno == EINTR) continue;
                        if (w < 0) { rc = fail_errno(o, HELC_ERR_IO, "write error", p); goto out; }
                        q += w; left -= (size_t)w; at += w;
                    }
                }
                st->raw_bytes += len;
                if ((int64_t)(off + (la_int64_t)len) > maxend) maxend = (int64_t)(off + (la_int64_t)len);
            }
            if (fd >= 0) {
                if (size > maxend && ftruncate(fd, (off_t)size) != 0) {
                    rc = fail_errno(o, HELC_ERR_IO, "write error", p);
                    goto out;
                }
                int f = fd;
                fd = -1;
                if (fsx_finish_file(fs, f, perm, mt, mtn) != 0) {
                    rc = fail_errno(o, HELC_ERR_IO, "write error", p);
                    goto out;
                }
            }
            if (!skip) st->files++;
        } else {
            st->skipped++;       /* devices, fifos, sockets: never recreated */
        }

        if (o->progress) {
            uint64_t now = helc_now_ms();
            if (!reported || now - last_report >= 80) {
                last_report = now;
                reported = 1;
                helc_progress pr = { (uint64_t)archive_filter_bytes(a, -1), fsize, p };
                if (o->progress(&pr, o->user)) { rc = HELC_ERR_CANCELLED; goto out; }
            }
        }
    }
    if (fs) dirlist_apply(&dirs, fs);
out:
    if (fd >= 0) close(fd);
    dirlist_free(&dirs);
    fsx_close(fs);
    archive_read_free(a);
    return rc;
}
