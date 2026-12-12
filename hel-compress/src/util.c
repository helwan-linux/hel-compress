#include "internal.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <unistd.h>

int hbuf_reserve(hbuf *b, size_t n)
{
    if (n <= b->cap) return 0;
    size_t nc = b->cap ? b->cap : 256;
    while (nc < n) {
        if (nc > SIZE_MAX / 2) { nc = n; break; }
        nc *= 2;
    }
    uint8_t *np = realloc(b->p, nc);
    if (!np) return -1;
    b->p = np;
    b->cap = nc;
    return 0;
}

void hbuf_free(hbuf *b)
{
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
}

helc_status fail(helc_options *o, helc_status s, const char *fmt, ...)
{
    if (o) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(o->detail, sizeof o->detail, fmt, ap);
        va_end(ap);
    }
    return s;
}

helc_status fail_errno(helc_options *o, helc_status s, const char *what, const char *path)
{
    int e = errno;
    if (o) {
        if (path)
            snprintf(o->detail, sizeof o->detail, "%s: %s: %s", what, path, strerror(e));
        else
            snprintf(o->detail, sizeof o->detail, "%s: %s", what, strerror(e));
    }
    return s;
}

void helc_options_init(helc_options *o)
{
    memset(o, 0, sizeof *o);
    o->algo = HELC_ALGO_ZSTD;
    o->smart_store = 1;
    o->solid = 1;
    o->kdf = HELC_KDF_MODERATE;
}

const char *helc_strerror(helc_status s)
{
    switch (s) {
    case HELC_OK:                    return "success";
    case HELC_ERR_INVALID_ARG:       return "invalid argument";
    case HELC_ERR_NOMEM:             return "out of memory";
    case HELC_ERR_IO:                return "I/O error";
    case HELC_ERR_EXISTS:            return "output already exists";
    case HELC_ERR_FORMAT:            return "not a supported archive";
    case HELC_ERR_UNSUPPORTED:       return "unsupported archive version";
    case HELC_ERR_CORRUPT:           return "archive is corrupt";
    case HELC_ERR_TRUNCATED:         return "archive is truncated";
    case HELC_ERR_PASSWORD_REQUIRED: return "password required";
    case HELC_ERR_BAD_PASSWORD:      return "wrong password";
    case HELC_ERR_UNSAFE_PATH:       return "unsafe path in archive";
    case HELC_ERR_LIMIT:             return "size limit exceeded";
    case HELC_ERR_CRYPTO:            return "cryptography error";
    case HELC_ERR_CANCELLED:         return "cancelled";
    }
    return "unknown error";
}

static const struct { const char *name; helc_algo a; } algo_names[] = {
    { "store", HELC_ALGO_STORE },   { "none", HELC_ALGO_STORE },
    { "zstd", HELC_ALGO_ZSTD },     { "zstandard", HELC_ALGO_ZSTD },
    { "deflate", HELC_ALGO_DEFLATE }, { "zlib", HELC_ALGO_DEFLATE },
    { "bzip2", HELC_ALGO_BZIP2 },   { "bz2", HELC_ALGO_BZIP2 },
    { "xz", HELC_ALGO_XZ },         { "lzma2", HELC_ALGO_XZ },
    { "lzma", HELC_ALGO_LZMA },     { "lzma1", HELC_ALGO_LZMA },
    { "ppmd", HELC_ALGO_PPMD },     { "auto", HELC_ALGO_AUTO },
};

const char *helc_algo_name(helc_algo a)
{
    switch (a) {
    case HELC_ALGO_STORE:   return "store";
    case HELC_ALGO_ZSTD:    return "zstd";
    case HELC_ALGO_DEFLATE: return "deflate";
    case HELC_ALGO_BZIP2:   return "bzip2";
    case HELC_ALGO_XZ:      return "xz";
    case HELC_ALGO_LZMA:    return "lzma";
    case HELC_ALGO_PPMD:    return "ppmd";
    case HELC_ALGO_AUTO:    return "auto";
    }
    return "?";
}

