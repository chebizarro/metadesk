#ifndef MD_MACOS_PERMISSIONS_H
#define MD_MACOS_PERMISSIONS_H

#include <stdbool.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <ApplicationServices/ApplicationServices.h>

/* These report only the calling process's authorization. Never substitute
 * permission requests, capture enumeration, or test events for these probes. */
static inline bool md_macos_screen_recording_allowed(void) {
    return CGPreflightScreenCaptureAccess();
}

static inline bool md_macos_accessibility_allowed(void) {
    return AXIsProcessTrusted();
}

/* Major macOS version from the kernel, or 0 if unknown. */
static inline int md_macos_major_version(void) {
    char version[32];
    size_t len = sizeof(version);
    if (sysctlbyname("kern.osproductversion", version, &len, NULL, 0) != 0) return 0;
    version[sizeof(version) - 1] = '\0';
    return atoi(version);
}

/* macOS 27 lists Accessibility clients under Privacy & Security as
 * "Device Control and Data Access"; earlier releases call it Accessibility.
 * The _for variants take the major version so tests can pin both names. */
static inline const char *md_macos_accessibility_list_name_for(int major) {
    return major >= 27 ? "Device Control and Data Access" : "Accessibility";
}

static inline const char *md_macos_accessibility_pane_for(int major) {
    return major >= 27
        ? "System Settings > Privacy & Security > Device Control and Data Access"
        : "System Settings > Privacy & Security > Accessibility";
}

static inline const char *md_macos_accessibility_list_name(void) {
    return md_macos_accessibility_list_name_for(md_macos_major_version());
}

static inline const char *md_macos_accessibility_pane(void) {
    return md_macos_accessibility_pane_for(md_macos_major_version());
}

#endif
