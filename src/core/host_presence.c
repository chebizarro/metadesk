#include "host_presence.h"
#include "managed_store.h"
#include "md_time.h"
#define MD_LOG_TAG "host-presence"
#include "log.h"
#include <nostr-filter.h>
#include <nostr-event.h>
#include <nostr-tag.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char content[] = "{\"v\":1}";
static void expiration(char out[32], int64_t created) {
    snprintf(out, 32, "%lld", (long long)(created + MD_HOST_ANNOUNCEMENT_TTL));
}

NostrEvent *md_host_announcement_event(const char *author, int64_t now) {
    if (!author || now <= 0 || now > INT64_MAX - MD_HOST_ANNOUNCEMENT_TTL) return NULL;
    char expiry[32]; expiration(expiry, now);
    NostrEvent *ev = nostr_event_new();
    NostrTags *tags = ev ? nostr_tags_new(0) : NULL;
    NostrTag *d = nostr_tag_new("d", MD_HOST_ANNOUNCEMENT_D, NULL);
    NostrTag *e = nostr_tag_new("expiration", expiry, NULL);
    if (!tags || !d || !e) {
        nostr_tags_free(tags); nostr_tag_free(d); nostr_tag_free(e); nostr_event_free(ev);
        return NULL;
    }
    nostr_tags_append(tags, d);
    nostr_tags_append(tags, e);
    nostr_event_set_tags(ev, tags);
    nostr_event_set_kind(ev, MD_HOST_ANNOUNCEMENT_KIND);
    nostr_event_set_pubkey(ev, author);
    nostr_event_set_created_at(ev, now);
    nostr_event_set_content(ev, content);
    return ev;
}

bool md_host_announcement_valid(const NostrEvent *ev, int64_t now) {
    if (!ev || now <= 0 || nostr_event_get_kind(ev) != MD_HOST_ANNOUNCEMENT_KIND) return false;
    int64_t at = nostr_event_get_created_at(ev);
    if (at <= 0 || at > INT64_MAX - MD_HOST_ANNOUNCEMENT_TTL ||
        at - now > MD_HOST_ANNOUNCEMENT_SKEW || at + MD_HOST_ANNOUNCEMENT_TTL <= now) return false;
    const char *body = nostr_event_get_content(ev);
    if (!body || strcmp(body, content)) return false;
    NostrTags *tags = nostr_event_get_tags(ev);
    if (!tags || nostr_tags_size(tags) != 2) return false;
    char expiry[32]; expiration(expiry, at);
    bool address = false, expires = false;
    for (size_t i = 0; i < 2; ++i) {
        NostrTag *tag = nostr_tags_get(tags, i);
        if (!tag || nostr_tag_size(tag) != 2) return false;
        const char *key = nostr_tag_get(tag, 0), *value = nostr_tag_get(tag, 1);
        if (!key || !value) return false;
        address |= !strcmp(key, "d") && !strcmp(value, MD_HOST_ANNOUNCEMENT_D);
        expires |= !strcmp(key, "expiration") && !strcmp(value, expiry);
    }
    return address && expires && nostr_event_validate(ev, NULL) == NOSTR_EVENT_VALIDATION_OK;
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    const char *urls[MD_RELAY_TARGET_MAX], *author;
    bool terminal[MD_RELAY_TARGET_MAX];
    size_t settled;
    MdPublicHosts *result;
} AnnouncementBrowse;

static size_t browse_relay(AnnouncementBrowse *b, NostrRelay *relay) {
    const char *url = nostr_relay_get_url_const(relay);
    size_t i = 0;
    while (i < b->result->requested && (!url || strcmp(url, b->urls[i]))) ++i;
    return i;
}

