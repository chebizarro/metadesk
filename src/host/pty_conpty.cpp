#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>

#include "pty_launcher.h"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {
constexpr DWORD cleanup_ms = 1500; // Within HostPty's two-second force window.
constexpr DWORD chunk = 4096;
using Console = HANDLE;
using CreateConsole = HRESULT (WINAPI *)(COORD, HANDLE, HANDLE, DWORD, Console *);
using ResizeConsole = HRESULT (WINAPI *)(Console, COORD);
using CloseConsole = void (WINAPI *)(Console);
#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 0x00020016
#endif

struct Handle {
    HANDLE h = nullptr;
    ~Handle() { reset(); }
    Handle() = default;
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    void reset(HANDLE value = nullptr) {
        if (h) CloseHandle(h);
        h = value == INVALID_HANDLE_VALUE ? nullptr : value;
    }
    explicit operator bool() const { return h != nullptr; }
};

struct Api {
    CreateConsole create;
    ResizeConsole resize;
    CloseConsole close;
};

struct Pipe {
    Handle end, event;
    OVERLAPPED io{};
    uint8_t bytes[chunk];
    bool pending = false, failed = false, eof = false;
    DWORD offset = 0, count = 0;

    bool open(Handle &console_end, bool output)
    {
        static LONG serial;
        wchar_t name[100];
        swprintf(name, 100, L"\\\\.\\pipe\\metadesk-conpty-%lu-%ld",
                 GetCurrentProcessId(), InterlockedIncrement(&serial));
        end.reset(CreateNamedPipeW(name, (output ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND) |
                                  FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                  PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                  1, chunk, chunk, 0, nullptr));
        if (!end) return false;
        console_end.reset(CreateFileW(name, output ? GENERIC_WRITE : GENERIC_READ, 0, nullptr,
                                     OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
        if (!console_end) return false;
        // A client connected before ConnectNamedPipe. Verify this is our connection.
        event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!event) return false;
        io.hEvent = event.h;
        if (!ConnectNamedPipe(end.h, &io) && GetLastError() != ERROR_PIPE_CONNECTED)
            return false;
        ULONG pid = 0;
        return GetNamedPipeClientProcessId(end.h, &pid) && pid == GetCurrentProcessId();
    }

    void result(bool ok, DWORD n, DWORD error, bool output)
    {
        if (output && (!ok ? error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA : n == 0))
            eof = true;
        else if (!ok || (!output && n != count))
            failed = true;
        if (output && ok) { offset = 0; count = n; }
    }

    void submit(bool output, DWORD n)
    {
        ResetEvent(event.h);
        if (!output) count = n;
        DWORD done = 0;
        BOOL ok = output ? ReadFile(end.h, bytes, n, &done, &io)
                         : WriteFile(end.h, bytes, n, &done, &io);
        DWORD error = ok ? 0 : GetLastError();
        pending = error == ERROR_IO_PENDING;
        if (!pending) result(ok, done, error, output);
    }

    void complete(bool output)
    {
        DWORD n = 0;
        BOOL ok = GetOverlappedResult(end.h, &io, &n, FALSE);
        DWORD error = ok ? 0 : GetLastError();
        pending = false;
        result(ok, n, error, output);
    }

    void disconnect()
    {
        if (pending) {
            CancelIoEx(end.h, &io);
            DWORD n;
            GetOverlappedResult(end.h, &io, &n, TRUE);
            pending = false;
        }
        end.reset();
    }
};

std::wstring wide(const char *str)
{
    if (!str) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, str, -1, nullptr, 0);
    if (!n) return {};
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, str, -1, &out[0], n);
    out.pop_back();
    return out;
}

std::wstring env_value(const wchar_t *key)
{
    DWORD n = GetEnvironmentVariableW(key, nullptr, 0);
    if (!n) return {};
    std::wstring value(n, L'\0');
    DWORD got = GetEnvironmentVariableW(key, &value[0], n);
    if (!got || got >= n) return {};
    value.resize(got);
    return value;
}

std::wstring default_shell()
{
    auto shell = env_value(L"ComSpec");
    if (shell.size() > 3 && shell[1] == L':' && shell[2] == L'\\' &&
        shell.find(L'"') == std::wstring::npos && GetFileAttributesW(shell.c_str()) != INVALID_FILE_ATTRIBUTES)
        return shell;
    wchar_t dir[MAX_PATH];
    UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    return std::wstring(dir, n) + L"\\cmd.exe";
}

