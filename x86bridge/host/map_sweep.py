#!/usr/bin/env python3
"""Load every map of a mod in its own background game, one run per map.

    map_sweep.py --root <stage root> --game <game dir> --maps <list> --out <dir> [--muted-sound LIB]

<list> has one map per line, optionally followed by the next map and landmark of the
campaign: "ez2_c1_1 ez2_c1_2 landmark_1_to_2". Each run (through run_native.py, so it
never takes focus or sound and waits while the player's own game runs):

  1. loads the map and plays ~20 s (god mode, so scripted fights cannot end the run);
  2. saves, loads that save and plays on;
  3. with a next map: changelevel2 <next> <landmark>, the transition trigger_changelevel
     performs, and plays the new map;

taking an engine jpeg and a `status` after each step. results.tsv gets one line per map:
exit code, whether each step was reached, guest faults, Host_Error and error counts.
Logs and shots stay in <out>/<map>/. Maps already in results.tsv are skipped
(--redo reruns them), so the sweep can be resumed.
"""
import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent

CFG = """// map_sweep.py step script: +map <map> +exec x86b_sweep. A wait delays only the rest of its line.
engine_no_focus_sleep 0
snd_mute_losefocus 0
alias s_end "echo X86B_SWEEP_END; quit"
alias s_e "wait 2500; echo X86B_SWEEP_NEXT_PLAYED; status; jpeg x86b_sweep_c; wait 10; s_end"
alias s_d "echo X86B_SWEEP_CHANGELEVEL; x86b_next; s_e"
alias s_c "wait 1500; echo X86B_SWEEP_LOADED_PLAYED; status; jpeg x86b_sweep_b; wait 10; x86b_after"
alias s_b "wait 30; save x86b_sweep; wait 120; echo X86B_SWEEP_LOADING; load x86b_sweep; s_c"
alias s_a "wait 2500; sv_cheats 1; god; echo X86B_SWEEP_PLAYED; status; jpeg x86b_sweep_a; wait 10; s_b"
s_a
"""

ERRORS = re.compile(r"Host_Error|Engine Error|ERROR:|\bError\b|missing|Can't find|failed", re.I)


def run(args, line):
    parts = line.split()
    name = parts[0]
    out = args.out / name
    out.mkdir(parents=True, exist_ok=True)
    shots = args.root / args.game / "screenshots"
    for old in shots.glob("x86b_sweep_*.jpg"):
        old.unlink()
    # Aliases given as +alias on the command line are not defined in time: each run's
    # script carries its own.
    after = 'alias x86b_after "s_end"\n'
    if len(parts) >= 3:
        after = f'alias x86b_next "changelevel2 {parts[1]} {parts[2]}"\nalias x86b_after "s_d"\n'
    cfg = args.root / args.game / "cfg" / "x86b_sweep.cfg"
    cfg.write_text(CFG.replace("s_a\n", after + "s_a\n"))
    # -condebug appends to <game>/console.log as the engine prints; stdout to --log is
    # buffered and lost when a run is killed. Read this run's part of console.log.
    condebug = args.root / args.game / "console.log"
    start = condebug.stat().st_size if condebug.exists() else 0
    log = out / "run.log"
    command = [sys.executable, str(HERE / "run_native.py"), "--root", str(args.root), "--game", args.game,
               "--size", args.size, "--timeout", str(args.timeout), "--log", str(log)]
    if args.muted_sound:
        command += ["--muted-sound", str(args.muted_sound)]
    if args.lldb:
        command += ["--lldb"]
    command += ["--", *args.engine_args, "+map", name, "+exec", "x86b_sweep"]
    result = subprocess.run(command, capture_output=True, text=True)
    (out / "run.out").write_text(result.stdout + result.stderr)
    for shot in shots.glob("x86b_sweep_*.jpg"):
        shutil.move(str(shot), out / shot.name)
    text = ""
    if condebug.exists():
        with condebug.open("rb") as f:
            f.seek(start)
            text = f.read().decode(errors="replace")
    (out / "console.log").write_text(text)
    if log.exists():
        text += "\n" + "\n".join(l for l in log.read_text(errors="replace").splitlines() if "x86bridge" in l)
    reached = [marker for marker in ("PLAYED", "LOADED_PLAYED", "CHANGELEVEL", "NEXT_PLAYED", "END")
               if re.search(rf"X86B_SWEEP_{marker}(?=\s|$)", text)]
    faults = text.count("guest fault")
    host_errors = len(re.findall(r"Host_Error|Engine Error", text))
    errors = sum(1 for l in text.splitlines() if ERRORS.search(l))
    landed = ""
    if len(parts) >= 3:
        maps = re.findall(r"^map\s*:\s*(\S+)", text, re.M | re.I)
        landed = maps[-1] if maps else "?"
    exit_code = re.search(r"exit: (-?\d+)", result.stdout + result.stderr)
    return [name, parts[1] if len(parts) >= 3 else "", exit_code.group(1) if exit_code else str(result.returncode),
            ",".join(reached), str(faults), str(host_errors), str(errors), landed]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--game", required=True)
    parser.add_argument("--maps", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--muted-sound", type=Path)
    parser.add_argument("--size", default="1920x1200")
    parser.add_argument("--timeout", type=int, default=420)
    parser.add_argument("--redo", action="store_true")
    parser.add_argument("--lldb", action="store_true", help="attach lldb (run_native.py --lldb): stacks in run.log")
    parser.add_argument("--only", nargs="*", help="maps to run from the list")
    parser.add_argument("engine_args", nargs="*")
    args = parser.parse_args()
    args.root = args.root.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    cfg = args.root / args.game / "cfg"
    if cfg.is_symlink() or not cfg.is_dir():
        sys.exit(f"{cfg} must be the stage's own directory")
    results = args.out / "results.tsv"
    done = set()
    if results.exists() and not args.redo:
        done = {l.split("\t")[0] for l in results.read_text().splitlines()[1:]}
    else:
        results.write_text("map\tnext\texit\treached\tfaults\thost_errors\terror_lines\tlanded\n")
    for line in args.maps.read_text().splitlines():
        line = line.split("#")[0].strip()
        if not line or line.split()[0] in done or (args.only and line.split()[0] not in args.only):
            continue
        row = run(args, line)
        with results.open("a") as f:
            f.write("\t".join(row) + "\n")
        print("\t".join(row), flush=True)


if __name__ == "__main__":
    main()
