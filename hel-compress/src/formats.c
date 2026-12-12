/*
 * formats.c - the table of archive/compression formats hel-compress can create,
 * and the table of encryption methods. Lookup by name, alias or file name.
 */
#include "internal.h"

#include <strings.h>

#define E_ZIP (HELC_ENC_ZIPCRYPT | HELC_ENC_AES128 | HELC_ENC_AES256)
#define E_ANY (HELC_ENC_SEAL | HELC_ENC_GPG)

#define F(n, e, d, enc, fixed, req) { n, e, d, enc, fixed, 0, req }

static fmt_t formats[] = {
    /* native */
    { F("hc", ".hc", "Helwan Compress (zstd/xz/deflate/bzip2, parallel, authenticated encryption)", HELC_ENC_NATIVE, 0, NULL),
      "", IMPL_NATIVE, NULL, NULL, NULL },
    /* common archives */
    { F("zip", ".zip", "ZIP (deflate or store; password: ZipCrypt / AES-128 / AES-256)", E_ZIP | E_ANY, 0, NULL),
      "", IMPL_LA, "zip", NULL, NULL },
    { F("7z", ".7z", "7-Zip (LZMA2, LZMA, PPMd, bzip2, deflate; AES-256 needs the 7z program)", HELC_ENC_AES256 | E_ANY, 0, NULL),
      "", IMPL_LA, "7z", NULL, NULL },
    { F("rar", ".rar", "RAR 5 (needs the rar program; password: AES-256, names hidden)", HELC_ENC_AES256 | E_ANY, 0, "rar"),
      "", IMPL_RAR, NULL, NULL, "rar" },
    { F("squashfs", ".squashfs", "SquashFS read-only filesystem image (needs mksquashfs)", E_ANY, 0, "mksquashfs"),
      ".sfs", IMPL_SQFS, NULL, NULL, "mksquashfs" },
    /* tar family */
    { F("tar", ".tar", "tar (no compression)", E_ANY, 1, NULL), "", IMPL_LA, "tar", NULL, NULL },
    { F("tar.gz", ".tar.gz", "tar + gzip", E_ANY, 1, NULL), ".tgz", IMPL_LA, "tar", "gzip", NULL },
    { F("tar.bz2", ".tar.bz2", "tar + bzip2", E_ANY, 1, NULL), ".tbz2 .tbz .tb2", IMPL_LA, "tar", "bzip2", NULL },
    { F("tar.xz", ".tar.xz", "tar + xz", E_ANY, 1, NULL), ".txz", IMPL_LA, "tar", "xz", NULL },
    { F("tar.lzma", ".tar.lzma", "tar + lzma (legacy)", E_ANY, 1, NULL), ".tlz", IMPL_LA, "tar", "lzma", NULL },
    { F("tar.zst", ".tar.zst", "tar + zstd", E_ANY, 1, NULL), ".tzst .tar.zstd", IMPL_LA, "tar", "zstd", NULL },
    { F("tar.lz4", ".tar.lz4", "tar + lz4 (very fast)", E_ANY, 1, NULL), ".tlz4", IMPL_LA, "tar", "lz4", NULL },
    { F("tar.lz", ".tar.lz", "tar + lzip", E_ANY, 1, NULL), "", IMPL_LA, "tar", "lzip", NULL },
    { F("tar.lzo", ".tar.lzo", "tar + lzop (needs lzop)", E_ANY, 1, "lzop"), ".tzo", IMPL_LA, "tar", "lzop", "lzop" },
    { F("tar.Z", ".tar.Z", "tar + compress (classic Unix)", E_ANY, 1, NULL), ".taz", IMPL_LA, "tar", "compress", NULL },
    { F("tar.lrz", ".tar.lrz", "tar + lrzip (needs lrzip)", E_ANY, 1, "lrzip"), ".tlrz", IMPL_TARBR, "tar", NULL, "lrzip" },
    { F("tar.br", ".tar.br", "tar + brotli (built in)", E_ANY, 1, "brotli"), ".tbr", IMPL_TARBR, "tar", NULL, "brotli" },
    /* cpio family (initramfs and package payloads) */
    { F("cpio", ".cpio", "cpio newc (no compression)", E_ANY, 1, NULL), "", IMPL_LA, "cpio", NULL, NULL },
    { F("cpio.gz", ".cpio.gz", "cpio + gzip", E_ANY, 1, NULL), "", IMPL_LA, "cpio", "gzip", NULL },
    { F("cpio.bz2", ".cpio.bz2", "cpio + bzip2", E_ANY, 1, NULL), "", IMPL_LA, "cpio", "bzip2", NULL },
    { F("cpio.xz", ".cpio.xz", "cpio + xz", E_ANY, 1, NULL), "", IMPL_LA, "cpio", "xz", NULL },
    { F("cpio.zst", ".cpio.zst", "cpio + zstd", E_ANY, 1, NULL), "", IMPL_LA, "cpio", "zstd", NULL },
    { F("cpio.lz4", ".cpio.lz4", "cpio + lz4", E_ANY, 1, NULL), "", IMPL_LA, "cpio", "lz4", NULL },
    /* other containers */
    { F("xar", ".xar", "XAR (needs libarchive built with libxml2)", E_ANY, 1, NULL), "", IMPL_LA, "xar", NULL, NULL },
    { F("iso", ".iso", "ISO 9660 image (Rock Ridge + Joliet)", E_ANY, 1, NULL), "", IMPL_LA, "iso", NULL, NULL },
    { F("shar", ".shar", "shell archive (text, unpack with sh)", E_ANY, 1, NULL), "", IMPL_LA, "shar", NULL, NULL },
    { F("ar", ".a", "ar (files only, no folders)", E_ANY, 1, NULL), ".ar", IMPL_LA, "ar", NULL, NULL },
    /* single-file compressors */
    { F("gz", ".gz", "gzip, one file", E_ANY, 1, NULL), "", IMPL_RAW, "raw", "gzip", NULL },
    { F("bz2", ".bz2", "bzip2, one file", E_ANY, 1, NULL), "", IMPL_RAW, "raw", "bzip2", NULL },
    { F("xz", ".xz", "xz, one file", E_ANY, 1, NULL), "", IMPL_RAW, "raw", "xz", NULL },
    { F("lzma", ".lzma", "lzma, one file (legacy)", E_ANY, 1, NULL), "", IMPL_RAW, "raw", "lzma", NULL },
    { F("zst", ".zst", "zstd, one file", E_ANY, 1, NULL), ".zstd", IMPL_RAW, "raw", "zstd", NULL },
    { F("lz4", ".lz4", "lz4, one file", E_ANY, 1, NULL), "", IMPL_RAW, "raw", "lz4", NULL },
    { F("lz", ".lz", "lzip, one file", E_ANY, 1, NULL), "", IMPL_RAW, "raw", "lzip", NULL },
    { F("lzo", ".lzo", "lzop, one file (needs lzop)", E_ANY, 1, "lzop"), "", IMPL_RAW, "raw", "lzop", "lzop" },
    { F("Z", ".Z", "compress, one file (classic Unix)", E_ANY, 1, NULL), "", IMPL_RAW, "raw", "compress", NULL },
    { F("lrz", ".lrz", "lrzip, one file (needs lrzip)", E_ANY, 1, "lrzip"), "", IMPL_BR, NULL, NULL, "lrzip" },
    { F("br", ".br", "brotli, one file (built in)", E_ANY, 1, "brotli"), "", IMPL_BR, NULL, NULL, "brotli" },
};
#define NFMT ((int)(sizeof formats / sizeof *formats))

