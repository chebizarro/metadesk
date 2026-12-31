#include "host_access.h"
#include "md_test.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
static MdSessionRequest req(unsigned n, int64_t expiry) {
    MdSessionRequest r = {.capabilities=MD_HOST_ACCESS_CAPS, .issued_at=100, .expires_at=expiry};
    snprintf(r.request_id,sizeof(r.request_id),"%032x",n); return r;
}
static void peer(unsigned n,char out[65]) { snprintf(out,65,"%064x",n); }
static MdHostAccessSnapshot view(MdHostAccess *a,int64_t now) {
    MdHostAccessSnapshot v; md_host_access_snapshot(a,now,&v); return v;
}
static void bounds_expiry(void) {
    MdHostAccess a; MD_CHECK(!md_host_access_init(&a));
    for (unsigned i=1;i<=16;i++) { char pk[65];peer(i,pk);MdSessionRequest r=req(i,110);MD_CHECK(!md_host_access_enqueue(&a,pk,&r,100)); }
    char pk[65];peer(17,pk);MdSessionRequest r=req(17,110);
    MD_CHECK(md_host_access_enqueue(&a,pk,&r,100)<0);
    MdHostAccessSnapshot old=view(&a,100); MD_CHECK(old.count==16);
    MdHostRequest selected;
    MD_CHECK(md_host_access_decide(&a,old.generation,old.revision,old.requests[0].request.request_id,true,false,1,7,110,&selected)<0);
    MD_CHECK(view(&a,110).count==0);
    MD_CHECK(!md_host_access_enqueue(&a,pk,&r,109));
    MD_CHECK(md_host_access_enqueue(&a,pk,&r,109)<0);
    md_host_access_destroy(&a);
}
typedef struct { MdHostAccess *a; MdHostAccessSnapshot v; bool approve; int rc; pthread_mutex_t *mu; pthread_cond_t *cv; int *ready; bool *go; } Race;
/* A portable start barrier (macOS has no pthread_barrier_t). */
static void *race(void *data) {
    Race *r=data;
    pthread_mutex_lock(r->mu); ++*r->ready; pthread_cond_broadcast(r->cv);
    while (!*r->go) pthread_cond_wait(r->cv,r->mu);
    pthread_mutex_unlock(r->mu);
    r->rc=md_host_access_decide(r->a,r->v.generation,r->v.revision,r->v.requests[0].request.request_id,r->approve,false,1,7,100,NULL);
    return NULL;
}
static void decision_race(void) {
    for (int i=0;i<100;i++) {
        MdHostAccess a;MD_CHECK(!md_host_access_init(&a));char pk[65];peer(1,pk);MdSessionRequest r=req(1,110);
        MD_CHECK(!md_host_access_enqueue(&a,pk,&r,100));
        pthread_mutex_t mu=PTHREAD_MUTEX_INITIALIZER;pthread_cond_t cv=PTHREAD_COND_INITIALIZER;
        int ready=0;bool go=false;
        Race x={.a=&a,.v=view(&a,100),.approve=true,.mu=&mu,.cv=&cv,.ready=&ready,.go=&go},y=x;y.approve=false;
        pthread_t t,u;MD_CHECK(!pthread_create(&t,NULL,race,&x));MD_CHECK(!pthread_create(&u,NULL,race,&y));
        pthread_mutex_lock(&mu);while(ready<2)pthread_cond_wait(&cv,&mu);go=true;pthread_cond_broadcast(&cv);pthread_mutex_unlock(&mu);
        pthread_join(t,NULL);pthread_join(u,NULL);MD_CHECK((x.rc==0)+(y.rc==0)==1);
        pthread_cond_destroy(&cv);pthread_mutex_destroy(&mu);md_host_access_destroy(&a);
    }
}
static MdSessionAccept prepare(MdHostAccess *a, MdSession *s, const char *id,
                               uint32_t caps, bool loaded) {
    MdSessionAccept acc = {0};
    md_session_init(s);
    MD_CHECK(md_session_accept(s,"session-id",caps)==0);
    MD_CHECK(md_host_access_prepare(a,id,s,&acc,loaded));
    return acc;
}
static bool bind(MdHostAccess *a, MdSession *s, const char *id,
                 MdSessionAccept *acc, bool loaded, uint64_t deadline_ms) {
    char *proof = md_session_bind_to_json(acc);
    MD_CHECK(proof != NULL);
    bool ok = proof && md_host_access_bound(a,id,s,(uint8_t *)proof,strlen(proof),loaded,deadline_ms);
    free(proof);
    return ok;
}
static void decisions(void) {
    MdHostAccess a;MD_CHECK(!md_host_access_init(&a));char pk[65];peer(1,pk);MdSessionRequest r=req(1,110);
    MD_CHECK(!md_host_access_enqueue(&a,pk,&r,100));
    MdHostAccessSnapshot v=view(&a,100);MdHostRequest q;
    MD_CHECK(md_host_access_decide(&a,"old",v.revision,r.request_id,true,false,1,7,100,&q)<0);
    MD_CHECK(md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,false,8,7,100,&q)<0);
    MD_CHECK(md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,false,4,3,100,&q)<0);
    MD_CHECK(md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,false,0,7,100,&q)<0);
    MD_CHECK(!md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,true,1,7,100,&q));
    MD_CHECK(!md_host_access_take(&a,100,NULL,&q));
    MD_CHECK(md_host_access_remembered(&a,&q,false,100)<0); // failed OK never approves
    v=view(&a,100);MD_CHECK(v.requests[0].state==MD_HOST_PENDING);
    MD_CHECK(!md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,true,1,7,100,&q));
    md_host_access_cancel(&a,pk,r.request_id);
    MD_CHECK(md_host_access_remembered(&a,&q,true,100)<0);
    MD_CHECK(!md_host_access_take(&a,100,NULL,&q));
    int64_t now = (int64_t)time(NULL);
    r=req(2,now+30);MD_CHECK(!md_host_access_enqueue(&a,pk,&r,now));v=view(&a,now);
    MD_CHECK(!md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,false,1,7,now,&q));
    MD_CHECK(md_host_access_decide(&a,v.generation,v.revision,r.request_id,false,false,0,7,now,&q)<0);
    MD_CHECK(md_host_access_take(&a,now,NULL,&q)&&q.granted==1);
    char other[65];peer(2,other);md_host_access_cancel(&a,other,r.request_id);MD_CHECK(md_host_access_valid(&a,r.request_id));
    MD_CHECK(md_host_access_auto(&a,other,&r,1,now)==MD_HOST_ADMISSION_BUSY);
    MdSession s; MdSessionAccept acc = prepare(&a,&s,r.request_id,1,false);
    MD_CHECK(bind(&a,&s,r.request_id,&acc,false,UINT64_MAX));
    MdSessionRequest another=req(4,now+30);
    MD_CHECK(md_host_access_auto(&a,pk,&another,1,now)==MD_HOST_ADMISSION_BUSY);
    v=view(&a,100);
    MD_CHECK(md_host_access_kick(&a,v.generation,v.revision,"wrong")<0);
    MD_CHECK(!md_host_access_kick(&a,v.generation,v.revision,"session-id"));MD_CHECK(!md_host_access_valid(&a,r.request_id));
    MD_CHECK(md_host_access_kick(&a,v.generation,v.revision,"session-id")<0);
    md_host_access_release(&a,"wrong"); MD_CHECK(view(&a,100).occupied);
    md_host_access_release(&a,r.request_id);MD_CHECK(!view(&a,100).occupied);
    r=req(3,110);MD_CHECK(!md_host_access_enqueue(&a,pk,&r,100));v=view(&a,100);
    MD_CHECK(!md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,true,1,7,100,&q));
    MD_CHECK(md_host_access_remembered(&a,&q,true,110)<0);
    MD_CHECK(!md_host_access_take(&a,110,NULL,&q));
    md_host_access_stop(&a);MD_CHECK(md_host_access_enqueue(&a,pk,&r,100)<0);
    md_host_access_destroy(&a);
}
static void clipboard_exact_caps(void) {
    MdHostAccess a; MD_CHECK(!md_host_access_init(&a)); char pk[65]; peer(1,pk);
    MdSessionRequest r=req(20,110); r.capabilities=MD_CAP_VIDEO|MD_CAP_CLIPBOARD; r.clipboard_directions=MD_CLIPBOARD_SEND;
    MD_CHECK(!md_host_access_enqueue(&a,pk,&r,100)); MdHostAccessSnapshot v=view(&a,100); MdHostRequest q;
    MD_CHECK(!md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,false,MD_CAP_CLIPBOARD,MD_HOST_ACCESS_CAPS,100,&q));
    MD_CHECK(md_host_access_take(&a,100,NULL,&q) && q.granted==MD_CAP_CLIPBOARD && q.request.clipboard_directions==MD_CLIPBOARD_SEND);
    md_host_access_release(&a,r.request_id); r=req(21,110); r.capabilities=MD_CAP_VIDEO;
    MD_CHECK(!md_host_access_enqueue(&a,pk,&r,100)); v=view(&a,100);
    MD_CHECK(md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,false,MD_CAP_VIDEO|MD_CAP_CLIPBOARD,MD_HOST_ACCESS_CAPS,100,&q)<0);
    md_host_access_destroy(&a);
}
static void revoke_peer(void) {
    MdHostAccess a; MD_CHECK(!md_host_access_init(&a));
    char first[65], other[65]; peer(1,first); peer(2,other);
    MdSessionRequest one=req(10,110), two=req(11,110);
    MD_CHECK(!md_host_access_enqueue(&a,first,&one,100));
    MD_CHECK(!md_host_access_enqueue(&a,other,&two,100));
    MdHostAccessSnapshot v=view(&a,100); MdHostRequest selected;
    MD_CHECK(!md_host_access_decide(&a,v.generation,v.revision,one.request_id,true,true,1,7,100,&selected));
    md_host_access_revoke_peer(&a,first);
    MD_CHECK(md_host_access_remembered(&a,&selected,true,100)<0);
    v=view(&a,100); MD_CHECK(v.count==1 && !strcmp(v.requests[0].peer,other));
    MD_CHECK(md_host_access_auto(&a,first,&one,1,100)==MD_HOST_ADMISSION_DROP);
    one=req(12,110);
    MD_CHECK(!md_host_access_auto(&a,first,&one,1,100));
    md_host_access_revoke_peer(&a,other); MD_CHECK(md_host_access_valid(&a,one.request_id));
    md_host_access_revoke_peer(&a,first); MD_CHECK(!md_host_access_valid(&a,one.request_id));
    MD_CHECK(view(&a,100).revoked); md_host_access_destroy(&a);
}
static void remembered_ledger(void) {
    MdHostAccess a; MD_CHECK(!md_host_access_init(&a));
    char first[65], second[65]; peer(1,first); peer(2,second);
    MdSessionRequest r=req(1,110);
    MD_CHECK(md_host_access_auto(&a,first,&r,0,100)==MD_HOST_ADMISSION_DROP);
    MD_CHECK(md_host_access_auto(&a,first,&r,1,100)==MD_HOST_ADMISSION_RESERVED);
    for (unsigned i=2;i<=MD_HOST_REMEMBERED_IDS;i++) {
        r=req(i,110);
        MD_CHECK(md_host_access_auto(&a,first,&r,1,100)==MD_HOST_ADMISSION_BUSY);
    }
    md_host_access_revoke_peer(&a,first);
    md_host_access_release(&a,req(1,110).request_id);
    r=req(1,110);
    MD_CHECK(md_host_access_auto(&a,first,&r,1,100)==MD_HOST_ADMISSION_DROP);
    MD_CHECK(md_host_access_auto(&a,second,&r,1,100)==MD_HOST_ADMISSION_RESERVED);
    md_host_access_release(&a,r.request_id);
    r=req(MD_HOST_REMEMBERED_IDS+1,150);
    MD_CHECK(md_host_access_auto(&a,first,&r,1,140)==MD_HOST_ADMISSION_DROP);
    MD_CHECK(md_host_access_auto(&a,first,&r,1,141)==MD_HOST_ADMISSION_RESERVED);
    md_host_access_release(&a,r.request_id);
    MD_CHECK(md_host_access_auto(&a,second,&r,1,150)==MD_HOST_ADMISSION_DROP);
    md_host_access_destroy(&a);
}

