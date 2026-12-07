"""Lists the texts (ASCII and UTF-16, five characters or more) in a binary file, optionally only those a regular
expression matches (case ignored). Development helper; own code.   strings.py <file> [regex]"""
import re
import sys

sys.stdout.reconfigure(errors='backslashreplace')


def main():
    data = open(sys.argv[1], 'rb').read()
    want = re.compile(sys.argv[2], re.I) if len(sys.argv) > 2 else None
    seen = set()
    for m in re.finditer(rb'[\x20-\x7e]{5,}', data):
        seen.add((m.start(), m.group().decode()))
    for m in re.finditer(rb'(?:[\x20-\x7e]\x00){5,}', data):
        seen.add((m.start(), 'L:' + m.group().decode('utf-16-le')))
    for at, text in sorted(seen):
        if want is None or want.search(text):
            print(f'{at:#x} {text[:200]}')


main()
