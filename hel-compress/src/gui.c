/* gui.c - Helwan Compress GTK3 front-end. All heavy work runs in a worker
 * thread; the UI thread only polls shared progress state every 100 ms. */
#define _GNU_SOURCE
#include "helc.h"
#include "i18n.h"
#include "utils.h"

#include <gtk/gtk.h>
#include <string.h>
#include <glib/gstdio.h>
#include <sys/stat.h>

typedef enum { JOB_CREATE, JOB_EXTRACT, JOB_TEST, JOB_LIST, JOB_ADD, JOB_REMOVE, JOB_PROTECT, JOB_REPAIR, JOB_RENAME, JOB_MKDIR } job_kind;

typedef struct { char *path; guint64 size; int kind; } row_t;

typedef struct App App;
typedef struct {
    App *app;
    job_kind kind;
    char **inputs;
    int n_inputs;
    char *output, *archive, *dest, *password;
    char **only;                 /* archive paths for selective extract / remove */
    int n_only, percent, fixed;
    char *preview;               /* extract one file to a temp dir, then open it */
    char *into;                  /* add: archive folder that receives the items */
    char **mv; int n_mv;         /* rename: from,to pairs */
    char **mkdirs; int n_mk;
    char **excl; int n_excl;     /* create: exclude patterns */
    int excl_vcs, gitignore;
    char *charset;               /* names in old archives */
    helc_options o;
    helc_stats st;
    helc_status result;
    GThread *thr;
    gint cancel;
    GMutex mu;
    guint64 done, total;
    char *cur;
    GPtrArray *rows;
    guint timer;
    gint64 started;
} Job;

struct App {
    GtkWidget *win, *stack;
    /* compress */
    GtkListStore *in_store;
    GtkWidget *in_view, *algo, *level, *threads, *enc, *pw1, *pw2, *pw_box, *out_entry, *fmt, *encm;
    GPtrArray *fmts;                 /* const helc_format_info *, available formats only */
    GtkWidget *c_bar, *c_status, *c_start, *c_cancel;
    /* extract */
    GtkListStore *list_store;
    GtkWidget *arc_entry, *dest_entry, *x_pw, *x_pw_row, *overwrite;
    GtkWidget *x_bar, *x_status, *x_extract, *x_test, *x_cancel;
    GtkWidget *x_view, *x_filter, *x_extsel, *x_open, *x_modify;
    GtkTreeModel *x_filtered;
    GtkWidget *split, *recovery;
    GPtrArray *tmpdirs;              /* preview directories, removed on exit */
    /* browsing */
    char *cwd;                       /* folder shown inside the archive ("" = root) */
    GtkWidget *x_path, *x_up, *x_charset;
    GtkTreeModel *x_sorted;
    GtkWidget *excl_entry, *excl_vcs, *excl_gi;
    Job *job;
};

static const helc_algo algo_ids[] = { HELC_ALGO_AUTO, HELC_ALGO_ZSTD, HELC_ALGO_XZ, HELC_ALGO_DEFLATE, HELC_ALGO_BZIP2,
                                      HELC_ALGO_STORE, HELC_ALGO_LZMA, HELC_ALGO_PPMD };
#define N_ALGOS ((int)(sizeof algo_ids / sizeof *algo_ids))

static const helc_format_info *cur_format(App *a)
{
    int i = gtk_combo_box_get_active(GTK_COMBO_BOX(a->fmt));
    return (i >= 0 && a->fmts && (guint)i < a->fmts->len) ? g_ptr_array_index(a->fmts, i) : NULL;
}

/* "seal" / "gpg" / "" : the wrapper suffix the chosen encryption adds to the file name */
static const char *cur_enc_name(App *a)
{
    if (!gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->enc))) return NULL;
    return gtk_combo_box_get_active_id(GTK_COMBO_BOX(a->encm));
}

static const char *wrapper_suffix(App *a)
{
    const helc_format_info *f = cur_format(a);
    const char *m = cur_enc_name(a);
    if (!f || !m) return "";
    if (!strcmp(m, "seal")) return ".hce";
    if (!strcmp(m, "gpg")) return ".gpg";
    if (!strcmp(m, "auto") && strcmp(f->name, "hc") && strcmp(f->name, "zip") && strcmp(f->name, "7z") && strcmp(f->name, "rar"))
        return ".hce";
    return "";
}

/* replaces the format/wrapper extension of a file name with the current ones */
static char *with_current_ext(App *a, const char *name)
{
    char *base = g_strdup(name);
    size_t n = strlen(base);
    if ((n > 4 && !g_ascii_strcasecmp(base + n - 4, ".hce")) || (n > 4 && !g_ascii_strcasecmp(base + n - 4, ".gpg"))) base[n -= 4] = 0;
    const helc_format_info *old = helc_format_for_filename(base);
    if (old && n > strlen(old->ext)) base[n - strlen(old->ext)] = 0;
    const helc_format_info *f = cur_format(a);
    char *r = g_strdup_printf("%s%s%s", base, f ? f->ext : ".hc", wrapper_suffix(a));
    g_free(base);
    return r;
}

static void refresh_output_name(App *a)
{
    const char *cur = gtk_entry_get_text(GTK_ENTRY(a->out_entry));
    if (!*cur) return;
    char *n = with_current_ext(a, cur);
    gtk_entry_set_text(GTK_ENTRY(a->out_entry), n);
    g_free(n);
}

/* ------------------------------------------------------------------ */
static void set_busy(App *a, gboolean busy)
{
    gtk_widget_set_sensitive(a->c_start, !busy);
    gtk_widget_set_sensitive(a->x_extract, !busy);
    gtk_widget_set_sensitive(a->x_test, !busy);
    gtk_widget_set_sensitive(a->x_extsel, !busy);
    gtk_widget_set_sensitive(a->x_open, !busy);
    gtk_widget_set_sensitive(a->x_modify, !busy);
    gtk_widget_set_visible(a->c_cancel, busy);
    gtk_widget_set_visible(a->x_cancel, busy);
}

static void job_free(Job *j)
{
    if (j->password) { explicit_bzero(j->password, strlen(j->password)); g_free(j->password); }
    g_strfreev(j->inputs);
    g_free(j->output); g_free(j->archive); g_free(j->dest); g_free(j->cur);
    g_strfreev(j->only); g_free(j->preview);
    g_free(j->into); g_strfreev(j->mv); g_strfreev(j->mkdirs); g_strfreev(j->excl); g_free(j->charset);
    if (j->rows) {
        for (guint i = 0; i < j->rows->len; i++) { row_t *r = g_ptr_array_index(j->rows, i); g_free(r->path); g_free(r); }
        g_ptr_array_free(j->rows, TRUE);
    }
    g_mutex_clear(&j->mu);
    g_free(j);
}

static int job_progress(const helc_progress *p, void *u)
{
    Job *j = u;
    g_mutex_lock(&j->mu);
    j->done = p->done;
    j->total = p->total;
    g_free(j->cur);
    j->cur = g_strdup(p->current ? p->current : "");
    g_mutex_unlock(&j->mu);
    return g_atomic_int_get(&j->cancel);
}

static int job_list_cb(const helc_entry *e, void *u)
{
    Job *j = u;
    row_t *r = g_new0(row_t, 1);
    r->path = g_strdup(e->path);
    r->size = e->size;
    r->kind = e->kind;
    g_ptr_array_add(j->rows, r);
    return g_atomic_int_get(&j->cancel) || j->rows->len >= 200000;
}

static gboolean job_finished(gpointer data);
static void update_nav(App *a);
static void go_to(App *a, const char *dir);
static char *parent_of(const char *p);
static void open_archive_list(App *a);
static GtkWidget *label_row(const char *text, GtkWidget *w);

static gpointer job_thread(gpointer data)
{
    Job *j = data;
    switch (j->kind) {
    case JOB_CREATE:  j->result = helc_create((const char *const *)j->inputs, j->n_inputs, j->output, &j->o, &j->st); break;
    case JOB_EXTRACT:
        j->o.only = (const char *const *)j->only;
        j->o.n_only = j->n_only;
        j->result = helc_extract(j->archive, j->dest, &j->o, &j->st);
        break;
    case JOB_ADD: {
        helc_edit e;
        memset(&e, 0, sizeof e);
        e.add = (const char *const *)j->inputs; e.n_add = j->n_inputs; e.into = j->into;
        j->result = helc_edit_archive(j->archive, &e, &j->o, &j->st);
        break;
    }
    case JOB_RENAME: {
        helc_edit e;
        memset(&e, 0, sizeof e);
        e.mv = (const char *const *)j->mv; e.n_mv = j->n_mv;
        j->result = helc_edit_archive(j->archive, &e, &j->o, &j->st);
        break;
    }
    case JOB_MKDIR: {
        helc_edit e;
        memset(&e, 0, sizeof e);
        e.mkdirs = (const char *const *)j->mkdirs; e.n_mkdirs = j->n_mk;
        j->result = helc_edit_archive(j->archive, &e, &j->o, &j->st);
        break;
    }
    case JOB_REMOVE:  j->result = helc_update(j->archive, NULL, 0, (const char *const *)j->only, j->n_only, &j->o, &j->st); break;
    case JOB_PROTECT: j->result = helc_protect(j->archive, j->percent, &j->o); break;
    case JOB_REPAIR:  j->result = helc_repair(j->archive, &j->o, &j->fixed); break;
    case JOB_TEST:    j->result = helc_test(j->archive, &j->o, &j->st); break;
    case JOB_LIST:    j->result = helc_list(j->archive, &j->o, job_list_cb, j, &j->st); break;
    }
    g_idle_add(job_finished, j);
    return NULL;
}