static void principal_budget(void) {
    MdHostAccess a; MD_CHECK(!md_host_access_init(&a));
    char pk[65]; peer(0,pk);
    MdSessionRequest r=req(1,110);
    MD_CHECK(md_host_access_auto(&a,pk,&r,1,100)==MD_HOST_ADMISSION_RESERVED);
    for (unsigned i=1;i<MD_HOST_REMEMBERED_PRINCIPALS;i++) {
        peer(i,pk);
        MD_CHECK(md_host_access_auto(&a,pk,&r,1,100)==MD_HOST_ADMISSION_BUSY);
    }
    md_host_access_release(&a,r.request_id);
    r=req(2,150);
    peer(MD_HOST_REMEMBERED_PRINCIPALS,pk);
    MD_CHECK(md_host_access_auto(&a,pk,&r,1,140)==MD_HOST_ADMISSION_DROP);
    peer(1,pk);
    MD_CHECK(md_host_access_auto(&a,pk,&r,1,140)==MD_HOST_ADMISSION_RESERVED);
    md_host_access_release(&a,r.request_id);
    peer(MD_HOST_REMEMBERED_PRINCIPALS,pk);
    MD_CHECK(md_host_access_auto(&a,pk,&r,1,141)==MD_HOST_ADMISSION_RESERVED);
    md_host_access_destroy(&a);
}

