/*
 * update.c - helc_update(): add / replace / remove entries of an existing archive.
 *
 * The archive is unpacked into a private directory next to it, edited, and rebuilt with
 * the same format (and password). Only after the new archive is complete is the old one
 * replaced (atomic rename), so a failure or a power cut never leaves a half-written archive.
 */
#include "internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <libgen.h>
#include <pthread.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static pthread_mutex_t walk_mu = PTHREAD_MUTEX_INITIALIZER;
static const char *w_root;
static size_t w_rootlen;
static const helc_options *w_sel;
static int w_removed;

static int chmod_cb(const char *p, const struct stat *sb, int flag, struct FTW *f)
{
    (void)f;
    if (flag == FTW_SL || flag == FTW_SLN) return 0;
    chmod(p, (sb->st_mode & 07777) | (S_ISDIR(sb->st_mode) ? 0700 : 0600));
    return 0;
}
static int rm_cb(const char *p, const struct stat *sb, int flag, struct FTW *f)
{
    (void)sb; (void)flag; (void)f;
    return remove(p);
}
static int sel_cb(const char *p, const struct stat *sb, int flag, struct FTW *f)
{
    (void)sb; (void)flag; (void)f;
    if (strlen(p) <= w_rootlen + 1) return 0;
    if (helc_only_match(w_sel, p + w_rootlen + 1) && remove(p) == 0) w_removed++;
    return 0;
}

