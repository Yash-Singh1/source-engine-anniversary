"""Drive one unattended RTBR run from the host.

The game polls cfg/x86b/c<n>.cfg through a self-redefining alias, so Python can
send console command batches one at a time and read the replies from
console.log. Every launch goes through run-rtbr.sh (background, no sound, no
input, writes into the mod and Steam folders denied) while holding the shared
game lock.

MAPTEST_NATIVE=1 runs the native engine with the mod's DLLs in process instead
(../../host/run_native.py, stage MAPTEST_NATIVE_STAGE from stage_native.py), with
the same background, sandbox and offline Steam rules.
"""
import signal
import fcntl
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import time

RUNNER_DIR = Path(__file__).resolve().parents[1]
SCRATCH = Path("/Volumes/Storage/sco/mods/rtbr-scratch")
LOCK = SCRATCH / "game.lock"
STAGE = Path(os.environ.get("MAPTEST_STAGE", SCRATCH / "maps/stage"))
SNAPSHOT = Path(os.environ.get("MAPTEST_SNAPSHOT", SCRATCH / "maps/snap2"))
NATIVE = os.environ.get("MAPTEST_NATIVE") == "1"
NATIVE_STAGE = Path(os.environ.get("MAPTEST_NATIVE_STAGE", "/Volumes/Storage/sco/scratch-native-abi/stage"))
RUN_NATIVE = RUNNER_DIR.parent / "host/run_native.py"
FRONTWATCH = Path("/Volumes/Expansion/mac-ports/blackmesa-work/playtest/nofocus/frontwatch")

# Lines the polling loop itself produces.
NOISE = re.compile(r"x86b/c\d+(\.cfg)?'? not present|^\s*$|X86B_ACK")
STAMP = re.compile(r"^\d\d/\d\d/\d{4} - \d\d:\d\d:\d\d: ")

NUT = r'''
function x86b_vec(v) { return v.x + " " + v.y + " " + v.z }

function x86b_state(tag) {
    local p = Entities.FindByClassname(null, "player")
    if (p == null) { printl("X86B_STATE " + tag + " " + GetMapName() + " " + Time() + " noplayer"); return }
    local weapons = ""
    local e = Entities.First()
    local count = 0
    while (e != null) {
        count++
        local c = e.GetClassname()
        if (c.find("weapon_") == 0) {
            try { if (e.GetOwner() == p) weapons += c + "," } catch (x) {}
        }
        e = Entities.Next(e)
    }
    local eye = "0 0 0"
    try { eye = x86b_vec(p.EyeAngles()) } catch (x) {}
    printl("X86B_STATE " + tag + " " + GetMapName() + " " + Time() + " pos " + x86b_vec(p.GetOrigin())
        + " ang " + eye + " hp " + p.GetHealth() + " ents " + count + " weapons " + weapons)
}

// Companions and other NPCs near the player.
function x86b_npcs(tag, radius) {
    local p = Entities.FindByClassname(null, "player")
    if (p == null) return
    local e = Entities.First()
    while (e != null) {
        if (e.GetClassname().find("npc_") == 0 && (e.GetOrigin() - p.GetOrigin()).Length() < radius)
            printl("X86B_NPC " + tag + " " + e.GetClassname() + " " + (e.GetName() == "" ? "-" : e.GetName())
                + " " + x86b_vec(e.GetOrigin()) + " " + e.GetHealth())
        e = Entities.Next(e)
    }
}

// Face the longest of sixteen horizontal sight lines from the eye.
function x86b_look(tag) {
    local p = Entities.FindByClassname(null, "player")
    local eye = p.GetOrigin() + Vector(0, 0, 64)
    local best = 0
    local length = -1.0
    try {
        for (local i = 0; i < 16; i++) {
            local r = i * 0.392699
            local f = TraceLine(eye, eye + Vector(cos(r) * 4000, sin(r) * 4000, -200), p)
            if (f > length) { length = f; best = i * 22.5 }
        }
    } catch (x) { printl("X86B_LOOKERR " + x) }
    printl("X86B_LOOK " + tag + " " + best + " " + length)
}

function x86b_list(prefix) {
    local e = Entities.First()
    while (e != null) {
        if (e.GetClassname().find(prefix) == 0)
            printl("X86B_E " + e.GetClassname() + " " + (e.GetName() == "" ? "-" : e.GetName()) + " " + x86b_vec(e.GetOrigin())
                + " " + x86b_vec(e.GetAngles()) + " " + e.entindex())
        e = Entities.Next(e)
    }
}

function x86b_changelevel(model, input) {
    local e = null
    while ((e = Entities.FindByClassname(e, "trigger_changelevel")) != null) {
        if (e.GetModelName() == model) {
            EntFireByHandle(e, input, "", 0.0, Entities.FindByClassname(null, "player"), null)
            printl("X86B_CL fired " + input + " " + model)
            return
        }
    }
    printl("X86B_CL missing " + model)
}
'''


