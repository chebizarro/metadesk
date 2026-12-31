#!/usr/bin/env python3
"""Stage native ARM64 PE closure. Run using CLANGARM64 Python on Windows."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile


def run(*args):
    return subprocess.check_output([str(a) for a in args], text=True, stderr=subprocess.STDOUT)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def stage_ca(repo, build, out):
    ca = repo / 'packaging/macos/ca'
    version = '2026-12-03'
    filename = f'cacert-{version}.pem'
    digest = 'e356a5219f234da64b8589947e3a6f1ed9fc0906358c8d354d804bf3c0ff2f12'
    bundle = build / 'cacert.pem'
    require(sha(ca / filename) == digest and sha(bundle) == digest, 'CA bundle SHA256 mismatch')
    license_path = 'licenses/cacert-MPL-2.0.txt'
    shutil.copy2(bundle, out / 'cacert.pem')
    shutil.copy2(ca / 'MPL-2.0.txt', out / license_path)
    return {'version': version, 'source': f'https://curl.se/ca/{filename}',
            'sha256': digest, 'license': 'MPL-2.0', 'license_path': license_path}


# Windows builds the node and SDK from the same reviewed Git tree. The node
# is in libmetadesk, so no separate node DLL appears in the PE closure.
NODE_LIBRARY = 'libmetadesk-0.dll'
NODE_NOTICES = {
    'third_party/lwip/COPYING': 'licenses/lwip-COPYING',
    'tools/fips-vectors/LICENSE.upstream': 'licenses/fips-upstream-LICENSE',
}


NIP11_PATCH = '0001-nip11-use-windows-ca.patch'
NIP11_PATCHED_SHA256 = '297acd9fd6d90cdddb5477e7220e6358ed542b25b29cea369eb102a61060701a'


def stage_node(repo, nostrc, out, lock):
    require(sha(nostrc / 'nips/nip11/src/nip11.c') == NIP11_PATCHED_SHA256,
            'pinned nostrc NIP-11 Windows CA patch missing or modified')
    patch_source = repo / 'packaging/windows/patches' / NIP11_PATCH
    patch_path = f'sources/nostrc/{NIP11_PATCH}'
    (out / patch_path).parent.mkdir(parents=True)
    shutil.copy2(patch_source, out / patch_path)
    for source, dest in NODE_NOTICES.items():
        shutil.copy2(nostrc / source, out / dest)
    return {'linkage': 'static', 'library': NODE_LIBRARY, 'source': lock['nostrc'],
            'notices': ['licenses/nostrc-LICENSE', *NODE_NOTICES.values()],
            'source_patch': {'path': patch_path, 'sha256': sha(out / patch_path)}}


def stage_vterm(inputs, out, lock):
    """libvterm is built from the locked archive and linked statically into the
    host (PTY service) and client (terminal pane): ship its MIT notice."""
    source = inputs / 'libvterm/LICENSE'
    require(source.is_file(), 'locked libvterm source has no LICENSE')
    license_path = 'licenses/libvterm-LICENSE'
    shutil.copy2(source, out / license_path)
    spec = lock['libvterm']
    return {'linkage': 'static', 'license': 'MIT', 'license_path': license_path,
            'source': {'url': spec['url'], 'sha256': spec['sha256']}}


# The host and client link libvterm; meson.build has the linker write a map
# beside each (-Wl,-Map), the build-time record of what it linked.
VTERM_EXECUTABLES = ('metadesk-host.exe', 'metadesk-client.exe')


def loaded_section(name, size):
    # Stripping removes the symbol table and debug sections, never a loaded one.
    return size and not name.startswith(('.debug', '/'))


def readobj_sections(text):
    """(file, name, RVA, virtual size, raw size) per section in llvm-readobj
    --sections output; an archive prints one File: block per member."""
    rows = []
    for block in re.split(r'^File: ', text, flags=re.M)[1:]:
        source = block.split('\n', 1)[0].strip()
        for section in re.findall(r'Section \{(.*?)\n\s*\}', block, re.S):
            def field(key, base):
                return int(re.search(rf'^\s*{key}: (\S+)', section, re.M).group(1), base)
            rows.append((source, re.search(r'^\s*Name: (\S+)', section, re.M).group(1),
                         field('VirtualAddress', 16), field('VirtualSize', 16), field('RawDataSize', 0)))
    return rows


def pe_sections(text):
    """(name, RVA, virtual size) of each loaded section of one image."""
    return {(name, rva, size) for _, name, rva, size, _ in readobj_sections(text)
            if loaded_section(name, size)}


def archive_members(text):
    """{member: {(section name, raw size)}} for llvm-readobj --sections ARCHIVE."""
    members = {}
    for source, name, _, _, raw in readobj_sections(text):
        m = re.search(r'\(([^()]+)\)$', source)
        if m:
            members.setdefault(m[1], set()).add((name, raw))
    return members


def parse_link_map(text):
    """lld's map: output sections, their input sections (file:(section)) and
    the symbols each defines, indented 0, 8 and 16 after Address/Size/Align.
    lld names an archive member by its bare member name."""
    sections, inputs, symbols = set(), set(), {}
    out = chunk = None
    for line in text.splitlines():
        m = re.match(r'([0-9A-Fa-f]+) ([0-9A-Fa-f]+) +\d+ (.*)$', line)
        if not m:
            continue
        rva, size, rest = int(m[1], 16), int(m[2], 16), m[3]
        body = rest.lstrip(' ')
        depth = len(rest) - len(body)
        if depth == 0:
            out, chunk = body, None
            if loaded_section(out, size):
                sections.add((out, rva, size))
        elif depth <= 8:
            source = re.fullmatch(r'(.*):\(([^()]*)\)', body)
            chunk = (source[1], source[2], size) if source else (body, '', size)
            inputs.add(chunk[0])
        else:
            symbols.setdefault(body, []).append((out, chunk))
    return sections, inputs, symbols


def require_static_member(image, link_map, sections, archive, symbol, failure):
    """The linker's own map of this exact image (the same loaded sections,
    which stripping and Authenticode leave intact) defines symbol in .text
    from a member of archive, with that member's exact section size.
    Returns the map's hash, the archive objects linked and the defining one."""
    linked, inputs, symbols = parse_link_map(link_map)
    require(linked and linked == pe_sections(sections),
            f'{image} does not match its linker map (stale or missing -Wl,-Map?)')
    members = archive_members(archive)
    defining = [chunk[0] for out, chunk in symbols.get(symbol, [])
                if out == '.text' and chunk and (chunk[1], chunk[2]) in members.get(chunk[0], ())]
    require(defining, f'{image} {failure}')
    return {'link_map_sha256': hashlib.sha256(link_map.encode()).hexdigest(),
            'objects': sorted(inputs & members.keys()), 'defining_object': defining[0]}


