#!/usr/bin/env python3
"""Game root for the native engine with x86bridge in process, for unattended tests.

    stage_native.py --install <waf install --destdir> --bridge <dir with libx86bridge_host.dylib>
                    [--stage <dir>] [--fresh]

Content and the mod are staged as for x86bridge-run (../runner/stage.py): real
directories with one link per Steam or mod file, so nothing the engine writes
reaches those folders. The native launcher, engine and HL2 game libraries are
linked from the install directory instead of the guest build.
"""
import argparse
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "runner"))
import stage  # noqa: E402

GAME_BINS = ("hl2", "episodic", "ep2", "hl2_complete", "lostcoast")


def link_files(source, destination):
    stage.real_directory(destination)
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
    parser.add_argument("--stage", type=Path, default=Path("/Volumes/Storage/sco/scratch-native-abi/stage"))
    parser.add_argument("--install", type=Path, required=True)
    parser.add_argument("--bridge", type=Path, required=True)
    parser.add_argument("--fresh", action="store_true")
    args, rest = parser.parse_known_args()
    sys.argv = [sys.argv[0], "--stage", str(args.stage)] + (["--fresh"] if args.fresh else []) + rest
    stage.main()
    root = args.stage.resolve() / "root"
    install = args.install.resolve()
    for name in ("hl2.exe", "bin"):
        if (root / name).is_symlink():
            (root / name).unlink()
    # tier0 loads the host library from its own real directory, and the host library the
    # adapters from its own: copies in the install's bin, so @loader_path finds tier0.
    for name in ("libx86bridge_host.dylib", "libx86bridge_abi.dylib"):
        built = args.bridge.resolve() / name
        target = install / "bin" / name
        if not built.is_file():
            continue
        if target.is_symlink() or target.exists():
            target.unlink()
        shutil.copy2(built, target)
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
    for name in ("hl2_osx", "hl2_launcher"):
        if (root / name).is_symlink():
            (root / name).unlink()
        if (install / name).exists():
            (root / name).symlink_to(install / name)
    for game in GAME_BINS:
        if (install / game / "bin").is_dir():
            stage.real_directory(root / game)
            link_files(install / game / "bin", root / game / "bin")
    print(root)


if __name__ == "__main__":
    main()
