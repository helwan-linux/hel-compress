#include "lang_manager.h"

#include <string.h>
#include <strings.h>

static const struct { const char *word; command_t cmd; } words[] = {
    /* compress */
    { "compress", CMD_COMPRESS }, { "c", CMD_COMPRESS }, { "create", CMD_COMPRESS },
    { "ضغط", CMD_COMPRESS }, { "اضغط", CMD_COMPRESS },
    { "comprimir", CMD_COMPRESS }, { "压缩", CMD_COMPRESS }, { "壓縮", CMD_COMPRESS },
    { "compresser", CMD_COMPRESS }, { "komprimieren", CMD_COMPRESS },
    { "--compress", CMD_COMPRESS }, { "--compress-dir", CMD_COMPRESS },
    /* extract */
    { "extract", CMD_EXTRACT }, { "x", CMD_EXTRACT }, { "decompress", CMD_EXTRACT }, { "unpack", CMD_EXTRACT },
    { "فك", CMD_EXTRACT }, { "استخراج", CMD_EXTRACT }, { "افتح", CMD_EXTRACT },
    { "descomprimir", CMD_EXTRACT }, { "extraer", CMD_EXTRACT },
    { "解压", CMD_EXTRACT }, { "解壓", CMD_EXTRACT }, { "提取", CMD_EXTRACT },
    { "decompresser", CMD_EXTRACT }, { "extraire", CMD_EXTRACT },
    { "entpacken", CMD_EXTRACT }, { "extrahieren", CMD_EXTRACT },
    { "--extract", CMD_EXTRACT }, { "--decompress", CMD_EXTRACT },
    /* list */
    { "list", CMD_LIST }, { "l", CMD_LIST }, { "ls", CMD_LIST },
    { "عرض", CMD_LIST }, { "قائمة", CMD_LIST },
    { "listar", CMD_LIST }, { "列表", CMD_LIST }, { "lister", CMD_LIST }, { "auflisten", CMD_LIST },
    { "--list", CMD_LIST },
    /* test */
    { "test", CMD_TEST }, { "t", CMD_TEST }, { "verify", CMD_TEST },
    { "اختبار", CMD_TEST }, { "فحص", CMD_TEST },
    { "probar", CMD_TEST }, { "测试", CMD_TEST }, { "測試", CMD_TEST }, { "tester", CMD_TEST }, { "testen", CMD_TEST },
    /* formats */
    { "formats", CMD_FORMATS }, { "--formats", CMD_FORMATS }, { "صيغ", CMD_FORMATS }, { "الصيغ", CMD_FORMATS },
    /* modify / volumes / recovery */
    { "add", CMD_ADD }, { "a", CMD_ADD }, { "update", CMD_ADD }, { "u", CMD_ADD }, { "اضافة", CMD_ADD }, { "أضف", CMD_ADD },
    { "rm", CMD_REMOVE }, { "remove", CMD_REMOVE }, { "delete", CMD_REMOVE }, { "حذف", CMD_REMOVE }, { "احذف", CMD_REMOVE },
    { "mv", CMD_MOVE }, { "move", CMD_MOVE }, { "rename", CMD_MOVE }, { "نقل", CMD_MOVE }, { "انقل", CMD_MOVE }, { "اعادة_تسمية", CMD_MOVE },
    { "mkdir", CMD_MKDIR }, { "مجلد", CMD_MKDIR }, { "انشئ_مجلد", CMD_MKDIR },
    { "doctor", CMD_DOCTOR }, { "تشخيص", CMD_DOCTOR },
    { "split", CMD_SPLIT }, { "تقسيم", CMD_SPLIT }, { "قسم", CMD_SPLIT },
    { "join", CMD_JOIN }, { "دمج", CMD_JOIN },
    { "protect", CMD_PROTECT }, { "حماية", CMD_PROTECT }, { "احمي", CMD_PROTECT },
    { "repair", CMD_REPAIR }, { "اصلاح", CMD_REPAIR }, { "إصلاح", CMD_REPAIR },
    /* meta */
    { "help", CMD_HELP }, { "-h", CMD_HELP }, { "--help", CMD_HELP }, { "مساعدة", CMD_HELP },
    { "version", CMD_VERSION }, { "-V", CMD_VERSION }, { "--version", CMD_VERSION },
};

command_t lm_command(const char *word)
{
    for (size_t i = 0; i < sizeof words / sizeof *words; i++)
        if (!strcasecmp(word, words[i].word)) return words[i].cmd;
    return CMD_NONE;
}