static void attended_ledger(void) {
    MdHostAccess a; MD_CHECK(!md_host_access_init(&a));
    char first[65], second[65]; peer(1,first); peer(2,second);
    MdSessionRequest original=req(1,110), r=req(2,110);
    MD_CHECK(!md_host_access_enqueue(&a,first,&original,100));
    MD_CHECK(md_host_access_enqueue(&a,first,&r,100)<0);
    md_host_access_cancel(&a,first,original.request_id);
    MD_CHECK(md_host_access_enqueue(&a,first,&original,100)<0);
    MD_CHECK(!md_host_access_enqueue(&a,first,&r,100)); /* not tombstoned on failed insert */
    md_host_access_cancel(&a,first,r.request_id);
    for (unsigned i=3;i<=MD_HOST_ATTENDED_IDS;i++) {
        r=req(i,110);
        MD_CHECK(!md_host_access_enqueue(&a,first,&r,100));
        md_host_access_cancel(&a,first,r.request_id);
    }
    MD_CHECK(md_host_access_enqueue(&a,second,&original,100)<0);
    MD_CHECK(md_host_access_auto(&a,second,&original,1,100)==MD_HOST_ADMISSION_RESERVED);
    md_host_access_release(&a,original.request_id);
    r=req(MD_HOST_ATTENDED_IDS+1,150);
    MD_CHECK(md_host_access_enqueue(&a,first,&r,140)<0);
    MD_CHECK(!md_host_access_enqueue(&a,first,&r,141));
    md_host_access_destroy(&a);
}