def require_static_vterm(executable, imports, link_map, sections, archive):
    """Strip-proof static-link proof: no libvterm DLL import, and vterm_new
    linked from the libvterm archive (require_static_member)."""
    require(not any('vterm' in dll.lower() for dll in imports), f'{executable} imports a libvterm DLL')
    proof = require_static_member(executable, link_map, sections, archive, 'vterm_new',
                                  'does not statically link libvterm (shell/terminal disabled?)')
    return {'link_map_sha256': proof['link_map_sha256'], 'libvterm_objects': proof['objects']}


def require_static_node(imports, link_map, sections, archive):
    """Strip-proof proof that libmetadesk carries the embedded FIPS node: no
    node DLL import, and fips_node_create linked from libfipsnode-static."""
    require(not any('fipsnode' in dll.lower() for dll in imports), f'{NODE_LIBRARY} imports a FIPS node DLL')
    return require_static_member(NODE_LIBRARY, link_map, sections, archive, 'fips_node_create',
                                 'does not define the statically linked embedded FIPS node')


def stage_glib_source(inputs, out, lock):
    # The DLL is LGPL; offer the matching upstream tarball and every input
    # to the exact MSYS2 build recipe, not just the upstream homepage.
    dest = out / 'sources/glib2'
    dest.mkdir()
    recipe = lock['glib2-recipe']['git_blob_sha1']
    files = {}
    for name, expected in recipe.items():
        data = (inputs / 'glib2-recipe' / name).read_bytes()
        blob = b'blob ' + str(len(data)).encode() + b'\0' + data
        require(hashlib.sha1(blob).hexdigest() == expected, f'GLib recipe hash mismatch: {name}')
        (dest / name).write_bytes(data)
        files[name] = sha(dest / name)
    for name in ('glib-2.90.1.tar.xz', '7e69f88480a4bf8d9653efd0310c4c25390a0c8b.patch'):
        require(sha(inputs / name) == lock[name]['sha256'], f'GLib source hash mismatch: {name}')
        shutil.copy2(inputs / name, dest / name)
        files[name] = lock[name]['sha256']
    return {f'sources/glib2/{name}': digest for name, digest in files.items()}


