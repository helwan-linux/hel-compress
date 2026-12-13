/* internal.h - private declarations shared by libhelc modules. Not installed. */
#ifndef HELC_INTERNAL_H
#define HELC_INTERNAL_H

#define _GNU_SOURCE
#include "helc.h"

#include <pthread.h>
#include <sodium.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* Format constants (see docs/FORMAT.md)                               */
/* ------------------------------------------------------------------ */
#define HELC_MAGIC        "\x89HELC\r\n\x1a\n"
#define HELC_MAGIC_LEN    8
#define HELC_FORMAT_VER   1
#define HELC_HDR_SIZE     68
#define HELC_FLAG_ENCRYPTED 0x0001u

#define HELC_DEFAULT_CHUNK  (4u * 1024 * 1024)
#define HELC_MIN_CHUNK      4096u
#define HELC_MAX_CHUNK      (256u * 1024 * 1024)
#define HELC_MAX_PATH       4096          /* longest path we create          */
#define HELC_MAX_PATH_READ  65535         /* longest path we accept on read  */
#define HELC_META_SLACK     (2u * 65536 + 256)

enum { FT_META = 1, FT_DATA = 2, FT_END = 3 };
#define META_FIXED_SIZE 34                 /* fixed part of a META record */
#define DATA_HDR_SIZE 10                  /* type + method + rawlen + crc    */

/* ------------------------------------------------------------------ */
/* Little-endian helpers                                               */
/* ------------------------------------------------------------------ */
static inline void put_u16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static inline void put_u32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline void put_u64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline uint16_t get_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t get_u32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = (v << 8) | p[i]; return v; }
static inline uint64_t get_u64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = (v << 8) | p[i]; return v; }

/* ------------------------------------------------------------------ */
/* Growable buffer + error detail helpers (util.c)                     */
/* ------------------------------------------------------------------ */
typedef struct { uint8_t *p; size_t len, cap; } hbuf;

int  hbuf_reserve(hbuf *b, size_t n);     /* 0 ok, -1 nomem; keeps contents */
void hbuf_free(hbuf *b);

