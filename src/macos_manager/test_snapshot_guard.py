#!/usr/bin/env python3
"""The snapshot renderer is confined to a fixture root it creates (md-b9zo B3, R1-R3).

usage: test_snapshot_guard.py RENDERER CHECK_RENDERER MESON_BUILD_DIR

RENDERER is the run target's renderer; CHECK_RENDERER is the test-only build
of the same source that renders every scene once (light, default size).

1. Refusals: roots it must not use and forged invocations, including a run
   directory with a matching token and a matching environment, an argument
   longer than PATH_MAX, a real root so deep that the run paths would be
   truncated, a root reached through a symlinked ancestor, and roots whose
   Meson marker is a FIFO or a directory (a FIFO must not block the
   renderer), exit 2 promptly and touch nothing. Both binaries are checked.
2. A successful isolated render with CHECK_RENDERER into a throwaway
   meson-style root under $TMPDIR (which resolves through /private, so the
   canonical home-path comparison is exercised) must produce exactly the
   artifacts this build configuration calls for; the renderer itself fails on
   a missing sheet or a scene that does not drain. Scenes for a signer type the
   build doesn't include (read from the build's recorded options) must be
   reported as skipped and absent, and every other scene present.
   Without a window server the render is skipped and so is this test (77).
Throughout, HOME, XDG_CONFIG_HOME and XDG_RUNTIME_DIR point at private
canaries. The decoy relay preferences, home and runtime must stay unchanged.
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import json

renderer, check_renderer, build = sys.argv[1], sys.argv[2], Path(os.path.realpath(sys.argv[3]))
# What this build includes, from Meson's record of its options.
options = {o['name']: o['value'] for o in json.loads((build / 'meson-info' / 'intro-buildoptions.json').read_text())}
nip46 = bool(options.get('signer_nip46'))
any_signer = nip46 or bool(options.get('signer_nip5f')) or bool(options.get('signer_nip55l'))
# CHECK_RENDERER: light, default size: 2 disconnected + 5 sections + 1
# connecting + 19 sheets + 2 This Computer states + 13 Hosts states, + menu.txt.
NOT_BUILT = (['sheet-identity-pairing-light.png', 'sheet-identity-code-light.png'] if not nip46 else []) + \
            (['sheet-identity-add-light.png'] if not any_signer else [])
EXPECTED = 2 + 5 + 1 + 19 + 2 + 13 + 1 - len(NOT_BUILT)


def state(path):
    if not path.exists():
        return None
    st = path.stat()
    return st.st_ino, st.st_mtime_ns, sorted(os.listdir(path)) if path.is_dir() else None


scratch = Path(tempfile.mkdtemp(prefix='snapshot-guard-', dir=build))
fake_root = None
try:
    home, config, runtime = scratch / 'home', scratch / 'config', scratch / 'runtime'
    runtime.mkdir(mode=0o700)
    runtime_before = state(runtime)
    prefs = config / 'metadesk' / 'manager-relays.ini'
    prefs.parent.mkdir(parents=True)
    home.mkdir()
    prefs.write_text('[relays]\nbootstrap=wss://user.example/;\n')
    before = prefs.read_bytes(), prefs.stat().st_mtime_ns
    env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home), XDG_CONFIG_HOME=str(config),
               XDG_STATE_HOME=str(scratch / 'state'), XDG_CACHE_HOME=str(scratch / 'cache'),
               XDG_RUNTIME_DIR=str(runtime))

    # A separate process can write to the shared build or temp directory
    # even when Meson runs this test serially.
    refusal_root = scratch / 'build'
    (refusal_root / 'meson-private').mkdir(parents=True)
    (refusal_root / 'meson-private' / 'coredata.dat').touch()
    (refusal_root / 'src').mkdir()
    unmarked = scratch / 'unmarked'
    unmarked.mkdir()
    link = scratch / 'build-link'
    link.symlink_to(refusal_root)
    snapshots = refusal_root / 'snapshots'
    snapshots.mkdir()
    forged = snapshots / 'run-forged-by-guard-test'

    # A forged run directory with matching token and environment: there is no
    # entry point that accepts it any more.
    forged.mkdir()
    (forged / '.fixture-token').write_text('token')
    for sub in ('home', 'config', 'state', 'cache', 'runtime', 'out'):
        (forged / sub).mkdir()
    forged_env = dict(env, HOME=str(forged / 'home'), CFFIXED_USER_HOME=str(forged / 'home'),
                      XDG_CONFIG_HOME=str(forged / 'config'), XDG_STATE_HOME=str(forged / 'state'),
                      XDG_CACHE_HOME=str(forged / 'cache'), XDG_RUNTIME_DIR=str(forged / 'runtime'))
    # A root whose run paths would not fit in PATH_MAX. Built with dir_fd so
    # no pathname used here exceeds PATH_MAX either; it holds a Meson marker.
    path_max = os.pathconf('/', 'PC_PATH_MAX')
    deep_fd = os.open(scratch, os.O_RDONLY | os.O_DIRECTORY)
    deep = str(scratch)
    while len(deep) < path_max - 24:
        part = 'd' * min(200, path_max - 24 - len(deep) - 1)
        os.mkdir(part, dir_fd=deep_fd)
        next_fd = os.open(part, os.O_RDONLY | os.O_DIRECTORY, dir_fd=deep_fd)
        os.close(deep_fd); deep_fd = next_fd; deep += '/' + part
    os.mkdir('meson-private', dir_fd=deep_fd)
    marker_dir = os.open('meson-private', os.O_RDONLY | os.O_DIRECTORY, dir_fd=deep_fd)
    os.close(os.open('coredata.dat', os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600, dir_fd=marker_dir))
    os.close(marker_dir)
    assert len(deep) < path_max, len(deep)
    # A valid-looking root reached through a symlinked ancestor.
    real_parent = scratch / 'real-parent'
    (real_parent / 'root' / 'meson-private').mkdir(parents=True)
    (real_parent / 'root' / 'meson-private' / 'coredata.dat').write_bytes(b'')
    (scratch / 'ancestor-link').symlink_to(real_parent)
    # Malformed Meson markers: a FIFO (opening it must not block) and a directory.
    malformed = []
    for kind in ('fifo', 'dir'):
        root = scratch / f'marker-{kind}'
        (root / 'meson-private').mkdir(parents=True)
        marker = root / 'meson-private' / 'coredata.dat'
        os.mkfifo(marker) if kind == 'fifo' else marker.mkdir()
        malformed.append(root)
    refusals = [
        *[([renderer, str(root)], env) for root in malformed],
        ([renderer, str(refusal_root) + '/' + 'x' * (path_max + 16)], env),
        ([renderer, deep], env),
        ([renderer, str(scratch / 'ancestor-link' / 'root')], env),
        ([renderer], env),
        ([renderer, str(unmarked)], env),
        ([renderer, str(home)], env),
        ([renderer, str(refusal_root / '..' / refusal_root.name)], env),
        ([renderer, str(link)], env),
        ([renderer, str(refusal_root / 'src')], env),
        ([renderer, str(forged)], forged_env),
        ([renderer, '--fixture-run', str(forged), 'token'], forged_env),
        ([renderer, str(refusal_root), 'extra'], env),
    ]
    for binary in (renderer, check_renderer):
        for case, case_env in refusals:
            case = [binary, *case[1:]]
            result = subprocess.run(case, env=case_env, capture_output=True, timeout=20)
            assert result.returncode == 2, (case, result.returncode, result.stdout, result.stderr)
    assert not any((forged / 'out').iterdir()) and not any((forged / 'home').iterdir()), 'forged run directory was used'
    assert set(snapshots.iterdir()) == {forged}, 'a refused call changed the snapshots directory'
    assert not any(unmarked.iterdir()), 'the unmarked root was written'
    assert not any((refusal_root / 'src').iterdir()), 'the source subdirectory was written'
    assert sorted(os.listdir(deep_fd)) == ['meson-private'], 'the overlong root was written'
    os.close(deep_fd)
    assert sorted(os.listdir(real_parent / 'root')) == ['meson-private'], 'the root behind a symlinked ancestor was written'
    for root in malformed:
        assert sorted(os.listdir(root)) == ['meson-private'], f'{root.name} was written'

    # A successful isolated render. $TMPDIR resolves through /private, where
    # Foundation reports the home without that prefix.
    fake_root = Path(os.path.realpath(tempfile.mkdtemp(prefix='md-snapshot-root-')))
    (fake_root / 'meson-private').mkdir()
    (fake_root / 'meson-private' / 'coredata.dat').write_bytes(b'')
    result = subprocess.run([check_renderer, str(fake_root)], env=env, capture_output=True, text=True, timeout=400)
    skipped = result.returncode == 77
    if skipped:
        print('SKIP: no WindowServer session for the isolated render')
    else:
        assert result.returncode == 0, (result.returncode, result.stdout[-2000:], result.stderr[-4000:])
        produced = list((fake_root / 'snapshots').glob('run-*/out'))
        assert len(produced) == 1, produced
        files = sorted(p.name for p in produced[0].iterdir())
        assert len(files) == EXPECTED and 'menu.txt' in files, (len(files), files[:5])
        # R1: discovery is injected, so nothing reached even the fixture runtime directory.
        fixture_runtime = produced[0].parent / 'runtime'
        assert fixture_runtime.is_dir() and not any(fixture_runtime.iterdir()), 'host socket discovery ran during the render'
        for required in ('page-hosts-state-no-signer-account-default-light.png', 'sheet-hosts-key-changed-light.png',
                         'sheet-hosts-review-offline-light.png', 'sheet-access-review-light.png',
                         'sheet-computer-qr-light.png', 'page-relays-default-light.png',
                         'page-identity-default-light.png', 'sheet-identity-label-light.png'):
            assert required in files, required
        # Scenes follow the configuration: present when built, otherwise
        # reported as skipped and absent.
        for name in ('sheet-identity-pairing-light.png', 'sheet-identity-code-light.png', 'sheet-identity-add-light.png'):
            reported = f'SKIP: {name[:-4]} ' in result.stdout
            if name in NOT_BUILT:
                assert reported and name not in files, (name, result.stdout[-1000:])
            else:
                assert not reported and name in files, (name, result.stdout[-1000:])
        if NOT_BUILT:
            print('not built in this configuration: ' + ', '.join(NOT_BUILT))
        print(f'PASS: isolated render wrote {len(files)} files')

    assert (prefs.read_bytes(), prefs.stat().st_mtime_ns) == before, 'decoy relay preferences changed'
    assert not any(home.iterdir()), 'decoy home was written'
    assert state(runtime) == runtime_before, 'decoy runtime directory changed'
    print('PASS: renderer refused every root it did not create')
    if skipped:
        sys.exit(77)  # the render did not run, so the guard as a whole is skipped
finally:
    shutil.rmtree(scratch, ignore_errors=True)
    if fake_root:
        shutil.rmtree(fake_root, ignore_errors=True)