// Local policy paths use '/' separators; the Win32 path APIs get '\'.
std::wstring native_path(const char *path)
{
    auto out = wide(path);
    std::replace(out.begin(), out.end(), L'/', L'\\');
    return out;
}

bool same_name(const std::wstring &a, const std::wstring &b)
{
    auto n = a.find(L'='), m = b.find(L'=');
    return n == m && CompareStringOrdinal(a.c_str(), int(n), b.c_str(), int(m), TRUE) == CSTR_EQUAL;
}

std::vector<wchar_t> environment(const char *const *extra)
{
    std::vector<std::wstring> entries;
    // Do not forward arbitrary host configuration or credentials.
    for (auto key : {L"SystemRoot", L"SystemDrive", L"ComSpec", L"PATH", L"PATHEXT",
                     L"USERPROFILE", L"HOMEDRIVE", L"HOMEPATH", L"TEMP", L"TMP",
                     L"APPDATA", L"LOCALAPPDATA", L"ProgramData"}) {
        auto value = env_value(key);
        if (!value.empty()) entries.push_back(std::wstring(key) + L"=" + value);
    }
    // Trusted launch entries replace a baseline entry of the same name.
    for (; extra && *extra; ++extra) {
        auto entry = wide(*extra);
        if (entry.empty() || entry[0] == L'=' || entry.find(L'=') == std::wstring::npos)
            return {};
        entries.erase(std::remove_if(entries.begin(), entries.end(),
            [&](const std::wstring &e) { return same_name(e, entry); }), entries.end());
        entries.push_back(std::move(entry));
    }
    std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    std::vector<wchar_t> block;
    for (auto &entry : entries) block.insert(block.end(), entry.c_str(), entry.c_str() + entry.size() + 1);
    if (block.empty()) block.push_back(0);
    block.push_back(0);
    return block;
}

struct Attributes {
    std::vector<unsigned char> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
    ~Attributes() { if (list) DeleteProcThreadAttributeList(list); }
    bool init(Console console) {
        SIZE_T n = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &n);
        if (!n) return false;
        storage.resize(n);
        auto p = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(p, 1, 0, &n)) return false;
        list = p;
        return UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, console, sizeof(console), nullptr, nullptr);
    }
};

// ConPTY control calls may block on conhost. This owner can outlive the
// session only while closing; it holds no Job, host endpoints or HostPty pointer.
struct ConsoleControl {
    Api api;
    Console console;
    Handle change, failed;
    std::mutex mu;
    COORD size{};
    bool closing = false, resized = false;

    ConsoleControl(Api a, Console c) : api(a), console(c) {}
    static DWORD WINAPI run(void *data)
    {
        std::unique_ptr<std::shared_ptr<ConsoleControl>> ref(static_cast<std::shared_ptr<ConsoleControl> *>(data));
        auto &owner = **ref;
        while (WaitForSingleObject(owner.change.h, INFINITE) == WAIT_OBJECT_0) {
            COORD dims;
            bool resize;
            {
                std::lock_guard<std::mutex> lock(owner.mu);
                if (owner.closing) break;
                resize = owner.resized;
                owner.resized = false;
                dims = owner.size;
            }
            if (resize && FAILED(owner.api.resize(owner.console, dims))) {
                SetEvent(owner.failed.h);
                break;
            }
        }
        owner.api.close(owner.console);
        return 0;
    }

    void close() {
        std::lock_guard<std::mutex> lock(mu);
        closing = true;
        SetEvent(change.h);
    }
};

struct Backend;
struct Session {
    Backend &backend;
    HostPty *pty;
    uint64_t gen;
    COORD size;
    std::mutex mu;
    Handle thread, change, job, port, process;
    Pipe input, output;
    Console console = nullptr; // before control ownership is transferred
    std::shared_ptr<ConsoleControl> control;
    bool closing = false, forced = false, released = false;

