/*
 * ext.c - helpers that talk to external programs (gpg, 7z, rar/unrar) and the
 * code that reads encrypted 7z / rar archives through them. Passwords are
 * always passed on the program's standard input, never on its command line.
 */
#include "internal.h"

#include <archive.h>
#include <archive_entry.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
char *tool_find(const char *const *names)
{
    const char *path = getenv("PATH");
    if (!path || !*path) path = "/usr/local/bin:/usr/bin:/bin";
    for (int i = 0; names[i]; i++) {
        const char *p = path;
        while (*p) {
            const char *q = strchr(p, ':');
            size_t l = q ? (size_t)(q - p) : strlen(p);
            if (l > 0 && p[0] == '/') {                 /* relative PATH entries are ignored on purpose */
                char *cand = NULL;
                if (asprintf(&cand, "%.*s/%s", (int)l, p, names[i]) > 0) {
                    if (access(cand, X_OK) == 0) {
                        struct stat st;
                        if (stat(cand, &st) == 0 && S_ISREG(st.st_mode)) return cand;
                    }
                    free(cand);
                }
            }
            if (!q) break;
            p = q + 1;
        }
    }
    return NULL;
}

int tool_exists(const char *name)
{
    const char *names[4] = { name, NULL, NULL, NULL };
    if (!strcmp(name, "7z")) { names[0] = "7zz"; names[1] = "7z"; names[2] = "7za"; }
    char *p = tool_find(names);
    free(p);
    return p != NULL;
}

int anon_tmpfile(void)
{
    const char *d = getenv("TMPDIR");
    if (!d || !*d) d = "/tmp";
    char *t = NULL;
    if (asprintf(&t, "%s/.helc-XXXXXX", d) < 0) return -1;
    int fd = mkstemp(t);
    if (fd >= 0) unlink(t);
    free(t);
    return fd;
}

static int rm_cb(const char *p, const struct stat *sb, int flag, struct FTW *f)
{
    (void)sb; (void)flag; (void)f;
    return remove(p);
}
static void rm_rf(const char *path) { nftw(path, rm_cb, 16, FTW_DEPTH | FTW_PHYS); }

/* Name of the file a tool is working on, taken from its recent complete output lines:
 * "- dir/a.txt" / "+ dir/a.txt" (7z -bb1), "Extracting  dir/a.txt   OK" / "Adding   dir/a.txt  OK" (rar). */
static int parse_line(const char *l, size_t len, char *out, size_t cap)
{
    static const char *pre[] = { "- ", "+ ", "U ", "Extracting  ", "Adding  ", "Updating  ", "Creating  ", "Add  ", NULL };
    static const char *suf[] = { "  OK", "  Ok", "  100%", NULL };
    for (int i = 0; pre[i]; i++) {
        size_t pl = strlen(pre[i]);
        if (len <= pl || memcmp(l, pre[i], pl) != 0) continue;
        l += pl; len -= pl;
        while (len && *l == ' ') { l++; len--; }
        for (int k = 0; suf[k]; k++) {
            size_t sl = strlen(suf[k]);
            if (len > sl && !memcmp(l + len - sl, suf[k], sl)) { len -= sl; break; }
        }
        while (len && l[len - 1] == ' ') len--;
        if (!len) return 0;
        if (len >= cap) len = cap - 1;
        memcpy(out, l, len);
        out[len] = 0;
        return 1;
    }
    return 0;
}

