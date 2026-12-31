#ifndef MD_HOSTS_IDLE_H
#define MD_HOSTS_IDLE_H

#include <glib-object.h>

/* The callback clears queued before processing the latest snapshot so an
 * update arriving during that work can schedule the next pass. */
static inline void md_hosts_queue_idle(GWeakRef *page_ref, gint *queued, GSourceFunc callback) {
    if (!g_atomic_int_compare_and_exchange(queued, 0, 1)) return;
    GObject *page = g_weak_ref_get(page_ref);
    if (page) g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, callback, page, g_object_unref);
    else g_atomic_int_set(queued, 0);
}

#endif
