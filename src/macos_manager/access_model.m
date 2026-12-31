#import "access_model.h"
#include "md_time.h"
#include <errno.h>
#include <jansson.h>
#include <math.h>
#include <poll.h>
#include <sys/socket.h>
#include <stdatomic.h>
#include <unistd.h>

static BOOL Dict(id v) { return [v isKindOfClass:NSDictionary.class]; }
static BOOL Bool(id v) { return [v isKindOfClass:NSNumber.class] && CFGetTypeID((__bridge CFTypeRef)v) == CFBooleanGetTypeID(); }
static BOOL Uint(id v, double max) {
    if (![v isKindOfClass:NSNumber.class] || Bool(v)) return NO;
    double n = [v doubleValue]; return n >= 0 && n <= max && floor(n) == n;
}
static BOOL Str(id v, NSUInteger max) { return [v isKindOfClass:NSString.class] && [v length] <= max; }
static BOOL Hex(id v, NSUInteger n) {
    if (!Str(v, n) || [v length] != n) return NO;
    const char *p = [v UTF8String]; return p && strspn(p, "0123456789abcdef") == n;
}
static BOOL Request(id v) {
    if (!Dict(v)) return NO;
    NSDictionary *q = v;
    return Hex(q[@"peer"], 64) && Hex(q[@"request_id"], 32) && Uint(q[@"requested"], UINT32_MAX) &&
        Uint(q[@"granted"], UINT32_MAX) && (!q[@"features"] || Uint(q[@"features"], UINT32_MAX)) &&
        (!q[@"requested_features"] || Uint(q[@"requested_features"], UINT32_MAX)) && Uint(q[@"expires_at"], 9007199254740991.0) &&
        [@[@"pending", @"remembering", @"approved"] containsObject:q[@"state"] ?: NSNull.null];
}
NSDictionary *MDParseHostFrame(NSData *data) {
    if (!data.length || data.length > MD_MANAGEMENT_REPLY_MAX || memchr(data.bytes, 0, data.length)) return nil;
    json_t *strict = json_loadb(data.bytes, data.length, JSON_REJECT_DUPLICATES, NULL);
    BOOL valid = json_is_object(strict); json_decref(strict);
    if (!valid) return nil;
    id value = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
    if (!Dict(value)) return nil;
    NSDictionary *j = value;
    if (!Uint(j[@"v"], 1) || ![j[@"v"] isEqual:@1] || !Bool(j[@"ok"]) || !Hex(j[@"generation"], 32) ||
        !Uint(j[@"revision"], 9007199254740991.0) || (j[@"supported"] && !Uint(j[@"supported"], UINT32_MAX))) return nil;
    if (j[@"supported_features"] && !Uint(j[@"supported_features"], UINT32_MAX)) return nil;
    if (j[@"grantable_features"] && !Uint(j[@"grantable_features"], UINT32_MAX)) return nil;
    NSArray *requests = j[@"requests"];
    if (![requests isKindOfClass:NSArray.class] || requests.count > 16) return nil;
    NSMutableSet *ids = [NSMutableSet set];
    for (NSDictionary *request in requests) {
        if (!Request(request) || [ids containsObject:request[@"request_id"]]) return nil;
        [ids addObject:request[@"request_id"]];
    }
    /* The host publishes a reserved slot before it has a bound session ID. */
    id s = j[@"session"];
    if (s != NSNull.null && !(Request(s) && Bool(s[@"revoked"]) && Str(s[@"session_id"], 63))) return nil;
    if (j[@"clients"] || j[@"policy_version"] || j[@"policy_available"]) {
        if (![j[@"clients"] isKindOfClass:NSArray.class] || !Uint(j[@"policy_version"], 9007199254740991.0) || !Bool(j[@"policy_available"])) return nil;
        [ids removeAllObjects];
        for (NSDictionary *client in j[@"clients"]) {
            if (!Dict(client) || !Hex(client[@"peer"], 64) || [ids containsObject:client[@"peer"]] ||
                !Str(client[@"caps"], 63) || !Bool(client[@"review_required"]) ||
                (client[@"features"] && !Uint(client[@"features"], UINT32_MAX)) ||
                (client[@"feature_locked"] && !Bool(client[@"feature_locked"]))) return nil;
            [ids addObject:client[@"peer"]];
        }
    }
    if (j[@"locally_denied"] || j[@"local_deny_unreadable"]) {
        NSArray *denies = j[@"locally_denied"];
        if (![denies isKindOfClass:NSArray.class] || denies.count > 256 || !Bool(j[@"local_deny_unreadable"])) return nil;
        [ids removeAllObjects];
        for (NSDictionary *d in denies) {
            if (!Dict(d) || !Hex(d[@"peer"], 64) || !Bool(d[@"removal_unconfirmed"]) || [ids containsObject:d[@"peer"]]) return nil;
            [ids addObject:d[@"peer"]];
        }
    }
    if (j[@"host"]) {
        NSDictionary *h = j[@"host"];
        if (!Dict(h) || !Bool(h[@"managed"]) || !Uint(h[@"pid"], INT_MAX) || !Str(h[@"mode"], 32) || !Str(h[@"state"], 32)) return nil;
        if (h[@"private_presence_revision"] && (!Uint(h[@"private_presence_revision"], 9007199254740991.0) ||
            !Bool(h[@"private_presence_enabled"]))) return nil;
        if (h[@"discovery_revision"] && (!Uint(h[@"discovery_revision"], 9007199254740991.0) ||
            !Bool(h[@"public_announcement_enabled"]) ||
            ![@[@"off", @"off_unsaved", @"unavailable", @"published"] containsObject:h[@"public_announcement_status"] ?: NSNull.null])) return nil;
    }
    return j;
}