static void browse_boundary(NostrPoolSubscription *sub, NostrRelay *relay,
    const char *state, const char *reason, const NostrPoolCallbackInfo *info, void *data) {
    (void)sub;
    if (info->frame.connection_generation != nostr_relay_get_connection_generation(relay)) return;
    bool eose = !strcmp(state, "EOSE");
    if (!eose && strcmp(state, "CLOSED")) return;
    if (!eose) MD_LOG_W("public announcement browse CLOSED on %s: %s",
                         nostr_relay_get_url_const(relay), reason ? reason : "(no reason)");
    AnnouncementBrowse *b = data;
    pthread_mutex_lock(&b->mu);
    size_t i = browse_relay(b, relay);
    if (i < b->result->requested && !b->terminal[i]) {
        b->terminal[i] = true;
        ++b->settled;
        b->result->complete += eose;
        pthread_cond_signal(&b->cv);
    }
    pthread_mutex_unlock(&b->mu);
}

static int public_host_order(const void *lhs, const void *rhs) {
    const MdPublicHost *a = lhs, *b = rhs;
    if (a->created_at != b->created_at) return a->created_at > b->created_at ? -1 : 1;
    return strcmp(a->id, b->id);
}

static void browse_event(NostrPoolSubscription *sub, NostrIncomingEvent *in, void *data) {
    (void)sub;
    AnnouncementBrowse *b = data;
    NostrEvent *ev = in->event;
    if (!md_host_announcement_valid(ev, (int64_t)time(NULL))) goto done;
    const char *author = nostr_event_get_pubkey(ev);
    if (b->author && strcmp(author, b->author)) goto done;
    MdPublicHost candidate = {.created_at = nostr_event_get_created_at(ev)};
    memcpy(candidate.author, author, 65);
    if (nostr_event_compute_id(ev, candidate.id) != NOSTR_EVENT_VALIDATION_OK) goto done;
    pthread_mutex_lock(&b->mu);
    size_t relay = browse_relay(b, in->relay);
    if (relay < b->result->requested && !b->terminal[relay]) {
        MdPublicHosts *r = b->result;
        size_t i = 0;
        while (i < r->count && strcmp(r->hosts[i].author, candidate.author)) ++i;
        if (i == r->count && i == MD_HOST_ANNOUNCEMENT_LIMIT) {
            i = 0;
            for (size_t j = 1; j < r->count; ++j)
                if (public_host_order(&r->hosts[j], &r->hosts[i]) > 0) i = j;
        }
        if (i == r->count) r->hosts[r->count++] = candidate;
        else if (public_host_order(&candidate, &r->hosts[i]) < 0) r->hosts[i] = candidate;
    }
    pthread_mutex_unlock(&b->mu);
done:
    nostr_event_free(ev);
}