static gboolean job_tick(gpointer data)
{
    Job *j = data;
    g_mutex_lock(&j->mu);
    double frac = j->total ? (double)j->done / (double)j->total : 0.0;
    char *cur = g_strdup(j->cur ? j->cur : "");
    g_mutex_unlock(&j->mu);
    if (frac > 1.0) frac = 1.0;
    GtkWidget *bar = j->kind == JOB_CREATE ? j->app->c_bar : j->app->x_bar;
    if (j->kind != JOB_LIST) {
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), frac);
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(bar), cur);
    } else {
        gtk_progress_bar_pulse(GTK_PROGRESS_BAR(bar));
    }
    g_free(cur);
    return G_SOURCE_CONTINUE;
}

static void show_status(App *a, job_kind k, const char *msg)
{
    gtk_label_set_text(GTK_LABEL(k == JOB_CREATE ? a->c_status : a->x_status), msg);
}

static gboolean job_finished(gpointer data)
{
    Job *j = data;
    App *a = j->app;
    g_thread_join(j->thr);
    g_source_remove(j->timer);
    set_busy(a, FALSE);
    GtkWidget *bar = j->kind == JOB_CREATE ? a->c_bar : a->x_bar;
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(bar), "");
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), j->result == HELC_OK && j->kind != JOB_LIST ? 1.0 : 0.0);

    char *msg = NULL;
    int relist = 0;
    char *open_after = NULL;
    if (j->result == HELC_OK && (j->kind == JOB_ADD || j->kind == JOB_REMOVE || j->kind == JOB_RENAME || j->kind == JOB_MKDIR)) {
        msg = g_strdup(tr(T_G_UPDATED));
        relist = 1;
    } else if (j->result == HELC_OK && j->kind == JOB_PROTECT) {
        msg = g_strdup(tr(T_G_PROTECTED));
    } else if (j->result == HELC_OK && j->kind == JOB_REPAIR) {
        msg = j->fixed > 0 ? g_strdup_printf(tr(T_RS_FIXED), j->fixed, j->archive) : g_strdup_printf(tr(T_RS_INTACT), j->archive);
    } else if (j->result == HELC_OK) {
        char s1[32], s2[32];
        fmt_size(j->st.raw_bytes, s1, sizeof s1);
        fmt_size(j->st.archive_bytes, s2, sizeof s2);
        double el = (double)(g_get_monotonic_time() - j->started) / 1e6;
        if (j->kind == JOB_CREATE) {
            double saved = j->st.raw_bytes ? 100.0 * (1.0 - (double)j->st.archive_bytes / (double)j->st.raw_bytes) : 0;
            char rate[32];
            fmt_size(el > 0 ? (guint64)((double)j->st.raw_bytes / el) : 0, rate, sizeof rate);
            msg = g_strdup_printf(tr(T_SUM_CREATE), (unsigned long long)j->st.files, (unsigned long long)j->st.dirs,
                                  s1, s2, saved, el, rate);
        } else if (j->kind == JOB_EXTRACT) {
            msg = g_strdup_printf(tr(T_SUM_EXTRACT), (unsigned long long)j->st.files, (unsigned long long)j->st.dirs, s1, el);
            if (j->preview) open_after = g_strdup(j->preview);
            if (j->st.skipped) {
                char *extra = g_strdup_printf(tr(T_SKIPPED), (unsigned long long)j->st.skipped);
                char *both = g_strdup_printf("%s\n%s", msg, extra);
                g_free(msg); g_free(extra);
                msg = both;
            }
        } else if (j->kind == JOB_TEST) {
            msg = g_strdup(tr(T_G_ALL_OK));
        } else {
            gtk_list_store_clear(a->list_store);
            GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
            for (guint i = 0; i < j->rows->len; i++) {
                row_t *r = g_ptr_array_index(j->rows, i);
                char *norm = g_strdup(r->path);
                size_t nl = strlen(norm);
                while (nl > 1 && norm[nl - 1] == '/') norm[--nl] = 0;
                /* folders that exist only implicitly (zip/7z without folder entries) */
                for (char *sl = strchr(norm, '/'); sl; sl = strchr(sl + 1, '/')) {
                    char *par = g_strndup(norm, (gsize)(sl - norm));
                    if (*par && !g_hash_table_contains(seen, par)) {
                        g_hash_table_add(seen, g_strdup(par));
                        GtkTreeIter pit;
                        gtk_list_store_append(a->list_store, &pit);
                        gtk_list_store_set(a->list_store, &pit, 0, par, 1, "", 2, HELC_ENTRY_DIR, -1);
                    }
                    g_free(par);
                }
                if (g_hash_table_contains(seen, norm)) { g_free(norm); continue; }
                char sz[32] = "";
                if (r->kind == HELC_ENTRY_FILE) fmt_size(r->size, sz, sizeof sz);
                GtkTreeIter it;
                gtk_list_store_append(a->list_store, &it);
                gtk_list_store_set(a->list_store, &it, 0, norm, 1, sz, 2, r->kind, -1);
                g_hash_table_add(seen, norm);
            }
            g_hash_table_destroy(seen);
            update_nav(a);
            msg = g_strdup_printf(tr(T_SUM_LIST), (unsigned long long)j->st.files, (unsigned long long)j->st.dirs,
                                  (unsigned long long)j->st.symlinks, s1);
        }
    } else if (j->result == HELC_ERR_PASSWORD_REQUIRED || j->result == HELC_ERR_BAD_PASSWORD) {
        gtk_widget_show(a->x_pw_row);
        gtk_widget_grab_focus(a->x_pw);
        msg = g_strdup(j->result == HELC_ERR_BAD_PASSWORD ? tr_status(j->result) : tr(T_G_PW_NEEDED));
    } else if (j->result == HELC_ERR_CANCELLED) {
        msg = g_strdup(tr(T_S_CANCEL));
    } else {
        msg = j->o.detail[0] ? g_strdup_printf("%s: %s\n%s", tr(T_ERROR), tr_status(j->result), j->o.detail)
                             : g_strdup_printf("%s: %s", tr(T_ERROR), tr_status(j->result));
    }
    show_status(a, j->kind == JOB_CREATE ? JOB_CREATE : JOB_EXTRACT, msg);
    g_free(msg);
    a->job = NULL;
    job_free(j);
    if (open_after) {
        char *uri = g_filename_to_uri(open_after, NULL, NULL);
        if (uri) gtk_show_uri_on_window(GTK_WINDOW(a->win), uri, GDK_CURRENT_TIME, NULL);
        g_free(uri);
        g_free(open_after);
    }
    if (relist) {
        /* the archive changed: show its new contents */
        const char *arc = gtk_entry_get_text(GTK_ENTRY(a->arc_entry));
        if (*arc) open_archive_list(a);
    }
    return G_SOURCE_REMOVE;
}

static void start_job(App *a, Job *j)
{
    j->app = a;
    g_mutex_init(&j->mu);
    j->started = g_get_monotonic_time();
    j->o.progress = job_progress;
    j->o.user = j;
    if (j->kind == JOB_LIST) j->rows = g_ptr_array_new();
    a->job = j;
    set_busy(a, TRUE);
    show_status(a, j->kind == JOB_CREATE ? JOB_CREATE : JOB_EXTRACT, tr(T_G_BUSY));
    j->timer = g_timeout_add(100, job_tick, j);
    j->thr = g_thread_new("helc-job", job_thread, j);
}

static void on_cancel(GtkButton *b, gpointer data)
{
    App *a = data;
    if (a->job) g_atomic_int_set(&a->job->cancel, 1);
}

/* ------------------------------------------------------------------ */
/* Compress page                                                       */
/* ------------------------------------------------------------------ */
static void add_input(App *a, const char *path)
{
    GtkTreeIter it;
    gboolean ok = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(a->in_store), &it);
    while (ok) {                                  /* no duplicates */
        char *p;
        gtk_tree_model_get(GTK_TREE_MODEL(a->in_store), &it, 0, &p, -1);
        int same = !strcmp(p, path);
        g_free(p);
        if (same) return;
        ok = gtk_tree_model_iter_next(GTK_TREE_MODEL(a->in_store), &it);
    }
    gtk_list_store_append(a->in_store, &it);
    gtk_list_store_set(a->in_store, &it, 0, path, -1);
    if (!*gtk_entry_get_text(GTK_ENTRY(a->out_entry))) {
        char *base = g_path_get_basename(path);
        char *dir = g_path_get_dirname(path);
        char *stem = g_strdup_printf("%s/%s", dir, base);
        char *out = with_current_ext(a, stem);
        g_free(stem);
        gtk_entry_set_text(GTK_ENTRY(a->out_entry), out);
        g_free(base); g_free(dir); g_free(out);
    }
}

