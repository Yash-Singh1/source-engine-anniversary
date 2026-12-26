#!/usr/bin/env python3
"""Extract shader archives from Valve VPK v1/v2 directories into SHADER_ARCHIVES."""
import argparse
from pathlib import Path
import os
import re
import struct


def read_cstr(f):
    out = bytearray()
    while True:
        c = f.read(1)
        if not c or c == b"\0":
            return out.decode("utf-8", "replace")
        out += c


def entries(path):
    """Yield (name, archive_index, preload_bytes, offset, length)."""
    with open(path, "rb") as f:
        sig, ver = struct.unpack("<II", f.read(8))
        if sig != 0x55AA1234 or ver not in (1, 2):
            raise ValueError(f"{path}: not a VPK directory")
        tree_size, = struct.unpack("<I", f.read(4))
        header = 12
        if ver == 2:
            f.read(16)
            header = 28
        tree_end = header + tree_size
        while True:
            ext = read_cstr(f)
            if not ext:
                break
            while True:
                d = read_cstr(f)
                if not d:
                    break
                while True:
                    name = read_cstr(f)
                    if not name:
                        break
                    _crc, preload, idx, off, length, term = struct.unpack("<IHHIIH", f.read(18))
                    pre = f.read(preload)
                    full = (d + "/" if d.strip() else "") + name + ("." + ext if ext.strip() else "")
                    if idx == 0x7FFF:
                        off += tree_end
                    yield full, idx, pre, off, length


def archive_path(dirpath, idx):
    if idx == 0x7FFF:
        return dirpath
    return re.sub(r"_dir\.vpk$", f"_{idx:03d}.vpk", dirpath)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directories", nargs="+", metavar="PACK_dir.vpk")
    args = parser.parse_args()
    dest = Path(os.environ["SHADER_ARCHIVES"])
    dest.mkdir(parents=True, exist_ok=True)
    for directory in args.directories:
        count = 0
        for name, index, preload, offset, length in entries(directory):
            match = re.fullmatch(r"shaders/fxc/(\w+\.vcs)", name.lower())
            if not match:
                continue
            data = preload
            if length:
                with open(archive_path(directory, index), "rb") as stream:
                    stream.seek(offset)
                    data += stream.read(length)
            if len(data) != len(preload) + length:
                raise ValueError(f"{directory}: short read for {name}")
            path = dest / match[1]
            if path.exists():
                if path.read_bytes() != data:
                    raise ValueError(f"{directory}: different build of {name}, use a separate SHADER_ARCHIVES")
            else:
                path.write_bytes(data)
            count += 1
        print(f"{directory}: {count} shaders")


if __name__ == "__main__":
    main()