    Session(Backend &b, HostPty *p, uint64_t g, COORD sz) : backend(b), pty(p), gen(g), size(sz) {}
    ~Session() { if (console) dispose(); }
    bool launch(bool probe);
    bool kill_job();
    void run();
    bool start_control();
    void dispose();
    void notify(HostPtyEvent event, int code = 0) {
        host_pty_notify(pty, gen, event, {0, 0, reinterpret_cast<uintptr_t>(this)}, code, 0);
    }
};

struct Backend {
    Api api;
    std::wstring shell, cwd;
    std::vector<wchar_t> environment;
    std::list<std::unique_ptr<Session>> sessions;
};

bool Session::launch(bool probe)
{
    // The child never inherits handles, and does not run until in the Job.
    const auto &block = backend.environment;
    const auto &dir = backend.cwd;
    Handle in, out;
    job.reset(CreateJobObjectW(nullptr, nullptr));
    port.reset(CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1));
    if (!job || !port) return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    JOBOBJECT_ASSOCIATE_COMPLETION_PORT completion{this, port.h};
    if (!SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
        !SetInformationJobObject(job.h, JobObjectAssociateCompletionPortInformation, &completion, sizeof(completion)) ||
        !input.open(in, false) || !output.open(out, true) ||
        FAILED(backend.api.create(size, in.h, out.h, 0, &console)))
        return false;
    Attributes attributes;
    if (!attributes.init(console)) return false;
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    // Explicit null std handles prevent Windows from copying redirected host
    // stdio even with bInheritHandles=FALSE. ConPTY supplies its own stdio.
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.lpAttributeList = attributes.list;
    PROCESS_INFORMATION pi{};
    auto command = L"\"" + backend.shell + L"\"";
    if (!CreateProcessW(backend.shell.c_str(), &command[0], nullptr, nullptr, FALSE,
                        CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                        const_cast<wchar_t *>(block.data()), dir.empty() ? nullptr : dir.c_str(),
                        &startup.StartupInfo, &pi))
        return false;
    process.reset(pi.hProcess);
    Handle primary;
    primary.reset(pi.hThread);
    if (!AssignProcessToJobObject(job.h, process.h)) {
        TerminateProcess(process.h, ERROR_CANCELLED);
        WaitForSingleObject(process.h, cleanup_ms);
        return false;
    }
    if (probe) return kill_job();
    if (!start_control()) { kill_job(); return false; }
    {
        std::lock_guard<std::mutex> lock(mu);
        if (!closing && ResumeThread(primary.h) != DWORD(-1)) return true;
    }
    kill_job(); // still suspended; no pipe or service traffic
    return false;
}

bool Session::kill_job()
{
    if (!TerminateJobObject(job.h, ERROR_CANCELLED)) return false;
    auto deadline = GetTickCount64() + cleanup_ms;
    for (;;) {
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
        if (!QueryInformationJobObject(job.h, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr))
            return false;
        if (!info.ActiveProcesses) return true;
        auto now = GetTickCount64();
        if (now >= deadline) return false;
        DWORD message;
        ULONG_PTR key;
        OVERLAPPED *overlapped;
        // Notifications are hints; only the Job's accounting proves emptiness.
        GetQueuedCompletionStatus(port.h, &message, &key, &overlapped, static_cast<DWORD>(deadline - now));
    }
}

bool Session::start_control()
{
    auto owner = std::make_shared<ConsoleControl>(backend.api, console);
    owner->change.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    owner->failed.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!owner->change || !owner->failed) return false;
    auto *ref = new std::shared_ptr<ConsoleControl>(owner);
    HANDLE worker = CreateThread(nullptr, 0, ConsoleControl::run, ref, 0, nullptr);
    if (!worker) { delete ref; return false; }
    CloseHandle(worker);
    console = nullptr;
    control = std::move(owner);
    return true;
}

void Session::dispose()
{
    // No more HostPty I/O after release. Disconnect before a synchronous
    // fallback close so legacy ConPTY cannot block on our output buffer.
    job.reset(); // kill-on-close fallback
    input.disconnect();
    output.disconnect();
    if (control) control->close();
    if (console) { backend.api.close(console); console = nullptr; }
}