static void choose_inputs(App *a, gboolean folders)
{
    GtkWidget *d = gtk_file_chooser_dialog_new(folders ? tr(T_G_ADD_FOLDER) : tr(T_G_ADD_FILES), GTK_WINDOW(a->win),
        folders ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER : GTK_FILE_CHOOSER_ACTION_OPEN,
        "_Cancel", GTK_RESPONSE_CANCEL, "_OK", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(d), TRUE);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_ACCEPT) {
        GSList *l = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(d));
        for (GSList *i = l; i; i = i->next) { add_input(a, i->data); g_free(i->data); }
        g_slist_free(l);
    }
    gtk_widget_destroy(d);
}

static void on_add_files(GtkButton *b, gpointer d) { choose_inputs(d, FALSE); }
static void on_add_folder(GtkButton *b, gpointer d) { choose_inputs(d, TRUE); }
static void on_clear(GtkButton *b, gpointer d) { gtk_list_store_clear(((App *)d)->in_store); }

static void on_remove(GtkButton *b, gpointer data)
{
    App *a = data;
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(a->in_view));
    GList *rows = gtk_tree_selection_get_selected_rows(sel, NULL), *refs = NULL;
    for (GList *r = rows; r; r = r->next)
        refs = g_list_prepend(refs, gtk_tree_row_reference_new(GTK_TREE_MODEL(a->in_store), r->data));
    for (GList *r = refs; r; r = r->next) {
        GtkTreePath *p = gtk_tree_row_reference_get_path(r->data);
        GtkTreeIter it;
        if (p && gtk_tree_model_get_iter(GTK_TREE_MODEL(a->in_store), &it, p)) gtk_list_store_remove(a->in_store, &it);
        if (p) gtk_tree_path_free(p);
        gtk_tree_row_reference_free(r->data);
    }
    g_list_free(refs);
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
}

static void on_browse_out(GtkButton *b, gpointer data)
{
    App *a = data;
    GtkWidget *d = gtk_file_chooser_dialog_new(tr(T_G_OUTPUT), GTK_WINDOW(a->win), GTK_FILE_CHOOSER_ACTION_SAVE,
        "_Cancel", GTK_RESPONSE_CANCEL, "_Save", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(d), TRUE);
    const char *cur = gtk_entry_get_text(GTK_ENTRY(a->out_entry));
    if (*cur) gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(d), cur);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_ACCEPT) {
        char *f = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(d));
        gtk_entry_set_text(GTK_ENTRY(a->out_entry), f);
        g_free(f);
    }
    gtk_widget_destroy(d);
}

static void on_algo_changed(GtkComboBox *c, gpointer data)
{
    App *a = data;
    helc_algo al = algo_ids[gtk_combo_box_get_active(c) < 0 ? 0 : gtk_combo_box_get_active(c)];
    int hi = al == HELC_ALGO_ZSTD ? 22 : 9;
    gtk_spin_button_set_range(GTK_SPIN_BUTTON(a->level), 0, hi);          /* 0 = default level */
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(a->level), 0);
    gtk_widget_set_sensitive(a->level, al != HELC_ALGO_STORE);
}

static void on_enc_toggled(GtkToggleButton *t, gpointer data)
{
    App *a = data;
    gboolean on = gtk_toggle_button_get_active(t);
    gtk_widget_set_visible(a->pw_box, on);
    gtk_widget_set_visible(gtk_widget_get_parent(a->encm), on);
    refresh_output_name(a);
}

static void on_encm_changed(GtkComboBox *c, gpointer data) { refresh_output_name(data); }

/* the format decides which encryption methods exist and whether the algorithm is selectable */
static void on_format_changed(GtkComboBox *c, gpointer data)
{
    App *a = data;
    const helc_format_info *f = cur_format(a);
    if (!f) return;
    g_signal_handlers_block_by_func(a->encm, on_encm_changed, a);
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(a->encm));
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(a->encm), "auto", tr(T_G_DEFAULT));
    for (int i = 0; i < helc_encryption_count(); i++) {
        const helc_encryption_info *e = helc_encryption_at(i);
        if ((f->encryption & e->flag) && e->available && e->flag != HELC_ENC_NATIVE)
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(a->encm), e->name, e->name);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(a->encm), 0);
    g_signal_handlers_unblock_by_func(a->encm, on_encm_changed, a);
    gtk_widget_set_sensitive(a->algo, !f->fixed_codec);
    gtk_widget_set_sensitive(a->level, TRUE);
    gtk_combo_box_set_active(GTK_COMBO_BOX(a->algo), 0);
    gtk_widget_set_tooltip_text(a->fmt, f->description);
    refresh_output_name(a);
}

static void job_free_unstarted(Job *j) { g_mutex_init(&j->mu); job_free(j); }

static void on_start_compress(GtkButton *b, gpointer data)
{
    App *a = data;
    int n = gtk_tree_model_iter_n_children(GTK_TREE_MODEL(a->in_store), NULL);
    if (n < 1) { show_status(a, JOB_CREATE, tr(T_G_NO_INPUT)); return; }
    gboolean enc = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->enc));
    const char *p1 = gtk_entry_get_text(GTK_ENTRY(a->pw1));
    if (enc && (!*p1 || strcmp(p1, gtk_entry_get_text(GTK_ENTRY(a->pw2))) != 0)) {
        show_status(a, JOB_CREATE, tr(T_G_PW_MISMATCH));
        return;
    }
    const char *out = gtk_entry_get_text(GTK_ENTRY(a->out_entry));
    if (!*out) { show_status(a, JOB_CREATE, tr(T_G_NO_INPUT)); return; }

    Job *j = g_new0(Job, 1);
    j->kind = JOB_CREATE;
    j->inputs = g_new0(char *, (gsize)n + 1);
    GtkTreeIter it;
    int i = 0;
    for (gboolean ok = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(a->in_store), &it); ok;
         ok = gtk_tree_model_iter_next(GTK_TREE_MODEL(a->in_store), &it))
        gtk_tree_model_get(GTK_TREE_MODEL(a->in_store), &it, 0, &j->inputs[i++], -1);
    j->n_inputs = n;
    j->output = g_strdup(out);
    helc_options_init(&j->o);
    int idx = gtk_combo_box_get_active(GTK_COMBO_BOX(a->algo));
    const helc_format_info *fi = cur_format(a);
    j->o.algo = (fi && fi->fixed_codec) || idx < 0 ? HELC_ALGO_AUTO : algo_ids[idx];
    if (fi) j->o.format = fi->name;
    if (enc) {
        const char *m = gtk_combo_box_get_active_id(GTK_COMBO_BOX(a->encm));
        j->o.encryption = (m && strcmp(m, "auto")) ? m : NULL;
    }
    j->o.level = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->level));
    j->o.threads = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->threads));
    j->o.overwrite = 1;                             /* the save dialog already asked */
    {
        char *sp = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(a->split));
        if (sp && *sp && strcmp(sp, tr(T_G_OFF)) != 0) {
            uint64_t sz = 0;
            if (parse_size(sp, &sz) != 0 || sz < 1024) {
                g_free(sp);
                job_free_unstarted(j);
                show_status(a, JOB_CREATE, tr(T_G_BAD_SIZE));
                return;
            }
            j->o.split_size = sz;
        }
        g_free(sp);
        j->o.recovery = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->recovery));
    }
    if (enc) { j->password = g_strdup(p1); j->o.password = j->password; }
    {
        const char *ex = gtk_entry_get_text(GTK_ENTRY(a->excl_entry));
        gchar **parts = g_strsplit_set(ex, ",\n", -1);
        GPtrArray *pa = g_ptr_array_new();
        for (int k = 0; parts[k]; k++) {
            char *t = g_strstrip(g_strdup(parts[k]));
            if (*t) g_ptr_array_add(pa, t); else g_free(t);
        }
        g_strfreev(parts);
        j->n_excl = (int)pa->len;
        g_ptr_array_add(pa, NULL);
        j->excl = (char **)g_ptr_array_free(pa, FALSE);
        j->o.exclude = (const char *const *)j->excl;
        j->o.n_exclude = j->n_excl;
        j->o.exclude_vcs = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->excl_vcs));
        j->o.gitignore = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->excl_gi));
    }
    start_job(a, j);
}

/* ------------------------------------------------------------------ */
/* Extract page                                                        */
/* ------------------------------------------------------------------ */
static Job *make_archive_job(App *a, job_kind k)
{
    const char *arc = gtk_entry_get_text(GTK_ENTRY(a->arc_entry));
    if (!*arc) { show_status(a, JOB_EXTRACT, tr(T_G_NO_ARCHIVE)); return NULL; }
    Job *j = g_new0(Job, 1);
    j->kind = k;
    j->archive = g_strdup(arc);
    const char *dest = gtk_entry_get_text(GTK_ENTRY(a->dest_entry));
    j->dest = *dest ? g_strdup(dest) : g_path_get_dirname(arc);
    helc_options_init(&j->o);
    j->o.overwrite = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->overwrite));
    const char *pw = gtk_entry_get_text(GTK_ENTRY(a->x_pw));
    if (*pw) { j->password = g_strdup(pw); j->o.password = j->password; }
    if (a->x_charset) {
        char *cs = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(a->x_charset));
        if (cs && *cs && strcmp(cs, tr(T_G_AUTO)) != 0) { j->charset = cs; j->o.charset = j->charset; }
        else g_free(cs);
    }
    return j;
}

