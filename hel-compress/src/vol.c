/*
 * vol.c - multi-volume archives: split a finished archive into name.001, name.002 ...
 * and join them again. The parts are plain byte slices, so they are compatible with
 * 7-Zip's split volumes and with `cat name.* > name`.
 */
#include "internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define VBUF (1u << 20)

/* "x.0042" -> base "x", number 42, width 4. Needs >= 3 digits. */
static int parse_part(const char *path, char *base, size_t cap, int *num, int *width)
{
    size_t n = strlen(path);
    size_t d = 0;
    while (d < n && isdigit((unsigned char)path[n - 1 - d])) d++;
    if (d < 3 || d + 1 >= n || path[n - 1 - d] != '.' || n - d - 1 >= cap) return 0;
    memcpy(base, path, n - d - 1);
    base[n - d - 1] = 0;
    *num = atoi(path + n - d);
    *width = (int)d;
    return 1;
}

static void part_name(const char *base, int num, int width, char *out, size_t cap)
{
    char dg[16];
    snprintf(dg, sizeof dg, "%d", num);
    size_t have = strlen(dg);
    char pad[16] = "";
    for (size_t i = have; i < (size_t)width && i < 12; i++) strcat(pad, "0");
    snprintf(out, cap, "%s.%s%s", base, pad, dg);
}

static int exists(const char *p)
{
    struct stat sb;
    return stat(p, &sb) == 0 && S_ISREG(sb.st_mode);
}

int vol_first(const char *path, char *out, size_t cap)
{
    char base[4096];
    int num, w;
    if (!parse_part(path, base, sizeof base, &num, &w) || num < 1) return 0;
    char first[4200];
    part_name(base, 1, w, first, sizeof first);
    if (!exists(first)) return 0;
    snprintf(out, cap, "%s", first);
    return 1;
}

int helc_is_volume(const char *path)
{
    char first[4200];
    return vol_first(path, first, sizeof first);
}

static int copy_fd(int in, int out, uint64_t limit, uint8_t *buf, uint64_t *moved)
{
    uint64_t left = limit;
    while (left) {
        size_t want = left < VBUF ? (size_t)left : VBUF;
        ssize_t n = read(in, buf, want);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return -1;
        if (n == 0) break;
        for (ssize_t off = 0; off < n;) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) return -1;
            off += w;
        }
        left -= (uint64_t)n;
        if (moved) *moved += (uint64_t)n;
    }
    return 0;
}

static int report(helc_options *o, uint64_t done, uint64_t total, const char *cur)
{
    if (!o || !o->progress) return 0;
    helc_progress p = { done, total, cur };
    return o->progress(&p, o->user);
}

helc_status helc_split(const char *file, uint64_t part_size, helc_options *o, int *n_parts)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    if (n_parts) *n_parts = 0;
    if (!file || part_size < 1024) return fail(o, HELC_ERR_INVALID_ARG, "part size must be at least 1 KiB");
    int in = open(file, O_RDONLY | O_CLOEXEC);
    if (in < 0) return fail_errno(o, HELC_ERR_IO, "cannot open", file);
    struct stat sb;
    if (fstat(in, &sb) != 0 || !S_ISREG(sb.st_mode)) { close(in); return fail(o, HELC_ERR_INVALID_ARG, "not a regular file: %s", file); }
    uint64_t total = (uint64_t)sb.st_size;
    uint64_t count = (total + part_size - 1) / part_size;
    if (count < 1) count = 1;
    int width = 3;
    for (uint64_t c = count; c >= 1000; c /= 10) width++;
    if (count > 99999) { close(in); return fail(o, HELC_ERR_INVALID_ARG, "too many parts: use a bigger part size"); }

    char name[4200];
    helc_status rc = HELC_OK;
    uint8_t *buf = malloc(VBUF);
    if (!buf) { close(in); return HELC_ERR_NOMEM; }

    /* refuse to clobber existing parts */
    for (uint64_t i = 1; i <= count; i++) {
        part_name(file, (int)i, width, name, sizeof name);
        if (!o->overwrite && access(name, F_OK) == 0) {
            free(buf); close(in);
            return fail(o, HELC_ERR_EXISTS, "%s already exists (use --force)", name);
        }
    }
    uint64_t done = 0;
    uint64_t made = 0;
    for (uint64_t i = 1; i <= count && rc == HELC_OK; i++) {
        part_name(file, (int)i, width, name, sizeof name);
        int out = open(name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, sb.st_mode & 0666);
        if (out < 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot create", name); break; }
        made = i;
        uint64_t want = i == count ? total - done : part_size;
        uint64_t moved = 0;
        if (copy_fd(in, out, want, buf, &moved) != 0 || moved != want) rc = fail_errno(o, HELC_ERR_IO, "write error", name);
        if (rc == HELC_OK && fsync(out) != 0) rc = fail_errno(o, HELC_ERR_IO, "write error", name);
        close(out);
        done += moved;
        if (rc == HELC_OK && report(o, done, total, name)) rc = HELC_ERR_CANCELLED;
    }
    free(buf);
    close(in);
    if (rc != HELC_OK) {
        for (uint64_t i = 1; i <= made; i++) {
            part_name(file, (int)i, width, name, sizeof name);
            unlink(name);
        }
        return rc;
    }
    if (n_parts) *n_parts = (int)count;
    return HELC_OK;
}

