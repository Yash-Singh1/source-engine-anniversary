"""Which files the mod's search paths provide, to tell missing content from engine bugs."""
from functools import lru_cache
import io
import os
from pathlib import Path
import struct
import zipfile

import bsp

STEAM = Path(os.environ.get("HL2_ROOT", "/Volumes/Expansion/SteamLibrary/steamapps/common/Half-Life 2"))
VPKS = ("mapbase/mapbase_shared/shared_content_v7_0_dir.vpk",)
STEAM_VPKS = ("hl2/hl2_lv", "ep2/ep2_english", "ep2/ep2_pak", "episodic/ep1_english", "episodic/ep1_pak",
              "hl2/hl2_english", "hl2/hl2_pak", "hl2/hl2_textures", "hl2/hl2_sound_vo_english",
              "hl2/hl2_sound_misc", "hl2/hl2_misc", "platform/platform_misc")


def vpk_entries(path):
    """(name, preload bytes, archive index, offset, length) for each file in a VPK directory."""
    data = path.read_bytes()
    signature, version, size = struct.unpack_from("<III", data)
    assert signature == 0x55AA1234
    position = header = 12 if version == 1 else 28

    def text():
        nonlocal position
        end = data.index(b"\0", position)
        value = data[position:end].decode("latin-1")
        position = end + 1
        return value

    while extension := text():
        while directory := text():
            while name := text():
                _, preload, archive, offset, length = struct.unpack_from("<IHHII", data, position)
                position += 18
                body = data[position:position + preload]
                position += preload
                prefix = "" if directory == " " else directory + "/"
                if archive == 0x7FFF:
                    offset += header + size
                yield f"{prefix}{name}.{extension}".lower(), body, archive, offset, length


@lru_cache(maxsize=None)
def index():
    files = set()
    loose = [bsp.MOD, *(bsp.MOD / "mapbase").glob("mapbase_*"), STEAM / "hl2", STEAM / "ep2",
             STEAM / "episodic", STEAM / "platform", *(bsp.MOD / "custom").glob("*/")]
    for root in loose:
        for directory, _, names in os.walk(root):
            relative = os.path.relpath(directory, root).replace(os.sep, "/")
            prefix = "" if relative == "." else relative + "/"
            files.update((prefix + n).lower() for n in names)
    for name in VPKS:
        files.update(entry[0] for entry in vpk_entries(bsp.MOD / name))
    for name in STEAM_VPKS:
        path = STEAM / f"{name}_dir.vpk"
        if path.exists():
            files.update(entry[0] for entry in vpk_entries(path))
    for path in (bsp.MOD / "custom").glob("*.vpk"):
        files.update(entry[0] for entry in vpk_entries(path))
    return files


@lru_cache(maxsize=None)
def packed(mapname):
    """Files embedded in the map's pakfile lump."""
    data = bsp.lump(mapname, 40)
    if not data:
        return frozenset()
    with zipfile.ZipFile(io.BytesIO(data)) as archive:
        return frozenset(n.replace("\\", "/").lower() for n in archive.namelist())


def exists(path, mapname=None):
    path = path.replace("\\", "/").lower().lstrip("/")
    while "//" in path:
        path = path.replace("//", "/")
    return path in index() or (mapname is not None and path in packed(mapname))


def read(path, mapname=None):
    """The bytes of a file as the game would find it, or None."""
    path = path.replace("\\", "/").lower().lstrip("/")
    if mapname and path in packed(mapname):
        with zipfile.ZipFile(io.BytesIO(bsp.lump(mapname, 40))) as archive:
            return archive.read(next(n for n in archive.namelist() if n.replace("\\", "/").lower() == path))
    for root in (bsp.MOD, STEAM / "ep2", STEAM / "episodic", STEAM / "hl2"):
        if (root / path).is_file():
            return (root / path).read_bytes()
    vpks = [bsp.MOD / v for v in VPKS] + [STEAM / f"{v}_dir.vpk" for v in STEAM_VPKS]
    for vpk in vpks:
        if not vpk.exists():
            continue
        for name, preload, archive, offset, length in vpk_entries(vpk):
            if name == path:
                if length:
                    source = vpk if archive == 0x7FFF else vpk.with_name(vpk.name.replace("_dir", f"_{archive:03d}"))
                    with open(source, "rb") as f:
                        f.seek(offset)
                        preload += f.read(length)
                return preload
    return None