NSArray<NSDictionary *> *MDLiveRequests(NSDictionary *snapshot, NSTimeInterval now) {
    NSMutableArray *out = [NSMutableArray array];
    for (NSDictionary *q in snapshot[@"requests"]) if ([q[@"expires_at"] doubleValue] > now) [out addObject:q];
    return out;
}
NSString *MDRequestToken(NSDictionary *snapshot, NSDictionary *request) {
    if (!Hex(snapshot[@"generation"], 32) || !Hex(request[@"request_id"], 32)) return nil;
    return [NSString stringWithFormat:@"%@/%@", snapshot[@"generation"], request[@"request_id"]];
}
NSSet<NSString *> *MDRequestNotices(NSDictionary *s, NSTimeInterval now) {
    NSMutableSet *tokens=[NSMutableSet set];
    for (NSDictionary *r in MDLiveRequests(s,now)) if ([r[@"state"] isEqual:@"pending"]) {
        NSString *token=MDRequestToken(s,r);
        if (token) [tokens addObject:token];
    }
    return tokens;
}
NSDictionary *MDRequestForToken(NSDictionary *s, NSString *token, NSTimeInterval now) {
    for (NSDictionary *r in MDLiveRequests(s, now))
        if ([r[@"state"] isEqual:@"pending"] && [MDRequestToken(s, r) isEqual:token]) return r;
    return nil;
}
static NSArray<NSString *> *FeatureVocabulary(void) {
    const char *names[MD_FEATURE_COUNT];
    md_features_to_strings(MD_FEATURE_ALL, names, MD_FEATURE_COUNT);
    NSMutableArray *list = [NSMutableArray arrayWithCapacity:MD_FEATURE_COUNT];
    for (NSUInteger i=0; i<MD_FEATURE_COUNT; ++i) [list addObject:@(names[i])];
    return list;
}
BOOL MDRecognizesFeatures(NSDictionary *s) {
    return [FeatureVocabulary() isEqual:s[@"features_v1"]];
}
BOOL MDPolicyFeaturesEditable(NSDictionary *s, NSDictionary *c) {
    uint32_t bits = [c[@"features"] unsignedIntValue];
    return ![c[@"feature_locked"] boolValue] && (!bits || (MDRecognizesFeatures(s) && !(bits & ~MD_FEATURE_ALL)));
}
uint32_t MDPolicyGrantableFeatures(NSDictionary *s, NSDictionary *p, NSDictionary *c) {
    if (!MDRecognizesFeatures(s)) return 0;
    NSNumber *ceiling = p[@"grantable_features"] ?: s[@"supported_features"];
    return ([ceiling unsignedIntValue] | [c[@"features"] unsignedIntValue]) & MD_FEATURE_ALL;
}
uint32_t MDApprovalFeatures(NSDictionary *s, NSDictionary *r) {
    return MDRecognizesFeatures(s) ?
        [s[@"supported_features"] unsignedIntValue] & [r[@"requested_features"] unsignedIntValue] & MD_FEATURE_ALL : 0;
}
NSString *MDAccessFeatureName(MdFeature feature) {
    switch (feature) {
    case MD_FEATURE_SCREENSHOT: return @"Take screenshots";
    case MD_FEATURE_AUDIO_LIVE: return @"Listen to live audio";
    case MD_FEATURE_AUDIO_RECORD: return @"Record audio";
    case MD_FEATURE_FILES_READ: return @"Read exported files";
    case MD_FEATURE_FILES_WRITE: return @"Write files to drop folders";
    case MD_FEATURE_SHELL: return @"Open an interactive shell";
    }
    return @"Unknown feature";
}
uint32_t MDApprovalAllowed(NSDictionary *s, NSDictionary *r) {
    return [r[@"requested"] unsignedIntValue] & [s[@"supported"] unsignedIntValue] & MD_HOST_ACCESS_CAPS;
}
uint32_t MDApprovalDefault(NSDictionary *s, NSDictionary *r) { return MDApprovalAllowed(s, r) & MD_CAP_VIDEO; }
static const uint32_t Bits[] = {MD_CAP_VIDEO, MD_CAP_AGENT, MD_CAP_INPUT, MD_CAP_MONITOR, MD_CAP_CLIPBOARD};
NSString *MDAccessCaps(uint32_t caps) {
    NSArray *names = @[@"View screen", @"Read accessibility data", @"Control keyboard and pointer", @"Monitor selection", @"Clipboard"];
    NSMutableArray *text = [NSMutableArray array];
    for (NSUInteger i = 0; i < names.count; ++i) if (caps & Bits[i]) [text addObject:names[i]];
    if (caps & ~MD_HOST_ACCESS_CAPS) [text addObject:[NSString stringWithFormat:@"Unknown (0x%x)", caps & ~MD_HOST_ACCESS_CAPS]];
    return text.count ? [text componentsJoinedByString:@", "] : @"None";
}
BOOL MDPolicyCaps(NSString *text, uint32_t *out) {
    if ([text isEqual:@"none"]) { *out = 0; return YES; }
    NSArray *canonical = @[@"video", @"agent", @"input", @"monitor", @"clipboard"];
    NSUInteger next = 0; uint32_t bits = 0;
    for (NSString *token in [text componentsSeparatedByString:@","]) {
        NSUInteger index = [canonical indexOfObject:token];
        if (index == NSNotFound || index < next) return NO;
        bits |= Bits[index]; next = index + 1;
    }
    if (!bits) return NO;
    *out = bits; return YES;
}
static NSMutableDictionary *Mutation(NSDictionary *s, NSString *method) {
    if (![s[@"ok"] boolValue] || !s[@"generation"] || !s[@"revision"]) return nil;
    return [@{@"v":@1, @"method":method, @"generation":s[@"generation"], @"revision":s[@"revision"]} mutableCopy];
}
NSDictionary *MDApprovalCommand(NSDictionary *s, NSDictionary *r, NSString *d, uint32_t caps, BOOL remember, NSTimeInterval now) {
    return MDApprovalWithFeatures(s,r,d,caps,0,remember,now);
}
NSDictionary *MDApprovalWithFeatures(NSDictionary *s, NSDictionary *r, NSString *d,
    uint32_t caps, uint32_t features, BOOL remember, NSTimeInterval now) {
    if (!r || ![MDRequestForToken(s, MDRequestToken(s, r), now) isEqual:r]) return nil;
    BOOL approve = [d isEqual:@"approve"];
    if ((!approve && ![d isEqual:@"deny"]) || (approve && (!caps || (caps & ~MDApprovalAllowed(s, r))))) return nil;
    NSMutableDictionary *j = Mutation(s, @"requests.decide");
    j[@"decision"] = d; j[@"request_id"] = r[@"request_id"];
    if (features && (!approve || (features & ~MDApprovalFeatures(s,r)))) return nil;
    if (approve) {
        j[@"caps"] = @(caps); j[@"remember"] = @(remember);
        if (MDRecognizesFeatures(s)) { j[@"features_v1"] = FeatureVocabulary(); j[@"features"] = @(features); }
    }
    return j;
}
NSDictionary *MDPolicyCommand(NSDictionary *s, NSDictionary *p, NSDictionary *c, uint32_t caps, BOOL remove, NSString *sessionID) {
    return MDPolicyWithFeatures(s,p,c,caps,0,remove,sessionID);
}
NSDictionary *MDPolicyWithFeatures(NSDictionary *s, NSDictionary *p, NSDictionary *c,
    uint32_t caps, uint32_t features, BOOL remove, NSString *sessionID) {
    if (!MDPolicyFeaturesEditable(s,c) || (features & ~MD_FEATURE_ALL) ||
        (features && (remove || (features & ~MDPolicyGrantableFeatures(s,p,c))))) return nil;
    if (!c || ![p[@"policy_available"] boolValue] || ![p[@"generation"] isEqual:s[@"generation"]] ||
        [s[@"local_deny_unreadable"] boolValue] || (caps & ~MD_HOST_ACCESS_CAPS)) return nil;
    BOOL denied = [s[@"locally_denied"] containsObject:c];
    uint32_t old;
    if (denied ? (remove || !(caps || features)) : (![p[@"clients"] containsObject:c] ||
        (!remove && ([c[@"review_required"] boolValue] || !MDPolicyCaps(c[@"caps"], &old))))) return nil;
    NSDictionary *session = Dict(s[@"session"]) ? s[@"session"] : nil;
    if (sessionID && (!sessionID.length || !remove || ![session[@"session_id"] isEqual:sessionID] || ![session[@"peer"] isEqual:c[@"peer"]])) return nil;
    NSMutableDictionary *j = Mutation(s, remove ? @"access.remove" : @"access.set");
    j[@"peer"] = c[@"peer"]; j[@"policy_version"] = p[@"policy_version"];
    if (MDRecognizesFeatures(s)) j[@"features_v1"] = FeatureVocabulary();
    if (!remove) {
        j[@"caps"] = @(caps);
        if (MDRecognizesFeatures(s)) j[@"features"] = @(features);
    }
    return j;
}
NSDictionary *MDPublicAnnouncementCommand(NSDictionary *s, BOOL enabled) {
    NSDictionary *h = s[@"host"];
    if (!Dict(h) || !Uint(h[@"discovery_revision"], 9007199254740991.0) ||
        ![h[@"discovery_revision"] unsignedLongLongValue]) return nil;
    NSMutableDictionary *j = Mutation(s, @"host.set_discovery");
    [j removeObjectForKey:@"revision"];
    j[@"discovery_revision"] = h[@"discovery_revision"];
    j[@"public_announcement_enabled"] = @(enabled);
    return j;
}
NSDictionary *MDPrivatePresenceCommand(NSDictionary *s, BOOL enabled) {
    NSDictionary *h = s[@"host"];
    if (!Dict(h) || !Uint(h[@"private_presence_revision"], 9007199254740991.0) ||
        ![h[@"private_presence_revision"] unsignedLongLongValue]) return nil;
    NSMutableDictionary *j = Mutation(s, @"host.set_discovery");
    [j removeObjectForKey:@"revision"];
    j[@"discovery_revision"] = h[@"private_presence_revision"];
    j[@"private_presence_enabled"] = @(enabled);
    return j;
}
NSDictionary *MDKickCommand(NSDictionary *s, NSDictionary *session) {
    if (!Dict(session) || ![s[@"session"] isEqual:session] || [session[@"revoked"] boolValue] ||
        ![session[@"session_id"] length]) return nil;
    NSMutableDictionary *j = Mutation(s, @"session.kick"); j[@"session_id"] = session[@"session_id"]; return j;
}

