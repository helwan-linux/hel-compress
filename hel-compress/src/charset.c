/*
 * charset.c - names stored in a legacy encoding.
 *
 * Old zip/tar/cpio archives (WinRAR, Windows Explorer, DOS tools) store names in the OEM or ANSI
 * code page of the machine that made them, without saying which. Arabic Windows uses CP720
 * (OEM) or CP1256 (ANSI); read as UTF-8 the names are garbage. Names that are valid UTF-8 are
 * never touched. Otherwise the encoding is guessed by decoding with each candidate and scoring
 * the result (letters of one script good; box-drawing / control / stray symbols bad), with a
 * small bonus for the user's language. The guess is remembered for the rest of the archive.
 * `--charset NAME` (or o->charset) overrides it.
 */
#include "internal.h"

#include <errno.h>
#include <iconv.h>
#include <stdlib.h>

static const uint16_t cp720[128] = {
    0x0080, 0x0081, 0x00E9, 0x00E2, 0x0084, 0x00E0, 0x0086, 0x00E7,
    0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x008D, 0x008E, 0x008F,
    0x0090, 0x0651, 0x0652, 0x00F4, 0x00A4, 0x0640, 0x00FB, 0x00F9,
    0x0621, 0x0622, 0x0623, 0x0624, 0x00A3, 0x0625, 0x0626, 0x0627,
    0x0628, 0x0629, 0x062A, 0x062B, 0x062C, 0x062D, 0x062E, 0x062F,
    0x0630, 0x0631, 0x0632, 0x0633, 0x0634, 0x0635, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
    0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F,
    0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B,
    0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x0636, 0x0637, 0x0638, 0x0639, 0x063A, 0x0641, 0x00B5, 0x0642,
    0x0643, 0x0644, 0x0645, 0x0646, 0x0647, 0x0648, 0x0649, 0x064A,
    0x2261, 0x064B, 0x064C, 0x064D, 0x064E, 0x064F, 0x0650, 0x2248,
    0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
};

const char *const helc_charsets[] = {
    "UTF-8", "CP1256", "CP720", "CP437", "CP1252", "CP1251", "CP866",
    "CP1253", "CP1255", "CP1250", "GBK", "SJIS", "CP949", NULL
};

int helc_valid_utf8(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if (*p < 0x80) { p++; continue; }
        int n = (*p >= 0xF0 && *p < 0xF5) ? 3 : (*p >= 0xE0) ? 2 : (*p >= 0xC2 && *p < 0xE0) ? 1 : -1;
        if (n < 0 || *p >= 0xF5) return 0;
        for (int i = 1; i <= n; i++)
            if ((p[i] & 0xC0) != 0x80) return 0;
        if (n == 2 && p[0] == 0xE0 && p[1] < 0xA0) return 0;             /* overlong */
        if (n == 2 && p[0] == 0xED && p[1] >= 0xA0) return 0;            /* surrogate */
        if (n == 3 && ((p[0] == 0xF0 && p[1] < 0x90) || (p[0] == 0xF4 && p[1] >= 0x90))) return 0;
        p += n + 1;
    }
    return 1;
}

static int put_utf8(char *o, size_t cap, size_t *len, uint32_t c)
{
    char t[4];
    int n = c < 0x80 ? (t[0] = (char)c, 1)
          : c < 0x800 ? (t[0] = (char)(0xC0 | c >> 6), t[1] = (char)(0x80 | (c & 0x3F)), 2)
          : (t[0] = (char)(0xE0 | c >> 12), t[1] = (char)(0x80 | ((c >> 6) & 0x3F)), t[2] = (char)(0x80 | (c & 0x3F)), 3);
    if (*len + (size_t)n + 1 > cap) return -1;
    memcpy(o + *len, t, (size_t)n);
    *len += (size_t)n;
    o[*len] = 0;
    return 0;
}

static int decode_with(const char *cs, const char *in, char *out, size_t cap)
{
    if (!strcmp(cs, "CP720")) {
        size_t len = 0;
        out[0] = 0;
        for (const unsigned char *p = (const unsigned char *)in; *p; p++)
            if (put_utf8(out, cap, &len, *p < 0x80 ? *p : cp720[*p - 0x80]) != 0) return -1;
        return 0;
    }
    iconv_t cd = iconv_open("UTF-8", cs);
    if (cd == (iconv_t)-1) return -1;
    char *ip = (char *)in, *op = out;
    size_t il = strlen(in), ol = cap - 1;
    size_t r = iconv(cd, &ip, &il, &op, &ol);
    iconv_close(cd);
    if (r == (size_t)-1 || il != 0) return -1;
    *op = 0;
    return 0;
}

