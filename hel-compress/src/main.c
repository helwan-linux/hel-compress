/* main.c - hel-compress command line interface */
#define _GNU_SOURCE
#include "helc.h"
#include "i18n.h"
#include "lang_manager.h"
#include "utils.h"

#include <errno.h>
#include <strings.h>
#include <getopt.h>
#include <locale.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define EXIT_ERR 1
#define EXIT_USAGE 2
#define EXIT_PASSWORD 3
#define EXIT_DAMAGED 4
#define EXIT_CANCELLED 130

static volatile sig_atomic_t g_intr;
static void on_signal(int s) { (void)s; g_intr = 1; }

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

typedef struct {
    int quiet, verbose, tty;
    double start;
    int drew;
} ui_t;
static ui_t ui;

static void clear_progress(void)
{
    if (ui.drew) {
        fprintf(stderr, "\r%*s\r", term_width() - 1, "");
        ui.drew = 0;
    }
}

static int cli_progress(const helc_progress *p, void *user)
{
    (void)user;
    if (g_intr) return 1;
    if (ui.quiet || !ui.tty) return 0;

    int width = term_width();
    double frac = p->total ? (double)p->done / (double)p->total : 0.0;
    if (frac > 1.0) frac = 1.0;
    double el = now_s() - ui.start;
    uint64_t rate = el > 0.05 ? (uint64_t)((double)p->done / el) : 0;
    char rs[32];
    fmt_size(rate, rs, sizeof rs);

    char head[96];
    int bar = 20, fill = (int)(frac * bar);
    char b[32];
    for (int i = 0; i < bar; i++) b[i] = i < fill ? '#' : '.';
    b[bar] = 0;
    int hl = snprintf(head, sizeof head, "[%s] %3d%% %s/s ", b, (int)(frac * 100), rs);

    char name[512];
    size_t o = 0;
    int room = width - 1 - hl;
    for (const unsigned char *s = (const unsigned char *)(p->current ? p->current : ""); *s && o < sizeof name - 8; s++)
        name[o++] = (*s < 0x20 || *s == 0x7f) ? '?' : (char)*s;
    name[o] = 0;
    if (room < 4) room = 4;
    if ((int)o > room) {                       /* keep the tail, cut on a UTF-8 boundary */
        size_t cut = o - (size_t)room + 1;
        while (cut < o && ((unsigned char)name[cut] & 0xC0) == 0x80) cut++;
        memmove(name + 1, name + cut, o - cut + 1);
        name[0] = '~';
    }
    fprintf(stderr, "\r%s%s\033[K", head, name);
    ui.drew = 1;
    return 0;
}

static void print_error(helc_status st, const helc_options *o)
{
    clear_progress();
    fprintf(stderr, "hel-compress: %s: %s\n", tr(T_ERROR), tr_status(st));
    if (o && o->detail[0]) {
        fputs("  ", stderr);
        print_name(stderr, o->detail);
        fputc('\n', stderr);
    }
}

static int exit_code(helc_status st)
{
    switch (st) {
    case HELC_OK: return 0;
    case HELC_ERR_PASSWORD_REQUIRED:
    case HELC_ERR_BAD_PASSWORD: return EXIT_PASSWORD;
    case HELC_ERR_CORRUPT:
    case HELC_ERR_TRUNCATED:
    case HELC_ERR_FORMAT:
    case HELC_ERR_UNSUPPORTED:
    case HELC_ERR_UNSAFE_PATH: return EXIT_DAMAGED;
    case HELC_ERR_CANCELLED: return EXIT_CANCELLED;
    default: return EXIT_ERR;
    }
}

static int usage_error(const char *fmt, const char *arg)
{
    fprintf(stderr, "hel-compress: ");
    fprintf(stderr, fmt, arg);
    fputc('\n', stderr);
    return EXIT_USAGE;
}

/* ------------------------------------------------------------------ */
typedef struct {
    command_t cmd;
    const char *output, *dir, *pwfile, *format, *encryption;
    int algo_given;
    int pwstdin, encrypt, force, no_smart, no_solid, noprompt;
    helc_algo algo;
    int level, threads;
    uint64_t chunk, split;
    int recovery;
    const char *charset, *into;
    const char *excl[256], *exclf[32];
    int nexcl, nexclf, excl_vcs, gitignore, no_autorepair;
    const char *only[64];
    int nonly;
    helc_kdf kdf;
    char **pos;
    int npos;
} cli_t;

static char pwbuf[1024];
static int pw_set;

