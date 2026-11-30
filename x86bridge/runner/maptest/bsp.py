"""Read the parts of RTBR's BSPs that the map tests need."""
from functools import lru_cache
import math
import os
from pathlib import Path
import re
import struct

MOD = Path(os.environ.get("RTBR_ROOT", "/Volumes/Storage/sco/mods/rtbr/RaisingTheBarRedux_Release"))
MAPS = MOD / "maps"

# Campaign order by chapter (cfg/chapter*.cfg and the trigger_changelevel graph).
CHAPTERS = [
    ("menu", ["background_01", "background_03"]),
    ("ch01", ["rtbr_d1_intro"]),
    ("ch02", ["rtbr_d1_trainstation01", "rtbr_d1_terminal", "rtbr_d1_freetvs", "rtbr_d1_industrial",
              "rtbr_d1_lab01", "rtbr_d1_lab02"]),
    ("ch03", ["rtbr_d1_construction01", "rtbr_d1_construction02", "rtbr_d1_consulplaza01",
              "rtbr_d1_consulplaza02", "rtbr_d1_arcade", "rtbr_d1_underground"]),
    ("ch04", ["rtbr_d2_innercanals", "rtbr_d2_facility01", "rtbr_d2_facility02", "rtbr_d2_outercanals01",
              "rtbr_d2_outercanals02", "rtbr_d2_outercanals03"]),
    ("ch05", ["rtbr_d2_eliden", "rtbr_d2_elicollapse"]),
    ("ch06", ["rtbr_d2_quarrytown_vista", "rtbr_d2_quarrytown01", "rtbr_d2_quarrytown02",
              "rtbr_d2_quarrytown03", "rtbr_d2_quarrytown04", "rtbr_d2_minetown"]),
    ("ch07", ["rtbr_d3_wastelandvista", "rtbr_d3_wasteland01", "rtbr_d3_wasteland02a",
              "rtbr_d3_wasteland02b"]),
    ("ch08", ["rtbr_d3_antlioncave01", "rtbr_d3_antlioncave02", "rtbr_d3_cave_climax"]),
    ("ch09", ["rtbr_d3_wastelandjeep01", "rtbr_d3_wastelandjeep02"]),
    ("ch10", ["rtbr_d3_wasteland_depotyard", "rtbr_d3_wastelanddepot01", "rtbr_d3_wastelanddepot02",
              "rtbr_d3_wastelanddepot03", "rtbr_d3_wastelandbridge"]),
]
ORDER = [m for _, maps in CHAPTERS for m in maps]
CHAPTER_OF = {m: c for c, maps in CHAPTERS for m in maps}


def lump(name, index):
    with open(MAPS / f"{name}.bsp", "rb") as f:
        header = f.read(8 + 64 * 16)
        assert header[:4] == b"VBSP"
        offset, length = struct.unpack_from("<ii", header, 8 + index * 16)
        f.seek(offset)
        data = f.read(length)
    if data[:4] == b"LZMA":
        import lzma
        actual, packed = struct.unpack_from("<II", data, 4)
        data = lzma.decompress(data[12:17] + struct.pack("<Q", actual) + data[17:17 + packed],
                               format=lzma.FORMAT_ALONE)
    return data


def vector(text):
    try:
        values = tuple(float(v) for v in text.split())
        return values if len(values) == 3 else None
    except (AttributeError, ValueError):
        return None


@lru_cache(maxsize=None)
def entities(name):
    text = lump(name, 0).rstrip(b"\0").decode("latin-1")
    result = []
    for block in re.finditer(r"\{(.*?)\n\}", text, re.S):
        pairs = re.findall(r'"([^"]*)"\s+"([^"]*)"', block.group(1))
        entity = {}
        for key, value in pairs:
            entity.setdefault(key.lower(), value)
        result.append(entity)
    return result


@lru_cache(maxsize=None)
def models(name):
    data = lump(name, 14)
    return [struct.unpack_from("<9f", data, i) for i in range(0, len(data), 48)]


def center(name, entity):
    """World centre of a brush entity's bounds, or the entity origin."""
    origin = vector(entity.get("origin", "")) or (0.0, 0.0, 0.0)
    model = entity.get("model", "")
    if not model.startswith("*"):
        return origin
    b = models(name)[int(model[1:])]
    return tuple((b[i] + b[i + 3]) / 2 + origin[i] for i in range(3))


def bounds(name, entity):
    origin = vector(entity.get("origin", "")) or (0.0, 0.0, 0.0)
    b = models(name)[int(entity["model"][1:])]
    return ([b[i] + origin[i] for i in range(3)], [b[i + 3] + origin[i] for i in range(3)])