void Session::run()
{
    bool launched = false;
    try { launched = launch(false); } catch (...) {}
    if (!launched) {
        dispose();
        notify(HOST_PTY_SPAWN_FAILED);
        return;
    }
    notify(HOST_PTY_SPAWNED);
    bool exited = false, cleaned = false, reported_cleanup = false;
    for (;;) {
        HANDLE wait[5];
        DWORD n = 0;
        wait[n++] = change.h;
        if (!exited) wait[n++] = process.h;
        wait[n++] = control->failed.h;
        bool stop, close, force;
        {
            std::lock_guard<std::mutex> lock(mu);
            stop = released;
            close = closing;
            force = forced;
            if (input.pending) wait[n++] = input.event.h;
            if (output.pending) wait[n++] = output.event.h;
        }
        if (stop) break;
        if (close || exited) control->close();
        if ((force || exited) && !cleaned) {
            bool empty = kill_job();
            if (!empty) { notify(HOST_PTY_CLEANUP_FAILED); break; }
            cleaned = true;
        }
        if (cleaned && exited && !reported_cleanup) {
            notify(HOST_PTY_CLEANED);
            reported_cleanup = true;
        }
        DWORD index = WaitForMultipleObjects(n, wait, FALSE, INFINITE);
        if (index >= n) {
            notify(HOST_PTY_CLEANUP_FAILED);
            break;
        }
        HANDLE signaled = wait[index];
        if (signaled == control->failed.h) {
            notify(HOST_PTY_CLEANUP_FAILED);
            break;
        }
        if (signaled == process.h) {
            DWORD code;
            if (!GetExitCodeProcess(process.h, &code)) {
                notify(HOST_PTY_CLEANUP_FAILED);
                break;
            }
            exited = true;
            notify(HOST_PTY_EXITED, static_cast<int>(code));
        } else if (signaled != change.h) {
            bool writing = signaled == input.event.h;
            {
                std::lock_guard<std::mutex> lock(mu);
                (writing ? input : output).complete(!writing);
            }
            notify(writing ? HOST_PTY_WRITABLE : HOST_PTY_READABLE);
        }
    }
    // On an internal failure HostPty still owns the I/O endpoints until release.
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mu);
            if (released) break;
        }
        WaitForSingleObject(change.h, INFINITE);
    }
    dispose();
}

bool dimensions(unsigned cols, unsigned rows)
{
    return cols && rows && cols <= SHRT_MAX && rows <= SHRT_MAX;
}

Session &session(HostPtyChild child) { return *reinterpret_cast<Session *>(child.process); }

bool spawn(void *data, HostPty *pty, uint64_t gen, unsigned cols, unsigned rows)
{
    if (!dimensions(cols, rows)) return false;
    auto &b = *static_cast<Backend *>(data);
    b.sessions.remove_if([](const auto &s) { return WaitForSingleObject(s->thread.h, 0) == WAIT_OBJECT_0; });
    try {
        b.sessions.push_back(std::make_unique<Session>(b, pty, gen,
            COORD{static_cast<SHORT>(cols), static_cast<SHORT>(rows)}));
    } catch (...) { return false; }
    auto &s = *b.sessions.back();
    s.change.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (s.change) {
        s.thread.reset(CreateThread(nullptr, 0, [](void *arg) -> DWORD {
            auto &child = *static_cast<Session *>(arg);
            child.run();
            return 0;
        }, &s, 0, nullptr));
    }
    if (s.thread) return true;
    b.sessions.pop_back();
    return false;
}

int read(void *, HostPtyChild child, uint8_t *bytes, size_t n)
{
    auto &s = session(child);
    std::lock_guard<std::mutex> lock(s.mu);
    auto &p = s.output;
    if (!p.pending && p.offset == p.count && !p.failed && !p.eof) {
        p.submit(true, chunk);
        if (p.pending) SetEvent(s.change.h);
    }
    if (p.pending) return HOST_PTY_AGAIN;
    if (p.failed) return HOST_PTY_ERROR;
    if (p.eof) return 0;
    auto length = std::min<size_t>(n, p.count - p.offset);
    memcpy(bytes, p.bytes + p.offset, length);
    p.offset += static_cast<DWORD>(length);
    return static_cast<int>(length);
}

