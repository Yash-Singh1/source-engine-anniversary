#!/usr/bin/env python3
"""Game root for the native engine with x86bridge in process, for unattended tests.

    stage_native.py --install <waf install --destdir> --bridge <x86bridge build>
                    [--stage <dir>] [--mod <dir> | --no-mod] [--mod-name <name>] [--steam-api <dll>] [--fresh]
    stage_native.py --tool <installed source_native tool> --bridge <x86bridge build> ...

<stage>/root/{hl2,episodic,ep2,platform,hl2_complete,lostcoast} are real directories with one
link per Steam file, and <stage>/root/<mod> a real directory whose large content is linked,
so nothing the engine writes reaches the Steam or mod folders. Files the engine rewrites in
place (cfg, sound caches, node graphs) are copied. Running the script again refreshes the
links and keeps existing copies, so saves and configs survive; --fresh removes the root first.
The launcher, engine and game libraries are linked from the install directory, with the
bridge libraries and x86bwine/ (Wine) from the bridge build copied into its bin. With --tool
they all come from a Steam Play tool that `steam_play.py install --tools <dir>` wrote, laid out
as its run script lays out a game: the stage then runs exactly what players get. Either way
the offline Steam stub replaces libsteam_api.dylib in the source directory and the stage.
--steam-api puts a game's Windows steam_api.dll at the root, beside where its hl2.exe would be,
for a mod that uses its game's.

hl2_complete (`-game hl2_complete`, HL2 with both episodes, as Steam starts it) is staged
without the player's config.cfg and saves.
"""
import argparse
import os
import shutil
import sys
from pathlib import Path

CONTENT = ("hl2", "episodic", "ep2", "platform")
GAME_BINS = ("hl2", "episodic", "ep2", "hl2_complete", "lostcoast")
# Content of these game dirs beyond CONTENT; their bin comes from the install.
EXTRA_CONTENT = ("hl2_complete", "lostcoast")
# Never the player's own settings or saves.
SKIPPED = {"bin", "save", "screenshots", "config.cfg", "videoconfig_mac.cfg"}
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
    """Real directories, linked files. Engine-written files are copied; saves are never linked."""
    real_directory(destination)
    for entry in sorted(source.iterdir()):
        target = destination / entry.name
        if entry.is_dir() and entry.name.lower() == "save":
            real_directory(target)
        elif entry.is_dir():
            mirror(entry, target)
        elif entry.suffix.lower() in COPY_SUFFIXES or entry.parent.name.lower() == "cfg":
            copy(entry, target)
        else:
            link(entry, target)


def mirror_game(source, destination, top=True):
    """mirror() for a whole game dir, minus SKIPPED."""
    real_directory(destination)
    for entry in sorted(source.iterdir()):
        if entry.name in SKIPPED:
            continue
        target = destination / entry.name
        if entry.is_dir():
            mirror_game(entry, target, False)
        elif (entry.suffix.lower() in COPY_SUFFIXES or entry.parent.name.lower() == "cfg"
              or (entry.suffix.lower() == ".txt" and top and entry.stat().st_size < 65536)):
            # Small top-level text files (gamestate.txt, stats.txt) are rewritten in place.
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


