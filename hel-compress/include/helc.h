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

#define HELC_VERSION_STRING "2.3.0"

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
    HELC_ALGO_AUTO    = -1,    /* use the default of the chosen format         */
    HELC_ALGO_STORE   = 0,
    HELC_ALGO_ZSTD    = 1,
    HELC_ALGO_DEFLATE = 2,
    HELC_ALGO_BZIP2   = 3,
    HELC_ALGO_XZ      = 4,     /* .hc: xz;  7z: LZMA2                          */
    HELC_ALGO_LZMA    = 5,     /* 7z only: LZMA1                               */
    HELC_ALGO_PPMD    = 6      /* 7z only: PPMd                                */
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
    uint32_t  chunk_size;    /* 0 = default (4 MiB, 16 MiB for xz); 4 KiB .. 256 MiB      */
    int       smart_store;   /* 1 = do not recompress known-compressed files (jpg, mp4, zip...) */
    int       solid;         /* 1 (default) = pack consecutive files into shared blocks: much better
                                ratio for many small files. 0 = every file starts a new block. */
    /* encryption (create) / decryption (extract, list, test) */
    const char *password;    /* NULL = none                                */
    helc_kdf    kdf;
    /* output format / encryption method (create). NULL = "hc" / "auto".
     * See helc_format_at() for the list and helc_encryption_at() for methods. */
    const char *format;      /* "hc", "zip", "7z", "tar.zst", "gz", "rar", ...  */
    const char *encryption;  /* "auto", "aes256", "aes128", "zipcrypt", "seal", "gpg" */
    /* names in old archives: "" / NULL = guess (UTF-8 first, then CP1256, CP720, CP437 ...), or a charset name */
    const char *charset;
    /* create: post-processing */
    uint64_t  split_size;    /* >0: cut the finished archive into parts of this many bytes (.001, .002 ...) */
    int       recovery;      /* >0: write a recovery record (name.hcr) holding this percent of parity */
    /* extract / list: restrict to these archive paths (exact path, directory prefix or glob) */
    const char *const *only;
    int       n_only;
    /* create: leave these out (gitignore-like patterns, see docs) */
    const char *const *exclude;      int n_exclude;
    const char *const *exclude_from; int n_exclude_from;   /* files holding patterns */
    int       exclude_vcs;           /* skip .git .svn .hg .bzr CVS */
    int       gitignore;             /* honour .gitignore files found in the folders */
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
    int      encrypted;      /* known for native archives and .hce/.gpg wrappers */
    uint32_t version;
    uint32_t chunk_size;
} helc_info;

void        helc_options_init(helc_options *o);
const char *helc_strerror(helc_status s);
const char *helc_algo_name(helc_algo a);
int         helc_algo_from_name(const char *name, helc_algo *out); /* 0 on success */

/* ------------------------------------------------------------------ */
/* Formats and encryption methods                                      */
/* ------------------------------------------------------------------ */
typedef enum {
    HELC_ENC_NATIVE   = 1u << 0,   /* .hc: Argon2id + XChaCha20-Poly1305, names hidden       */
    HELC_ENC_ZIPCRYPT = 1u << 1,   /* legacy zip password (weak, but opens everywhere)       */
    HELC_ENC_AES128   = 1u << 2,   /* WinZip AES-128 (zip)                                   */
    HELC_ENC_AES256   = 1u << 3,   /* zip: WinZip AES-256; 7z/rar: AES-256 + encrypted names */
    HELC_ENC_SEAL     = 1u << 4,   /* any format: wrapped in a .hce file (same crypto as .hc)*/
    HELC_ENC_GPG      = 1u << 5    /* any format: OpenPGP symmetric AES-256 via gpg(1)       */
} helc_enc_flag;

typedef struct {
    const char *name;         /* "tar.zst"                                              */
    const char *ext;          /* ".tar.zst"                                             */
    const char *description;
    unsigned    encryption;   /* mask of HELC_ENC_* this format can be combined with    */
    int         fixed_codec;  /* 1 = the compression is part of the format (-a n/a)     */
    int         available;    /* 1 = can be created right now on this system            */
    const char *requires;     /* external program needed, or NULL                       */
} helc_format_info;

typedef struct {
    const char *name;         /* "aes256"                                               */
    const char *description;
    unsigned    flag;         /* HELC_ENC_*                                             */
    int         available;
    const char *requires;
} helc_encryption_info;

