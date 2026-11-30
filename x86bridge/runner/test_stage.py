#!/usr/bin/env python3
"""Check x86bridge-run's staging on small fake trees. The game is never started.

    test_stage.py <x86bridge-run> [scratch directory]
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent

GAMEINFO = """"GameInfo"
{
    FileSystem
    {
        SearchPaths
        {
            game+mod    |gameinfo_path|.            // not/a/directory
            gamebin     |gameinfo_path|bin
            game        |all_source_engine_paths|lostcoast/lostcoast_pak.vpk
            game        hl2
        }
    }
}
"""


def write(path, text="x"):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def fake_trees(base):
    hl2 = base / "Half-Life 2"
    for name in ("hl2/hl2_misc_dir.vpk", "hl2/hl2_misc_000.vpk", "hl2/cfg/skill.cfg", "hl2/modelsounds.cache",
                 "episodic/ep1_pak_dir.vpk", "ep2/ep2_pak_dir.vpk", "ep2/maps/graphs/ep2.ain",
                 "platform/vgui/panel.res", "lostcoast/lostcoast_pak_dir.vpk", "unrelated/file"):
        write(hl2 / name)
    engine = base / "guest"
    write(engine / "hl2.exe")
    write(engine / "bin/launcher.dll")
    mod = base / "source mods/My Mod"
    write(mod / "gameinfo.txt", GAMEINFO)
    for name in ("bin/client.dll", "cfg/autoexec.cfg", "cfg/chapters/one.cfg", "maps/a.bsp", "maps/graphs/a.ain",
                 "mapbase/shared.vpk", "resource/menu.res", "scripts/game.txt", "sound/a.wav",
                 "materials/m.vmt", "save/old.sav", "custom/pack/file", "stats.cache", "readme.txt"):
        write(mod / name)
    # Steam installs can be read-only.
    (mod / "cfg/autoexec.cfg").chmod(0o444)
    return hl2, engine, mod


def snapshot(root):
    """Every entry beneath root: its kind and link target or contents."""
    result = {}
    for directory, names, files in os.walk(root):
        for name in names + files:
            path = Path(directory) / name
            key = str(path.relative_to(root))
            if path.is_symlink():
                result[key] = ("link", os.readlink(path))
            elif path.is_dir():
                result[key] = ("dir",)
            else:
                result[key] = ("file", path.read_bytes())
    return result


def main():
    runner = Path(sys.argv[1]).resolve()
    parent = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
    base = Path(tempfile.mkdtemp(prefix="x86b-stage-", dir=parent)).resolve()
    try:
        run(runner, base)
    finally:
        shutil.rmtree(base)
    print("staging: ok")


def run(runner, base):
    hl2, engine, mod = fake_trees(base)
    sources = {path: snapshot(path) for path in (hl2, engine, mod)}
    env = {k: v for k, v in os.environ.items() if not k.startswith("X86B_")}
    env.update(HOME=str(base / "home"), X86B_GUEST=str(engine))

    def stage(*options, expect=0, **extra):
        process = subprocess.run([runner, "--stage-only", "--mod", mod, "--hl2", hl2, *options],
                                 env={**env, **extra}, capture_output=True, text=True)
        assert process.returncode == expect, (process.returncode, process.stderr)
        return Path(process.stdout.strip()) if expect == 0 else process.stderr

    # The default location is per mod, under Application Support.
    root = stage()
    support = base / "home/Library/Application Support/x86bridge"
    assert root.parent.parent == support and root.parent.name.startswith("My Mod-"), root
    assert stage(X86B_STAGE_ROOT=str(base / "stages")).parent.parent == base / "stages"

    staged = root / "My Mod"
    assert os.readlink(root / "hl2.exe") == str(engine / "hl2.exe")
    assert os.readlink(root / "bin") == str(engine / "bin")
    assert os.readlink(root / "hl2/hl2_misc_dir.vpk") == str(hl2 / "hl2/hl2_misc_dir.vpk")
    assert (root / "lostcoast/lostcoast_pak_dir.vpk").is_symlink(), "a directory gameinfo.txt names"
    assert not (root / "unrelated").exists()
    for copied in ("hl2/cfg/skill.cfg", "hl2/modelsounds.cache"):
        assert not (root / copied).is_symlink() and (root / copied).is_file(), copied
    for copied in ("cfg/autoexec.cfg", "cfg/chapters/one.cfg", "maps/graphs/a.ain", "save/old.sav", "stats.cache"):
        assert not (staged / copied).is_symlink() and (staged / copied).is_file(), copied
    for linked in ("gameinfo.txt", "materials", "maps/a.bsp", "bin/client.dll", "mapbase/shared.vpk",
                   "custom/pack", "readme.txt"):
        assert (staged / linked).is_symlink(), linked
    assert os.access(staged / "cfg/autoexec.cfg", os.W_OK)

    # A refresh keeps what the player and the engine wrote, and follows mod updates.
    write(staged / "cfg/autoexec.cfg", "player")
    write(staged / "save/new.sav", "progress")
    write(mod / "maps/b.bsp")
    (mod / "maps/a.bsp").unlink()
    stage()
    assert (staged / "cfg/autoexec.cfg").read_text() == "player"
    assert (staged / "save/new.sav").read_text() == "progress"
    assert (staged / "maps/b.bsp").is_symlink() and not (staged / "maps/a.bsp").is_symlink()
    stage("--fresh")
    assert not (staged / "save/new.sav").exists() and (staged / "cfg/autoexec.cfg").read_text() == "x"
    write(mod / "maps/a.bsp")
    (mod / "maps/b.bsp").unlink()

    # Neither source may hold the stage, and an unrelated directory is left alone.
    for bad in (mod / "stage", hl2 / "stage", base, mod.parent):
        assert "must be separate" in stage("--stage", bad, expect=1), bad
    write(base / "other/root/precious")
    assert "not a game stage" in stage("--stage", base / "other", "--fresh", expect=1)
    assert (base / "other/root/precious").exists()
    assert "Half-Life 2" in stage("--hl2", base / "home", expect=1)
    assert "guest engine" in stage(X86B_GUEST=str(base / "home"), expect=1)
    for path, before in sources.items():
        assert snapshot(path) == before, f"staging changed {path}"

    # The layout matches stage.py, which map tests use.
    for extra in ("save/old.sav",):
        (mod / extra).unlink()
    shutil.rmtree(hl2 / "lostcoast")
    native = stage("--stage", base / "native", "--mod-name", "rtbr")
    subprocess.run([sys.executable, HERE / "stage.py", "--stage", base / "python", "--mod", mod,
                    "--steam", hl2, "--engine", engine], check=True, capture_output=True)
    expected = snapshot(base / "python/root")
    for script in (HERE / "cfg").glob("*.cfg"):
        del expected[f"rtbr/cfg/{script.name}"]
    assert snapshot(native) == expected, set(snapshot(native).items()) ^ set(expected.items())
    # And it refreshes a stage that stage.py built.
    stage("--stage", base / "python", "--mod-name", "rtbr")


if __name__ == "__main__":
    main()
