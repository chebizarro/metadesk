"""Map the public Metadesk version to the Windows Installer version."""
import re
import sys


def product_version(version):
    if re.fullmatch(r'(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)-dev', version):
        return '0.0.0'
    match = re.fullmatch(
        r'(0|[1-9][0-9]{0,2})\.(0|[1-9][0-9]{0,2})\.(0|[1-9][0-9]{0,2})'
        r'(?:-(alpha|beta|rc)\.([1-9][0-9]?))?', version)
    if not match:
        raise ValueError(f'Unsupported MSI release version: {version}')
    major, minor, patch = map(int, match.group(1, 2, 3))
    phase, number = match.group(4, 5)
    if max(major, minor, patch) > 255 or (number and int(number) > 63):
        raise ValueError(f'MSI release version exceeds field limits: {version}')
    slot = {'alpha': 0, 'beta': 64, 'rc': 128}[phase] + int(number) if phase else 255
    return f'{major}.{minor}.{patch * 256 + slot}'


if __name__ == '__main__':
    try:
        print(product_version(sys.argv[1]))
    except ValueError as exc:
        sys.exit(str(exc))
