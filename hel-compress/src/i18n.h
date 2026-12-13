/* i18n.h - tiny message catalogue shared by the CLI and the GUI (en, ar). */
#ifndef HELC_I18N_H
#define HELC_I18N_H

#include "helc.h"

#define TR_LIST(X) \
 X(T_ERROR, "error", "خطأ") \
 X(T_WARNING, "warning", "تحذير") \
 X(T_S_OK, "success", "تم بنجاح") \
 X(T_S_INVALID, "invalid argument", "معامل غير صالح") \
 X(T_S_NOMEM, "out of memory", "نفدت الذاكرة") \
 X(T_S_IO, "I/O error", "خطأ في القراءة/الكتابة") \
 X(T_S_EXISTS, "output already exists (use --force to replace it)", "الملف الناتج موجود بالفعل (استخدم --force للاستبدال)") \
 X(T_S_FORMAT, "not a supported archive", "ليس أرشيفًا مدعومًا") \
 X(T_S_UNSUPPORTED, "archive was made by a newer version", "الأرشيف أُنشئ بإصدار أحدث") \
 X(T_S_CORRUPT, "archive is damaged or was modified", "الأرشيف تالف أو تم التلاعب به") \
 X(T_S_TRUNC, "archive is incomplete (truncated)", "الأرشيف ناقص (مقطوع)") \
 X(T_S_PWREQ, "this archive is encrypted: a password is required", "هذا الأرشيف مشفّر: كلمة المرور مطلوبة") \
 X(T_S_BADPW, "wrong password", "كلمة المرور خاطئة") \
 X(T_S_UNSAFE, "archive tries to write outside the destination - extraction refused", "الأرشيف يحاول الكتابة خارج وجهة الاستخراج - تم رفض الاستخراج") \
 X(T_S_LIMIT, "size limit exceeded", "تم تجاوز حد الحجم") \
 X(T_S_CRYPTO, "encryption error", "خطأ في التشفير") \
 X(T_S_CANCEL, "cancelled", "تم الإلغاء") \
 X(T_SUM_CREATE, "%llu files, %llu folders: %s -> %s (%.1f%% saved) in %.1fs (%s/s)", "%llu ملف، %llu مجلد: %s ← %s (وفّرت %.1f%%) خلال %.1f ثانية (%s/ث)") \
 X(T_SUM_EXTRACT, "extracted %llu files, %llu folders (%s) in %.1fs", "تم استخراج %llu ملف و%llu مجلد (%s) خلال %.1f ثانية") \
 X(T_SUM_TEST, "OK: %llu files, %llu folders, %s - every checksum verified", "سليم: %llu ملف، %llu مجلد، %s - تم التحقق من كل المجاميع الاختبارية") \
 X(T_SUM_LIST, "%llu files, %llu folders, %llu links, %s uncompressed", "%llu ملف، %llu مجلد، %llu رابط، %s بعد فك الضغط") \
 X(T_SKIPPED, "%llu entries skipped (already exist - use --force to overwrite)", "تم تخطي %llu عنصر (موجودة مسبقًا - استخدم --force للاستبدال)") \
 X(T_SKIPPED_TYPE, "%llu special entries skipped (devices, sockets, hard links)", "تم تخطي %llu عنصر خاص (أجهزة، مقابس، روابط صلبة)") \
 X(T_SUM_UPDATE, "%s updated: %s", "تم تحديث %s: %s") \
 X(T_SUM_SPLIT, "%d parts written (%s .001 ... )", "تم كتابة %d جزء (%s .001 ... )") \
 X(T_SUM_JOIN, "joined into %s", "تم الدمج في %s") \
 X(T_SUM_PROTECT, "recovery record written: %s (%d data blocks, %d parity blocks, up to %d damaged blocks repairable)", "تم كتابة سجل الاسترداد: %s (%d كتلة بيانات، %d كتلة تكافؤ، يصلح حتى %d كتلة تالفة)") \
 X(T_RS_INTACT, "%s is intact - nothing to repair", "%s سليم - مفيش حاجة تتصلح") \
 X(T_RS_FIXED, "repaired %d damaged block(s) in %s", "تم إصلاح %d كتلة تالفة في %s") \
 X(T_RS_AUTO, "damage found - trying to repair from the recovery record...", "اكتشفت تلف - بحاول أصلحه من سجل الاسترداد...") \
 X(T_RS_HINT, "a recovery record exists: try  hel-compress repair %s", "فيه سجل استرداد: جرّب  hel-compress repair %s") \
 X(T_RS_DAMAGE, "damaged blocks: %d data, %d parity (record can rebuild %d)", "كتل تالفة: %d بيانات، %d تكافؤ (السجل يقدر يصلح %d)") \
 X(T_NEED_SIZE, "give a part size, e.g. 100M", "حدد حجم الجزء، مثل 100M") \
 X(T_NEED_ITEMS, "nothing to add or remove was given", "لم يتم تحديد ما يُضاف أو يُحذف") \
 X(T_PW_PROMPT, "Password: ", "كلمة المرور: ") \
 X(T_PW_CONFIRM, "Repeat password: ", "أعد كتابة كلمة المرور: ") \
 X(T_PW_MISMATCH, "passwords do not match", "كلمتا المرور غير متطابقتين") \
 X(T_PW_NOTTY, "a password is needed but there is no terminal; use --password-file or --password-stdin", "مطلوب كلمة مرور ولا توجد طرفية؛ استخدم --password-file أو --password-stdin") \
 X(T_PW_ARGV, "passwords on the command line are visible to other users; use the prompt, --password-file, --password-stdin or $HELC_PASSWORD", "كلمات المرور في سطر الأوامر ظاهرة لباقي المستخدمين؛ استخدم الإدخال التفاعلي أو --password-file أو --password-stdin أو $HELC_PASSWORD") \
 X(T_PW_TRIES, "too many wrong passwords", "محاولات كثيرة بكلمة مرور خاطئة") \
 X(T_UNKNOWN_CMD, "unknown command '%s' (try --help)", "أمر غير معروف '%s' (جرّب --help)") \
 X(T_NEED_INPUT, "no input files given", "لم يتم تحديد ملفات للضغط") \
 X(T_NEED_ARCHIVE, "no archive given", "لم يتم تحديد أرشيف") \
 X(T_BAD_ALGO, "unknown algorithm '%s' (use zstd, xz, deflate, bzip2 or store)", "خوارزمية غير معروفة '%s' (استخدم zstd أو xz أو deflate أو bzip2 أو store)") \
 X(T_GZIP_NOTE, "'gzip' is not an .hc algorithm; 'deflate' is the same compression method", "'gzip' ليست خوارزمية في صيغة .hc؛ استخدم 'deflate' (نفس طريقة الضغط)") \
 X(T_BAD_NUM, "invalid value for %s: %s", "قيمة غير صالحة للخيار %s: %s") \
 X(T_BAD_KDF, "unknown --kdf value '%s' (interactive, moderate, sensitive)", "قيمة --kdf غير معروفة '%s' (interactive أو moderate أو sensitive)") \
 X(T_ABORTED, "aborted", "تم الإيقاف") \
 X(T_BAD_FORMAT, "unknown format '%s' (run: hel-compress formats)", "صيغة غير معروفة '%s' (شغّل: hel-compress formats)") \
 X(T_FORMAT_MISSING, "format %s is not available: a required program is not installed (run: hel-compress formats)", "الصيغة %s غير متاحة: برنامج مطلوب غير مثبّت (شغّل: hel-compress formats)") \
 X(T_ENC_HEAD, "Encryption methods (--encryption NAME, used with -e):", "طرق التشفير (--encryption NAME مع -e):") \
 X(T_ENC_USAGE, "Examples:  hel-compress compress -e photos/ -o p.zip   (zip AES-256)\n           hel-compress compress -e data/ -o d.tar.zst   (any other format: written as d.tar.zst.hce)", "أمثلة:  hel-compress compress -e photos/ -o p.zip   (zip بتشفير AES-256)\n         hel-compress compress -e data/ -o d.tar.zst   (أي صيغة تانية: بيتكتب d.tar.zst.hce)") \
 X(T_ENC_NOTE, "archive is encrypted (names and contents are hidden)", "الأرشيف مشفّر (الأسماء والمحتوى مخفية)") \
 X(T_HELP, \
"Helwan Compress %s - fast, safe archives\n" \
"\n" \
"Usage:\n" \
"  hel-compress compress [options] <file|dir>... [-o archive.hc]\n" \
"  hel-compress extract  [options] <archive> [-C dir]\n" \
"  hel-compress list     [options] <archive>\n" \
"  hel-compress test     [options] <archive>\n" \
"  hel-compress add      [options] <archive> <file|dir>...   (add / replace entries)\n" \
"  hel-compress rm       [options] <archive> <path|glob>...  (remove entries)\n" \
"  hel-compress doctor                                       (installed helper programs, available formats)\n" \
"  hel-compress mv       [options] <archive> <from> <to>     (rename / move inside the archive)\n" \
"  hel-compress mkdir    [options] <archive> <folder>...     (new folders in the archive)\n" \
"  hel-compress split    <file> <size>                       (file -> file.001, file.002 ...)\n" \
"  hel-compress join     <file.001> [-o file]                (parts -> one file)\n" \
"  hel-compress protect  <archive> [--recovery PCT]          (write archive.hcr, default 10%%)\n" \
"  hel-compress repair   <archive>                           (rebuild damaged blocks from .hcr)\n" \
"  hel-compress formats                       (every format and encryption method)\n" \
"\n" \
"Commands also work in other languages: ضغط / فك / عرض / اختبار, comprimir / descomprimir,\n" \
"压缩 / 解压 / 列表 / 测试, compresser / extraire, komprimieren / entpacken.\n" \
"\n" \
"Options:\n" \
"  -o, --output FILE     archive to create (default: <first input>.hc)\n" \
"  -F, --format NAME     hc (default), zip, 7z, rar, tar.gz, tar.xz, tar.zst, gz, xz, iso...\n" \
"                        (default: taken from the extension of -o; see 'formats')\n" \
"  -C, --directory DIR   extract into DIR (default: current directory)\n" \
"  -a, --algo NAME       zstd (default), xz, deflate, bzip2, store (7z also: lzma, ppmd)\n" \
"  -l, --level N         compression level (zstd 1-22, xz/deflate/bzip2 1-9)\n" \
"  -j, --threads N       worker threads (default: all CPUs, max 16)\n" \
"      --chunk-size SIZE block size, e.g. 1M, 4M (default), 64M\n" \
"      --split SIZE      cut the finished archive into parts of SIZE (name.001, .002 ...)\n" \
"      --recovery PCT    also write name.hcr: Reed-Solomon repair data (PCT%% of the size)\n" \
"  -i, --only PATTERN    extract/list only matching paths (repeatable; glob or folder)\n" \
"      --charset NAME    encoding of names in old archives (default: guess; e.g. CP1256, CP720, CP437)\n" \
"      --no-auto-repair  do not repair from name.hcr automatically when extract/test finds damage\n" \
"      --into DIR        (add) put the new items inside DIR of the archive\n" \
"      --exclude PATTERN leave out matching files/folders (repeatable; gitignore-like: '*.o', 'node_modules/', '/build', '!keep.o')\n" \
"      --exclude-from F  read exclude patterns from file F (one per line)\n" \
"      --exclude-vcs     leave out .git .svn .hg .bzr CVS\n" \
"      --gitignore       also honour the .gitignore files found inside the folders\n" \
"  -e, --encrypt         encrypt with a password (hc: Argon2id + XChaCha20-Poly1305,\n" \
"                        zip/7z/rar: AES-256, other formats: wrapped as .hce)\n" \
"      --encryption NAME aes256 | aes128 | zipcrypt | seal | gpg (see 'formats')\n" \
"      --kdf LEVEL       interactive | moderate (default) | sensitive\n" \
"      --password-file F read the password from the first line of F\n" \
"      --password-stdin  read the password from standard input\n" \
"                        (or set $HELC_PASSWORD)\n" \
"  -f, --force           overwrite existing files / archive\n" \
"      --no-smart        also try to compress jpg/mp4/zip/... files\n" \
"      --no-solid        compress every file on its own (default: files share blocks)\n" \
"      --no-prompt       never ask for a password (fail with exit code 3 instead)\n" \
"  -q, --quiet           no progress, only errors\n" \
"  -v, --verbose         more detail\n" \
"      --lang en|ar      message language\n" \
"  -h, --help            this help\n" \
"  -V, --version         version\n" \
"\n" \
"extract/list/test also read zip, tar(.gz/.bz2/.xz/.zst), 7z, rar, iso, cpio, .hce, .gpg...\n" \
"Exit codes: 0 ok, 1 error, 2 usage, 3 password, 4 damaged archive, 130 cancelled.\n", \
"هيل كومبرس %s - أرشفة سريعة وآمنة\n" \
"\n" \
"الاستخدام:\n" \
"  hel-compress compress [خيارات] <ملف|مجلد>... [-o archive.hc]\n" \
"  hel-compress extract  [خيارات] <أرشيف> [-C مجلد]\n" \
"  hel-compress list     [خيارات] <أرشيف>\n" \
"  hel-compress test     [خيارات] <أرشيف>\n" \
"  hel-compress add      [خيارات] <أرشيف> <ملف|مجلد>...   (إضافة / استبدال)\n" \
"  hel-compress rm       [خيارات] <أرشيف> <مسار|نمط>...   (حذف عناصر)\n" \
"  hel-compress doctor                                       (البرامج المساعدة المثبتة والصيغ المتاحة)\n" \
"  hel-compress mv       [خيارات] <أرشيف> <من> <إلى>       (إعادة تسمية / نقل داخل الأرشيف)\n" \
"  hel-compress mkdir    [خيارات] <أرشيف> <مجلد>...        (مجلدات جديدة داخل الأرشيف)\n" \
"  hel-compress split    <ملف> <حجم>                       (ملف ← ملف.001 ملف.002 ...)\n" \
"  hel-compress join     <ملف.001> [-o ملف]                (الأجزاء ← ملف واحد)\n" \
"  hel-compress protect  <أرشيف> [--recovery نسبة]         (يكتب archive.hcr، الافتراضي 10%%)\n" \
"  hel-compress repair   <أرشيف>                           (يصلح الكتل التالفة من .hcr)\n" \
"  hel-compress formats                       (كل الصيغ وطرق التشفير المتاحة)\n" \
"\n" \
"الأوامر تعمل أيضًا بالعربية: ضغط / فك / عرض / اختبار\n" \
"(وبالإسبانية والصينية والفرنسية والألمانية: comprimir، 压缩، compresser، komprimieren).\n" \
"\n" \
"الخيارات:\n" \
"  -o, --output FILE     الأرشيف الناتج (الافتراضي: اسم أول ملف + .hc)\n" \
"  -F, --format NAME     hc (افتراضي)، zip، 7z، rar، tar.gz، tar.xz، tar.zst، gz، xz، iso...\n" \
"                        (الافتراضي: من امتداد -o؛ شوف أمر 'formats')\n" \
"  -C, --directory DIR   مجلد الاستخراج (الافتراضي: المجلد الحالي)\n" \
"  -a, --algo NAME       zstd (افتراضي)، xz، deflate، bzip2، store\n" \
"  -l, --level N         مستوى الضغط (zstd من 1 إلى 22، والباقي من 1 إلى 9)\n" \
"  -j, --threads N       عدد الخيوط (الافتراضي: كل المعالجات، حتى 16)\n" \
"      --chunk-size SIZE حجم الكتلة، مثل 1M أو 4M (افتراضي) أو 64M\n" \
"      --split SIZE      تقسيم الأرشيف الناتج لأجزاء بحجم SIZE (name.001 و.002 ...)\n" \
"      --recovery PCT    كتابة name.hcr كمان: بيانات إصلاح Reed-Solomon (PCT%% من الحجم)\n" \
"  -i, --only PATTERN    استخراج/عرض المسارات المطابقة فقط (ممكن تتكرر؛ نمط أو مجلد)\n" \
"      --charset NAME    ترميز الأسماء في الأرشيفات القديمة (الافتراضي: تخمين؛ مثل CP1256 أو CP720 أو CP437)\n" \
"      --no-auto-repair  عدم الإصلاح التلقائي من name.hcr عند اكتشاف تلف في الاستخراج/الفحص\n" \
"      --into DIR        (add) وضع العناصر الجديدة داخل المجلد DIR في الأرشيف\n" \
"      --exclude PATTERN استبعاد الملفات/المجلدات المطابقة (يتكرر؛ بصيغة gitignore: '*.o' أو 'node_modules/')\n" \
"      --exclude-from F  قراءة أنماط الاستبعاد من الملف F (نمط في كل سطر)\n" \
"      --exclude-vcs     استبعاد .git و .svn و .hg و .bzr و CVS\n" \
"      --gitignore       احترام ملفات .gitignore الموجودة داخل المجلدات\n" \
"  -e, --encrypt         تشفير بكلمة مرور (hc: Argon2id + XChaCha20-Poly1305،\n" \
"                        zip/7z/rar: AES-256، باقي الصيغ: تغليف .hce)\n" \
"      --encryption NAME aes256 | aes128 | zipcrypt | seal | gpg (شوف 'formats')\n" \
"      --kdf LEVEL       interactive | moderate (افتراضي) | sensitive\n" \
"      --password-file F قراءة كلمة المرور من أول سطر في الملف F\n" \
"      --password-stdin  قراءة كلمة المرور من الإدخال القياسي\n" \
"                        (أو المتغير $HELC_PASSWORD)\n" \
"  -f, --force           استبدال الملفات/الأرشيف الموجودة\n" \
"      --no-smart        محاولة ضغط ملفات jpg/mp4/zip... أيضًا\n" \
"      --no-solid        ضغط كل ملف لوحده (الافتراضي: الملفات تتشارك نفس الكتل)\n" \
"      --no-prompt       عدم سؤال كلمة المرور أبدًا (الفشل بكود خروج 3)\n" \
"  -q, --quiet           بدون شريط تقدم، الأخطاء فقط\n" \
"  -v, --verbose         تفاصيل أكثر\n" \
"      --lang en|ar      لغة الرسائل\n" \
"  -h, --help            هذه المساعدة\n" \
"  -V, --version         رقم الإصدار\n" \
"\n" \
"أوامر extract/list/test تقرأ أيضًا zip وtar(.gz/.bz2/.xz/.zst) و7z وrar وiso وcpio...\n" \
"أكواد الخروج: 0 نجاح، 1 خطأ، 2 استخدام خاطئ، 3 كلمة مرور، 4 أرشيف تالف، 130 إلغاء.\n") \
 /* ---- GUI ---- */ \
 X(T_G_COMPRESS, "Compress", "ضغط") \
 X(T_G_EXTRACT, "Extract", "استخراج") \
 X(T_G_ADD_FILES, "Add files…", "إضافة ملفات…") \
 X(T_G_ADD_FOLDER, "Add folder…", "إضافة مجلد…") \
 X(T_G_REMOVE, "Remove", "إزالة") \
 X(T_G_CLEAR, "Clear", "مسح الكل") \
 X(T_G_DROP, "Drop files or folders here", "اسحب الملفات أو المجلدات إلى هنا") \
 X(T_G_ALGO, "Method", "الطريقة") \
 X(T_G_FORMAT, "Format", "الصيغة") \
 X(T_G_ENC_METHOD, "Encryption", "نوع التشفير") \
 X(T_G_DEFAULT, "default", "افتراضي") \
 X(T_G_LEVEL, "Level", "المستوى") \
 X(T_G_THREADS, "Threads (0 = auto)", "الخيوط (0 = تلقائي)") \
 X(T_G_ENCRYPT, "Encrypt with a password", "تشفير بكلمة مرور") \
 X(T_G_PASSWORD, "Password", "كلمة المرور") \
 X(T_G_CONFIRM, "Repeat password", "أعد كتابة كلمة المرور") \
 X(T_G_OUTPUT, "Save as", "حفظ باسم") \
 X(T_G_BROWSE, "Browse…", "استعراض…") \
 X(T_G_START, "Start", "ابدأ") \
 X(T_G_CANCEL, "Cancel", "إلغاء") \
 X(T_G_ARCHIVE, "Archive", "الأرشيف") \
 X(T_G_OPEN, "Open archive…", "فتح أرشيف…") \
 X(T_G_DEST, "Extract to", "الاستخراج إلى") \
 X(T_G_TEST, "Test", "فحص") \
 X(T_G_OVERWRITE, "Replace existing files", "استبدال الملفات الموجودة") \
 X(T_G_NAME, "Name", "الاسم") \
 X(T_G_SIZE, "Size", "الحجم") \
 X(T_G_DONE, "Done", "تم") \
 X(T_G_NO_INPUT, "Add at least one file or folder first.", "أضف ملفًا أو مجلدًا واحدًا على الأقل أولًا.") \
 X(T_G_NO_ARCHIVE, "Choose an archive first.", "اختر أرشيفًا أولًا.") \
 X(T_G_PW_MISMATCH, "The two passwords are different.", "كلمتا المرور غير متطابقتين.") \
 X(T_G_PW_NEEDED, "This archive is encrypted. Enter the password.", "هذا الأرشيف مشفّر. أدخل كلمة المرور.") \
 X(T_G_BUSY, "Working…", "جارٍ العمل…") \
 X(T_G_ALL_OK, "All checksums verified - the archive is intact.", "تم التحقق من كل المجاميع - الأرشيف سليم.") \
 X(T_G_FILTER, "Search in archive…", "ابحث داخل الأرشيف…") \
 X(T_G_EXTRACT_SEL, "Extract selected", "استخراج المحدد") \
 X(T_G_OPEN_ENTRY, "Open file", "فتح الملف") \
 X(T_G_MODIFY, "Modify archive", "تعديل الأرشيف") \
 X(T_G_ADD_TO, "Add files to archive…", "إضافة ملفات للأرشيف…") \
 X(T_G_ADD_FOLDER_TO, "Add folder to archive…", "إضافة مجلد للأرشيف…") \
 X(T_G_DELETE_SEL, "Delete selected from archive", "حذف المحدد من الأرشيف") \
 X(T_G_PROTECT, "Create recovery record…", "إنشاء سجل استرداد…") \
 X(T_G_REPAIR, "Repair from recovery record", "إصلاح من سجل الاسترداد") \
 X(T_G_SPLIT, "Split into volumes", "تقسيم لأجزاء") \
 X(T_G_RECOVERY, "Recovery record (%)", "سجل الاسترداد (%)") \
 X(T_G_OFF, "off", "بدون") \
 X(T_G_SELECT_FIRST, "Select entries in the list first.", "حدد عناصر من القائمة أولًا.") \
 X(T_G_CONFIRM_DEL, "Delete %d selected entries from the archive? This rewrites the archive.", "حذف %d عنصر محدد من الأرشيف؟ هيتم إعادة كتابة الأرشيف.") \
 X(T_G_PERCENT, "Redundancy (% of the archive size)", "نسبة التكرار (% من حجم الأرشيف)") \
 X(T_G_BAD_SIZE, "Volume size is not valid (examples: 100M, 4G).", "حجم الجزء غير صالح (أمثلة: 100M أو 4G).") \
 X(T_G_UPDATED, "Archive updated.", "تم تحديث الأرشيف.") \
 X(T_G_PROTECTED, "Recovery record created.", "تم إنشاء سجل الاسترداد.") \
 X(T_G_UP, "Up", "للأعلى") \
