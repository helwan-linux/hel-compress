# Helwan Compress (`hel-compress`) 2.1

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
| Other formats | – | reads and (2.1) creates zip, tar.\*, 7z, rar, iso, cpio... |
| Tests | none | 278 library checks + 54 CLI checks; clean under ASan, UBSan and TSan |

**v2 archives are not compatible with v1** (v1 files had no header, so they cannot be
identified reliably). v1 encryption was not secure; re-encrypt anything important.

## New in 2.3: tree GUI, edit in place, exclusions, stronger recovery / الجديد في 2.3

| Feature | How |
|---|---|
| Old Windows/Arabic zip names (CP1256, CP720, CP437, CP1252, CP1251 ...) are detected automatically | `--charset NAME` to force one; GUI "Name encoding" |
| Exclusions (gitignore-like syntax) | `--exclude '*.o' --exclude 'node_modules/' --exclude-from FILE --exclude-vcs --gitignore` (works for every writer: hc, tar, zip, 7z, rar, squashfs) |
| Edit inside an archive | `add --into dir/sub files`, `mv a.zip old new`, `mkdir a.zip dir` |
| Recovery record v2: blocks are striped, so a damaged *run* of about the redundancy percentage of the file is repairable | `compress --recovery 10`; `repair` also works on split sets (`a.hc.001`) |
| Automatic repair when `extract`/`test` finds damage and `name.hcr` exists | `--no-auto-repair` to turn off |
| GUI: folder tree with Up/breadcrumb, icons, sorted folders-first; drag files in to add them (into the current folder), drag rows out to unpack them; "Edit and save back" (opens the file, every save updates the archive); rename/move, new folder, properties, name-encoding choice, exclusion fields | `hel-gui archive` |
| Other file managers | Dolphin and PCManFM actions are installed; `hel-compress-fm-setup install` adds Nautilus/Caja scripts (Thunar: add the two custom actions printed by the script) |
| Default application for every archive type | `hel-compress-set-default` (runs from a pacman hook; `--user`, `--restore`) |
| Check what is installed | `hel-compress doctor` |
| Independent reader for `.hc` written from the spec only | `tools/hc_reference.py` (+ `tests/reference_test.sh`) |

Fixed: `test` and `extract` used to accept a zip whose data was damaged (libarchive reports a failed checksum as a warning); damaged data now fails with an error.

Known limits / حدود معروفة:
- `.hc` is still read sequentially (no random access); `-i` / double-click preview of one file in a big solid archive reads through the data. `--no-solid` makes access cheaper.
- `add`/`rm`/`mv` still rebuild the archive through a temporary tree (the original is replaced atomically). Ownership, hard links and xattrs of the old entries are not preserved. No in-place edit for 7z/rar yet.
- `.hcr` is a separate file; keep it next to the archive.
- The `.hc` format was checked against an independent Python reader, but it has not had an outside security review.
- Drag and drop (in and out) was written but could not be exercised with a real pointer drag in the test environment; the edit-in-place, rename and tree navigation were exercised in a real GTK session.

## New in 2.2: modify, volumes, recovery / الجديد في 2.2

| Feature | Command |
|---|---|
| Add / replace files in an existing archive (any creatable format, encrypted too) | `hel-compress add a.zip file dir/` |
| Remove entries (path, folder or glob) | `hel-compress rm a.tar.zst 'src/old' '*.tmp'` |
| Multi-volume (`name.001`, `.002` ..., compatible with 7-Zip / `cat`) | `compress --split 100M`, `split f 100M`, `join f.001` |
| Recovery record `name.hcr` (Reed-Solomon over GF(256): repairs damaged or missing blocks) | `compress --recovery 10`, `protect a.hc --recovery 15`, `repair a.hc` |
| Selective extraction / listing | `extract a.zip -i 'src/sub' -i '*.md'` |
| Per-file progress for 7z / rar / squashfs | automatic |
| GUI: search inside the archive, extract selected, double-click to open a file, Modify menu (add, delete, recovery) | `hel-gui archive` |

Notes / ملاحظات:
- `add`/`rm` rebuild the archive next to the original and replace it only after the new one is complete. Ownership, hard links and xattrs are not preserved; single-stream formats (gz, xz, ...) cannot be modified; volume sets must be joined first.
- A recovery record repairs up to `parity` damaged blocks (see 2.3: striped blocks). It is refreshed automatically after `add`/`rm`. `repair` works on a split set directly.
- Solid archives (hc, tar.*, 7z) still decompress sequentially: `-i` avoids writing the other files but must read through the data. Use `--no-solid` for faster single-file access.
- 7z archives are built with the 7z program (multi-threaded) when it is installed; the xz block size defaults to 16 MiB.

## New in 2.1: every format, every encryption method, one icon

**Create** (not just read) all of these - `hel-compress formats` lists them with what is available on your machine:

| Kind | Formats |
|---|---|
| Archives | `hc` (native), `zip`, `7z`, `rar`*, `squashfs`*, `iso`, `xar`, `shar`, `ar` |
| tar + compressor | `tar`, `tar.gz` `tar.bz2` `tar.xz` `tar.lzma` `tar.zst` `tar.lz4` `tar.lz` `tar.lzo`* `tar.Z` `tar.lrz`* `tar.br`* |
| cpio (initramfs) | `cpio`, `cpio.gz` `cpio.bz2` `cpio.xz` `cpio.zst` `cpio.lz4` |
| One file | `gz` `bz2` `xz` `lzma` `zst` `lz4` `lz` `lzo`* `Z` `lrz`* `br`* |