static int tool_current(const char *buf, size_t n, char *out, size_t cap)
{
    while (n && buf[n - 1] != '\n') n--;                  /* ignore the unfinished last line */
    for (int tries = 0; n && tries < 4; tries++) {
        size_t e = n - 1, st = e;                         /* buf[e] == '\n' */
        while (st && buf[st - 1] != '\n') st--;
        size_t len = e - st;
        while (len && buf[st + len - 1] == '\r') len--;
        if (parse_line(buf + st, len, out, cap)) return 1;
        n = st;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
helc_status tool_run(const char *const *argv, const char *cwd, const char *stdin_data,
                     helc_options *o, const char *label, char *err, size_t errcap, int *exit_code)
{
    int inp[2], outp[2];
    if (err && errcap) err[0] = 0;
    if (exit_code) *exit_code = -1;
    if (pipe2(inp, O_CLOEXEC) != 0) return HELC_ERR_IO;
    if (pipe2(outp, O_CLOEXEC) != 0) { close(inp[0]); close(inp[1]); return HELC_ERR_IO; }
    helc_utf8_locale();
    int need_utf8 = 0;                       /* tools inherit the (now UTF-8) environment below */
    if (!getenv("LC_ALL") || !strstr(getenv("LC_ALL"), "UTF")) need_utf8 = 1;
    pid_t pid = fork();
    if (pid < 0) { close(inp[0]); close(inp[1]); close(outp[0]); close(outp[1]); return HELC_ERR_IO; }
    if (pid == 0) {
        if (need_utf8) {
            const char *l = getenv("LC_ALL");
            if (!l || !*l) l = getenv("LC_CTYPE");
            if (!l || !*l) l = getenv("LANG");
            if (!l || (!strstr(l, "UTF") && !strstr(l, "utf"))) { setenv("LC_ALL", "C.UTF-8", 1); unsetenv("LANGUAGE"); }
        }
        if (cwd && chdir(cwd) != 0) _exit(126);
        dup2(inp[0], 0);
        dup2(outp[1], 1);
        dup2(outp[1], 2);
        for (int fd = 3; fd < 256; fd++) close(fd);
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(inp[0]);
    close(outp[1]);

    if (stdin_data) {
        sigset_t b, old;
        sigemptyset(&b);
        sigaddset(&b, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &b, &old);
        size_t l = strlen(stdin_data);
        const char *p = stdin_data;
        while (l) {
            ssize_t w = write(inp[1], p, l);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) break;
            p += w; l -= (size_t)w;
        }
        struct timespec zero = { 0, 0 };
        sigtimedwait(&b, NULL, &zero);          /* swallow a pending SIGPIPE */
        pthread_sigmask(SIG_SETMASK, &old, NULL);
    }
    close(inp[1]);

    char buf[4096];
    size_t blen = 0;
    helc_status rc = HELC_OK;
    char curname[512] = "";
    for (;;) {
        struct pollfd pf = { outp[0], POLLIN, 0 };
        int r = poll(&pf, 1, 100);
        if (r > 0) {
            char tmp[1024];
            ssize_t n = read(outp[0], tmp, sizeof tmp);
            if (n <= 0) break;
            if (blen + (size_t)n > sizeof buf - 1) {
                size_t keep = sizeof buf / 2;
                if (blen > keep) { memmove(buf, buf + blen - keep, keep); blen = keep; }
            }
            if ((size_t)n > sizeof buf - 1 - blen) n = (ssize_t)(sizeof buf - 1 - blen);
            memcpy(buf + blen, tmp, (size_t)n);
            blen += (size_t)n;
        } else if (r < 0 && errno != EINTR) {
            break;
        }
        if (o && o->progress) {
            buf[blen] = 0;
            char found[512];
            if (tool_current(buf, blen, found, sizeof found)) snprintf(curname, sizeof curname, "%s", found);
            helc_progress pr = { 0, 0, curname[0] ? curname : label };
            if (o->progress(&pr, o->user)) {
                kill(pid, SIGTERM);
                rc = HELC_ERR_CANCELLED;
                break;
            }
        }
    }
    close(outp[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    buf[blen] = 0;
    if (err && errcap) snprintf(err, errcap, "%s", buf);
    if (rc != HELC_OK) return rc;
    if (exit_code) *exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    return HELC_OK;
}

/* last non-empty line of a program's output, for error messages */
static void last_line(const char *s, char *out, size_t cap)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) n--;
    size_t st = n;
    while (st && s[st - 1] != '\n') st--;
    snprintf(out, cap, "%.*s", (int)(n - st), s + st);
}

/* ------------------------------------------------------------------ */
/* gpg                                                                 */
/* ------------------------------------------------------------------ */
helc_status gpg_encrypt(const char *in, const char *out, const char *pw, helc_options *o)
{
    const char *names[] = { "gpg", "gpg2", NULL };
    char *gpg = tool_find(names);
    if (!gpg) return fail(o, HELC_ERR_UNSUPPORTED, "gpg is not installed");
    char *pwl = NULL;
    if (asprintf(&pwl, "%s\n", pw) < 0) { free(gpg); return HELC_ERR_NOMEM; }
    const char *argv[] = { gpg, "--batch", "--yes", "--quiet", "--pinentry-mode", "loopback", "--passphrase-fd", "0",
                           "--symmetric", "--cipher-algo", "AES256", "--compress-algo", "none", "-o", out, "--", in, NULL };
    char err[2048], ll[512];
    int code;
    helc_status rc = tool_run(argv, NULL, pwl, o, "gpg", err, sizeof err, &code);
    sodium_memzero(pwl, strlen(pwl));
    free(pwl);
    free(gpg);
    if (rc != HELC_OK) return rc;
    if (code != 0) {
        last_line(err, ll, sizeof ll);
        return fail(o, HELC_ERR_CRYPTO, "gpg failed: %s", ll);
    }
    return HELC_OK;
}

helc_status gpg_decrypt_to_fd(const char *in, int out_fd, const char *pw, helc_options *o)
{
    if (!pw) return HELC_ERR_PASSWORD_REQUIRED;
    const char *names[] = { "gpg", "gpg2", NULL };
    char *gpg = tool_find(names);
    if (!gpg) return fail(o, HELC_ERR_UNSUPPORTED, "gpg is not installed (needed to open .gpg files)");
    const char *td = getenv("TMPDIR");
    char *dir = NULL, *outp = NULL, *pwl = NULL;
    if (asprintf(&dir, "%s/helc-gpg-XXXXXX", td && *td ? td : "/tmp") < 0) { free(gpg); return HELC_ERR_NOMEM; }
    if (!mkdtemp(dir)) { free(dir); free(gpg); return fail_errno(o, HELC_ERR_IO, "cannot create temp dir", NULL); }
    if (asprintf(&outp, "%s/out", dir) < 0 || asprintf(&pwl, "%s\n", pw) < 0) { rm_rf(dir); free(dir); free(gpg); return HELC_ERR_NOMEM; }
    const char *argv[] = { gpg, "--batch", "--yes", "--quiet", "--pinentry-mode", "loopback", "--passphrase-fd", "0",
                           "--decrypt", "-o", outp, "--", in, NULL };
    char err[2048], ll[512];
    int code;
    helc_status rc = tool_run(argv, NULL, pwl, o, "gpg", err, sizeof err, &code);
    sodium_memzero(pwl, strlen(pwl));
    free(pwl);
    if (rc == HELC_OK && code != 0) {
        if (strstr(err, "Bad session key") || strstr(err, "ecryption failed") || strstr(err, "bad passphrase"))
            rc = HELC_ERR_BAD_PASSWORD;
        else {
            last_line(err, ll, sizeof ll);
            rc = fail(o, HELC_ERR_CORRUPT, "gpg failed: %s", ll);
        }
    }
    if (rc == HELC_OK) {
        int fd = open(outp, O_RDONLY);
        if (fd < 0) rc = fail_errno(o, HELC_ERR_IO, "cannot read decrypted data", NULL);
        else {
            char buf[65536];
            for (;;) {
                ssize_t n = read(fd, buf, sizeof buf);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) { if (n < 0) rc = fail_errno(o, HELC_ERR_IO, "read error", NULL); break; }
                char *p = buf;
                ssize_t left = n;
                while (left) {
                    ssize_t w = write(out_fd, p, (size_t)left);
                    if (w < 0 && errno == EINTR) continue;
                    if (w <= 0) { rc = fail_errno(o, HELC_ERR_IO, "write error", NULL); goto done; }
                    p += w; left -= w;
                }
            }
done:
            close(fd);
        }
    }
    rm_rf(dir);
    free(dir); free(outp); free(gpg);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Encrypted 7z / rar                                                  */
/* ------------------------------------------------------------------ */
int ext_is_squashfs(const char *path)
{
    unsigned char m[4];
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(m, 1, sizeof m, f);
    fclose(f);
    return n == 4 && (!memcmp(m, "hsqs", 4) || !memcmp(m, "sqsh", 4));
}

/* brotli has no libarchive reader: decompress into out_fd with the brotli program */
helc_status br_decompress_to_fd(const char *in, int out_fd, helc_options *o)
{
    if (brotli_native()) return brotli_decompress_to_fd(in, out_fd, o);
    const char *names[] = { "brotli", NULL };
    char *tool = tool_find(names);
    if (!tool) return fail(o, HELC_ERR_UNSUPPORTED, "opening .br files needs the brotli program");
    const char *td = getenv("TMPDIR");
    char *dir = NULL, *outp = NULL;
    if (asprintf(&dir, "%s/helc-br-XXXXXX", td && *td ? td : "/tmp") < 0) { free(tool); return HELC_ERR_NOMEM; }
    if (!mkdtemp(dir)) { free(dir); free(tool); return fail_errno(o, HELC_ERR_IO, "cannot create temp dir", NULL); }
    if (asprintf(&outp, "%s/out", dir) < 0) { rm_rf(dir); free(dir); free(tool); return HELC_ERR_NOMEM; }
    char dashfix[4200];
    if (in[0] == '-') { snprintf(dashfix, sizeof dashfix, "./%s", in); in = dashfix; }
    const char *argv[] = { tool, "-d", "-f", "-o", outp, in, NULL };
    char err[1024];
    int code;
    helc_status rc = tool_run(argv, NULL, NULL, o, "brotli", err, sizeof err, &code);
    if (rc == HELC_OK && code != 0) rc = fail(o, HELC_ERR_CORRUPT, "brotli: not a valid .br file");
    if (rc == HELC_OK) {
        int fd = open(outp, O_RDONLY);
        if (fd < 0) rc = fail_errno(o, HELC_ERR_IO, "cannot read decompressed data", NULL);
        else {
            char buf[65536];
            for (;;) {
                ssize_t n = read(fd, buf, sizeof buf);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) { if (n < 0) rc = HELC_ERR_IO; break; }
                char *p = buf;
                ssize_t left = n;
                while (left) {
                    ssize_t w = write(out_fd, p, (size_t)left);
                    if (w < 0 && errno == EINTR) continue;
                    if (w <= 0) { rc = fail_errno(o, HELC_ERR_IO, "write error", NULL); goto done; }
                    p += w; left -= w;
                }
            }
done:
            close(fd);
        }
    }
    rm_rf(dir);
    free(dir); free(outp); free(tool);
    return rc;
}

int ext_is_7z_or_rar(const char *path)
{
    unsigned char m[8];
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(m, 1, sizeof m, f);
    fclose(f);
    if (n >= 6 && !memcmp(m, "7z\xBC\xAF\x27\x1C", 6)) return 1;
    if (n >= 7 && !memcmp(m, "Rar!\x1a\x07", 6)) return 1;
    return 0;
}

static int enc_msg(const char *m)
{
    return m && (strstr(m, "ncrypt") || strstr(m, "assphrase") || strstr(m, "assword"));
}

int ext_archive_encrypted(const char *path)
{
    struct archive *a = archive_read_new();
    if (!a) return 0;
    archive_read_support_format_7zip(a);
    archive_read_support_format_rar(a);
    archive_read_support_format_rar5(a);
    archive_read_support_filter_all(a);
    int enc = 0;
    if (archive_read_open_filename(a, path, 64 * 1024) != ARCHIVE_OK) {
        enc = enc_msg(archive_error_string(a));
        archive_read_free(a);
        return enc;
    }
    struct archive_entry *e;
    for (;;) {
        int r = archive_read_next_header(a, &e);
        if (r == ARCHIVE_EOF) break;
        if (r < ARCHIVE_WARN) { enc = enc_msg(archive_error_string(a)); break; }
        if (archive_entry_filetype(e) == AE_IFREG && archive_entry_size(e) > 0) {
            const void *buf; size_t len; la_int64_t off;
            r = archive_read_data_block(a, &buf, &len, &off);
            if (r < ARCHIVE_WARN) enc = enc_msg(archive_error_string(a));
            break;
        }
    }
    archive_read_free(a);
    return enc;
}

typedef struct {
    foreign_mode_t mode;
    fsx *fs;
    dirlist_t dirs;
    helc_options *o;
    helc_list_cb cb;
    void *user;
    helc_stats *st;
    int stop;
    uint64_t total;        /* bytes in the unpacked tree, for the progress bar */
} tw_t;

static uint64_t tree_bytes(const char *abs, int depth)
{
    if (depth > 128) return 0;
    DIR *d = opendir(abs);
    if (!d) return 0;
    uint64_t sum = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *c = NULL;
        if (asprintf(&c, "%s/%s", abs, de->d_name) < 0) break;
        struct stat sb;
        if (lstat(c, &sb) == 0) {
            if (S_ISDIR(sb.st_mode)) sum += tree_bytes(c, depth + 1);
            else if (S_ISREG(sb.st_mode)) sum += (uint64_t)sb.st_size;
        }
        free(c);
    }
    closedir(d);
    return sum;
}

