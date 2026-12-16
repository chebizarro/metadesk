#include "pair-dialog.h"
#ifdef MD_HAVE_MANAGER_QR
#include "host-qr.h"
#endif

static int pair_signer(MdNip46Pairing *p, const char *link, const char *const *relays, size_t count,
    MdNip46ShowCode show, void *data, MdNip46Credentials **out) {
    return link ? md_nip46_pair_link(p, link, out) : md_nip46_pair_code(p, relays, count, show, data, out);
}
static const MdManagerPairBackend real = {pair_signer, md_credential_store_default};
static const MdManagerPairBackend *backend = &real;
void md_manager_pair_set_backend(const MdManagerPairBackend *test) { backend = test ? test : &real; }

#define PAIR_DATA "metadesk-pair"
typedef struct {
    AdwDialog *dialog; /* borrowed; owns this */
    GtkWidget *form, *wait;   /* one of them is visible */
    AdwEntryRow *link, *label;
    GtkButton *pair, *show;
    GtkLabel *error, *waiting;
    GtkSpinner *spinner;
    GtkWidget *picture, *copy;
    char *directory, **relays, *code;
    MdManagerPaired paired;
    gpointer paired_data;
    MdNip46Pairing *pairing; /* while one runs; the task owns it */
} Pair;
typedef struct {
    char *directory, *link, *label, **relays;
    MdNip46Pairing *pairing;
} Job;
static void job_free(gpointer data) {
    Job *j = data;
    md_credential_free(j->link);
    g_free(j->directory); g_free(j->label); g_strfreev(j->relays);
    md_nip46_pairing_free(j->pairing);
    g_free(j);
}
static void pair_free(gpointer data) {
    Pair *p = data;
    md_credential_free(p->code);
    g_free(p->directory); g_strfreev(p->relays); g_free(p);
}
static Pair *pair_of(gpointer dialog) { return g_object_get_data(G_OBJECT(dialog), PAIR_DATA); }

/* The code reaches the dialog on the main thread, unless it was closed or
 * cancelled meanwhile. */
