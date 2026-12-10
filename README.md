# Helwan Compress (`hel-compress`) 2.0

A fast, safe archiver for Linux: parallel compression, real authenticated
encryption, a bilingual (Arabic/English) command line and GTK3 GUI, and it opens
the formats you already have (zip, tar.\*, 7z, rar, iso…).

[العربية ↓](#العربية)

## Why 2.0

Version 1 was a prototype. Version 2 is a rewrite of the core around a proper,
documented file format ([docs/FORMAT.md](hel-compress/docs/FORMAT.md)):

| | v1 | v2 |
|---|---|---|
| Encryption | AES-CBC with a **hard-coded key** (`'A'` × 32), no authentication | Argon2id → XChaCha20-Poly1305 (libsodium); authenticated; file names hidden |
| Integrity | none | CRC-32 on every frame + AEAD tags; truncation and tampering are detected |
| Large files | whole file in RAM, 50 MB decompress cap | streaming in blocks (4 MiB default), bounded memory |
| Speed | single-threaded | parallel ordered pipeline, scales with CPU cores |
| Many small files | n/a | solid blocks: metadata is compressed with the data (like `tar`+compressor) |
| Directories | partial, `--encrypt` silently ignored | full trees, symlinks, permissions, mtimes (ns) |
| Extraction safety | path traversal possible | `openat`/`O_NOFOLLOW` writer; `..`, absolute paths and symlink tricks refused |
| Algorithms | "gzip" was really zlib | zstd, xz, deflate, bzip2, store (honestly named) |
| Format | no header; you had to remember the algorithm | self-describing `.hc` |
| Other formats | – | reads zip, tar(.gz/.bz2/.xz/.zst), 7z, rar, iso, cpio via libarchive |
| Tests | none | 278 library checks + 54 CLI checks; clean under ASan, UBSan and TSan |

**v2 archives are not compatible with v1** (v1 files had no header, so they cannot be
identified reliably). v1 encryption was not secure; re-encrypt anything important.

## Install

Dependencies: `zstd xz bzip2 zlib libsodium libarchive` (+ `gtk3` for the GUI).

```bash
cd hel-compress
make            # builds build/hel-compress and, if GTK3 is present, build/hel-gui
make test       # library tests + CLI tests
sudo make install            # PREFIX=/usr/local by default
make sanitize SAN=address,undefined    # or SAN=thread
```

Arch Linux: use the `PKGBUILD` in this repository (`makepkg -si`).

## Command line

```bash
hel-compress compress  photos/ docs/report.pdf -o backup.hc      # zstd by default
hel-compress compress  -a xz -l 9 --chunk-size 32M project/ -o project.hc   # smallest
hel-compress compress  -e secrets/ -o secrets.hc                  # asks for a password
hel-compress extract   backup.hc -C /tmp/restore
hel-compress list      backup.hc
hel-compress test      backup.hc                                  # verify every checksum
hel-compress extract   archive.zip                                # also zip/tar/7z/rar...
```

The command word works in several languages: `ضغط / فك / عرض / اختبار`,
`comprimir / descomprimir`, `压缩 / 解压 / 列表 / 测试`, `compresser / extraire`,
`komprimieren / entpacken`. Use `--lang ar` for Arabic messages (automatic when your locale is Arabic).

Options: `-a zstd|xz|deflate|bzip2|store`, `-l LEVEL`, `-j THREADS`, `--chunk-size 1M..256M`,
`-e` (encrypt), `--kdf interactive|moderate|sensitive`, `-f` (overwrite), `--no-solid`,
`--no-smart`, `-q`, `-v`. Exit codes: 0 ok, 1 error, 2 usage, 3 password, 4 damaged archive, 130 cancelled.

Passwords are never accepted as a command-line argument (they show up in `ps`).
Use the prompt, `--password-file FILE`, `--password-stdin`, or `$HELC_PASSWORD`.

Already-compressed files (jpg, mp4, zip, …) are stored instead of wasting CPU on them
(`--no-smart` to disable). Creation is atomic: the archive appears only when complete.
File names are escaped when printed, so a hostile name cannot drive your terminal.

## GUI

`hel-gui` – drag files in, pick a method, optionally set a password, press Start.
Open an archive to browse it, test it or extract it. Work runs in a background thread
with a progress bar and a Cancel button. `hel-gui backup.hc` opens an archive directly; the
desktop entry registers `.hc` and the common archive types. Right-to-left layout is automatic for Arabic.

## File manager integration (Cinnamon / Nemo)

`make install` adds four right-click entries to Nemo (restart it with `nemo -q`):

* **Extract Here** and **Extract to Folder** on archives (`.hc`, zip, 7z, rar, tar.\*, iso, …). The folder variant
  never merges into an existing folder. Encrypted archives open in the GUI so it can ask for the password.
* **Compress to .hc** on any selection (one item → `<name>.hc`, several → `archive.hc`, never overwrites).
* **Compress with Options…** opens the GUI with the selection loaded.

Results appear as desktop notifications (needs `notify-send`). Double-clicking an archive and
"Open With → Helwan Compress" work through the desktop entry and MIME type. The actions are plain
`.nemo_action` files in `integration/nemo/` and call `hel-fm-action`, so adapting them to other file managers is easy.

## Security model

* **Confidentiality & integrity:** Argon2id (256 MiB, 3 passes by default) derives the key;
  libsodium `secretstream` (XChaCha20-Poly1305) encrypts and authenticates every frame,
  including all file names and metadata. Wrong passwords, flipped bits, reordered or
  removed frames and truncated files are all detected.
* **Hostile archives:** extraction cannot write outside the destination, will not follow
  symlinks, drops set-uid bits, never trusts declared sizes, and bounds memory by the block size.
* **Not protected:** the archive's total size and block size are visible; a password is only as
  strong as you make it; `--password-file`/`$HELC_PASSWORD` are only as safe as the file or
  environment they live in.

## Performance

Measured on **one CPU core** in a sandbox, 373 MB mixed set (binaries, headers, docs; 10,673 files),
warm cache, no other load. The pipeline is parallel, so more cores help; these numbers do not show that.

| Tool | Time | Speed | Size | Ratio |
|---|---:|---:|---:|---:|
| **hel zstd -3 (default)** | 1.4 s | 262 MB/s | 105.0 MB | 3.55× |
| hel zstd -3 `--no-solid` | 1.5 s | 243 MB/s | 121.6 MB | 3.07× |
| hel zstd -9 | 4.5 s | 83 MB/s | 96.3 MB | 3.87× |
| hel zstd -9 `--chunk-size 32M` | 5.0 s | 74 MB/s | 93.1 MB | 4.01× |
| hel xz -6 | 108.6 s | 3.4 MB/s | 80.7 MB | 4.63× |
| hel xz -6 `--chunk-size 32M` | 129.0 s | 2.9 MB/s | 77.3 MB | 4.83× |
| `tar \| xz -6` | 130.7 s | 2.9 MB/s | 75.4 MB | 4.95× |
| `tar \| gzip -6` | 12.0 s | 31 MB/s | 115.8 MB | 3.22× |

Extraction (zstd -3): 293 MB/s including writing 10k files; `test` (decompress + verify, no writes): 834 MB/s.
7-Zip was not benchmarked. On 2,000 tiny similar files, a v2 solid archive is 3.8 KB (zstd) / 2.4 KB (xz)
versus 9.8 KB for `tar | xz`.

## Known limitations (honest list)

* Compression context is limited to one block (4 MiB default). For the best `xz`/`zstd` ratio on big trees
  pass `--chunk-size 32M` (costs RAM: roughly `(2 × threads + 2) × 2 × block size`). `tar | xz` and
  7-Zip solid archives with large dictionaries can still be a few percent smaller.
* No random access: listing or extracting one file means decompressing the stream up to it
  (`list` of a big archive costs about as much as `test`). Encrypted archives always need the full stream.
* No archive update/append, no recovery records, no multi-volume archives.
* Hard links are stored as separate files; owners, ACLs and xattrs are not stored.
* Foreign formats get the same path-safety checks but no decompression-bomb limit unless you set
  `max_bytes` through the library API.
* The GUI creates/extracts/tests/lists; it does not yet edit archives or show per-file progress for foreign formats.

## Library

`libhelc` ([include/helc.h](hel-compress/include/helc.h)) is a small C API (`helc_create`, `helc_extract`,
`helc_list`, `helc_test`, `helc_probe`) with progress and cancellation callbacks. The CLI and GUI are thin wrappers.

## License

MIT.

---

<a name="العربية"></a>
<div dir="rtl">

# هيل كومبرس 2.0

أداة أرشفة سريعة وآمنة للينكس: ضغط متوازي، تشفير حقيقي موثّق، واجهة سطر أوامر وواجهة رسومية
(GTK3) بالعربي والإنجليزي، وتفتح الصيغ المعروفة (zip وtar.\* و7z وrar وiso).

## إيه اللي اتغيّر في 2.0

* **التشفير:** النسخة 1 كانت بتستخدم مفتاح ثابت داخل الكود (`'A'` × 32) يعني أي حد يفك الملف. النسخة 2 بتستخدم
  Argon2id مع XChaCha20-Poly1305 (مكتبة libsodium)، وأسماء الملفات نفسها مخفية.
* **سلامة البيانات:** كل كتلة ليها checksum، والتشفير بيكشف أي تعديل أو قص في الملف.
* **الملفات الكبيرة:** معالجة متدفقة (streaming) بذاكرة محدودة بدل تحميل الملف كله في الرام.
* **السرعة:** معالجة متوازية على كل أنوية المعالج. الإعداد الافتراضي (zstd) حوالي 260 ميجا/ث على نواة واحدة.
* **آلاف الملفات الصغيرة:** وضع solid بيضغط بيانات الملفات مع بياناتها الوصفية، فالأرشيف بيطلع صغير جدًا.
* **الكليك يمين (Cinnamon/Nemo):** استخراج هنا، استخراج إلى مجلد، ضغط إلى .hc، وضغط بخيارات (بعد `make install` ثم `nemo -q`).
* **الأمان وقت الفك:** مستحيل الكتابة خارج مجلد الاستخراج (حماية من `../` والروابط الرمزية).
* **صيغة موثّقة:** [docs/FORMAT.md](hel-compress/docs/FORMAT.md) وكل أرشيف بيعرّف نفسه، فمش لازم تفتكر الخوارزمية.
* **اختبارات:** 278 اختبار للمكتبة و54 للـ CLI، ونضيفة تحت ASan وUBSan وTSan.

> أرشيفات النسخة 1 مش متوافقة مع النسخة 2 (ملفاتها ماكانش ليها header)، ولازم إعادة تشفير أي حاجة مهمة كانت مشفّرة بالنسخة القديمة.

## التثبيت

```bash
cd hel-compress
make && make test
sudo make install
```

على Arch: `makepkg -si` من مجلد المشروع.

## الاستخدام

```bash
hel-compress ضغط صور/ تقرير.pdf -o نسخة.hc
hel-compress compress -a xz -l 9 --chunk-size 32M مشروع/ -o مشروع.hc
hel-compress compress -e أسرار/ -o أسرار.hc        # بيسأل عن كلمة المرور
hel-compress فك نسخة.hc -C /tmp/استرجاع
hel-compress عرض نسخة.hc
hel-compress اختبار نسخة.hc                        # يتحقق من كل المجاميع الاختبارية
hel-compress extract ملف.zip                       # بيفتح zip وtar و7z وrar كمان
```

كلمة المرور **مش** بتتمرر في سطر الأوامر (بتظهر في `ps`)؛ استخدم الإدخال التفاعلي أو `--password-file` أو `--password-stdin`.
للرسائل بالعربي: `--lang ar` (أو تلقائيًا لو لغة النظام عربي).

## حدود معروفة

* سياق الضغط محدود بحجم الكتلة (4 ميجا افتراضيًا)؛ ولأفضل نسبة ضغط على المجلدات الكبيرة استخدم `--chunk-size 32M`.
  وقد يطلع `tar | xz` أو 7z solid أصغر بنسبة قليلة.
* مفيش وصول عشوائي: عرض الأرشيف أو استخراج ملف واحد معناه فك الضغط حتى الوصول له.
* مفيش تحديث/إضافة لأرشيف موجود، ولا recovery records، ولا أرشيفات متعددة الأجزاء.
* الروابط الصلبة بتتخزن كملفات مستقلة، والمالك وACL وxattr مش بتتخزن.

</div>
