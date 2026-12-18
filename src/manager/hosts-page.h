#pragma once
#include <adwaita.h>

GtkWidget *md_manager_hosts_page_new(void);
void md_manager_hosts_open_link(GtkWidget *page, const char *uri);
/* Reopens the host list for the same account, after its signer was paired again. */
void md_manager_hosts_reload(GtkWidget *);
void md_manager_hosts_configure(GtkWidget *, const char *directory, const char *client_key,
    const char *const *bootstrap);
void md_manager_hosts_stop(GtkWidget *);
