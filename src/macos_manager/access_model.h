#import <Foundation/Foundation.h>
#include "management_ipc.h"

NSDictionary *MDParseHostFrame(NSData *data);
/* Merge validated frames from the same host generation. */
NSDictionary *MDMergeHostSnapshot(NSDictionary *current, NSDictionary *incoming);
NSArray<NSDictionary *> *MDLiveRequests(NSDictionary *snapshot, NSTimeInterval now);
NSString *MDRequestToken(NSDictionary *snapshot, NSDictionary *request);
NSSet<NSString *> *MDRequestNotices(NSDictionary *snapshot, NSTimeInterval now);
NSDictionary *MDRequestForToken(NSDictionary *snapshot, NSString *token, NSTimeInterval now);
BOOL MDRecognizesFeatures(NSDictionary *snapshot);
BOOL MDPolicyFeaturesEditable(NSDictionary *snapshot, NSDictionary *client);
uint32_t MDPolicyGrantableFeatures(NSDictionary *snapshot, NSDictionary *policy, NSDictionary *client);
uint32_t MDApprovalFeatures(NSDictionary *snapshot, NSDictionary *request);
NSString *MDAccessFeatureName(MdFeature feature);
NSDictionary *MDApprovalWithFeatures(NSDictionary *snapshot, NSDictionary *request, NSString *decision,
    uint32_t caps, uint32_t features, BOOL remember, NSTimeInterval now);
NSDictionary *MDPolicyWithFeatures(NSDictionary *snapshot, NSDictionary *policy, NSDictionary *client,
    uint32_t caps, uint32_t features, BOOL remove, NSString *sessionID);
uint32_t MDApprovalAllowed(NSDictionary *snapshot, NSDictionary *request);
uint32_t MDApprovalDefault(NSDictionary *snapshot, NSDictionary *request);
NSString *MDAccessCaps(uint32_t caps);
BOOL MDPolicyCaps(NSString *text, uint32_t *out);
NSDictionary *MDApprovalCommand(NSDictionary *snapshot, NSDictionary *request, NSString *decision,
                                uint32_t caps, BOOL remember, NSTimeInterval now);
NSDictionary *MDPolicyCommand(NSDictionary *snapshot, NSDictionary *policy, NSDictionary *client,
                              uint32_t caps, BOOL remove, NSString *sessionID);
NSDictionary *MDPublicAnnouncementCommand(NSDictionary *snapshot, BOOL enabled);
NSDictionary *MDPrivatePresenceCommand(NSDictionary *snapshot, BOOL enabled);
NSDictionary *MDKickCommand(NSDictionary *snapshot, NSDictionary *session);

typedef void (^MDHostUpdate)(NSString *status, NSDictionary *snapshot, NSDictionary *policy,
                             NSDictionary *permissions, BOOL busy);
@interface MDHostLink : NSObject
- (instancetype)initWithUpdate:(MDHostUpdate)update;
- (void)connect:(NSString *)path;
- (void)command:(NSDictionary *)command;
- (void)command:(NSDictionary *)command policyVersion:(NSNumber *)expected;
/* Completion runs on the main queue. A non-nil message means the edit
 * was refused or its outcome could not be confirmed. */
- (void)command:(NSDictionary *)command policyVersion:(NSNumber *)expected
     completion:(void (^)(NSString *error))completion;
- (void)close:(dispatch_block_t)drained;
@end
