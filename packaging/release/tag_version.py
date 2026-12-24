"""Return the public version for a release tag (without its leading v)."""
import re
import sys

tag = sys.argv[1]
number = r'(?:0|[1-9][0-9]*)'
if not re.fullmatch(rf'v{number}\.{number}\.{number}(?:-(?!dev$)[0-9A-Za-z]+(?:\.[0-9A-Za-z]+)*)?', tag):
    sys.exit(f'Invalid Metadesk release tag: {tag}')
print(tag[1:])