X(T_G_ROOT, "Archive root", "جذر الأرشيف") \
X(T_G_NEW_FOLDER, "New folder in archive…", "مجلد جديد في الأرشيف…") \
X(T_G_RENAME, "Rename / move…", "إعادة تسمية / نقل…") \
X(T_G_EDIT, "Edit and save back", "تعديل وحفظ تلقائي") \
X(T_G_PROPS, "Properties", "خصائص") \
X(T_G_NAME_ENC, "Name encoding", "ترميز الأسماء") \
X(T_G_AUTO, "auto", "تلقائي") \
X(T_G_ADV, "Exclusions", "الاستثناءات") \
X(T_G_EXCLUDE, "Exclude (patterns, comma separated)", "استبعاد (أنماط مفصولة بفواصل)") \
X(T_G_EXCL_VCS, "Skip .git / .svn / .hg", "تخطي .git و .svn و .hg") \
X(T_G_GITIGNORE, "Follow .gitignore files", "اتباع ملفات .gitignore") \
X(T_G_ADD_HERE, "Add %d item(s) to \"%s\" in the archive?", "إضافة %d عنصر إلى \"%s\" داخل الأرشيف؟") \
X(T_G_OPEN_IT, "Open it", "افتحه") \
X(T_G_ADD_IT, "Add to archive", "أضفه للأرشيف") \
X(T_G_NAME_PROMPT, "Name", "الاسم") \
X(T_G_EDITING, "Editing %s - changes are saved back into the archive automatically.", "تعديل %s - التغييرات بتتحفظ في الأرشيف تلقائيًا.") \
X(T_G_ONE_FILE, "Select one file first.", "حدد ملفًا واحدًا أولًا.") \
X(T_G_ONE_ITEM, "Select one item first.", "حدد عنصرًا واحدًا أولًا.") \
X(T_G_P_FORMAT, "Format", "الصيغة") \
X(T_G_P_ENC, "Encrypted", "مشفّر") \
X(T_G_P_ENTRIES, "Entries", "العناصر") \
X(T_G_P_SIZE, "Original size", "الحجم الأصلي") \
X(T_G_P_ARC, "Archive size", "حجم الأرشيف") \
X(T_G_P_RATIO, "Saved", "التوفير") \
X(T_G_P_REC, "Recovery record", "سجل الاسترداد") \
X(T_G_YES, "yes", "نعم") \
X(T_G_NO, "no", "لا") \
X(T_G_FILTER_ARCHIVES, "Archives", "الأرشيفات")

typedef enum {
#define X(id, en, ar) id,
    TR_LIST(X)
#undef X
    T__COUNT
} tr_id;

void        i18n_init(const char *forced);   /* "en", "ar" or NULL = from environment */
int         i18n_is_rtl(void);
const char *tr(tr_id id);
const char *tr_status(helc_status s);

#endif
