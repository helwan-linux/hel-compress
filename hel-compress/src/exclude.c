/* Exclude patterns (--exclude, --exclude-from, --exclude-vcs, --gitignore).
 *
 * Syntax is gitignore-like:
 *   name        matches any file or folder with that name, at any depth
 *   dir/        only folders
 *   /path       anchored: relative to the input folder (or the .gitignore's folder)
 *   a/b*.o      contains a slash: matched against the path, not just the name
 *   star-star at the start or end: recursive wildcards ("**" + "/x", "x/" + "**")
 *   !pattern    re-include; the last matching pattern wins
 *   # comment   (in files)
 * An excluded folder is never entered. The input names given on the command
 * line are never excluded themselves.
 */
#define _GNU_SOURCE
#include "internal.h"
#include <sys/stat.h>
#include <dirent.h>
#include <fnmatch.h>

typedef struct {
    char *pat;
    char *base;        /* "" = global; else archive path of the folder owning the pattern */
    int neg, dironly, anchored, deep;
} xpat;

struct helc_excl {
    xpat *p;
    size_t n, cap;
    int gitignore;
};

helc_excl *helc_excl_new(void) { return calloc(1, sizeof(helc_excl)); }

void helc_excl_free(helc_excl *x)
{
    if (!x) return;
    for (size_t i = 0; i < x->n; i++) { free(x->p[i].pat); free(x->p[i].base); }
    free(x->p);
    free(x);
}

size_t helc_excl_mark(const helc_excl *x) { return x->n; }

void helc_excl_pop(helc_excl *x, size_t mark)
{
    while (x->n > mark) {
        x->n--;
        free(x->p[x->n].pat);
        free(x->p[x->n].base);
    }
}

int helc_excl_empty(const helc_excl *x) { return !x || (x->n == 0 && !x->gitignore); }
void helc_excl_set_gitignore(helc_excl *x, int on) { x->gitignore = on; }

int helc_excl_add(helc_excl *x, const char *line, const char *base)
{
    char *s = strdup(line);
    if (!s) return -1;
    size_t l = strlen(s);
    while (l && (s[l - 1] == '\n' || s[l - 1] == '\r')) s[--l] = 0;
    while (l && s[l - 1] == ' ' && !(l > 1 && s[l - 2] == '\\')) s[--l] = 0;
    char *t = s;
    xpat pt = {0};
    if (!*t || *t == '#') { free(s); return 0; }
    if (*t == '!') { pt.neg = 1; t++; }
    else if (*t == '\\' && (t[1] == '!' || t[1] == '#')) t++;
    l = strlen(t);
    if (l && t[l - 1] == '/') { pt.dironly = 1; t[--l] = 0; }
    if (*t == '/') { pt.anchored = 1; t++; }
    if (!strncmp(t, "**/", 3)) { pt.deep = 1; t += 3; }
    if (!*t) { free(s); return 0; }
    if (strchr(t, '/')) pt.anchored = 1;
    if (pt.deep) pt.anchored = 0, pt.deep = strchr(t, '/') != NULL;
    pt.pat = strdup(t);
    pt.base = strdup(base ? base : "");
    free(s);
    if (!pt.pat || !pt.base) { free(pt.pat); free(pt.base); return -1; }
    if (x->n == x->cap) {
        size_t nc = x->cap ? x->cap * 2 : 16;
        xpat *np = realloc(x->p, nc * sizeof *np);
        if (!np) { free(pt.pat); free(pt.base); return -1; }
        x->p = np;
        x->cap = nc;
    }
    x->p[x->n++] = pt;
    return 0;
}

int helc_excl_load(helc_excl *x, const char *file, const char *base)
{
    FILE *f = fopen(file, "r");
    if (!f) return -1;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    int rc = 0;
    while ((n = getline(&line, &cap, f)) >= 0)
        if (helc_excl_add(x, line, base) != 0) { rc = -1; break; }
    free(line);
    fclose(f);
    return rc;
}

void helc_excl_add_vcs(helc_excl *x)
{
    static const char *const v[] = { ".git/", ".svn/", ".hg/", ".bzr/", "CVS/", ".gitignore", ".gitattributes", ".gitmodules", ".hgignore", NULL };
    for (int i = 0; v[i]; i++) helc_excl_add(x, v[i], "");
}