int  helc_format_count(void);
const helc_format_info *helc_format_at(int index);
/* By name ("tar.gz"), alias ("tgz") or extension (".tgz"); NULL if unknown. */
const helc_format_info *helc_format_find(const char *name);
/* Longest matching extension of a file name ("a.tar.gz" -> tar.gz); NULL if unknown. */
const helc_format_info *helc_format_for_filename(const char *path);
int  helc_encryption_count(void);
const helc_encryption_info *helc_encryption_at(int index);

/* Create an archive. The format is o->format (default: native .hc). */
helc_status helc_create(const char *const *inputs, int n_inputs, const char *output,
                        helc_options *o, helc_stats *st);

/* Extract any supported archive (.hc natively; zip/tar/7z/rar/... via libarchive;
 * .hce and .gpg wrappers are decrypted first). */
helc_status helc_extract(const char *archive, const char *outdir,
                         helc_options *o, helc_stats *st);

/* Fully verify an archive (decompress + check every checksum) without writing. */
helc_status helc_test(const char *archive, helc_options *o, helc_stats *st);

helc_status helc_list(const char *archive, helc_options *o,
                      helc_list_cb cb, void *user, helc_stats *st);

/* ------------------------------------------------------------------ */
/* Modifying archives                                                  */
/* ------------------------------------------------------------------ */
/* Add files/directories to an existing archive (an entry with the same top-level name is
 * replaced) and/or remove entries (exact path, directory, or glob). Works for every format
 * that can be created; the archive is rebuilt with the same format and, if it is encrypted,
 * the same password (o->password; o->encryption picks the method for zip/7z/rar if needed).
 * The original is only replaced after the new archive was written completely. */
helc_status helc_update(const char *archive, const char *const *add, int n_add,
                        const char *const *remove, int n_remove, helc_options *o, helc_stats *st);

/* The general form: add (optionally into a folder of the archive), remove, rename/move, create
 * folders. Order: remove, move, mkdir, add. mv holds pairs {from, to, from, to ...}; when `to`
 * is an existing folder (or ends with '/') the item moves into it. Paths are archive paths and
 * can never leave the archive. */
typedef struct {
    const char *const *add;    int n_add;
    const char *into;                         /* archive folder for the added items (NULL = top level) */
    const char *const *remove; int n_remove;
    const char *const *mv;     int n_mv;      /* number of pairs */
    const char *const *mkdirs; int n_mkdirs;
} helc_edit;
helc_status helc_edit_archive(const char *archive, const helc_edit *e, helc_options *o, helc_stats *st);

/* ------------------------------------------------------------------ */
/* Multi-volume                                                        */
/* ------------------------------------------------------------------ */
/* Cut a file into parts "<file>.001", "<file>.002" ... of part_size bytes; the original is kept.
 * On success *n_parts (if given) is the number of parts. helc_extract/list/test accept the
 * first part directly. */
helc_status helc_split(const char *file, uint64_t part_size, helc_options *o, int *n_parts);
/* Join "<name>.001", "<name>.002" ... (pass any one part) into <output>. */
helc_status helc_join(const char *any_part, const char *output, helc_options *o);
/* 1 if the path looks like a part of a volume set (name.NNN with name.001 present). */
int         helc_is_volume(const char *path);

/* ------------------------------------------------------------------ */
/* Recovery records (Reed-Solomon over GF(256), stored in <archive>.hcr)*/
/* ------------------------------------------------------------------ */
typedef struct {
    uint64_t file_size;
    uint32_t block_size;
    int      data_shards, parity_shards;
    int      bad_data, bad_parity;     /* damaged shards found by helc_recovery_check */
    int      repairable;               /* 1 if every stripe can rebuild its damaged blocks */
    int      spare_parity;             /* intact parity blocks (how much more damage it could take) */
    int      percent, stripes;         /* redundancy and number of independent stripes */
} helc_recovery_info;

/* Create <archive>.hcr with percent (1..100) redundancy. */
helc_status helc_protect(const char *archive, int percent, helc_options *o);
/* Compare an archive against its .hcr. Returns HELC_OK even if damage was found (see info). */
helc_status helc_recovery_check(const char *archive, helc_recovery_info *info, helc_options *o);
/* Rebuild damaged parts of the archive from its .hcr (atomic replace). *fixed = shards repaired. */
helc_status helc_repair(const char *archive, helc_options *o, int *fixed);
/* "<archive>.hcr" path helper: writes into out. */
void        helc_recovery_path(const char *archive, char *out, size_t cap);

/* NULL-terminated list of the charset names helc_options.charset understands (plus "auto") */
extern const char *const helc_charsets[];

/* Cheap inspection: format, encryption flag. */
helc_status helc_probe(const char *archive, helc_info *info);

#ifdef __cplusplus
}
#endif
#endif /* HELC_H */