static double score_text(const char *s)
{
    double sc = 0;
    int latin_acc = 0, arabic = 0, ascii_letters = 0, other_script = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t c;
        if (*p < 0x80) { c = *p++; if (c < 0x20) sc -= 5; else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') ascii_letters = 1; continue; }
        if (*p < 0xE0) { c = (uint32_t)(*p & 0x1F) << 6 | (p[1] & 0x3F); p += 2; }
        else if (*p < 0xF0) { c = (uint32_t)(*p & 0x0F) << 12 | (uint32_t)(p[1] & 0x3F) << 6 | (p[2] & 0x3F); p += 3; }
        else { c = 0x10000; p += 4; }
        if (c >= 0x80 && c < 0xA0) sc -= 6;
        else if (c >= 0x0600 && c <= 0x06FF) { sc += (c == 0x0640 || (c >= 0x064B && c <= 0x0652)) ? 0.5 : 2; arabic = 1; other_script = 1; }
        else if (c >= 0x0400 && c <= 0x04FF) { sc += 2; other_script = 1; }
        else if (c >= 0x0590 && c <= 0x05FF) { sc += 2; other_script = 1; }
        else if (c >= 0x0370 && c <= 0x03FF) sc += 1.5;
        else if (c >= 0x4E00 && c <= 0x9FFF) sc += 1.5;
        else if (c >= 0x3040 && c <= 0x30FF) sc += 2;
        else if (c >= 0xAC00 && c <= 0xD7A3) sc += 2;
        else if (c >= 0x00C0 && c <= 0x00FF) { sc += 1; latin_acc = 1; }
        else if (c >= 0x2500 && c <= 0x25FF) sc -= 4;
        else if (c >= 0x2190 && c <= 0x22FF) sc -= 3;
        else if (c >= 0x00A0 && c <= 0x00BF) sc -= 1.5;
        else if (c >= 0x2010 && c <= 0x203A) sc -= 1;
        else sc -= 0.5;
    }
    if (arabic && latin_acc) sc -= 3;
    if (ascii_letters && other_script) sc -= 3;      /* "cafВ": a Latin word with one foreign letter */
    return sc;
}

static const char *locale_hint(void)
{
    const char *l = getenv("LC_ALL");
    if (!l || !*l) l = getenv("LC_CTYPE");
    if (!l || !*l) l = getenv("LANG");
    return l ? l : "";
}

static double locale_bonus(const char *cs, const char *loc)
{
    struct { const char *lang, *a, *b; } t[] = {
        { "ar", "CP1256", "CP720" }, { "fa", "CP1256", "CP720" }, { "ru", "CP1251", "CP866" }, { "uk", "CP1251", "CP866" },
        { "el", "CP1253", "CP737" }, { "he", "CP1255", "CP862" }, { "zh", "GBK", "GBK" }, { "ja", "SJIS", "SJIS" },
        { "ko", "CP949", "CP949" }, { "pl", "CP1250", "CP852" }, { "cs", "CP1250", "CP852" },
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        if (!strncmp(loc, t[i].lang, 2) && (!strcmp(cs, t[i].a) || !strcmp(cs, t[i].b))) return 1.5;
    return 0;
}

const char *helc_decode_name(namedec_t *nd, const char *raw, const char *forced, char *out, size_t cap)
{
    if (!raw) return NULL;
    if (helc_valid_utf8(raw) || (forced && !strcasecmp(forced, "UTF-8"))) return raw;
    if (forced && *forced && strcasecmp(forced, "auto") != 0) {
        if (decode_with(forced, raw, out, cap) == 0) return out;
        return raw;
    }
    if (nd && nd->cs[0] && decode_with(nd->cs, raw, out, cap) == 0 && score_text(out) > -2) return out;
    const char *loc = locale_hint();
    double best = -1e9;
    const char *bestcs = NULL;
    char tmp[2048];
    static const char *cands[] = { "CP1256", "CP720", "CP437", "CP1252", "CP1251", "CP866", "CP1253", "CP1255", "GBK", "SJIS", "CP949", NULL };
    for (int i = 0; cands[i]; i++) {
        int east = !strcmp(cands[i], "GBK") || !strcmp(cands[i], "SJIS") || !strcmp(cands[i], "CP949");
        if (east && locale_bonus(cands[i], loc) == 0) continue;           /* only when the language suggests it */
        if (decode_with(cands[i], raw, tmp, sizeof tmp) != 0) continue;
        double s = score_text(tmp) + locale_bonus(cands[i], loc) - i * 0.01;
        if (s > best) { best = s; bestcs = cands[i]; }
    }
    if (!bestcs || decode_with(bestcs, raw, out, cap) != 0) return raw;
    if (nd) snprintf(nd->cs, sizeof nd->cs, "%s", bestcs);
    return out;
}