typedef struct { AdwDialog *dialog; MdNip46Pairing *pairing; char *code; } Shown;
static void shown_free(gpointer data) {
    Shown *s = data;
    g_object_unref(s->dialog); md_credential_free(s->code); g_free(s);
}
static gboolean show_code(gpointer data) {
    Shown *s = data;
    Pair *p = pair_of(s->dialog);
    if (p->pairing != s->pairing) return G_SOURCE_REMOVE;
    md_credential_free(p->code);
    p->code = g_steal_pointer(&s->code);
    const char *text = "Copy this code into the signer that holds your key, then approve Metadesk there. It works once: do not share it.";
#ifdef MD_HAVE_MANAGER_QR
    g_autoptr(GdkTexture) qr = md_manager_qr_texture(p->code);
    if (qr) {
        gtk_picture_set_paintable(GTK_PICTURE(p->picture), GDK_PAINTABLE(qr));
        gtk_widget_set_visible(p->picture, TRUE);
        text = "Scan this code with the signer that holds your key, or copy it there, then approve Metadesk. It works once: do not share it.";
    }
#endif
    gtk_label_set_text(p->waiting, text);
    gtk_widget_set_visible(p->copy, TRUE);
    /* A scrolling dialog does not grow with its content by itself. */
    if (gtk_widget_get_visible(p->picture)) adw_dialog_set_content_height(p->dialog, 540);
    gtk_widget_grab_focus(p->copy);
    return G_SOURCE_REMOVE;
}
static void code_ready(const char *code, void *data) {
    GTask *task = data;
    Job *j = g_task_get_task_data(task);
    Shown *s = g_new0(Shown, 1);
    s->dialog = g_object_ref(g_task_get_source_object(task));
    s->pairing = j->pairing;
    s->code = strdup(code); /* wiped with md_credential_free */
    /* Not g_main_context_invoke(): that may run it right here, off the main thread. */
    GSource *source = g_idle_source_new();
    g_source_set_priority(source, G_PRIORITY_DEFAULT);
    g_source_set_callback(source, show_code, s, shown_free);
    g_source_attach(source, NULL);
    g_source_unref(source);
}
static void work(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
    (void)source; (void)cancel;
    Job *j = data;
    MdNip46Credentials *c = NULL;
    /* Checked first: a one-time link must not be spent on a pairing that
     * can't be saved. */
    MdCredentialStore *store = backend->store();
    int rc = md_nip46_pair_ready(j->directory, store, j->label);
    if (rc) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_HOST_UNREACHABLE,
            "A pairing could not be saved: %s.", md_accounts_error_string(rc));
        md_credential_store_destroy(store);
        return;
    }
    /* A few relays are enough, and keep the code easy to scan. */
    size_t count = j->link ? 0 : MIN(g_strv_length(j->relays), 3u);
    rc = backend->pair(j->pairing, j->link, (const char *const *)j->relays, count, code_ready, task, &c);
    if (rc) {
        md_credential_store_destroy(store);
        md_nip46_credentials_free(c);
        g_task_return_new_error(task, G_IO_ERROR, rc == MD_SIGNER_ERR_CANCELLED ? G_IO_ERROR_CANCELLED :
            rc == MD_SIGNER_ERR_CONNECT ? G_IO_ERROR_HOST_UNREACHABLE : G_IO_ERROR_FAILED,
            "%s", md_nip46_pair_error_string(rc));
        return;
    }
    rc = md_accounts_save_pairing(j->directory, store, j->pairing, c, j->label);
    md_credential_store_destroy(store);
    char *key = g_strdup(c->user_pubkey);
    md_nip46_credentials_free(c);
    if (!rc) { g_task_return_pointer(task, key, g_free); return; }
    g_free(key);
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
        "Paired, but not saved: %s. To try again, use a new link or code.", md_accounts_error_string(rc));
}
static void set_error(Pair *p, const char *text) {
    gtk_label_set_text(p->error, text);
    gtk_widget_set_visible(GTK_WIDGET(p->error), *text);
}
static void link_changed(GtkEditable *editable, gpointer data) {
    Pair *p = data;
    gtk_widget_set_sensitive(GTK_WIDGET(p->pair), !p->pairing && md_nip46_is_link(gtk_editable_get_text(editable)));
}
static void show_form(Pair *p) {
    adw_dialog_set_can_close(p->dialog, TRUE);
    adw_dialog_set_content_height(p->dialog, -1);
    gtk_widget_set_visible(p->wait, FALSE);
    gtk_widget_set_visible(p->form, TRUE);
    gtk_spinner_stop(p->spinner);
    gtk_widget_set_visible(p->picture, FALSE);
    gtk_picture_set_paintable(GTK_PICTURE(p->picture), NULL);
    gtk_widget_set_visible(p->copy, FALSE);
    gtk_widget_set_visible(GTK_WIDGET(p->pair), TRUE);
    md_credential_free(p->code); p->code = NULL;
    link_changed(GTK_EDITABLE(p->link), p);
}
static void work_done(GObject *source, GAsyncResult *result, gpointer app) {
    Pair *p = pair_of(source);
    Job *j = g_task_get_task_data(G_TASK(result));
    g_autoptr(GError) error = NULL;
    g_autofree char *key = g_task_propagate_pointer(G_TASK(result), &error);
    /* A dialog that was closed has let go of the pairing. One that finished
     * saving just then still reports the account. */
    gboolean open = p->pairing == j->pairing;
    p->pairing = NULL;
    if (key) {
        if (p->paired) p->paired(key, p->paired_data);
        if (open) adw_dialog_force_close(p->dialog);
    } else if (open) {
        /* A link that reached the signer is used up. */
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_HOST_UNREACHABLE)) gtk_editable_set_text(GTK_EDITABLE(p->link), "");
        show_form(p);
        set_error(p, error->message);
        gtk_widget_grab_focus(GTK_WIDGET(p->link));
    }
    if (app) { g_application_release(app); g_object_unref(app); }
}
static void start(Pair *p, const char *link) {
    if (p->pairing) return;
    const char *label = gtk_editable_get_text(GTK_EDITABLE(p->label));
    if (!md_nip46_label_valid(label)) { set_error(p, "Enter a short public label, not a link or key."); return; }
    if (!link && (!p->relays || !p->relays[0])) {
        set_error(p, "A code needs a relay that your signer can reach too. Add one in Relays, or paste a bunker:// link instead.");
        return;
    }
    Job *j = g_new0(Job, 1);
    j->pairing = p->pairing = md_nip46_pairing_new();
    if (!j->pairing) { job_free(j); return; }
    j->directory = g_strdup(p->directory);
    j->link = link ? strdup(link) : NULL;
    j->label = g_strdup(label);
    j->relays = g_strdupv(p->relays);
    set_error(p, "");
    gtk_label_set_text(p->waiting, link ? "Waiting for your signer. Open it and approve Metadesk." : "Preparing a code for your signer…");
    gtk_widget_set_visible(GTK_WIDGET(p->pair), FALSE);
    gtk_spinner_start(p->spinner);
    /* Escape then arrives as "close-attempt", at once. */
    adw_dialog_set_can_close(p->dialog, FALSE);
    gtk_widget_set_visible(p->form, FALSE);
    gtk_widget_set_visible(p->wait, TRUE);
    GApplication *app = g_application_get_default();
    if (app) { g_application_hold(app); g_object_ref(app); }
    GTask *task = g_task_new(p->dialog, NULL, work_done, app);
    g_task_set_task_data(task, j, job_free);
    g_task_run_in_thread(task, work);
    g_object_unref(task);
}
static void pair_clicked(GtkWidget *widget, gpointer data) {
    (void)widget;
    Pair *p = data;
    const char *link = gtk_editable_get_text(GTK_EDITABLE(p->link));
    if (md_nip46_is_link(link)) start(p, link);
}
static void show_clicked(GtkButton *button, gpointer data) { (void)button; start(data, NULL); }
static void copy_clicked(GtkButton *button, gpointer data) {
    Pair *p = data;
    if (p->code) gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(button)), p->code);
}
static void give_up(Pair *p) {
    md_nip46_pairing_cancel(p->pairing);
    p->pairing = NULL;
    gtk_editable_set_text(GTK_EDITABLE(p->link), "");
}
static void dismiss(Pair *p) {
    give_up(p);
    adw_dialog_set_can_close(p->dialog, TRUE);
    adw_dialog_close(p->dialog);
}
static void cancel_clicked(GtkButton *button, gpointer data) { (void)button; dismiss(data); }
static void close_attempt(AdwDialog *dialog, gpointer data) { (void)dialog; dismiss(data); }
static void closed(AdwDialog *dialog, gpointer data) { (void)dialog; give_up(data); }
void md_manager_pair_dialog_stop(AdwDialog *dialog) {
    Pair *p = pair_of(dialog);
    give_up(p);
    p->paired = NULL;
    adw_dialog_force_close(dialog);
}