static helc_status tw_walk(tw_t *t, const char *abs, const char *rel, int depth)
{
    if (depth > 128) return fail(t->o, HELC_ERR_CORRUPT, "directory tree too deep");
    DIR *d = opendir(abs);
    if (!d) return fail_errno(t->o, HELC_ERR_IO, "cannot read", abs);
    struct dirent *de;
    helc_status rc = HELC_OK;
    while (rc == HELC_OK && !t->stop && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *cabs = NULL, *crel = NULL;
        if (asprintf(&cabs, "%s/%s", abs, de->d_name) < 0) { rc = HELC_ERR_NOMEM; break; }
        if (rel[0]) { if (asprintf(&crel, "%s/%s", rel, de->d_name) < 0) { free(cabs); rc = HELC_ERR_NOMEM; break; } }
        else crel = strdup(de->d_name);
        struct stat sb;
        if (lstat(cabs, &sb) != 0) { rc = fail_errno(t->o, HELC_ERR_IO, "cannot stat", cabs); goto next; }
        if (!helc_path_is_safe(crel, strlen(crel))) { rc = fail(t->o, HELC_ERR_UNSAFE_PATH, "unsafe path: %.200s", crel); goto next; }

        if (t->o->progress) {
            helc_progress pr = { t->st->raw_bytes, t->total, crel };
            if (t->o->progress(&pr, t->o->user)) { rc = HELC_ERR_CANCELLED; goto next; }
        }

        int want = t->mode == FOREIGN_TEST || helc_only_match(t->o, crel);
        helc_entry he;
        memset(&he, 0, sizeof he);
        he.path = crel;
        he.mode = sb.st_mode & 07777;
        he.mtime = sb.st_mtime;
        char linkbuf[4096];
        if (S_ISDIR(sb.st_mode)) {
            he.kind = HELC_ENTRY_DIR;
            if (want) t->st->dirs++;
            if (!want) { /* only descend: a glob may match something deeper */ }
            else if (t->mode == FOREIGN_LIST) { if (t->cb(&he, t->user)) t->stop = 1; }
            else if (t->mode == FOREIGN_EXTRACT) {
                if (fsx_mkdir(t->fs, crel) != 0) { rc = fail_errno(t->o, HELC_ERR_IO, "cannot create directory", crel); goto next; }
                if (dirlist_add(&t->dirs, crel, he.mode, sb.st_mtime, 0) != 0) { rc = HELC_ERR_NOMEM; goto next; }
            }
            if (!t->stop) rc = tw_walk(t, cabs, crel, depth + 1);
        } else if (!want) {
            /* not selected */
        } else if (S_ISLNK(sb.st_mode)) {
            ssize_t n = readlink(cabs, linkbuf, sizeof linkbuf - 1);
            if (n <= 0) { t->st->skipped++; goto next; }
            linkbuf[n] = 0;
            he.kind = HELC_ENTRY_SYMLINK;
            he.link = linkbuf;
            t->st->symlinks++;
            if (t->mode == FOREIGN_LIST) { if (t->cb(&he, t->user)) t->stop = 1; }
            else if (t->mode == FOREIGN_EXTRACT) {
                int k = fsx_symlink(t->fs, crel, linkbuf);
                if (k < 0) rc = fail_errno(t->o, HELC_ERR_IO, "cannot create symlink", crel);
                else if (k == 1) t->st->skipped++;
                else fsx_set_symlink_time(t->fs, crel, sb.st_mtime, 0);
            }
        } else if (S_ISREG(sb.st_mode)) {
            he.kind = HELC_ENTRY_FILE;
            he.size = (uint64_t)sb.st_size;
            if (t->o->max_bytes && t->st->raw_bytes + he.size > t->o->max_bytes) {
                rc = fail(t->o, HELC_ERR_LIMIT, "extracted size exceeds the configured limit");
                goto next;
            }
            t->st->files++;
            t->st->raw_bytes += he.size;
            if (t->mode == FOREIGN_LIST) { if (t->cb(&he, t->user)) t->stop = 1; }
            else if (t->mode == FOREIGN_EXTRACT) {
                int ofd = -1;
                int k = fsx_create(t->fs, crel, &ofd);
                if (k < 0) { rc = fail_errno(t->o, HELC_ERR_IO, "cannot create file", crel); goto next; }
                if (k == 1) { t->st->skipped++; t->st->files--; goto next; }
                int ifd = open(cabs, O_RDONLY | O_NOFOLLOW);
                if (ifd < 0) { close(ofd); rc = fail_errno(t->o, HELC_ERR_IO, "cannot read", cabs); goto next; }
                char buf[65536];
                for (;;) {
                    ssize_t n = read(ifd, buf, sizeof buf);
                    if (n < 0 && errno == EINTR) continue;
                    if (n < 0) { rc = fail_errno(t->o, HELC_ERR_IO, "read error", cabs); break; }
                    if (n == 0) break;
                    char *p = buf;
                    ssize_t left = n;
                    while (left) {
                        ssize_t w = write(ofd, p, (size_t)left);
                        if (w < 0 && errno == EINTR) continue;
                        if (w <= 0) { rc = fail_errno(t->o, HELC_ERR_IO, "write error", crel); break; }
                        p += w; left -= w;
                    }
                    if (rc != HELC_OK) break;
                }
                close(ifd);
                if (rc != HELC_OK) { close(ofd); goto next; }
                if (fsx_finish_file(t->fs, ofd, he.mode, sb.st_mtime, 0) != 0)
                    rc = fail_errno(t->o, HELC_ERR_IO, "write error", crel);
            }
        } else {
            t->st->skipped++;
        }
next:
        free(cabs);
        free(crel);
    }
    closedir(d);
    return rc;
}

