#!/usr/bin/env python3
"""Read Valve VPK (v1/v2) directory files.

    vpkdir.py list  <x_dir.vpk> [regex]       path, archive index, size
    vpkdir.py archives <x_dir.vpk> <regex>... archive indices holding matches
    vpkdir.py extract <x_dir.vpk> <outdir> <regex>...
                                              copy matching files out of the
                                              archives next to the _dir.vpk
"""
import os
import re
import struct
import sys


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
        if sig != 0x55AA1234:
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


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    cmd, dirpath = argv[1], argv[2]
    if cmd == "list":
        rx = re.compile(argv[3] if len(argv) > 3 else ".")
        for name, idx, pre, off, length in entries(dirpath):
            if rx.search(name):
                print(f"{idx:5d} {len(pre) + length:12d} {name}")
    elif cmd == "archives":
        rxs = [re.compile(r) for r in argv[3:]]
        need = {}
        for name, idx, pre, off, length in entries(dirpath):
            if any(r.search(name) for r in rxs) and length:
                need[idx] = need.get(idx, 0) + length
        for idx in sorted(need):
            print(f"{idx} {need[idx]}")
    elif cmd == "extract":
        outdir = argv[3]
        rxs = [re.compile(r) for r in argv[4:]]
        n = 0
        for name, idx, pre, off, length in entries(dirpath):
            if not any(r.search(name) for r in rxs):
                continue
            data = pre
            if length and not os.path.exists(archive_path(dirpath, idx)):
                print(f"skipped {name}: archive {idx} not present", file=sys.stderr)
                continue
            if length:
                with open(archive_path(dirpath, idx), "rb") as a:
                    a.seek(off)
                    data += a.read(length)
            dst = os.path.join(outdir, name)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, "wb") as o:
                o.write(data)
            n += 1
        print(f"extracted {n} files", file=sys.stderr)
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