static void stale_remember_claim(void) {
    MdHostAccess a; MD_CHECK(!md_host_access_init(&a));
    char first[65], second[65]; peer(1,first); peer(2,second);
    MdSessionRequest r=req(1,110);
    MdHostRequest old, current, taken;
    MD_CHECK(!md_host_access_enqueue(&a,first,&r,100));
    MdHostAccessSnapshot v=view(&a,100);
    MD_CHECK(!md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,true,1,7,100,&old));
    md_host_access_cancel(&a,first,r.request_id);
    MD_CHECK(!md_host_access_enqueue(&a,second,&r,100));
    v=view(&a,100);
    MD_CHECK(!md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,true,1,7,100,&current));
    MD_CHECK(md_host_access_remembered(&a,&old,true,100)<0);
    MD_CHECK(!md_host_access_take(&a,100,NULL,&taken));
    MD_CHECK(!md_host_access_remembered(&a,&current,true,100));
    MD_CHECK(md_host_access_take(&a,100,NULL,&taken) && !strcmp(taken.peer,second));
    md_host_access_destroy(&a);
}

static void busy_budget(void) {
    MdHostAccess a; MD_CHECK(!md_host_access_init(&a));
    char pk[65]; peer(0,pk); MdSessionRequest r=req(1,110);
    MD_CHECK(md_host_access_auto(&a,pk,&r,1,100)==MD_HOST_ADMISSION_RESERVED);
    for (unsigned i=1;i<=MD_HOST_BUSY_PER_SECOND+1;i++) {
        peer(i,pk);
        MD_CHECK(md_host_access_auto(&a,pk,&r,1,100)==MD_HOST_ADMISSION_BUSY);
        MD_CHECK(md_host_access_allow_busy_reply(&a,pk,0)==(i<=MD_HOST_BUSY_PER_SECOND));
    }
    MD_CHECK(!md_host_access_allow_busy_reply(&a,pk,999999999));
    MD_CHECK(md_host_access_allow_busy_reply(&a,pk,1000000000));
    peer(1,pk);
    MD_CHECK(!md_host_access_allow_busy_reply(&a,pk,1999999999));
    MD_CHECK(md_host_access_allow_busy_reply(&a,pk,2000000000));
    md_host_access_destroy(&a);
}

