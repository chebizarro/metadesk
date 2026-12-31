project('metadesk', ['c', 'cpp'],
  version : '0.1.0',
  license : 'MIT',
  default_options : [
    'c_std=c17',
    'cpp_std=c++17',
    'warning_level=2',
    'buildtype=debugoptimized',
  ],
  meson_version : '>= 0.60.0',
)

# ── Platform detection ───────────────────────────────────────────────────────
release_tag = get_option('release_tag')
product_version = meson.project_version() + '-dev'
if release_tag != ''
  version_python = find_program('python3', 'python')
  product_version = run_command(version_python,
    files('packaging/release/tag_version.py'), release_tag, check : true).stdout().strip()
endif

version_config = configuration_data()
version_config.set_quoted('MD_HOST_VERSION', product_version)
configure_file(output : 'md_host_version.h', configuration : version_config)

host_os = host_machine.system()  # 'linux', 'darwin', 'windows'

if host_os == 'linux'
  # c_std=c17 (not gnu17) puts glibc in strict-ANSI mode, which hides POSIX and
  # GNU declarations the Linux HAL needs: struct addrinfo (stream.c,
  # fips_addr.c), F_DUPFD_CLOEXEC (capture_pipewire.c), and ssize_t/locale_t
  # used by PipeWire's spa/utils/string.h. Opt back in project-wide.
  add_project_arguments('-D_GNU_SOURCE', language : ['c', 'cpp'])
endif

# Tests assert through bare assert(); never let NDEBUG compile them out,
# or -Db_ndebug=true turns the suite into silent no-ops. No src/ file
# uses assert, so this only affects tests.
# (Tests assert via MD_CHECK in tests/md_test.h, which is never gated by
#  NDEBUG; src/ contains no assert() calls. No -UNDEBUG stopgap needed.)

if host_os == 'windows'
  add_project_arguments('-DSDL_MAIN_HANDLED', language : ['c', 'cpp'])
  configure_file(input : 'packaging/macos/ca/cacert-2026-12-03.pem',
    output : 'cacert.pem', copy : true, install_dir : get_option('bindir'))
endif

# ── Options ──────────────────────────────────────────────────────────────────
enable_client  = get_option('client')
enable_nip46   = get_option('signer_nip46')
enable_nip55l  = get_option('signer_nip55l')
enable_nip5f   = get_option('signer_nip5f')

# ── Cross-platform dependencies (pkg-config) ────────────────────────────────
dep_avcodec   = dependency('libavcodec',      version : '>=60.0.0', required : true)
dep_avutil    = dependency('libavutil',        version : '>=58.0.0', required : true)
dep_cjson     = dependency('libcjson',        version : '>=1.7.17')
dep_b2        = dependency('libb2',           version : '>=0.98')
dep_threads   = dependency('threads')

# ── System library prefix detection ──────────────────────────────────────────
# Auto-detect Homebrew prefix on macOS (Apple Silicon: /opt/homebrew, Intel: /usr/local)
cc = meson.get_compiler('c')
_sys_lib_dirs = []
_sys_inc_dirs = []

if host_os == 'darwin'
  _macos_deps_prefix = get_option('macos_deps_prefix')
  if _macos_deps_prefix != ''
    _sys_lib_dirs = [_macos_deps_prefix / 'lib']
    _sys_inc_dirs = [_macos_deps_prefix / 'include']
    message('Private macOS dependencies: ' + _macos_deps_prefix)
  else
    _brew = run_command('brew', '--prefix', check : false)
    _brew_prefix = _brew.returncode() == 0 ? _brew.stdout().strip() : '/opt/homebrew'
    _sys_lib_dirs = [_brew_prefix / 'lib']
    _sys_inc_dirs = [_brew_prefix / 'include']
    message('Homebrew prefix: ' + _brew_prefix)
  endif
endif

# Optional: libyuv has no pkg-config on most distros — try system, fallback to find_library
dep_yuv = dependency('libyuv', required : false)
if not dep_yuv.found()
  _yuv_lib = cc.find_library('yuv',
    dirs : _sys_lib_dirs + ['/usr/local/lib'],
    required : true)
  _yuv_incs = _sys_inc_dirs.length() > 0 ? include_directories(_sys_inc_dirs[0]) : include_directories()
  dep_yuv = declare_dependency(
    dependencies : _yuv_lib,
    include_directories : _yuv_incs,
  )
endif

# ── nostrc: Nostr C library ─────────────────────────────────────────────────
fs = import('fs')
_nostrc_root = get_option('nostrc_root')
_nostrc_build = get_option('nostrc_build_dir')
_nostrc_mode = get_option('nostrc_discovery')
_nostrc_has_paths = _nostrc_root != '' or _nostrc_build != ''
if _nostrc_mode == 'auto'
  _nostrc_mode = _nostrc_has_paths ? 'build-tree' : 'installed'
endif
if _nostrc_mode == 'installed' and _nostrc_has_paths
  error('Installed nostrc discovery cannot be combined with nostrc_root or nostrc_build_dir.')
elif _nostrc_mode == 'build-tree' and _nostrc_root == ''
  error('Build-tree nostrc discovery requires -Dnostrc_root=<path>.')
endif
if _nostrc_mode == 'build-tree' and _nostrc_build == ''
  _nostrc_build = _nostrc_root / 'build'
endif
message('nostrc discovery: ' + _nostrc_mode)

_nostrc_deps = {}
if _nostrc_mode == 'installed'
  # Request ordinary pkg-config flags. The static NIP archives are the only
  # libraries installed for those NIPs; core_deps supplies the shared system
  # closure below, without asking Meson to prefer static system libraries.
  dep_nostr = dependency('nostr', version : '>=2.6.0', method : 'pkg-config')
  dep_nostr_json = dependency('libnostr-json', version : '>=2.0.2', method : 'pkg-config')
  _nostrc_libdir = dep_nostr.get_variable(pkgconfig : 'libdir')
  _nostrc_incdir = dep_nostr.get_variable(pkgconfig : 'includedir')
  # NIP-19 and the optional legacy signer adapters have no .pc file.
  # Their install layout nests headers under the nostr include directory.
  nostrc_inc = include_directories([fs.parent(_nostrc_incdir), _nostrc_incdir])
  foreach _nip : ['nip05', 'nip19', 'nip65']
    _nostrc_deps += {_nip : cc.find_library(_nip, dirs : [_nostrc_libdir])}
  endforeach
  dep_libgo = dependency('libnostrgo', version : '>=0.3.1', method : 'pkg-config')
  _nostrc_pc_deps = [dep_nostr_json, dep_libgo]
  foreach _nip : ['nip11', 'nip17', 'nip44', 'nip51', 'nip78', 'nip98']
    _nip_dep = dependency(_nip, method : 'pkg-config', version : '>=0.1.1')
    _nostrc_deps += {_nip : _nip_dep}
    _nostrc_pc_deps += _nip_dep
  endforeach
  foreach _dep : _nostrc_pc_deps
    _libdir = _dep.get_variable(pkgconfig : 'libdir')
    # Relocatable .pc files can spell this directory via ${pcfiledir}/../...
    # while other components use the absolute install path.
    if not fs.is_samepath(_libdir, _nostrc_libdir)
      error('Installed nostrc components must share one libdir. Check PKG_CONFIG_PATH.')
    endif
  endforeach
  message('nostrc installed libdir: ' + _nostrc_libdir)
else
  _nostrc_nip_dirs = ['nip05', 'nip11', 'nip17', 'nip19', 'nip44', 'nip51', 'nip65', 'nip78', 'nip98']
  _nostrc_inc_paths = []
  foreach d : ['libnostr', 'libgo'] + _nostrc_nip_dirs
    _src_inc = _nostrc_root / (d.startswith('nip') ? 'nips' / d : d) / 'include'
    if fs.is_dir(_src_inc)
      _nostrc_inc_paths += _src_inc
    endif
  endforeach
  # nostrc generates export-macro and version headers (nostr-export.h,
  # libgo-export.h, nostr-json-export.h, nipXX version headers) into the CMake
  # build tree; the source headers include them unqualified.
  foreach d : ['libnostr', 'libgo', 'libjson'] + _nostrc_nip_dirs
    _gen_inc = _nostrc_build / (d.startswith('nip') ? 'nips' / d : d) / 'include'
    if fs.is_dir(_gen_inc)
      _nostrc_inc_paths += _gen_inc
    endif
  endforeach
  nostrc_inc = include_directories(_nostrc_inc_paths)

  # libnostr comes from the same build tree as the generated headers.
  # Archives are linked by path; shared libraries go through cc.find_library so
  # Meson manages the build rpath. Probing file names first means a build tree
  # without libnostr is never silently replaced by a system copy.
  dep_nostr_lib = dependency('', required : false)
  if _nostrc_build != ''
    foreach _file : ['libnostr.a', 'libnostr.so', 'libnostr.dylib']
      _path = _nostrc_build / 'libnostr' / _file
      if dep_nostr_lib.found()
      elif fs.exists(_path) and _file.endswith('.a')
        dep_nostr_lib = declare_dependency(link_args : [_path])
        message('nostr: using build-tree library ' + _path)
      elif fs.exists(_path)
        dep_nostr_lib = cc.find_library('nostr', dirs : [_nostrc_build / 'libnostr'],
                                        static : false, required : true)
        message('nostr: using build-tree library ' + _path)
      endif
    endforeach
  endif
  if not dep_nostr_lib.found()
    error('libnostr not built in ' + _nostrc_build + '. Build the nostrc nostr target.')
  endif
  dep_nostr = declare_dependency(
    dependencies : dep_nostr_lib,
    include_directories : nostrc_inc,
  )
  # nostrc NIP libraries (md-r4ia). For each one, in order:
  #   1. The library CMake built for the target, by file name in the target's
  #      build directory: lib<target>.a (linked by path), .so/.dylib (through
  #      cc.find_library, so Meson manages the build rpath), or <target>.lib.
  #   2. For CMake OBJECT libraries, which never produce an archive (nip51 and
  #      nip17), the objects that the CMake generator's own manifest lists for
  #      the target: <subdir>/CMakeFiles/<target>.dir/build.make for Unix
  #      Makefiles, or the top-level build.ninja for Ninja.
  # This prevents installed, ABI-compatible old code from masking upstream fixes
  # (in particular md-ebm's NIP-5F JSON unescaping).
  # The manifest is rewritten whenever CMake regenerates the target, so it
  # names exactly the target's current sources. For example, nip51 is one
  # object in nostrc da2e4d62b and older, and three objects since 5b3c987c8. A
  # glob of CMakeFiles/ would also link objects of renamed or deleted sources
  # that older builds leave behind. fs.read() makes Meson reconfigure when the
  # manifest changes. The link fails at configure time, naming the target, if
  # a listed object has not been built.
  _nostrc_components = {
    # component : [CMake target / library name, build-tree subdir]
    'nip44' : ['nostr_nip44_core', 'nips/nip44'],
    'nip51' : ['nostr_nip51_core', 'nips/nip51'],
    'nip05' : ['nip05', 'nips/nip05'],
    'nip65' : ['nip65', 'nips/nip65'],
    'nip78' : ['nostr_nip78_core', 'nips/nip78'],
    'nip98' : ['nostr_nip98', 'nips/nip98'],     # NIP-98 HTTP auth
    'nip19' : ['nip19', 'nips/nip19'],           # npub allowlist decoding
    'nip17' : ['nostr_nip17_core', 'nips/nip17'],
    'nip11' : ['nip11', 'nips/nip11'],
  }
  _nostrc_ninja_lines = []
  _nostrc_ninja_read = false
  foreach _component, _spec : _nostrc_components
    _target = _spec[0]
    _dir = _nostrc_build / _spec[1]
    _dep = dependency('', required : false)
    _how = ''
    if not _dep.found() and _nostrc_build != ''
      foreach _file : ['lib' + _target + '.a', _target + '.lib',
                       'lib' + _target + '.so', 'lib' + _target + '.dylib']
        if _dep.found() or not fs.exists(_dir / _file)
        elif _file.endswith('.a') or _file.endswith('.lib')
          _dep = declare_dependency(link_args : [_dir / _file])
          _how = 'build-tree library ' + (_dir / _file)
        else
          _dep = cc.find_library(_target, dirs : [_dir], static : false, required : true)
          _how = 'build-tree library ' + (_dir / _file)
        endif
      endforeach
    endif
    if not _dep.found() and _nostrc_build != ''
      _objs = []
      _manifest = _dir / 'CMakeFiles' / (_target + '.dir') / 'build.make'
      if fs.exists(_manifest)
        # Makefile rule lines: "<target>: <subdir>/CMakeFiles/<target>.dir/<src>.o"
        foreach _line : fs.read(_manifest).split('\n')
          _line = _line.strip()
          if _line.startswith(_target + ': ') and (_line.endswith('.o') or _line.endswith('.obj'))
            _objs += _nostrc_build / _line.split(_target + ': ')[1].strip()
          endif
        endforeach
      elif fs.exists(_nostrc_build / 'build.ninja')
        # Ninja edges: "build <subdir>/CMakeFiles/<target>.dir/<src>.o: <rule> ..."
        if not _nostrc_ninja_read
          _nostrc_ninja_lines = fs.read(_nostrc_build / 'build.ninja').split('\n')
          _nostrc_ninja_read = true
        endif
        _edge = 'build ' + _spec[1] + '/CMakeFiles/' + _target + '.dir/'
        foreach _line : _nostrc_ninja_lines
          if _line.startswith(_edge)
            _out = _line.substring(6).split(':')[0]
            if _out.endswith('.o') or _out.endswith('.obj')
              _objs += _nostrc_build / _out
            endif
          endif
        endforeach
      endif
      foreach _obj : _objs
        if not fs.exists(_obj)
          error('nostrc target ' + _target + ' is configured in ' + _nostrc_build +
                ' but not built (missing ' + _obj + '). Run: cmake --build ' +
                _nostrc_build + ' --target ' + _target)
        endif
      endforeach
      if _objs.length() > 0
        _dep = declare_dependency(link_args : _objs)
        _names = []
        foreach _obj : _objs
          _names += fs.name(_obj)
        endforeach
        _how = 'build-tree objects of CMake target ' + _target + ': ' + ', '.join(_names)
      endif
    endif
    if not _dep.found()
      error(_target + ' not found. Install nostrc, or build the nostrc ' + _target +
            ' target and set -Dnostrc_build_dir=<path> (looked for a library in ' + _dir + ', and a Makefile/Ninja object manifest).')
    endif
    message(_component + ': using ' + _how)
    _nostrc_deps += {_component : _dep}
  endforeach

  # nostrc renamed the libgo target to `nostrgo` (libnostrgo); older build
  # trees still have liblibgo. nostrgo follows BUILD_SHARED_LIBS; go_fiber is
  # always static. Archives are linked by path, shared libraries through
  # cc.find_library (build rpath).
  _libgo_parts = []
  _libgo_names = []
  foreach _candidates : [['nostrgo', 'libgo'], ['go_fiber']]
    _part = dependency('', required : false)
    foreach _name : _candidates
      foreach _file : ['lib' + _name + '.a', 'lib' + _name + '.so', 'lib' + _name + '.dylib']
        _path = _nostrc_build / 'libgo' / _file
        if _part.found() or not fs.exists(_path)
        elif _file.endswith('.a')
          _part = declare_dependency(link_args : [_path])
          _libgo_names += _file
        else
          _part = cc.find_library(_name, dirs : [_nostrc_build / 'libgo'],
                                  static : false, required : true)
          _libgo_names += _file
        endif
      endforeach
    endforeach
    if not _part.found()
      error('libgo: ' + ' or '.join(_candidates) + ' not found in ' +
            (_nostrc_build / 'libgo') + '. Build the nostrc nostrgo and go_fiber targets.')
    endif
    _libgo_parts += _part
  endforeach
  dep_libgo = declare_dependency(dependencies : _libgo_parts)
  message('libgo: using build-tree libraries ' + ' + '.join(_libgo_names) +
          ' from ' + (_nostrc_build / 'libgo'))

  # nostr-json may be a DLL on MinGW even in a static SDK build.
  _json_build_lib = ''
  foreach name : ['libnostr-json.dylib', 'libnostr-json.so', 'libnostr-json.a',
                  'libnostr-json.dll.a']
    candidate = _nostrc_build / 'libjson' / name
    if _json_build_lib == '' and fs.exists(candidate)
      _json_build_lib = candidate
    endif
  endforeach
  if _json_build_lib == ''
    error('nostr-json not built in ' + _nostrc_build + '. Build the nostrc nostr_json target.')
  endif
  dep_nostr_json = declare_dependency(dependencies : [
    cc.find_library('nostr-json', dirs : [_nostrc_build / 'libjson'], required : true),
    dependency('jansson'),
  ])
  message('nostr-json: using build-tree library: ' + _json_build_lib)