helc_status ext_run(foreign_mode_t mode, const char *path, const char *outdir, helc_options *o,
                    helc_list_cb cb, void *user, helc_stats *st)
{
    FILE *mf = fopen(path, "rb");
    if (!mf) return fail_errno(o, HELC_ERR_IO, "cannot open", path);
    unsigned char m[8] = { 0 };
    size_t mn = fread(m, 1, sizeof m, mf);
    fclose(mf);
    int is_rar = mn >= 4 && !memcmp(m, "Rar!", 4);
    int is_sqfs = mn >= 4 && (!memcmp(m, "hsqs", 4) || !memcmp(m, "sqsh", 4));

    char *tool = NULL;
    int is_7z_tool = 0;
    if (is_sqfs) {
        const char *n0[] = { "unsquashfs", NULL };
        tool = tool_find(n0);
        if (!tool) return fail(o, HELC_ERR_UNSUPPORTED, "opening squashfs images needs the unsquashfs program (squashfs-tools)");
    } else if (is_rar) {
        const char *n1[] = { "unrar", "rar", NULL };
        tool = tool_find(n1);
    }
    if (!tool) {
        const char *n2[] = { "7zz", "7z", "7za", NULL };
        tool = tool_find(n2);
        is_7z_tool = tool != NULL;
    }
    if (!tool)
        return fail(o, HELC_ERR_UNSUPPORTED, "this archive is encrypted: opening it needs the %s program",
                    is_rar ? "unrar (or 7z)" : "7z");
    if (!is_sqfs && !o->password) { free(tool); return HELC_ERR_PASSWORD_REQUIRED; }

    const char *td = getenv("TMPDIR");
    char *tmp = NULL, *pwl = NULL, *oarg = NULL, *dirarg = NULL;
    if (asprintf(&tmp, "%s/helc-ext-XXXXXX", td && *td ? td : "/tmp") < 0) { free(tool); return HELC_ERR_NOMEM; }
    if (!mkdtemp(tmp)) { free(tmp); free(tool); return fail_errno(o, HELC_ERR_IO, "cannot create temp dir", NULL); }
    if (asprintf(&pwl, "%s\n", o->password ? o->password : "") < 0 || asprintf(&oarg, "-o%s", tmp) < 0 ||
        asprintf(&dirarg, "%s/", tmp) < 0) {
        rm_rf(tmp); free(tmp); free(tool);
        return HELC_ERR_NOMEM;
    }

    const char *argv7[] = { tool, "x", "-y", "-bd", "-bb1", oarg, "--", path, NULL };
    const char *argvr[] = { tool, "x", "-y", "-idc", "-idd", "-idp", "-p", "-o+", "--", path, dirarg, NULL };
    char err[4096], ll[512];
    int code = 0;
    char *sqdir = NULL;
    char dashp[4200];
    const char *spath = path;
    if (path[0] == '-') { snprintf(dashp, sizeof dashp, "./%s", path); spath = dashp; }
    if (is_sqfs && asprintf(&sqdir, "%s/out", tmp) < 0) sqdir = NULL;
    const char *argvs[] = { tool, "-no-progress", "-f", "-no-xattrs", "-d", sqdir, spath, NULL };
    helc_status rc = tool_run(is_sqfs ? argvs : is_7z_tool ? argv7 : argvr, NULL, pwl, o, "unpacking", err, sizeof err, &code);
    sodium_memzero(pwl, strlen(pwl));
    free(pwl);

    if (rc == HELC_OK) {
        int failed = is_sqfs ? code != 0 : is_7z_tool ? code > 1 : code != 0;
        int bad_pw = failed && !is_sqfs && (strstr(err, "assword") != NULL || (!is_7z_tool && code == 11));
        if (bad_pw) rc = HELC_ERR_BAD_PASSWORD;
        else if (failed) {
            last_line(err, ll, sizeof ll);
            rc = fail(o, HELC_ERR_CORRUPT, "%s failed: %s", is_sqfs ? "unsquashfs" : is_7z_tool ? "7z" : "unrar", ll);
        }
    }

    if (rc == HELC_OK) {
        tw_t t;
        memset(&t, 0, sizeof t);
        t.mode = mode;
        t.o = o;
        t.cb = cb;
        t.user = user;
        t.st = st;
        struct stat fst;
        if (stat(path, &fst) == 0) st->archive_bytes = (uint64_t)fst.st_size;
        int err_open = 0;
        if (mode == FOREIGN_EXTRACT) {
            t.fs = fsx_open(outdir, o->overwrite, &err_open);
            if (!t.fs) { errno = err_open; rc = fail_errno(o, HELC_ERR_IO, "cannot open output directory", outdir); }
        }
        if (rc == HELC_OK) {
            t.total = o->progress ? tree_bytes(is_sqfs && sqdir ? sqdir : tmp, 0) : 0;
            rc = tw_walk(&t, is_sqfs && sqdir ? sqdir : tmp, "", 0);
            if (rc == HELC_OK && t.fs) dirlist_apply(&t.dirs, t.fs);
        }
        dirlist_free(&t.dirs);
        fsx_close(t.fs);
    }
    rm_rf(tmp);
    free(tmp); free(oarg); free(dirarg); free(tool); free(sqdir);
    return rc;
}
