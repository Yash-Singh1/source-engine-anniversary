#!/usr/bin/env python3
"""Check the native launcher's hand-off to x86bridge-run. The game is never started.

    test_handoff.py <waf install directory> [--scratch <dir>] [--mod <real Windows-only mod>]

The installed launcher runs from a clone, against fake mods and fake Half-Life 2
files. A stand-in runner prints its arguments. When the launcher goes on to start
natively, an inserted library ends it at the single-instance lock, before any
window or dialog.
"""
import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

GUARD = r"""
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <SDL.h>
static int guardOpen(const char *path, int flags, ...) {
    va_list list;
    va_start(list, flags);
    int mode = va_arg(list, int);
    va_end(list);
    if (!strncmp(path, "/tmp/source_engine_", 19)) { fputs("NATIVE\n", stderr); _exit(42); }
    return open(path, flags, mode);
}
static int guardBox(Uint32 flags, const char *title, const char *message, SDL_Window *window) {
    fprintf(stderr, "DIALOG %s: %s\n", title, message);
    _exit(43);
}
static SInt32 guardAlert(void) { fputs("ALERT\n", stderr); _exit(44); }
#define INTERPOSE(name, replacement) \
    __attribute__((used, section("__DATA,__interpose"))) static struct { const void *with, *what; } \
    interpose_##name = {(const void *)replacement, (const void *)name};
INTERPOSE(open, guardOpen)
INTERPOSE(SDL_ShowSimpleMessageBox, guardBox)
INTERPOSE(CFUserNotificationDisplayAlert, guardAlert)
"""
NATIVE, DIALOG = 42, 43


def write(path, data=b"x"):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data.encode() if isinstance(data, str) else data)


def pe(machine=0x14c, magic=0x10b):
    dos = b"MZ".ljust(0x3c, b"\0") + struct.pack("<I", 0x80)
    return dos.ljust(0x80, b"\0") + b"PE\0\0" + struct.pack("<H", machine).ljust(20, b"\0") + \
        struct.pack("<H", magic).ljust(96, b"\0")


def gameinfo(*lines):
    return '"GameInfo"\n{\n FileSystem\n {\n  SearchPaths\n  {\n   %s\n  }\n }\n}\n' % "\n   ".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("install", type=Path)
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--mod", type=Path, help="a real Windows-only mod, only read")
    args = parser.parse_args()
    base = Path(tempfile.mkdtemp(prefix="x86b-handoff-", dir=args.scratch)).resolve()
    try:
        run(base, args.install.resolve(), args.mod and args.mod.resolve())
    finally:
        shutil.rmtree(base)
    print("hand-off: ok")


