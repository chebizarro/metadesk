#include <windows.h>

#include "pty_launcher.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#define CHECK(e) do { if (!(e)) { \
    std::fprintf(stderr, "%s:%d: %s (Win32 %lu)\n", __FILE__, __LINE__, #e, GetLastError()); \
    std::exit(1); } } while (0)

struct HostPty {
    HostPtyLauncher ops{};
    void *backend = nullptr;
    HANDLE changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::mutex mu;
    HostPtyChild child{};
    unsigned events = 0;
    int result = -1;
};

extern "C" bool host_pty_register(HostPty *p, const HostPtyLauncher *ops, void *backend)
{
    p->ops = *ops;
    p->backend = backend;
    return true;
}

extern "C" void host_pty_notify(HostPty *p, uint64_t, HostPtyEvent event, HostPtyChild child,
                                 int code, int signal)
{
    std::lock_guard<std::mutex> lock(p->mu);
    CHECK(event != HOST_PTY_CLEANUP_FAILED && event != HOST_PTY_SPAWN_FAILED);
    if (event == HOST_PTY_SPAWNED) p->child = child;
    if (event == HOST_PTY_EXITED) { CHECK(!signal); p->result = code; }
    p->events |= 1u << event;
    SetEvent(p->changed);
}

static constexpr DWORD timeout = 10000;

static void wait_change(HostPty &p, ULONGLONG deadline)
{
    auto now = GetTickCount64();
    CHECK(now < deadline);
    CHECK(WaitForSingleObject(p.changed, static_cast<DWORD>(deadline - now)) == WAIT_OBJECT_0);
}

static void await(HostPty &p, HostPtyEvent event)
{
    auto deadline = GetTickCount64() + timeout;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(p.mu);
            if (p.events & (1u << event)) return;
        }
        wait_change(p, deadline);
    }
}

static void send(HostPty &p, const std::string &text)
{
    CHECK(p.ops.write(p.backend, p.child, reinterpret_cast<const uint8_t *>(text.data()),
                      text.size()) == static_cast<int>(text.size()));
}

static std::string drain(HostPty &p, const char *marker)
{
    std::string data;
    auto deadline = GetTickCount64() + timeout;
    while (!marker || data.find(marker) == std::string::npos) {
        uint8_t buf[1024];
        int n = p.ops.read(p.backend, p.child, buf, sizeof(buf));
        if (!n) { CHECK(!marker); break; }
        if (n == HOST_PTY_AGAIN) wait_change(p, deadline);
        else {
            CHECK(n > 0 && data.size() < 65536);
            data.append(reinterpret_cast<const char *>(buf), n);
        }
    }
    return data;
}

static std::string executable()
{
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
    CHECK(n && n < MAX_PATH);
    return std::string(path, n);
}

// Runs inside the real pseudoconsole, not in the test parent's console.
static int fixture()
{
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    CHECK(SetConsoleMode(in, ENABLE_WINDOW_INPUT | ENABLE_VIRTUAL_TERMINAL_INPUT));
    BOOL in_job;
    CHECK(IsProcessInJob(GetCurrentProcess(), nullptr, &in_job) && in_job);

    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    auto path = executable();
    auto command = "\"" + path + "\" grandchild";
    CHECK(CreateProcessA(path.c_str(), &command[0], nullptr, nullptr, FALSE, DETACHED_PROCESS,
                         nullptr, nullptr, &startup, &child));
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    std::printf("MD_GRANDCHILD=%lu;\n", child.dwProcessId);
    std::fflush(stdout);

    CONSOLE_SCREEN_BUFFER_INFO info;
    for (;;) {
        INPUT_RECORD input;
        DWORD n;
        CHECK(ReadConsoleInputW(in, &input, 1, &n));
        if (input.EventType != WINDOW_BUFFER_SIZE_EVENT) continue;
        CHECK(GetConsoleScreenBufferInfo(out, &info));
        if (info.srWindow.Right - info.srWindow.Left + 1 == 101 &&
            info.srWindow.Bottom - info.srWindow.Top + 1 == 37)
            break;
    }
    std::puts("MD_RESIZE_CONFIRMED");
    std::fflush(stdout);
    WaitForSingleObject(GetCurrentProcess(), INFINITE);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !std::strcmp(argv[1], "grandchild")) {
        WaitForSingleObject(GetCurrentProcess(), INFINITE);
        return 1;
    }
    if (argc == 2 && !std::strcmp(argv[1], "fixture")) return fixture();
    if (argc == 2 && !std::strcmp(argv[1], "--expect-disabled")) {
        DWORD session, size;
        HANDLE token;
        TOKEN_ELEVATION elevation{};
        CHECK(ProcessIdToSessionId(GetCurrentProcessId(), &session));
        CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
        CHECK(GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size));
        CloseHandle(token);
        CHECK(!session || elevation.TokenIsElevated);
        HostPty p;
        CHECK(p.changed && !host_pty_register_conpty(&p) && !p.backend && !p.events);
        CloseHandle(p.changed);
        std::printf("ConPTY registration denied: session=%lu elevated=%lu\n",
                    session, elevation.TokenIsElevated);
        return 0;
    }

    HostPty p;
    CHECK(p.changed && host_pty_register_conpty(&p));
    CHECK(p.ops.spawn(p.backend, &p, 1, 80, 24, nullptr, nullptr));
    await(p, HOST_PTY_SPAWNED);
    send(p, "set MD_VALUE=PTY_OK\rcmd /d /c echo MD_%MD_VALUE%\rexit /b 23\r");
    await(p, HOST_PTY_EXITED);
    await(p, HOST_PTY_CLEANED);
    CHECK(p.result == 23 && drain(p, nullptr).find("MD_PTY_OK\r\n") != std::string::npos);
    p.ops.release(p.backend, 1, p.child);

    {
        std::lock_guard<std::mutex> lock(p.mu);
        p.events = 0;
    }
    CHECK(p.ops.spawn(p.backend, &p, 2, 80, 24, nullptr, nullptr));
    await(p, HOST_PTY_SPAWNED);
    send(p, "\"" + executable() + "\" fixture\r");
    const char prefix[] = "MD_GRANDCHILD=";
    auto ready = drain(p, prefix);
    size_t start = ready.find(prefix) + sizeof(prefix) - 1;
    if (ready.find(';', start) == std::string::npos) ready += drain(p, ";");
    DWORD pid = std::strtoul(ready.c_str() + start, nullptr, 10);
    HANDLE grandchild = OpenProcess(SYNCHRONIZE, FALSE, pid);
    CHECK(grandchild && WaitForSingleObject(grandchild, 0) == WAIT_TIMEOUT);
    CHECK(p.ops.resize(p.backend, p.child, 101, 37));
    drain(p, "MD_RESIZE_CONFIRMED");

    p.ops.terminate_tree(p.backend, 2, false);
    p.ops.terminate_tree(p.backend, 2, true);
    await(p, HOST_PTY_EXITED);
    await(p, HOST_PTY_CLEANED);
    CHECK(WaitForSingleObject(grandchild, timeout) == WAIT_OBJECT_0);
    CloseHandle(grandchild);
    p.ops.release(p.backend, 2, p.child);

    p.ops.detach(p.backend);
    CloseHandle(p.changed);
    std::puts("ConPTY echo, exit code, resize and detached grandchild cleanup passed");
}