static NSDictionary *Call(NSString *path, NSDictionary *command) {
    NSData *request = [NSJSONSerialization dataWithJSONObject:command options:0 error:NULL];
    NSMutableData *wire = [request mutableCopy]; [wire appendBytes:"" length:1];
    cJSON *j = wire ? cJSON_Parse(wire.bytes) : NULL;
    cJSON *reply = j ? md_management_call(path.fileSystemRepresentation, j) : NULL;
    cJSON_Delete(j);
    char *text = reply ? cJSON_PrintUnformatted(reply) : NULL;
    cJSON_Delete(reply);
    NSDictionary *result = text ? MDParseHostFrame([NSData dataWithBytes:text length:strlen(text)]) : nil;
    cJSON_free(text); return result;
}
static NSDictionary *Query(NSString *method) { return @{@"v":@1, @"method":method}; }
static uint64_t Rev(NSDictionary *j) { return [j[@"revision"] unsignedLongLongValue]; }
static NSString *Failure(NSString *error) {
    if ([error isEqual:@"conflict"]) return @"Host or policy changed. Review current state before trying again.";
    if ([error isEqual:@"not_found"]) return @"That feature operation is no longer active.";
    if ([error isEqual:@"feature_vocabulary_required"]) return @"This feature grant is read-only with this manager.";
    if ([error isEqual:@"cancelled_or_expired_after_publish"]) return @"Request cancelled or expired after publication. Refresh private policy; the remembered grant may already be durable.";
    if ([error isEqual:@"removed_here_unconfirmed"]) return @"Removed here; removal not confirmed on relays.";
    if ([error isEqual:@"removed_here_not_durable"]) return @"Removed here for now; the host couldn’t confirm it will stay removed after restart.";
    if ([error isEqual:@"local_reallow_write_failed"]) return @"The client is still blocked here. The host couldn’t save the change.";
    if ([error isEqual:@"local_deny_limit"]) return @"The local removal list is full. No new removal was made.";
    if ([error isEqual:@"local_deny_unreadable"]) return @"Remembered clients are blocked until the host’s local access settings are repaired.";
    if ([error isEqual:@"publish_failed"]) return @"Publication was not confirmed. Refresh policy before retrying; a relay may already have the edit.";
    if ([error isEqual:@"feature_not_enabled"]) return @"The host’s capability policy doesn’t allow a selected feature.";
    if ([error isEqual:@"access_busy"]) return @"The host is applying another access edit. Review access before trying again.";
    if ([error isEqual:@"policy_unavailable"]) return @"Private policy is unavailable.";
    if ([error isEqual:@"deny_delivery_failed"]) return @"Request was closed, but delivery of the refusal was not confirmed.";
    return @"The host did not complete the operation. Review current state before trying again.";
}