void md_host_announcement_browse(const MdRelayPlan *configured, const char *author,
    MdPublicHosts *out) {
    memset(out, 0, sizeof(*out));
    if (!configured || configured->count > MD_RELAY_TARGET_MAX ||
        (author && strspn(author, "0123456789abcdef") != 64) || (author && strlen(author) != 64)) return;
    AnnouncementBrowse b = {.result = out, .author = author};
    for (size_t i = 0; i < configured->count; ++i)
        if (configured->target[i].source == MD_RELAY_CONFIGURED)
            b.urls[out->requested++] = configured->target[i].url;
    if (!out->requested || pthread_mutex_init(&b.mu, NULL)) return;
    if (md_cond_init_monotonic(&b.cv)) { pthread_mutex_destroy(&b.mu); return; }
    NostrSimplePool *pool = nostr_simple_pool_new();
    int64_t now = (int64_t)time(NULL);
    NostrFilterBuilder *builder = nostr_filter_builder_kinds(nostr_filter_builder_new(), MD_HOST_ANNOUNCEMENT_KIND, -1);
    if (author) builder = nostr_filter_builder_authors(builder, author, NULL);
    builder = nostr_filter_builder_tag(builder, "d", MD_HOST_ANNOUNCEMENT_D);
    builder = nostr_filter_builder_since(builder, now - MD_HOST_ANNOUNCEMENT_TTL);
    builder = nostr_filter_builder_until(builder, now + MD_HOST_ANNOUNCEMENT_SKEW);
    NostrFilter *filter = nostr_filter_builder_build(nostr_filter_builder_limit(builder, MD_HOST_ANNOUNCEMENT_LIMIT));
    NostrFilters *filters = nostr_filters_new();
    if (pool && filter && filters) {
        nostr_filters_add(filters, filter);
        nostr_simple_pool_disconnect_all(pool);
        NostrPoolSubscription *sub = nostr_simple_pool_subscription_open(pool, b.urls,
            out->requested, filters, true, browse_event, browse_boundary, &b);
        if (sub) {
            nostr_simple_pool_start(pool);
            uint64_t deadline = md_monotonic_ns() + 5000000000ULL;
            pthread_mutex_lock(&b.mu);
            while (b.settled < out->requested && !md_cond_timedwait_until(&b.cv, &b.mu, deadline)) {}
            pthread_mutex_unlock(&b.mu);
            /* Complete at EOSE or an explicit CLOSED. A missing boundary is
             * a failed relay (reported as incomplete), not empty history. */
            nostr_pool_subscription_free(sub);
        }
    }
    if (pool) nostr_simple_pool_free(pool);
    nostr_filter_free(filter);
    nostr_filters_free(filters);
    pthread_cond_destroy(&b.cv);
    pthread_mutex_destroy(&b.mu);
    now = (int64_t)time(NULL);
    size_t valid = 0;
    for (size_t i = 0; i < out->count; ++i)
        if (out->hosts[i].created_at + MD_HOST_ANNOUNCEMENT_TTL > now) out->hosts[valid++] = out->hosts[i];
    out->count = valid;
    qsort(out->hosts, out->count, sizeof(out->hosts[0]), public_host_order);
}

struct MdHostAnnouncement {
    MdNostr *nostr;
    MdManagedStore *settings;
    MdAccountWatch *watch;
    CancelContextResult attempt;
    MdSignerCancel *signer_cancel;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t worker;
    bool enabled, stop, configured, started;
    uint64_t epoch, revision;
    const char *status;
    void (*changed)(void *);
    void *data;
};

static void changed(MdHostAnnouncement *a, const char *status) {
    a->status = status;
    ++a->revision;
    if (a->changed) a->changed(a->data);
}

static void cancel_attempt(MdHostAnnouncement *a) {
    if (a->signer_cancel) md_signer_cancel(a->signer_cancel);
    if (a->attempt.context) a->attempt.cancel(a->attempt.context);
}

static void *announcement_worker(void *data) {
    MdHostAnnouncement *a = data;
    uint64_t epoch = 0, next = 0;
    size_t cursor = 0;
    pthread_mutex_lock(&a->mu);
    while (!a->stop) {
        if (!a->enabled || !a->configured) {
            pthread_cond_wait(&a->cv, &a->mu);
            continue;
        }
        if (epoch != a->epoch) { epoch = a->epoch; next = 0; }
        uint64_t now = md_monotonic_ns();
        if (now < next) {
            md_cond_timedwait_until(&a->cv, &a->mu, next);
            continue;
        }
        next = now + MD_HOST_ANNOUNCEMENT_REFRESH * 1000000000ULL;
        a->attempt = md_nostr_announcement_context(a->nostr);
        a->signer_cancel = md_signer_cancel_new();
        GoContext *context = a->attempt.context;
        MdSignerCancel *signer_cancel = a->signer_cancel;
        pthread_mutex_unlock(&a->mu);
        bool accepted = md_nostr_publish_host_announcement(a->nostr, context, signer_cancel, &cursor);
        pthread_mutex_lock(&a->mu);
        cancel_attempt(a);
        if (context) go_context_unref(context);
        a->attempt.context = NULL;
        if (signer_cancel) md_signer_cancel_free(signer_cancel);
        a->signer_cancel = NULL;
        if (!a->stop && a->epoch == epoch && a->enabled) {
            const char *status = accepted ? "published" : "unavailable";
            if (strcmp(a->status, status)) changed(a, status);
        }
    }
    pthread_mutex_unlock(&a->mu);
    return NULL;
}