def changelevels(name):
    result = []
    for e in entities(name):
        if e.get("classname") != "trigger_changelevel":
            continue
        result.append(dict(model=e.get("model"), name=e.get("targetname", ""), to=e.get("map"),
                           landmark=e.get("landmark"), flags=int(e.get("spawnflags", "0") or 0),
                           disabled=e.get("startdisabled", "0") == "1", center=center(name, e),
                           bounds=bounds(name, e)))
    return result


def landmark(name, landmark_name):
    for e in entities(name):
        if e.get("classname") == "info_landmark" and e.get("targetname", "").lower() == landmark_name.lower():
            return vector(e.get("origin", ""))
    return None


def transition_volumes(name, landmark_name):
    return [(center(name, e), bounds(name, e)) for e in entities(name)
            if e.get("classname") == "trigger_transition" and e.get("targetname", "").lower() == landmark_name.lower()]


@lru_cache(maxsize=None)
def water(name):
    """Centres and areas of upward water surfaces, largest first, merged on a 1024 unit grid."""
    vertices = lump(name, 3)
    texdata = lump(name, 2)
    texinfo = lump(name, 6)
    faces = lump(name, 7)
    edges = lump(name, 12)
    surfedges = lump(name, 13)
    names = lump(name, 43)
    table = lump(name, 44)

    def material(index):
        td = struct.unpack_from("<i", texinfo, index * 72 + 68)[0]
        if td < 0:
            return ""
        name_id = struct.unpack_from("<i", texdata, td * 32 + 12)[0]
        start = struct.unpack_from("<i", table, name_id * 4)[0]
        return names[start:names.index(b"\0", start)].decode("latin-1").lower()

    cells = {}
    for i in range(0, len(faces), 56):
        first, count, info = struct.unpack_from("<ihh", faces, i + 4)
        if info < 0 or count < 3:
            continue
        mat = material(info)
        if not re.search(r"water|slime|toxic", mat) or re.search(r"beneath|bottom|splash|stain|tile|pipe|metal", mat):
            continue
        points = []
        for j in range(first, first + count):
            edge = struct.unpack_from("<i", surfedges, j * 4)[0]
            v = struct.unpack_from("<HH", edges, abs(edge) * 4)[0 if edge >= 0 else 1]
            points.append(struct.unpack_from("<3f", vertices, v * 12))
        if max(p[2] for p in points) - min(p[2] for p in points) > 1:
            continue
        area = 0.0
        for a, b in zip(points[1:], points[2:]):
            u = [a[k] - points[0][k] for k in range(3)]
            w = [b[k] - points[0][k] for k in range(3)]
            area += abs(u[0] * w[1] - u[1] * w[0]) / 2
        middle = [sum(p[k] for p in points) / len(points) for k in range(3)]
        key = (round(middle[0] / 1024), round(middle[1] / 1024), round(middle[2] / 64))
        cell = cells.setdefault(key, [0.0, 0.0, 0.0, 0.0, mat])
        for k in range(3):
            cell[k] += middle[k] * area
        cell[3] += area
    result = [((c[0] / c[3], c[1] / c[3], c[2] / c[3]), c[3], c[4]) for c in cells.values() if c[3] > 4096]
    return sorted(result, key=lambda r: -r[1])


def viewpoints(name, count=7):
    """Spread-out standing positions inside the level: AI nodes, NPCs and spawn points."""
    candidates = []
    for e in entities(name):
        c = e.get("classname", "")
        origin = vector(e.get("origin", ""))
        if origin and (c in ("info_node", "info_player_start", "info_landmark") or c.startswith("npc_")
                       or c.startswith("info_node_hint") or c.startswith("prop_physics")
                       or c.startswith("item_") or c.startswith("weapon_")):
            candidates.append((origin, c))
    starts = [p for p, c in candidates if c == "info_player_start"]
    nodes = [p for p, c in candidates if c != "info_player_start"]
    if not nodes:
        nodes = [vector(e["origin"]) for e in entities(name)
                 if e.get("classname") in ("light", "light_spot", "prop_static", "prop_dynamic") and vector(e.get("origin", ""))]
    chosen = starts[:1] or nodes[:1]
    picked = []
    while nodes and len(picked) < count:
        best = max(nodes, key=lambda p: min(math.dist(p, q) for q in chosen))
        if min(math.dist(best, q) for q in chosen) < 256:
            break
        picked.append(best)
        chosen.append(best)
    return picked