NSDictionary *MDMergeHostSnapshot(NSDictionary *snapshot, NSDictionary *j) {
    if (!j || (snapshot && ![j[@"generation"] isEqual:snapshot[@"generation"]])) return nil;
    BOOL newAccess = !snapshot || Rev(j) >= Rev(snapshot);
    NSDictionary *incoming = j[@"host"], *current = snapshot[@"host"];
    unsigned long long revision = [incoming[@"discovery_revision"] unsignedLongLongValue];
    unsigned long long previous = [current[@"discovery_revision"] unsignedLongLongValue];
    NSMutableDictionary *s = [(newAccess ? j : snapshot) mutableCopy];
    if ((newAccess && previous > revision) || (!newAccess && revision > previous)) {
        NSMutableDictionary *host = [s[@"host"] mutableCopy];
        NSDictionary *newest = newAccess ? current : incoming;
        for (NSString *key in @[@"discovery_revision", @"public_announcement_enabled", @"public_announcement_status"])
            host[key] = newest[key];
        if (host) s[@"host"] = host;
    }
    unsigned long long presence = [incoming[@"private_presence_revision"] unsignedLongLongValue];
    unsigned long long oldPresence = [current[@"private_presence_revision"] unsignedLongLongValue];
    if ((newAccess && oldPresence > presence) || (!newAccess && presence > oldPresence)) {
        NSMutableDictionary *host = [s[@"host"] mutableCopy];
        NSDictionary *newest = newAccess ? current : incoming;
        host[@"private_presence_revision"] = newest[@"private_presence_revision"];
        host[@"private_presence_enabled"] = newest[@"private_presence_enabled"];
        host[@"private_presence_off_unsaved"] = newest[@"private_presence_off_unsaved"];
        if (host) s[@"host"] = host;
    }
    /* access.* replies carry admission state, not local feature activity.
     * Only management frames can replace (or clear) that projection. */
    if (newAccess && j[@"clients"]) s[@"feature_status"] = snapshot[@"feature_status"];
    /* Command success is not the availability of the snapshot it carries. */
    s[@"ok"] = @YES;
    return s;
}