static uint32_t fixture_grant(const void *data, const char *peer_hex) {
    (void)peer_hex;
    return data ? *(const uint32_t *)data : 0;
}

static void projections(void) {
    MdHostAccess a; MD_CHECK(!md_host_access_init(&a));
    char pk[65]; peer(1,pk);
    int64_t now = (int64_t)time(NULL);
    uint32_t full = MD_CAP_VIDEO | MD_CAP_INPUT, mask = full;
    MdNostrAclView policy = {.version=1,.loaded=true,.grant=fixture_grant,.policy=&mask};
    md_host_access_project(&policy,&a);
    MdSession s; MdSessionRequest r=req(21,now+30);
    r.capabilities=full;
    MD_CHECK(md_host_access_auto(&a,pk,&r,full,now)==MD_HOST_ADMISSION_RESERVED);
    MdSessionAccept acc=prepare(&a,&s,r.request_id,full,true);
    mask=MD_CAP_VIDEO; ++policy.version;
    md_host_access_project(&policy,&a);
    MD_CHECK(!bind(&a,&s,r.request_id,&acc,true,UINT64_MAX));
    MD_CHECK(view(&a,100).revoked);
    mask=full; ++policy.version;
    md_host_access_project(&policy,&a);
    MD_CHECK(!bind(&a,&s,r.request_id,&acc,true,UINT64_MAX));
    md_host_access_release(&a,r.request_id);

    r=req(22,now+30); r.capabilities=full;
    MD_CHECK(md_host_access_auto(&a,pk,&r,full,now)==MD_HOST_ADMISSION_RESERVED);
    acc=prepare(&a,&s,r.request_id,full,true);
    MD_CHECK(!bind(&a,&s,r.request_id,&acc,false,UINT64_MAX)); /* transport no longer ready */
    MD_CHECK(!bind(&a,&s,r.request_id,&acc,true,0)); /* proof arrived but commit lost the deadline */
    MD_CHECK(bind(&a,&s,r.request_id,&acc,true,UINT64_MAX));
    MD_CHECK(!s.stream_token[0] && !bind(&a,&s,r.request_id,&acc,true,UINT64_MAX));
    uint64_t revision=view(&a,100).revision;
    mask=0;
    md_host_access_project(&policy,&a); /* duplicate version must not apply */
    --policy.version; md_host_access_project(&policy,&a); ++policy.version;
    MD_CHECK(md_host_access_permit(&a,r.request_id,full) && view(&a,100).revision==revision);
    mask=full|MD_CAP_AGENT; ++policy.version;
    md_host_access_project(&policy,&a);
    MD_CHECK(view(&a,100).active.granted==full && view(&a,100).revision==revision);
    policy.loaded=false; mask=MD_CAP_VIDEO; ++policy.version;
    md_host_access_project(&policy,&a); /* winner during transport recovery */
    MdHostAccessSnapshot v=view(&a,100);
    MD_CHECK(v.active.granted==mask && v.ceiling==full && v.applied_acl_version==policy.version);
    MD_CHECK(!md_host_access_permit(&a,r.request_id,MD_CAP_INPUT) && v.legacy_reduced);
    mask=full; ++policy.version; md_host_access_project(&policy,&a);
    MD_CHECK(view(&a,100).active.granted==MD_CAP_VIDEO && !md_host_access_valid(&a,r.request_id));
    policy.policy=NULL; ++policy.version; md_host_access_project(&policy,&a);
    MD_CHECK(view(&a,100).revoked && !view(&a,100).active.granted);
    md_host_access_release(&a,r.request_id);

    MdHostRequest q;
    r=req(23,110); MD_CHECK(!md_host_access_enqueue(&a,pk,&r,100));
    v=view(&a,100);
    MD_CHECK(!md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,true,1,7,100,&q));
    MD_CHECK(!md_host_access_remembered(&a,&q,true,100));
    MD_CHECK(view(&a,100).requests[0].source==MD_HOST_GRANT_REMEMBERED);
    ++policy.version; md_host_access_project(&policy,&a);
    MD_CHECK(!md_host_access_take(&a,100,NULL,&q));
    r=req(24,now+30); MD_CHECK(!md_host_access_enqueue(&a,pk,&r,now));
    v=view(&a,now);
    MD_CHECK(!md_host_access_decide(&a,v.generation,v.revision,r.request_id,true,false,1,7,now,&q));
    ++policy.version; md_host_access_project(&policy,&a);
    MD_CHECK(md_host_access_take(&a,now,NULL,&q) && q.source==MD_HOST_GRANT_ONCE);
    acc=prepare(&a,&s,r.request_id,1,false);
    MD_CHECK(bind(&a,&s,r.request_id,&acc,false,UINT64_MAX));
    ++policy.version; md_host_access_project(&policy,&a);
    MD_CHECK(md_host_access_permit(&a,r.request_id,1));
    md_host_access_stop(&a);
    MD_CHECK(!md_host_access_valid(&a,r.request_id));
    MD_CHECK(md_host_access_auto(&a,pk,&r,1,100)==MD_HOST_ADMISSION_DROP);
    md_host_access_destroy(&a);
}