static void run_archive_job(App *a, job_kind k)
{
    Job *j = make_archive_job(a, k);
    if (j) start_job(a, j);
}

static void open_archive_list(App *a) { run_archive_job(a, JOB_LIST); }

/* paths of the selected rows (NULL-terminated), n = count */
static char **selected_paths(App *a, int *n, gboolean files_only)
{
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(a->x_view));
    GtkTreeModel *m = NULL;
    GList *rows = gtk_tree_selection_get_selected_rows(sel, &m);
    GPtrArray *out = g_ptr_array_new();
    for (GList *l = rows; l; l = l->next) {
        GtkTreeIter it;
        if (!gtk_tree_model_get_iter(m, &it, l->data)) continue;
        char *p = NULL;
        int kind = 0;
        gtk_tree_model_get(m, &it, 0, &p, 2, &kind, -1);
        if (p && (!files_only || kind == HELC_ENTRY_FILE)) g_ptr_array_add(out, p);
        else g_free(p);
    }
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
    *n = (int)out->len;
    g_ptr_array_add(out, NULL);
    return (char **)g_ptr_array_free(out, FALSE);
}

static void on_extract_selected(GtkButton *b, gpointer d)
{
    App *a = d;
    int n;
    char **sel = selected_paths(a, &n, FALSE);
    if (n < 1) { g_strfreev(sel); show_status(a, JOB_EXTRACT, tr(T_G_SELECT_FIRST)); return; }
    Job *j = make_archive_job(a, JOB_EXTRACT);
    if (!j) { g_strfreev(sel); return; }
    j->only = sel;
    j->n_only = n;
    start_job(a, j);
}

static void preview_path(App *a, const char *path)
{
    GError *err = NULL;
    char *tmp = g_dir_make_tmp("helc-preview-XXXXXX", &err);
    if (!tmp) { show_status(a, JOB_EXTRACT, err ? err->message : "cannot create a temporary folder"); g_clear_error(&err); return; }
    g_ptr_array_add(a->tmpdirs, tmp);
    Job *j = make_archive_job(a, JOB_EXTRACT);
    if (!j) return;
    g_free(j->dest);
    j->dest = g_strdup(tmp);
    j->o.overwrite = 1;
    j->only = g_new0(char *, 2);
    j->only[0] = g_strdup(path);
    j->n_only = 1;
    j->preview = g_build_filename(tmp, path, NULL);
    start_job(a, j);
}

static void on_open_entry(GtkButton *b, gpointer d)
{
    App *a = d;
    int n;
    char **sel = selected_paths(a, &n, TRUE);
    if (n < 1) { g_strfreev(sel); show_status(a, JOB_EXTRACT, tr(T_G_SELECT_FIRST)); return; }
    preview_path(a, sel[0]);
    g_strfreev(sel);
}

static void on_row_activated(GtkTreeView *v, GtkTreePath *p, GtkTreeViewColumn *c, gpointer d)
{
    App *a = d;
    GtkTreeModel *m = gtk_tree_view_get_model(v);
    GtkTreeIter it;
    if (!gtk_tree_model_get_iter(m, &it, p)) return;
    char *path = NULL;
    int kind = 0;
    gtk_tree_model_get(m, &it, 0, &path, 2, &kind, -1);
    if (path && kind == HELC_ENTRY_DIR) go_to(a, path);
    else if (path && kind == HELC_ENTRY_FILE && !a->job) preview_path(a, path);
    g_free(path);
}

static void on_filter_changed(GtkSearchEntry *e, gpointer d)
{
    gtk_tree_model_filter_refilter(GTK_TREE_MODEL_FILTER(((App *)d)->x_filtered));
}

static char *parent_of(const char *p)
{
    const char *sl = strrchr(p, '/');
    return sl ? g_strndup(p, (gsize)(sl - p)) : g_strdup("");
}

static gboolean row_visible(GtkTreeModel *m, GtkTreeIter *it, gpointer d)
{
    App *a = d;
    char *p = NULL;
    gtk_tree_model_get(m, it, 0, &p, -1);
    if (!p) return FALSE;
    const char *q = gtk_entry_get_text(GTK_ENTRY(a->x_filter));
    gboolean ok;
    if (*q) {                                  /* searching: flat results over the whole archive */
        char *fp = g_utf8_casefold(p, -1), *fq = g_utf8_casefold(q, -1);
        ok = strstr(fp, fq) != NULL;
        g_free(fp); g_free(fq);
    } else {
        char *par = parent_of(p);
        ok = !strcmp(par, a->cwd ? a->cwd : "");
        g_free(par);
    }
    g_free(p);
    return ok;
}

static void update_nav(App *a)
{
    gtk_tree_model_filter_refilter(GTK_TREE_MODEL_FILTER(a->x_filtered));
    char *t = g_strdup_printf("%s/%s", tr(T_G_ROOT), a->cwd ? a->cwd : "");
    size_t n = strlen(t);
    if (n > 1 && t[n - 1] == '/') t[n - 1] = 0;
    gtk_label_set_text(GTK_LABEL(a->x_path), t);
    g_free(t);
    gtk_widget_set_sensitive(a->x_up, a->cwd && *a->cwd);
}

static void go_to(App *a, const char *dir)
{
    g_free(a->cwd);
    a->cwd = g_strdup(dir);
    update_nav(a);
}

static void on_up(GtkButton *b, gpointer d)
{
    App *a = d;
    if (!a->cwd || !*a->cwd) return;
    char *par = parent_of(a->cwd);
    go_to(a, par);
    g_free(par);
}

static gboolean on_view_key(GtkWidget *w, GdkEventKey *ev, gpointer d)
{
    if (ev->keyval == GDK_KEY_BackSpace || (ev->keyval == GDK_KEY_Up && (ev->state & GDK_MOD1_MASK))) {
        on_up(NULL, d);
        return TRUE;
    }
    return FALSE;
}

static void on_charset_changed(GtkComboBox *c, gpointer d)
{
    App *a = d;
    if (*gtk_entry_get_text(GTK_ENTRY(a->arc_entry)) && !a->job) open_archive_list(a);
}

static void on_name_data(GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *m, GtkTreeIter *it, gpointer d)
{
    App *a = d;
    char *p = NULL;
    gtk_tree_model_get(m, it, 0, &p, -1);
    const char *shown = p ? p : "";
    if (p && !*gtk_entry_get_text(GTK_ENTRY(a->x_filter))) {
        const char *sl = strrchr(p, '/');
        if (sl) shown = sl + 1;
    }
    g_object_set(cell, "text", shown, NULL);
    g_free(p);
}

static void on_icon_data(GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *m, GtkTreeIter *it, gpointer d)
{
    char *p = NULL;
    int kind = 0;
    gtk_tree_model_get(m, it, 0, &p, 2, &kind, -1);
    if (kind == HELC_ENTRY_DIR) g_object_set(cell, "icon-name", "folder", NULL);
    else if (kind == HELC_ENTRY_SYMLINK) g_object_set(cell, "icon-name", "emblem-symbolic-link", NULL);
    else {
        char *ct = g_content_type_guess(p ? p : "", NULL, 0, NULL);
        GIcon *ic = g_content_type_get_icon(ct);
        g_object_set(cell, "gicon", ic, NULL);
        g_object_unref(ic);
        g_free(ct);
    }
    g_free(p);
}

static int sort_rows(GtkTreeModel *m, GtkTreeIter *x, GtkTreeIter *y, gpointer d)
{
    char *px = NULL, *py = NULL;
    int kx = 0, ky = 0;
    gtk_tree_model_get(m, x, 0, &px, 2, &kx, -1);
    gtk_tree_model_get(m, y, 0, &py, 2, &ky, -1);
    int dx = kx == HELC_ENTRY_DIR, dy = ky == HELC_ENTRY_DIR, r;
    if (dx != dy) r = dy - dx;
    else {
        char *fx = g_utf8_casefold(px ? px : "", -1), *fy = g_utf8_casefold(py ? py : "", -1);
        r = g_utf8_collate(fx, fy);
        g_free(fx); g_free(fy);
    }
    g_free(px); g_free(py);
    return r;
}

static void choose_for_archive(App *a, gboolean folders)
{
    GtkWidget *d = gtk_file_chooser_dialog_new(folders ? tr(T_G_ADD_FOLDER_TO) : tr(T_G_ADD_TO), GTK_WINDOW(a->win),
        folders ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER : GTK_FILE_CHOOSER_ACTION_OPEN,
        tr(T_G_CANCEL), GTK_RESPONSE_CANCEL, tr(T_G_START), GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(d), TRUE);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_ACCEPT) {
        GSList *l = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(d));
        Job *j = make_archive_job(a, JOB_ADD);
        if (j) {
            guint n = g_slist_length(l);
            j->inputs = g_new0(char *, n + 1);
            j->n_inputs = (int)n;
            int i = 0;
            for (GSList *x = l; x; x = x->next) j->inputs[i++] = g_strdup(x->data);
            start_job(a, j);
        }
        g_slist_free_full(l, g_free);
    }
    gtk_widget_destroy(d);
}
static void on_add_to_files(GtkMenuItem *m, gpointer d) { choose_for_archive(d, FALSE); }
static void on_add_to_folder(GtkMenuItem *m, gpointer d) { choose_for_archive(d, TRUE); }

