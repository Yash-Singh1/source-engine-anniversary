#!/usr/bin/env python3
"""Unattended run of the native engine in a stage from stage_native.py.

    run_native.py [--root <stage root>] [--game <name or absolute path>] [--timeout s] [--log file] [-- engine args]

Never takes focus or sound: libx86bridge_nofocus.dylib keeps the window invisible
and inactive, SDL uses the dummy audio driver and the engine runs -nosound. It holds
~/Library/Caches/x86bridge/game.lock while the game runs, and a sandbox profile makes
writes into Steam, its libraries and the folders the stage was made from fail.
"""
import argparse
import fcntl
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

LOCK = Path.home() / "Library/Caches/x86bridge/game.lock"
BUILD = Path(__file__).resolve().parents[1] / "build"
NOFOCUS = BUILD / "host" / "libx86bridge_nofocus.dylib"
STEAM = Path.home() / "Library/Application Support/Steam"


def protected_paths(stage):
    """Steam, every Steam library folder and what stage_native.py linked the stage from."""
    paths = [STEAM]
    folders = STEAM / "steamapps" / "libraryfolders.vdf"
    if folders.is_file():
        paths += [Path(p) for p in re.findall(r'"path"\s+"([^"]+)"', folders.read_text())]
    sources = stage / "sources.txt"
    if sources.is_file():
        paths += [Path(line) for line in sources.read_text().splitlines() if line]
    return paths


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", type=Path, required=True, help="<stage>/root from stage_native.py")
    parser.add_argument("--game", default="hl2")
    parser.add_argument("--timeout", type=int, default=300)
    parser.add_argument("--log", type=Path)
    parser.add_argument("--lldb", action="store_true",
                        help="attach lldb in batch mode as the game starts; backtraces on a crash")
    parser.add_argument("--lldb-pre", action="append", default=[],
                        help="with --lldb: a command to run before the game goes on (breakpoints; repeatable)")
    parser.add_argument("--lldb-cmd", action="append", default=[],
                        help="with --lldb: another command to run when the game stops (repeatable)")
    parser.add_argument("--size", default="1280x720", help="window size, WIDTHxHEIGHT")
    parser.add_argument("--vid", action="store_true", help="play the startup videos (no -novid)")
    parser.add_argument("--muted-sound", type=Path, metavar="LIBMUTE",
                        help="run the sound system (no -nosound) with this library (x86bridge/build/host/libx86bridge_mute.dylib) keeping every audio "
                             "output at volume 0, plus +volume 0")
    parser.add_argument("args", nargs="*")
    args = parser.parse_args()
    if not NOFOCUS.is_file():
        sys.exit(f"missing {NOFOCUS}: build x86bridge, refusing to open a window")
    root = args.root.resolve()
    # The sandbox starts with the game. Only copy test cfgs inside the stage.
    cfg = root / args.game / "cfg"
    if cfg.is_dir() and not cfg.is_symlink() and cfg.resolve().is_relative_to(root):
        for script in (Path(__file__).resolve().parent / "cfg").glob("*.cfg"):
            target = cfg / script.name
            if not target.is_symlink():
                target.write_bytes(script.read_bytes())
    profile = "(version 1)\n(allow default)\n" + "".join(
        f'(deny file-write* (subpath "{os.path.realpath(p)}"))\n' for p in protected_paths(root.parent))
    with tempfile.NamedTemporaryFile("w", suffix=".sb", delete=False, dir=root.parent) as sb:
        sb.write(profile)
    if args.muted_sound and not args.muted_sound.is_file():
        sys.exit(f"missing {args.muted_sound}: refusing to play sound")
    waiter = BUILD / "host" / "libx86bridge_waitdebugger.dylib"
    if args.lldb and not waiter.is_file():
        sys.exit(f"missing {waiter}: build the x86bridge_waitdebugger target")
    inserts = ":".join(([str(waiter)] if args.lldb else []) + [str(NOFOCUS)] + ([str(args.muted_sound.resolve())] if args.muted_sound else [])
                       + [p for p in os.environ.get("X86B_EXTRA_INSERT", "").split(":") if p])
    env = dict(os.environ, DYLD_INSERT_LIBRARIES=inserts, X86B_NO_DIALOG="1", SDL_AUDIODRIVER="dummy",
               SDL_AUDIO_DRIVER="dummy", SDL_MAC_BACKGROUND_APP="1", SDL_WINDOW_ACTIVATE_WHEN_RAISED="0",
               SDL_WINDOW_ACTIVATE_WHEN_SHOWN="0")
    # The stage's own Wine prefix, never the player's.
    env.setdefault("WINEPREFIX", str(root.parent / "wineprefix"))
    width, height = args.size.split("x")
    command = ["sandbox-exec", "-f", sb.name, str(root / "hl2_osx"), "-game", args.game, "-windowed",
               "-w", width, "-h", height, "-x", "1700", "-y", "1050", *([] if args.vid else ["-novid"]), "-nojoy",
               *(["+volume", "0"] if args.muted_sound else ["-nosound"]), "-condebug", *args.args]
    # sandbox-exec (a platform binary) drops DYLD_* variables, so the game would start
    # without libnofocus or the mute library: /usr/bin/env sets them again inside the sandbox.
    inject = ["/usr/bin/env", f"DYLD_INSERT_LIBRARIES={inserts}"]
    command = [*command[:3], *inject, *command[3:]]
    if args.lldb:
        # lldb attaches to the game started as usual; libx86bridge_waitdebugger holds it before
        # main() until then. A game lldb launches itself (through debugserver) is its own
        # "responsible" process, so macOS checks the ad hoc signed game binary for access to the
        # external volume (TCC Removable Volumes): dyld fails to open the inserted libraries or a
        # permission prompt comes up on screen.
        env["X86B_WAIT_DEBUGGER"] = "60"
    # No run may reach the real Steam client (stage_native.py installs steam_offline.cpp's
    # stub); the engine writes steam_appid.txt itself, so it goes before every run.
    # Engine libraries find libsteam_api through @loader_path, which is their real directory
    # (the install's bin after a `waf install`, which puts the Steam-loading stub_steam back).
    linked = {Path(os.path.realpath(p)).parent for p in [*root.glob("bin/*.dylib"), *root.glob("*/bin/*.dylib")] if p.is_symlink()}
    for lib in [root / "bin" / "libsteam_api.dylib", *root.glob("*/bin/libsteam_api.dylib"),
                *(d / "libsteam_api.dylib" for d in linked)]:
        if lib.exists() and b"x86b_offline_steam" not in Path(os.path.realpath(lib)).read_bytes():
            sys.exit(f"{lib} is not the offline Steam stub: run stage_native.py")
    if not (root / "bin" / "libsteam_api.dylib").exists():
        sys.exit("the stage has no libsteam_api.dylib: run stage_native.py")
    # The guest's lsteamclient loads the test double (tests/steam/steamclient.cpp) in place of
    # Steam for Mac's steamclient.dylib.
    client = Path(env.get("X86B_TEST_STEAMCLIENT", BUILD / "tests/steamclient"))
    if b"x86b_fake_steamclient" not in (client / "steamclient.dylib").read_bytes():
        sys.exit(f"{client}/steamclient.dylib is not the test steamclient: build x86b_fake_steamclient")
    env["STEAM_COMPAT_CLIENT_INSTALL_PATH"] = str(client)
    env.pop("STEAM_DYLD_INSERT_LIBRARIES", None)
    for appid in [root / "steam_appid.txt", *root.glob("*/steam_appid.txt")]:
        if appid.is_file() or appid.is_symlink():
            appid.unlink()
    log = open(args.log, "w") if args.log else None
    LOCK.parent.mkdir(parents=True, exist_ok=True)
    with LOCK.open("a") as lock:
        # Never compete with the user's own game for the disk and GPU: a game started from
        # Steam reads the same Half-Life 2 content (a USB disk), and parallel test runs made
        # its launch take minutes. Wait until it has quit, unless X86B_ALONGSIDE is set (light
        # checks; never timings). The lock is free meanwhile, so those checks can run.
        waited = False
        while True:
            fcntl.flock(lock, fcntl.LOCK_EX)
            # "[x]" keeps the pattern from matching another runner's pgrep.
            if os.environ.get("X86B_ALONGSIDE") or subprocess.run(
                    ["pgrep", "-f", "steamapps/common/Half-Life 2/hl2_os[x]"], capture_output=True).returncode:
                break
            fcntl.flock(lock, fcntl.LOCK_UN)
            if not waited:
                print("waiting for the user's Half-Life 2 game to quit", flush=True)
                waited = True
            time.sleep(10)
        game = subprocess.Popen(command, cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT if log else None)
        debugger = None
        if args.lldb:
            # The game's pid is sandbox-exec's: it and /usr/bin/env exec into hl2_osx (system
            # binaries cannot be debugged), so attach once the pid runs the game. On a stop lldb
            # prints every thread, then kills the game.
            for _ in range(1500):
                name = subprocess.run(["ps", "-o", "comm=", "-p", str(game.pid)], capture_output=True, text=True).stdout
                if name.strip().endswith("hl2_osx") or game.poll() is not None:
                    break
                time.sleep(0.02)
            debugger = subprocess.Popen(
                ["lldb", "--batch",
                 # FEX takes faults in the guest window itself (code writes, guard pages).
                 "-O", "settings set platform.plugin.darwin.ignored-exceptions EXC_BAD_ACCESS|EXC_BAD_INSTRUCTION",
                 # The launcher execs itself once.
                 "-O", "settings set target.process.stop-on-exec false",
                 "-o", f"process attach --pid {game.pid}",
                 "-o", "process handle SIGUSR1 SIGUSR2 SIGPIPE SIGBUS SIGSEGV -n false -p true -s false",
                 *[x for c in args.lldb_pre for x in ("-o", c)],
                 "-o", "continue", "-k", "thread backtrace all -c 40",
                 *[x for c in args.lldb_cmd for x in ("-k", c)], "-k", "process kill", "-k", "quit 1"],
                stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT if log else None)
        if debugger:
            # The attached game becomes the debugger's child (wait() here sees no child and
            # reports 0), so follow lldb: it quits when the game exits, or after the stop
            # commands with status 1.
            try:
                code = debugger.wait(timeout=args.timeout)
            except subprocess.TimeoutExpired:
                code = "timeout"
                debugger.kill()
            # A game left over (timeout, or lldb gone first) is killed.
            for _ in range(100):
                game.poll()  # reaps it when it came back to this process
                try:
                    os.kill(game.pid, 0 if game.returncode is not None else 9)
                except ProcessLookupError:
                    break
                if game.returncode is not None:
                    os.kill(game.pid, 9)  # wait() found no child, but the game still runs
                time.sleep(0.1)
        else:
            try:
                code = game.wait(timeout=args.timeout)
            except subprocess.TimeoutExpired:
                code = "timeout"
                game.kill()
                game.wait()
    os.unlink(sb.name)
    for appid in [root / "steam_appid.txt", *root.glob("*/steam_appid.txt")]:
        if appid.is_file() or appid.is_symlink():
            appid.unlink()
    if args.muted_sound and args.log and b"x86bridge_mute: loaded" not in args.log.read_bytes():
        print(f"warning: {args.muted_sound.name} did not load: the run was not muted")
    print(f"exit: {code}")
    sys.exit(0 if code == 0 else 1)


if __name__ == "__main__":
    main()
