# SPDX-License-Identifier: MIT
"""Build the synthetic test table from the same descriptors as the stock-image tests."""
import json
from pathlib import Path
import re
import sys

LAYOUTS = {'SGOLD': 'SGOLD', 'SGOLD2': 'SGOLD2', 'SGOLD2_ELKA': 'ELKA'}


def rows(profiles):
    seen = set()
    for filename, platform, volumes in profiles:
        if not re.fullmatch(r'[A-Za-z0-9_.-]+', filename) or filename in seen:
            raise ValueError(f'invalid or duplicate phone {filename!r}')
        seen.add(filename)
        layout = LAYOUTS[platform]
        names = ('FFS', 'FFS_B', 'FFS_C') if layout == 'SGOLD' else ('FFS_0', 'FFS_1', 'FFS_2')
        if tuple(v[0] for v in volumes) != names:
            raise ValueError(f'{filename}: missing or unexpected drives')
        used = set()
        for name, size, count, chunk, runs in volumes:
            chunks = (1024, 2048) if layout == 'SGOLD' else (1024, 2048, 4096)
            if size != (262144 if layout == 'ELKA' else 131072) or chunk not in chunks or not 1 <= count <= 1100:
                raise ValueError(f'{filename}/{name}: unsupported geometry')
            sectors = []
            for start, length in runs:
                if start < 0 or start % size or length <= 0:
                    raise ValueError(f'{filename}/{name}: invalid sector range')
                sectors.extend(range(start, start + length * size, size))
            if len(sectors) != count or len(set(sectors)) != count or used.intersection(sectors):
                raise ValueError(f'{filename}/{name}: inconsistent sector table')
            used.update(sectors)
            # S75/SL75 map the lowest address first but scan from the first
            # firmware descriptor. SGOLD's adapter exposes descriptor order.
            order = sectors if layout == 'SGOLD' else sorted(sectors)
            first = order.index(sectors[0])
            if order[first:] + order[:first] != sectors:
                raise ValueError(f'{filename}/{name}: unsupported scan order')
            yield (f'{{"{filename}", "{name}", SIEFFS_LAYOUT_{layout}, {size}, '
                   f'{count}, {chunk}, {first}}},')
    if not seen:
        raise ValueError('no phone profiles')


if __name__ == '__main__':
    profiles = json.loads(Path(sys.argv[1]).read_text())
    Path(sys.argv[2]).write_text(''.join(line + '\n' for line in rows(profiles)))
