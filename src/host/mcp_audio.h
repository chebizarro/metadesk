#ifndef HOST_MCP_AUDIO_H
#define HOST_MCP_AUDIO_H

#include "host_services.h"
#include "mcp_server.h"

/* Register before transport dispatch. Visibility is separately projected by
 * the bridge's readiness provider; registration does not arm an audio source. */
int host_mcp_audio_register(MdMcpServer *, HostServices *);

#endif