\* needs the matching program (`rar`, `mksquashfs`, `lzop`, `lrzip`, `brotli`). Everything else is built in.

```bash
hel-compress compress photos/ -o photos.tar.zst          # format taken from the extension
hel-compress compress -F 7z -a lzma -l 9 docs/ -o d.7z    # -F picks the format; -a/-l tune it
hel-compress compress -e photos/ -o p.zip                 # zip AES-256 (opens in 7-Zip / WinZip)
hel-compress compress -e data/ -o d.tar.xz                # any other format -> d.tar.xz.hce
hel-compress compress -e --encryption gpg data/ -o d.tar.xz   # OpenPGP symmetric -> d.tar.xz.gpg
hel-compress extract d.tar.xz.hce                         # all of them extract with one command
```

**Encryption methods** (`-e`, `--encryption NAME`):

| Name | Works with | Notes |
|---|---|---|
| native | hc | Argon2id + XChaCha20-Poly1305, names hidden (default for hc) |
| aes256 | zip, 7z*, rar* | zip: WinZip AES-256 built in; 7z/rar: AES-256 with encrypted file names via the `7z` / `rar` program (default for these) |
| aes128, zipcrypt | zip | AES-128 / legacy ZipCrypt (weak, only for old tools) |
| seal | every format | wraps the finished archive in a `.hce` file (same crypto as `.hc`); default for tar.*, cpio.*, iso, single files... |
| gpg | every format | OpenPGP symmetric AES-256 via `gpg` (`.gpg`) |

Passwords still never go through the command line; external programs get them on stdin.
`.hce`, `.gpg`, encrypted `7z`/`rar`, `squashfs` and `.br` are also opened by `extract`, `list` and `test`.
The GUI has a Format and an Encryption picker.

**One icon for every compressed file.** `make install` installs `hel-compress.xml`, a shared-mime-info
override that gives *every* archive/compression type (zip, 7z, rar, tar.\*, gz, xz, zst, bz2, lz4, cpio, cab, squashfs,
.hc, .hce ...) the Helwan Compress icon in Nemo / Nautilus / Thunar / any GIO file manager, in 10 sizes. Restart the
file manager (`nemo -q`). Per user without root: `make install PREFIX=$HOME/.local`.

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

Options: `-F FORMAT`, `--encryption NAME`, `-a zstd|xz|deflate|bzip2|store` (7z also `lzma|ppmd`), `-l LEVEL`, `-j THREADS`, `--chunk-size 1M..256M`,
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
* * Formats made by the libarchive writer (tar.\*, zip, 7z, cpio, iso...) are written sequentially and do not get `.hc`'s
  parallel pipeline or "smart store"; hard links are stored as files. `shar` can be created but is a shell script, so it is not
  opened by `extract`. libarchive's zip writer only offers deflate/store, and its 7z writer cannot encrypt (hence the `7z` program).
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

## الجديد في 2.1: كل الصيغ وكل أنواع التشفير وأيقونة واحدة

* **إنشاء** (مش بس فتح) كل الصيغ دي: `hc` و`zip` و`7z` و`rar` و`squashfs` و`iso` و`xar` و`tar` مع `gz/bz2/xz/lzma/zst/lz4/lz/lzo/Z/lrz/br`،
  و`cpio` مع الضاغطات، وضغط ملف واحد (`gz xz zst bz2 ...`). الأمر `hel-compress formats` بيعرض المتاح على جهازك.
  (الصيغ اللي علامتها * محتاجة برنامجها: `rar` و`mksquashfs` و`lzop` و`lrzip` و`brotli`.)
* **التشفير لأي صيغة:** zip بـ AES-256/AES-128/ZipCrypt، و7z وrar بـ AES-256 مع إخفاء الأسماء (عن طريق برنامج `7z` / `rar`)،
  وأي صيغة تانية بتتغلّف في ملف `.hce` (نفس تشفير `.hc`)، أو `gpg` للتوافق الكامل. مثال: `hel-compress compress -e بيانات/ -o ب.tar.xz`.
* **أيقونة واحدة لكل الملفات المضغوطة:** `make install` بيركّب ملف MIME بيخلّي كل أنواع الأرشيف والضغط (zip و7z وrar وtar.* وgz وxz وzst
  وbz2 وlz4 وcpio وcab وsquashfs و.hc و.hce ...) تظهر بأيقونة هيل كومبرس في Nemo وأي مدير ملفات. أعد تشغيل مدير الملفات: `nemo -q`.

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

### Icons in file managers / الأيقونات
Icon themes that ship `package-x-generic` (Adwaita, Mint-Y, Papirus...) win over the hicolor icon, so the package also installs `hel-compress-icons` plus a pacman hook: it adds a `hel-compress` icon next to the MIME icons of every installed theme (no theme file is modified; `hel-compress-icons --restore` removes them). Checked in Nemo 6 with Adwaita: zip, 7z, tar.gz, tar.zst, hc and hce all show the Helwan Compress icon. Run `sudo hel-compress-icons` after installing a new icon theme if the hook did not.
