#include "i18n.h"

#include <stdlib.h>
#include <string.h>

static int g_lang; /* 0 = en, 1 = ar */

static const char *const table[T__COUNT][2] = {
#define X(id, en, ar) { en, ar },
    TR_LIST(X)
#undef X
};

void i18n_init(const char *forced)
{
    const char *l = forced;
    if (!l) l = getenv("LC_ALL");
    if (!l || !*l) l = getenv("LC_MESSAGES");
    if (!l || !*l) l = getenv("LANGUAGE");
    if (!l || !*l) l = getenv("LANG");
    g_lang = (l && !strncmp(l, "ar", 2)) ? 1 : 0;
}

int i18n_is_rtl(void) { return g_lang == 1; }

const char *tr(tr_id id) { return table[id][g_lang]; }

const char *tr_status(helc_status s)
{
    switch (s) {
    case HELC_OK:                    return tr(T_S_OK);
    case HELC_ERR_INVALID_ARG:       return tr(T_S_INVALID);
    case HELC_ERR_NOMEM:             return tr(T_S_NOMEM);
    case HELC_ERR_IO:                return tr(T_S_IO);
    case HELC_ERR_EXISTS:            return tr(T_S_EXISTS);
    case HELC_ERR_FORMAT:            return tr(T_S_FORMAT);
    case HELC_ERR_UNSUPPORTED:       return tr(T_S_UNSUPPORTED);
    case HELC_ERR_CORRUPT:           return tr(T_S_CORRUPT);
    case HELC_ERR_TRUNCATED:         return tr(T_S_TRUNC);
    case HELC_ERR_PASSWORD_REQUIRED: return tr(T_S_PWREQ);
    case HELC_ERR_BAD_PASSWORD:      return tr(T_S_BADPW);
    case HELC_ERR_UNSAFE_PATH:       return tr(T_S_UNSAFE);
    case HELC_ERR_LIMIT:             return tr(T_S_LIMIT);
    case HELC_ERR_CRYPTO:            return tr(T_S_CRYPTO);
    case HELC_ERR_CANCELLED:         return tr(T_S_CANCEL);
    }
    return tr(T_S_IO);
}
