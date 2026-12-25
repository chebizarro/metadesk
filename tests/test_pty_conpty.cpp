#include <windows.h>

#include "pty_launcher.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <mutex>
#include <string>
#include <thread>

#define CHECK(e) do { if (!(e)) { \
    std::fprintf(stderr, "%s:%d: %s (Win32 %lu)\n", __FILE__, __LINE__, #e, GetLastError()); \
    std::exit(1); } } while (0)

struct HostPty {
    HostPtyLauncher ops{};
    HostPtyLaunch launch{};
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

extern "C" HostPtyLaunch host_pty_launch(const HostPty *p) { return p->launch; }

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
    std::printf("MD_FIXTURE=%lu;\n", GetCurrentProcessId());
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

static DWORD field(const std::string &text, const char *prefix)
{
    size_t at = text.find(prefix);
    CHECK(at != std::string::npos && text.find(';', at) != std::string::npos);
    return std::strtoul(text.c_str() + at + std::strlen(prefix), nullptr, 10);
}

static std::string directory_of(const std::string &path)
{
    return path.substr(0, path.find_last_of('\\'));
}

static std::string policy_path(std::string path)
{
    for (auto &c : path) if (c == '\\') c = '/';
    return path;
}

// Started by host_loss() as a separate host process. Opens a terminal whose
// tree includes a DETACHED_PROCESS grandchild, reports the tree's PIDs on
// stdout, then waits to be killed without any orderly release or detach.
static int loss_host()
{
    HostPty p;
    CHECK(p.changed && host_pty_register_conpty(&p));
    CHECK(p.ops.spawn(p.backend, &p, 1, 80, 24));
    await(p, HOST_PTY_SPAWNED);
    send(p, "\"" + executable() + "\" fixture\r");
    auto ready = drain(p, "MD_GRANDCHILD=");
    size_t start = ready.find("MD_GRANDCHILD=");
    if (ready.find(';', start) == std::string::npos) ready += drain(p, ";");
    std::printf("MD_LOSS %lu %lu\n", field(ready, "MD_FIXTURE="), field(ready, "MD_GRANDCHILD="));
    std::fflush(stdout);
    WaitForSingleObject(GetCurrentProcess(), INFINITE);
    return 1;
}

// Host loss: killing the host process closes its last Job handle, and the
// kill-on-close Job must take the whole terminal tree with it.
static void host_loss()
{
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE reader, writer;
    CHECK(CreatePipe(&reader, &writer, &inherit, 0));
    CHECK(SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0));
    STARTUPINFOEXA startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdOutput = writer;
    startup.StartupInfo.hStdError = writer;
    // Inherit only the report pipe.
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::string storage(size, '\0');
    auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(&storage[0]);
    CHECK(InitializeProcThreadAttributeList(list, 1, 0, &size));
    CHECK(UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &writer,
                                    sizeof(writer), nullptr, nullptr));
    startup.lpAttributeList = list;
    auto path = executable();
    auto command = "\"" + path + "\" loss-host";
    PROCESS_INFORMATION host{};
    CHECK(CreateProcessA(path.c_str(), &command[0], nullptr, nullptr, TRUE,
                         EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &host));
    DeleteProcThreadAttributeList(list);
    CloseHandle(host.hThread);
    CloseHandle(writer);

    // The report read is bounded by killing the host, which breaks the pipe.
    std::promise<std::string> report;
    auto reported = report.get_future();
    std::thread read_report([&] {
        std::string text;
        char buf[256];
        DWORD n;
        while (text.find('\n') == std::string::npos && ReadFile(reader, buf, sizeof(buf), &n, nullptr) && n)
            text.append(buf, n);
        report.set_value(text);
    });
    bool ready = reported.wait_for(std::chrono::milliseconds(timeout)) == std::future_status::ready;
    if (!ready) TerminateProcess(host.hProcess, 1);
    read_report.join();
    auto text = reported.get();
    CloseHandle(reader);
    unsigned long fixture_pid = 0, grandchild_pid = 0;
    CHECK(ready && std::sscanf(text.c_str(), "MD_LOSS %lu %lu", &fixture_pid, &grandchild_pid) == 2);
    HANDLE fixture = OpenProcess(SYNCHRONIZE, FALSE, fixture_pid);
    HANDLE grandchild = OpenProcess(SYNCHRONIZE, FALSE, grandchild_pid);
    CHECK(fixture && grandchild);
    CHECK(WaitForSingleObject(fixture, 0) == WAIT_TIMEOUT && WaitForSingleObject(grandchild, 0) == WAIT_TIMEOUT);

    CHECK(TerminateProcess(host.hProcess, 9));
    CHECK(WaitForSingleObject(host.hProcess, timeout) == WAIT_OBJECT_0);
    CloseHandle(host.hProcess);
    CHECK(WaitForSingleObject(fixture, timeout) == WAIT_OBJECT_0);
    CHECK(WaitForSingleObject(grandchild, timeout) == WAIT_OBJECT_0);
    CloseHandle(fixture);
    CloseHandle(grandchild);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !std::strcmp(argv[1], "grandchild")) {
        WaitForSingleObject(GetCurrentProcess(), INFINITE);
        return 1;
    }
    if (argc == 2 && !std::strcmp(argv[1], "fixture")) return fixture();
    if (argc == 2 && !std::strcmp(argv[1], "loss-host")) return loss_host();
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

    // Policy overrides use the policy's '/' spelling and are validated at
    // registration; launch entries are applied over the minimal baseline.
    char system[MAX_PATH];
    UINT system_len = GetSystemDirectoryA(system, MAX_PATH);
    CHECK(system_len && system_len < MAX_PATH);
    std::string cmd = policy_path(std::string(system, system_len) + "\\cmd.exe");
    std::string dir = directory_of(executable()), file = policy_path(executable());
    std::string cwd = policy_path(dir);
    const char *const env[] = {"MD_LAUNCH=ENV_OK", nullptr};
    for (auto bad : {std::pair<std::string, std::string>{"C:/nonexistent/metadesk-shell.exe", ""},
                     {policy_path(std::string(system, system_len)), ""}, {cmd, file},
                     {cmd, "C:/nonexistent/metadesk-cwd"}}) {
        HostPty rejected;
        rejected.launch = {bad.first.c_str(), bad.second.empty() ? nullptr : bad.second.c_str(), nullptr};
        CHECK(rejected.changed && !host_pty_register_conpty(&rejected) && !rejected.backend);
        CloseHandle(rejected.changed);
    }

    HostPty p;
    p.launch = {cmd.c_str(), cwd.c_str(), env};
    CHECK(p.changed && host_pty_register_conpty(&p));
    CHECK(p.ops.spawn(p.backend, &p, 1, 80, 24));
    await(p, HOST_PTY_SPAWNED);
    send(p, "set MD_VALUE=PTY_OK\rcmd /d /c echo MD_%MD_VALUE% MD_%MD_LAUNCH% CWD=%CD%;\rexit /b 23\r");
    await(p, HOST_PTY_EXITED);
    await(p, HOST_PTY_CLEANED);
    auto first = drain(p, nullptr);
    auto expect = "MD_PTY_OK MD_ENV_OK CWD=" + dir + ";";
    if (first.find(expect) == std::string::npos) std::fprintf(stderr, "terminal output:\n%s\n", first.c_str());
    CHECK(p.result == 23 && first.find(expect) != std::string::npos);
    p.ops.release(p.backend, 1, p.child);

    {
        std::lock_guard<std::mutex> lock(p.mu);
        p.events = 0;
    }
    CHECK(p.ops.spawn(p.backend, &p, 2, 80, 24));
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
    host_loss();
    std::puts("ConPTY policy shell/cwd/env, echo, exit code, resize, detached grandchild cleanup "
              "and host-loss Job cleanup passed");
}
