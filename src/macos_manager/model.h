#import <Foundation/Foundation.h>

/* Offline bootstrap preview and links; no permission or keychain calls. */
typedef NS_ENUM(NSInteger, MDPermissionKind) { MDScreenRecording, MDAccessibility };
/* The Privacy_ScreenCapture and Privacy_Accessibility anchors still open the
 * right list on macOS 27 (md-bvuw). */
NSURL *MDPermissionSettingsURL(MDPermissionKind kind);
/* The list's name under Privacy & Security on that macOS version: macOS 27
 * calls the Accessibility list "Device Control and Data Access", and macOS 15
 * renamed Screen Recording "Screen & System Audio Recording". */
NSString *MDPermissionPaneName(MDPermissionKind kind, NSOperatingSystemVersion version);
/* How to find the host there. The host launched from the app bundle is
 * listed as "Metadesk" (its prompts say "Metadesk Host"); a host run from a
 * shell is attributed to the app that runs the shell. */
NSString *MDPermissionSettingsHelp(MDPermissionKind kind, NSOperatingSystemVersion version);
NSString *MDRoutePreview(NSString *address, NSString *relay);