static void on_delete_selected(GtkMenuItem *m, gpointer d)
{
    App *a = d;
    int n;
    char **sel = selected_paths(a, &n, FALSE);
    if (n < 1) { g_strfreev(sel); show_status(a, JOB_EXTRACT, tr(T_G_SELECT_FIRST)); return; }
    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(a->win), GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING, GTK_BUTTONS_OK_CANCEL,
                                            tr(T_G_CONFIRM_DEL), n);
    int r = gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
    if (r != GTK_RESPONSE_OK) { g_strfreev(sel); return; }
    Job *j = make_archive_job(a, JOB_REMOVE);
    if (!j) { g_strfreev(sel); return; }
    j->only = sel;
    j->n_only = n;
    start_job(a, j);
}

static void on_protect(GtkMenuItem *m, gpointer d)
{
    App *a = d;
    GtkWidget *dlg = gtk_dialog_new_with_buttons(tr(T_G_PROTECT), GTK_WINDOW(a->win), GTK_DIALOG_MODAL,
                                                 tr(T_G_CANCEL), GTK_RESPONSE_CANCEL, tr(T_G_START), GTK_RESPONSE_OK, NULL);
    GtkWidget *spin = gtk_spin_button_new_with_range(1, 100, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), 10);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_pack_start(GTK_BOX(box), label_row(tr(T_G_PERCENT), spin), FALSE, FALSE, 4);
    gtk_widget_show_all(dlg);
    int pct = 0;
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_OK) pct = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(spin));
    gtk_widget_destroy(dlg);
    if (!pct) return;
    Job *j = make_archive_job(a, JOB_PROTECT);
    if (!j) return;
    j->percent = pct;
    start_job(a, j);
}

static void on_repair(GtkMenuItem *m, gpointer d) { run_archive_job(d, JOB_REPAIR); }


/* ---- rename / new folder ---- */
static char *ask_text(App *a, const char *title, const char *initial)
{
    GtkWidget *dlg = gtk_dialog_new_with_buttons(title, GTK_WINDOW(a->win), GTK_DIALOG_MODAL,
                                                 tr(T_G_CANCEL), GTK_RESPONSE_CANCEL, tr(T_G_START), GTK_RESPONSE_OK, NULL);
    GtkWidget *e = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(e), initial ? initial : "");
    gtk_entry_set_activates_default(GTK_ENTRY(e), TRUE);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
    gtk_widget_set_size_request(e, 380, -1);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_pack_start(GTK_BOX(box), label_row(tr(T_G_NAME_PROMPT), e), FALSE, FALSE, 4);
    gtk_widget_show_all(dlg);
    char *out = NULL;
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_OK) {
        const char *t = gtk_entry_get_text(GTK_ENTRY(e));
        if (*t) out = g_strdup(t);
    }
    gtk_widget_destroy(dlg);
    return out;
}

static void on_new_folder(GtkMenuItem *m, gpointer d)
{
    App *a = d;
    char *name = ask_text(a, tr(T_G_NEW_FOLDER), "");
    if (!name) return;
    Job *j = make_archive_job(a, JOB_MKDIR);
    if (!j) { g_free(name); return; }
    j->mkdirs = g_new0(char *, 2);
    j->mkdirs[0] = a->cwd && *a->cwd ? g_strdup_printf("%s/%s", a->cwd, name) : g_strdup(name);
    j->n_mk = 1;
    g_free(name);
    start_job(a, j);
}

static void on_rename(GtkMenuItem *m, gpointer d)
{
    App *a = d;
    int n;
    char **sel = selected_paths(a, &n, FALSE);
    if (n != 1) { g_strfreev(sel); show_status(a, JOB_EXTRACT, tr(T_G_ONE_ITEM)); return; }
    char *nn = ask_text(a, tr(T_G_RENAME), sel[0]);       /* the full path: editing it can also move the item */
    if (!nn || !strcmp(nn, sel[0])) { g_free(nn); g_strfreev(sel); return; }
    Job *j = make_archive_job(a, JOB_RENAME);
    if (!j) { g_free(nn); g_strfreev(sel); return; }
    j->mv = g_new0(char *, 3);
    j->mv[0] = g_strdup(sel[0]);
    j->mv[1] = nn;
    j->n_mv = 1;
    g_strfreev(sel);
    start_job(a, j);
}

/* ---- properties ---- */
static void on_props(GtkMenuItem *m, gpointer d)
{
    App *a = d;
    const char *arc = gtk_entry_get_text(GTK_ENTRY(a->arc_entry));
    if (!*arc) { show_status(a, JOB_EXTRACT, tr(T_G_NO_ARCHIVE)); return; }
    helc_info info;
    memset(&info, 0, sizeof info);
    helc_probe(arc, &info);
    GStatBuf sb;
    guint64 asz = 0;
    if (g_stat(arc, &sb) == 0) asz = (guint64)sb.st_size;
    guint64 raw = 0, files = 0, dirs = 0;
    GtkTreeModel *ls = GTK_TREE_MODEL(a->list_store);
    GtkTreeIter it;
    for (gboolean ok = gtk_tree_model_get_iter_first(ls, &it); ok; ok = gtk_tree_model_iter_next(ls, &it)) {
        char *sz = NULL; int kind = 0;
        gtk_tree_model_get(ls, &it, 1, &sz, 2, &kind, -1);
        if (kind == HELC_ENTRY_DIR) dirs++; else files++;
        g_free(sz);
    }
    (void)raw;
    const helc_format_info *fi = helc_format_for_filename(arc);
    char as[32];
    fmt_size(asz, as, sizeof as);
    char rec[4300];
    helc_recovery_path(arc, rec, sizeof rec);
    char *txt = g_strdup_printf("%s: %s\n%s: %s\n%s: %llu files, %llu folders\n%s: %s\n%s: %s",
        tr(T_G_P_FORMAT), fi ? fi->name : (info.is_native ? "hc" : "?"),
        tr(T_G_P_ENC), info.encrypted ? tr(T_G_YES) : tr(T_G_NO),
        tr(T_G_P_ENTRIES), (unsigned long long)files, (unsigned long long)dirs,
        tr(T_G_P_ARC), as,
        tr(T_G_P_REC), g_file_test(rec, G_FILE_TEST_EXISTS) ? tr(T_G_YES) : tr(T_G_NO));
    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(a->win), GTK_DIALOG_MODAL, GTK_MESSAGE_INFO, GTK_BUTTONS_CLOSE, "%s", arc);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg), "%s", txt);
    gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
    g_free(txt);
}

/* ---- extract synchronously to a temp dir (drag out, edit) ---- */
static char *extract_to_temp(App *a, char **paths, int n, helc_status *rcp)
{
    char *tmp = g_dir_make_tmp("helc-drag-XXXXXX", NULL);
    if (!tmp) return NULL;
    g_ptr_array_add(a->tmpdirs, tmp);
    helc_options o;
    helc_options_init(&o);
    o.overwrite = 1;
    const char *pw = gtk_entry_get_text(GTK_ENTRY(a->x_pw));
    if (*pw) o.password = pw;
    char *cs = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(a->x_charset));
    if (cs && *cs && strcmp(cs, tr(T_G_AUTO)) != 0) o.charset = cs;
    o.only = (const char *const *)paths;
    o.n_only = n;
    const char *arc = gtk_entry_get_text(GTK_ENTRY(a->arc_entry));
    helc_status rc = helc_extract(arc, tmp, &o, NULL);
    g_free(cs);
    if (rcp) *rcp = rc;
    return rc == HELC_OK ? tmp : NULL;
}

/* drag out of the archive window: the selected items are unpacked and handed over as files */
static void on_drag_data_get(GtkWidget *w, GdkDragContext *ctx, GtkSelectionData *sd, guint info, guint time, gpointer d)
{
    App *a = d;
    int n;
    char **sel = selected_paths(a, &n, FALSE);
    if (n < 1) { g_strfreev(sel); return; }
    helc_status rc;
    char *tmp = extract_to_temp(a, sel, n, &rc);
    if (tmp) {
        GPtrArray *uris = g_ptr_array_new_with_free_func(g_free);
        for (int i = 0; i < n; i++) {
            gboolean covered = FALSE;                    /* skip items inside another selected folder */
            for (int k = 0; k < n && !covered; k++) {
                size_t kl = strlen(sel[k]);
                if (k != i && !strncmp(sel[i], sel[k], kl) && sel[i][kl] == '/') covered = TRUE;
            }
            if (covered) continue;
            char *f = g_build_filename(tmp, sel[i], NULL);
            g_ptr_array_add(uris, g_filename_to_uri(f, NULL, NULL));
            g_free(f);
        }
        g_ptr_array_add(uris, NULL);
        gtk_selection_data_set_uris(sd, (gchar **)uris->pdata);
        g_ptr_array_free(uris, TRUE);
    } else if (rc == HELC_ERR_PASSWORD_REQUIRED || rc == HELC_ERR_BAD_PASSWORD) {
        gtk_widget_show(a->x_pw_row);
    }
    g_strfreev(sel);
}

