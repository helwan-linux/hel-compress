/*
 * helc.h - public API of libhelc (Helwan Compress core library)
 *
 * Threading: every call is self-contained and may run concurrently with other
 * calls on different archives. The progress callback is invoked from an
 * internal worker thread, NOT from the thread that called the API function.
 */
#ifndef HELC_H
#define HELC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HELC_VERSION_STRING "2.0.0"

typedef enum {
    HELC_OK = 0,
    HELC_ERR_INVALID_ARG,      /* bad arguments / options                     */
    HELC_ERR_NOMEM,            /* allocation failed                           */
    HELC_ERR_IO,               /* I/O error (see detail / errno text)         */
    HELC_ERR_EXISTS,           /* output exists and overwrite not requested   */
    HELC_ERR_FORMAT,           /* not an archive we understand                */
    HELC_ERR_UNSUPPORTED,      /* archive from a newer/unknown format version */
    HELC_ERR_CORRUPT,          /* checksum mismatch or malformed data         */
    HELC_ERR_TRUNCATED,        /* archive ends early                          */
    HELC_ERR_PASSWORD_REQUIRED,
    HELC_ERR_BAD_PASSWORD,
    HELC_ERR_UNSAFE_PATH,      /* entry tries to escape the output directory  */
    HELC_ERR_LIMIT,            /* configured size limit exceeded              */
    HELC_ERR_CRYPTO,           /* crypto library failure                      */
    HELC_ERR_CANCELLED         /* progress callback asked to stop             */
} helc_status;

typedef enum {
    HELC_ALGO_STORE   = 0,
    HELC_ALGO_ZSTD    = 1,
    HELC_ALGO_DEFLATE = 2,
    HELC_ALGO_BZIP2   = 3,
    HELC_ALGO_XZ      = 4
} helc_algo;

typedef enum {
    HELC_KDF_INTERACTIVE = 0,  /* Argon2id  64 MiB, ~0.1-0.3 s */
    HELC_KDF_MODERATE    = 1,  /* Argon2id 256 MiB, ~1 s (default) */
    HELC_KDF_SENSITIVE   = 2   /* Argon2id   1 GiB, ~4 s */
} helc_kdf;

typedef struct {
    uint64_t    done;      /* create: uncompressed bytes processed;         */
                           /* extract/test: archive bytes consumed          */
    uint64_t    total;     /* matching total (0 if unknown)                 */
    const char *current;   /* archive path of the entry being processed    */
} helc_progress;

/* Return non-zero to cancel the operation (-> HELC_ERR_CANCELLED). */
typedef int (*helc_progress_cb)(const helc_progress *p, void *user);

typedef struct {
    /* compression */
    helc_algo algo;          /* default: HELC_ALGO_ZSTD                    */
    int       level;         /* 0 = algorithm default                      */
    int       threads;       /* 0 = auto (number of CPUs, max 16)          */
    uint32_t  chunk_size;    /* 0 = default (4 MiB); 4 KiB .. 256 MiB      */
    int       smart_store;   /* 1 = do not recompress known-compressed files (jpg, mp4, zip...) */
    int       solid;         /* 1 (default) = pack consecutive files into shared blocks: much better
                                ratio for many small files. 0 = every file starts a new block. */
    /* encryption (create) / decryption (extract, list, test) */
    const char *password;    /* NULL = none                                */
    helc_kdf    kdf;
    /* extraction */
    int       overwrite;     /* 1 = replace existing files / output archive */
    uint64_t  max_bytes;     /* 0 = unlimited; abort if output grows beyond */
    /* callbacks */
    helc_progress_cb progress;
    void            *user;
    /* out: human readable detail for the last error (path, errno text...) */
    char      detail[512];
} helc_options;

typedef struct {
    uint64_t files, dirs, symlinks;
    uint64_t skipped;        /* entries skipped (exists / unsupported type) */
    uint64_t raw_bytes;      /* total uncompressed bytes                    */
    uint64_t archive_bytes;  /* size of the archive file                    */
} helc_stats;

typedef enum { HELC_ENTRY_FILE = 1, HELC_ENTRY_DIR = 2, HELC_ENTRY_SYMLINK = 3 } helc_entry_kind;

typedef struct {
    const char     *path;
    helc_entry_kind kind;
    uint32_t        mode;
    int64_t         mtime;
    uint64_t        size;
    const char     *link;    /* symlink target, else NULL */
} helc_entry;

/* Return non-zero to stop listing early (not an error). */
typedef int (*helc_list_cb)(const helc_entry *e, void *user);

typedef struct {
    int      is_native;      /* 1 = .hc archive, 0 = foreign (zip/tar/7z/...) */
    int      encrypted;      /* only known for native archives              */
    uint32_t version;
    uint32_t chunk_size;
} helc_info;

void        helc_options_init(helc_options *o);
const char *helc_strerror(helc_status s);
const char *helc_algo_name(helc_algo a);
int         helc_algo_from_name(const char *name, helc_algo *out); /* 0 on success */

/* Create a native .hc archive from files/directories. */
helc_status helc_create(const char *const *inputs, int n_inputs, const char *output,
                        helc_options *o, helc_stats *st);

/* Extract any supported archive (.hc natively; zip/tar/7z/rar/... via libarchive). */
helc_status helc_extract(const char *archive, const char *outdir,
                         helc_options *o, helc_stats *st);

/* Fully verify an archive (decompress + check every checksum) without writing. */
helc_status helc_test(const char *archive, helc_options *o, helc_stats *st);

helc_status helc_list(const char *archive, helc_options *o,
                      helc_list_cb cb, void *user, helc_stats *st);

/* Cheap inspection: format, encryption flag. */
helc_status helc_probe(const char *archive, helc_info *info);

#ifdef __cplusplus
}
#endif
#endif /* HELC_H */