@implementation MDHostLink {
    dispatch_queue_t _queue;
    dispatch_group_t _drain;
    dispatch_source_t _source, _initial;
    void (^_update)(NSString *, NSDictionary *, NSDictionary *, NSDictionary *, BOOL);
    int _fd;
    BOOL _closed, _busy;
    atomic_uint_fast64_t _requestedEpoch;
    uint64_t _activeEpoch;
    NSString *_path, *_status, *_reconnectGeneration;
    BOOL _reconnectUsed;
    NSDictionary *_snapshot, *_policy, *_permissions;
    NSMutableData *_line;
}
- (instancetype)initWithUpdate:(void (^)(NSString *, NSDictionary *, NSDictionary *, NSDictionary *, BOOL))update {
    if ((self = [super init])) {
        _queue = dispatch_queue_create("metadesk.manager.host-ipc", DISPATCH_QUEUE_SERIAL);
        _drain = dispatch_group_create(); _fd = -1; _line = [NSMutableData data]; _update = [update copy];
        atomic_init(&_requestedEpoch,0);
    }
    return self;
}
- (void)emit {
    NSString *status = _status; NSDictionary *s = _snapshot, *p = _policy, *perms = _permissions; BOOL busy = _busy;
    void (^update)(NSString *, NSDictionary *, NSDictionary *, NSDictionary *, BOOL) = _update;
    uint64_t epoch=_activeEpoch;
    if (!_closed && update) dispatch_async(dispatch_get_main_queue(), ^{
        if (epoch == atomic_load(&self->_requestedEpoch)) update(status, s, p, perms, busy);
    });
}
- (void)stop {
    if (_initial) { dispatch_source_cancel(_initial); _initial = nil; }
    if (_source) { dispatch_source_cancel(_source); _source = nil; }
    else if (_fd >= 0) close(_fd);
    _fd = -1; _snapshot = nil; _policy = nil; _permissions = nil; _busy = NO; _line.length = 0;
}
- (void)fail:(NSString *)message { [self stop]; _status = message; [self emit]; }
- (BOOL)apply:(NSDictionary *)j {
    NSDictionary *merged = MDMergeHostSnapshot(_snapshot,j);
    if (!merged) {
        [self fail:@"Host reply invalid or host restarted. Reconnect before making decisions."]; return NO;
    }
    _snapshot = merged;
    return YES;
}
- (void)fetchPolicy {
    NSDictionary *p = Call(_path, Query(@"access.list"));
    if (p && ![p[@"generation"] isEqual:_snapshot[@"generation"]]) {
        [self fail:@"Host restarted. Reconnect before making decisions."]; return;
    }
    if (p && Rev(p) >= Rev(_snapshot) && ![self apply:p]) return;
    _policy = p[@"clients"] && [p[@"ok"] boolValue] ? p : nil;
}
- (BOOL)accept:(NSDictionary *)j {
    if (!j) { [self fail:@"The host sent an invalid management snapshot."]; return NO; }
    if (![j[@"ok"] boolValue]) { [self fail:@"The host refused the management subscription."]; return NO; }
    if (_reconnectGeneration && ![j[@"generation"] isEqual:_reconnectGeneration]) {
        [self fail:@"Host generation changed. Reconnect to review the new host."]; return NO;
    }
    _reconnectGeneration = nil;
    BOOL first = !_snapshot;
    if (!first && ![j[@"generation"] isEqual:_snapshot[@"generation"]]) {
        [self fail:@"Host generation changed. Reconnect to review the new host."]; return NO;
    }
    if (!first && Rev(j) > Rev(_snapshot) + 1) {
        _busy = YES; _policy = nil; _status = @"Reconciling a host revision gap…"; [self emit];
        NSDictionary *fresh = Call(_path, Query(@"management.snapshot"));
        if (![fresh[@"ok"] boolValue] || ![fresh[@"generation"] isEqual:j[@"generation"]] || Rev(fresh) < Rev(j)) {
            [self fail:@"Could not reconcile host revisions. Reconnect before making decisions."]; return NO;
        }
        j = fresh;
    }
    if (![self apply:j]) return NO;
    if (_initial) { dispatch_source_cancel(_initial); _initial = nil; }
    if (first || _busy) [self fetchPolicy];
    if (_fd < 0) return NO;
    _busy = NO;
    if (![_status hasPrefix:@"Removed here"] && ![_status hasPrefix:@"The client is still blocked here"])
        _status = @"Connected to the local host";
    return YES;
}
- (void)readReady {
    BOOL changed = NO;
    for (unsigned turn = 0; turn < 8 && _fd >= 0; ++turn) {
        char buffer[1024]; ssize_t n = recv(_fd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n <= 0) {
            if (_snapshot && !_reconnectUsed && _activeEpoch == atomic_load(&_requestedEpoch)) {
                /* One fresh subscription, never a replay of a command. */
                _reconnectGeneration = _snapshot[@"generation"];
                _reconnectUsed = YES;
                [self stop];
                _busy = YES;
                _status = @"Host connection closed. Reconnecting to the same host…";
                [self emit];
                [self startSubscription];
            } else {
                [self fail:n == 0 ? @"The host closed the management connection." :
                    @"Could not read the host management connection."];
            }
            return;
        }
        for (ssize_t i = 0; i < n; ++i) {
            char c = buffer[i];
            if (!c || (c != '\n' && _line.length >= MD_MANAGEMENT_REPLY_MAX)) { [self fail:@"Invalid or oversized host management frame."]; return; }
            if (c != '\n') { [_line appendBytes:&c length:1]; continue; }
            NSDictionary *j = MDParseHostFrame(_line); _line.length = 0;
            if (![self accept:j]) return;
            changed = YES;
        }
    }
    if (changed) [self emit];
}
- (void)startSubscription {
    int fd = _path.isAbsolutePath ? md_management_connect(_path.fileSystemRepresentation) : -1;
    if (fd < 0) { [self fail:@"Host unreachable or socket not trusted. Agent process state is unknown."]; return; }
    _fd = fd;
    static const char request[] = "{\"v\":1,\"method\":\"management.subscribe\"}\n";
    int noPipe = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noPipe, sizeof(noPipe))) {
        [self fail:@"Could not prepare the verified host socket."]; return;
    }
    uint64_t deadline = md_now_ms() + 5000;
    size_t sent = 0;
    while (sent < sizeof(request)-1) {
        ssize_t n = send(fd, request + sent, sizeof(request)-1-sent, MSG_DONTWAIT);
        if (n > 0) { sent += (size_t)n; continue; }
        uint64_t now = md_now_ms();
        struct pollfd p = {.fd=fd,.events=POLLOUT};
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) &&
            now < deadline && poll(&p, 1, (int)(deadline-now)) > 0) continue;
        [self fail:@"Could not subscribe to the host."]; return;
    }
    _source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, _queue);
    if (!_source) { [self fail:@"Could not watch the verified host socket."]; return; }
    dispatch_group_t drain = _drain;
    dispatch_group_enter(drain);
    dispatch_source_set_cancel_handler(_source, ^{ close(fd); dispatch_group_leave(drain); });
    dispatch_source_set_event_handler(_source, ^{ @autoreleasepool { if (_fd == fd) [self readReady]; } });
    dispatch_activate(_source);
    _initial = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _queue);
    dispatch_source_set_timer(_initial, dispatch_time(DISPATCH_TIME_NOW, 5000000000LL), DISPATCH_TIME_FOREVER, 0);
    dispatch_source_set_event_handler(_initial, ^{ if (!_snapshot) [self fail:@"The host did not supply an initial subscription snapshot."]; });
    dispatch_activate(_initial);
}
- (void)connect:(NSString *)path {
    uint64_t epoch=atomic_fetch_add(&_requestedEpoch,1)+1;
    dispatch_async(_queue, ^{ @autoreleasepool {
        if (self->_closed || epoch != atomic_load(&self->_requestedEpoch)) return;
        [self stop]; self->_path = path; self->_activeEpoch=epoch;
        self->_status = @"Connecting to the local host…"; [self emit];
        self->_reconnectGeneration = nil; self->_reconnectUsed = NO;
        [self startSubscription];
    } });
}
- (void)command:(NSDictionary *)command { [self command:command policyVersion:nil]; }
- (void)command:(NSDictionary *)command policyVersion:(NSNumber *)expected {
    [self command:command policyVersion:expected completion:nil];
}
- (void)command:(NSDictionary *)command policyVersion:(NSNumber *)expected
     completion:(void (^)(NSString *))completion {
    void (^finish)(NSString *) = ^(NSString *error) {
        if (completion) dispatch_async(dispatch_get_main_queue(), ^{ completion(error); });
    };
    dispatch_async(_queue, ^{ @autoreleasepool {
        if (!command || self->_closed || !self->_snapshot || self->_busy ||
            self->_activeEpoch != atomic_load(&self->_requestedEpoch)) {
            finish(@"The host connection or access state changed. Review access before trying again.");
            return;
        }
        NSString *method = command[@"method"];
        BOOL list = [method isEqual:@"access.list"], permissions = [method isEqual:@"host.permissions"];
        BOOL discovery = [method isEqual:@"host.set_discovery"];
        BOOL stop = [method isEqual:@"feature.stop"];
        BOOL valid = list || permissions || ([command[@"generation"] isEqual:self->_snapshot[@"generation"]] &&
            (stop || discovery || Rev(command) == Rev(self->_snapshot)));
        if (valid && [method isEqual:@"requests.decide"]) {
            NSString *token = [NSString stringWithFormat:@"%@/%@", command[@"generation"], command[@"request_id"]];
            NSTimeInterval now = NSDate.date.timeIntervalSince1970;
            NSDictionary *request = MDRequestForToken(self->_snapshot, token, now);
            valid = [command isEqual:MDApprovalWithFeatures(self->_snapshot, request, command[@"decision"], [command[@"caps"] unsignedIntValue],
                [command[@"features"] unsignedIntValue], [command[@"remember"] boolValue], now)] &&
                (![command[@"remember"] boolValue] || ([self->_policy[@"policy_available"] boolValue] &&
                    [expected isEqual:self->_policy[@"policy_version"]]));
        }
        if (valid && [method hasPrefix:@"access."] && !list) {
            NSDictionary *client = nil;
            for (NSDictionary *c in self->_snapshot[@"locally_denied"]) if ([c[@"peer"] isEqual:command[@"peer"]]) { client=c; break; }
            if (!client) for (NSDictionary *c in self->_policy[@"clients"]) if ([c[@"peer"] isEqual:command[@"peer"]]) { client=c; break; }
            valid = [command isEqual:MDPolicyWithFeatures(self->_snapshot,self->_policy,client,[command[@"caps"] unsignedIntValue],
                [command[@"features"] unsignedIntValue],
                [method isEqual:@"access.remove"],nil)];
        }
        if (valid && [method isEqual:@"session.kick"]) valid = [command isEqual:MDKickCommand(self->_snapshot,self->_snapshot[@"session"])];
        if (valid && discovery) {
            if (command[@"private_presence_enabled"])
                valid = Bool(command[@"private_presence_enabled"]) &&
                    [command isEqual:MDPrivatePresenceCommand(self->_snapshot,[command[@"private_presence_enabled"] boolValue])];
            else valid = Bool(command[@"public_announcement_enabled"]) &&
                [command isEqual:MDPublicAnnouncementCommand(self->_snapshot,[command[@"public_announcement_enabled"] boolValue])];
        }
        if (![@[@"access.list",@"access.set",@"access.remove",@"host.permissions",@"requests.decide",@"session.kick",@"host.set_discovery",@"feature.stop"] containsObject:method ?: NSNull.null]) valid=NO;
        if (!valid) { self->_status = Failure(@"conflict"); [self emit]; finish(self->_status); return; }
        self->_busy = YES; [self emit];
        if (list) {
            [self fetchPolicy]; self->_busy = NO; if (self->_fd >= 0) { self->_status = self->_policy ? @"Private policy refreshed" : @"Private policy unavailable"; [self emit]; }
            finish(self->_policy ? nil : self->_status); return;
        }
        NSDictionary *reply = Call(self->_path, command);
        self->_busy = NO;
        if (permissions) {
            if (reply && ![reply[@"generation"] isEqual:self->_snapshot[@"generation"]]) {
                [self fail:@"Host restarted. Reconnect before reviewing permissions."]; finish(self->_status); return;
            }
            NSDictionary *p = Dict(reply[@"permissions"]) ? reply[@"permissions"] : nil;
            self->_permissions = [reply[@"ok"] boolValue] && Bool(p[@"screen_recording"]) && Bool(p[@"accessibility"]) ? p : nil;
            [self emit]; finish(self->_permissions ? nil : @"Host permissions unavailable."); return;
        }
        if (!reply) { [self fail:@"Host reply unavailable. An edit may already be durable; reconnect and review before retrying."]; finish(self->_status); return; }
        if (![self apply:reply]) { finish(self->_status); return; }
        NSString *outcome = [reply[@"ok"] boolValue] ? @"Host acknowledged the operation" : Failure(reply[@"error"]);
        if (!stop) {
            self->_policy = nil;
            [self fetchPolicy];
        }
        if (self->_fd >= 0) { self->_status = outcome; [self emit]; }
        finish([reply[@"ok"] boolValue] ? nil : outcome);
    } });
}
- (void)close:(dispatch_block_t)drained {
    atomic_fetch_add(&_requestedEpoch,1);
    dispatch_async(_queue, ^{
        self->_closed = YES; [self stop];
        if (drained) dispatch_group_notify(self->_drain, dispatch_get_main_queue(), drained);
    });
}
@end