#import "model.h"
#import "access_model.h"
#include "md_test.h"

#define KEY "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798"

static NSDictionary *HostFrame(NSDictionary *frame) {
    return MDParseHostFrame([NSJSONSerialization dataWithJSONObject:frame options:0 error:NULL]);
}

static void AccessFeatureFrames(void) {
    NSArray *vocabulary=@[@"screenshot",@"audio-live",@"audio-record",@"files-read",@"files-write",@"shell"];
    NSMutableArray *rows=[NSMutableArray array];
    for (NSString *name in vocabulary)
        [rows addObject:@{@"feature":name,@"armed":@YES,@"state":@"ready",@"operations":@[]}];
    NSDictionary *base=@{@"v":@1,@"ok":@YES,@"revision":@21,@"generation":@"abababababababababababababababab",
        @"session":NSNull.null,@"requests":@[],@"features_v1":vocabulary,@"supported_features":@(MD_FEATURE_ALL)};
    NSMutableDictionary *status=[base mutableCopy]; status[@"feature_status"]=rows;
    NSDictionary *client=@{@"peer":@KEY,@"caps":@"video,agent",@"features":@0,@"feature_locked":@NO,@"review_required":@NO};
    NSMutableDictionary *policy=[base mutableCopy];
    [policy addEntriesFromDictionary:@{@"clients":@[client],@"policy_available":@YES,@"policy_version":@7,
        @"grantable_features":@(MD_FEATURE_ALL & ~MD_FEATURE_SCREENSHOT)}];
    NSDictionary *snapshot=MDMergeHostSnapshot(HostFrame(status),HostFrame(policy));
    MD_CHECK([snapshot[@"feature_status"] isEqual:rows] && MDRecognizesFeatures(snapshot));
    uint32_t caps=MD_CAP_VIDEO | MD_CAP_AGENT, features=MD_FEATURE_ALL & ~MD_FEATURE_SCREENSHOT;
    NSDictionary *command=MDPolicyWithFeatures(snapshot,HostFrame(policy),client,caps,features,NO,nil);
    MD_CHECK([command[@"method"] isEqual:@"access.set"] && [command[@"policy_version"] isEqual:@7]);
    MD_CHECK([command[@"caps"] unsignedIntValue]==caps && [command[@"features"] unsignedIntValue]==features);
    MD_CHECK([command[@"features_v1"] isEqual:vocabulary]);
    MD_CHECK(!MDPolicyWithFeatures(snapshot,policy,client,caps,MD_FEATURE_ALL,NO,nil));

    policy[@"revision"]=@22; policy[@"ok"]=@NO;
    snapshot=MDMergeHostSnapshot(snapshot,HostFrame(policy));
    MD_CHECK([snapshot[@"feature_status"] isEqual:rows] && [snapshot[@"revision"] isEqual:@22] && [snapshot[@"ok"] boolValue]);
    status[@"revision"]=@20; status[@"feature_status"]=@[];
    MD_CHECK([MDMergeHostSnapshot(snapshot,HostFrame(status))[@"feature_status"] isEqual:rows]);
    status[@"revision"]=@22;
    MD_CHECK([MDMergeHostSnapshot(snapshot,HostFrame(status))[@"feature_status"] isEqual:@[]]);
    NSMutableDictionary *session = [@{@"peer":@KEY, @"request_id":@"abcdabcdabcdabcdabcdabcdabcdabcd",
        @"requested":@1, @"granted":@1, @"expires_at":@123, @"state":@"approved",
        @"revoked":@NO, @"session_id":@""} mutableCopy];
    status[@"session"] = session;
    NSDictionary *reserved = HostFrame(status);
    MD_CHECK(reserved && [reserved[@"session"][@"session_id"] isEqual:@""]);
    MD_CHECK(!MDKickCommand(reserved, reserved[@"session"]));
    MD_CHECK(!MDPolicyCommand(reserved, HostFrame(policy), client, 0, YES, @""));
    session[@"session_id"] = @"bound-session";
    NSDictionary *bound = HostFrame(status);
    MD_CHECK([MDKickCommand(bound, bound[@"session"])[@"session_id"] isEqual:@"bound-session"]);
    session[@"session_id"] = @1;
    MD_CHECK(!HostFrame(status));
    status[@"session"] = NSNull.null;
    status[@"generation"]=@"cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd";
    MD_CHECK(!MDMergeHostSnapshot(snapshot,HostFrame(status)));
}

int main(void) {
    @autoreleasepool {
        AccessFeatureFrames();
        MD_CHECK([MDPermissionSettingsURL(MDScreenRecording).absoluteString isEqualToString:
            @"x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension?Privacy_ScreenCapture"]);
        MD_CHECK([MDPermissionSettingsURL(MDAccessibility).absoluteString isEqualToString:
            @"x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension?Privacy_Accessibility"]);
        /* md-bvuw: the list names System Settings shows on each macOS. */
        NSOperatingSystemVersion v14={14,0,0}, v15={15,0,0}, v26={26,4,0}, v27={27,0,0};
        MD_CHECK([MDPermissionPaneName(MDAccessibility,v26) isEqual:@"Accessibility"]);
        MD_CHECK([MDPermissionPaneName(MDAccessibility,v27) isEqual:@"Device Control and Data Access"]);
        MD_CHECK([MDPermissionPaneName(MDScreenRecording,v14) isEqual:@"Screen Recording"]);
        MD_CHECK([MDPermissionPaneName(MDScreenRecording,v15) isEqual:@"Screen & System Audio Recording"]);
        MD_CHECK([MDPermissionPaneName(MDScreenRecording,v27) isEqual:@"Screen & System Audio Recording"]);
        NSString *help=MDPermissionSettingsHelp(MDAccessibility,v27);
        MD_CHECK([help containsString:@"Privacy & Security → Device Control and Data Access"] && [help containsString:@"listed as Metadesk"]);
        NSString *text=MDRoutePreview(@KEY,@"");
        MD_CHECK([text hasPrefix:@"npub1"] && [text containsString:@"79be 667e f9dc bbac"]);
        MD_CHECK([text containsString:@"No bootstrap relay selected"]);
        MD_CHECK([MDRoutePreview(@KEY,@"wss://EXAMPLE.COM/") containsString:@"wss://example.com"]);
        MD_CHECK([MDRoutePreview(@KEY,@"https://example.com") containsString:@"Invalid relay URL"]);
        MD_CHECK([MDRoutePreview(@"127.0.0.1",@"") containsString:@"not an identity"]);
        MD_CHECK([MDRoutePreview(@"name@example.com",@"") containsString:@"not part of this offline preview"]);
    }
    return md_test_report();
}