/* Password from a non-interactive source, if one was configured. */
static int noninteractive_pw(const cli_t *c)
{
    if (c->pwfile) {
        if (read_password_file(c->pwfile, pwbuf, sizeof pwbuf) != 0) {
            fprintf(stderr, "hel-compress: %s: %s\n", c->pwfile, strerror(errno));
            return -1;
        }
        return 1;
    }
    if (c->pwstdin) {
        if (read_password_stdin(pwbuf, sizeof pwbuf) != 0) return -1;
        return 1;
    }
    const char *e = getenv("HELC_PASSWORD");
    if (e && *e) {
        snprintf(pwbuf, sizeof pwbuf, "%s", e);
        return 1;
    }
    return 0;
}

static int ask_password(int confirm)
{
    if (prompt_password(tr(T_PW_PROMPT), pwbuf, sizeof pwbuf) != 0) {
        fprintf(stderr, "hel-compress: %s\n", tr(T_PW_NOTTY));
        return -1;
    }
    if (confirm) {
        char again[1024];
        if (prompt_password(tr(T_PW_CONFIRM), again, sizeof again) != 0 || strcmp(again, pwbuf) != 0) {
            fprintf(stderr, "hel-compress: %s\n", tr(T_PW_MISMATCH));
            return -1;
        }
    }
    return 0;
}

static void apply_common(const cli_t *c, helc_options *o)
{
    helc_options_init(o);
    o->algo = c->algo_given ? c->algo : HELC_ALGO_AUTO;
    o->encryption = c->encryption;
    o->level = c->level;
    o->threads = c->threads;
    o->chunk_size = (uint32_t)c->chunk;
    o->kdf = c->kdf;
    o->overwrite = c->force;
    o->smart_store = !c->no_smart;
    o->solid = !c->no_solid;
    o->progress = cli_progress;
    o->charset = c->charset;
    o->exclude = c->excl; o->n_exclude = c->nexcl;
    o->exclude_from = c->exclf; o->n_exclude_from = c->nexclf;
    o->exclude_vcs = c->excl_vcs; o->gitignore = c->gitignore;
    o->split_size = c->split;
    o->recovery = c->recovery;
    o->only = c->nonly ? c->only : NULL;
    o->n_only = c->nonly;
}

/* ------------------------------------------------------------------ */
static int has_suffix(const char *s, const char *suf)
{
    size_t n = strlen(s), l = strlen(suf);
    return n > l && !strcasecmp(s + n - l, suf);
}

/* "a.tar.zst.hce" -> format of "a.tar.zst" */
static const helc_format_info *format_of_output(const char *out)
{
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s", out);
    size_t n = strlen(tmp);
    if (has_suffix(tmp, ".hce") || has_suffix(tmp, ".gpg")) tmp[n - 4] = 0;
    return helc_format_for_filename(tmp);
}

