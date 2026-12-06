#!/usr/bin/env python3
"""Main menu flows by console command: dialogs, chapter starts, load game, video options.

    menu.py [dialogs] [chapters] [saves] [options] [--gamepadui] [--out DIR]

With no section named, all four run. Screenshots and result.json go to
<out>/menu (or menu-gamepadui).
"""
import argparse
import json
import time
from pathlib import Path

import bsp
from session import Session, GameDied, GameHung
from tour import OUT, note, public, wait_save

CHAPTERS = {i: next(m for line in (bsp.MOD / f"cfg/chapter{i}.cfg").read_text().split("\n")
                    for m in line.split()[1:] if line.startswith("map ")) for i in range(1, 11)}
DIALOGS = ("OpenNewGameDialog", "OpenLoadGameDialog", "OpenOptionsDialog", "OpenAchievementsDialog",
           "OpenBonusMapsDialog", "OpenSaveGameDialog")


def at_menu(g, lines):
    lines += g.send("disconnect", timeout=120)
    lines += g.run(4)
    lines += g.send("gameui_activate")
    lines += g.run(3)


def dialogs(g, dest, result, lines):
    g.shot("menu_main", dest / "main.jpg")
    for command in DIALOGS[:-1]:
        lines += g.send(f"gamemenucommand {command}")
        lines += g.run(4)
        g.shot(f"menu_{command}", dest / f"{command}.jpg")
        # Dialogs stack; a trip through a background map clears them.
        lines += g.send("map_background background_01")
        lines += g.run(8)
        lines += g.send("gameui_activate")
        lines += g.run(1)
        result.setdefault("dialogs", []).append(command)


def chapters(g, dest, result, lines):
    for number, mapname in CHAPTERS.items():
        at_menu(g, lines)
        # What the New Game dialog runs for the chosen chapter.
        lines += g.send("progress_enable", f"exec chapter{number}", timeout=120)
        state = g.wait_map(mapname, timeout=200, collect=lines)
        lines += g.run(6)
        later = g.state(timeout=200)
        g.shot(f"menu_chapter{number}", dest / f"chapter{number}.jpg")
        result.setdefault("chapters", {})[number] = dict(map=mapname, ok=state is not None, state=public(later))
        note("chapter", number, mapname, "ok" if state else "FAIL", later and later.get("weapons"))


def saves(g, dest, result, lines):
    lines += g.send("sv_cheats 1", "map rtbr_d1_trainstation01", timeout=120)
    g.wait_map("rtbr_d1_trainstation01", collect=lines)
    lines += g.run(10)
    for name, command in (("quick", "save quick"), ("x86b_menu_manual", "save x86b_menu_manual"),
                          ("autosave", "autosave")):
        (g.mod / "save" / f"{name}.sav").unlink(missing_ok=True)
        lines += g.send(command)
        size = wait_save(g, name, lines, timeout=30)
        result.setdefault("saved", {})[name] = size
    before = g.state()
    lines += g.send("gamemenucommand OpenSaveGameDialog")
    lines += g.run(3)
    g.shot("menu_OpenSaveGameDialog", dest / "OpenSaveGameDialog.jpg")
    for name in ("quick", "x86b_menu_manual", "autosave"):
        at_menu(g, lines)
        if name == "quick":
            lines += g.send("gamemenucommand OpenLoadGameDialog")
            lines += g.run(3)
            g.shot("menu_load_with_saves", dest / "load_with_saves.jpg")
        lines += g.send(f"load {name}", timeout=120)
        state = g.wait_map("rtbr_d1_trainstation01", timeout=200, collect=lines)
        lines += g.run(3)
        g.shot(f"menu_loaded_{name}", dest / f"loaded_{name}.jpg")
        result.setdefault("loaded", {})[name] = dict(ok=state is not None, before=public(before), state=public(state))
        note("load", name, "ok" if state else "FAIL")


def options(g, dest, result, lines):
    lines += g.send("sv_cheats 1", "map rtbr_d2_outercanals02", timeout=120)
    g.wait_map("rtbr_d2_outercanals02", collect=lines)
    lines += g.run(5)
    lines += g.send("noclip", "setang 10 0 0")
    steps = [("base", []), ("aa4", ["mat_antialias 4"]), ("aniso16", ["mat_forceaniso 16"]),
             ("picmip2", ["mat_picmip 2"]), ("picmip0", ["mat_picmip -1"]),
             ("water",["r_waterforceexpensive 1", "r_waterforcereflectentities 1"]),
             ("shadows", ["r_flashlightdepthtexture 0"]), ("shadows_on", ["r_flashlightdepthtexture 1"]),
             ("hdr1", ["mat_hdr_level 1"]), ("hdr2", ["mat_hdr_level 2"]),
             ("res", ["mat_setvideomode 1600 900 1"]), ("res_back", ["mat_setvideomode 1280 720 1"]),
             ("vsync", ["mat_vsync 1"]), ("queue0", ["mat_queue_mode 0"]), ("queue", ["mat_queue_mode -1"]),
             ("aa0", ["mat_antialias 0"])]
    for name, commands in steps:
        for command in commands:
            lines += g.send(command, timeout=180)
        lines += g.run(12 if name.startswith("hdr") else 5)
        state = g.state(timeout=200)
        path, more = g.shot(f"menu_opt_{name}", dest / f"opt_{name}.jpg")
        lines += more
        result.setdefault("options", {})[name] = dict(ok=state is not None and path is not None)
        note("option", name, "ok" if path else "FAIL")
    lines += g.send("gamemenucommand OpenOptionsDialog")
    lines += g.run(4)
    g.shot("menu_options_ingame", dest / "options_ingame.jpg")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("sections", nargs="*", default=[])
    parser.add_argument("--gamepadui", action="store_true")
    parser.add_argument("--out", type=Path, default=OUT)
    args = parser.parse_args()
    dest = args.out / ("menu-gamepadui" if args.gamepadui else "menu")
    dest.mkdir(parents=True, exist_ok=True)
    engine = ["-gamepadui"] if args.gamepadui else []
    sections = args.sections or ["dialogs", "chapters", "saves", "options"]
    for section in sections:
        result = {}
        lines = []
        label = f"menu-{section}-{int(time.time())}"
        try:
            with Session(label, args.out / "sessions", args=engine, timeout=1500) as g:
                lines += g.send(timeout=240)
                lines += g.run(8)
                lines += g.send("gameui_activate", "sv_cheats 1")
                lines += g.run(3)
                dict(dialogs=dialogs, chapters=chapters, saves=saves, options=options)[section](g, dest, result, lines)
                result["completed"] = True
        except (GameDied, GameHung) as e:
            result["completed"] = False
            result["failure"] = f"{type(e).__name__}: {str(e)[-3000:]}"
            lines += getattr(e, "lines", [])
            note(section, "FAILED", result["failure"][-1200:])
        result["front_violations"] = g.front_violations
        (dest / f"{section}.json").write_text(json.dumps(dict(result, log=lines), indent=1))
        note(section, "done", result.get("completed"))
        time.sleep(2)


if __name__ == "__main__":
    main()
