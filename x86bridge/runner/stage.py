#!/usr/bin/env python3
"""Build a game root for x86bridge-run that never writes into the mod or Steam folders.

    <stage>/root/hl2.exe, bin           links into the guest engine build
    <stage>/root/{hl2,episodic,ep2,platform}
                                         real directories with one link per Steam file
    <stage>/root/<mod>                   real directory; large content is linked, everything
                                         the engine writes is a real file or directory

Files the engine rewrites in place (cfg, sound caches, node graphs) are copied. Running the
script again refreshes the links and keeps existing copies, so saves and configs survive.
--fresh removes <stage>/root first.
"""
import argparse
import os
from pathlib import Path
import shutil

HERE = Path(__file__).resolve().parent
MODS = Path("/Volumes/Storage/sco/mods")
CONTENT = ("hl2", "episodic", "ep2", "platform")
# Engine-written files that live among the Steam content.
COPY_SUFFIXES = {".cache", ".dt", ".cfg", ".vdf", ".db", ".lst"}
# Mod directories whose own entries are linked one by one, so new files land in the stage.
SHALLOW = ("bin", "resource", "scripts", "sound")
ROOT_EXTRAS = ("mapbase",)
SCRATCH = ("cfg", "custom", "save", "screenshots", "maps", "maps/graphs", "maps/soundcache")


def link(target, name):
    if name.is_symlink():
        if os.readlink(name) == str(target):
            return
        name.unlink()
    elif name.exists():
        return  # A real file the engine or an earlier run owns.
    name.symlink_to(target)


def copy(source, destination):
    if destination.is_symlink():
        destination.unlink()
    if not destination.exists():
        shutil.copyfile(source, destination)


def real_directory(path):
    if path.is_symlink():
        path.unlink()
    path.mkdir(parents=True, exist_ok=True)


def mirror(source, destination):
    """Real directories, linked files. Engine-written files are copied."""
    real_directory(destination)
    for entry in sorted(source.iterdir()):
        target = destination / entry.name
        if entry.is_dir() and entry.name.lower() == "save":
            # The player's own saves (hl2/save holds HL2's and hl2_complete's): never linked,
            # so a test run cannot load them; links from earlier stages are removed.
            real_directory(target)
            for item in target.iterdir():
                if item.is_symlink() and os.readlink(item).startswith(str(entry) + os.sep):
                    item.unlink()
            continue
        if entry.is_dir():
            mirror(entry, target)
        elif entry.suffix.lower() in COPY_SUFFIXES or entry.parent.name.lower() == "cfg":
            copy(entry, target)
        else:
            link(entry, target)


def stage_mod(source, destination):
    real_directory(destination)
    for name in SCRATCH:
        real_directory(destination / name)
    for entry in sorted(source.iterdir()):
        target = destination / entry.name
        if entry.name == "cfg":
            for file in sorted(entry.rglob("*")):
                if file.is_dir():
                    real_directory(target / file.relative_to(entry))
                else:
                    copy(file, target / file.relative_to(entry))
        elif entry.name == "maps":
            for item in sorted(entry.iterdir()):
                if item.name == "graphs":
                    for graph in item.iterdir():
                        copy(graph, target / "graphs" / graph.name)
                else:
                    link(item, target / item.name)
        elif entry.name == "mapbase":
            # The engine writes sound caches beside the Mapbase VPKs.
            mirror(entry, target)
        elif entry.name in ("save", "custom", "screenshots"):
            for item in sorted(entry.iterdir()):
                link(item, target / item.name)
        elif entry.is_dir() and entry.name in SHALLOW:
            real_directory(target)
            for item in sorted(entry.iterdir()):
                link(item, target / item.name)
        elif entry.is_file() and (entry.suffix.lower() in COPY_SUFFIXES and entry.suffix.lower() != ".txt"):
            copy(entry, target)
        else:
            link(entry, target)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--stage", type=Path, default=MODS / "rtbr-stage")
    mod_options = parser.add_mutually_exclusive_group()
    mod_options.add_argument("--mod", type=Path, default=MODS / "rtbr/RaisingTheBarRedux_Release")
    mod_options.add_argument("--no-mod", action="store_true", help="stage only the base game")
    parser.add_argument("--mod-name", default="rtbr", help="directory name of the staged mod")
    parser.add_argument("--steam", type=Path,
                        default=Path("/Volumes/Expansion/SteamLibrary/steamapps/common/Half-Life 2"))
    parser.add_argument("--engine", type=Path, default=HERE.parent / "guest-build/out")
    parser.add_argument("--fresh", action="store_true", help="remove the staged root first")
    args = parser.parse_args()
    mod = None if args.no_mod else args.mod.resolve()
    steam, engine = args.steam.resolve(), args.engine.resolve()
    stage = args.stage.resolve()
    for protected in ((mod, steam) if mod else (steam,)):
        if stage == protected or protected in stage.parents or stage in protected.parents:
            parser.error(f"the stage must be separate from {protected}")
    required_files = [steam / "hl2/hl2_misc_dir.vpk", engine / "hl2.exe"]
    if mod:
        required_files.append(mod / "gameinfo.txt")
    for required in required_files:
        if not required.is_file():
            parser.error(f"missing {required}")
    root = stage / "root"
    if args.fresh and root.exists():
        shutil.rmtree(root)  # Removes links themselves; it never follows them.
    root.mkdir(parents=True, exist_ok=True)
    link(engine / "hl2.exe", root / "hl2.exe")
    link(engine / "bin", root / "bin")
    for name in CONTENT:
        mirror(steam / name, root / name)
    if mod:
        stage_mod(mod, root / args.mod_name)
        # A standalone Steam mod (Entropy : Zero 2) ships Mapbase beside its game dir, and its
        # gameinfo mounts it through |all_source_engine_paths|: staged at the root like content.
        for name in ROOT_EXTRAS:
            if (mod.parent / name).is_dir() and (mod.parent / "hl2.exe").is_file():
                mirror(mod.parent / name, root / name)
        # Scripts for unattended runs (see NOTES.md).
        for script in (HERE / "cfg").glob("*.cfg"):
            shutil.copyfile(script, root / args.mod_name / "cfg" / script.name)
    print(root)


if __name__ == "__main__":
    main()