static int cmd_compress(cli_t *c)
{
    if (c->npos < 1) return usage_error("%s", tr(T_NEED_INPUT));
    int nin = c->npos;
    char outbuf[4096];
    const char *out = c->output;
    if (!out && nin >= 2) {
        const char *last = c->pos[nin - 1];
        struct stat ls;
        size_t l = strlen(last);
        int is_hc = l > 3 && !strcmp(last + l - 3, ".hc");
        if (is_hc || (helc_format_for_filename(last) && lstat(last, &ls) != 0)) { out = last; nin--; }
    }
    /* output format: -F, else the extension of the output name, else hc */
    const helc_format_info *fi = NULL;
    if (c->format) {
        fi = helc_format_find(c->format);
        if (!fi) return usage_error(tr(T_BAD_FORMAT), c->format);
    } else if (out) {
        fi = format_of_output(out);
    }
    if (!fi) fi = helc_format_find("hc");
    if (!out) {
        char tmp[4096];
        snprintf(tmp, sizeof tmp, "%s", c->pos[0]);
        size_t l = strlen(tmp);
        while (l > 1 && tmp[l - 1] == '/') tmp[--l] = 0;
        const char *base = strrchr(tmp, '/');
        base = base ? base + 1 : tmp;
        if (!*base || !strcmp(base, ".") || !strcmp(base, "..")) base = "archive";
        snprintf(outbuf, sizeof outbuf, "%s%s", base, fi->ext);
        if (c->encrypt || c->encryption) {
            const char *m = c->encryption ? c->encryption : "auto";
            int native_enc = !strcmp(fi->name, "hc") || !strcmp(fi->name, "zip") || !strcmp(fi->name, "7z") || !strcmp(fi->name, "rar");
            size_t room = sizeof outbuf - strlen(outbuf) - 1;
            if (!strcasecmp(m, "seal") || (!strcasecmp(m, "auto") && !native_enc)) strncat(outbuf, ".hce", room);
            else if (!strcasecmp(m, "gpg")) strncat(outbuf, ".gpg", room);
        }
        out = outbuf;
    }

    helc_options o;
    apply_common(c, &o);
    o.format = fi->name;
    if (!fi->available) {
        fprintf(stderr, "hel-compress: ");
        fprintf(stderr, tr(T_FORMAT_MISSING), fi->name);
        fputc('\n', stderr);
        return EXIT_ERR;
    }
    if (c->encryption && !c->encrypt) c->encrypt = 1;
    if (c->encrypt) {
        const char *m = c->encryption ? c->encryption : "auto";
        int native_enc = !strcmp(fi->name, "hc") || !strcmp(fi->name, "zip") || !strcmp(fi->name, "7z") || !strcmp(fi->name, "rar");
        const char *want = !strcasecmp(m, "seal") || (!strcasecmp(m, "auto") && !native_enc) ? ".hce" : !strcasecmp(m, "gpg") ? ".gpg" : NULL;
        if (want && !has_suffix(out, want) && strlen(out) + 5 < sizeof outbuf) {
            if (out != outbuf) snprintf(outbuf, sizeof outbuf, "%s", out);
            strcat(outbuf, want);
            out = outbuf;
        }
    }
    if (c->encrypt) {
        int r = noninteractive_pw(c);
        if (r < 0) return EXIT_ERR;
        if (r == 0) {
            if (c->noprompt) { fprintf(stderr, "hel-compress: %s\n", tr(T_PW_NOTTY)); return EXIT_ERR; }
            if (ask_password(1) != 0) return EXIT_ERR;
        }
        o.password = pwbuf;
        pw_set = 1;
    }
    if (ui.verbose)
        fprintf(stderr, "format=%s algo=%s level=%d threads=%d chunk=%llu%s\n", fi->name, helc_algo_name(o.algo), o.level,
                o.threads, (unsigned long long)o.chunk_size, o.password ? " encrypted" : "");

    helc_stats st;
    ui.start = now_s();
    helc_status rc = helc_create((const char *const *)c->pos, nin, out, &o, &st);
    double el = now_s() - ui.start;
    if (rc != HELC_OK) {
        print_error(rc, &o);
        return exit_code(rc);
    }
    clear_progress();
    if (!ui.quiet) {
        char a[32], b[32], r[32];
        fmt_size(st.raw_bytes, a, sizeof a);
        fmt_size(st.archive_bytes, b, sizeof b);
        fmt_size(el > 0 ? (uint64_t)((double)st.raw_bytes / el) : st.raw_bytes, r, sizeof r);
        double saved = st.raw_bytes ? 100.0 * (1.0 - (double)st.archive_bytes / (double)st.raw_bytes) : 0.0;
        printf("%s: ", out);
        printf(tr(T_SUM_CREATE), (unsigned long long)st.files, (unsigned long long)st.dirs, a, b, saved, el, r);
        putchar('\n');
        if (st.skipped) { printf("%s: ", tr(T_WARNING)); printf(tr(T_SKIPPED_TYPE), (unsigned long long)st.skipped); putchar('\n'); }
    }
    return 0;
}

static int has_recovery(const char *archive)
{
    char p[4200];
    helc_recovery_path(archive, p, sizeof p);
    if (access(p, R_OK) == 0) return 1;
    size_t n = strlen(archive), d = 0;                 /* a volume set: record belongs to the joined name */
    while (d < n && archive[n - 1 - d] >= '0' && archive[n - 1 - d] <= '9') d++;
    if (d >= 3 && d < n && archive[n - 1 - d] == '.') {
        snprintf(p, sizeof p, "%.*s.hcr", (int)(n - d - 1), archive);
        return access(p, R_OK) == 0;
    }
    return 0;
}

typedef struct { int verbose; } list_ctx;

static int list_cb(const helc_entry *e, void *u)
{
    list_ctx *lc = u;
    char mode[11], size[32], when[32];
    fmt_mode((int)e->kind, e->mode, mode);
    when[0] = 0;
    if (lc->verbose || 1) fmt_time(e->mtime, when, sizeof when);
    if (e->kind == HELC_ENTRY_FILE) snprintf(size, sizeof size, "%llu", (unsigned long long)e->size);
    else snprintf(size, sizeof size, "-");
    printf("%s %12s  %s  ", mode, size, when);
    print_name(stdout, e->path);
    if (e->kind == HELC_ENTRY_SYMLINK && e->link) { fputs(" -> ", stdout); print_name(stdout, e->link); }
    putchar('\n');
    return g_intr ? 1 : 0;
}