def link_files(source, destination):
    real_directory(destination)
    for name in destination.iterdir():
        if name.is_symlink() and not (source / name.name).exists():
            name.unlink()  # a Steam library this build replaces
    for entry in sorted(source.iterdir()):
        target = destination / entry.name
        if target.is_symlink():
            target.unlink()
        if not target.exists():
            target.symlink_to(entry)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--stage", type=Path, required=True)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--install", type=Path)
    source.add_argument("--tool", type=Path, help="an installed source_native tool (steam_play.py install --tools)")
    parser.add_argument("--bridge", type=Path, required=True, help="the x86bridge build (the Steam stub, and"
                        " with --install the bridge libraries)")
    mod_options = parser.add_mutually_exclusive_group(required=True)
    mod_options.add_argument("--mod", type=Path, help="the mod's folder (the one with gameinfo.txt)")
    mod_options.add_argument("--no-mod", action="store_true", help="stage only the base game")
    parser.add_argument("--mod-name", help="directory name of the staged mod (default: the mod folder's name)")
    parser.add_argument("--steam", type=Path,
                        default=Path.home() / "Library/Application Support/Steam/steamapps/common/Half-Life 2")
    parser.add_argument("--steam-api", type=Path, metavar="DLL", help="a Windows steam_api.dll to stage at the root")
    parser.add_argument("--fresh", action="store_true", help="remove the staged root first")
    args = parser.parse_args()
    mod = None if args.no_mod else args.mod.resolve()
    steam = args.steam.resolve()
    stage = args.stage.resolve()
    for protected in ((mod, steam) if mod else (steam,)):
        if stage == protected or protected in stage.parents or stage in protected.parents:
            parser.error(f"the stage must be separate from {protected}")
    for required in [steam / "hl2/hl2_misc_dir.vpk", *([mod / "gameinfo.txt"] if mod else [])]:
        if not required.is_file():
            parser.error(f"missing {required}")
    root = stage / "root"
    if args.fresh and root.exists():
        shutil.rmtree(root)  # Removes links themselves; it never follows them.
    root.mkdir(parents=True, exist_ok=True)
    # run_native.py keeps the game from writing into what the stage links to.
    sources = [steam, *([mod.parent if (mod.parent / "hl2.exe").is_file() else mod] if mod else [])]
    (stage / "sources.txt").write_text("".join(f"{p}\n" for p in sources))
    for name in CONTENT:
        mirror(steam / name, root / name)
    for game in EXTRA_CONTENT:
        if (steam / game / "gameinfo.txt").is_file():
            mirror_game(steam / game, root / game)
    if mod:
        stage_mod(mod, root / (args.mod_name or mod.name))
        # A standalone Steam mod (Entropy : Zero 2) ships Mapbase beside its game dir, and its
        # gameinfo mounts it through |all_source_engine_paths|: staged at the root like content.
        for name in ROOT_EXTRAS:
            if (mod.parent / name).is_dir() and (mod.parent / "hl2.exe").is_file():
                mirror(mod.parent / name, root / name)

    if args.tool:
        install = args.tool.resolve()
        if Path.home() / "Library/Application Support/Steam" in install.parents:
            parser.error("never the Steam Play tool Steam uses: install a copy with steam_play.py install --tools")
        if not (install / "compatibilitytool.vdf").is_file():
            parser.error(f"{install} is not a tool steam_play.py installed")
    else:
        install = args.install.resolve()
        # tier0 loads the host library from its own real directory, and the host library the
        # adapters and x86bwine/ from its own: copies in the install's bin, so @loader_path
        # finds tier0.
        for name in ("libx86bridge_host.dylib", "libx86bridge_abi.dylib", "x86bwine"):
            built = args.bridge.resolve() / name
            target = install / "bin" / name
            if not built.exists():
                continue
            if target.is_dir() and not target.is_symlink():
                shutil.rmtree(target)
            elif target.is_symlink() or target.exists():
                target.unlink()
            if built.is_dir():
                shutil.copytree(built, target, symlinks=True)
            else:
                shutil.copy2(built, target)
        for stale in ("libx86bwine.dylib", "x86bhost.exe"):  # now in x86bwine/
            (install / "bin" / stale).unlink(missing_ok=True)
    # Never the real Steam client: the engine's libsteam_api loads steamclient from the Steam
    # install, and a test run then registers with the user's Steam as the game (and Steam
    # Cloud syncs its config). The offline stub (steam_offline.cpp) replaces it in the
    # install's bin and, as a real file, in the stage's bin.
    stub = args.bridge.resolve() / "steam_offline" / "libsteam_api.dylib"
    if not stub.is_file() or b"x86b_offline_steam" not in stub.read_bytes():
        sys.exit(f"missing the offline Steam stub {stub}: build the x86bridge_steam_offline target")
    target = install / "bin" / "libsteam_api.dylib"
    if target.is_symlink() or target.exists():
        target.unlink()
    shutil.copy2(stub, target)
    link_files(install / "bin", root / "bin")
    staged = root / "bin" / "libsteam_api.dylib"
    if staged.is_symlink() or staged.exists():
        staged.unlink()
    shutil.copy2(stub, staged)
    for appid in [root / "steam_appid.txt", *root.glob("*/steam_appid.txt")]:
        if appid.is_file() or appid.is_symlink():
            appid.unlink()
    staged = root / "steam_api.dll"
    if staged.is_symlink() or staged.exists():
        staged.unlink()
    if args.steam_api:
        shutil.copy2(args.steam_api, staged)
    for name in ("hl2_osx", "hl2_launcher"):
        if (root / name).is_symlink():
            (root / name).unlink()
        if (install / name).exists():
            (root / name).symlink_to(install / name)
    for game in GAME_BINS if not args.tool else ():
        if (install / game / "bin").is_dir():
            real_directory(root / game)
            link_files(install / game / "bin", root / game / "bin")
    print(root)


if __name__ == "__main__":
    main()
