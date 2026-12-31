#include "local_computer.h"
#include <stdio.h>

LocalComputerPlatform *local_computer_platform_open(const LocalComputerApps *apps, const char *output)
{
    (void)apps;
    (void)output;
#if defined(_WIN32)
    fprintf(stderr, "host[local]: Windows local safety is unavailable. UIPI also blocks input to elevated apps "
                    "from a standard host; use a non-elevated interactive desktop for qualification, not elevation.\n");
#elif defined(__linux__)
    fprintf(stderr, "host[local]: Linux local safety is unavailable. On Wayland the desktop must grant "
                    "ScreenCast and RemoteDesktop portal consent for the selected output; portal consent alone "
                    "does not provide global Stop, takeover monitoring, or app inspection. No raw-input fallback.\n");
#else
    fprintf(stderr, "host[local]: local desktop safety is unavailable on this platform\n");
#endif
    return NULL;
}

LocalComputer *local_computer_platform_policy(LocalComputerPlatform *p) { (void)p; return NULL; }
int local_computer_platform_run(LocalComputerPlatform *p, int (*run)(void *), void *data)
{
    (void)p;
    (void)run;
    (void)data;
    return -1;
}
void local_computer_platform_close(LocalComputerPlatform *p) { (void)p; }