class GameDied(RuntimeError):
    pass


class GameHung(RuntimeError):
    pass


class Session:
    def __init__(self, label, outdir, args=(), stage=None, snapshot=SNAPSHOT, timeout=1800, sound=True,
                 native=NATIVE):
        self.label = label
        self.out = Path(outdir)
        self.args = list(args)
        self.native = native
        self.stage = Path(stage or (NATIVE_STAGE if native else STAGE))
        self.snapshot = Path(snapshot)
        self.mod = self.stage / "root/rtbr"
        self.timeout = timeout
        self.sound = sound
        self.n = 0
        self.offset = 0
        self.tag = 0
        self.proc = None
        self.watch = None
        self.lock = None
        self.partial = ""
        self.front_violations = []

    # -- lifetime ---------------------------------------------------------

    def __enter__(self):
        self.out.mkdir(parents=True, exist_ok=True)
        self.lock = LOCK.open("a")
        fcntl.flock(self.lock, fcntl.LOCK_EX)
        try:
            self._start()
        except BaseException:
            self.close()
            raise
        return self

    def __exit__(self, *exc):
        self.close()
        return False

    def _start(self):
        # A game started without the lock (another lane's direct run) may still be ending:
        # wait for it, holding the lock, up to MAPTEST_WAIT_OTHERS seconds (default 0).
        deadline = time.monotonic() + float(os.environ.get("MAPTEST_WAIT_OTHERS", "0"))
        while True:
            others = subprocess.run(["pgrep", "-f", "x86bridge-run --background|/hl2_osx -game"],
                                    capture_output=True, text=True).stdout.split()
            if not others or time.monotonic() > deadline:
                break
            time.sleep(5)
        if others:
            raise RuntimeError(f"another game process holds no lock: {others}")
        console = self.mod / "console.log"
        console.unlink(missing_ok=True)
        cfg = self.mod / "cfg/x86b"
        shutil.rmtree(cfg, ignore_errors=True)
        cfg.mkdir(parents=True)
        scripts = self.mod / "custom/x86btest/scripts/vscripts"
        scripts.mkdir(parents=True, exist_ok=True)
        (scripts / "x86b_test.nut").write_text(NUT)
        (self.mod / "cfg/x86b_drive.cfg").write_text(
            "con_timestamp 1\nengine_no_focus_sleep 0\nsnd_mute_losefocus 0\ncon_drawnotify 0\ncl_showfps 0\n"
            "fps_max 60\nmat_vsync 0\ndeveloper 1\ncontimes 0\n"
            'alias x86b_poll "exec x86b/c1; wait 10; x86b_poll"\nx86b_poll\n')
        env = os.environ.copy()
        env.update(RTBR_STAGE=str(self.stage), X86B_RUNNER=str(self.snapshot / "x86bridge-run"),
                   RTBR_TIMEOUT=str(self.timeout), RTBR_SOUND="1" if self.sound else "0")
        env.setdefault("X86B_FRAME_STATS", "5")
        # Report every guest exception with its address and stack.
        env.setdefault("X86BP_TRACE_SEH", "1")
        self.runlog = (self.out / f"{self.label}.run.log").open("wb")
        self.watchlog = self.out / f"{self.label}.front.log"
        self.watch = subprocess.Popen([str(FRONTWATCH), str(self.timeout + 60)], stdout=self.watchlog.open("wb"))
        self.started = time.monotonic()
        if self.native:
            # run_native.py would take the game lock itself; this session already holds it.
            env["X86B_GAME_LOCK_HELD"] = "1"
            # MAPTEST_LLDB=1 runs the game under lldb; MAPTEST_LLDB_CMDS (';;'-separated) run when it stops.
            # MAPTEST_LLDB_PRE (';;'-separated) runs before the game starts (breakpoints).
            debug = ["--lldb", *[x for c in os.environ.get("MAPTEST_LLDB_CMDS", "").split(";;") if c
                                 for x in ("--lldb-cmd", c)],
                     *[x for c in os.environ.get("MAPTEST_LLDB_PRE", "").split(";;") if c
                       for x in ("--lldb-pre", c)]] if os.environ.get("MAPTEST_LLDB") == "1" else []
            # MAPTEST_RUN_NATIVE_OPTS: more run_native.py options ("--muted-sound <lib> --vid").
            extra = shlex.split(os.environ.get("MAPTEST_RUN_NATIVE_OPTS", ""))
            command = [sys.executable, str(RUN_NATIVE), "--root", str(self.stage / "root"), "--game", "rtbr",
                       "--timeout", str(self.timeout), *debug, *extra, "--", "-x86bridge_inprocess", "+exec",
                       "x86b_drive", *self.args]
        else:
            command = [str(RUNNER_DIR / "run-rtbr.sh"), "+exec", "x86b_drive", *self.args]
        self.proc = subprocess.Popen(command, env=env, stdout=self.runlog, stderr=subprocess.STDOUT,
                                     start_new_session=True)

    def game_pid(self):
        """The engine process (run_native.py's child in native runs)."""
        if not self.native:
            return self.proc.pid
        children = subprocess.run(["pgrep", "-P", str(self.proc.pid)], capture_output=True, text=True).stdout.split()
        return int(children[0]) if children else self.proc.pid

    def kill(self):
        try:
            os.killpg(self.proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        self.proc.wait()

    def close(self):
        try:
            if self.proc and self.proc.poll() is None:
                try:
                    self.write_batch(["quit"])
                    self.proc.wait(30)
                except (subprocess.TimeoutExpired, OSError):
                    self.kill()
            if self.proc:
                self.exit_code = self.proc.returncode
        finally:
            if self.watch:
                self.watch.terminate()
                self.watch.wait()
                apps = self.watchlog.read_text(errors="replace").splitlines()
                self.front_violations = [a for a in apps if re.search(r"x86bridge|hl2|rtbr", a, re.I)]
                self.watch = None
            console = self.mod / "console.log"
            if self.proc and console.exists():
                shutil.copyfile(console, self.out / f"{self.label}.console.log")
            if self.proc:
                self.runlog.close()
            self.proc = None
            if self.lock:
                self.lock.close()
                self.lock = None

    # -- protocol ---------------------------------------------------------

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def read_log(self):
        """New complete console lines since the last call, without time stamps or polling noise."""
        console = self.mod / "console.log"
        if not console.exists():
            return []
        with console.open("rb") as f:
            f.seek(self.offset)
            data = f.read()
            self.offset = f.tell()
        text = self.partial + data.decode("utf-8", "replace")
        pieces = text.split("\n")
        self.partial = pieces.pop()
        return [STAMP.sub("", p.rstrip("\r")) for p in pieces]

    def write_batch(self, commands):
        self.n += 1
        n = self.n
        body = [f'alias x86b_poll "exec x86b/c{n + 1}; wait 10; x86b_poll"', *commands, f"echo X86B_ACK_{n}"]
        path = self.mod / f"cfg/x86b/c{n}.cfg"
        temp = path.with_suffix(".tmp")
        temp.write_text("\n".join(body) + "\n")
        os.rename(temp, path)
        return n

    def send(self, *commands, timeout=60):
        """Run one command batch and return the console lines up to its acknowledgement."""
        if not self.alive():
            raise GameDied(self.tail())
        n = self.write_batch(commands)
        ack = re.compile(rf"X86B_ACK_{n}(?!\d)")
        lines = []
        deadline = time.monotonic() + timeout
        while True:
            fresh = self.read_log()
            done = False
            for line in fresh:
                if ack.search(line):
                    done = True
                if not NOISE.search(line):
                    lines.append(line)
            if done:
                return lines
            if self.proc.poll() is not None:
                lines += [l for l in self.read_log() if not NOISE.search(l)]
                error = GameDied(f"exit {self.proc.returncode}\n" + self.tail())
                error.lines = lines
                raise error
            if time.monotonic() > deadline:
                sample = self.out / f"{self.label}.hang-sample.txt"
                subprocess.run(["sample", str(self.game_pid()), "3", "-file", str(sample)], capture_output=True)
                self.kill()
                error = GameHung(f"no reply to batch {n} {commands!r} in {timeout}s\n" + self.tail())
                error.lines = lines
                raise error
            time.sleep(0.1)

    def tail(self, count=40):
        """The end of the engine's output, starting at the first guest exception."""
        path = self.out / f"{self.label}.run.log"
        if not path.exists():
            return ""
        lines = [l for l in path.read_text(errors="replace").splitlines()
                 if l and not re.search(r"centroid mask|x86bridge frames", l)]
        first = next((i for i, l in enumerate(lines) if re.search(r"guest exception|fatal host signal", l)), None)
        return "\n".join(lines[first:first + count] if first is not None else lines[-count:])

    # -- helpers ----------------------------------------------------------

    def state(self, timeout=60):
        """The player's map, time, position, angles, health and weapons, or None."""
        self.tag += 1
        tag = self.tag
        lines = self.send("script_execute x86b_test", f"script x86b_state({tag})", timeout=timeout)
        # The script output can land after the batch's own echo.
        for attempt in range(3):
            for line in lines:
                m = re.search(rf"X86B_STATE {tag} (\S+) (\S+) (.*)", line)
                if m:
                    result = {"map": m[1], "time": float(m[2]), "lines": lines}
                    d = re.search(r"pos (\S+) (\S+) (\S+) ang (\S+) (\S+) (\S+) hp (-?\d+) ents (\d+) weapons (\S*)", m[3])
                    if d:
                        result.update(pos=tuple(float(d[i]) for i in (1, 2, 3)),
                                      ang=tuple(float(d[i]) for i in (4, 5, 6)), hp=int(d[7]), ents=int(d[8]),
                                      weapons=sorted(w for w in d[9].split(",") if w))
                    return result
            if attempt < 2:
                time.sleep(0.2)
                lines += self.send()
        return None

    def wait_map(self, name, timeout=240, collect=None):
        """Wait until the player is in the given map and game time advances."""
        deadline = time.monotonic() + timeout
        previous = None
        while time.monotonic() < deadline:
            state = self.state(timeout=timeout)
            if collect is not None:
                collect.extend(state["lines"] if state else [])
            if state and state["map"] == name and "pos" in state:
                if previous and state["time"] > previous["time"]:
                    return state
                previous = state
            time.sleep(0.5)
        return None

    def run(self, seconds):
        """Let the game run, collecting its console output."""
        lines = []
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            time.sleep(min(1.0, max(0.1, end - time.monotonic())))
            lines += self.send()
        return lines

    def look(self):
        """Yaw of the most open direction from the player's eye."""
        self.tag += 1
        tag = self.tag
        lines = self.send("script_execute x86b_test", f"script x86b_look({tag})")
        for attempt in range(3):
            for line in lines:
                m = re.search(rf"X86B_LOOK {tag} (\S+)", line)
                if m:
                    return float(m[1]), lines
            lines += self.send()
        return 0.0, lines

    def shot(self, name, dest):
        """Take an engine screenshot and move it to dest."""
        source = self.mod / "screenshots" / f"{name}.jpg"
        source.unlink(missing_ok=True)
        lines = self.send(f"jpeg {name} 88")
        deadline = time.monotonic() + 20
        size = -1
        while time.monotonic() < deadline:
            if source.exists() and source.stat().st_size == size and size > 0:
                dest = Path(dest)
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.move(source, dest)
                return dest, lines
            size = source.stat().st_size if source.exists() else -1
            time.sleep(0.3)
            lines += self.send()
        return None, lines
