/*
 * fsx.c - extraction target that cannot be tricked into writing outside the
 * output directory.
 *
 * Every path is resolved component by component relative to a directory file
 * descriptor with O_NOFOLLOW, so a symlink planted earlier in the same archive
 * (or already present on disk) is never followed. ".." is rejected outright.
 */
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

struct fsx {
    int    rootfd;
    int    overwrite;
    mode_t umask;
};

static int mkdir_p(const char *dir)
{
    char *buf = strdup(dir);
    if (!buf) { errno = ENOMEM; return -1; }
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(buf, 0777) != 0 && errno != EEXIST) { free(buf); return -1; }
        *p = '/';
    }
    int r = mkdir(buf, 0777);
    int e = errno;
    free(buf);
    if (r != 0 && e != EEXIST) { errno = e; return -1; }
    return 0;
}

fsx *fsx_open(const char *dir, int overwrite, int *err)
{
    if (mkdir_p(dir) != 0) { if (err) *err = errno; return NULL; }
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) { if (err) *err = errno; return NULL; }
    fsx *x = calloc(1, sizeof *x);
    if (!x) { close(fd); if (err) *err = ENOMEM; return NULL; }
    x->rootfd = fd;
    x->overwrite = overwrite;
    mode_t um = umask(0);
    umask(um);
    x->umask = um;
    return x;
}

void fsx_close(fsx *x)
{
    if (!x) return;
    close(x->rootfd);
    free(x);
}

/* Resolve everything but the last component. Returns an fd for the parent
 * directory (caller closes) and copies the leaf name. */