void md_host_announcement_shutdown(MdHostAnnouncement *a) {
    if (!a) return;
    pthread_mutex_lock(&a->mu);
    if (!a->stop) {
        a->stop = true;
        cancel_attempt(a);
        changed(a, "unavailable");
        pthread_cond_broadcast(&a->cv);
    }
    pthread_mutex_unlock(&a->mu);
    md_nostr_announcement_wake(a->nostr);
}

static void revoked(void *data) { md_host_announcement_shutdown(data); }

MdHostAnnouncement *md_host_announcement_start(MdNostr *n, MdAccountBinding *owner,
    bool configured, void (*notify)(void *), void *data) {
    if (!n || md_account_binding_role(owner) != MD_ACCOUNT_HOST) return NULL;
    MdManagedStore *store = md_host_settings_open(owner);
    if (!store) return NULL;
    MdHostAnnouncement *a = calloc(1, sizeof(*a));
    if (!a || pthread_mutex_init(&a->mu, NULL)) goto fail;
    if (md_cond_init_monotonic(&a->cv)) { pthread_mutex_destroy(&a->mu); goto fail; }
    a->nostr = n;
    a->settings = store;
    a->configured = configured;
    a->changed = notify;
    a->data = data;
    a->enabled = md_host_settings_public_announcement(store);
    a->status = a->enabled ? "unavailable" : "off";
    a->revision = a->epoch = 1;
    a->watch = md_account_binding_watch(owner, revoked, a);
    if (a->watch && !pthread_create(&a->worker, NULL, announcement_worker, a)) {
        a->started = true;
        return a;
    }
    md_host_announcement_stop(a);
    return NULL;
fail:
    free(a);
    md_managed_store_close(store);
    return NULL;
}

void md_host_announcement_stop(MdHostAnnouncement *a) {
    if (!a) return;
    md_host_announcement_shutdown(a);
    if (a->started) pthread_join(a->worker, NULL);
    md_account_binding_unwatch(a->watch);
    md_managed_store_close(a->settings);
    pthread_cond_destroy(&a->cv);
    pthread_mutex_destroy(&a->mu);
    free(a);
}

MdHostAnnouncementState md_host_announcement_state(MdHostAnnouncement *a) {
    if (!a) return (MdHostAnnouncementState){false, 0, "unavailable"};
    pthread_mutex_lock(&a->mu);
    MdHostAnnouncementState s = { !a->stop && a->enabled, a->revision,
                                  a->stop ? "unavailable" : a->status };
    pthread_mutex_unlock(&a->mu);
    return s;
}

const char *md_host_announcement_set(MdHostAnnouncement *a, uint64_t revision, bool enabled) {
    if (!a) return "announcement_unavailable";
    pthread_mutex_lock(&a->mu);
    const char *error = NULL;
    if (a->stop) error = "announcement_unavailable";
    else if (revision != a->revision) error = "conflict";
    else {
        bool was_enabled = a->enabled;
        if (!enabled) {
            a->enabled = false; /* Fail closed even if storage fails. */
            cancel_attempt(a);
        }
        if (!md_host_settings_set_public_announcement(a->settings, enabled)) error = "settings_write_failed";
        else a->enabled = enabled;
        const char *status = !enabled && error ? "off_unsaved" : !a->enabled ? "off" :
            was_enabled ? a->status : "unavailable";
        if (a->enabled != was_enabled) {
            ++a->epoch;
            pthread_cond_broadcast(&a->cv);
        }
        if (strcmp(status, a->status)) changed(a, status);
    }
    pthread_mutex_unlock(&a->mu);
    if (!enabled) md_nostr_announcement_wake(a->nostr);
    return error;
}
