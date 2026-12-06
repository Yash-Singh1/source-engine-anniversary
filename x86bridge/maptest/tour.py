#!/usr/bin/env python3
"""Load every RTBR map in turn, photograph it, save and load it, and take each level transition.

    tour.py [--out DIR] [--no-transitions] [--per-session N] [map ...]

Writes <out>/<map>/*.jpg, <out>/<map>/result.json (with the console output of
each phase) and keeps the session logs under <out>/sessions.
"""
import argparse
import json
import math
import re
import sys
import time
import traceback
from pathlib import Path

import bsp
from session import Session, GameDied, GameHung

OUT = Path("/Volumes/Storage/sco/mods/rtbr-stage/shots/all-maps")
TRIGGERS = ("trigger_changelevel", "trigger_once", "trigger_multiple", "trigger_hurt", "trigger_teleport",
            "trigger_push", "trigger_transition", "trigger_waterydeath", "trigger_vphysics_motion")


def public(state):
    return {k: v for k, v in state.items() if k != "lines"} if state else None


def note(*parts):
    print(time.strftime("%H:%M:%S"), *parts, flush=True)


def wait_save(g, name, lines, timeout=60):
    path = g.mod / "save" / f"{name}.sav"
    deadline = time.monotonic() + timeout
    size = -1
    while time.monotonic() < deadline:
        lines += g.run(1.0)
        if path.exists() and path.stat().st_size == size and size > 0:
            return size
        size = path.stat().st_size if path.exists() else -1
    return None


def load_save(g, name, mapname, saved, lines):
    """Load a save and wait for the player to be back where the save left them."""
    lines += g.send("sv_cheats 1", f"load {name}")
    deadline = time.monotonic() + 180
    state = None
    while time.monotonic() < deadline:
        state = g.wait_map(mapname, timeout=180, collect=lines)
        if state and math.dist(state["pos"], saved["pos"]) < 200 and state["time"] < saved["time"] + 15:
            return state, True
        lines += g.run(1.0)
        if time.monotonic() > deadline - 150:
            break
    return state, False


def load_map(g, m, result):
    lines = result["log"].setdefault("load", [])
    start = time.monotonic()
    lines += g.send("sv_cheats 1", f"map {m}", timeout=120)
    state = g.wait_map(m, timeout=240, collect=lines)
    if state is None:
        result["loads"] = False
        return None
    result.update(loads=True, load_seconds=round(time.monotonic() - start, 1), start=public(state))
    lines += g.send("god")
    return state


def tour(g, m, dest, result):
    state = load_map(g, m, result)
    if state is None:
        return
    elapsed = 0
    for label, at in (("start", 2), ("run1", 14), ("run2", 32)):
        result["log"]["load"] += g.run(at - elapsed)
        elapsed = at
        g.shot(f"{m}_{label}", dest / f"{label}.jpg")
    saved = g.state()
    result["before_save"] = public(saved)

    # Save before the tour moves the player or disables anything.
    save = f"x86b_{m}"
    lines = result["log"].setdefault("save", [])
    (g.mod / "save" / f"{save}.sav").unlink(missing_ok=True)
    lines += g.send(f"save {save}")
    result["save_bytes"] = wait_save(g, save, lines)

    lines = result["log"].setdefault("tour", [])
    lines += g.send(*(f"ent_fire {t} Disable" for t in TRIGGERS), "noclip")
    points = [("view", p, None) for p in bsp.viewpoints(m)]
    points += [("water", (c[0], c[1], c[2] + 40), 18) for c, area, mat in bsp.water(m)[:2]]
    count = {}
    result["views"] = []
    for kind, p, pitch in points:
        count[kind] = count.get(kind, 0) + 1
        label = f"{kind}{count[kind]}"
        lines += g.send("sv_cheats 1", f"setpos {p[0]:.0f} {p[1]:.0f} {p[2] + 4:.0f}")
        lines += g.run(0.4)
        yaw, more = g.look()
        lines += more + g.send(f"setang {pitch if pitch is not None else 4} {yaw:.1f} 0")
        lines += g.run(1.2)
        path, more = g.shot(f"{m}_{label}", dest / f"{label}.jpg")
        lines += more
        here = g.state()
        result["views"].append(dict(label=label, target=p, state=public(here)))

    if saved and result["save_bytes"]:
        lines = result["log"].setdefault("load_save", [])
        state, restored = load_save(g, save, m, saved, lines)
        lines += g.run(4)
        state2 = g.state()
        result.update(after_load=public(state), restored=restored, after_load_later=public(state2))
        g.shot(f"{m}_loaded", dest / "loaded.jpg")
    else:
        result["restored"] = False