static void live_grant_projections(void) {
    MdHostAccess a; MD_CHECK(!md_host_access_init(&a));
    char pk[65]; peer(1,pk);
    int64_t now = (int64_t)time(NULL);
    uint32_t mask = MD_HOST_ACCESS_CAPS;
    MdNostrAclView policy = {.version=1,.loaded=true,.grant=fixture_grant,.policy=&mask};
    md_host_access_project(&policy, &a);
    MdSessionRequest r = req(25, now+30);
    r.live_grants = true;
    MD_CHECK(md_host_access_auto(&a,pk,&r,mask,now)==MD_HOST_ADMISSION_RESERVED);
    MdSession s;
    MdSessionAccept acc = prepare(&a,&s,r.request_id,mask,true);
    MD_CHECK(acc.live_grants && bind(&a,&s,r.request_id,&acc,true,UINT64_MAX));
    bool done = false;
    const uint32_t losses[] = {MD_CAP_INPUT, MD_CAP_MONITOR, MD_CAP_CLIPBOARD, MD_CAP_AGENT};
    for (size_t i=0; i<sizeof(losses)/sizeof(*losses); ++i) {
        mask &= ~losses[i];
        ++policy.version; md_host_access_project(&policy, &a);
        MdHostGrantUpdate update;
        MD_CHECK(md_host_access_wait_grants(&a,r.request_id,i,NULL,&done,&update));
        MD_CHECK(update.grants.granted==mask && update.grants.revision==i+1 && !update.send_end);
        MD_CHECK(md_host_access_permit(&a,r.request_id,mask));
        MD_CHECK(!md_host_access_permit(&a,r.request_id,losses[i]));
    }
    MD_CHECK(s.capabilities==MD_HOST_ACCESS_CAPS); /* ACK retains the bound ceiling */
    mask=MD_HOST_ACCESS_CAPS; ++policy.version; md_host_access_project(&policy,&a);
    MdHostGrantUpdate update=md_host_access_grant_update(&a,r.request_id);
    MD_CHECK(update.grants.granted==MD_CAP_VIDEO && update.grants.revision==4);
    mask=0; ++policy.version; md_host_access_project(&policy,&a);
    mask=MD_HOST_ACCESS_CAPS; ++policy.version; md_host_access_project(&policy,&a);
    update=md_host_access_grant_update(&a,r.request_id);
    MD_CHECK(!update.grants.granted && update.send_end && !md_host_access_valid(&a,r.request_id));
    MD_CHECK(!md_host_access_grant_update(&a,"other").send_end);
    md_host_access_release(&a,r.request_id);
    MD_CHECK(!md_host_access_grant_update(&a,r.request_id).send_end);
    md_host_access_destroy(&a);
}