AdwDialog *md_manager_pair_dialog_new(const char *directory, const char *const *relays,
    MdManagerPaired paired, gpointer data) {
    AdwDialog *dialog = adw_dialog_new();
    Pair *p = g_new0(Pair, 1);
    g_object_set_data_full(G_OBJECT(dialog), PAIR_DATA, p, pair_free);
    p->dialog = dialog;
    p->directory = g_strdup(directory); p->relays = g_strdupv((char **)relays);
    p->paired = paired; p->paired_data = data;
    adw_dialog_set_title(dialog, "Pair Remote Signer");
    adw_dialog_set_content_width(dialog, 460);

    GtkWidget *cancel = gtk_button_new_with_mnemonic("_Cancel");
    gtk_widget_set_name(cancel, "pair-cancel");
    p->pair = GTK_BUTTON(gtk_button_new_with_mnemonic("_Pair"));
    gtk_widget_set_name(GTK_WIDGET(p->pair), "pair-start");
    gtk_widget_add_css_class(GTK_WIDGET(p->pair), "suggested-action");
    gtk_widget_set_sensitive(GTK_WIDGET(p->pair), FALSE);
    GtkWidget *header = adw_header_bar_new();
    adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(header), FALSE);
    adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(header), FALSE);
    adw_header_bar_pack_start(ADW_HEADER_BAR(header), cancel);
    adw_header_bar_pack_end(ADW_HEADER_BAR(header), GTK_WIDGET(p->pair));

    GtkWidget *group = adw_preferences_group_new();
    adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
        "In your signer, create a connection link that starts with bunker:// and paste it here. "
        "Your key stays in the signer.");
    p->link = ADW_ENTRY_ROW(adw_entry_row_new());
    gtk_widget_set_name(GTK_WIDGET(p->link), "pair-link");
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(p->link), "Connection _link");
    adw_preferences_row_set_use_underline(ADW_PREFERENCES_ROW(p->link), TRUE);
    p->label = ADW_ENTRY_ROW(adw_entry_row_new());
    gtk_widget_set_name(GTK_WIDGET(p->label), "pair-label");
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(p->label), "Account l_abel (optional)");
    adw_preferences_row_set_use_underline(ADW_PREFERENCES_ROW(p->label), TRUE);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), GTK_WIDGET(p->link));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), GTK_WIDGET(p->label));
