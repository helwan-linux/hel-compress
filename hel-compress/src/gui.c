/* gui.c - Helwan Compress GTK3 front-end. All heavy work runs in a worker
 * thread; the UI thread only polls shared progress state every 100 ms. */
#define _GNU_SOURCE
#include "helc.h"
#include "i18n.h"
#include "utils.h"

#include <gtk/gtk.h>
#include <string.h>

typedef enum { JOB_CREATE, JOB_EXTRACT, JOB_TEST, JOB_LIST } job_kind;

typedef struct { char *path; guint64 size; int kind; } row_t;

typedef struct App App;
typedef struct {
    App *app;
    job_kind kind;
    char **inputs;
    int n_inputs;
    char *output, *archive, *dest, *password;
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
    gtk_widget_set_visible(a->c_cancel, busy);
    gtk_widget_set_visible(a->x_cancel, busy);
}

static void job_free(Job *j)
{
    if (j->password) { explicit_bzero(j->password, strlen(j->password)); g_free(j->password); }
    g_strfreev(j->inputs);
    g_free(j->output); g_free(j->archive); g_free(j->dest); g_free(j->cur);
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

static gpointer job_thread(gpointer data)
{
    Job *j = data;
    switch (j->kind) {
    case JOB_CREATE:  j->result = helc_create((const char *const *)j->inputs, j->n_inputs, j->output, &j->o, &j->st); break;
    case JOB_EXTRACT: j->result = helc_extract(j->archive, j->dest, &j->o, &j->st); break;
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
    if (j->result == HELC_OK) {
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
            for (guint i = 0; i < j->rows->len; i++) {
                row_t *r = g_ptr_array_index(j->rows, i);
                char sz[32] = "";
                if (r->kind == HELC_ENTRY_FILE) fmt_size(r->size, sz, sizeof sz);
                GtkTreeIter it;
                gtk_list_store_append(a->list_store, &it);
                gtk_list_store_set(a->list_store, &it, 0, r->path, 1, sz, -1);
            }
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
    if (enc) { j->password = g_strdup(p1); j->o.password = j->password; }
    start_job(a, j);
}

/* ------------------------------------------------------------------ */
/* Extract page                                                        */
/* ------------------------------------------------------------------ */
static void run_archive_job(App *a, job_kind k)
{
    const char *arc = gtk_entry_get_text(GTK_ENTRY(a->arc_entry));
    if (!*arc) { show_status(a, JOB_EXTRACT, tr(T_G_NO_ARCHIVE)); return; }
    Job *j = g_new0(Job, 1);
    j->kind = k;
    j->archive = g_strdup(arc);
    const char *dest = gtk_entry_get_text(GTK_ENTRY(a->dest_entry));
    j->dest = *dest ? g_strdup(dest) : g_path_get_dirname(arc);
    helc_options_init(&j->o);
    j->o.overwrite = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->overwrite));
    const char *pw = gtk_entry_get_text(GTK_ENTRY(a->x_pw));
    if (*pw) { j->password = g_strdup(pw); j->o.password = j->password; }
    start_job(a, j);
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
static void on_drop(GtkWidget *w, GdkDragContext *ctx, gint x, gint y, GtkSelectionData *sd,
                    guint info, guint time, gpointer data)
{
    App *a = data;
    gchar **uris = gtk_selection_data_get_uris(sd);
    if (uris) {
        gboolean on_extract_page = !strcmp(gtk_stack_get_visible_child_name(GTK_STACK(a->stack)), "extract");
        for (int i = 0; uris[i]; i++) {
            char *f = g_filename_from_uri(uris[i], NULL, NULL);
            if (!f) continue;
            if (on_extract_page) { open_archive(a, f); g_free(f); break; }
            add_input(a, f);
            g_free(f);
        }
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

    a->list_store = gtk_list_store_new(2, G_TYPE_STRING, G_TYPE_STRING);
    GtkWidget *view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(a->list_store));
    GtkTreeViewColumn *c0 = gtk_tree_view_column_new_with_attributes(tr(T_G_NAME), gtk_cell_renderer_text_new(), "text", 0, NULL);
    gtk_tree_view_column_set_expand(c0, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(view), c0);
    gtk_tree_view_append_column(GTK_TREE_VIEW(view),
        gtk_tree_view_column_new_with_attributes(tr(T_G_SIZE), gtk_cell_renderer_text_new(), "text", 1, NULL));
    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(sw), view);
    gtk_widget_set_size_request(sw, -1, 220);
    gtk_box_pack_start(GTK_BOX(page), sw, TRUE, TRUE, 0);

    a->dest_entry = gtk_entry_new();
    GtkWidget *r2 = label_row(tr(T_G_DEST), a->dest_entry);
    gtk_box_pack_start(GTK_BOX(r2), button(tr(T_G_BROWSE), G_CALLBACK(on_browse_dest), a), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), r2, FALSE, FALSE, 0);
    a->overwrite = gtk_check_button_new_with_label(tr(T_G_OVERWRITE));
    gtk_box_pack_start(GTK_BOX(page), a->overwrite, FALSE, FALSE, 0);

    a->x_bar = gtk_progress_bar_new();
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(a->x_bar), TRUE);
    gtk_progress_bar_set_ellipsize(GTK_PROGRESS_BAR(a->x_bar), PANGO_ELLIPSIZE_START);
    a->x_status = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(a->x_status), TRUE);
    gtk_label_set_selectable(GTK_LABEL(a->x_status), TRUE);
    a->x_extract = button(tr(T_G_EXTRACT), G_CALLBACK(on_extract), a);
    a->x_test = button(tr(T_G_TEST), G_CALLBACK(on_test), a);
    a->x_cancel = button(tr(T_G_CANCEL), G_CALLBACK(on_cancel), a);
    GtkWidget *brow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(brow), a->x_extract, TRUE, TRUE, 0);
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
    if (helc_format_for_filename(p)) return 1;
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
    a->win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(a->win), "Helwan Compress");
    gtk_window_set_default_size(GTK_WINDOW(a->win), 640, 640);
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
    return 0;
}