/* ---- edit a file inside the archive; every save goes back into it ---- */
typedef struct {
    App *a;
    char *arcpath, *file;
    GFileMonitor *mon;
    guint timer;
    gint64 mtime;
    gint64 size;
} Watch;

static gboolean watch_push(gpointer data)
{
    Watch *w = data;
    App *a = w->a;
    if (a->job) return G_SOURCE_CONTINUE;                      /* busy: try again in a moment */
    w->timer = 0;
    GStatBuf sb;
    if (g_stat(w->file, &sb) != 0) return G_SOURCE_REMOVE;
    if ((gint64)sb.st_mtime == w->mtime && (gint64)sb.st_size == w->size) return G_SOURCE_REMOVE;
    w->mtime = (gint64)sb.st_mtime;
    w->size = (gint64)sb.st_size;
    Job *j = make_archive_job(a, JOB_ADD);
    if (!j) return G_SOURCE_REMOVE;
    j->inputs = g_new0(char *, 2);
    j->inputs[0] = g_strdup(w->file);
    j->n_inputs = 1;
    char *par = parent_of(w->arcpath);
    if (*par) j->into = par; else g_free(par);
    start_job(a, j);
    return G_SOURCE_REMOVE;
}

static void watch_event(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent ev, gpointer data)
{
    Watch *w = data;
    if (ev != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT && ev != G_FILE_MONITOR_EVENT_CREATED &&
        ev != G_FILE_MONITOR_EVENT_MOVED_IN && ev != G_FILE_MONITOR_EVENT_RENAMED) return;
    char *want = g_path_get_basename(w->file);
    char *bn = g_file_get_basename(f);
    gboolean mine = !strcmp(bn, want);
    g_free(bn);
    if (!mine && other) {                                  /* editors save to a temp name, then rename over the file */
        bn = g_file_get_basename(other);
        mine = !strcmp(bn, want);
        g_free(bn);
    }
    g_free(want);
    if (!mine) return;
    if (w->timer) g_source_remove(w->timer);
    w->timer = g_timeout_add(900, watch_push, w);             /* let the editor finish writing */
}

static void on_edit_entry(GtkMenuItem *m, gpointer d)
{
    App *a = d;
    int n;
    char **sel = selected_paths(a, &n, TRUE);
    if (n != 1) { g_strfreev(sel); show_status(a, JOB_EXTRACT, tr(T_G_ONE_FILE)); return; }
    helc_status rc;
    char *tmp = extract_to_temp(a, sel, 1, &rc);
    if (!tmp) {
        if (rc == HELC_ERR_PASSWORD_REQUIRED || rc == HELC_ERR_BAD_PASSWORD) { gtk_widget_show(a->x_pw_row); show_status(a, JOB_EXTRACT, tr(T_G_PW_NEEDED)); }
        else show_status(a, JOB_EXTRACT, tr_status(rc));
        g_strfreev(sel);
        return;
    }
    Watch *w = g_new0(Watch, 1);
    w->a = a;
    w->arcpath = g_strdup(sel[0]);
    w->file = g_build_filename(tmp, sel[0], NULL);
    GStatBuf sb;
    if (g_stat(w->file, &sb) == 0) { w->mtime = (gint64)sb.st_mtime; w->size = (gint64)sb.st_size; }
    char *dir = g_path_get_dirname(w->file);
    GFile *gd = g_file_new_for_path(dir);
    w->mon = g_file_monitor_directory(gd, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    if (w->mon) g_signal_connect(w->mon, "changed", G_CALLBACK(watch_event), w);
    g_object_unref(gd);
    g_free(dir);
    char *uri = g_filename_to_uri(w->file, NULL, NULL);
    if (uri) gtk_show_uri_on_window(GTK_WINDOW(a->win), uri, GDK_CURRENT_TIME, NULL);
    g_free(uri);
    char *msg = g_strdup_printf(tr(T_G_EDITING), sel[0]);
    show_status(a, JOB_EXTRACT, msg);
    g_free(msg);
    g_strfreev(sel);
}

static void rm_rf_glib(const char *path)
{
    GStatBuf sb;
    if (g_lstat(path, &sb) != 0) return;
    if (S_ISDIR(sb.st_mode)) {
        g_chmod(path, 0700);
        GDir *d = g_dir_open(path, 0, NULL);
        if (d) {
            const char *n;
            while ((n = g_dir_read_name(d))) {
                char *c = g_build_filename(path, n, NULL);
                rm_rf_glib(c);
                g_free(c);
            }
            g_dir_close(d);
        }
    }
    g_remove(path);
}

static void on_extract(GtkButton *b, gpointer d) { run_archive_job(d, JOB_EXTRACT); }
static void on_test(GtkButton *b, gpointer d) { run_archive_job(d, JOB_TEST); }
static void on_pw_activate(GtkEntry *e, gpointer d) { run_archive_job(d, JOB_LIST); }

static void open_archive(App *a, const char *path)
{
    gtk_entry_set_text(GTK_ENTRY(a->arc_entry), path);
    char *dir = g_path_get_dirname(path);
    gtk_entry_set_text(GTK_ENTRY(a->dest_entry), dir);
    g_free(dir);
    g_free(a->cwd);
    a->cwd = g_strdup("");
    gtk_stack_set_visible_child_name(GTK_STACK(a->stack), "extract");
    gtk_widget_hide(a->x_pw_row);
    gtk_entry_set_text(GTK_ENTRY(a->x_pw), "");
    run_archive_job(a, JOB_LIST);
}

static void on_open_archive(GtkButton *b, gpointer data)
{
    App *a = data;
    GtkWidget *d = gtk_file_chooser_dialog_new(tr(T_G_OPEN), GTK_WINDOW(a->win), GTK_FILE_CHOOSER_ACTION_OPEN,
        "_Cancel", GTK_RESPONSE_CANCEL, "_Open", GTK_RESPONSE_ACCEPT, NULL);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_ACCEPT) {
        char *f = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(d));
        open_archive(a, f);
        g_free(f);
    }
    gtk_widget_destroy(d);
}

static void on_browse_dest(GtkButton *b, gpointer data)
{
    App *a = data;
    GtkWidget *d = gtk_file_chooser_dialog_new(tr(T_G_DEST), GTK_WINDOW(a->win), GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "_Cancel", GTK_RESPONSE_CANCEL, "_OK", GTK_RESPONSE_ACCEPT, NULL);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_ACCEPT) {
        char *f = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(d));
        gtk_entry_set_text(GTK_ENTRY(a->dest_entry), f);
        g_free(f);
    }
    gtk_widget_destroy(d);
}

/* ------------------------------------------------------------------ */
static int looks_like_archive(const char *p);
static void on_drop(GtkWidget *w, GdkDragContext *ctx, gint x, gint y, GtkSelectionData *sd,
                    guint info, guint time, gpointer data)
{
    App *a = data;
    gchar **uris = gtk_selection_data_get_uris(sd);
    if (uris) {
        gboolean on_extract_page = !strcmp(gtk_stack_get_visible_child_name(GTK_STACK(a->stack)), "extract");
        GPtrArray *files = g_ptr_array_new_with_free_func(g_free);
        for (int i = 0; uris[i]; i++) {
            char *f = g_filename_from_uri(uris[i], NULL, NULL);
            if (f) g_ptr_array_add(files, f);
        }
        if (files->len) {
            if (!on_extract_page) {
                for (guint i = 0; i < files->len; i++) add_input(a, g_ptr_array_index(files, i));
            } else {
                const char *cur = gtk_entry_get_text(GTK_ENTRY(a->arc_entry));
                const char *first = g_ptr_array_index(files, 0);
                gboolean can_add = *cur && !a->job;
                int choice = GTK_RESPONSE_REJECT;                 /* REJECT = open, ACCEPT = add */
                if (!can_add) choice = GTK_RESPONSE_REJECT;
                else {
                    gboolean arc_like = files->len == 1 && looks_like_archive(first);
                    char *where = g_strdup(a->cwd && *a->cwd ? a->cwd : tr(T_G_ROOT));
                    char *q = g_strdup_printf(tr(T_G_ADD_HERE), (int)files->len, where);
                    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(a->win), GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                                                            GTK_BUTTONS_NONE, "%s", q);
                    gtk_dialog_add_button(GTK_DIALOG(dlg), tr(T_G_CANCEL), GTK_RESPONSE_CANCEL);
                    if (arc_like) gtk_dialog_add_button(GTK_DIALOG(dlg), tr(T_G_OPEN_IT), GTK_RESPONSE_REJECT);
                    gtk_dialog_add_button(GTK_DIALOG(dlg), tr(T_G_ADD_IT), GTK_RESPONSE_ACCEPT);
                    choice = gtk_dialog_run(GTK_DIALOG(dlg));
                    gtk_widget_destroy(dlg);
                    g_free(q); g_free(where);
                }
                if (choice == GTK_RESPONSE_REJECT) open_archive(a, first);
                else if (choice == GTK_RESPONSE_ACCEPT) {
                    Job *j = make_archive_job(a, JOB_ADD);
                    if (j) {
                        j->inputs = g_new0(char *, files->len + 1);
                        for (guint i = 0; i < files->len; i++) j->inputs[i] = g_strdup(g_ptr_array_index(files, i));
                        j->n_inputs = (int)files->len;
                        if (a->cwd && *a->cwd) j->into = g_strdup(a->cwd);
                        start_job(a, j);
                    }
                }
            }
        }
        g_ptr_array_free(files, TRUE);
        g_strfreev(uris);
    }
    gtk_drag_finish(ctx, TRUE, FALSE, time);
}