static void successors(void) {
    enum { PROMOTE, CANCEL, EXPIRE, REMOVE_READD, UNLOADED, KICK, STOP };
    for (int mode = PROMOTE; mode <= STOP; ++mode) {
        MdHostAccess a;
        MD_CHECK(!md_host_access_init(&a));
        char same[65], other[65]; peer(1,same); peer(2,other);
        int64_t now = time(NULL);
        uint32_t mask = MD_CAP_VIDEO;
        MdNostrAclView policy = {.version=1,.loaded=true,.grant=fixture_grant,.policy=&mask};
        md_host_access_project(&policy,&a);
        MdSessionRequest old=req(1,now+30), held=req(2,now+30), extra=req(3,now+30);
        old.issued_at=held.issued_at=extra.issued_at=now;
        MdHostRequest q;
        MD_CHECK(md_host_access_auto(&a,same,&old,mask,now)==MD_HOST_ADMISSION_RESERVED);
        MD_CHECK(md_host_access_take(&a,now,&policy,&q));
        MdSession s;
        MdSessionAccept acc=prepare(&a,&s,old.request_id,mask,true);
        MD_CHECK(bind(&a,&s,old.request_id,&acc,true,UINT64_MAX));
        MD_CHECK(md_host_access_auto(&a,other,&held,mask,now)==MD_HOST_ADMISSION_BUSY);
        MD_CHECK(md_host_access_auto(&a,same,&held,mask,now)==MD_HOST_ADMISSION_HELD);
        MD_CHECK(md_host_access_auto(&a,same,&held,mask,now)==MD_HOST_ADMISSION_DROP);
        MD_CHECK(md_host_access_auto(&a,same,&extra,mask,now)==MD_HOST_ADMISSION_BUSY);
        md_host_access_cancel(&a,other,held.request_id);
        MD_CHECK(!md_host_access_take(&a,now,&policy,&q));
        MD_CHECK(md_host_access_valid(&a,old.request_id));
        switch (mode) {
        case CANCEL: md_host_access_cancel(&a,same,held.request_id); break;
        case EXPIRE:
            MD_CHECK(!md_host_access_expire_successor(&a,held.expires_at-1,&q));
            MD_CHECK(md_host_access_expire_successor(&a,held.expires_at,&q));
            MD_CHECK(!strcmp(q.request.request_id,held.request_id));
            MD_CHECK(!md_host_access_expire_successor(&a,held.expires_at,&q));
            break;
        case REMOVE_READD:
            mask=0; ++policy.version; md_host_access_project(&policy,&a);
            mask=MD_CAP_VIDEO; ++policy.version; md_host_access_project(&policy,&a);
            break;
        case UNLOADED: policy.loaded=false; break;
        case KICK: {
            MdHostAccessSnapshot v=view(&a,now);
            MD_CHECK(!md_host_access_kick(&a,v.generation,v.revision,v.session_id));
            break;
        }
        case STOP: md_host_access_stop(&a); break;
        case PROMOTE:
            MD_CHECK(md_host_access_allow_busy_reply(&a,same,0));
            MD_CHECK(!md_host_access_allow_busy_reply(&a,same,1));
            break;
        }
        md_host_access_release(&a,old.request_id);
        if (mode==PROMOTE) {
            MdSessionRequest competing=extra; strcpy(competing.request_id, "00000000000000000000000000000004");
            MD_CHECK(md_host_access_auto(&a,other,&competing,mask,now)==MD_HOST_ADMISSION_BUSY);
            MD_CHECK(md_host_access_take(&a,now,&policy,&q));
            MD_CHECK(!strcmp(q.request.request_id,held.request_id));
            md_host_access_release(&a,old.request_id);
            md_host_access_cancel(&a,same,old.request_id);
            MD_CHECK(md_host_access_valid(&a,held.request_id));
            md_host_access_cancel(&a,same,held.request_id);
            MD_CHECK(!md_host_access_valid(&a,held.request_id));
        } else MD_CHECK(!md_host_access_take(&a,now,&policy,&q));
        md_host_access_destroy(&a);
    }
}

static void startup_and_replay(void) {
    MdHostAccess host;
    MD_CHECK(!md_host_access_init(&host));
    char pk[65]; peer(17, pk);
    int64_t now = time(NULL), issued = now - 30;
    MdSessionRequest r = {.startup_wait = true, .capabilities = MD_CAP_VIDEO};
    MD_CHECK(!md_session_request_prepare(&r, issued, 10));
    MD_CHECK(md_host_access_auto(&host, pk, &r, MD_CAP_VIDEO, issued) == MD_HOST_ADMISSION_RESERVED);
    MD_CHECK(!md_host_access_extend_startup(&host, r.request_id, issued, issued + 150)); /* not claimed */
    MdHostRequest q;
    MD_CHECK(md_host_access_take(&host, issued, NULL, &q));
    MD_CHECK(!md_host_access_extend_startup(&host, r.request_id, now, issued + 150)); /* past ingress expiry */
    MD_CHECK(md_host_access_extend_startup(&host, r.request_id, issued + 1, issued + 150));
    MD_CHECK(!md_host_access_extend_startup(&host, r.request_id, issued + 1, issued + 160));
    MD_CHECK(md_host_access_auto(&host, pk, &r, MD_CAP_VIDEO, now) == MD_HOST_ADMISSION_DROP);
    MdSession state;
    MdSessionAccept accept = prepare(&host, &state, r.request_id, MD_CAP_VIDEO, true);
    MD_CHECK(bind(&host, &state, r.request_id, &accept, true, state.stream_deadline_ms));
    md_host_access_destroy(&host);
    MD_CHECK(!md_host_access_init(&host)); /* replay still fails on host restart */
    MD_CHECK(md_host_access_auto(&host, pk, &r, MD_CAP_VIDEO, now) == MD_HOST_ADMISSION_DROP);
    md_host_access_destroy(&host);
}

