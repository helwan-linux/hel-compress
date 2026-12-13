# The `.hc` archive format (version 1)

All integers are **little-endian**. An archive is one fixed header followed by a
stream of *frames*. A reader must verify the final `END` frame; an archive
without a valid `END` is truncated and must be rejected.

## Header (68 bytes)

| Offset | Size | Field | Notes |
|-------:|-----:|-------|-------|
| 0  | 8  | magic | `89 48 45 4C 43 0D 0A 1A` -- i.e. `\x89 H E L C \r \n \x1a` (PNG-style, detects text-mode transfers) |
| 8  | 2  | version | `1`. Readers reject anything newer. |
| 10 | 2  | flags | bit 0 = encrypted. Unknown bits are rejected. |
| 12 | 4  | chunk_size | maximum uncompressed bytes per DATA frame, 4 KiB … 256 MiB |
| 16 | 4  | kdf_ops | Argon2id passes (encrypted only, 1…12) |
| 20 | 4  | kdf_mem_kib | Argon2id memory in KiB (encrypted only, 8 … 2 GiB) |
| 24 | 16 | salt | random, Argon2id salt (zero if unencrypted) |
| 40 | 24 | stream_header | libsodium `secretstream` header (zero if unencrypted) |
| 64 | 4  | header_crc | CRC-32 of bytes 0…63 |

The KDF limits exist so a hostile header cannot make a reader allocate gigabytes.

## Frames

### Unencrypted

```
u32  len          1 … chunk_size + 256 KiB
u8[] body[len]
u32  crc32(body)
```

Every frame is checksummed, including metadata, so flipping any single bit
anywhere in the file is detected.

### Encrypted

```
u32  clen         = len + 17
u8[] ciphertext   crypto_secretstream_xchacha20poly1305_push(body)
```

* Key = Argon2id(password, salt, kdf_ops, kdf_mem_kib), 32 bytes.
* The first frame authenticates the 68 header bytes as additional data, so
  tampering with the header (e.g. downgrading the KDF cost) fails.
* secretstream gives ordering, per-frame authentication and rekeying. The last
  frame (`END`) carries `TAG_FINAL`; a stream that stops early cannot be
  mistaken for a complete archive, and removing or reordering frames fails.
* Names, sizes, permissions and timestamps are inside the encrypted stream.
  Only the header (chunk size, KDF cost) and the total size are visible.
* A failure on the very first frame is reported as "wrong password"; a failure
  later is reported as corruption.

## Frame bodies (first byte = type)

There are only two kinds of frame: `DATA` (a block of the logical stream) and
`END`. Entry metadata is **not** a separate frame; it lives inside the stream
so it is compressed together with the file contents (the way `tar | zstd`
works). This is what makes archives of thousands of small files tiny.

### `2` DATA - one block of the logical stream

| Offset | Size | Field |
|-------:|-----:|-------|
| 0 | 1 | type = 2 |
| 1 | 1 | method: 0 store, 1 zstd, 2 deflate (zlib stream), 3 bzip2, 4 xz (LZMA2, no check) |
| 2 | 4 | raw_len (1 ... chunk_size) |
| 6 | 4 | CRC-32 of the uncompressed bytes |
| 10 | ... | payload |

Blocks are compressed independently (which is what allows parallel
compression and decompression). If a block does not shrink it is stored
(`method 0`), so incompressible data costs ~10 bytes per block.

### `3` END - last frame

| Offset | Size | Field |
|-------:|-----:|-------|
| 0 | 1 | type = 3 |
| 1 | 8 | number of entry records in the stream |
| 9 | 8 | total number of file-content bytes in the stream |

Nothing may follow the END frame.

## The logical stream

Concatenate the uncompressed payloads of all DATA frames, in order. The result is

```
record  [file bytes]  record  [file bytes]  ...
```

where a *record* describes one entry and, **for regular files only**, is followed
immediately by exactly `size` bytes of content. Records and files may straddle
block boundaries arbitrarily; a writer may also start a new block at every
file ("non-solid" mode), which is simply a special case.

### Entry record