/* Runs a read-side command, asking for the password when the archive needs one. */
static int cmd_read(cli_t *c)
{
    if (c->npos < 1) return usage_error("%s", tr(T_NEED_ARCHIVE));
    const char *archive = c->pos[0];
    const char *dest = c->dir ? c->dir : (c->npos >= 2 ? c->pos[1] : ".");

    helc_options o;
    apply_common(c, &o);
    if (c->cmd == CMD_LIST) o.progress = NULL;

    int fixed = noninteractive_pw(c);
    if (fixed < 0) return EXIT_ERR;
    if (fixed) o.password = pwbuf;

    helc_stats st;
    helc_status rc;
    int attempts = 0, repaired_once = 0;
    ui.start = now_s();
    list_ctx lc = { ui.verbose };
    for (;;) {
        memset(&st, 0, sizeof st);
        if (c->cmd == CMD_EXTRACT) rc = helc_extract(archive, dest, &o, &st);
        else if (c->cmd == CMD_TEST) rc = helc_test(archive, &o, &st);
        else rc = helc_list(archive, &o, list_cb, &lc, &st);

        if ((rc == HELC_ERR_CORRUPT || rc == HELC_ERR_TRUNCATED) && c->cmd != CMD_LIST && !c->no_autorepair &&
            !repaired_once && has_recovery(archive) && !g_intr) {
            /* a recovery record is next to it: try to repair, then run the command again */
            repaired_once = 1;
            clear_progress();
            fprintf(stderr, "hel-compress: %s\n", tr(T_RS_AUTO));
            helc_options ro;
            helc_options_init(&ro);
            ro.progress = o.progress;
            int nfix = 0;
            if (helc_repair(archive, &ro, &nfix) == HELC_OK) {
                clear_progress();
                fprintf(stderr, "hel-compress: ");
                fprintf(stderr, tr(T_RS_FIXED), nfix, archive);
                fputc('\n', stderr);
                ui.start = now_s();
                continue;
            }
            clear_progress();
            fprintf(stderr, "hel-compress: %s\n", ro.detail[0] ? ro.detail : "repair failed");
        }
        int pw_problem = rc == HELC_ERR_PASSWORD_REQUIRED || rc == HELC_ERR_BAD_PASSWORD;
        if (!pw_problem || fixed || c->noprompt || g_intr) break;
        if (rc == HELC_ERR_BAD_PASSWORD) {
            clear_progress();
            fprintf(stderr, "hel-compress: %s\n", tr_status(rc));
        }
        if (++attempts > 3) { fprintf(stderr, "hel-compress: %s\n", tr(T_PW_TRIES)); break; }
        if (ask_password(0) != 0) return EXIT_PASSWORD;
        o.password = pwbuf;
        pw_set = 1;
        ui.start = now_s();
    }
    double el = now_s() - ui.start;
    if (rc != HELC_OK) {
        print_error(rc, &o);
        if ((rc == HELC_ERR_CORRUPT || rc == HELC_ERR_TRUNCATED) && has_recovery(archive)) {
            fprintf(stderr, "hel-compress: ");
            fprintf(stderr, tr(T_RS_HINT), archive);
            fputc('\n', stderr);
        }
        return exit_code(rc);
    }
    clear_progress();

    char a[32];
    fmt_size(st.raw_bytes, a, sizeof a);
    if (c->cmd == CMD_LIST) {
        printf(tr(T_SUM_LIST), (unsigned long long)st.files, (unsigned long long)st.dirs,
               (unsigned long long)st.symlinks, a);
        putchar('\n');
    } else if (!ui.quiet) {
        if (c->cmd == CMD_EXTRACT) printf(tr(T_SUM_EXTRACT), (unsigned long long)st.files, (unsigned long long)st.dirs, a, el);
        else printf(tr(T_SUM_TEST), (unsigned long long)st.files, (unsigned long long)st.dirs, a);
        putchar('\n');
    }
    if (st.skipped && c->cmd == CMD_EXTRACT && !ui.quiet) {
        fprintf(stderr, "%s: ", tr(T_WARNING));
        fprintf(stderr, tr(T_SKIPPED), (unsigned long long)st.skipped);
        fputc('\n', stderr);
    }
    return 0;
}

/* password for an existing archive: configured source, else ask (when it is encrypted) */
static int need_archive_password(cli_t *c, helc_options *o, const char *archive)
{
    int fixed = noninteractive_pw(c);
    if (fixed < 0) return -1;
    if (fixed) { o->password = pwbuf; pw_set = 1; return 0; }
    helc_info info;
    if (helc_probe(archive, &info) == HELC_OK && info.encrypted) {
        if (c->noprompt) { fprintf(stderr, "hel-compress: %s\n", tr(T_PW_NOTTY)); return -1; }
        if (ask_password(0) != 0) return -1;
        o->password = pwbuf;
        pw_set = 1;
    }
    return 0;
}

