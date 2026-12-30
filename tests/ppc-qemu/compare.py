#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""compare.py EXPECTED OUTPUT [NAMES]: compare two lists of "number value" lines, print what differs"""
import re
import sys

def load(path):
    found = {}
    for line in open(path, encoding='latin-1'):
        match = re.search(r'(?:^|[^0-9a-f])([0-9a-f]{4}) ([0-9a-f]{8})\s*$', line)
        if match:
            found.setdefault(int(match[1], 16), match[2])
    return found

expected, output = load(sys.argv[1]), load(sys.argv[2])
names = open(sys.argv[3]).read().split('\n') if len(sys.argv) > 3 else []
if not expected:
    sys.exit(f'FAIL no expected results in {sys.argv[1]}')
bad = [n for n in expected if output.get(n) != expected[n]]
for n in bad[:20]:
    print(f'  {names[n] if n < len(names) else format(n, "04x")}: expected {expected[n]}, got {output.get(n, "nothing")}')
extra = [n for n in output if n not in expected and n != 0x7fff]
for n in extra:
    print(f'  exception {n:04x} at {output[n]}')
if output.get(0x7fff) != '00000000':
    print('  the ROM did not come to its end')
if bad or extra or 0x7fff not in output:
    sys.exit(f'FAIL {len(bad)} of {len(expected)}')
print(f'PASS {len(expected)} results')