int write(void *, HostPtyChild child, const uint8_t *bytes, size_t n)
{
    auto &s = session(child);
    std::lock_guard<std::mutex> lock(s.mu);
    auto &p = s.input;
    if (p.pending) return HOST_PTY_AGAIN;
    if (p.failed || s.closing) return HOST_PTY_ERROR;
    auto length = static_cast<DWORD>(std::min<size_t>(n, chunk));
    memcpy(p.bytes, bytes, length);
    p.submit(false, length);
    if (p.pending) SetEvent(s.change.h);
    return p.failed ? HOST_PTY_ERROR : static_cast<int>(length);
}

bool resize(void *, HostPtyChild child, unsigned cols, unsigned rows)
{
    if (!dimensions(cols, rows)) return false;
    auto &s = session(child);
    auto &control = *s.control;
    std::lock_guard<std::mutex> lock(control.mu);
    if (control.closing) return false;
    control.size = {static_cast<SHORT>(cols), static_cast<SHORT>(rows)};
    control.resized = true;
    return SetEvent(control.change.h) != 0;
}

int interrupt_byte(void *, HostPtyChild) { return 3; } // ConPTY translates Ctrl+C.

void terminate_tree(void *data, uint64_t gen, bool force)
{
    for (auto &s : static_cast<Backend *>(data)->sessions) {
        if (s->gen != gen) continue;
        std::lock_guard<std::mutex> lock(s->mu);
        s->closing = true;
        s->forced |= force;
        SetEvent(s->change.h);
        break;
    }
}

void request_release(Session &s)
{
    std::lock_guard<std::mutex> lock(s.mu);
    s.closing = s.forced = s.released = true;
    SetEvent(s.change.h);
}

void release(void *, uint64_t, HostPtyChild child) { request_release(session(child)); }

void detach(void *data)
{
    std::unique_ptr<Backend> b(static_cast<Backend *>(data));
    for (auto &s : b->sessions) request_release(*s);
    for (auto &s : b->sessions) WaitForSingleObject(s->thread.h, INFINITE);
}

bool interactive_user()
{
    DWORD session_id;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id) || !session_id) return false;
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    Handle owner;
    owner.reset(token);
    TOKEN_ELEVATION elevation{};
    DWORD size;
    return GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) &&
           !elevation.TokenIsElevated;
}

const HostPtyLauncher launcher{spawn, read, write, resize, interrupt_byte, terminate_tree, release, detach,
                               nullptr};
} // namespace

extern "C" bool host_pty_register_conpty(HostPty *pty)
{
    if (!pty || !interactive_user()) return false;
    auto kernel = GetModuleHandleW(L"kernel32.dll");
    if (!kernel) return false;
    try {
        auto b = std::make_unique<Backend>();
        b->api = {reinterpret_cast<CreateConsole>(GetProcAddress(kernel, "CreatePseudoConsole")),
                  reinterpret_cast<ResizeConsole>(GetProcAddress(kernel, "ResizePseudoConsole")),
                  reinterpret_cast<CloseConsole>(GetProcAddress(kernel, "ClosePseudoConsole"))};
        // Policy overrides are used verbatim (no search); the probe launch
        // below proves the executable starts in the directory.
        auto launch = host_pty_launch(pty);
        b->shell = launch.shell ? native_path(launch.shell) : default_shell();
        b->cwd = launch.cwd ? native_path(launch.cwd) : env_value(L"USERPROFILE");
        b->environment = environment(launch.env);
        DWORD shell_attr = GetFileAttributesW(b->shell.c_str());
        DWORD cwd_attr = b->cwd.empty() ? 0 : GetFileAttributesW(b->cwd.c_str());
        if (shell_attr == INVALID_FILE_ATTRIBUTES || (shell_attr & FILE_ATTRIBUTE_DIRECTORY) ||
            (launch.cwd && (cwd_attr == INVALID_FILE_ATTRIBUTES || !(cwd_attr & FILE_ATTRIBUTE_DIRECTORY)))) {
            if (launch.shell || launch.cwd)
                std::fputs("host[pty]: policy shell_executable or shell_cwd is invalid; shell unavailable\n", stderr);
            return false;
        }
        if (!b->api.create || !b->api.resize || !b->api.close || b->shell.empty() ||
            b->environment.empty()) return false;
        Session probe(*b, nullptr, 0, {80, 24});
        bool ok = probe.launch(true);
        probe.dispose();
        if (!ok || !host_pty_register(pty, &launcher, b.get())) return false;
        b.release();
        return true;
    } catch (...) { return false; }
}