helc_status fail(helc_options *o, helc_status s, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
helc_status fail_errno(helc_options *o, helc_status s, const char *what, const char *path);

/* 1 if the relative archive path is safe to extract (no "..", not absolute, no NUL). */
int  helc_path_is_safe(const char *path, size_t len);
int  helc_has_compressed_ext(const char *path);
int  helc_default_threads(void);
int  helc_codeset_is_utf8(void);
void helc_utf8_locale(void);
uint64_t helc_now_ms(void);
/* legacy name encodings (charset.c) */
typedef struct { char cs[16]; } namedec_t;
extern const char *const helc_charsets[];
int helc_valid_utf8(const char *s);
/* returns raw (when already UTF-8) or out filled with the UTF-8 decoding */
const char *helc_decode_name(namedec_t *nd, const char *raw, const char *forced, char *out, size_t cap);
/* 1 if o->only is empty or the archive path is selected by it */
int  helc_only_match(const helc_options *o, const char *path);

/* exclude patterns (exclude.c) */
typedef struct helc_excl helc_excl;
typedef int (*helc_walk_cb)(void *u, const char *fs, const char *arc, const struct stat *st, int excluded);
helc_excl *helc_excl_new(void);
void   helc_excl_free(helc_excl *x);
int    helc_excl_add(helc_excl *x, const char *line, const char *base);
int    helc_excl_load(helc_excl *x, const char *file, const char *base);
void   helc_excl_add_vcs(helc_excl *x);
void   helc_excl_set_gitignore(helc_excl *x, int on);
int    helc_excl_empty(const helc_excl *x);
size_t helc_excl_mark(const helc_excl *x);
void   helc_excl_pop(helc_excl *x, size_t mark);
int    helc_excl_match(const helc_excl *x, const char *arc, int is_dir);
int    helc_excl_walk(helc_excl *x, const char *fs, const char *arc, helc_walk_cb cb, void *u);
/* build from options; NULL when nothing is excluded; sets *err on a bad file */
helc_excl *helc_excl_from_options(helc_options *o);
/* volumes: if path is "x.NNN" of a set with x.001, store "x.001" in out and return 1 */
int  vol_first(const char *path, char *out, size_t cap);
helc_status vol_join_to_fd(const char *first, int fd, helc_options *o);
/* recovery sidecar */
int  rs_sidecar_exists(const char *archive);

/* ------------------------------------------------------------------ */
/* Codecs (codec.c)                                                    */
/* ------------------------------------------------------------------ */
typedef struct codec_tls codec_tls;
codec_tls *codec_tls_new(void);
void       codec_tls_free(codec_tls *t);
size_t     codec_bound(size_t chunk);
int        codec_default_level(int method);
int        codec_clamp_level(int method, int level);
int        codec_compress(codec_tls *t, int method, int level, uint32_t chunk,
                          const uint8_t *in, size_t n, uint8_t *out, size_t cap, size_t *outlen);
int        codec_decompress(codec_tls *t, int method, const uint8_t *in, size_t n,
                            uint8_t *out, size_t expected);

/* ------------------------------------------------------------------ */
/* Container format: header, crypto, frames (format.c)                 */
/* ------------------------------------------------------------------ */
typedef struct {
    uint16_t version, flags;
    uint32_t chunk_size, kdf_ops, kdf_mem_kib;
    uint8_t  salt[16];
    uint8_t  ss[crypto_secretstream_xchacha20poly1305_HEADERBYTES];
} hdr_t;

void        hdr_encode(const hdr_t *h, uint8_t out[HELC_HDR_SIZE]);
helc_status hdr_decode(const uint8_t in[HELC_HDR_SIZE], hdr_t *h);

typedef struct {
    int enabled;
    int first;
    unsigned char key[crypto_secretstream_xchacha20poly1305_KEYBYTES];
    crypto_secretstream_xchacha20poly1305_state st;
    uint8_t hdr_ad[HELC_HDR_SIZE];
} crypt_t;

helc_status crypt_setup_encrypt(crypt_t *c, const char *pw, helc_kdf kdf, hdr_t *h);
helc_status crypt_setup_decrypt(crypt_t *c, const char *pw, const hdr_t *h);
void        crypt_wipe(crypt_t *c);

helc_status frame_write(FILE *f, crypt_t *c, hbuf *scratch,
                        const uint8_t *body, size_t n, int final);
/* skip_data: for unencrypted archives, seek over DATA frames (body->len = 0). */
helc_status frame_read(FILE *f, crypt_t *c, size_t max_body, hbuf *body,
                       hbuf *scratch, int skip_data, int *is_final);

/* Reader: open + validate header + set up decryption. */
typedef struct {
    FILE    *f;
    hdr_t    hdr;
    crypt_t  cr;
    hbuf     scratch;
    uint64_t file_size;
    size_t   max_body;
} rd_t;

helc_status rd_open(rd_t *r, const char *path, const char *password, helc_options *o);
void        rd_close(rd_t *r);
/* Reads next frame. On success *final is 1 if this was the END frame, in which
 * case trailing bytes are rejected. */
helc_status rd_next(rd_t *r, hbuf *body, int skip_data, int *final);

/* META frame (de)serialisation */
typedef struct {
    int         kind;
    uint32_t    mode;
    int64_t     mtime_sec;
    uint32_t    mtime_nsec;
    uint64_t    size;
    const char *path;     /* NUL-terminated copy lives inside the frame buffer */
    uint32_t    path_len;
    const char *link;
    uint32_t    link_len;
} meta_t;

helc_status meta_encode(hbuf *out, const meta_t *m);
helc_status meta_decode(hbuf *body, meta_t *m);  /* NUL-terminates strings in place */

/* ------------------------------------------------------------------ */
/* Ordered parallel pipeline (pipeline.c)                              */
/* ------------------------------------------------------------------ */
typedef struct plslot {
    int      state;
    uint64_t seq;
    int      type;           /* FT_* */
    hbuf     in, out;        /* work buffers owned by the slot            */
    hbuf     name;           /* entry name for progress display           */
    uint64_t raw;            /* uncompressed bytes this slot represents   */
    int      force_store;
    int      aux;            /* free for the user (e.g. entry kind)       */
} plslot;

typedef struct pipeline pipeline;
typedef void (*pl_work_fn)(void *ctx, plslot *s, int tid);
typedef helc_status (*pl_sink_fn)(void *ctx, plslot *s);

pipeline   *pl_new(int nworkers, pl_work_fn work, pl_sink_fn sink, void *ctx);
plslot     *pl_acquire(pipeline *p);              /* NULL once the pipeline failed */
void        pl_submit(pipeline *p, plslot *s);
void        pl_fail(pipeline *p, helc_status st);
helc_status pl_error(pipeline *p);
helc_status pl_finish(pipeline *p);               /* drains, joins, frees */

/* ------------------------------------------------------------------ */
/* Safe filesystem writer (fsx.c)                                      */
/* ------------------------------------------------------------------ */
typedef struct fsx fsx;
fsx *fsx_open(const char *dir, int overwrite, int *err);
void fsx_close(fsx *x);
/* All functions below return 0 on success, -1 on error (errno set).
 * fsx_create and fsx_symlink return 1 when skipped because the target exists. */
int  fsx_mkdir(fsx *x, const char *rel);
int  fsx_create(fsx *x, const char *rel, int *fd_out);
int  fsx_symlink(fsx *x, const char *rel, const char *target);
int  fsx_finish_file(fsx *x, int fd, uint32_t mode, int64_t mtime_sec, uint32_t mtime_nsec);
int  fsx_finish_dir(fsx *x, const char *rel, uint32_t mode, int64_t mtime_sec, uint32_t mtime_nsec);
int  fsx_set_symlink_time(fsx *x, const char *rel, int64_t mtime_sec, uint32_t mtime_nsec);

/* Deferred directory metadata (applied children-first at the end). */
typedef struct { char *path; uint32_t mode; int64_t mt; uint32_t mt_ns; } dirmeta_t;
typedef struct { dirmeta_t *v; size_t n, cap; } dirlist_t;
int  dirlist_add(dirlist_t *d, const char *path, uint32_t mode, int64_t mt, uint32_t mt_ns);
void dirlist_apply(dirlist_t *d, fsx *x);
void dirlist_free(dirlist_t *d);

/* ------------------------------------------------------------------ */
/* Foreign formats via libarchive (foreign.c)                          */
/* ------------------------------------------------------------------ */
typedef enum { FOREIGN_LIST, FOREIGN_EXTRACT, FOREIGN_TEST } foreign_mode;
typedef foreign_mode foreign_mode_t;
helc_status foreign_run(foreign_mode mode, const char *path, const char *outdir,
                        helc_options *o, helc_list_cb cb, void *user, helc_stats *st);
helc_status foreign_probe(const char *path);


/* ------------------------------------------------------------------ */
/* Format table (formats.c)                                            */
/* ------------------------------------------------------------------ */
typedef enum { IMPL_NATIVE, IMPL_LA, IMPL_RAW, IMPL_RAR, IMPL_SQFS, IMPL_BR, IMPL_TARBR } fmt_impl;
typedef struct {
    helc_format_info pub;
    const char *aliases;     /* extra extensions, space separated, with dots */
    fmt_impl    impl;
    const char *base;        /* libarchive container: tar zip 7z cpio xar iso shar ar raw */
    const char *filter;      /* libarchive filter: gzip bzip2 xz lzma zstd lz4 lzip lzop compress lrzip */
    const char *prog;        /* external program needed (filter or whole format) */
} fmt_t;
const fmt_t *fmt_lookup(const char *name_or_ext);     /* internal view of helc_format_find */
int          helc_encryption_resolve(const fmt_t *f, const char *name, int have_password, unsigned *flag);

/* ------------------------------------------------------------------ */
/* External programs (ext.c)                                           */
/* ------------------------------------------------------------------ */
char       *tool_find(const char *const *names);         /* malloc'd absolute path or NULL */
int         tool_exists(const char *name);
helc_status tool_run(const char *const *argv, const char *cwd, const char *stdin_data,
                     helc_options *o, const char *label, char *err, size_t errcap, int *exit_code);
int         brotli_native(void);
helc_status brotli_compress_file(const char *in, const char *out, int level, helc_options *o);
helc_status brotli_decompress_to_fd(const char *in, int out_fd, helc_options *o);
/* gpg symmetric wrappers */
helc_status gpg_encrypt(const char *in, const char *out, const char *pw, helc_options *o);
helc_status gpg_decrypt_to_fd(const char *in, int out_fd, const char *pw, helc_options *o);
/* encrypted 7z / rar through 7z(1) / unrar(1) */
int         ext_archive_encrypted(const char *path);     /* 1 if libarchive cannot read it because of encryption */
int         ext_is_7z_or_rar(const char *path);
int         ext_is_squashfs(const char *path);
helc_status br_decompress_to_fd(const char *in, int out_fd, helc_options *o);
helc_status ext_run(foreign_mode_t mode, const char *path, const char *outdir, helc_options *o,
                    helc_list_cb cb, void *user, helc_stats *st);
int         anon_tmpfile(void);                          /* unlinked temp file, or -1 */

/* ------------------------------------------------------------------ */
/* .hce wrapper (seal.c)                                               */
/* ------------------------------------------------------------------ */
int         seal_is_sealed(const char *path);
helc_status seal_encrypt(const char *in, const char *out, const char *pw, helc_kdf kdf, helc_options *o);
helc_status seal_decrypt_to_fd(const char *in, int out_fd, const char *pw, helc_options *o);

/* ------------------------------------------------------------------ */
/* Non-native archive creation (writer.c)                              */
/* ------------------------------------------------------------------ */
helc_status writer_create(const fmt_t *f, const char *const *inputs, int n, const char *output,
                          helc_options *o, helc_stats *st);

#endif /* HELC_INTERNAL_H */
