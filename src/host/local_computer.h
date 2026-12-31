#ifndef MD_LOCAL_COMPUTER_H
#define MD_LOCAL_COMPUTER_H

#include "input.h"
#include "mcp_context.h"
#include "mcp_computer_schema.h"

#define LOCAL_COMPUTER_APPS_MAX 32
/* Keep worst-case confirmation + 5 s hold + 2.4 s capture below the
 * existing contextual one-shot limit (13 s). */
#define LOCAL_COMPUTER_CONFIRM_MS 5000

typedef struct LocalComputer LocalComputer;
typedef struct LocalComputerPlatform LocalComputerPlatform;
typedef enum { LOCAL_DRIVING, LOCAL_PAUSED, LOCAL_CONFIRMING, LOCAL_STOPPED } LocalComputerState;

typedef struct {
    size_t count;
    const char *apps[LOCAL_COMPUTER_APPS_MAX];
} LocalComputerApps;

typedef struct {
    int64_t pid;
    char app[256];
} LocalComputerApp;

typedef struct {
    bool (*consent)(void *);
    bool (*ready)(void *); /* indicator, input monitor, and permissions are live */
    /* Pointer coordinates are global output points; NaN/NaN asks for
     * the current cursor (native scroll has no position parameter). */
    bool (*inspect)(void *, bool pointer, double x, double y, LocalComputerApp *);
    /* Queue a local-only status update; never block or call back. */
    void (*display)(void *, LocalComputerState, MdComputerAction, const char *target, uint64_t ticket);
} LocalComputerCallbacks;

bool local_computer_app_id_valid(const char *);
bool local_computer_profile_valid(bool stdio, bool http, bool stream, bool computer, bool capture,
                                  bool no_input, bool conflicting_options);
LocalComputer *local_computer_create(const LocalComputerApps *, const LocalComputerCallbacks *, void *);
void local_computer_destroy(LocalComputer *);
LocalComputerState local_computer_state(LocalComputer *);
void local_computer_activity(LocalComputer *);
void local_computer_resume(LocalComputer *);
void local_computer_approve(LocalComputer *, uint64_t ticket);
void local_computer_stop(LocalComputer *);
void local_computer_cancel_confirmation(LocalComputer *);

/* Bind before transport starts and unbind after requests drain. on_loss
 * runs under the policy mutex: fence/wake only, no HAL or policy reentry. */
void local_computer_attach(LocalComputer *, MdInput *, void (*on_loss)(void *), void *);
void local_computer_detach(LocalComputer *);

/* Called with the native input lock held and the current bounds set.
 * The scoped permit pins both policy generation and the inspected process.
 * Pixel and hybrid input must enter here, never through a parallel HAL. */
MdMcpCode local_computer_begin(LocalComputer *, const MdMcpCaller *, const MdComputerArgs *,
                              const int *, const int *, size_t, bool (*valid)(void *), void *);
/* Final fence for both HAL and semantic dispatch. Semantic dispatch bypasses
 * the HAL vtable, so this also rechecks the confirmed app at its frame point. */
bool local_computer_can_submit(LocalComputer *, bool semantic, int frame_x, int frame_y);
void local_computer_end(LocalComputer *);

/* Platform setup and UI are main-thread only. run services the platform UI
 * while the supplied transport entry point runs on a worker. */
LocalComputerPlatform *local_computer_platform_open(const LocalComputerApps *, const char *output);
LocalComputer *local_computer_platform_policy(LocalComputerPlatform *);
int local_computer_platform_run(LocalComputerPlatform *, int (*run)(void *), void *);
void local_computer_platform_close(LocalComputerPlatform *);

#endif
