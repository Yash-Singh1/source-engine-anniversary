#!/usr/bin/env python3
"""Merge recorded Metal shader pairs into the list installed with libtometal."""
import argparse
from collections import Counter, defaultdict
from pathlib import Path
from struct import Struct

# PairHeader and PairRow in mtlpreload.mm. Keep the game's path hash out of
# the distribution. Rows contain only shader identities and render pass state.
HEADER = Struct('<IIQIIQ')
MAGIC, VERSION, PROGRAMMABLE = 0x50544c4d, 2, 1
ROW_SIZE, LIMIT = 80, 8192


def checksum(data):
    h = 1469598103934665603
    for byte in data:
        h = (h ^ byte) * 1099511628211 & 0xffffffffffffffff
    return h


def read_rows(path):
    data = path.read_bytes()
    if len(data) < HEADER.size:
        raise ValueError(f'{path}: missing header')
    magic, version, game, mode, count, check = HEADER.unpack_from(data)
    if (magic, version, mode) != (MAGIC, VERSION, PROGRAMMABLE) or not game:
        raise ValueError(f'{path}: expected a programmable-blend user recording')
    rows = data[HEADER.size:]
    if not 0 < count <= LIMIT or len(rows) != count * ROW_SIZE or checksum(rows) != check:
        raise ValueError(f'{path}: corrupt recording')
    return [rows[i:i + ROW_SIZE] for i in range(0, len(rows), ROW_SIZE)]


def ranked(recordings):
    frequency = Counter()
    first = {}
    for recording in recordings:
        for index, row in enumerate(recording):
            frequency[row] += 1
            first[row] = min(first.get(row, index), index)
    return sorted(frequency, key=lambda r: (-frequency[r], first[r], r))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('recordings', type=Path, nargs='+', help='one directory per map')
    args = parser.parse_args()
    maps = defaultdict(list)
    for path in args.recordings:
        maps[path.parent.name.lower()].append(read_rows(path))

    # The first group covers maps with no recording. Rank each other group
    # independently so unrelated passes cannot occupy the compiler at spawn.
    groups = {0: ranked([ranked(r) for r in maps.values()])}
    for name in sorted(maps):
        groups[checksum(name.encode())] = ranked(maps[name])
    tag = Struct('<Q')
    rows = [tag.pack(key) + row for key, group in groups.items() for row in group]
    if len(rows) > LIMIT:
        parser.error(f'{len(rows)} rows exceed the factory limit of {LIMIT}')
    data = b''.join(rows)
    header = HEADER.pack(MAGIC, VERSION, 0, PROGRAMMABLE, len(rows), checksum(data))
    output = Path(__file__).with_name('tometal.pairs')
    output.write_bytes(header + data)
    print(f'{len(groups[0])} pairs from {len(maps)} maps written to {output}')


if __name__ == '__main__':
    main()
