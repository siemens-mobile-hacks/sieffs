#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Condenses an emulator FLASH trace (pmb887x-emu, `--trace 'FLASH*'`) into flash operations.

    trace-ops.py TRACE LO HI [N]        the first N operations at addresses in [LO, HI)
    trace-ops.py TRACE LO HI rules      replays the EL71's program regions (doc/stock-ffs.md, F4)
                                        over [LO, HI) and counts the programs a chip would refuse

LO and HI are hexadecimal byte addresses as the trace prints them. Consecutive word writes of one
buffered program are joined into one PROG line; erases are ERASE lines.
"""
import re
import sys

WORD = re.compile(r'program word \[(\d)\]: ([0-9A-F]+) to ([0-9A-F]+)')
SINGLE = re.compile(r'program single word \[(\d)\]: ([0-9A-F]+) to ([0-9A-F]+)')
ERASE = re.compile(r'erase.*?([0-9A-F]{8}) ?\.\.\. ?([0-9A-F]{8})')
REGION = 0x400


def operations(path):
    """Yields the trace's programs and erases in order, over the whole flash."""
    prog = None
    for line in open(path, 'r', errors='replace'):
        m = SINGLE.search(line)
        if m:
            if prog:
                yield prog
            prog = None
            w = int(m.group(1))
            yield {'kind': 'word', 'addr': int(m.group(3), 16), 'width': w,
                  'value': int(m.group(2), 16) & ((1 << (8 * w)) - 1), 'time': line[1:line.index(']')].strip()}
            continue
        m = WORD.search(line)
        if m:
            addr, width = int(m.group(3), 16), int(m.group(1))
            if prog and prog['end'] == addr:
                prog['data'] += int(m.group(2), 16).to_bytes(4, 'little')[:width]
            else:
                if prog:
                    yield prog
                prog = {'kind': 'prog', 'addr': addr, 'time': line[1:line.index(']')].strip(),
                        'data': int(m.group(2), 16).to_bytes(4, 'little')[:width]}
            prog['end'] = addr + width
            continue
        m = ERASE.search(line)
        if m and 'erase' in line.lower():
            if prog:
                yield prog
            prog = None
            yield {'kind': 'erase', 'addr': int(m.group(1), 16), 'size': int(m.group(2), 16) - int(m.group(1), 16) + 1,
                   'time': line[1:line.index(']')].strip()}
    if prog:
        yield prog


def half_words(op):
    """(address, value) of the 16 bit words a program writes."""
    d = op['data'] if op['kind'] == 'prog' else op['value'].to_bytes(op['width'], 'little')
    return [(op['addr'] + i, int.from_bytes(d[i:i + 2], 'little')) for i in range(0, len(d) - 1, 2)]


def rules(ops):
    """Replays the EL71's program regions over the operations; returns the counts."""
    mode = {}   # region: 'control' or 'object'
    counts = {'programs': 0, 'control': 0, 'object first': 0, 'into an object-mode region': 0,
              'B half into a control-mode region': 0, "object-mode program not at its region's first byte": 0,
              'word program into an object-mode region': 0}
    bad = []
    for op in ops:
        if op['kind'] == 'erase':
            for r in range(op['addr'] & ~(REGION - 1), op['addr'] + op['size'], REGION):
                mode.pop(r, None)
            continue
        region = op['addr'] & ~(REGION - 1)
        words = half_words(op)
        written = [(a, v) for a, v in words if v != 0xFFFF]
        if not written:
            continue
        b_half = any(a & 0x10 for a, _ in written)
        counts['programs'] += 1
        was = mode.get(region)
        if op['kind'] == 'word' and was == 'object':
            counts['word program into an object-mode region'] += 1
            bad.append(op)
        elif was == 'object':
            counts['into an object-mode region'] += 1
            bad.append(op)
        elif b_half and was == 'control':
            counts['B half into a control-mode region'] += 1
            bad.append(op)
        elif b_half:
            mode[region] = 'object'
            if op['addr'] == region:
                counts['object first'] += 1
            else:
                counts["object-mode program not at its region's first byte"] += 1
                bad.append(op)
        else:
            mode.setdefault(region, 'control')
            counts['control'] += 1
    return counts, bad


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 2
    lo, hi = int(sys.argv[2], 16), int(sys.argv[3], 16)
    ops = [o for o in operations(sys.argv[1]) if lo <= o['addr'] < hi]
    if len(sys.argv) > 4 and sys.argv[4] == 'rules':
        counts, bad = rules(ops)
        for k, v in counts.items():
            print(f'{v:7d}  {k}')
        for op in bad[:20]:
            print('  refused: %08X %d bytes %s' % (op['addr'], len(op.get('data', b'')), op.get('data', b'')[:32].hex()))
        return 0
    n = int(sys.argv[4]) if len(sys.argv) > 4 else 200
    print(f'{len(ops)} operations in [0x{lo:X}, 0x{hi:X})')
    for op in ops[:n]:
        if op['kind'] == 'prog':
            print(f"{op['time']:>12s}  PROG   {op['addr']:08X}  {len(op['data']):4d} bytes  {op['data'][:48].hex()}")
        elif op['kind'] == 'word':
            print(f"{op['time']:>12s}  WORD   {op['addr']:08X}  {op['value'] & ((1 << (8 * op['width'])) - 1):0{2 * op['width']}X}")
        else:
            print(f"{op['time']:>12s}  ERASE  {op['addr']:08X}  {op['size'] // 1024} KiB")
    return 0


if __name__ == '__main__':
    sys.exit(main())