static helc_encryption_info encs[] = {
    { "native",   "hc only: Argon2id + XChaCha20-Poly1305, names hidden", HELC_ENC_NATIVE, 1, NULL },
    { "aes256",   "zip: WinZip AES-256; 7z/rar: AES-256 with hidden names (needs 7z/rar program)", HELC_ENC_AES256, 1, NULL },
    { "aes128",   "zip: WinZip AES-128", HELC_ENC_AES128, 1, NULL },
    { "zipcrypt", "zip: legacy ZipCrypt (weak; only for old unzip tools)", HELC_ENC_ZIPCRYPT, 1, NULL },
    { "seal",     "any format: wrapped into a .hce file (Argon2id + XChaCha20-Poly1305)", HELC_ENC_SEAL, 1, NULL },
    { "gpg",      "any format: OpenPGP symmetric AES-256 through gpg (.gpg)", HELC_ENC_GPG, 1, "gpg" },
};

static int ext_match(const char *path, const char *ext)
{
    size_t n = strlen(path), e = strlen(ext);
    return n > e && !strcasecmp(path + n - e, ext);
}

static void refresh(fmt_t *f)
{
    f->pub.available = 1;
    if (f->prog && !tool_exists(f->prog) && !(!strcmp(f->prog, "brotli") && brotli_native())) f->pub.available = 0;
}