/* Collect the part list: returns count, fills sizes. */
static int collect(const char *first, char *base, size_t cap, int *width, uint64_t *total, helc_options *o)
{
    int num;
    if (!parse_part(first, base, cap, &num, width)) return -1;
    int n = 0;
    *total = 0;
    for (;; n++) {
        char nm[4200];
        part_name(base, n + 1, *width, nm, sizeof nm);
        struct stat sb;
        if (stat(nm, &sb) != 0 || !S_ISREG(sb.st_mode)) break;
        *total += (uint64_t)sb.st_size;
    }
    if (n == 0) return -1;
    /* a gap means a missing part: refuse rather than silently joining a prefix */
    char nm[4200];
    for (int k = n + 2; k <= n + 4; k++) {
        part_name(base, k, *width, nm, sizeof nm);
        if (exists(nm)) { fail(o, HELC_ERR_TRUNCATED, "volume part %d is missing", n + 1); return -2; }
    }
    return n;
}

helc_status vol_join_to_fd(const char *first, int fd, helc_options *o)
{
    char base[4096];
    int width;
    uint64_t total;
    int n = collect(first, base, sizeof base, &width, &total, o);
    if (n == -2) return HELC_ERR_TRUNCATED;
    if (n < 0) return fail(o, HELC_ERR_FORMAT, "not a volume set: %s", first);
    uint8_t *buf = malloc(VBUF);
    if (!buf) return HELC_ERR_NOMEM;
    uint64_t done = 0;
    helc_status rc = HELC_OK;
    for (int i = 1; i <= n && rc == HELC_OK; i++) {
        char nm[4200];
        part_name(base, i, width, nm, sizeof nm);
        int in = open(nm, O_RDONLY | O_CLOEXEC);
        if (in < 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot open", nm); break; }
        if (copy_fd(in, fd, UINT64_MAX, buf, &done) != 0) rc = fail_errno(o, HELC_ERR_IO, "I/O error", nm);
        close(in);
        if (rc == HELC_OK && report(o, done, total, nm)) rc = HELC_ERR_CANCELLED;
    }
    free(buf);
    if (rc == HELC_OK && lseek(fd, 0, SEEK_SET) < 0) rc = HELC_ERR_IO;
    return rc;
}

helc_status helc_join(const char *any_part, const char *output, helc_options *o)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    if (!any_part || !output) return fail(o, HELC_ERR_INVALID_ARG, "missing arguments");
    char first[4200];
    if (!vol_first(any_part, first, sizeof first)) return fail(o, HELC_ERR_FORMAT, "not a volume set: %s", any_part);
    if (!o->overwrite && access(output, F_OK) == 0) return fail(o, HELC_ERR_EXISTS, "%s already exists (use --force)", output);
    char tmp[4200];
    snprintf(tmp, sizeof tmp, "%s.helc-join-XXXXXX", output);
    int fd = mkstemp(tmp);
    if (fd < 0) return fail_errno(o, HELC_ERR_IO, "cannot create", output);
    helc_status rc = vol_join_to_fd(first, fd, o);
    if (rc == HELC_OK && fsync(fd) != 0) rc = fail_errno(o, HELC_ERR_IO, "write error", output);
    close(fd);
    if (rc == HELC_OK) {
        chmod(tmp, 0644);
        if (rename(tmp, output) != 0) rc = fail_errno(o, HELC_ERR_IO, "cannot create", output);
    }
    if (rc != HELC_OK) unlink(tmp);
    return rc;
}