static int walk_parent(fsx *x, const char *rel, int create, char *leaf, size_t leafcap)
{
    size_t n = strlen(rel);
    if (n == 0 || n > HELC_MAX_PATH_READ) { errno = EINVAL; return -1; }
    char *buf = strdup(rel);
    if (!buf) { errno = ENOMEM; return -1; }
    int cur = fcntl(x->rootfd, F_DUPFD_CLOEXEC, 0);
    if (cur < 0) { free(buf); return -1; }

    char *sp = NULL, *prev = NULL;
    for (char *c = strtok_r(buf, "/", &sp); c; c = strtok_r(NULL, "/", &sp)) {
        if (!strcmp(c, ".")) continue;
        if (!strcmp(c, "..")) { errno = EPERM; goto bad; }
        if (prev) {
            if (create && mkdirat(cur, prev, 0700) != 0 && errno != EEXIST) goto bad;
            int nfd = openat(cur, prev, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (nfd < 0) goto bad;
            close(cur);
            cur = nfd;
        }
        prev = c;
    }
    if (!prev) { errno = EINVAL; goto bad; }
    if (strlen(prev) >= leafcap) { errno = ENAMETOOLONG; goto bad; }
    strcpy(leaf, prev);
    free(buf);
    return cur;
bad:;
    int e = errno;
    close(cur);
    free(buf);
    errno = e;
    return -1;
}

int fsx_mkdir(fsx *x, const char *rel)
{
    char leaf[1024];
    int pfd = walk_parent(x, rel, 1, leaf, sizeof leaf);
    if (pfd < 0) return -1;
    int r = 0, e = 0;
    if (mkdirat(pfd, leaf, 0700) != 0) {
        if (errno == EEXIST) {
            struct stat st;
            if (fstatat(pfd, leaf, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode)) {
                r = -1; e = EEXIST;
            }
        } else { r = -1; e = errno; }
    }
    close(pfd);
    if (r) errno = e;
    return r;
}

static int unlink_existing(int pfd, const char *leaf)
{
    struct stat st;
    if (fstatat(pfd, leaf, &st, AT_SYMLINK_NOFOLLOW) != 0) return -1;
    if (S_ISDIR(st.st_mode)) { errno = EISDIR; return -1; }
    return unlinkat(pfd, leaf, 0);
}

int fsx_create(fsx *x, const char *rel, int *fd_out)
{
    char leaf[1024];
    int pfd = walk_parent(x, rel, 1, leaf, sizeof leaf);
    if (pfd < 0) return -1;
    int flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
    int fd = openat(pfd, leaf, flags, 0600);
    if (fd < 0 && errno == EEXIST) {
        if (!x->overwrite) { close(pfd); return 1; }
        if (unlink_existing(pfd, leaf) == 0) fd = openat(pfd, leaf, flags, 0600);
    }
    int e = errno;
    close(pfd);
    if (fd < 0) { errno = e; return -1; }
    *fd_out = fd;
    return 0;
}

int fsx_symlink(fsx *x, const char *rel, const char *target)
{
    char leaf[1024];
    int pfd = walk_parent(x, rel, 1, leaf, sizeof leaf);
    if (pfd < 0) return -1;
    int r = symlinkat(target, pfd, leaf);
    if (r != 0 && errno == EEXIST) {
        if (!x->overwrite) { close(pfd); return 1; }
        if (unlink_existing(pfd, leaf) == 0) r = symlinkat(target, pfd, leaf);
    }
    int e = errno;
    close(pfd);
    if (r != 0) { errno = e; return -1; }
    return 0;
}

static struct timespec ts_of(int64_t sec, uint32_t nsec)
{
    struct timespec t;
    t.tv_sec = (time_t)sec;
    t.tv_nsec = (long)nsec;
    return t;
}

int fsx_finish_file(fsx *x, int fd, uint32_t mode, int64_t mt, uint32_t mt_ns)
{
    int rc = 0;
    struct timespec ts[2];
    ts[0].tv_sec = 0; ts[0].tv_nsec = UTIME_OMIT;
    ts[1] = ts_of(mt, mt_ns);
    if (fchmod(fd, (mode_t)(mode & 0777 & ~x->umask)) != 0) rc = -1;
    futimens(fd, ts);
    if (close(fd) != 0) rc = -1;   /* delayed write errors surface here */
    return rc;
}

int fsx_finish_dir(fsx *x, const char *rel, uint32_t mode, int64_t mt, uint32_t mt_ns)
{
    char leaf[1024];
    int pfd = walk_parent(x, rel, 0, leaf, sizeof leaf);
    if (pfd < 0) return -1;
    int fd = openat(pfd, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int e = errno;
    close(pfd);
    if (fd < 0) { errno = e; return -1; }
    struct timespec ts[2];
    ts[0].tv_sec = 0; ts[0].tv_nsec = UTIME_OMIT;
    ts[1] = ts_of(mt, mt_ns);
    int rc = fchmod(fd, (mode_t)(mode & 0777 & ~x->umask));
    futimens(fd, ts);
    close(fd);
    return rc;
}

int fsx_set_symlink_time(fsx *x, const char *rel, int64_t mt, uint32_t mt_ns)
{
    char leaf[1024];
    int pfd = walk_parent(x, rel, 0, leaf, sizeof leaf);
    if (pfd < 0) return -1;
    struct timespec ts[2];
    ts[0].tv_sec = 0; ts[0].tv_nsec = UTIME_OMIT;
    ts[1] = ts_of(mt, mt_ns);
    int r = utimensat(pfd, leaf, ts, AT_SYMLINK_NOFOLLOW);
    close(pfd);
    return r;
}

/* ------------------------------------------------------------------ */
int dirlist_add(dirlist_t *d, const char *path, uint32_t mode, int64_t mt, uint32_t mt_ns)
{
    if (d->n == d->cap) {
        size_t nc = d->cap ? d->cap * 2 : 64;
        dirmeta_t *nv = realloc(d->v, nc * sizeof *nv);
        if (!nv) return -1;
        d->v = nv;
        d->cap = nc;
    }
    char *cp = strdup(path);
    if (!cp) return -1;
    d->v[d->n++] = (dirmeta_t){ cp, mode, mt, mt_ns };
    return 0;
}

void dirlist_apply(dirlist_t *d, fsx *x)
{
    for (size_t i = d->n; i-- > 0;)         /* children before parents */
        fsx_finish_dir(x, d->v[i].path, d->v[i].mode, d->v[i].mt, d->v[i].mt_ns);
}

void dirlist_free(dirlist_t *d)
{
    for (size_t i = 0; i < d->n; i++) free(d->v[i].path);
    free(d->v);
    memset(d, 0, sizeof *d);
}