static int one_match(const xpat *p, const char *arc, const char *name, int is_dir)
{
    if (p->dironly && !is_dir) return 0;
    const char *rel = arc;
    size_t bl = strlen(p->base);
    if (bl) {
        if (strncmp(arc, p->base, bl) || arc[bl] != '/') return 0;
        rel = arc + bl + 1;
    }
    if (!p->anchored && !p->deep) return fnmatch(p->pat, name, 0) == 0;

    size_t pl = strlen(p->pat);
    /* trailing slash-star-star: everything below */
    if (pl > 3 && !strcmp(p->pat + pl - 3, "/**")) {
        char *pre = strndup(p->pat, pl - 3);
        int m = 0;
        if (pre) {
            for (const char *q = rel; *q && !m; q++) {
                if (q != rel && q[-1] != '/') continue;
                size_t len = (size_t)(strlen(q));
                for (const char *e = q; (e = strchr(e, '/')) != NULL; e++) {
                    char *seg = strndup(q, (size_t)(e - q));
                    if (seg && fnmatch(pre, seg, FNM_PATHNAME) == 0) m = 1;
                    free(seg);
                    if (m) break;
                }
                (void)len;
                if (!p->deep) break;
            }
            free(pre);
        }
        return m;
    }
    if (fnmatch(p->pat, rel, FNM_PATHNAME) == 0) return 1;
    if (p->deep)
        for (const char *q = rel; *q; q++)
            if (*q == '/' && fnmatch(p->pat, q + 1, FNM_PATHNAME) == 0) return 1;
    if (bl == 0 && p->anchored) {        /* command line: also relative to the input name */
        const char *s = strchr(rel, '/');
        if (s && fnmatch(p->pat, s + 1, FNM_PATHNAME) == 0) return 1;
    }
    return 0;
}

int helc_excl_match(const helc_excl *x, const char *arc, int is_dir)
{
    if (!x || x->n == 0) return 0;
    const char *name = strrchr(arc, '/');
    name = name ? name + 1 : arc;
    int r = 0;
    for (size_t i = 0; i < x->n; i++)
        if (one_match(&x->p[i], arc, name, is_dir)) r = !x->p[i].neg;
    return r;
}

/* Walk fspath (shown in the archive as arc). Calls cb for every included entry
 * and, with excluded=1, for each topmost excluded entry (not descended). */
#define XW_MAX_DEPTH 256
static int xwalk(helc_excl *x, const char *fs, const char *arc, int depth,
                 helc_walk_cb cb, void *u)
{
    struct stat st;
    if (depth > XW_MAX_DEPTH || lstat(fs, &st) != 0) return 0;
    int isdir = S_ISDIR(st.st_mode);
    if (depth > 0 && helc_excl_match(x, arc, isdir)) return cb(u, fs, arc, &st, 1);
    int r = cb(u, fs, arc, &st, 0);
    if (r || !isdir) return r;
    DIR *d = opendir(fs);
    if (!d) return 0;
    size_t mark = helc_excl_mark(x);
    if (x->gitignore) {
        char *gi = NULL;
        if (asprintf(&gi, "%s/.gitignore", fs) >= 0) { helc_excl_load(x, gi, arc); free(gi); }
    }
    struct dirent *de;
    while (!r && (de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *cf = NULL, *ca = NULL;
        if (asprintf(&cf, "%s/%s", fs, de->d_name) < 0 || asprintf(&ca, "%s/%s", arc, de->d_name) < 0) {
            free(cf); r = -1; break;
        }
        r = xwalk(x, cf, ca, depth + 1, cb, u);
        free(cf);
        free(ca);
    }
    closedir(d);
    helc_excl_pop(x, mark);
    return r;
}

int helc_excl_walk(helc_excl *x, const char *fs, const char *arc, helc_walk_cb cb, void *u)
{
    return xwalk(x, fs, arc, 0, cb, u);
}

helc_excl *helc_excl_from_options(helc_options *o)
{
    if (!o->n_exclude && !o->n_exclude_from && !o->exclude_vcs && !o->gitignore) return NULL;
    helc_excl *x = helc_excl_new();
    if (!x) return NULL;
    if (o->exclude_vcs) helc_excl_add_vcs(x);
    for (int i = 0; i < o->n_exclude; i++) helc_excl_add(x, o->exclude[i], "");
    for (int i = 0; i < o->n_exclude_from; i++)
        if (helc_excl_load(x, o->exclude_from[i], "") != 0) {
            fail_errno(o, HELC_ERR_IO, "cannot read exclude file", o->exclude_from[i]);
            helc_excl_free(x);
            return NULL;
        }
    helc_excl_set_gitignore(x, o->gitignore);
    return x;
}
