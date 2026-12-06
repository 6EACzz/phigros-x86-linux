#!/usr/bin/env python3
"""Dump a shared library's exported symbols to a flat "TYPE NAME" text file, so the
proxy sources can be diffed against the vendor library's actual export table."""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from elfdump import Elf, STYPES, BINDS

def main(src, out):
    e = Elf(src)
    rows = []
    for s in e.dynsym():
        if s['shndx'] == 0 or s['vis'] != 0:   # undefined / non-default visibility
            continue
        rows.append('%s %s' % (STYPES.get(s['type'], 'OTHER'), s['name']))
    rows.sort(key=lambda r: r.split(' ', 1)[1])
    with open(out, 'w') as f:
        f.write('# %s: %d exported symbols (from the vendor library)\n' % (os.path.basename(src), len(rows)))
        f.write('\n'.join(rows) + '\n')
    print('%-16s %4d exports -> %s' % (os.path.basename(src), len(rows), out))

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
