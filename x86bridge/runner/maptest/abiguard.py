#!/usr/bin/env python3
"""RTBR on the native-ABI path under the ABI guard (X86B_ABI_GUARD, ../../docs/abi-guard.md).

    MAPTEST_NATIVE=1 abiguard.py [scenario ...] [--out DIR] [--mute LIB] [--user-cfg CFG]

Runs each scenario in its own process with the sound system on but muted (run_native.py
--muted-sound, snd_mute_losefocus 0), the user's config.cfg and the guard writing
coverage-<pid>.tsv / hits-<pid>.tsv under <out>/guard. Afterwards
../abi_guard_report.py <out>/guard summarizes them.

Scenarios: startup (startup videos, menu dialogs, achievements, options), options (video
options applied in a map), saves (save, quick, autosave and loads), fresh (loads of those
saves in a new process), chain (the campaign in one process), lipsync (a choreographed scene
with speech and captions), story (scripted scenes on the first maps, captions on), vehicles
(airboat, jeep, APC), combat (NPCs, weapons, grenades, explosions, decals), physics (gravity
gun, props, ragdolls), flashlight, water, effects (ropes, particles, fire, sparks), hud.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import time
import traceback
from pathlib import Path

os.environ.setdefault("MAPTEST_NATIVE", "1")
os.environ.setdefault("MAPTEST_WAIT_OTHERS", "1800")

import bsp  # noqa: E402
import menu  # noqa: E402
import session  # noqa: E402
from session import Session, GameDied, GameHung  # noqa: E402
from tour import note, public, wait_save  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
MUTE = ROOT / "build/host/libx86bridge_mute.dylib"
USER_CFG = Path("/Volumes/Storage/sco/scratch-native-abi/user-cfg-2026-12-01/config.cfg")
OUT = Path("/Volumes/Storage/sco/scratch-native-abi/abiguard/campaign")


def load(g, m, lines, timeout=240):
    lines += g.send("sv_cheats 1", f"map {m}", timeout=120)
    state = g.wait_map(m, timeout=timeout, collect=lines)
    lines += g.send("sv_cheats 1", "god", "snd_mute_losefocus 0")
    return state


def ents(m, prefix):
    try:
        return [e for e in bsp.entities(m) if e.get("classname", "").startswith(prefix)]
    except Exception:
        return []


def face_open(g, lines, pitch=6):
    yaw, more = g.look()
    lines += more + g.send(f"setang {pitch} {yaw:.1f} 0")
    return yaw


def hold(g, lines, button, seconds):
    lines += g.send(f"+{button}")
    lines += g.run(seconds)
    lines += g.send(f"-{button}")


# ---- scenarios -------------------------------------------------------------------------------

def startup(g, dest, result, lines):
    """Startup videos (--vid), the main menu, every dialog, the achievements panel."""
    lines += g.run(20)
    g.shot("ag_menu", dest / "menu.jpg")
    menu.dialogs(g, dest, result, lines)
    for command in ("OpenAchievementsDialog", "OpenOptionsDialog", "OpenNewGameDialog", "OpenBonusMapsDialog"):
        lines += g.send(f"gamemenucommand {command}")
        lines += g.run(3)
        g.shot(f"ag_{command}", dest / f"{command}.jpg")
    lines += g.send("gamemenucommand OpenPlayerListDialog", "gamemenucommand OpenCreateMultiplayerGameDialog")
    lines += g.run(3)


def options(g, dest, result, lines):
    menu.options(g, dest, result, lines)


def saves(g, dest, result, lines):
    menu.saves(g, dest, result, lines)
    # A save on a later map with an NPC companion, vehicles and physics around, for 'fresh'.
    for m in ("rtbr_d1_lab01", "rtbr_d2_outercanals02", "rtbr_d3_wastelandjeep01"):
        if load(g, m, lines) is None:
            continue
        lines += g.run(8)
        name = f"x86b_ag_{m}"
        (g.mod / "save" / f"{name}.sav").unlink(missing_ok=True)
        lines += g.send(f"save {name}")
        result.setdefault("saved", {})[name] = wait_save(g, name, lines)


def fresh(g, dest, result, lines):
    """Loads of the saves another process made."""
    for name, m in (("x86b_menu_manual", "rtbr_d1_trainstation01"), ("quick", "rtbr_d1_trainstation01"),
                    ("x86b_ag_rtbr_d1_lab01", "rtbr_d1_lab01"), ("x86b_ag_rtbr_d2_outercanals02", "rtbr_d2_outercanals02"),
                    ("x86b_ag_rtbr_d3_wastelandjeep01", "rtbr_d3_wastelandjeep01")):
        if not (g.mod / "save" / f"{name}.sav").exists():
            result.setdefault("missing", []).append(name)
            continue
        lines += g.send("sv_cheats 1", f"load {name}", timeout=120)
        state = g.wait_map(m, timeout=240, collect=lines)
        lines += g.run(6)
        g.shot(f"ag_fresh_{name}", dest / f"fresh_{name}.jpg")
        result.setdefault("loaded", {})[name] = public(state)
        note("fresh load", name, "ok" if state else "FAIL")


def chain(g, dest, result, lines):
    import chain as chainmod
    route = chainmod.PATH
    load(g, route[0], lines)
    lines += g.send("sv_cheats 1", "give weapon_crowbar", "give weapon_pistol", "give weapon_smg1",
                    "give weapon_physcannon")
    for index, m in enumerate(route):
        lines += g.run(6)
        g.shot(f"ag_chain_{index:02d}", dest / f"chain_{index:02d}_{m}.jpg")
        if m == route[-1]:
            break
        method = chainmod.take(g, m, route[index + 1], lines)
        result.setdefault("steps", []).append([m, route[index + 1], method])
        note("chain", m, "->", route[index + 1], method)
        if method is None:
            break
        lines += g.send("sv_cheats 1", "god")


def lipsync(g, dest, result, lines):
    load(g, "rtbr_d1_terminal", lines)
    lines += g.run(10)
    lines += g.send("closecaption 1", "cc_subtitles 0", "cc_lang english", "r_drawviewmodel 0", "notarget",
                    "setang 50 270 0")
    lines += g.run(1)
    lines += g.send("exec x86b_lipsync_spawn")
    lines += g.run(2)
    lines += g.send("setang -2 270 0", "fov 35")
    lines += g.run(4)
    lines += g.send("ent_fire lsscene Start")
    for i in range(8):
        lines += g.run(1.5)
        g.shot(f"ag_lipsync_{i}", dest / f"lipsync_{i}.jpg")
    lines += g.send("fov 90", "cc_subtitles 1")
    lines += g.run(3)


def story(g, dest, result, lines):
    """Scripted scenes and speech as they play: intro and trainstation01, captions on."""
    lines += g.send("closecaption 1", "cc_subtitles 0")
    for m, seconds in (("rtbr_d1_intro", 60), ("rtbr_d1_trainstation01", 45), ("rtbr_d2_eliden", 40)):
        if load(g, m, lines) is None:
            continue
        lines += g.send("closecaption 1", "notarget")
        for i in range(seconds // 15):
            lines += g.run(15)
            g.shot(f"ag_story_{m}_{i}", dest / f"story_{m}_{i}.jpg")
        # Any scene the map holds, started by hand.
        for e in ents(m, "logic_choreographed_scene")[:6]:
            if e.get("targetname"):
                lines += g.send(f"ent_fire {e['targetname']} Start")
        lines += g.run(15)


def vehicles(g, dest, result, lines):
    plans = [("rtbr_d2_outercanals01", "prop_vehicle_airboat", "ch_createairboat"),
             ("rtbr_d3_wastelandjeep01", "prop_vehicle_jeep",
              # Mapbase's ch_createjeep names a class it does not have (prop_vehicle_hl2buggy).
              "ent_create prop_vehicle_jeep model models/buggy.mdl vehiclescript scripts/vehicles/jeep_test.txt"),
             ("rtbr_d1_lab01", "prop_vehicle", None)]
    for m, cls, create in plans:
        if load(g, m, lines) is None:
            continue
        lines += g.run(4)
        face_open(g, lines, pitch=20)
        name = None
        if create:
            lines += g.send(create)
            lines += g.run(2)
            lines += g.send("ent_fire !picker AddOutput \"targetname x86b_car\"")
            name = "x86b_car"
        found = [e for e in ents(m, cls) if e.get("targetname")]
        targets = ([name] if name else []) + [e["targetname"] for e in found[:2]]
        for target in targets:
            lines += g.send(f"ent_fire {target} Unlock", f"ent_fire {target} TurnOn",
                            f"ent_fire {target} EnterVehicleImmediate", f"ent_fire {target} EnterVehicle")
            lines += g.run(3)
            g.shot(f"ag_vehicle_{m}_{target}_in", dest / f"vehicle_{m}_{target}_in.jpg")
            hold(g, lines, "forward", 4)
            lines += g.send("+moveleft")
            hold(g, lines, "forward", 3)
            lines += g.send("-moveleft")
            hold(g, lines, "jump", 1)
            hold(g, lines, "attack", 2)
            hold(g, lines, "attack2", 1)
            hold(g, lines, "back", 2)
            g.shot(f"ag_vehicle_{m}_{target}_drive", dest / f"vehicle_{m}_{target}_drive.jpg")
            # Leave as a player does (+use). Firing ExitVehicle as well, after a +use exit, makes
            # RTBR's airboat think with no driver and crash (server.dll, in play too).
            lines += g.send("+use")
            lines += g.run(1)
            lines += g.send("-use")
            lines += g.run(2)
            result.setdefault("vehicles", []).append([m, target])


def combat(g, dest, result, lines):
    load(g, "rtbr_d1_construction01", lines)
    lines += g.run(4)
    lines += g.send("impulse 101", "give weapon_frag", "give weapon_rpg", "give weapon_crossbow",
                    "give weapon_shotgun", "give weapon_357", "give weapon_ar2", "give weapon_physcannon",
                    "notarget 0")
    yaw = face_open(g, lines, pitch=2)
    for npc in ("npc_combine_s", "npc_metropolice", "npc_zombie", "npc_headcrab", "npc_antlion",
                "npc_manhack", "npc_citizen", "npc_barney"):
        lines += g.send(f"npc_create {npc}")
        lines += g.run(0.5)
    lines += g.send("give weapon_smg1", "use weapon_smg1")
    lines += g.run(2)
    for weapon, button, seconds in (("weapon_smg1", "attack", 3), ("weapon_smg1", "attack2", 0.3),
                                    ("weapon_ar2", "attack", 3), ("weapon_ar2", "attack2", 0.3),
                                    ("weapon_shotgun", "attack", 2), ("weapon_357", "attack", 2),
                                    ("weapon_crossbow", "attack", 1), ("weapon_frag", "attack", 1),
                                    ("weapon_rpg", "attack", 1), ("weapon_pistol", "attack", 2),
                                    ("weapon_crowbar", "attack", 2)):
        lines += g.send(f"use {weapon}")
        lines += g.run(1)
        hold(g, lines, button, seconds)
        lines += g.run(1)
    g.shot("ag_combat_1", dest / "combat_1.jpg")
    lines += g.send("setang 30 %.1f 0" % yaw, "use weapon_smg1")
    hold(g, lines, "attack", 2)  # decals on the ground
    lines += g.send("ent_create env_explosion targetname x86b_boom iMagnitude 120", "ent_fire x86b_boom Explode")
    lines += g.run(2)
    lines += g.send("hurtme 5", "god")
    lines += g.run(1)
    lines += g.send("npc_kill", "ent_fire npc_* SetHealth 0")
    lines += g.run(8)
    g.shot("ag_combat_2", dest / "combat_2.jpg")
    lines += g.send("r_cleardecals", "god")


def physics(g, dest, result, lines):
    load(g, "rtbr_d1_industrial", lines)
    lines += g.run(4)
    lines += g.send("give weapon_physcannon", "use weapon_physcannon")
    face_open(g, lines, pitch=25)
    for model in ("models/props_junk/wood_crate001a.mdl", "models/props_c17/oildrum001.mdl",
                  "models/props_junk/watermelon01.mdl", "models/props_c17/FurnitureChair001a.mdl"):
        lines += g.send(f"ent_create prop_physics model {model}")
        lines += g.run(1)
        hold(g, lines, "attack2", 2)       # pull and hold
        lines += g.run(1)
        hold(g, lines, "attack", 0.3)      # punt
        lines += g.run(1)
    lines += g.send("ent_create prop_ragdoll model models/Humans/Group01/male_07.mdl")
    lines += g.run(2)
    hold(g, lines, "attack2", 2)
    hold(g, lines, "attack", 0.3)
    lines += g.send("sv_gravity 150")
    lines += g.run(3)
    lines += g.send("physcannon_mega_enabled 1", "npc_create npc_combine_s")
    lines += g.run(2)
    hold(g, lines, "attack2", 2)
    hold(g, lines, "attack", 0.3)
    lines += g.send("physcannon_mega_enabled 0", "sv_gravity 600", "phys_timescale 0.5")
    lines += g.run(3)
    g.shot("ag_physics", dest / "physics.jpg")
    lines += g.send("phys_timescale 1")


def flashlight(g, dest, result, lines):
    load(g, "rtbr_d1_underground", lines)
    lines += g.run(4)
    lines += g.send("impulse 100", "r_flashlightdepthtexture 1", "npc_create npc_citizen")
    for i, yaw in enumerate((0, 90, 180, 270)):
        lines += g.send(f"setang 10 {yaw} 0")
        lines += g.run(1.5)
        g.shot(f"ag_flashlight_{i}", dest / f"flashlight_{i}.jpg")
    lines += g.send("impulse 100")
    lines += g.run(1)
    lines += g.send("impulse 100")
    lines += g.run(2)


def water(g, dest, result, lines):
    for m in ("rtbr_d2_outercanals02", "rtbr_d2_innercanals"):
        if load(g, m, lines) is None:
            continue
        lines += g.send("noclip", "r_waterforceexpensive 1", "r_waterforcereflectentities 1")
        for i, (c, area, mat) in enumerate(bsp.water(m)[:2]):
            lines += g.send(f"setpos {c[0]:.0f} {c[1]:.0f} {c[2] + 60:.0f}", "setang 25 0 0")
            lines += g.run(2)
            g.shot(f"ag_water_{m}_{i}", dest / f"water_{m}_{i}.jpg")
            lines += g.send(f"setpos {c[0]:.0f} {c[1]:.0f} {c[2] - 40:.0f}", "setang -20 0 0")
            lines += g.run(2)
            g.shot(f"ag_water_{m}_{i}_under", dest / f"water_{m}_{i}_under.jpg")
        lines += g.send("noclip", "r_waterforceexpensive 0")


def effects(g, dest, result, lines):
    load(g, "rtbr_d1_trainstation01", lines)
    lines += g.run(4)
    face_open(g, lines, pitch=15)
    for command in ("ent_create env_fire targetname x86b_fire firesize 64 spawnflags 1",
                    "ent_fire x86b_fire StartFire",
                    "ent_create env_spark targetname x86b_spark spawnflags 64 MaxDelay 0.2",
                    "ent_fire x86b_spark StartSpark",
                    "ent_create env_smokestack targetname x86b_smoke InitialState 1 Rate 20 BaseSpread 20 Speed 30",
                    "ent_create info_particle_system targetname x86b_part effect_name explosion_turret_break start_active 1",
                    "ent_create env_sprite targetname x86b_sprite model sprites/glow01.spr rendermode 9 spawnflags 1",
                    "ent_create env_beam targetname x86b_beam texture sprites/laserbeam.spr life 0 spawnflags 1",
                    "ent_create env_shake amplitude 4 duration 2 radius 2000", "ent_create env_splash scale 10"):
        lines += g.send(command)
        lines += g.run(0.5)
    lines += g.run(4)
    g.shot("ag_effects", dest / "effects.jpg")
    # The ropes the map holds, seen from near the first one.
    ropes = ents("rtbr_d1_trainstation01", "move_rope") + ents("rtbr_d1_trainstation01", "keyframe_rope")
    if ropes and ropes[0].get("origin"):
        o = [float(x) for x in ropes[0]["origin"].split()]
        lines += g.send("noclip", f"setpos {o[0]:.0f} {o[1] - 150:.0f} {o[2]:.0f}", "setang 0 90 0")
        lines += g.run(3)
        g.shot("ag_ropes", dest / "ropes.jpg")
        lines += g.send("noclip")


def hud(g, dest, result, lines):
    load(g, "rtbr_d1_freetvs", lines)
    lines += g.run(4)
    lines += g.send("impulse 101", "god")
    for slot in ("slot1", "slot2", "slot3", "slot4", "slot5", "slot6", "invnext", "invprev", "lastinv"):
        lines += g.send(slot, "+attack", "-attack")
        lines += g.run(0.6)
    lines += g.send("give item_healthkit", "give item_battery", "+zoom")
    lines += g.run(1)
    lines += g.send("-zoom", "+showscores")
    lines += g.run(1)
    lines += g.send("-showscores", "god", "hurtme 20")
    lines += g.run(2)
    g.shot("ag_hud", dest / "hud.jpg")
    lines += g.send("god", "gameui_activate")
    lines += g.run(2)
    lines += g.send("gamemenucommand OpenOptionsDialog")
    lines += g.run(3)
    g.shot("ag_hud_pause", dest / "hud_pause.jpg")
    lines += g.send("gameui_hide")
    lines += g.run(1)


SCENARIOS = dict(startup=startup, options=options, saves=saves, fresh=fresh, chain=chain, lipsync=lipsync,
                 story=story, vehicles=vehicles, combat=combat, physics=physics, flashlight=flashlight,
                 water=water, effects=effects, hud=hud)
TIMEOUTS = dict(chain=7200, options=2400, startup=1800)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("scenarios", nargs="*")
    ap.add_argument("--out", type=Path, default=OUT)
    ap.add_argument("--mute", type=Path, default=MUTE)
    ap.add_argument("--user-cfg", type=Path, default=USER_CFG)
    ap.add_argument("--no-guard", action="store_true", help="the same scenarios without the guard (to compare)")
    args = ap.parse_args()
    if not args.mute.is_file():
        raise SystemExit(f"missing {args.mute}: no run without the mute library")
    names = args.scenarios or list(SCENARIOS)
    guard = args.out / "guard"
    guard.mkdir(parents=True, exist_ok=True)
    for name in names:
        dest = args.out / name
        dest.mkdir(parents=True, exist_ok=True)
        if args.no_guard:
            os.environ.pop("X86B_ABI_GUARD", None)
        else:
            os.environ["X86B_ABI_GUARD"] = str(guard / name)
        os.environ["MAPTEST_RUN_NATIVE_OPTS"] = f"--muted-sound {args.mute}" + (" --vid" if name == "startup" else "")
        result, lines = {}, []
        label = f"ag-{name}-{int(time.time())}"
        g = None
        try:
            # The user's settings (config.cfg and videoconfig_mac.cfg beside it), before the game reads them.
            cfgdir = session.NATIVE_STAGE / "root/rtbr/cfg"
            for f in (args.user_cfg, args.user_cfg.with_name("videoconfig_mac.cfg")):
                if f.is_file() and cfgdir.is_dir() and not cfgdir.is_symlink():
                    shutil.copyfile(f, cfgdir / f.name)
            with Session(label, args.out / "sessions", timeout=TIMEOUTS.get(name, 1500)) as g:
                lines += g.send(timeout=300)
                lines += g.send("sv_cheats 1", "snd_mute_losefocus 0", "volume 0")
                SCENARIOS[name](g, dest, result, lines)
                result["completed"] = True
        except (GameDied, GameHung) as e:
            result["completed"] = False
            result["failure"] = f"{type(e).__name__}: {str(e)[-4000:]}"
            lines += getattr(e, "lines", [])
            note(name, "FAILED", result["failure"][-1500:])
        except Exception:
            result["completed"] = False
            result["failure"] = traceback.format_exc()
            note(name, "ERROR", result["failure"][-1500:])
        if g is not None:
            result["front_violations"] = g.front_violations
            runlog = args.out / "sessions" / f"{label}.run.log"
            if runlog.exists():
                text = runlog.read_text(errors="replace")
                result["guard_lines"] = [l for l in text.splitlines() if "abi-guard" in l][:400]
                result["mute_loaded"] = "x86bridge_mute: loaded" in text
        (dest / "result.json").write_text(json.dumps(dict(result, log=lines[-4000:]), indent=1))
        note(name, "done", result.get("completed"), "mute" if result.get("mute_loaded") else "NO MUTE LINE")
        time.sleep(2)


if __name__ == "__main__":
    main()
