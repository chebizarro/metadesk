#include "hosts-idle.h"

typedef struct {
    GWeakRef page;
    gint queued;
    unsigned passes;
} Fixture;

static gboolean refresh(gpointer page) {
    Fixture *f = g_object_get_data(page, "fixture");
    g_atomic_int_set(&f->queued, 0);
    /* A notification during the first refresh must not be lost. */
    if (++f->passes == 1) md_hosts_queue_idle(&f->page, &f->queued, refresh);
    return G_SOURCE_REMOVE;
}

static gpointer burst(gpointer data) {
    Fixture *f = data;
    for (unsigned i = 0; i < 50; ++i) md_hosts_queue_idle(&f->page, &f->queued, refresh);
    return NULL;
}

int main(void) {
    Fixture f = {0};
    GObject *page = g_object_new(G_TYPE_OBJECT, NULL);
    g_object_set_data(page, "fixture", &f);
    g_weak_ref_init(&f.page, page);
    g_thread_join(g_thread_new("presence", burst, &f));
    g_object_unref(page); /* The pending idle owns the only strong reference. */
    g_assert_true(g_main_context_iteration(NULL, FALSE));
    g_assert_cmpuint(f.passes, ==, 1);
    g_assert_true(g_main_context_iteration(NULL, FALSE));
    g_assert_cmpuint(f.passes, ==, 2);
    g_assert_false(g_main_context_iteration(NULL, FALSE));
    md_hosts_queue_idle(&f.page, &f.queued, refresh);
    g_assert_cmpint(g_atomic_int_get(&f.queued), ==, 0);
    g_assert_false(g_main_context_iteration(NULL, FALSE));
    g_weak_ref_clear(&f.page);
    return 0;
}