def inside(point, bounds, margin=16):
    low, high = bounds
    return all(low[i] - margin <= point[i] <= high[i] + margin for i in range(3))


def positions(m, cl):
    """Where to stand to take a transition, first the natural place."""
    c = cl["center"]
    low, high = cl["bounds"]
    stand = (c[0], c[1], max(low[2] + 1, c[2] - 36))
    volumes = bsp.transition_volumes(m, cl["landmark"])
    attempts = []
    if not cl["flags"] & 2 and not cl["disabled"] and (not volumes or any(inside(c, v[1]) for v in volumes)):
        attempts.append(("touch", stand))
    # The game refuses an input fired from outside the transition volume, or,
    # without one, from outside the landmark's visibility set.
    if volumes:
        for centre, bounds in volumes:
            if inside(c, bounds):
                attempts.append(("input", stand))
            attempts.append(("input", (centre[0], centre[1], max(bounds[0][2] + 1, centre[2] - 36))))
    else:
        attempts.append(("input", stand))
        mark = bsp.landmark(m, cl["landmark"])
        if mark:
            attempts.append(("input", (mark[0], mark[1], mark[2] - 32)))
    return attempts


def transition(g, m, cl, dest, result):
    entry = dict(to=cl["to"], name=cl["name"], model=cl["model"], landmark=cl["landmark"], flags=cl["flags"],
                 disabled=cl["disabled"], log=[], refused=[])
    result.setdefault("transitions", []).append(entry)
    lines = entry["log"]
    entry["landmarks"] = [bsp.landmark(m, cl["landmark"]), bsp.landmark(cl["to"], cl["landmark"])]
    entry["ok"] = False
    # A refused change latches the trigger, so each attempt starts from the save.
    for method, where in positions(m, cl):
        saved = result.get("before_save")
        if saved and result.get("save_bytes"):
            state, restored = load_save(g, f"x86b_{m}", m, saved, lines)
        else:
            lines += g.send("sv_cheats 1", f"map {m}")
            state = g.wait_map(m, collect=lines)
            lines += g.send("god")
        if state is None:
            entry["error"] = "could not return to the source map"
            return
        lines += g.run(1.5)
        lines += g.send("sv_cheats 1", "give weapon_crowbar", "give weapon_pistol")
        lines += g.run(1.0)
        entry["before"] = public(g.state())
        entry["method"] = method
        entry["teleport"] = where
        first = len(lines)
        lines += g.send("sv_cheats 1", "developer 2", "noclip", f"setpos {where[0]:.1f} {where[1]:.1f} {where[2]:.1f}",
                        "noclip")
        if method == "input":
            lines += g.run(0.5)
            entry["at_trigger"] = public(g.state(timeout=240))
            lines += g.send("script_execute x86b_test",
                            f"script x86b_changelevel(\"{cl['model']}\", \"ChangeLevel\")")
        state = None
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            here = g.state(timeout=240)
            # The console lines a state poll read (a destination's Spawn Server line can land there).
            lines += here["lines"] if here else []
            if here and here["map"] != m:
                state = g.wait_map(cl["to"], timeout=200, collect=lines)
                break
            if here and "pos" in here and method == "touch":
                entry["at_trigger"] = public(here)
            lines += g.run(0.5)
        lines += g.send("developer 1")
        entry["refused"] += [f"{method}: {l}" for l in lines[first:] if "abort" in l.lower()]
        if state is None:
            continue
        entry["ok"] = True
        entry["arrival"] = public(state)
        lines += g.run(5)
        entry["after"] = public(g.state())
        tag = f"to_{cl['to'].replace('rtbr_', '')}"
        g.shot(f"{m}_{tag}", dest / f"{tag}_{cl['model'][1:]}.jpg")
        lines += g.send("script_execute x86b_test", "script x86b_npcs(1, 900)")
        lines += g.run(0.5)
        return
    entry["after"] = public(g.state())


def prepare(g, m, result):
    """Load a map and save it, for running its transitions alone."""
    if load_map(g, m, result) is None:
        return
    result["log"]["load"] += g.run(8)
    result["before_save"] = public(g.state())
    lines = result["log"].setdefault("save", [])
    (g.mod / "save" / f"x86b_{m}.sav").unlink(missing_ok=True)
    lines += g.send(f"save x86b_{m}")
    result["save_bytes"] = wait_save(g, f"x86b_{m}", lines)


