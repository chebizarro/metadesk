#include "window.h"
#include "prefs.h"

static const char *const modes[] = {"daemon", "embedded", "auto"};

typedef struct {
    AdwPreferencesDialog *dialog;
    AdwComboRow *mode;
    AdwPreferencesGroup *embedded;
    AdwEntryRow *stun;
    AdwEntryRow *config;
    GtkLabel *error;
} FipsForm;

static void show_error(FipsForm *form, const char *message) {
    gtk_label_set_text(form->error, message);
    gtk_widget_set_visible(GTK_WIDGET(form->error), TRUE);
}

static void mode_changed(AdwComboRow *row, GParamSpec *pspec, FipsForm *form) {
    (void)pspec;
    guint selected = adw_combo_row_get_selected(row);
    gtk_widget_set_sensitive(GTK_WIDGET(form->embedded), selected == 1 || selected == 2);
}

static void save_clicked(GtkButton *button, FipsForm *form) {
    (void)button;
    guint selected = adw_combo_row_get_selected(form->mode);
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) servers = g_strsplit(gtk_editable_get_text(GTK_EDITABLE(form->stun)), ",", -1);
    for (char **s = servers; *s; ++s) g_strstrip(*s);
    if (servers[0] && !*servers[0] && !servers[1]) g_clear_pointer(&servers[0], g_free);
    MdManagerFipsPrefs prefs = {
        .mode = selected < G_N_ELEMENTS(modes) ? (char *)modes[selected] : NULL,
        .stun = servers,
        .config = (char *)gtk_editable_get_text(GTK_EDITABLE(form->config)),
    };
    if (md_manager_fips_prefs_save(&prefs, &error)) adw_dialog_close(ADW_DIALOG(form->dialog));
    else show_error(form, error->message);
}

static AdwEntryRow *add_entry(AdwPreferencesGroup *group, const char *title) {
    AdwPreferencesRow *row = ADW_PREFERENCES_ROW(adw_entry_row_new());
    adw_preferences_row_set_title(row, title);
    adw_preferences_row_set_use_underline(row, TRUE);
    adw_preferences_group_add(group, GTK_WIDGET(row));
    return ADW_ENTRY_ROW(row);
}

void md_manager_window_show_preferences(GtkWindow *parent) {
    FipsForm *form = g_new0(FipsForm, 1);
    form->dialog = ADW_PREFERENCES_DIALOG(adw_preferences_dialog_new());
    g_object_set_data_full(G_OBJECT(form->dialog), "fips-form", form, g_free);
    adw_preferences_dialog_set_search_enabled(form->dialog, FALSE);
    AdwPreferencesPage *page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
    adw_preferences_page_set_title(page, "Connections");
    adw_preferences_dialog_add(form->dialog, page);

    AdwPreferencesGroup *transport = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(transport, "FIPS Transport");
    adw_preferences_group_set_description(transport,
        "These settings apply to new connections without an explicit IP route. Auto uses the daemon when available and can start an embedded node.");
    adw_preferences_page_add(page, transport);
    form->mode = ADW_COMBO_ROW(adw_combo_row_new());
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(form->mode), "FIPS _mode");
    adw_preferences_row_set_use_underline(ADW_PREFERENCES_ROW(form->mode), TRUE);
    g_autoptr(GtkStringList) labels = gtk_string_list_new((const char *[]){"Daemon", "Embedded", "Auto", NULL});
    adw_combo_row_set_model(form->mode, G_LIST_MODEL(labels));
    adw_preferences_group_add(transport, GTK_WIDGET(form->mode));

    form->embedded = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(form->embedded, "Embedded Node");
    adw_preferences_group_set_description(form->embedded,
        "Enter comma-separated STUN addresses as stun:HOST:PORT, or an absolute path to a FIPS configuration file. Embedded mode requires one of these; Auto can leave both empty.");
    adw_preferences_page_add(page, form->embedded);
    form->stun = add_entry(form->embedded, "_STUN servers");
    form->config = add_entry(form->embedded, "_Configuration file");

    AdwPreferencesGroup *actions = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_page_add(page, actions);
    form->error = GTK_LABEL(gtk_label_new(NULL));
    gtk_label_set_wrap(form->error, TRUE);
    gtk_label_set_max_width_chars(form->error, 48);
    gtk_label_set_xalign(form->error, 0);
    gtk_widget_add_css_class(GTK_WIDGET(form->error), "error");
    gtk_widget_set_visible(GTK_WIDGET(form->error), FALSE);
    adw_preferences_group_add(actions, GTK_WIDGET(form->error));
    GtkWidget *save = gtk_button_new_with_mnemonic("Sa_ve");
    gtk_widget_add_css_class(save, "pill");
    gtk_widget_add_css_class(save, "suggested-action");
    gtk_widget_set_halign(save, GTK_ALIGN_END);
    adw_preferences_group_add(actions, save);
    g_signal_connect(save, "clicked", G_CALLBACK(save_clicked), form);
    g_signal_connect(form->mode, "notify::selected", G_CALLBACK(mode_changed), form);

    MdManagerFipsPrefs prefs;
    g_autoptr(GError) error = NULL;
    if (md_manager_fips_prefs_load(&prefs, &error)) {
        guint selected = GTK_INVALID_LIST_POSITION;
        for (guint i = 0; i < G_N_ELEMENTS(modes); ++i)
            if (!g_strcmp0(prefs.mode, modes[i])) { selected = i; break; }
        adw_combo_row_set_selected(form->mode, selected);
        mode_changed(form->mode, NULL, form);
        g_autofree char *stun = g_strjoinv(", ", prefs.stun);
        gtk_editable_set_text(GTK_EDITABLE(form->stun), stun);
        gtk_editable_set_text(GTK_EDITABLE(form->config), prefs.config);
    } else {
        gtk_widget_set_visible(GTK_WIDGET(transport), FALSE);
        gtk_widget_set_visible(GTK_WIDGET(form->embedded), FALSE);
        gtk_widget_set_visible(save, FALSE);
        show_error(form, error->message);
    }
    md_manager_fips_prefs_clear(&prefs);
    adw_dialog_present(ADW_DIALOG(form->dialog), GTK_WIDGET(parent));
}