static int cmd_modify(cli_t *c)
{
    if (c->npos < 2) return usage_error("%s", tr(T_NEED_ITEMS));
    const char *archive = c->pos[0];
    helc_options o;
    apply_common(c, &o);
    o.split_size = 0;
    o.only = NULL; o.n_only = 0;
    if (need_archive_password(c, &o, archive) != 0) return EXIT_PASSWORD;
    helc_stats st;
    ui.start = now_s();
    helc_edit ed;
    memset(&ed, 0, sizeof ed);
    const char *const *items = (const char *const *)c->pos + 1;
    int nit = c->npos - 1;
    switch (c->cmd) {
    case CMD_ADD:    ed.add = items; ed.n_add = nit; ed.into = c->into; break;
    case CMD_MOVE:
        if (nit < 2) return usage_error("%s", "mv needs: ARCHIVE FROM TO");
        ed.mv = items; ed.n_mv = nit / 2; break;
    case CMD_MKDIR:  ed.mkdirs = items; ed.n_mkdirs = nit; break;
    default:         ed.remove = items; ed.n_remove = nit; break;
    }
    helc_status rc = helc_edit_archive(archive, &ed, &o, &st);
    if (rc != HELC_OK) { print_error(rc, &o); return exit_code(rc); }
    clear_progress();
    if (!ui.quiet) {
        char b[32];
        fmt_size(st.archive_bytes, b, sizeof b);
        printf(tr(T_SUM_UPDATE), archive, b);
        putchar('\n');
    }
    return 0;
}

static int cmd_split(cli_t *c)
{
    if (c->npos < 1) return usage_error("%s", tr(T_NEED_ARCHIVE));
    uint64_t size = c->split;
    if (c->npos >= 2 && (parse_size(c->pos[1], &size) != 0 || size < 1024)) return usage_error(tr(T_BAD_NUM), c->pos[1]);
    if (!size) return usage_error("%s", tr(T_NEED_SIZE));
    helc_options o;
    apply_common(c, &o);
    int n = 0;
    ui.start = now_s();
    helc_status rc = helc_split(c->pos[0], size, &o, &n);
    if (rc != HELC_OK) { print_error(rc, &o); return exit_code(rc); }
    clear_progress();
    if (!ui.quiet) { printf(tr(T_SUM_SPLIT), n, c->pos[0]); putchar('\n'); }
    return 0;
}

static int cmd_join(cli_t *c)
{
    if (c->npos < 1) return usage_error("%s", tr(T_NEED_ARCHIVE));
    char outb[4096];
    const char *out = c->output;
    if (!out) {
        snprintf(outb, sizeof outb, "%s", c->pos[0]);
        size_t n = strlen(outb);
        while (n && outb[n - 1] >= '0' && outb[n - 1] <= '9') n--;
        if (n < 2 || outb[n - 1] != '.') return usage_error("%s", tr(T_NEED_ARCHIVE));
        outb[n - 1] = 0;
        out = outb;
    }
    helc_options o;
    apply_common(c, &o);
    ui.start = now_s();
    helc_status rc = helc_join(c->pos[0], out, &o);
    if (rc != HELC_OK) { print_error(rc, &o); return exit_code(rc); }
    clear_progress();
    if (!ui.quiet) { printf(tr(T_SUM_JOIN), out); putchar('\n'); }
    return 0;
}

static int cmd_protect(cli_t *c)
{
    if (c->npos < 1) return usage_error("%s", tr(T_NEED_ARCHIVE));
    int pct = c->recovery ? c->recovery : 10;
    if (c->npos >= 2) { char *end; long v = strtol(c->pos[1], &end, 10); if (*end || v < 1 || v > 100) return usage_error(tr(T_BAD_NUM), c->pos[1]); pct = (int)v; }
    helc_options o;
    apply_common(c, &o);
    ui.start = now_s();
    helc_status rc = helc_protect(c->pos[0], pct, &o);
    if (rc != HELC_OK) { print_error(rc, &o); return exit_code(rc); }
    helc_recovery_info ri;
    char sp[4200];
    helc_recovery_path(c->pos[0], sp, sizeof sp);
    o.progress = NULL;
    clear_progress();
    if (!ui.quiet && helc_recovery_check(c->pos[0], &ri, &o) == HELC_OK) {
        printf(tr(T_SUM_PROTECT), sp, ri.data_shards, ri.parity_shards, ri.parity_shards);
        putchar('\n');
    }
    return 0;
}