def fresh_load(g, m, out):
    """Load the save an earlier tour made of m, in this (another) process."""
    dest = out / m
    result = dict(map=m, log={})
    earlier = json.loads((dest / "result.json").read_text()) if (dest / "result.json").exists() else {}
    saved = earlier.get("before_save")
    try:
        if not saved or not earlier.get("save_bytes") or not (g.mod / "save" / f"x86b_{m}.sav").exists():
            result["error"] = "no save from an earlier tour"
            return
        lines = result["log"].setdefault("load_save", [])
        state, restored = load_save(g, f"x86b_{m}", m, saved, lines)
        lines += g.run(6)
        later = g.state()
        result.update(after_load=public(state), restored=restored, after_load_later=public(later),
                      alive=bool(later and later.get("hp", 0) > 0))
        g.shot(f"{m}_fresh", dest / "fresh_loaded.jpg")
        result["completed"] = True
    except (GameDied, GameHung) as e:
        result["failure"] = f"{type(e).__name__}: {e}"
        result["failure_lines"] = getattr(e, "lines", [])[-80:]
        raise
    finally:
        (dest / "fresh_load.json").write_text(json.dumps(result, indent=1))
        note(f"{m}: fresh-process load restored={result.get('restored')}", result.get("error") or
             result.get("failure", "")[:600])


def test_map(g, m, out, transitions, only=None):
    dest = out / m
    dest.mkdir(parents=True, exist_ok=True)
    result = dict(map=m, log={})
    name = "result.json" if only is None else "transitions.json"
    try:
        if only is None:
            tour(g, m, dest, result)
        else:
            prepare(g, m, result)
        if transitions and result.get("loads"):
            for cl in bsp.changelevels(m):
                if only is None or not only or cl["to"] in only:
                    transition(g, m, cl, dest, result)
        result["completed"] = True
    except (GameDied, GameHung) as e:
        result["completed"] = False
        result["failure"] = f"{type(e).__name__}: {e}"
        result["failure_lines"] = getattr(e, "lines", [])[-80:]
        raise
    except Exception:
        result["completed"] = False
        result["failure"] = traceback.format_exc()
    finally:
        (dest / name).write_text(json.dumps(result, indent=1))
        summary = f"{m}: loads={result.get('loads')} {result.get('load_seconds')}s save={result.get('save_bytes')} " \
                  f"restored={result.get('restored')} " + " ".join(
                      f"->{t['to']}:{t.get('ok')}/{t.get('method')}" for t in result.get("transitions", []))
        note(summary, "" if result.get("completed") else "FAILED " + str(result.get("failure"))[:600])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", type=Path, default=OUT)
    parser.add_argument("--no-transitions", action="store_true")
    parser.add_argument("--per-session", type=int, default=3)
    parser.add_argument("--transitions-only", action="store_true",
                        help="map arguments may be MAP or MAP:DESTINATION[,DESTINATION]; writes transitions.json")
    parser.add_argument("--fresh-load", action="store_true",
                        help="load the saves an earlier tour made, each in a process that did not make it")
    parser.add_argument("maps", nargs="*", help="map names (default: all, in campaign order)")
    args = parser.parse_args()
    queue = args.maps or bsp.ORDER
    session = 0
    while queue:
        batch, queue = queue[:args.per_session], queue[args.per_session:]
        session += 1
        label = f"s{int(time.time())}"
        done = 0
        try:
            with Session(label, args.out / "sessions", timeout=1500) as g:
                g.send(timeout=240)
                for m in batch:
                    done += 1
                    if args.fresh_load:
                        fresh_load(g, m, args.out)
                    elif args.transitions_only:
                        name, _, targets = m.partition(":")
                        test_map(g, name, args.out, True, [t for t in targets.split(",") if t])
                    else:
                        test_map(g, m, args.out, not args.no_transitions)
        except (GameDied, GameHung) as e:
            note("session ended:", type(e).__name__, str(e)[-1500:])
            queue = batch[max(done, 1):] + queue
        except Exception:
            note("harness error", traceback.format_exc())
            queue = batch[max(done, 1):] + queue
        if g.front_violations:
            note("FRONTMOST VIOLATION", g.front_violations)
        note(f"session {label} done, exit {getattr(g, 'exit_code', None)}, {len(queue)} maps left")
        time.sleep(2)  # Let a waiting run take the game lock.


if __name__ == "__main__":
    sys.exit(main())