#ifdef MD_HAVE_MANAGER_QR
    p->show = GTK_BUTTON(gtk_button_new_with_mnemonic("Show _QR Code Instead"));
#else
    p->show = GTK_BUTTON(gtk_button_new_with_mnemonic("Create a _Code Instead"));
#endif
    gtk_widget_set_name(GTK_WIDGET(p->show), "pair-show");
    gtk_widget_add_css_class(GTK_WIDGET(p->show), "pill");
    gtk_widget_set_halign(GTK_WIDGET(p->show), GTK_ALIGN_CENTER);
    p->error = GTK_LABEL(gtk_label_new(NULL));
    gtk_widget_set_name(GTK_WIDGET(p->error), "pair-error");
    gtk_label_set_wrap(p->error, TRUE);
    gtk_label_set_xalign(p->error, 0);
    gtk_widget_add_css_class(GTK_WIDGET(p->error), "error");
    gtk_widget_set_visible(GTK_WIDGET(p->error), FALSE);
    GtkWidget *form = p->form = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
    gtk_box_append(GTK_BOX(form), group);
    gtk_box_append(GTK_BOX(form), GTK_WIDGET(p->error));
    gtk_box_append(GTK_BOX(form), GTK_WIDGET(p->show));

    p->spinner = GTK_SPINNER(gtk_spinner_new());
    gtk_widget_set_size_request(GTK_WIDGET(p->spinner), 32, 32);
    p->waiting = GTK_LABEL(gtk_label_new(NULL));
    gtk_widget_set_name(GTK_WIDGET(p->waiting), "pair-waiting");
    gtk_label_set_wrap(p->waiting, TRUE);
    gtk_label_set_justify(p->waiting, GTK_JUSTIFY_CENTER);
    p->picture = gtk_picture_new();
    gtk_widget_set_name(p->picture, "pair-code");
    gtk_picture_set_alternative_text(GTK_PICTURE(p->picture), "QR code for pairing your signer");
    gtk_widget_set_halign(p->picture, GTK_ALIGN_CENTER);
    gtk_widget_set_size_request(p->picture, 280, 280);
    gtk_widget_set_visible(p->picture, FALSE);
    p->copy = gtk_button_new_with_mnemonic("C_opy Code");
    gtk_widget_set_name(p->copy, "pair-copy");
    gtk_widget_set_halign(p->copy, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(p->copy, FALSE);
    GtkWidget *wait = p->wait = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
    gtk_widget_set_visible(wait, FALSE);
    gtk_box_append(GTK_BOX(wait), GTK_WIDGET(p->waiting));
    gtk_box_append(GTK_BOX(wait), p->picture);
    gtk_box_append(GTK_BOX(wait), p->copy);
    gtk_box_append(GTK_BOX(wait), GTK_WIDGET(p->spinner));

    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(content), form);
    gtk_box_append(GTK_BOX(content), wait);
    gtk_widget_set_margin_start(content, 18); gtk_widget_set_margin_end(content, 18);
    gtk_widget_set_margin_top(content, 18); gtk_widget_set_margin_bottom(content, 24);
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), content);
    GtkWidget *view = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), scroll);
    adw_dialog_set_child(dialog, view);
    adw_dialog_set_focus(dialog, GTK_WIDGET(p->link));

    g_signal_connect(p->link, "changed", G_CALLBACK(link_changed), p);
    g_signal_connect(p->link, "entry-activated", G_CALLBACK(pair_clicked), p);
    g_signal_connect(p->label, "entry-activated", G_CALLBACK(pair_clicked), p);
    g_signal_connect(p->pair, "clicked", G_CALLBACK(pair_clicked), p);
    g_signal_connect(p->show, "clicked", G_CALLBACK(show_clicked), p);
    g_signal_connect(p->copy, "clicked", G_CALLBACK(copy_clicked), p);
    g_signal_connect(cancel, "clicked", G_CALLBACK(cancel_clicked), p);
    g_signal_connect(dialog, "close-attempt", G_CALLBACK(close_attempt), p);
    g_signal_connect(dialog, "closed", G_CALLBACK(closed), p);
    return dialog;
}
