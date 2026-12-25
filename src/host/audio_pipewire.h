#ifndef AUDIO_PIPEWIRE_H
#define AUDIO_PIPEWIRE_H

#include "host_services.h"

/* Startup only. "default" resolves once; other values are PipeWire node names. */
bool host_audio_pipewire_start(HostServices *);

#endif
