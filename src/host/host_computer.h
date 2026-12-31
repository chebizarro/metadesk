#ifndef HOST_COMPUTER_H
#define HOST_COMPUTER_H

#include "input.h"
#include "screenshot_service.h"

typedef struct HostComputer HostComputer;
typedef struct LocalComputer LocalComputer;

/* Borrowed capture and input outlive the service. native_mu is shared with
 * viewer input/bounds updates, or NULL for standalone MCP input. */
HostComputer *host_computer_create(HostScreenshotService *, HostCaptureOwner *,
    MdInput *, pthread_mutex_t *native_mu);
/* Optional local guard, installed before dispatch. The policy outlives the service. */
void host_computer_set_local(HostComputer *, LocalComputer *);
void host_computer_destroy(HostComputer *);
MdMcpOutcome host_computer_call(HostComputer *, const MdMcpCaller *, const MdComputerArgs *,
    struct MdA11ySnapshot *snapshot);
void host_computer_revoke(HostComputer *, const MdMcpCaller *, MdMcpLiveFeatures, void *);
/* Viewer input path, with the same native lock already held. */
void host_computer_yield_input(HostComputer *);

#endif
