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
    link_files(install / "bin", root / "bin")
    host = args.bridge.resolve() / "libx86bridge_host.dylib"
    if (root / "bin" / host.name).is_symlink():
        (root / "bin" / host.name).unlink()
    (root / "bin" / host.name).symlink_to(host)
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