def check_ffmpeg(ff, repo):
    require((ff / 'profile.txt').read_text().strip() == 'windows', 'not Windows profile')
    require('License: LGPL version 2.1 or later' in (ff / 'configure.txt').read_text(), 'not LGPL')
    config = (ff / 'build/config.h').read_text()
    require('#define ARCH_AARCH64 1' in config.splitlines(), 'not ARM64 FFmpeg')
    for feature in ('GPL', 'NONFREE', 'VERSION3', 'LIBX264', 'LIBX265', 'LIBOPENH264'):
        require(f'#define CONFIG_{feature} 0' in config, f'forbidden {feature}')
    components = (ff / 'build/config_components.h').read_text()
    expected = {'H264_DECODER', 'H264_PARSER', 'H264_NVENC_ENCODER', 'H264_AMF_ENCODER',
                'H264_MF_ENCODER'}  # QSV belongs to the x86 Windows profile.
    actual = set(re.findall(r'^#define CONFIG_(\w+(?:ENCODER|DECODER|PARSER)) 1$', components, re.M))
    require(actual == expected, f'codec inventory mismatch: {actual}')
    for patch in ('0001-mf-low-latency-vt-bool.patch', '0002-mf-live-mean-bitrate.patch'):
        require(sha(ff / 'patches' / patch) == sha(repo / 'packaging/ffmpeg/patches' / patch),
                f'patch receipt mismatch: {patch}')
    require(sha(ff / 'source/libavcodec/mfenc.c') == '80c0cb26acede0e2d14d4863e02f6ba3aa3aff34bf43b281391fe1381a35f830',
            'MF encoder patch missing')
    require(sha(ff / 'source/configure') == 'b5b6050ad5d147b4c551aaf37ac6525f18754629b75efe2263cbc45786ef740b',
            'MF configure patch missing')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ('repo', 'build', 'nostrc', 'secp', 'ffmpeg', 'vterm', 'fipsnode', 'inputs', 'prefix', 'output'):
        p.add_argument('--' + name, type=Path, required=True)
    a = p.parse_args()
    require(os.name == 'nt', 'use native CLANGARM64 Python on Windows')
    require(not a.output.exists(), 'output must be new')
    for src in (a.repo, a.build, a.nostrc, a.ffmpeg, a.inputs, a.prefix):
        require(not a.output.resolve().is_relative_to(src.resolve()), 'output must be outside inputs')
    check_ffmpeg(a.ffmpeg, a.repo)
    out = a.output
    out.mkdir(parents=True)
    readobj = a.prefix / 'bin/llvm-readobj.exe'
    roots = [a.ffmpeg / 'install/bin', a.nostrc / 'build/libjson', a.build, a.prefix / 'bin']
    system = Path(os.environ['SystemRoot']) / 'System32'
    queue = [a.build / 'metadesk-host.exe', a.build / 'metadesk-client.exe']
    inventory, systems, packages = {}, set(), {}
    pacman = a.prefix.parent / 'usr/bin/pacman.exe'
    # Each private DLL must have an explicitly reviewed license family; unknowns fail.
    policy = json.loads((a.repo / 'packaging/windows/runtime-licenses.json').read_text())
    legal = out / 'licenses'
    legal.mkdir()
    lock = a.inputs / 'sources.lock.json'
    require(lock.read_bytes() == (a.repo / 'packaging/windows/sources.lock.json').read_bytes(),
            'inputs do not match the reviewed Windows source lock')
    shutil.copy2(lock, out / 'source-inputs.json')
    lock = json.loads(lock.read_text())
    ca_bundle = stage_ca(a.repo, a.build, out)
    node = stage_node(a.repo, a.nostrc, out, lock)
    vterm = stage_vterm(a.inputs, out, lock)
    vterm['archive_sha256'] = sha(a.vterm)
    vterm_archive = run(readobj, '--sections', a.vterm)
    while queue:
        src = queue.pop(0)
        key = src.name.lower()
        if key in inventory:
            require(inventory[key]['sha256'] == sha(src), f'ambiguous DLL: {key}')
            continue
        require(not re.search(r'x26[45]|openh264|avformat|avfilter|swscale', key), f'forbidden DLL {key}')
        headers = run(readobj, '--file-headers', '--coff-imports', src)
        require('IMAGE_FILE_MACHINE_ARM64' in headers, f'not ARM64: {src}')
        imports = sorted(set(re.findall(r'^  Name: (.+\.dll)\s*$', headers, re.M | re.I)), key=str.lower)
        entry = {'sha256': sha(src), 'imports': imports, 'origin': str(src)}
        if src.parent == a.prefix / 'bin':
            msys_path = '/clangarm64/bin/' + src.name
            package = run(pacman, '-Qqo', msys_path).strip()
            short = package.removeprefix('mingw-w64-clang-aarch64-')
            require(short in policy, f'unreviewed runtime package: {package}')
            entry['package'] = run(pacman, '-Q', package).strip()
            require(entry['package'].rsplit(' ', 1)[1] == policy[short]['version'], f'unreviewed package version: {entry["package"]}')
            entry['license'] = policy[short]['license']
            if package not in packages:
                dest = legal / short
                source = a.prefix / 'share/licenses' / short
                if source.is_dir() and any(source.iterdir()):
                    shutil.copytree(source, dest)
                else:
                    fallback = policy[short].get('source_license_fallback')
                    require(fallback, f'missing license texts: {package}')
                    source = a.inputs / fallback
                    texts = sorted(set(source.glob('COPYING*')) | set(source.glob('LICENSE*')) |
                                   set(source.glob('License')) | set(source.glob('AUTHORS*')))
                    require(texts, f'missing pinned source license texts: {package}')
                    dest.mkdir()
                    for text in texts:
                        shutil.copy2(text, dest / text.name)
                    if short == 'libidn2':
                        shutil.copy2(source / 'lib/idn2.h.in', dest / 'idn2.h.in')
                packages[package] = {'version': entry['package'], 'license': policy[short]['license'],
                                     'metadata': run(pacman, '-Qi', package)}
            # sdl2-compat dlopens SDL3: it is not a PE import.
            if short == 'sdl2-compat':
                queue.append(a.prefix / 'bin/SDL3.dll')
        inventory[key] = entry
        shutil.copy2(src, out / src.name)
        for dll in imports:
            matches = [d / dll for d in roots if (d / dll).is_file()]
            if dll.lower().startswith(('avcodec-', 'avutil-', 'swresample-')):
                require(matches and matches[0].parent == roots[0], 'FFmpeg must resolve privately')
            if matches:
                # Ordered roots deliberately override the stock FFmpeg DLLs.
                if not dll.lower().startswith(('avcodec-', 'avutil-', 'swresample-')):
                    require(all(sha(x) == sha(matches[0]) for x in matches), f'ambiguous import: {dll}')
                queue.append(matches[0])
            elif dll.lower().startswith(('api-ms-win-', 'ext-ms-win-')) or (system / dll).is_file():
                systems.add(dll.lower())
            else:
                raise ValueError(f'unresolved import {dll} from {src}')
    for f in ('LICENSE', 'THIRD_PARTY_NOTICES.md'):
        shutil.copy2(a.repo / f, out / f)
    shutil.copy2(a.repo / 'packaging/windows/LGPL-SOURCE-OFFER.md', out / 'LGPL-SOURCE-OFFER.md')
    shutil.copy2(a.ffmpeg / 'install/COPYING.LGPLv2.1', legal / 'COPYING.LGPLv2.1')
    shutil.copy2(a.nostrc / 'LICENSE', legal / 'nostrc-LICENSE')
    shutil.copytree(a.prefix / 'share/licenses/nsync', legal / 'nsync', dirs_exist_ok=True)
    shutil.copy2(a.secp / 'COPYING', legal / 'secp256k1-COPYING')
    shutil.copytree(a.inputs / 'libyuv-notices', legal / 'libyuv-source-notices')
    shutil.copy2(a.repo / 'imgui_vendor/LICENSE.txt', legal / 'imgui-LICENSE.txt')
    headers = a.ffmpeg.parent / 'headers'
    # These headers carry the complete upstream copyright/permission notices.
    shutil.copy2(headers / 'AMF/core/Platform.h', legal / 'AMF-Platform.h')
    shutil.copy2(headers / 'include/ffnvcodec/nvEncodeAPI.h', legal / 'NVIDIA-nvEncodeAPI.h')
    # Exact patched corresponding source is available offline to every installed user.
    with tarfile.open(out / 'ffmpeg-corresponding-source.tar.gz', 'w:gz') as tar:
        tar.add(a.ffmpeg / 'source', arcname='ffmpeg')
        tar.add(a.repo / 'packaging/ffmpeg', arcname='metadesk-recipe')
        tar.add(headers, arcname='build-headers')
        for f in ('configure-args.txt', 'profile.txt', 'configure.txt'):
            tar.add(a.ffmpeg / f, arcname='receipt/' + f)
        for f in ('config.h', 'config_components.h', 'ffbuild/config.log'):
            tar.add(a.ffmpeg / 'build' / f, arcname='receipt/' + f)
    (out / 'sources').mkdir(exist_ok=True)
    shutil.copy2(a.inputs / 'libidn2.tar.gz', out / 'sources/libidn2.tar.gz')
    require('libglib-2.0-0.dll' in inventory, 'expected dynamically linked GLib')
    require(not any('vterm' in k for k in inventory), 'libvterm must be static, not a DLL')
    require(not any('fipsnode' in k for k in inventory), 'the FIPS node must be static, not a DLL')
    node_map = (a.build / NODE_LIBRARY).with_suffix('.map')
    require(node_map.is_file(), f'no linker map for {NODE_LIBRARY}: {node_map}')
    node['archive_sha256'] = sha(a.fipsnode)
    node['link_proof'] = require_static_node(
        inventory[NODE_LIBRARY]['imports'], node_map.read_text(errors='replace'),
        run(readobj, '--sections', a.build / NODE_LIBRARY), run(readobj, '--sections', a.fipsnode))
    vterm['link_proof'] = {}
    for exe in VTERM_EXECUTABLES:
        link_map = (a.build / exe).with_suffix('.map')
        require(link_map.is_file(), f'no linker map for {exe}: {link_map}')
        vterm['link_proof'][exe] = require_static_vterm(
            exe, inventory[exe]['imports'], link_map.read_text(errors='replace'),
            run(readobj, '--sections', a.build / exe), vterm_archive)
    glib_source = stage_glib_source(a.inputs, out, lock)
    (out / 'runtime-manifest.json').write_text(json.dumps({
        'files': inventory, 'ca_bundle': ca_bundle, 'embedded_fips_node': node,
        'static_libraries': {'libvterm': vterm},
        'os_imports_not_bundled': sorted(systems), 'packages': packages,
        'glib_source_files': glib_source,
        'ffmpeg_source_sha256': sha(out / 'ffmpeg-corresponding-source.tar.gz')}, indent=2) + '\n')
    print(f'Staged {len(inventory)} ARM64 PE files; {len(packages)} MSYS2 runtime packages')


if __name__ == '__main__':
    main()