/* Delete a directory tree that WE created (caller guarantees the path). */
static void rm_tree(const char *path)
{
    pthread_mutex_lock(&walk_mu);
    nftw(path, chmod_cb, 16, FTW_PHYS);
    nftw(path, rm_cb, 16, FTW_DEPTH | FTW_PHYS);
    pthread_mutex_unlock(&walk_mu);
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int ends_with(const char *s, const char *suf)
{
    size_t n = strlen(s), m = strlen(suf);
    return n >= m && !strcasecmp(s + n - m, suf);
}

helc_status helc_update(const char *archive, const char *const *add, int n_add,
                        const char *const *remove_pats, int n_remove, helc_options *o, helc_stats *st)
{
    helc_options local;
    if (!o) { helc_options_init(&local); o = &local; }
    helc_stats dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof *st);
    o->detail[0] = 0;
    if (!archive || (n_add < 1 && n_remove < 1)) return fail(o, HELC_ERR_INVALID_ARG, "nothing to add or remove");
    if (helc_is_volume(archive)) return fail(o, HELC_ERR_UNSUPPORTED, "multi-volume sets cannot be modified in place: join them first");

    /* format of the archive, looking through the .hce / .gpg wrapper */
    char base[4096];
    snprintf(base, sizeof base, "%s", archive);
    const char *wrap = NULL;
    if (ends_with(base, ".hce")) { wrap = "seal"; base[strlen(base) - 4] = 0; }
    else if (ends_with(base, ".gpg")) { wrap = "gpg"; base[strlen(base) - 4] = 0; }
    const helc_format_info *fi = helc_format_for_filename(base);
    if (!fi) return fail(o, HELC_ERR_FORMAT, "cannot tell the archive format from its name");
    static const char *single[] = { "gz", "bz2", "xz", "zst", "lz4", "lz", "lzma", "lzo", "br", "lrz", "Z", "grz", NULL };
    for (int i = 0; single[i]; i++)
        if (!strcmp(fi->name, single[i])) return fail(o, HELC_ERR_UNSUPPORTED, "%s holds a single stream; it cannot be modified", fi->name);
    if (!fi->available) return fail(o, HELC_ERR_UNSUPPORTED, "format %s needs %s, which is not installed", fi->name, fi->requires ? fi->requires : "a tool");

    helc_info info;
    helc_status rc = helc_probe(archive, &info);
    if (rc != HELC_OK) return fail(o, rc, "cannot read the archive");
    if (info.encrypted && !o->password) return HELC_ERR_PASSWORD_REQUIRED;

    /* private work area next to the archive (same filesystem => atomic rename) */
    char dircopy[4096];
    snprintf(dircopy, sizeof dircopy, "%s", archive);
    char wd[4300];
    snprintf(wd, sizeof wd, "%s/.helc-upd-XXXXXX", dirname(dircopy));
    if (!mkdtemp(wd)) return fail_errno(o, HELC_ERR_IO, "cannot create a work directory next to", archive);
    char tree[4400], newar[4400];
    snprintf(tree, sizeof tree, "%s/tree", wd);
    snprintf(newar, sizeof newar, "%s/new.archive", wd);
    char **items = NULL;
    int nitems = 0;
    if (mkdir(tree, 0700) != 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot create", tree); goto out; }

    /* 1. unpack (never honour a selection filter here) */
    const char *const *keep_only = o->only;
    int keep_n = o->n_only, keep_ow = o->overwrite;
    o->only = NULL; o->n_only = 0; o->overwrite = 1;
    rc = helc_extract(archive, tree, o, NULL);
    o->only = keep_only; o->n_only = keep_n; o->overwrite = keep_ow;
    if (rc != HELC_OK) goto out;

    pthread_mutex_lock(&walk_mu);
    nftw(tree, chmod_cb, 16, FTW_PHYS);
    pthread_mutex_unlock(&walk_mu);

    /* 2. remove */
    if (n_remove > 0) {
        helc_options sel;
        helc_options_init(&sel);
        sel.only = remove_pats;
        sel.n_only = n_remove;
        pthread_mutex_lock(&walk_mu);
        w_root = tree; w_rootlen = strlen(tree); w_sel = &sel; w_removed = 0;
        nftw(tree, sel_cb, 16, FTW_DEPTH | FTW_PHYS);
        int removed = w_removed;
        pthread_mutex_unlock(&walk_mu);
        if (removed == 0) { rc = fail(o, HELC_ERR_INVALID_ARG, "nothing in the archive matches the paths to remove"); goto out; }
    }

    /* 3. replace same-named top-level entries, then collect inputs */
    for (int i = 0; i < n_add; i++) {
        char cp[4096];
        snprintf(cp, sizeof cp, "%s", add[i]);
        size_t l = strlen(cp);
        while (l > 1 && cp[l - 1] == '/') cp[--l] = 0;
        const char *b = strrchr(cp, '/');
        b = b ? b + 1 : cp;
        struct stat sb;
        if (lstat(add[i], &sb) != 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot access", add[i]); goto out; }
        if (!*b || !strcmp(b, ".") || !strcmp(b, "..")) { rc = fail(o, HELC_ERR_INVALID_ARG, "give a real name, not '%s'", add[i]); goto out; }
        char dst[4500];
        snprintf(dst, sizeof dst, "%s/%s", tree, b);
        if (lstat(dst, &sb) == 0) rm_tree(dst);
    }
    DIR *d = opendir(tree);
    if (!d) { rc = fail_errno(o, HELC_ERR_IO, "cannot read", tree); goto out; }
    struct dirent *de;
    int cap = n_add + 16;
    items = calloc((size_t)cap, sizeof *items);
    if (!items) { closedir(d); rc = HELC_ERR_NOMEM; goto out; }
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (nitems + n_add + 1 >= cap) {
            cap *= 2;
            char **t = realloc(items, (size_t)cap * sizeof *items);
            if (!t) { closedir(d); rc = HELC_ERR_NOMEM; goto out; }
            items = t;
            memset(items + nitems, 0, (size_t)(cap - nitems) * sizeof *items);
        }
        if (asprintf(&items[nitems], "%s/%s", tree, de->d_name) < 0) { items[nitems] = NULL; closedir(d); rc = HELC_ERR_NOMEM; goto out; }
        nitems++;
    }
    closedir(d);
    qsort(items, (size_t)nitems, sizeof *items, cmp_str);
    int ntree = nitems;
    const char **in = calloc((size_t)(ntree + n_add + 1), sizeof *in);
    if (!in) { rc = HELC_ERR_NOMEM; goto out; }
    int nin = 0;
    for (int i = 0; i < ntree; i++) in[nin++] = items[i];
    for (int i = 0; i < n_add; i++) in[nin++] = add[i];
    if (nin == 0) { free(in); rc = fail(o, HELC_ERR_INVALID_ARG, "the archive would be empty"); goto out; }

    /* 4. rebuild with the same format and protection */
    helc_options co = *o;
    co.format = fi->name;
    co.overwrite = 1;
    co.split_size = 0;
    co.recovery = 0;
    co.only = NULL; co.n_only = 0;
    if (!info.encrypted) { co.password = NULL; co.encryption = NULL; }
    else if (wrap) co.encryption = wrap;
    else if (!o->encryption) co.encryption = "auto";
    if (!strcmp(fi->name, "hc")) co.encryption = NULL;
    rc = helc_create(in, nin, newar, &co, st);
    snprintf(o->detail, sizeof o->detail, "%s", co.detail);
    free(in);
    if (rc != HELC_OK) goto out;

    /* 5. recovery record keeps protecting the new file with the same redundancy */
    int pct = o->recovery;
    if (!pct && rs_sidecar_exists(archive)) {
        helc_recovery_info ri;
        memset(&ri, 0, sizeof ri);
        if (helc_recovery_check(archive, &ri, NULL) == HELC_OK && ri.data_shards > 0)
            pct = (ri.parity_shards * 100 + ri.data_shards - 1) / ri.data_shards;
        if (pct < 1) pct = 10;
    }
    struct stat osb;
    mode_t mode = stat(archive, &osb) == 0 ? (osb.st_mode & 07777) : 0644;
    chmod(newar, mode);
    if (rename(newar, archive) != 0) { rc = fail_errno(o, HELC_ERR_IO, "cannot replace", archive); goto out; }
    if (pct > 0) {
        helc_options po;
        helc_options_init(&po);
        rc = helc_protect(archive, pct, &po);
        if (rc != HELC_OK) snprintf(o->detail, sizeof o->detail, "archive updated, but the recovery record failed: %.400s", po.detail);
    }
    {
        struct stat nsb;
        if (stat(archive, &nsb) == 0) st->archive_bytes = (uint64_t)nsb.st_size;
    }
out:
    for (int i = 0; items && i < nitems; i++) free(items[i]);
    free(items);
    rm_tree(wd);
    return rc;
}