def run(base, install, real):
    game = base / "Half-Life 2"
    for name in ("hl2_launcher", "bin", "hl2_complete"):
        source = install / name
        game.mkdir(exist_ok=True)
        subprocess.run(["cp", "-Rc", source, game / name], check=True)
    write(game / "hl2/hl2_misc_dir.vpk")
    write(game / "hl2_complete/gameinfo.txt", gameinfo("gamebin |gameinfo_path|bin"))
    write(game / "platform/file")

    write(base / "guard.c", GUARD)
    sdl = subprocess.run(["pkg-config", "--cflags", "--libs", "sdl2"], check=True, capture_output=True,
                         text=True).stdout.split()
    subprocess.run(["clang", "-dynamiclib", "-o", base / "guard.dylib", base / "guard.c",
                    "-framework", "CoreFoundation", *sdl], check=True)
    write(base / "empty.c", "int empty;\n")
    libraries = {}
    for name, architectures in (("arm64", ["arm64"]), ("x86_64", ["x86_64"]), ("both", ["x86_64", "arm64"])):
        output = base / f"{name}.dylib"
        flags = [flag for architecture in architectures for flag in ("-arch", architecture)]
        subprocess.run(["clang", "-dynamiclib", *flags, "-o", output, base / "empty.c"], check=True)
        libraries[name] = output.read_bytes()

    fake = base / "fake-runner"
    write(fake, '#!/bin/sh\nprintf "RUNNER %s\\n" "$0"\nfor a in "$@"; do printf "ARG %s\\n" "$a"; done\n')
    fake.chmod(0o755)
    guest = base / "guest"
    write(guest / "hl2.exe")
    write(guest / "bin/launcher.dll")

    mods = base / "source mods"
    standard = gameinfo('game+mod |gameinfo_path|.', 'gamebin |gameinfo_path|bin', 'gamebin episodic/bin')

    def mod(name, files, info=standard):
        directory = mods / name
        write(directory / "gameinfo.txt", info)
        for path, data in files.items():
            write(directory / path, data)
        return directory

    def launch(*arguments, runner=fake, cwd=game, guest_engine=True, **extra):
        # The hand-off to the guest engine happens only with -x86bridge_guest.
        if guest_engine:
            arguments = ("-x86bridge_guest", *arguments)
        env = {k: v for k, v in os.environ.items() if not k.startswith("X86B_")}
        env.update(DYLD_INSERT_LIBRARIES=str(base / "guard.dylib"), SteamGameId="220", HOME=str(base / "home"),
                   SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy", SDL_MAC_BACKGROUND_APP="1",
                   X86B_NO_DIALOG="1")
        if runner:
            env["X86B_RUNNER"] = str(runner)
        env.update(extra)
        env = {k: v for k, v in env.items() if v is not None}
        process = subprocess.run([game / "hl2_launcher", *map(str, arguments)], cwd=cwd, env=env,
                                 capture_output=True, text=True, errors="replace", timeout=60)
        lines = process.stdout.splitlines()
        return process.returncode, [line[4:] for line in lines if line.startswith("ARG ")], process

    def bridged(*arguments, **keywords):
        code, passed, process = launch(*arguments, **keywords)
        assert code == 0 and passed, (arguments, code, process.stdout[-2000:], process.stderr[-2000:])
        return passed, process

    def native(*arguments, **keywords):
        code, passed, process = launch(*arguments, **keywords)
        assert code == NATIVE and not passed, (arguments, code, process.stdout[-2000:], process.stderr[-2000:])

    def refused(text, *arguments, **keywords):
        code, passed, process = launch(*arguments, **keywords)
        assert code == 1 and not passed and text in process.stderr, (arguments, code, process.stderr[-2000:])

    windows = mod("winmod", {"bin/client.dll": pe(), "bin/server.dll": pe()})

    # The runner gets the mod, Half-Life 2 and the player's own arguments.
    passed, _ = bridged("-game", "hl2", "-steam", "-novid", "-game", windows, "+map", "a b")
    assert passed == ["--mod", str(windows), "--hl2", str(game), "--", "-novid", "+map", "a b"], passed
    # Relative to the starting directory or -basedir, with or without a trailing slash.
    shutil.copytree(windows, game / "localmod")
    assert bridged("-game", "localmod/")[0][1] == str(game / "localmod")
    write(base / "elsewhere/hl2/hl2_misc_dir.vpk")
    passed = bridged("-basedir", base / "elsewhere", "-game", "../source mods/winmod")[0]
    assert passed == ["--mod", str(windows), "--hl2", str(base / "elsewhere"), "--"], passed
    # Overrides.
    passed = bridged("-game", windows, "-x86bridge_hl2", base / "elsewhere", "-x86bridge_stage", base / "stage")[0]
    assert passed == ["--mod", str(windows), "--hl2", str(base / "elsewhere"), "--stage", str(base / "stage"), "--"], passed
    assert bridged("-game", windows, X86B_HL2_ROOT=str(base / "elsewhere"))[0][3] == str(base / "elsewhere")
    assert "--alert" in bridged("-game", windows, X86B_NO_DIALOG=None)[0]

    # Where Windows libraries count.
    bridged("-game", mod("clientonly", {"bin/client.dll": pe()}))
    bridged("-game", mod("subdirectory", {"code/x86/server.dll": pe()},
                         gameinfo('GameBin |gameinfo_path|code/x86')))
    bridged("-game", mod("wildcard", {"addons/one/server.dll": pe()}, gameinfo('gamebin |gameinfo_path|addons/*')))
    bridged("-game", mod("oldmac", {"bin/client.dll": pe(), "bin/client.dylib": libraries["x86_64"]}))
    # Mods that start as before.
    native("-game", mod("nativemod", {"bin/client.dll": pe(), "bin/client.dylib": libraries["arm64"]}))
    native("-game", mod("libprefix", {"bin/client.dll": pe(), "bin/libserver.dylib": libraries["arm64"]}))
    native("-game", mod("universal", {"bin/server.dll": pe(), "bin/server.dylib": libraries["both"]}))
    native("-game", mod("content", {"maps/a.bsp": b"x"}, gameinfo('game+mod |gameinfo_path|.', 'gamebin hl2/bin')))
    native("-game", mod("unlisted", {"bin/client.dll": pe()}, gameinfo('gamebin hl2/bin')))
    native("-game", mod("conditional", {"bin/client.dll": pe()},
                        gameinfo('gamebin |gameinfo_path|bin [$WINDOWS]')))
    native("-game", mod("x64", {"bin/client.dll": pe(0x8664, 0x20b)}))
    native("-game", mod("notpe", {"bin/client.dll": b"MZ"}))
    native("-game", mod("broken", {"bin/client.dll": pe()}, "{{{"))
    native("-game", mods / "absent")
    native("-game", windows, "-nox86bridge")
    # By default the engine loads Windows-only mods in process.
    native("-game", windows, guest_engine=False)
    native("-game", "hl2_complete")
    native("-game", "hl2")
    native()
    write(game / "hl2/bin/client.dll", pe())
    write(game / "hl2/gameinfo.txt", standard)
    native("-legacy", "-game", "hl2")

    # What cannot start is reported.
    refused("does not include it", "-game", windows, runner=base / "absent")
    refused("Windows build of the engine is missing", "-game", windows, X86B_GUEST=str(base / "absent"))
    refused("needs Half-Life 2", "-game", windows, "-x86bridge_hl2", base / "absent")
    code, _, process = launch("-game", windows, runner=base / "absent", X86B_NO_DIALOG=None)
    assert code == DIALOG and "DIALOG Cannot start this mod" in process.stderr, (code, process.stderr)

    # The installed layout: bin/x86bridge/x86bridge-run beside the launcher library.
    packaged = game / "bin/x86bridge/x86bridge-run"
    installed = packaged.exists()
    if installed:
        shutil.move(packaged, base / "installed-runner")
        shutil.move(packaged.parent / "guest", base / "installed-guest")
    refused(str(packaged), "-game", windows, runner=None)
    packaged.parent.mkdir(exist_ok=True)
    shutil.copy(fake, packaged)
    refused(str(packaged.parent / "guest"), "-game", windows, runner=None)
    shutil.copytree(guest, packaged.parent / "guest")
    _, process = bridged("-game", windows, runner=None)
    assert f"RUNNER {packaged}" in process.stdout, process.stdout

    if real:
        passed = bridged("-game", real, runner=None)[0]
        assert passed[:2] == ["--mod", str(real)], passed
    if not installed:
        print("note: x86bridge is not part of this install; the installed runner was not checked")
        return
    # The installed runner takes those arguments and uses the installed libraries.
    shutil.rmtree(packaged.parent / "guest")
    shutil.move(base / "installed-runner", packaged)
    shutil.move(base / "installed-guest", packaged.parent / "guest")
    for directory in ("episodic", "ep2"):
        (game / directory).mkdir()
    target = real or windows
    env = {k: v for k, v in os.environ.items() if not k.startswith("X86B_")}
    env.update(HOME=str(base / "home"), DYLD_PRINT_LIBRARIES="1")
    process = subprocess.run([packaged, "--stage-only", "--mod", target, "--hl2", game, "--", "+map", "a"],
                             env=env, capture_output=True, text=True, errors="replace", timeout=300)
    assert process.returncode == 0, process.stderr[-3000:]
    root = Path(process.stdout.strip())
    assert root.is_relative_to(base / "home/Library/Application Support/x86bridge"), root
    assert os.readlink(root / "bin") == str(packaged.parent / "guest/bin")
    assert (root / target.name / "gameinfo.txt").resolve() == target / "gameinfo.txt"
    for library in ("libtier0.dylib", "libvstdlib.dylib"):
        # dyld[pid]: <UUID> /path
        loaded = [line.split("> ", 1)[-1] for line in process.stderr.splitlines() if line.endswith("/" + library)]
        assert loaded and all(Path(path).resolve() == game / "bin" / library for path in loaded), loaded


if __name__ == "__main__":
    main()