static int cmd_repair(cli_t *c)
{
    if (c->npos < 1) return usage_error("%s", tr(T_NEED_ARCHIVE));
    const char *archive = c->pos[0];
    helc_options o;
    apply_common(c, &o);
    ui.start = now_s();
    helc_recovery_info ri;
    helc_status rc = helc_recovery_check(archive, &ri, &o);
    if (rc != HELC_OK) { print_error(rc, &o); return exit_code(rc); }
    clear_progress();
    if (ri.bad_data == 0 && ri.bad_parity == 0) {
        struct stat sb;
        if (stat(archive, &sb) != 0 || (uint64_t)sb.st_size == ri.file_size) {
            if (!ui.quiet) { printf(tr(T_RS_INTACT), archive); putchar('\n'); }
            return 0;
        }
    }
    if (!ui.quiet) { printf(tr(T_RS_DAMAGE), ri.bad_data, ri.bad_parity, ri.spare_parity); putchar('\n'); }
    int fixed = 0;
    rc = helc_repair(archive, &o, &fixed);
    if (rc != HELC_OK) { print_error(rc, &o); return exit_code(rc); }
    clear_progress();
    if (!ui.quiet) { printf(tr(T_RS_FIXED), fixed, archive); putchar('\n'); }
    return 0;
}

static int path_has(const char *prog, char *where, size_t cap)
{
    const char *path = getenv("PATH");
    if (!path) path = "/usr/bin:/bin";
    char *dup = strdup(path), *save = NULL;
    int found = 0;
    for (char *d = strtok_r(dup, ":", &save); d && !found; d = strtok_r(NULL, ":", &save)) {
        snprintf(where, cap, "%s/%s", *d ? d : ".", prog);
        if (access(where, X_OK) == 0) found = 1;
    }
    free(dup);
    return found;
}

/* what is installed, and which formats each missing program would unlock */
static int cmd_doctor(void)
{
    static const struct { const char *prog, *alt, *what; int must; } t[] = {
        { "7zz", "7z", "7z with encryption and multi-threading", 0 },
        { "unrar", "rar", "reading .rar", 0 },
        { "rar", NULL, "creating .rar (non-free)", 0 },
        { "mksquashfs", NULL, "creating squashfs", 0 },
        { "unsquashfs", NULL, "reading squashfs", 0 },
        { "gpg", NULL, "gpg encryption / .gpg files", 0 },
        { "lrzip", NULL, "lrzip streams", 0 },
        { "brotli", NULL, "brotli (also built in)", 0 },
        { "notify-send", NULL, "desktop notifications from file-manager actions", 0 },
        { "cp", NULL, "adding into archive folders (GUI/--into)", 1 },
    };
    printf("Helwan Compress %s\n\n", HELC_VERSION_STRING);
    int missing = 0;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        char w[4300];
        int ok = path_has(t[i].prog, w, sizeof w);
        const char *shown = t[i].prog;
        if (!ok && t[i].alt && path_has(t[i].alt, w, sizeof w)) { ok = 1; shown = t[i].alt; }
        printf("  %-12s %-8s %s%s%s\n", shown, ok ? "found" : "missing", t[i].what, ok ? "  " : "", ok ? w : "");
        if (!ok) missing++;
    }
    int n = helc_format_count(), avail = 0;
    for (int i = 0; i < n; i++) if (helc_format_at(i)->available) avail++;
    printf("\n%d of %d formats available for creating.\n", avail, n);
    if (missing) printf("Install the missing programs above to unlock more formats and features.\n");
    return 0;
}

static void cmd_formats(void)
{
    static const struct { unsigned f; const char *n; } en[] = {
        { HELC_ENC_NATIVE, "native" }, { HELC_ENC_AES256, "aes256" }, { HELC_ENC_AES128, "aes128" },
        { HELC_ENC_ZIPCRYPT, "zipcrypt" }, { HELC_ENC_SEAL, "seal" }, { HELC_ENC_GPG, "gpg" } };
    printf("%-10s %-11s %-3s %s\n", "FORMAT", "EXT", "OK", "DESCRIPTION");
    for (int i = 0; i < helc_format_count(); i++) {
        const helc_format_info *f = helc_format_at(i);
        printf("%-10s %-11s %-3s %s\n", f->name, f->ext, f->available ? "yes" : "no", f->description);
        if (!f->available && f->requires) printf("%-26s (needs the '%s' program)\n", "", f->requires);
    }
    printf("\n%s\n", tr(T_ENC_HEAD));
    for (int i = 0; i < helc_encryption_count(); i++) {
        const helc_encryption_info *e = helc_encryption_at(i);
        printf("  %-9s %s%s\n", e->name, e->description, e->available ? "" : "  [gpg missing]");
    }
    printf("\n%s\n", tr(T_ENC_USAGE));
    (void)en;
}

/* ------------------------------------------------------------------ */
enum { OPT_ENCRYPTION = 999, OPT_CHUNK = 1000, OPT_PWFILE, OPT_PWSTDIN, OPT_KDF, OPT_NOSMART, OPT_NOSOLID, OPT_NOPROMPT, OPT_LANG, OPT_DECRYPT, OPT_PASSWORD, OPT_SPLIT, OPT_RECOVERY, OPT_CHARSET, OPT_EXCLUDE, OPT_EXCLUDE_FROM, OPT_EXCLUDE_VCS, OPT_GITIGNORE, OPT_INTO, OPT_NOAUTOREPAIR };