static GtkWidget *label_row(const char *text, GtkWidget *w)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_box_pack_start(GTK_BOX(box), l, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), w, TRUE, TRUE, 0);
    return box;
}

static GtkWidget *button(const char *label, GCallback cb, gpointer data)
{
    GtkWidget *b = gtk_button_new_with_label(label);
    g_signal_connect(b, "clicked", cb, data);
    return b;
}

static GtkWidget *build_compress_page(App *a)
{
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(page), 12);

    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(bar), button(tr(T_G_ADD_FILES), G_CALLBACK(on_add_files), a), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), button(tr(T_G_ADD_FOLDER), G_CALLBACK(on_add_folder), a), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), button(tr(T_G_REMOVE), G_CALLBACK(on_remove), a), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), button(tr(T_G_CLEAR), G_CALLBACK(on_clear), a), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), bar, FALSE, FALSE, 0);

    a->in_store = gtk_list_store_new(1, G_TYPE_STRING);
    a->in_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(a->in_store));
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(a->in_view), FALSE);
    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(GTK_TREE_VIEW(a->in_view)), GTK_SELECTION_MULTIPLE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(a->in_view),
        gtk_tree_view_column_new_with_attributes("", gtk_cell_renderer_text_new(), "text", 0, NULL));
    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(sw), a->in_view);
    gtk_widget_set_size_request(sw, -1, 140);
    gtk_box_pack_start(GTK_BOX(page), sw, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(page), gtk_label_new(tr(T_G_DROP)), FALSE, FALSE, 0);

    a->fmt = gtk_combo_box_text_new();
    a->fmts = g_ptr_array_new();
    for (int i = 0; i < helc_format_count(); i++) {
        const helc_format_info *f = helc_format_at(i);
        if (!f->available) continue;
        char *label = g_strdup_printf("%s  (%s)", f->name, f->ext);
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(a->fmt), label);
        g_free(label);
        g_ptr_array_add(a->fmts, (gpointer)f);
    }
    gtk_box_pack_start(GTK_BOX(page), label_row(tr(T_G_FORMAT), a->fmt), FALSE, FALSE, 0);

    a->algo = gtk_combo_box_text_new();
    static const char *names[] = { NULL, "zstd (fast)", "xz / lzma2 (smallest)", "deflate", "bzip2", "store", "lzma (7z)", "ppmd (7z)" };
    for (int i = 0; i < N_ALGOS; i++)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(a->algo), names[i] ? names[i] : tr(T_G_DEFAULT));
    a->level = gtk_spin_button_new_with_range(0, 22, 1);
    a->threads = gtk_spin_button_new_with_range(0, 64, 1);
    g_signal_connect(a->algo, "changed", G_CALLBACK(on_algo_changed), a);
    gtk_combo_box_set_active(GTK_COMBO_BOX(a->algo), 0);
    gtk_box_pack_start(GTK_BOX(page), label_row(tr(T_G_ALGO), a->algo), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), label_row(tr(T_G_LEVEL), a->level), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), label_row(tr(T_G_THREADS), a->threads), FALSE, FALSE, 0);

    a->enc = gtk_check_button_new_with_label(tr(T_G_ENCRYPT));
    g_signal_connect(a->enc, "toggled", G_CALLBACK(on_enc_toggled), a);
    gtk_box_pack_start(GTK_BOX(page), a->enc, FALSE, FALSE, 0);
    a->encm = gtk_combo_box_text_new();
    g_signal_connect(a->encm, "changed", G_CALLBACK(on_encm_changed), a);
    gtk_box_pack_start(GTK_BOX(page), label_row(tr(T_G_ENC_METHOD), a->encm), FALSE, FALSE, 0);
    a->pw_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    a->pw1 = gtk_entry_new();
    a->pw2 = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(a->pw1), FALSE);
    gtk_entry_set_visibility(GTK_ENTRY(a->pw2), FALSE);
    gtk_box_pack_start(GTK_BOX(a->pw_box), label_row(tr(T_G_PASSWORD), a->pw1), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(a->pw_box), label_row(tr(T_G_CONFIRM), a->pw2), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), a->pw_box, FALSE, FALSE, 0);

    a->split = gtk_combo_box_text_new_with_entry();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(a->split), tr(T_G_OFF));
    static const char *const splits[] = { "100M", "650M", "700M", "1G", "4095M" };
    for (size_t i = 0; i < sizeof splits / sizeof *splits; i++) gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(a->split), splits[i]);
    gtk_combo_box_set_active(GTK_COMBO_BOX(a->split), 0);
    gtk_box_pack_start(GTK_BOX(page), label_row(tr(T_G_SPLIT), a->split), FALSE, FALSE, 0);
    a->recovery = gtk_spin_button_new_with_range(0, 100, 1);
    gtk_box_pack_start(GTK_BOX(page), label_row(tr(T_G_RECOVERY), a->recovery), FALSE, FALSE, 0);

    {
        GtkWidget *ex = gtk_expander_new(tr(T_G_ADV));
        GtkWidget *eb = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        a->excl_entry = gtk_entry_new();
        gtk_entry_set_placeholder_text(GTK_ENTRY(a->excl_entry), "*.o, node_modules/, *.log, !keep.log");
        a->excl_vcs = gtk_check_button_new_with_label(tr(T_G_EXCL_VCS));
        a->excl_gi = gtk_check_button_new_with_label(tr(T_G_GITIGNORE));
        gtk_box_pack_start(GTK_BOX(eb), label_row(tr(T_G_EXCLUDE), a->excl_entry), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(eb), a->excl_vcs, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(eb), a->excl_gi, FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(ex), eb);
        gtk_box_pack_start(GTK_BOX(page), ex, FALSE, FALSE, 0);
    }
    a->out_entry = gtk_entry_new();
    GtkWidget *orow = label_row(tr(T_G_OUTPUT), a->out_entry);
    gtk_box_pack_start(GTK_BOX(orow), button(tr(T_G_BROWSE), G_CALLBACK(on_browse_out), a), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), orow, FALSE, FALSE, 0);

    a->c_bar = gtk_progress_bar_new();
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(a->c_bar), TRUE);
    gtk_progress_bar_set_ellipsize(GTK_PROGRESS_BAR(a->c_bar), PANGO_ELLIPSIZE_START);
    a->c_status = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(a->c_status), TRUE);
    gtk_label_set_selectable(GTK_LABEL(a->c_status), TRUE);
    a->c_start = button(tr(T_G_START), G_CALLBACK(on_start_compress), a);
    a->c_cancel = button(tr(T_G_CANCEL), G_CALLBACK(on_cancel), a);
    GtkWidget *brow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(brow), a->c_start, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(brow), a->c_cancel, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), a->c_bar, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), a->c_status, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), brow, FALSE, FALSE, 0);
    g_signal_connect(a->fmt, "changed", G_CALLBACK(on_format_changed), a);
    gtk_combo_box_set_active(GTK_COMBO_BOX(a->fmt), 0);          /* hc first */
    return page;
}