endif
dep_nip44 = _nostrc_deps['nip44']
dep_nip51 = _nostrc_deps['nip51']
dep_nip98 = _nostrc_deps['nip98']
dep_nip19 = _nostrc_deps['nip19']
dep_nip17 = _nostrc_deps['nip17']
dep_nip11 = _nostrc_deps['nip11']

dep_secp256k1 = cc.find_library('secp256k1', required : true, dirs : _sys_lib_dirs)
dep_websockets = cc.find_library('websockets', required : true, dirs : _sys_lib_dirs)
dep_ssl = cc.find_library('ssl', required : true, dirs : _sys_lib_dirs)
dep_crypto = cc.find_library('crypto', required : true, dirs : _sys_lib_dirs)
dep_nsync = cc.find_library('nsync', required : true, dirs : _sys_lib_dirs)
if host_os == 'darwin'
  # md-5aua: Homebrew libnsync exports a clock_gettime shim that returns
  # gettimeofday() wall time for every clock id. ld64 binds each import to the
  # first linked dylib exporting it, so name libSystem before nsync; then
  # libmetadesk, and the static nostrc code inside it, get the real clocks
  # (check: nm -m build/libmetadesk.dylib | grep clock_gettime).
  # The driver's own trailing -lSystem then draws a duplicate-library warning.
  _nsync_link_args = ['-lSystem']
  if cc.has_link_argument('-Wl,-no_warn_duplicate_libraries')
    _nsync_link_args += '-Wl,-no_warn_duplicate_libraries'
  endif
endif
# NIP-11 relay information document (requires libcurl for HTTP fetch)
dep_curl = dependency('libcurl', version : '>=7.80', required : true)

# ── Platform HAL backend selection (spec §5.3) ──────────────────────────────
# Each platform provides: capture, a11y, and input backend source files + deps.

platform_hal_sources = []
core_private_deps = []
platform_hal_deps = []

if host_os == 'linux'
  dep_pipewire  = dependency('libpipewire-0.3', version : '>=0.3.65')
  dep_atspi     = dependency('atspi-2',         version : '>=2.48')
  dep_udev      = dependency('libudev',         version : '>=252')
  dep_xcb_input = dependency('xcb-xinput', version : '>=1.15')
  dep_xcb = dependency('xcb', version : '>=1.15')
  dep_x11_proto = [dependency('resourceproto', version : '>=1.2'),
                   dependency('randrproto', version : '>=1.5')]
  dep_xau = dependency('xau')
  dep_ei = dependency('libei-1.0', version : '>=1.2', required : get_option('portal_input'))
  if dep_ei.found()
    add_project_arguments('-DMD_HAVE_PORTAL_INPUT', language : ['c', 'cpp'])
    platform_hal_sources += files('src/core/input_portal.c')
    platform_hal_deps += [dep_ei, dependency('xkbcommon', version : '>=1.0')]
  endif
  dep_dbus      = dependency('dbus-1',          version : '>=1.14')
  # a11y_atspi.c calls g_object_unref/g_boxed_free directly; atspi-2.pc only
  # exposes gobject-2.0 privately, so link it explicitly.
  dep_desktop_gio = dependency('gio-2.0', version : '>=2.72')
  dep_gobject   = dependency('gobject-2.0')
  # uuid_generate/uuid_unparse_lower: libSystem on macOS, libuuid on Linux.
  dep_uuid      = dependency('uuid')

  platform_hal_sources += files(
    'src/core/capture_pipewire.c',
    'src/core/portal_lock.c',
    'src/core/a11y_atspi.c',
    'src/core/a11y_x11.c',
    'src/core/input_uinput.c',
    'src/core/ipc_unix.c',
  )
  platform_hal_deps += [dep_pipewire, dep_atspi, dep_udev, dep_dbus,
                        dep_gobject, dep_desktop_gio, dep_uuid, dep_xcb_input, dep_xcb, dep_xau] + dep_x11_proto

elif host_os == 'darwin'
  add_languages('objc', required : true)

  platform_hal_sources += files(
    'src/core/capture_screencapturekit.m',
    'src/core/a11y_axui.m',
    'src/core/input_cgevent.m',
    'src/core/ipc_unix.c',
  )
  # macOS HAL uses system frameworks, linked privately below.
  # ObjC files use ARC for correct memory management of SCK/Foundation objects
  add_project_arguments('-fobjc-arc', language : 'objc')

  # These frameworks implement the private HAL, not the public C interface.
  # Do not inject them into every consumer's link command: doing so changes
  # Darwin's symbol-provider selection and can bind clocks to libnsync.
  core_private_deps += dependency('appleframeworks', modules : [
    'ScreenCaptureKit', 'CoreGraphics', 'AppKit', 'CoreMedia', 'CoreVideo', 'VideoToolbox',
    'ApplicationServices',
  ])

elif host_os == 'windows'
  platform_hal_sources += files(
    'src/core/capture_dxgi.cpp',
    'src/core/a11y_uia.cpp',
    'src/core/input_sendinput.cpp',
    'src/core/ipc_win32.c',
  )
  # Windows system libraries
  cc = meson.get_compiler('c')
  platform_hal_deps += [
    cc.find_library('regex', required : true), # nip05's MinGW POSIX regex dependency
    cc.find_library('ws2_32', required : true),
    cc.find_library('rpcrt4', required : true),
    cc.find_library('d3d11', required : true),
    cc.find_library('dxgi', required : true),
    cc.find_library('user32', required : true),
    cc.find_library('advapi32', required : true),
    cc.find_library('ole32', required : true),
    cc.find_library('oleaut32', required : true),
    cc.find_library('uiautomationcore', required : true),
  ]

else
  error('Unsupported platform: ' + host_os)
endif