static const struct option long_opts[] = {
    { "output", required_argument, 0, 'o' },
    { "directory", required_argument, 0, 'C' },
    { "algo", required_argument, 0, 'a' },
    { "format", required_argument, 0, 'F' },
    { "encryption", required_argument, 0, OPT_ENCRYPTION },
    { "level", required_argument, 0, 'l' },
    { "threads", required_argument, 0, 'j' },
    { "chunk-size", required_argument, 0, OPT_CHUNK },
    { "encrypt", no_argument, 0, 'e' },
    { "decrypt", no_argument, 0, OPT_DECRYPT },
    { "kdf", required_argument, 0, OPT_KDF },
    { "password-file", required_argument, 0, OPT_PWFILE },
    { "password-stdin", no_argument, 0, OPT_PWSTDIN },
    { "password", required_argument, 0, OPT_PASSWORD },
    { "split", required_argument, 0, OPT_SPLIT },
    { "charset", required_argument, 0, OPT_CHARSET },
    { "exclude", required_argument, 0, OPT_EXCLUDE },
    { "exclude-from", required_argument, 0, OPT_EXCLUDE_FROM },
    { "exclude-vcs", no_argument, 0, OPT_EXCLUDE_VCS },
    { "gitignore", no_argument, 0, OPT_GITIGNORE },
    { "into", required_argument, 0, OPT_INTO },
    { "no-auto-repair", no_argument, 0, OPT_NOAUTOREPAIR },
    { "recovery", required_argument, 0, OPT_RECOVERY },
    { "only", required_argument, 0, 'i' },
    { "force", no_argument, 0, 'f' },
    { "no-smart", no_argument, 0, OPT_NOSMART },
    { "no-solid", no_argument, 0, OPT_NOSOLID },
    { "no-prompt", no_argument, 0, OPT_NOPROMPT },
    { "quiet", no_argument, 0, 'q' },
    { "verbose", no_argument, 0, 'v' },
    { "lang", required_argument, 0, OPT_LANG },
    { "help", no_argument, 0, 'h' },
    { "version", no_argument, 0, 'V' },
    { 0, 0, 0, 0 }
};

static int parse_int(const char *name, const char *v, int *out)
{
    char *end;
    long n = strtol(v, &end, 10);
    if (*v == 0 || *end || n < 0 || n > 100000) {
        fprintf(stderr, "hel-compress: ");
        fprintf(stderr, tr(T_BAD_NUM), name, v);
        fputc('\n', stderr);
        return -1;
    }
    *out = (int)n;
    return 0;
}