static GtkWidget *build_extract_page(App *a)
{
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(page), 12);

    a->arc_entry = gtk_entry_new();
    gtk_editable_set_editable(GTK_EDITABLE(a->arc_entry), FALSE);
    GtkWidget *r1 = label_row(tr(T_G_ARCHIVE), a->arc_entry);
    gtk_box_pack_start(GTK_BOX(r1), button(tr(T_G_OPEN), G_CALLBACK(on_open_archive), a), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), r1, FALSE, FALSE, 0);

    a->x_pw = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(a->x_pw), FALSE);
    g_signal_connect(a->x_pw, "activate", G_CALLBACK(on_pw_activate), a);
    a->x_pw_row = label_row(tr(T_G_PASSWORD), a->x_pw);
    gtk_widget_set_no_show_all(a->x_pw_row, TRUE);
    gtk_box_pack_start(GTK_BOX(page), a->x_pw_row, FALSE, FALSE, 0);

    a->x_filter = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(a->x_filter), tr(T_G_FILTER));
    gtk_box_pack_start(GTK_BOX(page), a->x_filter, FALSE, FALSE, 0);
    a->cwd = g_strdup("");
    a->x_up = button(tr(T_G_UP), G_CALLBACK(on_up), a);
    a->x_path = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(a->x_path), 0);
    gtk_label_set_ellipsize(GTK_LABEL(a->x_path), PANGO_ELLIPSIZE_START);
    {
        GtkWidget *nav = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_box_pack_start(GTK_BOX(nav), a->x_up, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(nav), a->x_path, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(page), nav, FALSE, FALSE, 0);
    }
    a->list_store = gtk_list_store_new(3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_INT);
    a->x_filtered = gtk_tree_model_filter_new(GTK_TREE_MODEL(a->list_store), NULL);
    gtk_tree_model_filter_set_visible_func(GTK_TREE_MODEL_FILTER(a->x_filtered), row_visible, a, NULL);
    a->x_sorted = gtk_tree_model_sort_new_with_model(a->x_filtered);
    gtk_tree_sortable_set_default_sort_func(GTK_TREE_SORTABLE(a->x_sorted), sort_rows, a, NULL);
    gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(a->x_sorted), GTK_TREE_SORTABLE_DEFAULT_SORT_COLUMN_ID, GTK_SORT_ASCENDING);
    g_signal_connect(a->x_filter, "search-changed", G_CALLBACK(on_filter_changed), a);
    GtkWidget *view = gtk_tree_view_new_with_model(a->x_sorted);
    a->x_view = view;
    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(GTK_TREE_VIEW(view)), GTK_SELECTION_MULTIPLE);
    g_signal_connect(view, "row-activated", G_CALLBACK(on_row_activated), a);
    g_signal_connect(view, "key-press-event", G_CALLBACK(on_view_key), a);
    GtkTreeViewColumn *c0 = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(c0, tr(T_G_NAME));
    {
        GtkCellRenderer *ir = gtk_cell_renderer_pixbuf_new(), *tr0 = gtk_cell_renderer_text_new();
        gtk_tree_view_column_pack_start(c0, ir, FALSE);
        gtk_tree_view_column_pack_start(c0, tr0, TRUE);
        gtk_tree_view_column_set_cell_data_func(c0, ir, on_icon_data, a, NULL);
        gtk_tree_view_column_set_cell_data_func(c0, tr0, on_name_data, a, NULL);
    }
    {   /* drag the selection out of the window to unpack it somewhere */
        GtkTargetEntry te = { (gchar *)"text/uri-list", 0, 0 };
        gtk_drag_source_set(view, GDK_BUTTON1_MASK, &te, 1, GDK_ACTION_COPY);
        g_signal_connect(view, "drag-data-get", G_CALLBACK(on_drag_data_get), a);
    }
    gtk_tree_view_column_set_expand(c0, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(view), c0);
    gtk_tree_view_append_column(GTK_TREE_VIEW(view),
        gtk_tree_view_column_new_with_attributes(tr(T_G_SIZE), gtk_cell_renderer_text_new(), "text", 1, NULL));
    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(sw), view);
    gtk_widget_set_size_request(sw, -1, 260);
    gtk_box_pack_start(GTK_BOX(page), sw, TRUE, TRUE, 0);

    a->dest_entry = gtk_entry_new();
    GtkWidget *r2 = label_row(tr(T_G_DEST), a->dest_entry);
    gtk_box_pack_start(GTK_BOX(r2), button(tr(T_G_BROWSE), G_CALLBACK(on_browse_dest), a), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), r2, FALSE, FALSE, 0);
    a->overwrite = gtk_check_button_new_with_label(tr(T_G_OVERWRITE));
    gtk_box_pack_start(GTK_BOX(page), a->overwrite, FALSE, FALSE, 0);
    a->x_charset = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(a->x_charset), tr(T_G_AUTO));
    for (int i = 0; helc_charsets[i]; i++) gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(a->x_charset), helc_charsets[i]);
    gtk_combo_box_set_active(GTK_COMBO_BOX(a->x_charset), 0);
    g_signal_connect(a->x_charset, "changed", G_CALLBACK(on_charset_changed), a);
    gtk_box_pack_start(GTK_BOX(page), label_row(tr(T_G_NAME_ENC), a->x_charset), FALSE, FALSE, 0);

    a->x_bar = gtk_progress_bar_new();
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(a->x_bar), TRUE);
    gtk_progress_bar_set_ellipsize(GTK_PROGRESS_BAR(a->x_bar), PANGO_ELLIPSIZE_START);
    a->x_status = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(a->x_status), TRUE);
    gtk_label_set_selectable(GTK_LABEL(a->x_status), TRUE);
    a->x_extract = button(tr(T_G_EXTRACT), G_CALLBACK(on_extract), a);
    a->x_test = button(tr(T_G_TEST), G_CALLBACK(on_test), a);
    a->x_cancel = button(tr(T_G_CANCEL), G_CALLBACK(on_cancel), a);
    a->x_extsel = button(tr(T_G_EXTRACT_SEL), G_CALLBACK(on_extract_selected), a);
    a->x_open = button(tr(T_G_OPEN_ENTRY), G_CALLBACK(on_open_entry), a);
    a->x_modify = gtk_menu_button_new();
    gtk_button_set_label(GTK_BUTTON(a->x_modify), tr(T_G_MODIFY));
    {
        GtkWidget *menu = gtk_menu_new();
        struct { tr_id id; GCallback cb; } items[] = {
            { T_G_ADD_TO, G_CALLBACK(on_add_to_files) }, { T_G_ADD_FOLDER_TO, G_CALLBACK(on_add_to_folder) },
            { T_G_DELETE_SEL, G_CALLBACK(on_delete_selected) }, { T_G_NEW_FOLDER, G_CALLBACK(on_new_folder) },
            { T_G_RENAME, G_CALLBACK(on_rename) }, { T_G_EDIT, G_CALLBACK(on_edit_entry) },
            { T_G_PROTECT, G_CALLBACK(on_protect) }, { T_G_REPAIR, G_CALLBACK(on_repair) },
            { T_G_PROPS, G_CALLBACK(on_props) } };
        for (size_t i = 0; i < sizeof items / sizeof *items; i++) {
            GtkWidget *mi = gtk_menu_item_new_with_label(tr(items[i].id));
            g_signal_connect(mi, "activate", items[i].cb, a);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
        }
        gtk_widget_show_all(menu);
        gtk_menu_button_set_popup(GTK_MENU_BUTTON(a->x_modify), menu);
        gtk_menu_button_set_direction(GTK_MENU_BUTTON(a->x_modify), GTK_ARROW_UP);
    }
    GtkWidget *brow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(brow), a->x_extract, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(brow), a->x_extsel, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(brow), a->x_open, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(brow), a->x_modify, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(brow), a->x_test, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(brow), a->x_cancel, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), a->x_bar, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), a->x_status, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), brow, FALSE, FALSE, 0);
    return page;
}

static int looks_like_archive(const char *p)
{
    static const char *const ext[] = { ".hc", ".hce", ".gpg", ".br", ".zip", ".7z", ".rar", ".tar", ".tgz", ".gz", ".bz2", ".xz",
                                       ".zst", ".iso", ".lz4", ".lzma", ".squashfs", ".cpio", NULL };
    if (helc_format_for_filename(p) || helc_is_volume(p)) return 1;
    size_t n = strlen(p);
    for (int i = 0; ext[i]; i++) {
        size_t e = strlen(ext[i]);
        if (n > e && !g_ascii_strcasecmp(p + n - e, ext[i])) return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);
    i18n_init(NULL);
    if (i18n_is_rtl()) gtk_widget_set_default_direction(GTK_TEXT_DIR_RTL);

    App *a = g_new0(App, 1);
    a->tmpdirs = g_ptr_array_new_with_free_func(g_free);
    a->win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(a->win), "Helwan Compress");
    gtk_window_set_default_size(GTK_WINDOW(a->win), 720, 760);
    gtk_window_set_icon_name(GTK_WINDOW(a->win), "hel-compress");
    g_signal_connect(a->win, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    a->stack = gtk_stack_new();
    gtk_stack_add_titled(GTK_STACK(a->stack), build_compress_page(a), "compress", tr(T_G_COMPRESS));
    gtk_stack_add_titled(GTK_STACK(a->stack), build_extract_page(a), "extract", tr(T_G_EXTRACT));
    GtkWidget *hb = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(hb), TRUE);
    GtkWidget *sw = gtk_stack_switcher_new();
    gtk_stack_switcher_set_stack(GTK_STACK_SWITCHER(sw), GTK_STACK(a->stack));
    gtk_header_bar_set_custom_title(GTK_HEADER_BAR(hb), sw);
    gtk_window_set_titlebar(GTK_WINDOW(a->win), hb);
    gtk_container_add(GTK_CONTAINER(a->win), a->stack);

    GtkTargetEntry te = { (gchar *)"text/uri-list", 0, 0 };
    gtk_drag_dest_set(a->win, GTK_DEST_DEFAULT_ALL, &te, 1, GDK_ACTION_COPY);
    g_signal_connect(a->win, "drag-data-received", G_CALLBACK(on_drop), a);

    gtk_widget_show_all(a->win);
    gtk_widget_hide(a->pw_box);
    gtk_widget_hide(gtk_widget_get_parent(a->encm));
    gtk_widget_hide(a->x_pw_row);
    set_busy(a, FALSE);

    /* hel-gui archive.hc            -> open it
     * hel-gui file1 dir2 ...        -> compress them
     * hel-gui --compress x.zip      -> compress it even though it looks like an archive */
    int first = 1, force_compress = 0;
    if (argc > 1 && !strcmp(argv[1], "--compress")) { force_compress = 1; first = 2; }
    if (!force_compress && argc == 2 && looks_like_archive(argv[1])) {
        open_archive(a, argv[1]);
    } else {
        for (int i = first; i < argc; i++) {
            char *abs = g_canonicalize_filename(argv[i], NULL);
            add_input(a, abs);
            g_free(abs);
        }
    }
    gtk_main();
    for (guint i = 0; i < a->tmpdirs->len; i++) rm_rf_glib(g_ptr_array_index(a->tmpdirs, i));
    return 0;
}