int helc_format_count(void) { return NFMT; }

const helc_format_info *helc_format_at(int i)
{
    if (i < 0 || i >= NFMT) return NULL;
    refresh(&formats[i]);
    return &formats[i].pub;
}

const fmt_t *fmt_lookup(const char *s)
{
    if (!s || !*s) return NULL;
    const char *bare = s[0] == '.' ? s + 1 : s;
    for (int i = 0; i < NFMT; i++) {
        fmt_t *f = &formats[i];
        if (!strcasecmp(bare, f->pub.name)) { refresh(f); return f; }
        if (!strcasecmp(s, f->pub.ext)) { refresh(f); return f; }
        /* aliases */
        const char *p = f->aliases;
        while (p && *p) {
            while (*p == ' ') p++;
            const char *q = p;
            while (*q && *q != ' ') q++;
            size_t l = (size_t)(q - p);
            if (l && strlen(s) == l && !strncasecmp(s, p, l)) { refresh(f); return f; }
            if (l > 1 && strlen(bare) == l - 1 && !strncasecmp(bare, p + 1, l - 1)) { refresh(f); return f; }
            p = q;
        }
    }
    return NULL;
}

const helc_format_info *helc_format_find(const char *s)
{
    const fmt_t *f = fmt_lookup(s);
    return f ? &f->pub : NULL;
}

const helc_format_info *helc_format_for_filename(const char *path)
{
    if (!path) return NULL;
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const fmt_t *best = NULL;
    size_t bestlen = 0;
    for (int i = 0; i < NFMT; i++) {
        const fmt_t *f = &formats[i];
        if (ext_match(base, f->pub.ext) && strlen(f->pub.ext) > bestlen) { best = f; bestlen = strlen(f->pub.ext); }
        const char *p = f->aliases;
        while (p && *p) {
            while (*p == ' ') p++;
            const char *q = p;
            while (*q && *q != ' ') q++;
            size_t l = (size_t)(q - p);
            if (l > 1) {
                char tmp[32];
                if (l < sizeof tmp) {
                    memcpy(tmp, p, l);
                    tmp[l] = 0;
                    if (ext_match(base, tmp) && l > bestlen) { best = f; bestlen = l; }
                }
            }
            p = q;
        }
    }
    if (!best) return NULL;
    refresh((fmt_t *)best);
    return &best->pub;
}

int helc_encryption_count(void) { return (int)(sizeof encs / sizeof *encs); }

const helc_encryption_info *helc_encryption_at(int i)
{
    if (i < 0 || i >= helc_encryption_count()) return NULL;
    helc_encryption_info *e = &encs[i];
    e->available = !e->requires || tool_exists(e->requires);
    return e;
}

/* Picks the method for (format, requested name, password present).
 * *flag = 0 means "no encryption". Returns 0 or -1 (with the reason unspecified: caller reports). */
int helc_encryption_resolve(const fmt_t *f, const char *name, int have_password, unsigned *flag)
{
    *flag = 0;
    int is_auto = !name || !*name || !strcasecmp(name, "auto");
    if (!have_password) return is_auto ? 0 : -1;
    unsigned want = 0;
    if (is_auto) {
        if (f->impl == IMPL_NATIVE) want = HELC_ENC_NATIVE;
        else if (!strcmp(f->pub.name, "zip") || !strcmp(f->pub.name, "7z") || !strcmp(f->pub.name, "rar")) want = HELC_ENC_AES256;
        else want = HELC_ENC_SEAL;
    } else {
        for (int i = 0; i < helc_encryption_count(); i++)
            if (!strcasecmp(name, encs[i].name)) want = encs[i].flag;
        if (!want) return -1;
    }
    if (!(f->pub.encryption & want)) return -1;
    *flag = want;
    return 0;
}