int main(int argc, char **argv)
{
    setlocale(LC_ALL, "");

    const char *forced = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--lang=", 7)) forced = argv[i] + 7;
        else if (!strcmp(argv[i], "--lang") && i + 1 < argc) forced = argv[i + 1];
    }
    i18n_init(forced);

    if (argc < 2) { printf(tr(T_HELP), HELC_VERSION_STRING); return EXIT_USAGE; }

    /* global options may precede the command word: --lang ar compress ... */
    int ci = 1;
    while (ci < argc) {
        if (!strncmp(argv[ci], "--lang=", 7)) ci++;
        else if (!strcmp(argv[ci], "--lang") && ci + 1 < argc) ci += 2;
        else break;
    }
    if (ci >= argc) { printf(tr(T_HELP), HELC_VERSION_STRING); return EXIT_USAGE; }
    argv += ci - 1;
    argc -= ci - 1;

    cli_t c;
    memset(&c, 0, sizeof c);
    c.algo = HELC_ALGO_ZSTD;
    c.kdf = HELC_KDF_MODERATE;
    c.cmd = lm_command(argv[1]);
    if (c.cmd == CMD_HELP) { printf(tr(T_HELP), HELC_VERSION_STRING); return 0; }
    if (c.cmd == CMD_VERSION) { printf("hel-compress %s\n", HELC_VERSION_STRING); return 0; }
    if (c.cmd == CMD_FORMATS) { cmd_formats(); return 0; }
    if (c.cmd == CMD_NONE) return usage_error(tr(T_UNKNOWN_CMD), argv[1]);

    int opt;
    optind = 1;
    while ((opt = getopt_long(argc - 1, argv + 1, "o:C:a:F:l:j:i:efqvhV", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'o': c.output = optarg; break;
        case 'C': c.dir = optarg; break;
        case 'a':
            if (!strcasecmp(optarg, "gzip")) return usage_error("%s", tr(T_GZIP_NOTE));
            if (helc_algo_from_name(optarg, &c.algo) != 0) return usage_error(tr(T_BAD_ALGO), optarg);
            c.algo_given = 1;
            break;
        case 'F': c.format = optarg; break;
        case OPT_ENCRYPTION: c.encryption = optarg; break;
        case 'l': if (parse_int("--level", optarg, &c.level)) return EXIT_USAGE; break;
        case 'j': if (parse_int("--threads", optarg, &c.threads)) return EXIT_USAGE; break;
        case OPT_CHUNK:
            if (parse_size(optarg, &c.chunk) != 0 || c.chunk > 0xFFFFFFFFu) {
                fprintf(stderr, "hel-compress: ");
                fprintf(stderr, tr(T_BAD_NUM), "--chunk-size", optarg);
                fputc('\n', stderr);
                return EXIT_USAGE;
            }
            break;
        case 'e': c.encrypt = 1; break;
        case 'i':
            if (c.nonly >= 64) return usage_error("%s", "too many --only patterns");
            c.only[c.nonly++] = optarg;
            break;
        case OPT_CHARSET: c.charset = optarg; break;
        case OPT_EXCLUDE:
            if (c.nexcl >= 256) return usage_error("%s", "too many --exclude patterns (use --exclude-from FILE)");
            c.excl[c.nexcl++] = optarg;
            break;
        case OPT_EXCLUDE_FROM:
            if (c.nexclf >= 32) return usage_error("%s", "too many --exclude-from files");
            c.exclf[c.nexclf++] = optarg;
            break;
        case OPT_EXCLUDE_VCS: c.excl_vcs = 1; break;
        case OPT_GITIGNORE: c.gitignore = 1; break;
        case OPT_INTO: c.into = optarg; break;
        case OPT_NOAUTOREPAIR: c.no_autorepair = 1; break;
        case OPT_SPLIT:
            if (parse_size(optarg, &c.split) != 0 || c.split < 1024) {
                fprintf(stderr, "hel-compress: ");
                fprintf(stderr, tr(T_BAD_NUM), "--split", optarg);
                fputc('\n', stderr);
                return EXIT_USAGE;
            }
            break;
        case OPT_RECOVERY:
            if (parse_int("--recovery", optarg, &c.recovery) || c.recovery < 1 || c.recovery > 100) return usage_error(tr(T_BAD_NUM), "--recovery");
            break;
        case OPT_DECRYPT: break;                       /* v1 compatibility: detected automatically */
        case OPT_KDF:
            if (!strcmp(optarg, "interactive")) c.kdf = HELC_KDF_INTERACTIVE;
            else if (!strcmp(optarg, "moderate")) c.kdf = HELC_KDF_MODERATE;
            else if (!strcmp(optarg, "sensitive")) c.kdf = HELC_KDF_SENSITIVE;
            else return usage_error(tr(T_BAD_KDF), optarg);
            break;
        case OPT_PWFILE: c.pwfile = optarg; break;
        case OPT_PWSTDIN: c.pwstdin = 1; break;
        case OPT_PASSWORD: return usage_error("%s", tr(T_PW_ARGV));
        case 'f': c.force = 1; break;
        case OPT_NOSMART: c.no_smart = 1; break;
        case OPT_NOSOLID: c.no_solid = 1; break;
        case OPT_NOPROMPT: c.noprompt = 1; break;
        case 'q': ui.quiet = 1; break;
        case 'v': ui.verbose = 1; break;
        case OPT_LANG: break;
        case 'h': printf(tr(T_HELP), HELC_VERSION_STRING); return 0;
        case 'V': printf("hel-compress %s\n", HELC_VERSION_STRING); return 0;
        default: return EXIT_USAGE;
        }
    }
    c.pos = argv + 1 + optind;
    c.npos = argc - 1 - optind;
    ui.tty = isatty(STDERR_FILENO);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int rc;
    switch (c.cmd) {
    case CMD_COMPRESS: rc = cmd_compress(&c); break;
    case CMD_ADD: case CMD_REMOVE: case CMD_MOVE: case CMD_MKDIR: rc = cmd_modify(&c); break;
    case CMD_SPLIT: rc = cmd_split(&c); break;
    case CMD_JOIN: rc = cmd_join(&c); break;
    case CMD_PROTECT: rc = cmd_protect(&c); break;
    case CMD_REPAIR: rc = cmd_repair(&c); break;
    case CMD_DOCTOR: rc = cmd_doctor(); break;
    default: rc = cmd_read(&c); break;
    }
    if (pw_set) explicit_bzero(pwbuf, sizeof pwbuf);
    if (rc == EXIT_CANCELLED) fprintf(stderr, "%s\n", tr(T_ABORTED));
    return rc;
}
