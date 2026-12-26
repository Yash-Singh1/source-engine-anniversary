#!/usr/bin/env python3
"""Read stock VCS v5/v6 shader archives."""
import os
import bz2
import lzma
from pathlib import Path
import struct


def decompress(kind, data):
    if kind == 0:
        return bz2.decompress(data)
    if kind == 0x80000000:
        return data
    if kind != 0x40000000:
        raise ValueError(f"unknown compression 0x{kind:x}")
    signature, plain_size, packed_size, properties, dictionary = struct.unpack_from("<4sIIBI", data)
    if signature != b"LZMA" or packed_size != len(data) - 17:
        raise ValueError("invalid Valve LZMA block")
    pb, remainder = divmod(properties, 45)
    lp, lc = divmod(remainder, 9)
    decoder = lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=[
        {"id": lzma.FILTER_LZMA1, "dict_size": dictionary, "lc": lc, "lp": lp, "pb": pb}
    ])
    output = decoder.decompress(data[17:], max_length=plain_size)
    if len(output) != plain_size:
        raise ValueError("short Valve LZMA block")
    return output


def layout(data):
    """(dynamic count, centroid mask, [(static key, start, end)], [(alias key, target key)])."""
    version, _, dynamic_count, _, centroid, record_count, _ = struct.unpack_from("<7I", data)
    if version not in (5, 6) or not dynamic_count or not record_count:
        raise ValueError(f"unsupported VCS header, version {version}")
    records = [struct.unpack_from("<II", data, 28 + 8 * i) for i in range(record_count)]
    alias_offset = 28 + 8 * record_count
    aliases = []
    if version == 6:
        count, = struct.unpack_from("<I", data, alias_offset)
        aliases = [struct.unpack_from("<II", data, alias_offset + 4 + 8 * i) for i in range(count)]
        alias_offset += 4 + 8 * count
    spans = []
    for (key, start), (_, end) in zip(records, records[1:]):
        if not alias_offset <= start < end <= len(data):
            raise ValueError("invalid static combo offset")
        spans.append((key, start, end))
    return dynamic_count, centroid, spans, aliases


def static_combo(data, key, start, end, dynamic_count):
    """{dynamic combo: bytecode} for one static combo record."""
    combos = {}
    while start + 4 <= end:
        size, = struct.unpack_from("<I", data, start)
        start += 4
        if size == 0xFFFFFFFF:
            return combos
        kind, size = size & 0xC0000000, size & 0x3FFFFFFF
        if size > end - start:
            raise ValueError("compressed block extends beyond static combo")
        block = decompress(kind, data[start:start + size])
        start += size
        cursor = 0
        view = memoryview(block)
        while cursor < len(block):
            index, length = struct.unpack_from("<II", block, cursor)
            cursor += 8
            if length < 8 or length % 4 or cursor + length > len(block):
                raise ValueError("invalid D3D bytecode length")
            bytecode = bytes(view[cursor:cursor + length])
            if bytecode[-4:] != b"\xff\xff\x00\x00":
                raise ValueError("missing D3D shader end token")
            # The engine accepts both relative and absolute combo IDs.
            index = index - key * dynamic_count if index >= key * dynamic_count else index
            if index >= dynamic_count or index in combos:
                raise ValueError(f"invalid or duplicate dynamic combo {index}")
            combos[index] = bytecode
            cursor += length
    raise ValueError("missing static combo end marker")


def header(data):
    """(version, total combos, dynamic combos, flags, centroid mask, static records, crc)."""
    return struct.unpack_from("<7I", data)


def retail(name):
    data = (Path(os.environ["SHADER_ARCHIVES"]) / (name + ".vcs")).read_bytes()
    dynamic_count, _, spans, aliases = layout(data)
    where = {key: (start, end) for key, start, end in spans}
    keys = sorted([(key, key) for key, _, _ in spans] + list(aliases))
    return data, dynamic_count, keys, where