int helc_algo_from_name(const char *name, helc_algo *out)
{
    for (size_t i = 0; i < sizeof algo_names / sizeof *algo_names; i++)
        if (!strcasecmp(name, algo_names[i].name)) { *out = algo_names[i].a; return 0; }
    return -1;
}

int helc_path_is_safe(const char *path, size_t len)
{
    if (len == 0 || path[0] == '/') return 0;
    if (memchr(path, 0, len)) return 0;
    int real = 0;
    size_t i = 0;
    while (i < len) {
        size_t j = i;
        while (j < len && path[j] != '/') j++;
        size_t cl = j - i;
        if (cl == 2 && path[i] == '.' && path[i + 1] == '.') return 0;
        if (cl > 0 && !(cl == 1 && path[i] == '.')) real = 1;
        i = j + 1;
    }
    return real;
}

int helc_has_compressed_ext(const char *path)
{
    static const char *const exts[] = {
        "jpg", "jpeg", "png", "gif", "webp", "heic", "avif", "jxl",
        "mp3", "aac", "m4a", "ogg", "oga", "opus", "flac", "wma",
        "mp4", "m4v", "mkv", "webm", "avi", "mov", "wmv", "flv",
        "zip", "gz", "tgz", "bz2", "xz", "zst", "7z", "rar", "lz4", "lzma", "br",
        "jar", "apk", "deb", "rpm", "docx", "xlsx", "pptx", "odt", "ods", "odp",
        "epub", "woff2", "hc", NULL };
    const char *dot = strrchr(path, '.');
    const char *slash = strrchr(path, '/');
    if (!dot || (slash && dot < slash) || !dot[1]) return 0;
    char ext[8];
    size_t n = strlen(dot + 1);
    if (n >= sizeof ext) return 0;
    for (size_t i = 0; i < n; i++) ext[i] = (char)tolower((unsigned char)dot[1 + i]);
    ext[n] = 0;
    for (int i = 0; exts[i]; i++)
        if (!strcmp(ext, exts[i])) return 1;
    return 0;
}

int helc_default_threads(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 1;
    if (n > 16) n = 16;
    return (int)n;
}

uint64_t helc_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* libarchive and the external tools convert file names through the locale; in a "C"
 * locale non-ASCII (Arabic...) names would be lost, so make sure LC_CTYPE is UTF-8. */
#include <langinfo.h>
#include <locale.h>
#include <strings.h>
int helc_codeset_is_utf8(void)
{
    const char *cs = nl_langinfo(CODESET);
    return cs && (!strcasecmp(cs, "UTF-8") || !strcasecmp(cs, "UTF8"));
}

void helc_utf8_locale(void)
{
    if (helc_codeset_is_utf8()) return;
    if (!setlocale(LC_CTYPE, "C.UTF-8")) setlocale(LC_CTYPE, "en_US.UTF-8");
}

#include <fnmatch.h>
int helc_only_match(const helc_options *o, const char *path)
{
    if (!o || o->n_only <= 0 || !o->only) return 1;
    while (path[0] == '.' && path[1] == '/') path += 2;
    size_t n = strlen(path);
    for (int i = 0; i < o->n_only; i++) {
        const char *pat = o->only[i];
        if (!pat) continue;
        while (pat[0] == '.' && pat[1] == '/') pat += 2;
        char pb[1024];
        snprintf(pb, sizeof pb, "%s", pat);
        size_t pl = strlen(pb);
        while (pl > 1 && pb[pl - 1] == '/') pb[--pl] = 0;
        /* the path itself or any parent directory of it may match */
        for (size_t k = 1; k <= n; k++) {
            if (k != n && path[k] != '/') continue;
            char pre[1024];
            if (k >= sizeof pre) break;
            memcpy(pre, path, k);
            pre[k] = 0;
            if (fnmatch(pb, pre, 0) == 0) return 1;
        }
    }
    return 0;
}
