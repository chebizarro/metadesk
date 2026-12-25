# Native Windows build qualification

## Status

CI defines a native Windows ARM64 MSYS2 compile-only job for pushes and pull
requests. A compile result does not run the native session fixture below or
qualify capture, FIPS routing, or the installer. The authenticated local
[management pipe](../host-management.md#endpoint-and-peer-trust) is separate
from FIPS control. The opt-in second-local-user gate below passed in native
Windows testing; the hosted compile job does not run it.

The pinned nostrc library includes a Windows mDNS backend. This producer
builds nostrc with `BUILD_FIPS=OFF`, and Metadesk also excludes Windows from
its LAN browser and exact-node LAN dial. The compile job does not exercise
Windows mDNS.

Round 2 ports metadesk master `0b5d93861e29b4926c0dbe82c7a42b812764ce50`
on lane `md/l9-windows-build`. Native Windows host and client now build and
print usage; the host captures a real local frame in the interactive console.
This is **not** an authenticated cross-OS product-session qualification. The
written `md-z9pd` acceptance criterion for authenticated macOS-Windows checks
remains unverified; do not close that criterion on usage/capture evidence alone.

Environment: Windows 11 ARM64 VM `192.168.64.4`, MSYS2 `CLANGARM64` under
`C:\msys64`, clang 23.1.5, Meson 1.12.1, CMake 4.5.0, Ninja 1.13.2.
All Windows source/build work is isolated in `C:\Users\bizarro\md-l9`.
Never build in the macOS main checkout or another lane's VM tree.

### Qualified gates

| Gate | Result |
| --- | --- |
| nostrc selected library targets at `ea5ed954267c2b513eaa0f41acf3166fdc7f4951` | Build exit 0 (`BUILD_FIPS=OFF`) |
| Windows native Meson setup + full build, client/tools enabled | Exit 0 |
| Windows-applicable Meson suite | 29 passed, 0 failed; conditional cells listed below |
| macOS Meson suite in L9 worktree | 37 passed, 0 failed |
| Linux VM `/home/bizarro/md-l9`, build and full suite `-j2` | Exit 0; 36 passed, 0 failed |
| Linux ASan+UBSan focused stream/MCP/host-binding gates | Exit 0; 6 passed, 0 failed, leak detection enabled |
| Native `metadesk-host.exe --help` | Exit 0, usage printed |
| Native `metadesk-client.exe --help` | Exit 0, usage printed |
| Interactive `metadesk-host.exe capture-frame host-frame.raw` | Exit 0; 1024x768 BGRA, stride 4096, 3,145,728 bytes |
| Authenticated Windows-host/macOS-client direct-IP session | Not run; no public relay used |

### Port boundaries

- `md_socket` keeps Windows `SOCKET` values pointer-width, distinct from CRT
  descriptors. It owns Winsock initialization, error normalization,
  `closesocket`, `ioctlsocket`, `WSAPoll` and Windows socket timeout values.
  Listeners use `SO_EXCLUSIVEADDRUSE`, not Windows's permissive
  `SO_REUSEADDR`; Unix retains address reuse. Numeric IPv4-mapped IPv6 connects
  normalize to their IPv4 endpoint only on Windows, where `getaddrinfo` rejected
  the mapped literal. TLS refuses a handle that OpenSSL's int socket API cannot
  represent rather than silently narrowing it.
- Stream and MCP HTTP socket I/O use that shim. Windows accepted HTTP sockets
  are nonblocking before deadline-bounded I/O; Unix retains per-call flags.
  No relay filters, signing, AUTH recovery or session authorization changed.
- Native stdio uses borrowed CRT handles with joinable workers and
  `CancelSynchronousIo`; cancellation completion is joined before buffers or
  request state can expire. A potentially partial timed-out write poisons the
  output channel. Borrowed stdin is not closed or put into another mode.
- Winpthreads rejects `CLOCK_MONOTONIC` condattrs in this VM. Relative condvar
  waits now carry the remaining QPC deadline; Linux/macOS clock paths remain
  equivalent to their previous behavior. Native console events replace POSIX
  signal waits, without calling bridge teardown from a console callback.
  Actual console-close/logoff delivery was not tested by disrupting the seat.
- Small Windows CRT helpers supply missing formatting, string/line routines
  and non-inherited file opens; client startup explicitly initializes SDL main.
- `metadesk-host capture-frame OUTPUT.raw [DISPLAY]` is a local diagnostic using
  the production capture HAL. It creates no listener or relay, requires actual
  CPU pixels, validates the complete file write, and fails clearly for unsupported
  buffer types. It does **not** bypass authorization in normal video mode.

API rationale: [WSAPoll](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsapoll)
operates on sockets, not CRT fds;
[CancelSynchronousIo](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelsynchronousio)
requests cancellation but does not join completion. The worker retains ownership
until its thread has exited, including cancellation-before-syscall races.

### Explicitly unsupported or unqualified

- Windows account/OS-credential persistence remains explicitly unsupported (`md-wmuo`);
  there is no plaintext credential fallback. `metadesk-host account list` was
  checked natively: exit 1 with the explicit Linux/macOS-only persistence error. Default saved-account video startup
  therefore fails clearly. Explicit remote signer builds need separate qualification;
  this run leaves NIP-46/NIP-55L/NIP-5F optional backends disabled.
- Windows MCP bearer-token files (`md-ezbe`) are rejected with an explanatory log: Unix
  mode 0600 is not Windows ACL validation. NIP-98 authorization remains available
  and its applicable private tests pass. A native test checks bearer configuration
  fails closed. No token-file validation is silently bypassed.
- The original L9 port did not qualify Windows FIPS control. The later loopback transport and its limits are described below.
- Unix fork/signal process fixtures are not Windows tests. Native framing,
  EOF, blocked/partial input shutdown, broken/stalled output, descriptor reuse
  and handle ownership are covered by dedicated Windows tests instead.
- Five HTTP test functions requiring POSIX 0600 bearer files are explicitly
  skipped on Windows, as is the Nostr account-constructor revocation cell.
  Common NIP-98 authorizer, stream/TLS/binding and private ACL/AUTH/session tests
  still run. Unix socket-path collision/runtime-dir cells are inapplicable to
  named pipes; common IPC behavior runs against the actual Windows backend.
- No Windows live UIA, lock/disconnect, sanitizer, installer/DLL bundle or
  authenticated cross-OS acceptance claim follows from this native suite.

The exact handle-stability assertion is in a target compiling unchanged production
I/O sources with only their direct dependencies. A whole-product process count
was demonstrably confounded: a no-I/O control's loaded-DLL handles rose from 204
to 1395 during idle startup, later settled at 651, and stayed there. The final ownership gate measured **68 handles before and after**. The isolated
I/O diagnostic control stayed at 97 through repeated cancellation/EOF/write cycles. Rather
than add a success sleep or relax an assertion, ownership coverage is isolated
from unrelated asynchronous DLL initialization; full-product stdio integration
also remains tested. The diagnostic idle intervals are not part of the gates.

## Linux pre-merge verification of `cbf3b76`

The unmodified port passed the full baseline Linux suite (36/36). That first
pass exposed a safety preflight miss: `test_agent` called a real input
constructor before its no-a11y skip, independently of `MD_INPUT_LIVE_TESTS`.
On this VM the UID has `/dev/uinput` access. The contexts were destroyed on the
skip path and no actions were dispatched through them, but this was not a
valid device-free run and must not be described as one.

The follow-up changes **only the agent test and this guide**, not production
stream/MCP/I/O code: remove the unused input constructor/cleanup from its
tree-only smoke and require `MD_A11Y_LIVE_TESTS=1` before creating live a11y.
All mocked input assertions remain; no timeout or assertion was relaxed.
After the fix, Linux passed **36/36** and macOS passed **37/37** again. The
Windows results above refer to the original port qualification, not a new
Windows rerun for this test-only follow-up.

Linux used kernel 7.0.0-42-generic/aarch64, GCC 13.3.0, Meson 1.3.2, and the
unchanged dedicated nostrc tree at `cfcb86296`. Both build and test concurrency
were limited to `-j2`. HOME, XDG runtime/state/cache and the session-bus address
were private to `/home/bizarro/md-l9`; live display variables were unset and
both live-test opt-ins were 0. L7's directory and GNOME session configuration
were not modified; no containers were used.

For the final full run a task-owned, unprivileged
[Landlock](https://docs.kernel.org/userspace-api/landlock.html) launcher denied
host input-device access, with an additional process-local seccomp trap on
`UI_DEV_CREATE`. System libraries/seat metadata were read-only; task directories
and temporary files remained writable. Read-only `/run/systemd` metadata is
necessary for private D-Bus UID/seat authorization: an earlier overly strict
launcher denied it and caused three fixture failures, not shared-code failures.
Restoring that narrow read-only prerequisite fixed those fixtures without
changing their assertions or global security policy.

The final `strace` audit found **zero `/dev/uinput` open attempts and zero
successful input-device opens**. The existing offscreen SDL negative-startup
fixture made nine read-only physical input probes; all nine were denied by
the process policy. The audit, rather than an unconditional pass, checked the
actual syscall results. No success sleep was added to the gates.

The sanitizer profile disabled only client/tools and live opt-ins; it built
`libmetadesk` and these test executables with `-Db_sanitize=address,undefined`:

```sh
meson compile -C build-asan -j2 \
  test_stream test_mcp test_mcp_stdio test_mcp_http test_host_binding
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:abort_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ./safe-run meson test -C build-asan --no-rebuild --print-errorlogs -j2 \
    'TCP stream transport' 'MCP server core' 'MCP accessibility queries' \
    'MCP stdio transport' 'MCP HTTP+SSE transport' host_binding
```

`safe-run` is the task-owned process restriction launcher described above,
not a production variant or container. The sanitized run was not under ptrace,
so leak detection remained active; it passed all six tests without suppressions.
Compile commands confirmed instrumentation of `stream.c`, `mcp_http.c`,
`mcp_stdio.c` and `io_util.c`. Shared `io_util` is exercised by the stdio and HTTP
transport tests; the standalone Windows I/O test is not a Linux target.
Third-party/nostrc dependencies were reused without a sanitizer rebuild, so
this is not a fully instrumented dependency-closure claim.

The entire Linux `md-l9` directory (source, normal/sanitized builds, private
runtime and evidence) and local task scratch were removed after recording the
results in the bead. No work in `md-l7` or the live GNOME session was cleaned up.

## Provisioning

PowerShell over SSH is session 0. Transfer a script rather than passing a complex
quoted shell pipeline through PowerShell 5.1. Launch scripts with:

```powershell
$env:MSYSTEM = 'CLANGARM64'
$env:CHERE_INVOKING = '1'
& C:\msys64\usr\bin\bash.exe -lc 'bash /c/Users/bizarro/md-l9/build.sh'
exit $LASTEXITCODE
```

Inside that native shell, L9 ran:

```sh
cd /c/Users/bizarro/md-l9
pacman -Q > packages-before.txt
pacman -S --needed --noconfirm \
  mingw-w64-clang-aarch64-ffmpeg \
  mingw-w64-clang-aarch64-SDL2 \
  mingw-w64-clang-aarch64-libyuv \
  mingw-w64-clang-aarch64-cmake \
  mingw-w64-clang-aarch64-libwebsockets \
  mingw-w64-clang-aarch64-jansson \
  mingw-w64-clang-aarch64-libsystre
pacman -Q > packages-after.txt
```

CMake, libwebsockets and Jansson were already installed and unchanged. The
resolver selected **sdl2-compat 2.32.74-5**, backed by SDL3 3.4.20-1, instead of
the requested legacy SDL2 package. FFmpeg is 9.0.2-4; libyuv is
1924.r2921.644251f25-2. All 83 packages were added in round 1, not reinstalled in round 2, and remain installed;
the complete transaction inventory is below.

This VM already had `mingw-w64-clang-aarch64-nsync 1.30.0-3` (no `nsync.pc`,
but a working `libnsync.dll.a`) and a separately installed `libsecp256k1` 0.8.1.
No CLANGARM64 secp256k1 package was found in the configured repository; an initial
transaction including that nonexistent package failed without installing
anything. The corrected transaction above succeeded. For a clean VM, use the
source-build fallback in nostrc's
[Windows validation workflow](https://github.com/chebizarro/nostrc/blob/6f7a8d025768d497bef700fe55eea1c687dac328/.github/workflows/windows-validation.yml),
adapting `/ucrt64` to `/clangarm64`. That source fallback was **not** rerun or
qualified by L9; the provenance of the pre-existing secp256k1 source was not
established. The VM also had `SigLevel = Never` before L9; L9 did not change
signature policy. This is test-VM evidence, not a secure clean-machine install.

Observed pkg-config versions after provisioning:

```text
libavcodec     63.1.102
libavutil      61.1.102
sdl2           2.32.74
libyuv         0.0.1924
libcjson       1.7.19
libb2          0.98.1
libcurl        8.23.0
jansson        2.15.1
libsecp256k1   0.8.1
libwebsockets  4.5.8-unknown
openssl        4.1.0
```

## Build nostrc from source

Use the current packaging pin, `e61df5198abef58f079a22ff1e1b5b9971879eee`,
in a private directory. The L9 results above are historical and used a
different revision. With nostrdb disabled, the selected targets do not need
source submodules.

```sh
cd /c/Users/bizarro/md-6u0a
rev=e61df5198abef58f079a22ff1e1b5b9971879eee
curl -fL "https://github.com/chebizarro/nostrc/archive/$rev.tar.gz" -o nostrc.tar.gz
mkdir nostrc
tar -xzf nostrc.tar.gz --strip-components=1 -C nostrc
```

The initial configure reached unrelated `apps/grelay` and failed for missing
libsoup-3.0; disable applications rather than provisioning unrelated apps.
The successful configuration and build were:

```sh
cmake -S nostrc -B nostrc/build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
  -DBUILD_TESTING=OFF -DBUILD_TESTING_FRAMEWORK=OFF \
  -DBUILD_SIGNER_TESTS=OFF -DLIBNOSTR_BUILD_TESTS=OFF \
  -DBUILD_APPS=OFF -DBUILD_NOSTR_GOBJECT=OFF -DBUILD_NOSTR_GTK=OFF \
  -DBUILD_LIBBLOSSOM=OFF -DBUILD_LIBPORTHOME=OFF \
  -DBUILD_LIBVAULT=OFF -DBUILD_LIBVAULT_MARMOT=OFF \
  -DBUILD_NATIVE_HOST=OFF -DBUILD_WINDOWS_INSTALLER=OFF \
  -DBUILD_LIBMARMOT=OFF -DBUILD_MARMOT_GOBJECT=OFF -DBUILD_LIBHANAMI=OFF \
  -DBUILD_GNOSTR_APP=OFF -DBUILD_GROUNDHOG=OFF -DBUILD_RELAYD=OFF \
  -DBUILD_FIPS=OFF -DSIGNET_ENABLE=OFF \
  -DENABLE_NIP55L=OFF -DENABLE_NIP5F=OFF -DENABLE_NIP57=OFF \
  -DWITH_NOSTRDB=OFF -DLIBNOSTR_WITH_NOSTRDB=OFF
cmake --build nostrc/build --target \
  nostr nostr_json go_fiber nostr_nip44_core nip19 nostr_nip51_core nostr_nip78_core nip05 nip65 \
  nostr_nip98 nip11 nostr_nip17_core -j2
```

This builds the libraries metadesk consumes, not all nostrc applications or its
test suite. NIP-17 and NIP-51 are object libraries; metadesk correctly reads
their `.obj` paths from CMake's Ninja manifest. `nostr_json` is explicitly shared
even with `BUILD_SHARED_LIBS=OFF`, producing `libjson/libnostr-json.dll` and
`libjson/libnostr-json.dll.a`. The L9 Meson fix recognizes the import library
and uses `cc.find_library` in the selected tree, preserving existing behavior
on macOS/Linux and avoiding a silently selected system library.

## Configure, build and run metadesk

**Media Foundation prerequisite:** the stock MSYS2 FFmpeg 9.0.2 package above
is a compilation dependency, not a qualified low-latency runtime. Its
`mfenc.c` sends `CODECAPI_AVLowLatencyMode` as `VT_UI4(1)`; the H.264 encoder
requires `VT_BOOL(VARIANT_TRUE)`. The resulting buffered output also fails
`capture geometry sync` and `host_binding`, not just `encode/decode round-trip`.
Use the corrected task-local FFmpeg runtime described in
[Windows FFmpeg integration requirement](../../src/core/encoder-runtime.md#windows-ffmpeg-integration-requirement)
before qualifying those tests. Do not force another encoder, submit extra
frames, relax assertions or extend timeouts to hide this dependency bug.

The ARM64 MSI build uses the private minimal LGPL FFmpeg profile, **not** the
MSYS2 DLLs. Its staging gate checks the carried MF patch and patched source
hash and takes `avcodec` and `avutil` from the private profile output. The
compiled encoders are NVENC, AMF and MF (no x264 or FFmpeg OpenH264). Native
build/test lanes should use the same corrected runtime to qualify idle capture.
If `make` and `patch` are missing, the documented producer run extracted them
into its own lane without installing system packages.

For a Windows session START check, run the host in the interactive console
with a private relay, a single throwaway video grant and no helper window.
On an awake, idle desktop one DXGI frame is sufficient: confirm the client
decodes it without another submission or flush. Compare host `frames` and
`sent` before disconnect, both at idle and while the desktop is updating.
An initialized DXGI capture that delivers no first frame is refused as
`capture_no_frame`. That is not proof the display is asleep and does not
trigger a power change or a consent prompt. The host drops the reservation
and waits for a **new** authorized request, which can succeed after the
display wakes. Use clients updated with the new refusal codes for this check.

Export the assigned metadesk tree, including `imgui_vendor`, this port's `src`
and `tests`, and Meson files, to `md-6u0a/metadesk`; omit `.git`, `.beads` and
local build directories. Do not install nostrc globally or use a sibling tree.

```sh
cd /c/Users/bizarro/md-6u0a
meson setup metadesk/build-product metadesk \
  -Dnostrc_discovery=build-tree \
  -Dnostrc_root=C:/Users/bizarro/md-6u0a/nostrc \
  -Dnostrc_build_dir=C:/Users/bizarro/md-6u0a/nostrc/build \
  -Dtools=true
meson compile -C metadesk/build-product -j2
export PATH="/c/Users/bizarro/md-6u0a/nostrc/build/libjson:$PATH"
meson test -C metadesk/build-product --print-errorlogs -j2
./metadesk/build-product/metadesk-host.exe --help
./metadesk/build-product/metadesk-client.exe --help
```

For an already compiled build, a controlled MF runtime comparison can use
ABI-matching corrected DLLs beside the test/product executables. In the native
MSYS2 shell, set `MD_FFMPEG_PREFIX` to the private corrected FFmpeg install:

```sh
: "${MD_FFMPEG_PREFIX:?set the corrected task-local FFmpeg install prefix}"
cp "$MD_FFMPEG_PREFIX/bin/avcodec-63.dll" \
   "$MD_FFMPEG_PREFIX/bin/avutil-61.dll" metadesk/build-product/
meson test -C metadesk/build-product --print-errorlogs -j2
```

Use only the assigned build directory; never replace the shared MSYS2 DLLs.
Setting PATH alone is insufficient to establish which runtime was tested:
Meson prepends dependency directories, and Windows searches the executable's
directory first. Record the loaded module paths, DLL hashes and
`avcodec_configuration()`/`avcodec_license()` with the test result. A private
MF-only runtime comparison does not qualify the full GPU-enabled packaging
profile or distribution of those DLLs.

Both products are enabled by default. Runtime lookup needs native MSYS2 bin,
the metadesk build directory, and the selected nostrc `build/libjson` on PATH;
Windows has no build rpath. The usage checks were also run from PowerShell with
that PATH, not just from an MSYS shell. Optional signer backends are not enabled
by this baseline. DLL distribution/packaging is not qualified by this recipe.

On macOS, L9 configured its own `build-l9-macos` with
`-Dnostrc_root=/Users/bizarro/Documents/Projects/nostrc-wt/metadesk-master`
and the corresponding `-Dnostrc_build_dir=.../_build`, then compiled and ran
`meson test --print-errorlogs -j2`. Linux used dedicated `/home/bizarro/md-l9`,
`-Dnostrc_root=/home/bizarro/nostrc-master`, corresponding `_build`, and `-j2`.
Those dependency trees were read-only; L9 used no containers or live PipeWire
resources and did not modify L10's work.

## Management pipe: second local user

In an isolated Windows build lane, use a disposable standard local account
with permission to log on locally. Give it read/execute access to the standalone
`management_win32_pipe_probe.exe` (and traversal to reach it). The probe uses
only system DLLs so it can run under the second account in SSH session 0.
Run Meson as the
endpoint owner with the native runtime directories on `PATH`, as above. Set
`MD_MANAGEMENT_TEST_LOCAL_USER` to the unqualified local account name and
`MD_MANAGEMENT_TEST_LOCAL_PASSWORD` to its password, in the test runner's
process environment on Windows only. Do not put the password in a script,
command line, or logs. Clear both variables after the test and remove the
account and any profile created for the run.

```sh
meson test -C metadesk/build-product --print-errorlogs \
  'Windows management pipe rejects second local user'
```

Missing credentials produce an explicit Meson skip (exit 77). With credentials,
the test starts the production management listener in a fixture, runs the same
local pipe-open probe in owner and second-user processes, and verifies their
process user SIDs match and differ from the listener owner's SID, respectively.
The owner must also receive an authenticated management snapshot. The second
user must receive Win32 error 5 (`ERROR_ACCESS_DENIED`) at `CreateFileA`, before
any management SID handshake or request dispatch. A logon or loader failure
is not denial evidence. No interactive desktop, profile load, or SMB access
is requested by the test.

## Windows loopback session and FIPS control

For the native session gate, build `nostr_nip46_core` and `nip04` in the
same pinned nostrc build as the other libraries, and add `-Dsigner_nip46=true`
to the Metadesk setup. This is a test profile; the compile-only packaging
profile does not run it. With the nostrc runtime DLL directory on `PATH`, run:

```sh
meson test -C metadesk/build-product --print-errorlogs \
  'Windows host/client loopback recovery' 'TCP stream transport' \
  'FIPS control socket client seam'
```

The session gate uses two disposable NIP-46 signers and a private relay, then
observes bidirectional post-bind traffic, TCP loss and silent loss without
closing the proxy sockets. Both binaries stay up and bind fresh sessions.
It does not use desktop capture, input, FIPS, or the Windows management pipe.

For Windows daemon control, the default endpoint is `127.0.0.1:21210`.
`--fips-control PORT` takes the numeric `node.control.socket_path` configured
in fipsd, not an address or hostname. The endpoint has no ACL or daemon
authentication; the answers are routing and diagnostic hints. The normal
account check, pinned TLS and one-use session bind remain required. The
control test uses a fixture; a live two-daemon control readiness check without
TUN is separate and does not establish mesh TCP delivery or native streaming.

## Interactive host capture

Do not lock/disconnect the signed-in console. SSH/session 0 is not a DXGI
capture environment. Use the existing runner with an isolated `.cmd`:

```powershell
powershell -ExecutionPolicy Bypass -File C:\Users\bizarro\md-l9\metadesk\tools\win\run-interactive.ps1 `
  -Command C:\Users\bizarro\md-l9\capture.cmd `
  -DoneFile C:\Users\bizarro\md-l9\capture.done
```

The command runs the real product:

```bat
set PATH=C:\Users\bizarro\md-l9\metadesk\build-product;C:\Users\bizarro\md-l9\nostrc\build\libjson;C:\msys64\clangarm64\bin;%PATH%
metadesk-host.exe capture-frame C:\Users\bizarro\md-l9\host-frame.raw
```

The `.cmd` records the program's exit status before writing its done file.
Runner exit 0 alone only proves completion; check the recorded program status.
L9's VM display powers off despite `ES_DISPLAY_REQUIRED`. Its task-owned helper
used the existing `tests/test_capture_dxgi_win.cpp` display-watch pattern: create
an owned window, register `GUID_CONSOLE_DISPLAY_STATE`, send `SC_MONITORPOWER`
only to that window, and re-wake on display-off notifications. It launches the
real host child and dispatches window messages until child completion, without
injected input or success sleeps. This helper is test orchestration, not a
production keep-awake change. Use an awake interactive desktop when reproducing.

Observed product output:

```text
INFO: capture_dxgi: duplicating output 0 \\.\DISPLAY1 (1024x768 at 0,0, rotated 0 degrees)
host: captured one frame: 1024x768 stride=4096 format=1 bytes=3145728 output=C:\Users\bizarro\md-l9\host-frame.raw
```

The final frame SHA-256 was `fc3e8130b44e789b080b47e279bb8db20ad574804cd3a7190c119a617f8f70ce`.

This demonstrates host-local capture, not encoder/network delivery. The optional
authenticated Windows-host/macOS-client `--host ADDRESS --npub HOST_NPUB` session
was not run. Do not substitute this diagnostic or a standalone media harness for
that pairing's acceptance evidence.

## Review and cleanup

The inline-scoped Oracle review found no actionable defects; it did not inspect
workspace files or independently run tests. The diff-scoped Nostr Protocol Review
found no new A-J protocol smells: relay publish/subscription/EOSE/OK/CLOSED/AUTH
handling and grants were not changed; private ACL/AUTH/session gates still run.
This is not a repository-wide Nostr audit.

Cleanup exited 0 on both VMs. Before Windows deletion, task-owned running
processes and scheduled tasks were both **0**. The retained FFmpeg, SDL2-compat
and libyuv package versions were queried again successfully.

After recording the final gates, L9 removed the **entire** task-owned
`C:\Users\bizarro\md-l9` directory, including round-1 evidence, product/nostrc
source and builds, raw frame, source archives, private helper executables and
logs. Interactive tasks were unregistered by the runner. The Linux `md-l9`
source/build was removed; local task scratch/build directories are also removed. The
83 MSYS2 additions below intentionally stay installed. Counts, versions,
results and cleanup receipts are recorded in the bead; no sibling checkout,
VM resource, branch or stash is cleaned up.

## Exact package additions

All names below have the `mingw-w64-clang-aarch64-` prefix. These are the complete
before/after `pacman -Q` additions, not a list inferred from dependencies.

```text
mingw-w64-clang-aarch64-aom 3.15.3-1
mingw-w64-clang-aarch64-cairo 1.18.6-2
mingw-w64-clang-aarch64-dav1d 1.5.4-1
mingw-w64-clang-aarch64-fc-libs 23.1.5-1
mingw-w64-clang-aarch64-ffmpeg 9.0.2-4
mingw-w64-clang-aarch64-fontconfig 2.18.3-1
mingw-w64-clang-aarch64-freetype 2.15.0-1
mingw-w64-clang-aarch64-frei0r-plugins 3.7.1-1
mingw-w64-clang-aarch64-fribidi 1.0.18-1
mingw-w64-clang-aarch64-gdk-pixbuf2 2.44.8-1
mingw-w64-clang-aarch64-ggml 1.0.0-1
mingw-w64-clang-aarch64-giflib 6.1.3-1
mingw-w64-clang-aarch64-glslang 16.6.0-1
mingw-w64-clang-aarch64-graphite2 1.3.15-1
mingw-w64-clang-aarch64-gsm 1.0.24-1
mingw-w64-clang-aarch64-harfbuzz 15.1.0-1
mingw-w64-clang-aarch64-highway 1.4.0-3
mingw-w64-clang-aarch64-imath 3.2.3-3
mingw-w64-clang-aarch64-jbigkit 2.1-6
mingw-w64-clang-aarch64-lame 4.0-1
mingw-w64-clang-aarch64-lcms2 2.20-1
mingw-w64-clang-aarch64-lerc 4.1.1-1
mingw-w64-clang-aarch64-libass 0.17.5-1
mingw-w64-clang-aarch64-libbluray 1.5.0-1
mingw-w64-clang-aarch64-libcaca 0.99.beta20-8
mingw-w64-clang-aarch64-libdatrie 0.2.14-1
mingw-w64-clang-aarch64-libdeflate 1.26-1
mingw-w64-clang-aarch64-libdovi 3.4.0-1
mingw-w64-clang-aarch64-libexif 0.6.26-1
mingw-w64-clang-aarch64-libgme 0.6.5-2
mingw-w64-clang-aarch64-libjpeg-turbo 3.2.1-1
mingw-w64-clang-aarch64-libjxl 0.13.0-1
mingw-w64-clang-aarch64-liblc3 1.1.3-1
mingw-w64-clang-aarch64-libmodplug 0.8.9.0-5
mingw-w64-clang-aarch64-libmysofa 1.3.5-1
mingw-w64-clang-aarch64-libogg 1.3.6-1
mingw-w64-clang-aarch64-libplacebo 7.387.0-1
mingw-w64-clang-aarch64-libpng 1.6.59-2
mingw-w64-clang-aarch64-libvterm 0.3.3-1
mingw-w64-clang-aarch64-librsvg 2.63.4-1
mingw-w64-clang-aarch64-libsoxr 0.1.3-6
mingw-w64-clang-aarch64-libssh 0.12.2-2
mingw-w64-clang-aarch64-libthai 0.1.30-1
mingw-w64-clang-aarch64-libtheora 1.2.0-2
mingw-w64-clang-aarch64-libtiff 4.7.2-2
mingw-w64-clang-aarch64-libunibreak 7.0-1
mingw-w64-clang-aarch64-libva 2.24.1-1
mingw-w64-clang-aarch64-libvorbis 1.3.7-3
mingw-w64-clang-aarch64-libvpl 2.17.0-1
mingw-w64-clang-aarch64-libvpx 1.17.0-1
mingw-w64-clang-aarch64-libwebp 1.6.0-1
mingw-w64-clang-aarch64-libx264 0.165.r3222.b35605a-3
mingw-w64-clang-aarch64-libyuv 1924.r2921.644251f25-2
mingw-w64-clang-aarch64-llama.cpp 1~1.0.0-2
mingw-w64-clang-aarch64-lzo2 2.10-3
mingw-w64-clang-aarch64-mpg123 1.33.7-1
mingw-w64-clang-aarch64-openal 1.25.2-1
mingw-w64-clang-aarch64-openblas 0.3.34-1
mingw-w64-clang-aarch64-opencl-icd 2026.05.29-1
mingw-w64-clang-aarch64-opencore-amr 0.1.6-1
mingw-w64-clang-aarch64-openexr 3.5.4-2
mingw-w64-clang-aarch64-openjpeg2 2.5.4-2
mingw-w64-clang-aarch64-openjph 0.33.0-1
mingw-w64-clang-aarch64-opus 1.6.1-2
mingw-w64-clang-aarch64-pango 1.58.2-1
mingw-w64-clang-aarch64-pixman 0.46.4-3
mingw-w64-clang-aarch64-rav1e 0.8.1-1
mingw-w64-clang-aarch64-rtmpdump 2.6-2
mingw-w64-clang-aarch64-sdl2-compat 2.32.74-5
mingw-w64-clang-aarch64-sdl3 3.4.20-1
mingw-w64-clang-aarch64-shaderc 2026.4-1
mingw-w64-clang-aarch64-speex 1.2.1-1
mingw-w64-clang-aarch64-speexdsp 1.2.1-2
mingw-w64-clang-aarch64-spirv-cross 1~1.4.363.0-1
mingw-w64-clang-aarch64-spirv-tools 3~1.4.363.0-1
mingw-w64-clang-aarch64-srt 1.5.7-2
mingw-w64-clang-aarch64-svt-av1 4.3.0-1
mingw-w64-clang-aarch64-vid.stab 1.1.2-1
mingw-w64-clang-aarch64-vulkan-loader 1~1.4.363.0-1
mingw-w64-clang-aarch64-whisper.cpp 1~1.9.5.r334.g5922450fb-1
mingw-w64-clang-aarch64-x265 4.3-1
mingw-w64-clang-aarch64-xvidcore 1.3.7-5
mingw-w64-clang-aarch64-zimg 3.0.6-3
mingw-w64-clang-aarch64-zvbi 0.2.46-1
```

## App-local TLS trust qualification

Windows Meson configuration copies the release CA bundle to the build root
beside the host and client executables. When collecting an app-local DLL closure
from a reference build, **do not copy its `libmetadesk-*.dll` over the new one**.
For MSI staging see [Windows packaging](../../packaging/windows/README.md#tls-trust).

From the lane directory in CLANGARM64, build the probe and check the app-local
DLL layout. Pass a current PEM chain (leaf first, then intermediates), captured
from a public HTTPS service and verified offline by the probe. For example,
capture it on the build machine using OpenSSL, not WinHTTP, Schannel or .NET:

```sh
openssl s_client -connect letsencrypt.org:443 -servername letsencrypt.org \
  -showcerts </dev/null 2>/dev/null |
  awk '/BEGIN CERTIFICATE/{p=1} p; /END CERTIFICATE/{p=0}' > public-chain.pem
meson compile -C build -j2 test_win_tls_trust metadesk-host metadesk-client
python metadesk/packaging/windows/check-tls.py build build/test_win_tls_trust.exe \
  /clangarm64/bin/openssl.exe public-chain.pem letsencrypt.org
```

The script runs the probe from a different current directory than its
relocated executable and DLLs, with only Windows system directories on
`PATH` and no inherited `SSL_CERT_FILE` or `SSL_CERT_DIR`. It verifies the
public chain using only the bundled CA file (not the Windows root store),
then checks a hostname mismatch and missing/unrelated bundles. It also
requires an actual WebSocket upgrade through the app-local libwebsockets
and an HTTPS response through Metadesk's discovery client on a private
loopback TLS fixture. Both clients must reject that fixture before HTTP
when its cert is not trusted. This is not a live public relay, authenticated
signer session, or installer acceptance test.

### ConPTY qualification

Build `test_pty_conpty` with `-Dshell=enabled`. Run
`test_pty_conpty.exe --expect-disabled` both in a session-0/SSH context and
from an elevated interactive desktop. The test prints the observed session and
elevation status; if both restrictions apply in one run, that run does not
independently qualify either restriction. Run `test_pty_conpty.exe` without
arguments from a **non-elevated interactive desktop** to verify echo, exit,
resize and kill-on-close Job cleanup. Do not change shared VM accounts or
settings to obtain this token.