| Offset | Size | Field |
|-------:|-----:|-------|
| 0  | 1 | marker = 1 |
| 1  | 1 | kind: 1 file, 2 directory, 3 symlink |
| 2  | 4 | mode (permission bits; only `0777` is applied on extraction) |
| 6  | 8 | mtime seconds (signed) |
| 14 | 4 | mtime nanoseconds (< 10^9) |
| 18 | 8 | size (files only, else 0) |
| 26 | 4 | path_len (1 ... 65535) |
| 30 | 4 | link_len (symlink target, else 0) |
| 34 | path_len | path, `/`-separated, relative, UTF-8 by convention, no NUL |
| ... | link_len | symlink target |

Entries are written depth-first with names sorted bytewise, so the same input
always yields the same archive (independent of thread count).

The writer never mixes already-compressed files (jpg, mp4, zip, ...) into a block
with compressible data; such files get their own `store` blocks.

## Reader requirements (security)

* Reject paths that are absolute, empty, contain NUL, or contain a `..` component.
* Never follow symlinks while resolving a destination path (`openat` + `O_NOFOLLOW`
  per component). A symlink entry is created as a link, never traversed.
* Create files with `O_EXCL`; drop set-uid/set-gid/sticky bits; apply the umask.
* Never write more bytes to a file than its META `size`.
* Bound every allocation by `chunk_size`, and verify raw_len, CRC, END counts.
* Validate `path_len`/`link_len` *before* buffering a record, and reject a stream that
  ends inside a record or a file.
* Listing an archive requires decompressing it, because entry records are part of the stream.

## Appendix: the `.hce` wrapper (version 1)

`.hce` encrypts any finished file (a `tar.zst`, a `zip`, an `iso`...) with the same construction as an encrypted
`.hc`. The 68-byte header has exactly the `.hc` layout, except that the magic is `89 48 45 4C 45 0D 0A 1A`
(`\x89 H E L E \r \n \x1a`), `flags` must be 1 (encrypted) and `chunk_size` must be 1 MiB. The header CRC covers
the bytes as written (with the `HELE` magic). The key is Argon2id(password, salt); the secretstream additional data
of the first frame is the header as it would be encoded with the `HELC` magic.

The body is a sequence of frames `u32 len, ciphertext[len]`, each carrying up to 1 MiB of the plaintext file; the last
frame has `TAG_FINAL`. A reader must reject a missing final frame (truncation) and trailing bytes after it. The
plaintext is the original archive, which is then read by its own format.

## Appendix: recovery record (`<archive>.hcr`), version 2

Layout: `head | parity blocks | head | u32 headlen` (all integers little endian).
`head` = magic `\x89HELR\r\n\x1a`, u32 version (2), u64 file size, u32 block size B, u16 pct, u16 kmax,
then `N+P` u32 CRC32 values (the N data blocks, then the P parity blocks), then a CRC32 of everything before it.
The head is stored twice (start and end) so one damaged copy does not lose the record.

* Block size B: 4096, doubled while `size / B > 131072`, at most 4 MiB. `N = ceil(size / B)`; the last block is zero padded.
* `kmax = min(200, floor(25500 / (100 + pct)))`. Stripe count `S = ceil(N / kmax)`.
* Stripe `s` (0 <= s < S) holds the data blocks `s, s+S, s+2S, ...` (round robin, so a run of neighbouring
  damaged blocks is spread over many stripes). Let `k_s` be its block count and `m_s = clamp(ceil(k_s * pct / 100), 1, 255 - k_s)`.
* Parity block `i` (0 <= i < m_s) of stripe `s` is `XOR_j C[i][j] * data_j` over GF(2^8) (polynomial 0x11d), where `j` is the
  position inside the stripe and `C[i][j] = 1 / (i XOR (m_s + j))` (Cauchy matrix), so any `m_s` damaged blocks of that stripe can be rebuilt.
  Parity blocks are stored stripe after stripe.
* The CRCs identify the damaged blocks (an erasure code needs the positions). A repair is built on a copy and only replaces the
  original after every block verifies again.

## Appendix: multi-volume

Parts are plain slices named `<file>.001`, `<file>.002` ...; concatenating them restores the file.