# ── Optional wlroots virtual input (independent of signer discovery) ─────────
wayland_test_sources = []
wayland_test_deps = []
if get_option('wayland_input')
  if host_os != 'linux'
    error('wayland_input is supported only on Linux')
  endif
  dep_wayland_client = dependency('wayland-client', version : '>=1.20')
  dep_xkbcommon = dependency('xkbcommon', version : '>=1.0')
  wayland_scanner = find_program('wayland-scanner')
  foreach protocol : ['wlr-virtual-pointer-unstable-v1', 'virtual-keyboard-unstable-v1']
    xml = files('protocols' / (protocol + '.xml'))
    client_header = custom_target(protocol + '-client-header', input : xml,
      output : protocol + '-client-protocol.h',
      command : [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
    protocol_code = custom_target(protocol + '-code', input : xml,
      output : protocol + '-protocol.c',
      command : [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
    server_header = custom_target(protocol + '-server-header', input : xml,
      output : protocol + '-server-protocol.h',
      command : [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
    platform_hal_sources += [client_header, protocol_code]
    wayland_test_sources += [server_header, protocol_code]
  endforeach
  platform_hal_sources += files('src/core/input_wayland.c')
  platform_hal_deps += [dep_wayland_client, dep_xkbcommon]
  wayland_test_sources += files('tests/input_wayland_server.c')
  wayland_test_deps += dependency('wayland-server', version : '>=1.20')
  add_project_arguments('-DMD_HAVE_WAYLAND_INPUT', language : ['c', 'cpp'])
endif

# ── Client-only deps ────────────────────────────────────────────────────────
if enable_client
  dep_sdl2 = dependency('sdl2', version : '>=2.28')
endif

# ── Core include path ───────────────────────────────────────────────────────
core_inc = include_directories('src/core')

# ── Core dependencies (assembled before signer blocks can append) ───────────
core_deps = []
if host_os == 'darwin'
  core_deps += declare_dependency(link_args : _nsync_link_args)
endif
core_deps += [
  dep_avcodec,
  dep_avutil,
  dep_yuv,
  dep_nostr,
  dep_nip44,
  dep_nip51,
  _nostrc_deps['nip78'],
  dependency('jansson'),
  dep_nip98,
  dep_nip19,
  dep_nip17,
  dep_nip11,
  _nostrc_deps['nip05'],
  _nostrc_deps['nip65'],
  dep_curl,
  dep_libgo,
  dep_secp256k1,
  dep_websockets,
  dep_ssl,
  dep_crypto,
  dep_nsync,
  dep_nostr_json,
  dep_cjson,
  dep_b2,
  dep_threads,
] + platform_hal_deps

if host_os != 'windows' and host_os != 'darwin'
  # Not on macOS: dlopen lives in libSystem there and libdl is only another
  # name for it. Naming libSystem a second time, after libnsync, leaves ld's
  # choice between the two for clock_gettime unstable (md-5aua): it then
  # depends on how many other libraries are on the line.
  core_deps += cc.find_library('dl', required : false)
endif
if host_os == 'linux'
  # Core management IPC calls floor(); don't rely on FFmpeg's link flags.
  core_deps += cc.find_library('m')
endif

# ── Signer backend deps + compile flags ─────────────────────────────────────
# Diagnose stale nostrc objects after a system libwebsockets upgrade, including
# the all-off configuration (test_nostr also creates websocket contexts).
# CMake's cache is evidence of the dependency version, not an object ABI probe.
if _nostrc_build != '' and fs.exists(_nostrc_build / 'CMakeCache.txt')
  _lws_current = dependency('libwebsockets', required : false)
  if _lws_current.found()
    _lws_ssl_headers = dependency('openssl', required : false)
    if meson.can_run_host_binaries() and _lws_ssl_headers.found()
      _lws_abi = cc.run('''
        #include <libwebsockets.h>
        #include <stdio.h>
        int main(void) {
          const char *runtime = lws_get_library_version();
          printf("headers=%s library=%s", LWS_LIBRARY_VERSION, runtime);
          int major, minor, patch;
          return sscanf(runtime, "%d.%d.%d", &major, &minor, &patch) != 3 ||
            major != LWS_LIBRARY_VERSION_MAJOR || minor != LWS_LIBRARY_VERSION_MINOR ||
            patch != LWS_LIBRARY_VERSION_PATCH;
        }
        ''', name : 'libwebsockets header/library version agreement',
        dependencies : [dep_websockets,
          _lws_current.partial_dependency(compile_args : true, includes : true),
          _lws_ssl_headers.partial_dependency(compile_args : true, includes : true)])
      if not _lws_abi.compiled() or _lws_abi.returncode() != 0
        warning('libwebsockets header/library check failed: ' + _lws_abi.stdout() +
          '. Align the headers and library before rebuilding nostrc.')
      endif
    endif
    foreach _line : fs.read(_nostrc_build / 'CMakeCache.txt').split('\n')
      if _line.startswith('LWS_VERSION:INTERNAL=')
        _lws_cached = _line.split('=')[1]
        if _lws_cached.split('-')[0] != _lws_current.version().split('-')[0]
          warning('nostrc was configured with libwebsockets ' + _lws_cached +
            ', but pkg-config now reports ' + _lws_current.version() +
            '. Reconfigure and rebuild nostrc against the current headers and library; ' +
            'stale objects can crash in lws_create_context. See docs/build-signers.md.')
        endif
      endif
    endforeach
  endif
endif

signer_c_args = []
_signer_components = {}
if enable_nip46
  _signer_components += {'nip46' : ['nostr_nip46_core'], 'nip04' : ['nip04']}
  core_deps += dependency('jansson', required : true)
  signer_c_args += '-DMD_SIGNER_ENABLE_NIP46'
endif
if enable_nip55l
  # A D-Bus client of the session's signer; the key never enters metadesk, so
  # none of nostrc's signer (nip55l, key storage) is linked.
  dep_gio = dependency('gio-2.0', version : '>=2.76')
  core_deps += dep_gio
  signer_c_args += '-DMD_SIGNER_ENABLE_NIP55L'
endif
if enable_nip5f
  _signer_components += {'nip5f' : ['nostr_nip5f_core']}
  signer_c_args += '-DMD_SIGNER_ENABLE_NIP5F'
endif

# NIP-04/46 now publish metadata. Legacy adapters still use the selected
# installation's libdir, or the exact CMake component directory.
_signer_inc_paths = []
_signer_libraries = {}
foreach _component, _libraries : _signer_components
  if _nostrc_mode == 'build-tree'
    _signer_inc_paths += _nostrc_root / 'nips' / _component / 'include'
    if fs.is_dir(_nostrc_build / 'nips' / _component / 'include')
      _signer_inc_paths += _nostrc_build / 'nips' / _component / 'include'
    endif
  elif fs.is_dir(_nostrc_incdir / _component)
    _signer_inc_paths += _nostrc_incdir / _component
  endif
  foreach _library : _libraries
    if _nostrc_mode == 'build-tree'
      _signer_lib = cc.find_library(_library, dirs : [_nostrc_build / 'nips' / _component])
    elif _component == 'nip04' or _component == 'nip46'
      _signer_lib = dependency(_component, method : 'pkg-config')
      if not fs.is_samepath(_signer_lib.get_variable(pkgconfig : 'libdir'), _nostrc_libdir)
        error(_component + ' must come from the selected nostrc installation.')
      endif
    else
      _signer_lib = cc.find_library(_library, dirs : [_nostrc_libdir])
    endif
    _signer_libraries += {_library : _signer_lib}
  endforeach
endforeach
# Installed archives can lag behind the source headers. Check the entry points
# used by Metadesk with the full transitive link set before accepting them.
# Compiler feature probes do not inherit b_sanitize automatically. They
# must link the sanitizer runtime when testing instrumented nostrc archives.
_signer_check_args = []
foreach _sanitizer : ['address', 'thread', 'undefined', 'memory', 'leak']
  if '@0@'.format(get_option('b_sanitize')).contains(_sanitizer)
    _signer_check_args += '-fsanitize=' + _sanitizer
  endif
endforeach
# SemVer alone cannot identify a pinned source snapshot. Require the new
# core and NIP-17 entry points even when all optional adapters are disabled.
foreach _api : ['nostr_relay_publish_and_wait_with_context', 'nostr_nip17_build_dm_relay_list_unsigned', 'nostr_nip78_build_event']
  if not cc.has_function(_api, args : _signer_check_args, dependencies : core_deps)
    error('nostrc >= 6f7a8d025 required: cannot link ' + _api + ' with the selected SDK.')
  endif
endforeach
_signer_apis = {
  'nip04' : ['nip04', ['nostr_nip04_legacy_decrypt_enabled']],
  'nip46' : ['nostr_nip46_core', ['nostr_nip46_client_sign_event',
    'nostr_nip46_bunker_set_request_handler', 'nostr_nip46_bunker_set_transport_key',
    'nostr_nip46_bunker_request_complete']],
  'nip5f' : ['nostr_nip5f_core', ['nostr_nip5f_client_sign_event', 'nostr_nip5f_server_start']],
}
foreach _component, _api : _signer_apis
  _library = _api[0]
  if _signer_libraries.has_key(_library)
    _other_signer_deps = []
    foreach _name, _dep : _signer_libraries
      if _name != _library
        _other_signer_deps += _dep
      endif
    endforeach
    _signer_lib = _signer_libraries[_library]
    foreach _function : _api[1]
      if not cc.has_function(_function, args : _signer_check_args,
          dependencies : [_signer_lib] + _other_signer_deps + core_deps)
        error(_library + ' cannot link ' + _function + '. Rebuild the nostrc target against current headers and dependencies.')
      endif
    endforeach
  endif
endforeach
foreach _name, _dep : _signer_libraries
  core_deps += _dep
endforeach
# nostrc headers are target include dirs, not only dependency include dirs.
# Meson emits a target's include_directories before any dependency's, so the
# headers that match the selected nostrc build come before the bare Homebrew
# prefix that the libyuv fallback (and pkg-config deps) add. Otherwise
# <nostr/nipXX/...> resolves to installed headers from an older nostrc.
core_inc = [core_inc, nostrc_inc]
if enable_nip46 or enable_nip55l or enable_nip5f
  core_inc += include_directories(_signer_inc_paths)
endif
# Also consumed by the backend-specific integration tests below.
if enable_nip46
  dep_nip46 = _signer_libraries['nostr_nip46_core']
  # Keep the published pin buildable until the diagnostic SDK is integrated.
  if cc.has_function('nostr_nip46_client_get_public_key_rpc_diagnostic',
      args : _signer_check_args, dependencies : core_deps)
    signer_c_args += '-DMD_NIP46_IDENTITY_DIAGNOSTIC'
  endif
endif
if enable_nip5f
  dep_nip5f = _signer_libraries['nostr_nip5f_core']
endif

# ── Vendored subprojects ────────────────────────────────────────────────────
if enable_client
  imgui_inc = include_directories('imgui_vendor')
  imgui_sources = files(
    'imgui_vendor/imgui.cpp',
    'imgui_vendor/imgui_demo.cpp',
    'imgui_vendor/imgui_draw.cpp',
    'imgui_vendor/imgui_tables.cpp',
    'imgui_vendor/imgui_widgets.cpp',
    'imgui_vendor/backends/imgui_impl_sdl2.cpp',
    'imgui_vendor/backends/imgui_impl_sdlrenderer2.cpp',
  )
  imgui_lib = static_library('imgui', imgui_sources,
    include_directories : imgui_inc,
    dependencies : [dep_sdl2],
    cpp_args : ['-DIMGUI_IMPL_API='],
  )
  dep_imgui = declare_dependency(
    link_with : imgui_lib,
    include_directories : imgui_inc,
  )
endif

# Darwin dependencies may themselves use @rpath install names (notably libyuv
# and build-tree nostr-json). Meson removes build rpaths at install time.
# Keep selected dependency directories for an installed prefix, and make the
# product library discoverable from a relocated DESTDIR tree. Linux producers
# retain an empty install rpath unless native packaging explicitly opts in.
_darwin_lib_rpath = ''
_product_exe_rpath = ''
if host_os == 'darwin'
  _install_dep_dirs = _sys_lib_dirs
  _yuv_libdir = dep_yuv.get_variable(pkgconfig : 'libdir', default_value : '')
  if _yuv_libdir != ''
    _install_dep_dirs += _yuv_libdir
  endif
  if _nostrc_build != ''
    _install_dep_dirs += _nostrc_build / 'libjson'
  else
    _install_dep_dirs += dep_nostr_json.get_variable(pkgconfig : 'libdir')
  endif
  _darwin_lib_rpath = ':'.join(['@loader_path'] + _install_dep_dirs)
  _product_lib_relative = fs.relative_to(get_option('prefix') / get_option('libdir'),
                                         get_option('prefix') / get_option('bindir'))
  _product_exe_rpath = ':'.join(['@loader_path' / _product_lib_relative] + _install_dep_dirs)
elif host_os == 'linux' and get_option('linux_package_rpath')
  if get_option('libdir') != 'lib/metadesk'
    error('linux_package_rpath requires --libdir=lib/metadesk')
  endif
  _product_exe_rpath = '$ORIGIN/../lib/metadesk'
endif

# ── libmetadesk (shared core library) ───────────────────────────────────────
# Platform-agnostic sources (compiled on all platforms)
core_sources = files(
  'src/core/desktop_access.c',
  'src/core/log.c',
  'src/core/io_util.c',
  'src/core/md_socket.c',
  'src/core/md_compat.c',
  'src/core/md_interrupt.c',
  'src/core/md_time.c',
  'src/core/perf.c',
  'src/core/agent.c',
  'src/core/action.c',
  'src/core/fips_addr.c',
  'src/core/fips_control.c',
  'src/core/fips_embed.c',
  'src/core/fips_node_key.c',
  'src/core/signer.c',
  'src/core/capture.c',
  'src/core/encode.c',
  'src/core/encoder_chain.c',
  'src/core/encode_openh264.c',
    'src/core/bitrate_ctrl.c',
    'src/core/decode.c',
  'src/core/a11y.c',
  'src/core/a11y_query.c',
  'src/core/a11y_snapshot.c',
  'src/core/input.c',
  'src/core/session.c',
  'src/core/capability_policy.c',
  'src/core/quality.c',
  'src/core/clipboard.c',
  'src/core/host_access.c',
  'src/core/management_ipc.c',
  'src/core/jsonrpc.c',
  'src/core/mcp_server.c',
  'src/core/mcp_context.c',
  'src/core/mcp_tools.c',
  'src/core/mcp_computer_schema.c',
  'src/core/mcp_computer_observe.c',
  'src/core/mcp_stdio.c',
  'src/core/mcp_resources.c',
  'src/core/mcp_bridge.c',
  'src/core/mcp_http.c',
  'src/core/nostr.c',
  'src/core/host_presence.c',
  'src/core/discovery_http.c',
  'src/core/identity_resolver.c',
  'src/core/relay_plan.c',
  'src/core/relay_check.c',
  'src/core/session_log.c',
  'src/core/packet.c',
  'src/core/feature_wire.c',
  'src/core/send_queue.c',
  'src/core/stream.c',
  'src/core/secrets.c',
)

# ── Signer accounts + OS credential storage (independent of signer discovery) ──
core_sources += files(
  'src/core/accounts.c',
  'src/core/nip46_pair.c',
  'src/core/accounts_signer.c',
  'src/core/managed_store.c',
  'src/core/managed_store_controller.c',
  'src/core/managed_launch.c',
  'src/core/credential_store.c',
  'src/core/credential_store_secret_service.c',
  'src/core/credential_store_keychain.c',
  'src/core/credential_store_windows.c',
  'src/core/win_private.c',
)
accounts_c_args = []
storage_c_args = []
if get_option('storage_profile') == 'native'
  storage_c_args += '-DMD_STORAGE_NATIVE'
endif
if host_os == 'linux'
  core_deps += dependency('libsecret-1', version : '>=0.20')
  accounts_c_args += '-DMD_HAVE_LIBSECRET'
elif host_os == 'darwin'
  core_deps += dependency('appleframeworks', modules : ['Security', 'CoreFoundation'])
elif host_os == 'windows'
  core_deps += cc.find_library('crypt32', required : true)
endif

if enable_nip55l
  core_sources += files('src/core/signer_nip55l.c')
endif

# Append platform HAL backend sources
if host_os == 'darwin'
  core_sources += files('src/core/clipboard_macos.m', 'src/core/managed_launch_spawn_macos.c',
    'src/core/encode_videotoolbox.c')
elif host_os == 'windows'
  core_sources += files('src/core/clipboard_windows.c')
  core_deps += cc.find_library('shell32', required : true)
endif
core_sources += platform_hal_sources

mcp_c_args = ['-DMD_MCP_BRIDGE_VERSION="' + meson.project_version() + '"']

# ── Embedded FIPS node (md-yqcl.2) ──────────────────────────────────────────
# nostrc's libfipsnode: a FIPS node inside the process, so the FIPS path needs
# no fipsd daemon, TUN device or privilege. It is found on its own through
# pkg-config, independent of the nostrc discovery above: the library carries
# its own private copies of the nostrc runtime. Without it fips_embed.c
# compiles to stubs and the daemon (TUN) and direct TCP paths are unchanged.
# -Dfips_embedded_link=static takes libfipsnode-static instead: one archive
# with the node and its private runtime, so that a package ships no separate
# node library (md-yqcl.5).
fips_embed_c_args = []
_fips_embed_pc = get_option('fips_embedded_link') == 'static' ? 'libfipsnode-static' : 'libfipsnode'
dep_fipsnode = dependency(_fips_embed_pc, method : 'pkg-config', required : get_option('fips_embedded'))
# Runtime peers (fips_node_peer_add) arrived with ABI 3; an older library is
# treated as absent, or as an error when the option demands the node.
if dep_fipsnode.found() and not meson.get_compiler('c').compiles('''
    #include <fips/node.h>
    #if FIPS_NODE_ABI_VERSION < 3
    #error "too old"
    #endif
    int main(void) { return 0; }''', dependencies : dep_fipsnode, name : 'libfipsnode ABI 3 or newer')
  if get_option('fips_embedded').enabled()
    error('fips_embedded is enabled, but the libfipsnode found is older than ABI 3')
  endif
  warning('libfipsnode is older than ABI 3; building without the embedded FIPS node')
  dep_fipsnode = dependency('', required : false)
endif
if dep_fipsnode.found()
  core_private_deps += dep_fipsnode
  fips_embed_c_args += '-DMD_HAVE_FIPS_EMBED'
endif
summary('embedded FIPS node',
  dep_fipsnode.found() ? _fips_embed_pc + ' ' + dep_fipsnode.version() : 'no (daemon/TUN and direct TCP only)',
  section : 'Transport')

# packaging/windows/stage.py proves the node is linked in from the linker's
# own map, which stripping cannot remove (as for libvterm below).
fips_link_map = host_os == 'windows' and dep_fipsnode.found() and get_option('fips_embedded_link') == 'static'
libmetadesk = shared_library('metadesk', core_sources,
  include_directories : core_inc,
  dependencies : core_deps + core_private_deps,
  c_args : signer_c_args + mcp_c_args + accounts_c_args + fips_embed_c_args + storage_c_args,
  link_args : fips_link_map ? ['-Wl,-Map=' + (meson.current_build_dir() / 'libmetadesk-0.map')] : [],
  install : true,
  install_rpath : _darwin_lib_rpath,
  version : meson.project_version(),
)

dep_metadesk = declare_dependency(
  link_with : libmetadesk,
  include_directories : core_inc,
  dependencies : core_deps,
)

if get_option('manager') and host_os == 'linux'
  subdir('src/manager_shared')
endif

if get_option('macos_manager')
  if host_os != 'darwin'
    error('macos_manager requires macOS')
  endif
  subdir('src/macos_manager')
endif

# GTK remains private to the opt-in Linux companion, never libmetadesk.
if get_option('manager')
  if host_os != 'linux'
    error('metadesk-manager is currently Linux-only')
  endif
  subdir('src/manager')
  glib_relay_fixture = executable('test_glib_relay_store', 'tests/manager_relay_glib.c',
    dependencies : [dep_metadesk, dep_manager_relay_store])
  test('GLib relay store vectors', find_program('python3'),
    args : [files('tests/manager_relay_vectors.py'), glib_relay_fixture])
endif

# ── Signer account tests ────────────────────────────────────────────────────
if host_os == 'linux' or host_os == 'darwin' or host_os == 'windows'
  test_accounts = executable('test_accounts', 'tests/test_accounts.c',
    dependencies : dep_metadesk, c_args : accounts_c_args)
  test('accounts', test_accounts, timeout : 30)
  accounts_python = import('python').find_installation('python3')
  if host_os == 'darwin'
    test('account_keychain', accounts_python, args : [files('tests/run_account_keychain.py'), test_accounts],
      timeout : 30, is_parallel : false)
    node_key_native_test = ['keychain', files('tests/run_account_keychain.py')]
  elif host_os == 'linux'
    accounts_dbus = find_program('dbus-run-session', required : false)
    accounts_keyring = find_program('gnome-keyring-daemon', required : false)
    if accounts_dbus.found() and accounts_keyring.found()
      test('account_secret_service', accounts_python,
        args : [files('tests/test_account_keyring.py'), test_accounts], timeout : 45)
      node_key_native_test = ['Secret Service', files('tests/test_account_keyring.py')]
    else
      message('Private account Secret Service test unavailable: install dbus-run-session and gnome-keyring-daemon')
    endif
  endif
endif

if host_os == 'windows'
  test_win_security = executable('test_win_security', 'tests/test_win_security.c', dependencies : dep_metadesk)
  test('Windows native private storage + DPAPI', test_win_security, timeout : 30)
  executable('test_win_tls_trust', 'tests/test_win_tls_trust.c',
    dependencies : [dep_metadesk, dep_ssl, dep_crypto, dep_curl, dependency('libwebsockets')],
    build_by_default : false)
endif

# ── metadesk-host ───────────────────────────────────────────────────────────
# Explicit OpenH264 fetcher only; encoder startup has no downloader.
dep_oh_fetch = [dep_curl, dependency('openssl'), cc.find_library('bz2')]
if host_os == 'windows'
  dep_oh_fetch += cc.find_library('advapi32')
endif
capture_surface_deps = host_os == 'darwin' ? [
  dep_yuv, dependency('appleframeworks', modules : ['CoreVideo']),
] : []
host_sources = files('src/core/encode_openh264_fetch.c', 'src/host/main.c', 'src/host/capture_cli.c', 'src/host/account_cli.c',
  'src/host/mcp_nostr_acl.c', 'src/host/mcp_proxy.c',
  'src/host/capture_sync.c', 'src/host/capture_owner.c', 'src/host/mcp_capture.c', 'src/host/lifecycle.c',
  'src/host/host_services.c', 'src/host/instance_lock.c')
host_files_sources = []
host_files_deps = []
host_files_test_sources = []
if host_os == 'windows'
  host_files_sources = files('src/host/host_files.c', 'src/host/file_root_win32.c')
  host_files_test_sources = files('src/host/instance_lock.c')
  host_files_deps = [cc.find_library('advapi32')]
elif host_os == 'linux' or host_os == 'darwin'
  host_files_sources = files('src/host/host_files.c', 'src/host/file_root_posix.c')
endif
if host_files_sources.length() > 0
  host_sources += host_files_sources + files('src/host/file_mcp.c')
  test_host_files = executable('test_host_files', host_files_sources + host_files_test_sources + files('tests/test_host_files.c'),
    c_args : ['-DHOST_FILES_TEST'], dependencies : [dep_metadesk, dep_crypto, dep_threads] + host_files_deps)
  test('host files', test_host_files, timeout : 30, workdir : meson.current_build_dir())
  test_file_security = executable('test_file_security',
    host_files_sources + host_files_test_sources + files('tests/test_file_security.c'),
    c_args : ['-DHOST_FILES_TEST'], dependencies : [dep_metadesk, dep_crypto, dep_threads] + host_files_deps)
  test('file transfer security', test_file_security, timeout : 60, workdir : meson.current_build_dir())
  test('host file root refusal reasons', executable('test_file_root_reasons',
    host_files_sources + host_files_test_sources + files('tests/test_file_root_reasons.c'),
    c_args : ['-DHOST_FILES_TEST'], dependencies : [dep_metadesk, dep_crypto, dep_threads] + host_files_deps),
    timeout : 30, workdir : meson.current_build_dir())
endif
# This unit test isolates the production lock via its normal runtime settings.
# On macOS, test_cohost.py covers contention using the fixture-only override.
if host_os == 'windows' or host_os == 'linux'
  test('capability host instance lock', executable('test_instance_lock',
    files('tests/test_instance_lock.c', 'src/host/instance_lock.c'),
    include_directories : core_inc, dependencies : host_files_deps))
endif
host_includes = [core_inc]
host_c_args = []
host_deps = [dep_metadesk] + dep_oh_fetch
vterm_dep = dependency('vterm', version : '>=0.3.3', required : get_option('shell'))
pty_posix_sources = []
pty_posix_args = []
pty_posix_deps = []
if vterm_dep.found() and (host_os == 'linux' or host_os == 'darwin')
  pty_posix_sources = files('src/host/pty_launcher_posix.c')
  pty_posix_args = ['-DHAVE_PTY_POSIX']
  if host_os == 'linux'
    pty_posix_deps += cc.find_library('util')
    pty_systemd = dependency('libsystemd', required : false)
    if pty_systemd.found()
      pty_posix_args += '-DHAVE_PTY_SYSTEMD'
      pty_posix_deps += pty_systemd
    endif
  endif
endif
host_sources += pty_posix_sources
host_c_args += pty_posix_args
host_deps += pty_posix_deps
if vterm_dep.found()
  host_sources += files('src/host/host_pty.c')
  if host_os == 'windows'
    host_sources += files('src/host/pty_conpty.cpp')
  endif
  host_deps += vterm_dep
  host_c_args += '-DHAVE_HOST_PTY'
endif
dep_png = dependency('libpng', required : get_option('screenshot'))
screenshot_host_sources = []
screenshot_host_args = []
screenshot_host_deps = []
screenshot_test_args = []
local_computer_platform_sources = []
local_computer_platform_deps = []
if dep_png.found()
  screenshot_host_sources = files('src/host/host_screenshot.c', 'src/host/screenshot_service.c',
    'src/host/host_computer.c', 'src/host/local_computer.c')
  if host_os == 'darwin'
    local_computer_platform_sources = files('src/host/local_computer_macos.m')
    local_computer_platform_deps = [dependency('appleframeworks', modules : ['AppKit', 'ApplicationServices', 'Carbon'])]
  else
    local_computer_platform_sources = files('src/host/local_computer_unsupported.c')
  endif
  screenshot_host_args = ['-DMD_HAVE_SCREENSHOT']
  screenshot_host_deps = [dep_png]
  screenshot_test_args = ['--screenshot']
endif
host_sources += screenshot_host_sources + local_computer_platform_sources
host_c_args += screenshot_host_args
host_deps += screenshot_host_deps + capture_surface_deps + local_computer_platform_deps

screenshot_fixture_sources = files('tests/screenshot_capture_fixture.c', 'src/core/capture.c',
  'src/host/capture_owner.c', 'src/host/host_services.c') + screenshot_host_sources
# host_files.c on Windows needs instance_lock.c's per-user recovery lease.
screenshot_fixture_sources += host_files_sources + host_files_test_sources

audio_opt = get_option('audio')
audio_found = false
if not audio_opt.disabled()
  dep_opus = dependency('opus', required : audio_opt)
  dep_ogg = dependency('ogg', required : audio_opt)
  # swr_alloc_set_opts2 and AVChannelLayout.
  dep_swr = dependency('libswresample', required : false)
  dep_swr_avutil = dependency('libavutil', required : false)
  swr_found = dep_swr.found() and dep_swr_avutil.found()
  if swr_found
    swr_found = cc.has_function('swr_alloc_set_opts2',
      prefix : '#include <libswresample/swresample.h>', dependencies : [dep_swr, dep_swr_avutil])
  endif
  dep_speexdsp = dependency('speexdsp', required : false)
  audio_found = dep_opus.found() and dep_ogg.found() and (swr_found or dep_speexdsp.found())
  if audio_opt.enabled() and not audio_found
    error('Host audio requires opus, ogg and either libswresample + libavutil or speexdsp')
  endif
endif
if audio_found
  audio_sources = files('src/host/host_audio.c', 'src/host/audio_clip.c', 'src/host/audio_resampler.c',
    'src/host/mcp_audio.c')
  audio_deps = [dep_opus, dep_ogg, cc.find_library('m', required : false)]
  audio_args = ['-DMD_HAVE_HOST_AUDIO']
  if swr_found
    audio_deps += [dep_swr, dep_swr_avutil]
    audio_args += ['-DMD_AUDIO_HAVE_SWR']
  endif
  if dep_speexdsp.found()
    audio_deps += [dep_speexdsp]
    audio_args += ['-DMD_AUDIO_HAVE_SPEEX']
  endif
  if host_os == 'windows'
    host_sources += files('src/host/audio_wasapi.cpp', 'src/host/audio_wasapi_host.c')
    wasapi_deps = [cc.find_library('ole32'), cc.find_library('uuid'),
      cc.find_library('ksuser'), cc.find_library('wtsapi32'), cc.find_library('user32')]
    host_deps += wasapi_deps
    host_c_args += '-DMD_HAVE_WASAPI'
    test_wasapi = executable('test_audio_wasapi',
      files('tests/test_audio_wasapi.cpp', 'src/host/audio_wasapi.cpp'),
      include_directories : include_directories('src/host'), dependencies : wasapi_deps)
    test('WASAPI packet PCM', test_wasapi)
    # Plays a tone on the default render endpoint; skips unless MD_TEST_WASAPI_LIVE=1.
    test('WASAPI live loopback (opt-in)', test_wasapi, args : ['--live'], timeout : 60)
  endif
  host_sources += audio_sources
  host_deps += audio_deps
  host_c_args += audio_args

  if host_os == 'linux'
    # The audio adapter is optional; the Linux video HAL independently
    # requires PipeWire.
    dep_audio_pipewire = dependency('libpipewire-0.3', version : '>=0.3.65', required : false)
    if dep_audio_pipewire.found()
      host_sources += files('src/host/audio_pipewire.c')
      host_deps += dep_audio_pipewire
      host_c_args += '-DMD_HAVE_AUDIO_PIPEWIRE'
    endif
  endif

  audio_inc = [core_inc, include_directories('src/host')]
  audio_benchmark = executable('bench_audio_resampler',
    files('tests/bench_audio_resampler.c', 'src/host/audio_resampler.c', 'src/core/md_time.c'),
    include_directories : audio_inc, dependencies : audio_deps + [dep_threads],
    c_args : audio_args + cc.get_supported_arguments('-O2'), build_by_default : false)
  benchmark('audio resampler comparison', audio_benchmark)
endif

# Headless host access administration (md-pss).
host_sources += files('src/host/access_cli.c')

if host_os == 'windows'
  host_sources += import('windows').compile_resources('tools/win/metadesk.rc',
    include_directories : include_directories('tools/win'),
    depend_files : files('tools/win/metadesk.manifest'))
endif

# packaging/windows/stage.py proves libvterm is static from the linker's own
# map, which stripping cannot remove (md-enae).
vterm_link_map = host_os == 'windows' and vterm_dep.found()
metadesk_host = executable('metadesk-host', host_sources,
  include_directories : host_includes,
  dependencies : host_deps,
  c_args : host_c_args,
  link_args : vterm_link_map ? ['-Wl,-Map=' + (meson.current_build_dir() / 'metadesk-host.map')] : [],
  install : true,
  install_rpath : _product_exe_rpath,
)

if host_os == 'linux' or host_os == 'darwin'
  test('shipped host excludes fixture lock override', accounts_python,
    args : ['-c', 'import pathlib, sys; assert b"MD_TEST_INSTANCE_LOCK_DIR" not in pathlib.Path(sys.argv[1]).read_bytes()',
            metadesk_host])
  test('account_cli', accounts_python,
    args : [files('tests/test_account_cli.py'), metadesk_host], timeout : 30)
endif

# Headless access CLI private relay/real signer contracts (md-pss).
if host_os == 'linux' or host_os == 'darwin'
  access_signer_fixture = executable('access_signer_fixture',
    'tests/access_signer_fixture.c', dependencies : [dep_metadesk])
  test('access_cli arguments', accounts_python,
    args : [files('tests/test_access_cli.py'), metadesk_host, access_signer_fixture, '--syntax-only'],
    timeout : 30)
  if get_option('signer_nip5f')
    if get_option('manager') and host_os == 'linux' and manager_dbus.found() and manager_xvfb.found()
      manager_hosts_test = executable('test_manager_hosts', 'tests/test_manager_hosts.c', dependencies : dep_manager_ui,
        link_args : ['-Wl,--wrap=md_identity_resolve', '-Wl,--wrap=md_manager_launch_start', '-Wl,--wrap=md_store_controller_start', '-Wl,--wrap=md_store_controller_read'])
      manager_xdotool = find_program('xdotool', required : false)
      if manager_xdotool.found()
        test('manager-hosts-offline', manager_python,
          args : [files('tests/run_manager_ui.py'), manager_dbus.full_path(), manager_xvfb.full_path(),
                  manager_python.full_path(), files('tests/test_manager_hosts.py'), manager_hosts_test,
                  access_signer_fixture], suite : 'manager', timeout : 60)
      else
        message('Skipping manager-hosts-offline: native keyboard test requires xdotool')
      endif
    endif
    test('access_cli private relay', accounts_python,
      args : [files('tests/test_access_cli.py'), metadesk_host, access_signer_fixture],
      timeout : 120)
    test('access migration private relay', accounts_python,
      args : [files('tests/test_access_cli.py'), metadesk_host, access_signer_fixture, '--migration-only'],
      timeout : 120)
    # md-ah9.14/md-ah9.3: real mcp-proxy <-> NIP-98 MCP HTTP + live host allowlist.
    # File tools (W3.3) always; the screenshot stand-in when libpng is present.
    proxy_fixture_sources = files('tests/mcp_proxy_host_fixture.c', 'src/host/mcp_nostr_acl.c',
      'src/host/file_mcp.c') + screenshot_fixture_sources
    proxy_fixture_deps = [dep_metadesk] + screenshot_host_deps + capture_surface_deps
    proxy_fixture_args = screenshot_host_args + ['-UMD_HAVE_PORTAL_INPUT', '-DHOST_FILES_TEST']
    mcp_proxy_host_fixture = executable('mcp_proxy_host_fixture', proxy_fixture_sources,
      include_directories : [core_inc, include_directories('src/host')],
      dependencies : proxy_fixture_deps, c_args : proxy_fixture_args)
    test('mcp-proxy NIP-98 e2e private relay', accounts_python,
      args : [files('tests/test_mcp_proxy.py'), metadesk_host, mcp_proxy_host_fixture,
              access_signer_fixture] + screenshot_test_args,
      timeout : 120)
  endif
endif

# Full-process session fixture; never installed (md-pss, md-oht6).
if enable_nip46 and (host_os == 'linux' or host_os == 'windows')
  access_bunker_fixture = executable('access_bunker_fixture',
    'tests/access_bunker_fixture.c', dependencies : [dep_metadesk])
endif

client_audio_sources = []
client_audio_deps = []
client_audio_args = []
if enable_client and not audio_opt.disabled() and dep_opus.found()
  client_audio_sources = files('src/client/audio_playback.c')
  client_audio_deps = [dep_opus]
  client_audio_args = ['-DMD_HAVE_CLIENT_AUDIO']
  test_audio_playback = executable('test_audio_playback',
    files('tests/test_audio_playback.c') + client_audio_sources,
    c_args : ['-DMD_AUDIO_CALLBACK_FIXTURE'],
    include_directories : [core_inc, include_directories('src/client'), include_directories('tests')],
    dependencies : [dep_metadesk, dep_sdl2] + client_audio_deps)
  test('client deterministic audio and A/V playout', test_audio_playback)
endif

# ── metadesk-client (human video client) ────────────────────────────────────
if enable_client
  file_action_deps = []
  if host_os == 'darwin'
    file_picker = 'src/client/file_picker_macos.m'
    file_action_deps += dependency('appleframeworks', modules : ['AppKit'])
  elif host_os == 'linux'
    file_picker = 'src/client/file_picker_linux.c'
    file_action_deps += dep_desktop_gio
  else
    file_picker = 'src/client/file_picker_windows.c'
    file_action_deps += [
      cc.find_library('ole32'),
      cc.find_library('advapi32'),
      cc.find_library('uuid'),
    ]
  endif
  # Everything but main.c, which tests/viewer_stream_fixture.c includes.
  client_support_sources = files(
    'src/client/clipboard_files.c',
    'src/client/file_actions.c',
    'src/client/file_picker.c',
    file_picker,
    'src/client/viewer_files.c',
    'src/client/viewer_input.c',
    'src/client/viewer_screenshot.c',
    'src/client/rates.c',
    'src/client/render.c',
    'src/client/ui.cpp',
    'src/client/overlay_font.cpp',
  )
  client_sources = client_support_sources + files('src/client/main.c')
  terminal_sources = []
  terminal_deps = []
  terminal_args = []
  if vterm_dep.found()
    terminal_sources = files('src/client/terminal_protocol.c', 'src/client/terminal_view.cpp')
    terminal_deps = [vterm_dep]
    terminal_args = ['-DMD_HAVE_VIEWER_TERMINAL']
  endif
  metadesk_client = executable('metadesk-client', client_sources + client_audio_sources + terminal_sources,
    c_args : client_audio_args + terminal_args, cpp_args : terminal_args,
    include_directories : [core_inc],
    dependencies : [dep_metadesk, dep_sdl2, dep_imgui] + file_action_deps + client_audio_deps + terminal_deps,
    link_args : vterm_link_map ? ['-Wl,-Map=' + (meson.current_build_dir() / 'metadesk-client.map')] : [],
    install : true,
    install_rpath : _product_exe_rpath,
  )
endif

if host_os == 'linux' or host_os == 'darwin'
  test_account_startup = executable('test_account_startup',
    'tests/test_account_startup.c', dependencies : dep_metadesk,
    c_args : signer_c_args)
  startup_args = [files('tests/account_startup_fixture.py'), test_account_startup, metadesk_host]
  if enable_client
    startup_args += [metadesk_client]
  endif
  if enable_nip5f
    startup_args += ['--nip5f']
  endif
  test('account startup roles + private relay restore', accounts_python,
    args : startup_args, timeout : 120)
endif

if enable_client
  test_file_actions = executable('test_file_actions',
    files('tests/test_file_actions.c', 'src/client/file_actions.c', 'src/client/file_picker.c'),
    include_directories : include_directories('src/client'),
    dependencies : file_action_deps, c_args : ['-DMD_FILE_ACTIONS_TEST'])
  test('client staged save', test_file_actions)
  # The native picker adapters against fakes behind MD_FILE_PICKER_TEST
  # seams: a recording NSOpenPanel, a fake portal on a private test bus, a
  # fake IFileDialog. No dialog opens and the desktop session is untouched.
  picker_test_args = ['-DMD_FILE_PICKER_TEST']
  if host_os == 'darwin'
    picker_test_sources = files('tests/test_file_picker_macos.m', 'src/client/file_picker_macos.m',
                                'src/client/file_picker.c')
  elif host_os == 'linux'
    picker_test_sources = files('tests/test_file_picker_linux.c', 'src/client/file_picker_linux.c')
  else
    picker_test_sources = files('tests/test_file_picker_windows.c', 'src/client/file_picker_windows.c')
  endif
  test_file_picker = executable('test_file_picker', picker_test_sources,
    include_directories : include_directories('src/client'),
    dependencies : file_action_deps, c_args : picker_test_args, objc_args : picker_test_args)
  test('client file picker adapters', test_file_picker, timeout : 60)
endif

# Renderer selection plan: probed drivers skipped, GLES2 then software (md-rnc).
if enable_client
  test_render_select = executable('test_render_select',
    files('tests/test_render_select.c', 'src/client/render.c'),
    include_directories : [core_inc, include_directories('src/client')],
    dependencies : [dep_metadesk, dep_sdl2])
  test('client render driver selection', test_render_select)
  test_video_geometry = executable('test_video_geometry', 'tests/test_video_geometry.c',
    include_directories : [core_inc, include_directories('src/client'), include_directories('tests')])
  test('client video fit and input geometry', test_video_geometry)
  if get_option('tools')
    executable('render_probe', files('tools/e2e/render-probe.c', 'src/client/render.c'),
      include_directories : [core_inc, include_directories('src/client'), include_directories('tests')],
      dependencies : [dep_metadesk, dep_sdl2])
  endif
  test_client_session = executable('test_client_session',
    files('tests/test_client_session.c', 'src/client/viewer_input.c', 'src/client/rates.c',
          'src/client/viewer_screenshot.c', 'src/client/file_actions.c', 'src/client/clipboard_files.c',
          'src/client/viewer_files.c', 'src/client/file_picker.c', file_picker,
          'src/client/render.c', 'src/client/ui.cpp', 'src/client/overlay_font.cpp') +
          client_audio_sources + terminal_sources,
    c_args : client_audio_args + terminal_args, cpp_args : terminal_args,
    include_directories : [core_inc, include_directories('src/client')],
    dependencies : [dep_metadesk, dep_sdl2, dep_imgui] + file_action_deps + client_audio_deps + terminal_deps)
  test('client session refusal', test_client_session)
  test_overlay_glyphs = executable('test_overlay_glyphs',
    files('tests/test_overlay_glyphs.cpp', 'src/client/overlay_font.cpp'),
    include_directories : include_directories('src/client'), dependencies : [dep_imgui])
  test('overlay strings have font glyphs', test_overlay_glyphs,
    args : client_sources + client_audio_sources + terminal_sources)
endif

# Client process contracts without a TTY or display (md-rk4, md-33e).
if enable_client and (host_os == 'linux' or host_os == 'darwin')
  test('client startup: piped stdout + GUI display fail-closed', accounts_python,
    args : [files('tests/test_client_startup.py'), metadesk_client], timeout : 60)
endif

if enable_client and host_os == 'linux'
  test('client private managed launch', accounts_python,
    args : [files('tests/test_managed_launch.py'), metadesk_client, '--switch-seam', test_client_session],
    env : ['MD_TEST_FIPS_NODE=' + (dep_fipsnode.found() ? '1' : '0')], timeout : 45)
endif

if host_os == 'linux' or host_os == 'darwin'
  test_managed_launch_fips = executable('test_managed_launch_fips', files('tests/test_managed_launch_fips.c'),
    include_directories : core_inc, dependencies : dep_metadesk)
  test('managed launch FIPS preferences', test_managed_launch_fips)
endif

if host_os == 'darwin'
  test_launch_spawn = executable('test_launch_spawn_macos', files('tests/test_launch_spawn_macos.c'),
    include_directories : core_inc, dependencies : dep_metadesk)
  test('macOS managed launch spawn', test_launch_spawn)
  if enable_client
    test('macOS client private managed launch', accounts_python,
      args : [files('tests/test_managed_launch_macos.py'), metadesk_client,
              dep_fipsnode.found() ? 'node' : 'no-node'], timeout : 35)
  endif
endif

if enable_client and host_os == 'linux'
  launch_xvfb = find_program('xvfb-run', required : false)
  launch_dbus = find_program('dbus-run-session', required : false)
  if enable_nip5f and launch_xvfb.found() and launch_dbus.found()
    test('client managed launch cancellation with private display', accounts_python,
      args : [files('tests/run_manager_ui.py'), launch_dbus.full_path(), launch_xvfb.full_path(),
              accounts_python.full_path(), files('tests/test_managed_launch.py'), metadesk_client,
              access_signer_fixture],
      env : ['MD_TEST_FIPS_NODE=' + (dep_fipsnode.found() ? '1' : '0')], timeout : 45)
  endif
endif

# Opt-in private-keyring + disposable-netns end-to-end access/session gate (md-pss).
if enable_nip46 and enable_client and host_os == 'linux'
  test('access session e2e', accounts_python,
    args : [files('tests/access_session_e2e.py'), metadesk_host, metadesk_client, access_bunker_fixture],
    timeout : 200)
endif

test_client_rates = executable('test_client_rates',
  files('tests/test_client_rates.c', 'src/client/rates.c'),
  include_directories : [core_inc, include_directories('src/client')],
)
test('client sliding-window rates', test_client_rates)

# ── Tests ───────────────────────────────────────────────────────────────────
# Windows has no rpath, and Meson's test PATH lists external DLL directories
# in no fixed order (only for the test's own executable, not for the ones a
# Python test spawns), so MSYS2's stock FFmpeg can shadow the private build
# the tests linked (md-pwiz) and a build-tree nostr-json is not found at all.
# The loader searches the executable's directory first: copy them there.
ffmpeg_test_runtime = []
ffmpeg_test_dlls = []
ffmpeg_test_deps = []
ffmpeg_test_args = []
if host_os == 'windows'
  _ffmpeg_libs = [['avcodec', dep_avcodec], ['avutil', dep_avutil]]
  if get_variable('swr_found', false)
    _ffmpeg_libs += [['swresample', dep_swr]]
  endif
  foreach _lib : _ffmpeg_libs
    if _lib[1].type_name() == 'pkgconfig'
      _dll = fs.parent(_lib[1].get_variable(pkgconfig : 'libdir')) / 'bin' / '@0@-@1@.dll'.format(
        _lib[0], _lib[1].version().split('.')[0])
      if fs.is_file(_dll)
        ffmpeg_test_runtime += fs.copyfile(_dll)
        ffmpeg_test_dlls += _dll
        ffmpeg_test_deps += _lib[1]
        ffmpeg_test_args += '-DMD_TEST_' + _lib[0].to_upper()
      endif
    endif
  endforeach
  _json_dll = _nostrc_build / 'libjson' / 'libnostr-json.dll'
  if _nostrc_mode == 'build-tree' and fs.is_file(_json_dll)
    fs.copyfile(_json_dll)
  endif
  if ffmpeg_test_dlls.length() > 0
    test_ffmpeg_runtime = executable('test_ffmpeg_runtime_win', 'tests/test_ffmpeg_runtime_win.c',
      include_directories : core_inc, dependencies : ffmpeg_test_deps,
      c_args : ffmpeg_test_args)
    test('Windows tests load the linked FFmpeg runtime', test_ffmpeg_runtime,
      args : ffmpeg_test_dlls, depends : ffmpeg_test_runtime, timeout : 15)
  endif
endif

test_packet = executable('test_packet',
  files('tests/test_packet.c'),
  dependencies : [dep_metadesk],
)
test('packet round-trip', test_packet)

test_feature_wire = executable('test_feature_wire',
  files('tests/test_feature_wire.c'),
  dependencies : [dep_metadesk],
)
test('feature wire validation', test_feature_wire)

# W1.5 fuzz targets: seeded, bounded corpus + mutation run in every build.
feature_fuzz_sources = files('tests/fuzz/feature_fuzz.c')
test('feature wire fuzz (deterministic)', executable('test_feature_fuzz',
  feature_fuzz_sources + files('tests/test_feature_fuzz.c'),
  include_directories : include_directories('tests'), dependencies : [dep_metadesk]),
  timeout : 120)
# libFuzzer entry points (off by default). The wire code is compiled into each
# target so it carries coverage instrumentation. Seed with:
#   test_feature_fuzz --write-corpus CORPUS && fuzz_feature_flow CORPUS/flow
if get_option('fuzz')
  fuzz_probe = '''#include <stddef.h>
#include <stdint.h>
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) { (void)d; (void)n; return 0; }'''
  fuzz_args = ['-fsanitize=fuzzer,address,undefined', '-fno-omit-frame-pointer']
  if cc.get_id() != 'clang' or not cc.links(fuzz_probe, args : fuzz_args, name : 'libFuzzer with ASan/UBSan')
    error('-Dfuzz=true needs clang with libFuzzer, ASan and UBSan runtimes')
  endif
  foreach target : ['envelope', 'json', 'flow']
    executable('fuzz_feature_' + target,
      feature_fuzz_sources + files('tests/fuzz/libfuzzer_entry.c', 'src/core/feature_wire.c'),
      c_args : fuzz_args + ['-DMD_FUZZ_TARGET=md_fuzz_feature_' + target],
      link_args : fuzz_args, include_directories : core_inc,
      dependencies : [dep_cjson, cc.find_library('m', required : false)])
  endforeach
endif

test_atspi = executable('test_atspi',
  files('tests/test_atspi.c'),
  dependencies : [dep_metadesk],
)
test('a11y tree serialisation', test_atspi)
test('a11y desktop access logs status changes once', executable('test_desktop_access_log',
  files('tests/test_desktop_access_log.c'), dependencies : [dep_metadesk]))
test('a11y desktop access lease survives a request burst', executable('test_desktop_access_grace',
  files('tests/test_desktop_access_grace.c'), dependencies : [dep_metadesk]))
if host_machine.system() == 'linux'
  test_desktop_access = executable('test_desktop_access', files('tests/test_desktop_access.c'),
    dependencies : [dep_metadesk])
  test('a11y desktop access lease', find_program('python3'),
    args : [files('tests/test_desktop_access.py'), test_desktop_access], timeout : 45)
  atspi_action_reply_fixture = executable('atspi_action_reply_fixture',
    files('tests/atspi_action_reply_fixture.c'), dependencies : [dep_metadesk])
  test('a11y GTK3 and GTK4 Wayland action replies (opt-in)', find_program('python3'),
    args : [files('tests/test_atspi_action_reply.py'), atspi_action_reply_fixture], timeout : 75)
  test('MCP HTTP authorised desktop accessibility lease', find_program('python3'),
    args : [files('tests/test_mcp_http_access.py'), metadesk_host], timeout : 40)
  test('MCP feature tools without AT-SPI private bus', find_program('python3'),
    args : [files('tests/test_mcp_without_a11y.py'), metadesk_host], timeout : 60)
  test('a11y late GTK application registration', find_program('python3'),
    args : [files('tests/test_atspi_late.py'), metadesk_host], timeout : 30)
  test_atspi_hit = executable('test_atspi_hit', files('tests/test_atspi_hit.c'),
    dependencies : [dep_metadesk])
  test('AT-SPI native hit adapter', test_atspi_hit)
  test('a11y private bus loss', test_atspi,
    args : ['--private-bus-loss', metadesk_host.full_path()],
    env : {'G_DEBUG' : 'fatal-criticals'},
    depends : metadesk_host,
    timeout : 45,
  )
endif

# Live-backend checks hang/fail without an a11y bus or AX permission, so
# they are opt-in: configure with -Dlive_tests=true, run via
# `meson test --suite live`.
if get_option('live_tests')
  test('a11y live backend', test_atspi,
    env : {'MD_A11Y_LIVE_TESTS' : '1'},
    suite : 'live',
    # Cold AX/AT-SPI full-desktop walks take minutes on busy machines
    # (one IPC round-trip cluster per node) — not a hang.
    timeout : 300,
  )
endif

test_nostr = executable('test_nostr',
  files('tests/test_nostr.c'),
  dependencies : [dep_metadesk],
)
# TSan needs instrumented nostrc + nsync to see their synchronization.
# No race suppressions: see docs/testing-sanitizers.md (md-d9tj).
nostr_test_env = environment({'PYTHONDONTWRITEBYTECODE' : '1'})
if '@0@'.format(get_option('b_sanitize')).contains('thread')
  _nostrc_tsan = false
  if _nostrc_build != '' and fs.exists(_nostrc_build / 'CMakeCache.txt')
    foreach _line : fs.read(_nostrc_build / 'CMakeCache.txt').split('\n')
      if _line.startswith('CMAKE_C_FLAGS') and _line.contains('-fsanitize=thread')
        _nostrc_tsan = true
      endif
    endforeach
  endif
  if _nostrc_tsan
    nostr_test_env.prepend('TSAN_OPTIONS', 'halt_on_error=1', separator : ':')
  else
    warning('TSan: nostrc is not instrumented; missing nsync synchronization ' +
      'can produce false positives. Instrument nostrc and nsync as described ' +
      'in docs/testing-sanitizers.md before interpreting race reports.')
  endif
endif
test('nostr NIP-44', test_nostr, env : nostr_test_env)
foreach name : ['identity_resolver', 'relay_plan']
  test(name, executable('test_' + name, 'tests/test_' + name + '.c',
    dependencies : dep_metadesk))
endforeach
if host_os != 'windows'
  test_relay_check = executable('test_relay_check', 'tests/test_relay_check.c',
    dependencies : dep_metadesk)
  test('manager relay check', test_relay_check, timeout : 30)
  test('manager relay check against loopback relays', find_program('python3'),
    args : [files('tests/relay_check_fixture.py'), test_relay_check], timeout : 120)
  test_relay_dial = executable('test_relay_dial',
    files('tests/test_relay_dial.c', 'src/core/discovery_http.c', 'src/core/relay_plan.c'),
    c_args : ['-Dgetaddrinfo=md_test_getaddrinfo'], dependencies : dep_metadesk)
  test('nostr discovered relay dial policy and backoff', test_relay_dial, timeout : 20)
endif
test('nostr ACL and AUTH private relays', find_program('python3'),
  args : [files('tests/nostr_acl_fixture.py'), test_nostr],
  env : nostr_test_env, timeout : 120,
)
test_nostr_routes = executable('test_nostr_routes', 'tests/test_nostr_routes.c',
  dependencies : dep_metadesk)
test('nostr routed bridge private relays', find_program('python3'),
  args : [files('tests/nostr_routes_fixture.py'), test_nostr_routes],
  env : nostr_test_env, timeout : 65)

test('nostr ACL silent relay deadline', find_program('python3'),
  args : [files('tests/nostr_acl_fixture.py'), test_nostr, '--silent-relay'],
  env : nostr_test_env, timeout : 20,
)

test_encode = executable('test_encode',
  files('tests/test_encode.c'),
  dependencies : [dep_metadesk] + capture_surface_deps,
)
test('encode/decode round-trip', test_encode)

test_encoder_chain = executable('test_encoder_chain',
  files('tests/test_encoder_chain.c', 'src/core/encoder_chain.c'),
  include_directories : core_inc)
test('encoder chain policy', test_encoder_chain)
fake_openh264 = shared_library('fake_openh264', 'tests/fake_openh264.c',
  include_directories : core_inc, install : false)
test_encoder_loader = executable('test_encoder_loader', 'tests/test_encoder_loader.c',
  dependencies : dep_metadesk)
test('OpenH264 rejects incompatible ABI', test_encoder_loader, args : [fake_openh264.full_path()])
foreach rejected : [['unvetted_build', '2,7,0,2611'], ['older_layout', '2,5,1,2501']]
  fake_rejected = shared_library('fake_openh264_' + rejected[0], 'tests/fake_openh264.c',
    include_directories : core_inc, install : false,
    c_args : ['-DMD_FAKE_OPENH264_VERSION=' + rejected[1]])
  test('OpenH264 rejects ' + rejected[0] + ' before create', test_encoder_loader,
    args : [fake_rejected.full_path()])
endforeach
test('OpenH264 rejects missing explicit library', test_encoder_loader)
if host_os != 'windows'
  test('FFmpeg Windows patch wiring (fixtures)', find_program('python3'),
    args : [files('tests/test_ffmpeg_packaging.py')], timeout : 30)
  test('Flatpak file-transfer sandbox', find_program('python3'),
    args : [files('tests/test_flatpak_files.py')], timeout : 30)
endif


# md-ezto/md-pvlj: encoder size + input bounds follow capture restarts.
test_capture_sync = executable('test_capture_sync',
  files('tests/test_capture_sync.c', 'src/host/capture_sync.c'),
  include_directories : [core_inc, include_directories('src/host')],
  dependencies : [dep_metadesk],
)
test('capture geometry sync', test_capture_sync, timeout : 60)

# Exercise the real HAL wrappers with a deterministic, non-desktop backend.
test_capture_owner = executable('test_capture_owner',
  files('tests/test_capture_owner.c', 'src/host/capture_owner.c', 'src/host/mcp_capture.c',
        'src/core/capture.c', 'src/core/md_time.c', 'src/core/perf.c'),
  include_directories : [core_inc, include_directories('src/host')],
  c_args : ['-UMD_HAVE_PORTAL_INPUT'],
  dependencies : [dep_threads, dep_cjson] + capture_surface_deps,
)
test('capture owner generations and idle cache', test_capture_owner)

if audio_found
  audio_native_test_sources = []
  audio_native_test_deps = []
  audio_native_test_args = []
  if host_os == 'linux' and dep_audio_pipewire.found()
    audio_native_test_sources = files('src/host/audio_pipewire.c')
    audio_native_test_deps = [dep_audio_pipewire]
    audio_native_test_args = ['-DMD_HAVE_AUDIO_PIPEWIRE']
  endif
  test_host_audio = executable('test_host_audio', audio_sources + host_files_sources + host_files_test_sources +
    audio_native_test_sources +
    files('tests/test_host_audio.c', 'src/host/capture_owner.c', 'src/host/host_services.c',
          'src/core/capture.c', 'src/core/md_time.c'),
    include_directories : audio_inc,
    c_args : audio_args + audio_native_test_args + ['-UMD_HAVE_PORTAL_INPUT', '-DMD_AUDIO_TEST'],
    dependencies : audio_deps + audio_native_test_deps + [dep_metadesk, dep_threads, dependency('openssl'), dep_cjson] + capture_surface_deps)
  test('host audio PCM, Opus and clip service', test_host_audio)
  if host_os == 'linux' and dep_audio_pipewire.found()
    # Private daemon, session manager and bus; skips (77) without the binaries.
    test('PipeWire live sink capture (private daemon)', find_program('python3'),
      args : ['-B', files('tests/pipewire_live.py'), test_host_audio], timeout : 150)
  endif
endif

if dep_png.found()
  test_screenshot = executable('test_screenshot',
    files('tests/test_screenshot.c', 'src/host/host_screenshot.c',
          'src/host/capture_owner.c', 'src/core/capture.c', 'src/core/md_time.c', 'src/core/perf.c'),
    include_directories : [core_inc, include_directories('src/host')],
    c_args : ['-UMD_HAVE_PORTAL_INPUT'],
    dependencies : [dep_threads, dep_png] + capture_surface_deps,
  )
  test('checked crop and bounded screenshot PNG', test_screenshot)
  test_mcp_screenshot = executable('test_mcp_screenshot',
    files('tests/test_mcp_screenshot.c', 'src/host/mcp_capture.c') + screenshot_fixture_sources,
    include_directories : [core_inc, include_directories('src/host')],
    c_args : ['-UMD_HAVE_PORTAL_INPUT'],
    dependencies : [dep_metadesk, dep_png] + capture_surface_deps)
  test('MCP screenshot adapter', test_mcp_screenshot, timeout : 15)
  test_mcp_computer = executable('test_mcp_computer',
    files('tests/test_mcp_computer.c') + screenshot_fixture_sources,
    include_directories : [core_inc, include_directories('src/host')],
    c_args : ['-UMD_HAVE_PORTAL_INPUT'],
    dependencies : [dep_metadesk, dep_png] + capture_surface_deps)
  test('MCP computer input', test_mcp_computer, timeout : 15)
  test('MCP computer image resources', test_mcp_computer, args : ['--resources'], timeout : 15)
  test_local_computer = executable('test_local_computer',
    files('tests/test_local_computer.c') + screenshot_fixture_sources,
    include_directories : [core_inc, include_directories('src/host')],
    c_args : ['-UMD_HAVE_PORTAL_INPUT'],
    dependencies : [dep_metadesk, dep_png] + capture_surface_deps)
  test('Local computer safety', test_local_computer, timeout : 15)
  test('MCP computer observe', test_mcp_computer, args : ['--observe'], timeout : 15)
endif

test_stream = executable('test_stream',
  files('tests/test_stream.c'),
  dependencies : [dep_metadesk],
)
test('TCP stream transport', test_stream)

# md-5aua: one monotonic clock; on macOS it must not be libnsync's wall time.
test_time = executable('test_time',
  files('tests/test_time.c'),
  dependencies : [dep_metadesk],
)
test('monotonic clock', test_time, timeout : 30)
if host_os == 'darwin'
  _clock_bins = [libmetadesk, metadesk_host, test_time]
  if enable_client
    _clock_bins += [metadesk_client]
  endif
  test('clock_gettime binds to libSystem', find_program('sh'),
    args : ['-c', '''
      nm -m "$1" | grep -q "_clock_gettime (from libSystem)" ||
        { echo "$1: clock_gettime is not imported from libSystem"; exit 1; }
      for f; do
        if nm -m "$f" | grep "_clock_gettime" | grep -q "from libnsync"; then
          echo "$f binds clock_gettime to libnsync's wall-time shim"; exit 1
        fi
      done''', 'sh'] + _clock_bins)
endif

test_input = executable('test_input',
  files('tests/test_input.c') + wayland_test_sources,
  dependencies : [dep_metadesk] + wayland_test_deps,
)
test('input injection', test_input)
# Compile the real selection logic against device-free backend factories.
# Exercise portal choice even on hosts without libei, never native injection.
test_input_selection = executable('test_input_selection',
  files('tests/test_input_selection.c', 'src/core/input.c', 'src/core/log.c'),
  include_directories : core_inc,
  c_args : ['-DMD_HAVE_PORTAL_INPUT'],
  dependencies : [dep_threads],
)
test('input backend selection', test_input_selection)

if host_os == 'linux'
  dep_input_x11 = dependency('x11')
  test_input_desktop = executable('test_input_desktop',
    'tests/test_input_desktop.c', dependencies : [dep_metadesk, dep_input_x11])
  test('input first-key desktop (opt-in)', test_input_desktop, timeout : 180)
  if dep_ei.found()
    dep_eis_test = dependency('libeis-1.0', version : '>=1.2', required : false)
    if dep_eis_test.found()
      test_input_portal = executable('test_input_portal', 'tests/test_input_portal.c',
        dependencies : [dep_metadesk, dep_eis_test, dep_dbus, dependency('xkbcommon')])
      test('input portal private bus + EIS', find_program('python3'),
        args : [files('tests/run_input_portal.py'), test_input_portal], timeout : 30)
    endif
  endif

endif


test_agent = executable('test_agent',
  files('tests/test_agent.c'),
  dependencies : [dep_metadesk],
)
test('agent action handler', test_agent)

test_mcp = executable('test_mcp',
  files('tests/test_mcp.c'),
  dependencies : [dep_metadesk],
)
test('MCP server core', test_mcp)
# Fixture checks need no desktop, model API, or npm downloads. Node 22.18+
# runs the TypeScript sources directly; Python coverage always runs.
computer_adapter_node = find_program('node', version : '>=22.18', required : false)
computer_adapter_args = [files('tools/computer-adapters/tests/run_contracts.py')]
if computer_adapter_node.found()
  computer_adapter_args += ['--node', computer_adapter_node.full_path()]
endif
test('Computer adapter contracts', find_program('python3'), args : computer_adapter_args)
computer_desktop_eval = files('tools/e2e/computer-use/eval.py')
test('Computer use desktop eval self-test', find_program('python3'),
  args : computer_desktop_eval + ['--self-test'])
if get_option('computer_use_eval')
  test('Computer use desktop eval', find_program('python3'),
    args : computer_desktop_eval + ['--host', metadesk_host],
    timeout : 600, is_parallel : false)
endif
test('MCP accessibility queries', test_mcp, args : ['--a11y-queries'])
test_mcp_context = executable('test_mcp_context',
  files('tests/test_mcp_context.c'),
  dependencies : [dep_metadesk],
)
test('MCP contextual dispatch', test_mcp_context, timeout : 15)

if vterm_dep.found() and host_machine.system() != 'windows'
  pty_viewer_sources = []
  pty_viewer_deps = []
  pty_viewer_args = []
  if enable_client
    pty_viewer_sources = files('src/client/terminal_protocol.c', 'src/client/viewer_input.c')
    pty_viewer_deps = [dep_sdl2]
    pty_viewer_args = ['-DMD_HAVE_VIEWER_TERMINAL']
  endif
  test_host_pty = executable('test_host_pty',
    files('tests/test_host_pty.c', 'src/host/host_pty.c', 'src/host/host_services.c',
          'src/host/capture_owner.c', 'src/host/instance_lock.c') + host_files_sources + pty_posix_sources,
    sources : pty_viewer_sources,
    include_directories : include_directories('src/host', 'src/client'),
    dependencies : [dep_metadesk, vterm_dep] + pty_viewer_deps + pty_posix_deps + capture_surface_deps,
    c_args : pty_viewer_args + pty_posix_args,
  )
  test('host PTY service', test_host_pty, timeout : 15)
  test('host PTY metadata-only audit', test_host_pty, args : ['audit'], timeout : 15)
  if pty_posix_sources.length() > 0
    foreach scenario : ['eof', 'stop', 'close', 'revoke', 'host-loss', 'backpressure',
                        'escape', 'escape-fallback']
      test('host PTY POSIX ' + scenario, test_host_pty, args : [scenario], timeout : 90)
    endforeach
  endif
endif
if host_os == 'windows' and vterm_dep.found()
  # Requires a limited interactive desktop session (not a hosted CI service).
  executable('test_pty_conpty', files('tests/test_pty_conpty.cpp', 'src/host/pty_conpty.cpp'),
    include_directories : include_directories('src/host'))
endif


# ── Tools ────────────────────────────────────────────────────────────────────
# Diagnostic utilities (capture_frame, atspi_dump are useful for manual backend
# triage; encode_roundtrip overlaps tests/test_encode.c) — opt-in.
if get_option('tools')
capture_frame = executable('capture_frame',
  files('tools/capture_frame.c'),
  dependencies : [dep_metadesk],
  install : false,
)

encode_roundtrip = executable('encode_roundtrip',
  files('tools/encode_roundtrip.c'),
  dependencies : [dep_metadesk],
  install : false,
)

atspi_dump = executable('atspi_dump',
  files('tools/atspi_dump.c'),
  dependencies : [dep_metadesk],
  install : false,
)
endif

test_fips_addr = executable('test_fips_addr',
  files('tests/test_fips_addr.c'),
  dependencies : [dep_metadesk],
)
test('FIPS address derivation', test_fips_addr)

test_fips_control = executable('test_fips_control',
  files('tests/test_fips_control.c'),
  dependencies : [dep_metadesk, dependency('threads')],
)
test('FIPS control socket client seam', test_fips_control, timeout : 10)

# Two unprivileged processes, each with an embedded node, linked over UDP on
# loopback. Exits 77 (skip) when the build has no embedded node.
test_fips_embed = executable('test_fips_embed',
  files('tests/test_fips_embed.c'),
  dependencies : [dep_metadesk, dep_threads],
)
test('FIPS embedded node stream', test_fips_embed, timeout : 60, is_parallel : false)
# Native multicast needs a usable LAN interface and may need OS permission.
# Opt in with MD_TEST_NATIVE_LAN=1; this gate never substitutes a fixture.
test('FIPS native LAN snapshot and exact-peer dial', test_fips_embed,
  args : ['lan-opt-in'], timeout : 60, is_parallel : false)
test_fips_node_key = executable('test_fips_node_key', files('tests/test_fips_node_key.c'),
  dependencies : [dep_metadesk, dep_threads])
test('FIPS embedded node key storage', test_fips_node_key)
if host_os == 'darwin'
  test('FIPS embedded node key without a default keychain', test_fips_node_key,
    args : ['--no-default-keychain'],
    env : ['HOME=/var/empty', 'CFFIXED_USER_HOME=/var/empty'])
endif
# The native storage profile against the real OS store, inside the same
# private fixtures the account tests use (never the user's own keyring).
if is_variable('node_key_native_test')
  test('FIPS embedded node key in the OS ' + node_key_native_test[0], accounts_python,
    args : [node_key_native_test[1], test_fips_node_key], timeout : 45, is_parallel : false)
endif

test_secrets = executable('test_secrets',
  files('tests/test_secrets.c'),
  dependencies : [dep_metadesk, dep_threads],
)
test('1Password Connect secrets', test_secrets)

test_signer = executable('test_signer',
  files('tests/test_signer.c'),
  dependencies : [dep_metadesk],
)
test('signer abstraction', test_signer)
test_private_presence = executable('test_private_presence', 'tests/test_private_presence.c',
  dependencies : [dep_metadesk])
test('private presence envelope and validity', test_private_presence)
test_presence_lan = executable('test_presence_lan', files('tests/test_presence_lan.c'),
  dependencies : [dep_metadesk])
test('private presence LAN projection and sealed node hint', test_presence_lan)
if host_os != 'windows'
  test('private presence LAN binding stays off disk', find_program('python3'),
    args : [files('tests/presence_lan_fixture.py'), test_presence_lan], timeout : 60)
  test('private presence recovery and quiet replies', find_program('python3'),
    args : [files('tests/private_presence_refire_fixture.py'), test_private_presence], timeout : 100)
  test_presence_overlap = executable('test_presence_overlap', 'tests/test_presence_overlap.c',
    dependencies : [dep_metadesk])
  test('private presence rejects FIPS traversal overlap', find_program('python3'),
    args : [files('tests/private_presence_refire_fixture.py'), test_presence_overlap, '--overlap', 'quiet'], timeout : 60)
  test('private presence queue retains a fresh query when full', find_program('python3'),
    args : [files('tests/private_presence_refire_fixture.py'), test_presence_overlap, '--overlap', 'full'], timeout : 60)
  # Match the session-inbox fixture's literal-loopback-only route policy.
  test_private_presence_inbox = executable('test_private_presence_inbox',
    files('tests/test_private_presence.c', 'src/core/nostr.c', 'src/core/relay_plan.c',
          'src/core/managed_store_controller.c'),
    c_args : ['-DMD_TEST_INBOX_LOOPBACK'], dependencies : [dep_metadesk])
  test('private presence fallback after inbox OK', find_program('python3'),
    args : [files('tests/private_presence_refire_fixture.py'), test_private_presence_inbox, '--disjoint'], timeout : 70)
endif


host_binding_sources = files('tests/test_host_binding.c', 'src/core/encode_openh264_fetch.c',
  'src/host/mcp_nostr_acl.c', 'src/host/mcp_proxy.c', 'src/host/capture_sync.c',
  'src/host/lifecycle.c', 'src/host/capture_cli.c', 'src/host/mcp_capture.c',
  'src/host/host_services.c', 'src/host/instance_lock.c') + screenshot_host_sources + local_computer_platform_sources
host_binding_sources += host_files_sources + files('src/host/file_mcp.c')
if dep_png.found()
  host_binding_sources += files('src/client/viewer_screenshot.c')
endif
host_binding_deps = [dep_metadesk] + dep_oh_fetch + screenshot_host_deps + capture_surface_deps + local_computer_platform_deps
if host_os == 'windows'
  # The viewer's clipboard spool and file staging (CoCreateGuid, private DACLs).
  host_binding_deps += [cc.find_library('ole32'), cc.find_library('advapi32')]
endif
host_binding_sources += files('src/client/clipboard_files.c', 'src/client/file_actions.c',
  'src/client/viewer_files.c')
host_binding_args = screenshot_host_args
if audio_found
  host_binding_sources += audio_sources
  host_binding_deps += audio_deps
  host_binding_args += audio_args
endif
host_binding_av_route = audio_found and client_audio_sources.length() > 0 and host_os != 'windows'
if host_binding_av_route
  host_binding_sources += client_audio_sources
  host_binding_deps += [dep_sdl2] + client_audio_deps
  host_binding_args += client_audio_args
endif
if is_variable('dep_audio_pipewire') and dep_audio_pipewire.found()
  # The real host's Linux audio-live source; --stream-fixture replaces its capture.
  host_binding_sources += files('src/host/audio_pipewire.c')
  host_binding_deps += dep_audio_pipewire
  host_binding_args += '-DMD_HAVE_AUDIO_PIPEWIRE'
endif
if vterm_dep.found() and host_os != 'windows'
  # The shell feature, as the real host builds it (tests/viewer_stream_session.py).
  host_binding_sources += pty_posix_sources + files('src/host/host_pty.c')
  host_binding_deps += pty_posix_deps + [vterm_dep]
  host_binding_args += pty_posix_args + ['-DHAVE_HOST_PTY']
endif
test_host_binding = executable('test_host_binding', host_binding_sources,
  c_args : host_binding_args + ['-DHOST_FILES_TEST', '-DMD_TEST_INSTANCE_LOCK'], dependencies : host_binding_deps)
test('host_binding', test_host_binding, timeout : 30)
if host_binding_av_route
  test('live audio and A/V playout over a shaped real route', test_host_binding,
    args : ['--audio-av-route'], timeout : 90)
  test('stream RTT baseline recovers after a permanent route delay step', test_host_binding,
    args : ['--audio-av-route'], env : ['MD_ROUTE_DELAY_STEP=1'], timeout : 45)
  test('live audio credit over a high RTT route', test_host_binding,
    args : ['--audio-av-route'], env : ['MD_ROUTE_AUDIO_HIGH_RTT=1'], timeout : 45)
  test('file downloads alongside A/V over shaped routes', test_host_binding,
    args : ['--audio-av-route'], env : ['MD_ROUTE_DOWNLOAD=1'], timeout : 45)
  test('file download progress alongside A/V on a narrow route', test_host_binding,
    args : ['--audio-av-route'], env : ['MD_ROUTE_DOWNLOAD_NARROW=1'], timeout : 45)
endif
test('clipboard files real stream loopback', test_host_binding, args : ['--clipboard-files'],
  timeout : 30)
test('viewer file transfer real stream loopback', test_host_binding, args : ['--viewer-files'],
  timeout : 30)
if host_os == 'windows'
  # POSIX runs the file adapters inside 'host_binding'.
  test('host file adapters (MCP stdio and stream)', test_host_binding, args : ['--file-adapters'],
    timeout : 30)
endif
if host_os != 'windows'
  test_host_announcement = executable('test_host_announcement', 'tests/test_host_announcement.c',
    dependencies : [dep_metadesk])
  test('public host announcement', find_program('python3'),
    args : [files('tests/host_announcement_fixture.py'), test_host_announcement], timeout : 110)
endif
if host_os != 'windows'
  # Only this fixture binary can use automated literal-loopback WS routes.
  test_host_inbox = executable('test_host_inbox', host_binding_sources +
    files('src/core/nostr.c', 'src/core/relay_plan.c'),
    c_args : ['-DMD_TEST_INBOX_LOOPBACK', '-DHOST_FILES_TEST'] + host_binding_args, dependencies : host_binding_deps)
  test('host disjoint NIP-17 inbox reply', find_program('python3'),
    args : [files('tests/inbox_reply_fixture.py'), test_host_inbox], timeout : 50)
endif
test('host saturated TLS send', test_host_binding,
  args : ['--saturated-send'], timeout : 20)
if host_os != 'windows'
  test('host TLS slow link at 1 Mbit/s', find_program('python3'),
    args : [files('tests/slow_link_session.py'), test_host_binding], timeout : 40)
  test('host TLS recovers after a temporary RTT-bound write outage', find_program('python3'),
    args : [files('tests/slow_link_session.py'), test_host_binding, '--outage'], timeout : 40)
endif
if enable_nip5f and (host_os == 'linux' or host_os == 'darwin')
  test('NIP-5F host session quoted seal', accounts_python,
    args : [files('tests/test_nip5f_session.py'), test_host_binding, access_signer_fixture],
    timeout : 90)
endif
if enable_nip5f and enable_client and (host_os == 'linux' or host_os == 'darwin')
  test('live grants real host/client loopback', accounts_python,
    args : [files('tests/direct_ip_session.py'), metadesk_host, metadesk_client,
            access_signer_fixture, '--live-grants', 'both-new'],
    timeout : 90)
  if audio_found and client_audio_sources.length() > 0 and terminal_sources.length() > 0
    # md-ky28: the real viewer main loop, its renders paced by SDL's
    # simulated vsync on the offscreen driver, against the real host.
    viewer_stream_fixture = executable('viewer_stream_fixture',
      files('tests/viewer_stream_fixture.c') + client_support_sources + client_audio_sources + terminal_sources,
      c_args : client_audio_args + terminal_args + ['-DMD_RENDER_HEADLESS_TEST'], cpp_args : terminal_args,
      include_directories : [core_inc, include_directories('src/client')],
      dependencies : [dep_metadesk, dep_sdl2, dep_imgui] + file_action_deps + client_audio_deps + terminal_deps)
    test('viewer retains video while audio lags', viewer_stream_fixture,
      args : ['--check-video-hold'])
    test('viewer keeps live audio and a terminal on a busy stream', accounts_python,
      args : [files('tests/viewer_stream_session.py'), test_host_binding, viewer_stream_fixture,
              access_signer_fixture],
      timeout : 150, is_parallel : false)
    benchmark('stream performance', accounts_python,
      args : [files('tests/stream_perf.py'), test_host_binding, viewer_stream_fixture,
              access_signer_fixture],
      timeout : 600)
  endif
  test('host first FIPS route failure recovery', accounts_python,
    args : [files('tests/direct_ip_session.py'), metadesk_host, metadesk_client,
            access_signer_fixture, '--route-recovery'],
    timeout : 60)
  test('private allowlist real host/client loopback', accounts_python,
    args : [files('tests/access_private_session.py'), metadesk_host, metadesk_client, access_signer_fixture],
    timeout : 90)
endif
if host_os == 'windows' and enable_client and enable_nip46
  windows_session_crypto = executable('windows_session_crypto',
    'tests/access_signer_fixture.c', dependencies : [dep_metadesk])
  test('Windows host/client loopback recovery', find_program('python3'),
    args : [files('tests/windows_session.py'), metadesk_host, metadesk_client,
            access_bunker_fixture, windows_session_crypto], timeout : 140)
endif
# Real host and client, each with its own embedded FIPS node, over a private
# relay and loopback UDP: no daemon, TUN or privileges.
if dep_fipsnode.found() and enable_nip5f and enable_client and (host_os == 'linux' or host_os == 'darwin')
  test('embedded FIPS real host/client session', accounts_python,
    args : [files('tests/fips_embed_session.py'), metadesk_host, metadesk_client,
            access_signer_fixture, test_fips_embed],
    timeout : 120, is_parallel : false)
  # The same pair with no node configuration: only a STUN server (a loopback
  # responder here), meeting through the private relay.
  test('embedded FIPS session by relay rendezvous', accounts_python,
    args : [files('tests/fips_embed_session.py'), metadesk_host, metadesk_client,
            access_signer_fixture, test_fips_embed, 'rendezvous'],
    timeout : 180, is_parallel : false)
  # One side embedded, the other in daemon mode (md-yqcl.4). The daemon is a
  # stand-in: a node with the account's key that delivers to a TCP listener.
  fips_daemon_standin = executable('fips_daemon_standin', files('tests/fips_daemon_standin.c'),
    dependencies : [dep_fipsnode, dep_threads])
  test('embedded and daemon FIPS modes in one session', accounts_python,
    args : [files('tests/fips_embed_session.py'), metadesk_host, metadesk_client,
            access_signer_fixture, test_fips_embed, 'mixed', fips_daemon_standin],
    timeout : 120, is_parallel : false)
endif
test('session correlation retaining private relay', find_program('python3'),
  args : [files('tests/test_session_history.py'), test_host_binding],
  env : {'PYTHONDONTWRITEBYTECODE' : '1'},
  timeout : 180,
)
if host_os == 'linux' or host_os == 'darwin'
  test('capability grants private relay', accounts_python,
    args : [files('tests/test_capability_grants.py'), test_host_binding, access_signer_fixture],
    timeout : 180, is_parallel : false)
  test('ordered ACL projection private relay', accounts_python,
    args : [files('tests/acl_projection_fixture.py'), test_host_binding, access_signer_fixture],
    timeout : 75, is_parallel : false)
  test('per-client local deny private relay', accounts_python,
    args : [files('tests/local_deny_fixture.py'), test_host_binding, access_signer_fixture],
    timeout : 75, is_parallel : false)
endif

test_session = executable('test_session',
  files('tests/test_session.c'),
  dependencies : [dep_metadesk],
)
test('session JSON + state machine', test_session)
if host_os != 'windows'
  test_capability_policy = executable('test_capability_policy', 'tests/test_capability_policy.c',
    dependencies : dep_metadesk)
  test('private local capability policy', test_capability_policy)
endif
test('performance histogram buckets', executable('test_perf', 'tests/test_perf.c',
  dependencies : dep_metadesk))

test_quality = executable('test_quality', 'tests/test_quality.c', dependencies : dep_metadesk)
test('session quality policy + scaling', test_quality)
test_outputs_deps = [dep_metadesk]
if host_os == 'darwin'
  test_outputs_deps += dependency('appleframeworks', modules : ['CoreGraphics'])
endif
test_outputs = executable('test_outputs', 'tests/test_outputs.c', dependencies : test_outputs_deps)
test('session outputs wire contract', test_outputs)
test('session outputs native enumeration', test_outputs, args : ['--native'])
test_clipboard = executable('test_clipboard', 'tests/test_clipboard.c', dependencies : dep_metadesk)
test('clipboard grant + direction + UTF-8 bounds', test_clipboard)
if host_os == 'windows'
  test_clipboard_windows = executable('test_clipboard_windows', 'tests/test_clipboard_windows.c',
    dependencies : [dep_metadesk, cc.find_library('user32'), cc.find_library('ole32'),
                    cc.find_library('shell32'), cc.find_library('uuid')])
  test('Windows private-station clipboard text', test_clipboard_windows)
endif
if host_os == 'darwin'
  test_clipboard_macos = executable('test_clipboard_macos', 'tests/test_clipboard_macos.m', dependencies : [dep_metadesk, dependency('appleframeworks', modules : ['AppKit'])])
  test('NSPasteboard private native text', test_clipboard_macos)
  clipboard_native_fixture = executable('clipboard_native_fixture', 'tests/clipboard_native_fixture.m',
    dependencies : [dep_metadesk, dependency('appleframeworks', modules : ['AppKit'])])
endif
test_quality_preferences = executable('test_quality_preferences', 'tests/test_quality_preferences.c', dependencies : dep_metadesk)
test('encrypted quality preferences private relay', find_program('python3'),
  args : [files('tests/test_quality_preferences.py'), test_quality_preferences], timeout : 60)

test_jsonrpc = executable('test_jsonrpc',
  files('tests/test_jsonrpc.c'),
  dependencies : [dep_metadesk],
)
test('JSON-RPC 2.0 message layer', test_jsonrpc)

stdio_test_source = host_os == 'windows' ? 'tests/test_mcp_stdio_win.c' : 'tests/test_mcp_stdio.c'
test_mcp_stdio = executable('test_mcp_stdio',
  files(stdio_test_source),
  dependencies : [dep_metadesk],
)
test('MCP stdio transport', test_mcp_stdio, timeout : 10)
if host_os == 'windows'
  # Compile the unchanged production I/O sources without unrelated media DLLs;
  # their asynchronous startup makes whole-product handle counts non-local.
  test_io_util_win = executable('test_io_util_win',
    files('tests/test_io_util_win.c', 'src/core/io_util.c',
      'src/core/md_socket.c', 'src/core/md_time.c'),
    include_directories : core_inc,
    dependencies : [dep_threads, cc.find_library('ws2_32')])
  test('Windows bounded I/O ownership', test_io_util_win, timeout : 15)
endif

test_action = executable('test_action',
  files('tests/test_action.c'),
  dependencies : [dep_metadesk],
)
test('action parse/encode', test_action)

test_capture = executable('test_capture',
  files('tests/test_capture.c'),
  dependencies : [dep_metadesk] + core_private_deps,
)
test('capture convenience API', test_capture)

# md-2p10: ScreenCaptureKit reports a stream the system stopped as broken.
if host_os == 'darwin'
  test_capture_sck = executable('test_capture_sck',
    files('tests/test_capture_sck.m'),
    dependencies : [dep_metadesk] + core_private_deps,
  )
  test('ScreenCaptureKit PCM and lifecycle', test_capture_sck, timeout : 30)
  test('ScreenCaptureKit live audio (TCC preflight)', test_capture_sck, args : ['--live'], timeout : 30)
  test_axui_hit = executable('test_axui_hit', files('tests/test_axui_hit.m'),
    dependencies : [dep_metadesk] + core_private_deps)
  test('AX native hit adapter', test_axui_hit)
  test_agent_axui = executable('test_agent_axui',
    files('tests/test_agent_axui.m'), dependencies : [dep_metadesk] + core_private_deps)
  test('AX owned clicks and native video', test_agent_axui,
    timeout : 300, suite : 'live')
  # md-m5um/md-2keg: semantic actions on AppKit controls in a fixture app
  # launched after the backend subscribed. Opt-in, like the test above.
  ax_controls_fixture = executable('ax_controls_fixture',
    files('tests/ax_controls_fixture.m'),
    link_args : ['-framework', 'AppKit'])
  test_axui_live_controls = executable('test_axui_live_controls',
    files('tests/test_axui_live_controls.m'), dependencies : [dep_metadesk] + core_private_deps)
  test('AX actions on AppKit controls (live)', test_axui_live_controls,
    args : [ax_controls_fixture], timeout : 300, suite : 'live')
endif

test_ipc = executable('test_ipc',
  files('tests/test_ipc.c'),
  dependencies : [dep_metadesk],
)
test(host_os == 'windows' ? 'IPC Windows named pipes' : 'IPC Unix domain sockets', test_ipc, timeout : 15)

test_mcp_http = executable('test_mcp_http',
  files('tests/test_mcp_http.c'),
  dependencies : [dep_metadesk],
)
test('MCP HTTP+SSE transport', test_mcp_http, timeout : 15)

if enable_nip5f
  test_signer_nip5f = executable('test_signer_nip5f',
    files('tests/test_signer_nip5f.c'),
    dependencies : [dep_metadesk, dep_nip5f],
    c_args : ['-DMD_SIGNER_ENABLE_NIP5F'],
  )
  test('NIP-5F signer integration', test_signer_nip5f)
endif

if enable_nip55l
  test_signer_nip55l = executable('test_signer_nip55l',
    files('tests/test_signer_nip55l.c'),
    dependencies : [dep_metadesk, dep_nip19, dep_gio],
  )
  # Starts its own bus and signer; never the desktop's.
  if find_program('dbus-daemon', required : false).found()
    test('NIP-55L signer integration', test_signer_nip55l)
  else
    message('NIP-55L signer test unavailable: install dbus-daemon')
  endif
endif

if enable_nip46
  dep_nip04_test = _signer_libraries['nip04']
  test_signer_nip46 = executable('test_signer_nip46',
    files('tests/test_signer_nip46.c'),
    dependencies : [dep_metadesk, dep_nip46, dep_nip04_test],
    c_args : ['-DMD_SIGNER_ENABLE_NIP46'],
  )
  test('NIP-46 signer integration', test_signer_nip46)
  if host_os == 'linux' or host_os == 'darwin'
    test_nip46_pair = executable('test_nip46_pair',
      files('tests/test_nip46_pair.c'), dependencies : [dep_metadesk, dep_nip46])
    test('NIP-46 pairing', accounts_python,
      args : [files('tests/nip46_pair_fixture.py'), test_nip46_pair], timeout : 120)
  endif
endif

test_bitrate_ctrl = executable('test_bitrate_ctrl',
  files('tests/test_bitrate_ctrl.c', 'src/core/bitrate_ctrl.c',
        'src/core/log.c'),
  include_directories : [core_inc],
)
test('bitrate controller AIMD', test_bitrate_ctrl)

test_session_log = executable('test_session_log',
  files('tests/test_session_log.c'),
  dependencies : [dep_metadesk],
)
test('signed session log', test_session_log)
test('private session log relay publishing', find_program('python3'),
  args : [files('tests/nostr_acl_fixture.py'), test_session_log],
  env : nostr_test_env, timeout : 20,
)

test('installed screenshot probe', find_program('python3', 'python'),
  args : ['-B', files('packaging/test-smoke-screenshot.py')])

test('Installed audio smoke dependency checks', find_program('python3', 'python'),
  args : ['-B', files('packaging/test-smoke-audio.py')])
if audio_found and swr_found and dep_speexdsp.found()
  test('Host audio capability probe', metadesk_host, args : ['--check-audio'])
endif

test('Windows MSI packaging authoring', find_program('python3', 'python'),
  args : ['-B', files('packaging/windows/test-packaging.py')])

if host_os != 'windows'
  test('Release embedded mesh packaging', find_program('python3'),
    args : ['-B', '-m', 'unittest', 'discover', '-s', meson.project_source_root() / 'packaging/release',
            '-p', 'test_mesh.py'])
  test('Release notices inventory', find_program('python3'),
    args : ['-B', '-m', 'unittest', 'discover', '-s', meson.project_source_root() / 'packaging/release',
            '-p', 'test_notices.py'])
  test('Release viewer terminal packaging', find_program('python3'),
    args : ['-B', '-m', 'unittest', 'discover', '-s', meson.project_source_root() / 'packaging/release',
            '-p', 'test_terminal.py'])
  test('Release Flatpak loaded-library gate', find_program('python3'),
    args : ['-B', '-m', 'unittest', 'discover', '-s', meson.project_source_root() / 'packaging/release',
            '-p', 'test_flatpak_loaded.py'])
  test('Release DMG mount without deprecated hdiutil verbs', find_program('python3'),
    args : ['-B', '-m', 'unittest', 'discover', '-s', meson.project_source_root() / 'packaging/release',
            '-p', 'test_macos_image.py'])
  test('AppImage and Flatpak packaging policy', find_program('python3'),
    args : ['-B', files('packaging/appimage/tests/test_packaging.py')])
  # Drives sh, bash, cc and ar over the Linux producers and the PKGBUILD.
  test('Linux packaging safety', find_program('python3', 'python'),
    args : ['-B', files('packaging/linux/tests/test_safety.py')])
endif

if host_os == 'darwin'
  test('macOS packaging minimum-version parser', import('python').find_installation('python3'),
    args : [files('packaging/macos/test-packaging.py')])
endif

if host_os == 'darwin'
  # Meson installs absolute product install names even with install_rpath.
  # Rewrite only our library/executables, leaving third-party IDs untouched.
  _installed_bins = ['metadesk-host']
  if enable_client
    _installed_bins += 'metadesk-client'
  endif
  if get_option('macos_manager')
    _installed_bins += 'metadesk-macos-manager'
  endif
  meson.add_install_script(import('python').find_installation('python3'),
    files('packaging/macos/fix-install-names.py'),
    get_option('libdir'), get_option('bindir'), _installed_bins)
endif

# Offline fetch fixtures include the implementation to exercise private I/O
# without adding network overrides or unauthenticated install APIs to the CLI.
test_oh_fetch = executable('test_openh264_fetch', 'tests/test_openh264_fetch.c',
  include_directories : [core_inc] + (_sys_inc_dirs.length() > 0 ? [include_directories(_sys_inc_dirs[0])] : []),
  dependencies : dep_oh_fetch + (host_os == 'windows' ?
    [cc.find_library('shell32'), cc.find_library('ole32'), cc.find_library('uuid')] : []))
test('OpenH264 offline fetch', test_oh_fetch)

test('OpenH264 explicit fetch CLI offline', find_program('python3'),
  args : [files('tests/test_openh264_fetch_cli.py'), metadesk_host], timeout : 35)

if host_os == 'windows' or (enable_nip5f and (host_os == 'linux' or host_os == 'darwin'))
  test_managed_store = executable('test_managed_store', 'tests/test_managed_store.c',
    dependencies : [dep_metadesk] + core_private_deps)
  store_fixture_args = [files('tests/test_managed_store.py'), test_managed_store]
  if host_os != 'windows'
    store_fixture_args += [access_signer_fixture]
  endif
  test('encrypted management store private relays', accounts_python,
    args : store_fixture_args, timeout : 80)
endif

if host_os == 'linux' or host_os == 'windows'
  store_controller_test = executable('test_managed_store_controller', 'tests/test_managed_store_controller.c',
    dependencies : [dep_metadesk] + core_private_deps)
  test('address book scoped relay controller', accounts_python,
    args : [files('tests/managed_store_controller_fixture.py'), store_controller_test], timeout : 40)
endif

# Same-user host admission and management; no desktop devices.
test_host_access = executable('test_host_access', files('tests/test_host_access.c'),
  dependencies : dep_metadesk)
test('host attended access state machine', test_host_access, timeout : 30)
if host_os == 'linux' or host_os == 'darwin'
  test_management_ipc = executable('test_management_ipc',
    files('tests/test_management_ipc.c', 'src/host/host_services.c', 'src/host/capture_owner.c',
          'src/host/file_mcp.c') + host_files_sources,
    dependencies : [dep_metadesk, dep_crypto, dep_threads] + capture_surface_deps)
  test('management IPC peer credentials', test_management_ipc, timeout : 30)
elif host_os == 'windows'
  test_management_win32 = executable('test_management_win32', files('tests/test_management_win32.c'),
    dependencies : dep_metadesk)
  test('Windows management pipe', test_management_win32, timeout : 35)
  test('Windows mcp-proxy owner-only key file', find_program('python3'),
    args : [files('tests/test_mcp_proxy_keyfile_win.py'), metadesk_host], timeout : 60)
  test('Windows management pipe rejects SMB', test_management_win32, args : ['remote'], timeout : 30)
  management_win32_pipe_probe = executable('management_win32_pipe_probe',
    files('tests/management_win32_pipe_probe.c'), dependencies : cc.find_library('advapi32'))
  test('Windows management pipe rejects second local user', test_management_win32,
    args : ['second-user', management_win32_pipe_probe], timeout : 30)
endif

if enable_nip5f and enable_client and (host_os == 'linux' or host_os == 'darwin')
  test('attended real host client private relay', accounts_python,
    args : [files('tests/test_host_approval.py'), metadesk_host, metadesk_client, access_signer_fixture],
    timeout : 180)
  if host_os == 'linux'
    test('attended consent startup beyond signed request expiry', accounts_python,
      args : [files('tests/test_host_approval.py'), metadesk_host, metadesk_client,
              access_signer_fixture, '--consent', test_host_binding], timeout : 130)
    test('attended agent accessibility lifecycle', accounts_python,
      args : [files('tests/test_host_approval.py'), metadesk_host, metadesk_client,
              access_signer_fixture, '--desktop-access'], timeout : 120)
  endif
endif

# Native process-level lifecycle fixture; no capture, input or a11y startup.
test_host_lifecycle = executable('test_host_lifecycle',
  files('tests/test_host_lifecycle.c', 'src/host/lifecycle.c'),
  dependencies : dep_metadesk, include_directories : core_inc)
if enable_nip5f and (host_os == 'linux' or host_os == 'darwin')
  test('managed co-host lifecycle and instance lock', accounts_python,
    args : [files('tests/test_cohost.py'), metadesk_host, test_host_binding, access_signer_fixture] + screenshot_test_args,
    timeout : 90)
  if host_os == 'darwin' and audio_found and dep_png.found()
    # Native capture needs the real host sources, not the synthetic stream fixture.
    native_cohost_fixture = executable('native_cohost_fixture', host_sources,
      include_directories : host_includes, dependencies : host_deps,
      c_args : host_c_args + ['-DMD_TEST_INSTANCE_LOCK'], install : false)
    test('native co-host screenshot then first audio recording', accounts_python,
      args : [files('tests/live_cohost_audio.py'), native_cohost_fixture, access_signer_fixture],
      timeout : 60, workdir : meson.current_build_dir(), suite : 'live', is_parallel : false)
  endif
  test('access feature grants live co-host', accounts_python,
    args : [files('tests/test_access_features_cli.py'), metadesk_host, test_host_binding, access_signer_fixture],
    timeout : 90)
  test('managed host signals exits and IPC', accounts_python,
    args : [files('tests/test_managed_mode.py'), metadesk_host, access_signer_fixture, test_host_lifecycle],
    timeout : 60)
endif

test('PipeWire sink capture state machine', executable('test_audio_pipewire_state',
  'tests/test_audio_pipewire_state.c', include_directories : include_directories('src/host')))
test('stream audio offer by launch mode', executable('test_host_audio_offer',
  'tests/test_host_audio_offer.c', include_directories : [core_inc, include_directories('src/host')],
  dependencies : dep_cjson))