static uint32_t fixture_features(const void *data, const char *peer_hex) {
    (void)peer_hex;
    return ((const uint32_t *)data)[1];
}

static void feature_projection(void) {
    MdHostAccess a;
    MD_CHECK(!md_host_access_init(&a));
    md_host_access_set_features(&a, MD_FEATURE_SCREENSHOT);
    char pk[65]; peer(17, pk);
    int64_t now = time(NULL);
    MdSessionRequest r = req(14, now + 30);
    r.issued_at = now;
    r.live_grants = true;
    r.features = MD_FEATURE_SCREENSHOT | MD_FEATURE_FILES_READ;
    MD_CHECK(!md_host_access_enqueue(&a, pk, &r, now));
    MdHostAccessSnapshot v = view(&a, now);
    MD_CHECK(md_host_access_decide_features(&a, v.generation, v.revision, r.request_id, true, false,
        MD_CAP_VIDEO, MD_HOST_ACCESS_CAPS, MD_FEATURE_FILES_READ, now, NULL) < 0);
    MD_CHECK(md_host_access_decide_features(&a, v.generation, v.revision, r.request_id, true, false,
        0, MD_HOST_ACCESS_CAPS, MD_FEATURE_SCREENSHOT, now, NULL) < 0);
    md_host_access_cancel(&a, pk, r.request_id);
    r = req(15, now + 30);
    r.issued_at = now;
    r.live_grants = true;
    r.features = MD_FEATURE_SCREENSHOT;
    uint32_t masks[] = {MD_CAP_VIDEO, MD_FEATURE_SCREENSHOT};
    MdNostrAclView policy = {.version=1, .loaded=true, .grant=fixture_grant,
        .policy=masks, .feature_grant=fixture_features};
    md_host_access_project(&policy, &a);
    MD_CHECK(md_host_access_auto_features(&a, pk, &r, MD_CAP_VIDEO, r.features, now) == MD_HOST_ADMISSION_RESERVED);
    MdHostRequest q;
    MD_CHECK(md_host_access_take(&a, now, &policy, &q) && q.features == r.features);
    MdSession s;
    md_session_init(&s);
    MD_CHECK(!md_session_accept(&s, "session-id", MD_CAP_VIDEO));
    s.features = q.features;
    MdSessionAccept acc;
    MD_CHECK(md_host_access_prepare(&a, r.request_id, &s, &acc, true) && acc.features == r.features);
    MD_CHECK(bind(&a, &s, r.request_id, &acc, true, s.stream_deadline_ms));
    masks[1] = 0;
    ++policy.version;
    md_host_access_project(&policy, &a);
    MdHostGrantUpdate update = md_host_access_grant_update(&a, r.request_id);
    MD_CHECK(update.grants.revision == 1 && update.grants.granted == MD_CAP_VIDEO && !update.grants.features);
    masks[1] = MD_FEATURE_SCREENSHOT;
    ++policy.version;
    md_host_access_project(&policy, &a);
    update = md_host_access_grant_update(&a, r.request_id);
    MD_CHECK(update.grants.revision == 1 && !update.grants.features);
    md_host_access_destroy(&a);
}

int main(void) {
    feature_projection();
    startup_and_replay();
    successors();
    live_grant_projections();
    projections();
    remembered_ledger(); principal_budget(); attended_ledger(); busy_budget(); stale_remember_claim();
    revoke_peer();
    clipboard_exact_caps();
    bounds_expiry(); decisions(); decision_race();
    char id[33];MD_CHECK(!md_session_cancel_from_json("{\"type\":\"session_cancel\",\"v\":1,\"request_id\":\"00000000000000000000000000000001\"}",id));
    MD_CHECK(md_session_cancel_from_json("{\"type\":\"session_cancel\",\"v\":1,\"request_id\":\"bad\"}",id)<0);
    puts("PASS: bounds, strict deadline, caps, stale/duplicate decisions, approve/deny races, remember failure/cancel/expiry, one session, kick");
    return md_test_report();
}
