#!/usr/bin/env python3
"""Windows-only Source games on Steam (standalone Source mods such as Entropy : Zero 2) on the native macOS engine,
as one Steam Play tool for Steam with NotProton.

usage: steam_play.py install APPID --build <waf install --destdir> --bridge <x86bridge build> [--game DIR]
       steam_play.py map APPID [--game DIR --manifest <appmanifest_APPID.acf>]
       steam_play.py status
       steam_play.py uninstall APPID

install    put the native engine (hl2_osx, bin/*.dylib, the x86bridge libraries) and source_mac.sh into the game's
           Steam install folder (found from Steam's manifest, or --game), and write the tool to Steam's
           compatibilitytools.d
map        quit Steam (never while a game it started runs), make the tool the game's compatibility tool
           (CompatToolMapping in config/config.vdf) and start Steam again in the background. With --manifest, a
           folder that already holds the game's current depots is recorded as installed from that manifest
status     the tool, the games mapped to it and their install folders, and NotProton
uninstall  remove the game's mapping and its native files (the game's own files stay); the tool goes with the last game

NotProton switches on Steam for Mac's compatibility-tool support. With the tool chosen for a game, Play runs
`run <verb> <install>/<game>.exe <arguments>` (hl2.exe -game <mod>, a DLC's -game, the player's launch options) and
the tool starts source_mac.sh from the exe's folder with those arguments. The native launcher sees the mod's Windows
client.dll and runs it through x86bridge. Anything else Steam runs through the tool (redistributable installers)
exits 0 at once. Playtime, Cloud and the overlay go through the game's own entry.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

TOOL_ID = 'source_native'
DISPLAY = 'Source engine (native macOS)'
SCRIPT = 'source_mac.sh'
NATIVE_LIST = '.native_files'
STEAM = Path.home() / 'Library/Application Support/Steam'
STEAM_APP = Path('/Applications/Steam.app')
TOOLS = STEAM / 'compatibilitytools.d'
CONFIG = STEAM / 'config/config.vdf'
LIBRARY_FOLDERS = STEAM / 'steamapps/libraryfolders.vdf'
NOTPROTON = Path.home() / 'Library/Application Support/notproton'

DECLARATION = """"compatibilitytools"
{
  "compat_tools"
  {
    "%s"
    {
      "install_path" "."
      "display_name" "%s"
      "from_oslist" "windows"
      "to_oslist" "macos"
    }
  }
}
""" % (TOOL_ID, DISPLAY)

MANIFEST = """"manifest"
{
  "version" "2"
  "commandline" "/run %verb%"
}
"""

# Steam starts the tool through /bin/sh, which loses DYLD_*: source_mac.sh puts the overlay back from
# STEAM_DYLD_INSERT_LIBRARIES, as hl2.sh does.
RUN = r"""#!/bin/sh
# %(display)s Steam Play tool. Steam runs: run <verb> <Windows exe> [arguments], SteamAppId set.
log="$HOME/Library/Logs/%(id)s.log"
mkdir -p "${log%%/*}" 2>/dev/null
verb=${1-}
[ $# -gt 0 ] && shift
case $verb in
  getcompatpath|getnativepath) printf '%%s\n' "${1-}"; exit 0 ;;
  run|waitforexitandrun|waitforexit) ;;
  *) exit 0 ;;
esac
exe=${1-}
[ $# -gt 0 ] && shift
echo "$(date '+%%F %%T') app ${SteamAppId-?} $verb $exe $*" >> "$log"

# The game's exe sits beside the native engine; redistributable installers live in other folders.
dir=$(dirname "$exe")
if [ ! -x "$dir/%(script)s" ]; then
  if [ -n "$STEAM_COMPAT_INSTALL_PATH" ] && [ -x "$STEAM_COMPAT_INSTALL_PATH/%(script)s" ]; then
    echo "  not the game, skipped" >> "$log"
    exit 0
  fi
  echo "  no %(script)s beside $exe: run steam_play.py install ${SteamAppId-APPID}" >> "$log"
  exit 1
fi
echo "  %(script)s $*" >> "$log"
cd "$dir" || exit 1
exec "$dir/%(script)s" "$@"
""" % {'id': TOOL_ID, 'display': DISPLAY, 'script': SCRIPT}

LAUNCH = r"""#!/bin/sh
# The native macOS engine for this Windows-only Source game; its Windows game libraries run through x86bridge.
root=$(cd "${0%%/*}" && pwd)
if [ -n "$STEAM_DYLD_INSERT_LIBRARIES" ] && [ -z "$DYLD_INSERT_LIBRARIES" ]; then
  export DYLD_INSERT_LIBRARIES="$STEAM_DYLD_INSERT_LIBRARIES"
fi
export DYLD_LIBRARY_PATH="$root/bin${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
case " $* " in
  *" -game "*) ;;
  *) set -- -game %(game)s "$@" ;;
esac
ulimit -n 2048
cd "$root" || exit 1
log="$HOME/Library/Logs/%(id)s-%(appid)s.log"
echo "$(date '+%%F %%T') hl2_osx $*" > "$log"
exec "$root/hl2_osx" "$@" >> "$log" 2>&1
"""


def log(msg):
    print(msg, flush=True)


# ---- Steam processes ----------------------------------------------------------------------------------------------

def steam_processes():
    """(pid, executable) of steam_osx and every process it started."""
    rows = {}
    for line in subprocess.run(['ps', '-axo', 'pid=,ppid=,comm='], capture_output=True, text=True).stdout.splitlines():
        parts = line.strip().split(None, 2)
        if len(parts) == 3:
            rows[parts[0]] = (parts[1], parts[2])
    roots = {pid for pid, (_, exe) in rows.items() if os.path.basename(exe) == 'steam_osx'}
    found = []
    for pid, (_, exe) in rows.items():
        p = pid
        while p in rows and p not in roots and p != '1':
            p = rows[p][0]
        if p in roots:
            found.append((pid, exe))
    return found


def steam_running():
    return any(os.path.basename(exe) == 'steam_osx' for _, exe in steam_processes())


def steam_games():
    """Processes Steam started that are not Steam itself (games and their scripts)."""
    own = (str(STEAM), str(STEAM_APP))
    return ['%s %s' % (pid, exe) for pid, exe in steam_processes() if not exe.startswith(own)]


def quit_steam(timeout=180):
    if not steam_processes():
        return False
    games = steam_games()
    if games:
        sys.exit('a game started by Steam is running (%s); nothing changed' % ', '.join(games))
    log('quitting Steam')
    subprocess.run(['osascript', '-e', 'if application id "com.valvesoftware.steam" is running then '
                    'tell application id "com.valvesoftware.steam" to quit'], capture_output=True)
    deadline, nudged = time.time() + timeout, False
    while steam_processes() and time.time() < deadline:
        if not nudged and time.time() > deadline - timeout / 2:
            nudged = True
            subprocess.run(['open', '-g', 'steam://exit'], capture_output=True)
        time.sleep(2)
    if steam_processes():
        sys.exit('Steam did not quit within %d s; nothing changed' % timeout)
    log('Steam has quit')
    return True


def start_steam():
    subprocess.run(['open', '-g', '-a', str(STEAM_APP), '--args', '-silent'], check=True)
    deadline = time.time() + 120
    while not steam_running() and time.time() < deadline:
        time.sleep(2)
    if not steam_running():
        sys.exit('Steam did not start')
    log('Steam started in the background')


# ---- text VDF edits: targeted, so escaped strings elsewhere in Steam's files stay as they are ---------------------

def block_end(text, i):
    """Index just past the '}' closing the block whose '{' is at i, skipping quoted strings."""
    depth = 0
    while i < len(text):
        c = text[i]
        if c == '"':
            i += 1
            while text[i] != '"':
                i += 2 if text[i] == '\\' else 1
        elif c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    raise ValueError('unbalanced braces')


def key_block(text, key, start, end):
    """(open brace, end) of the '"key" {' block directly inside text[start:end], or None."""
    pos = start
    while True:
        m = re.compile(r'"%s"\s*\{' % re.escape(key)).search(text, pos, end)
        if not m:
            return None
        brace = m.end() - 1
        if text.count('{', start, m.start()) - text.count('}', start, m.start()) == 0:
            return brace, block_end(text, brace)
        pos = m.end()


def steam_block(text):
    span = (0, len(text))
    for key in ('InstallConfigStore', 'Software', 'Valve', 'Steam'):
        found = key_block(text, key, *span)
        if not found:
            raise SystemExit('config.vdf: no %s block' % key)
        span = (found[0] + 1, found[1] - 1)
    return span


def mapping_entry(pad, appid):
    return ('%s"%s"\n%s{\n%s\t"name"\t\t"%s"\n%s\t"config"\t\t""\n%s\t"priority"\t\t"250"\n%s}\n'
            % (pad, appid, pad, pad, TOOL_ID, pad, pad, pad))


def set_mapping(text, appid, on):
    start, end = steam_block(text)
    mapping = key_block(text, 'CompatToolMapping', start, end)
    if mapping is None:
        if not on:
            return text
        pad = '\t' * 4
        block = '%s"CompatToolMapping"\n%s{\n%s%s}\n' % (pad, pad, mapping_entry(pad + '\t', appid), pad)
        return text[:start + 1] + block + text[start + 1:]
    m_start, m_end = mapping[0] + 1, mapping[1] - 1
    app = key_block(text, appid, m_start, m_end)
    if app is not None:
        line = text.rfind('\n', 0, text.rfind('"%s"' % appid, m_start, app[0])) + 1
        tail = app[1] + 1 if text[app[1]:app[1] + 1] == '\n' else app[1]
        text = text[:line] + text[tail:]
        m_end -= tail - line
    if on:
        close = text.rfind('\n', 0, m_end) + 1
        text = text[:close] + mapping_entry('\t' * 5, appid) + text[close:]
    return text


def mappings(text):
    """{app id: tool name} of CompatToolMapping."""
    start, end = steam_block(text)
    mapping = key_block(text, 'CompatToolMapping', start, end)
    if not mapping:
        return {}
    body = text[mapping[0] + 1:mapping[1] - 1]
    return {m.group(1): m.group(2) for m in re.finditer(r'"(\d+)"\s*\{[^{}]*?"name"\s*"([^"]*)"', body)}


def library_apps_block(text, library):
    """(open brace, end) of the apps block of the libraryfolders.vdf entry whose path is library."""
    top = key_block(text, 'libraryfolders', 0, len(text))
    if not top:
        raise SystemExit('libraryfolders.vdf: no libraryfolders block')
    for m in re.finditer(r'"path"\s*"([^"]*)"', text):
        if Path(m.group(1)) != library:
            continue
        brace = text.rfind('{', top[0] + 1, m.start())
        entry_end = block_end(text, brace)
        return key_block(text, 'apps', brace + 1, entry_end - 1)
    raise SystemExit('%s is not a Steam library in libraryfolders.vdf' % library)


# ---- games ---------------------------------------------------------------------------------------------------------

def libraries():
    return [Path(m.group(1)) for m in re.finditer(r'"path"\s*"([^"]*)"', LIBRARY_FOLDERS.read_text(errors='replace'))]


def steam_manifest(appid):
    for library in libraries():
        acf = library / 'steamapps' / ('appmanifest_%s.acf' % appid)
        if acf.is_file():
            return acf
    return None


def game_folder(appid, override=None):
    if override:
        return Path(override).resolve()
    acf = steam_manifest(appid)
    if not acf:
        sys.exit('Steam has no manifest for app %s: install it from Steam, or pass --game' % appid)
    installdir = re.search(r'"installdir"\s*"([^"]*)"', acf.read_text(errors='replace')).group(1)
    return acf.parent / 'common' / installdir


def mod_dirs(game):
    """Game directories in the folder that ship Windows game libraries."""
    return sorted(d.name for d in game.iterdir()
                  if d.is_dir() and (d / 'gameinfo.txt').is_file() and (d / 'bin/client.dll').is_file())


def cmd_install(args):
    game = game_folder(args.appid, args.game)
    mods = mod_dirs(game) if game.is_dir() else []
    if not mods:
        sys.exit('%s holds no Source game with Windows game libraries (<dir>/gameinfo.txt and <dir>/bin/client.dll)'
                 % game)
    default = next((m for m in mods if m.lower() == game.name.lower()), mods[0])
    build, bridge = args.build.resolve(), args.bridge.resolve()
    files = [(build / 'hl2_osx', Path('hl2_osx'))]
    files += [(lib, Path('bin') / lib.name) for lib in sorted((build / 'bin').glob('*.dylib'))]
    files += [(bridge / name, Path('bin') / name) for name in ('libx86bridge_host.dylib', 'libx86bridge_abi.dylib')]
    for source, _ in files:
        if not source.is_file():
            sys.exit('missing %s' % source)
    # A test stage's install carries the offline Steam stub in place of the engine's libsteam_api.
    steam_api = build / 'bin/libsteam_api.dylib'
    if b'x86b_offline_steam' in steam_api.read_bytes():
        sys.exit('%s is the offline test stub: run `waf install` again' % steam_api)
    for _, rel in files:
        target = game / rel
        if target.exists() and not target.is_symlink() and target.suffix.lower() in ('.dll', '.exe'):
            sys.exit('%s belongs to the Windows release; not replaced' % target)
    listed = game / NATIVE_LIST
    keep = {str(rel) for _, rel in files} | {SCRIPT}
    for rel in (listed.read_text().split('\n') if listed.is_file() else []):
        if rel and rel not in keep and (game / rel).is_file():
            (game / rel).unlink()
    installed = []
    for source, rel in files:
        target = game / rel
        if target.is_symlink() or target.exists():
            target.unlink()
        shutil.copy2(source, target)
        installed.append(str(rel))
    (game / SCRIPT).write_text(LAUNCH % {'id': TOOL_ID, 'appid': args.appid, 'game': default})
    (game / SCRIPT).chmod(0o755)
    installed.append(SCRIPT)
    listed.write_text('\n'.join(installed) + '\n')
    log('native engine installed in %s (%d files; game directories: %s)' % (game, len(installed), ', '.join(mods)))

    tool = TOOLS / TOOL_ID
    tool.mkdir(parents=True, exist_ok=True)
    (tool / 'compatibilitytool.vdf').write_text(DECLARATION)
    (tool / 'toolmanifest.vdf').write_text(MANIFEST)
    (tool / 'run').write_text(RUN)
    (tool / 'run').chmod(0o755)
    log('tool written: %s (Steam lists it after its next start)' % tool)


def adopted_manifest(appid, game, source):
    """(path, text) of the manifest to write for a folder Steam does not know yet, or None."""
    if steam_manifest(appid):
        return None
    if not game or not source:
        sys.exit('Steam has no manifest for app %s: install it from Steam, or pass --game and --manifest' % appid)
    text = source.read_text()
    if not re.search(r'"appid"\s*"%s"' % appid, text) or not re.search(r'"StateFlags"\s*"4"', text):
        sys.exit('%s is not a finished install of app %s' % (source, appid))
    installdir = re.search(r'"installdir"\s*"([^"]*)"', text).group(1)
    game = Path(game).resolve()
    if game.name.lower() != installdir.lower() or game.parent.name != 'common':
        sys.exit('%s is not <library>/steamapps/common/%s' % (game, installdir))
    return game.parent.parent / ('appmanifest_%s.acf' % appid), text


def cmd_map(args):
    if not (TOOLS / TOOL_ID / 'run').is_file():
        sys.exit('run install first')
    acf = adopted_manifest(args.appid, args.game, args.manifest)
    was_running = quit_steam()
    shutil.copy2(CONFIG, CONFIG.with_name('config.vdf.before-%s' % TOOL_ID))
    text = CONFIG.read_text()
    new = set_mapping(text, args.appid, True)
    if new != text:
        CONFIG.write_text(new)
    log('app %s compatibility tool: %s' % (args.appid, mappings(new).get(args.appid, 'none')))
    if acf:
        path, text = acf
        path.write_text(text)
        log('wrote %s' % path)
        folders = LIBRARY_FOLDERS.read_text()
        apps = library_apps_block(folders, path.parent.parent)
        if apps and not re.search(r'"%s"\s*"' % args.appid, folders[apps[0]:apps[1]]):
            size = re.search(r'"SizeOnDisk"\s*"(\d+)"', text).group(1)
            close = folders.rfind('\n', 0, apps[1] - 1) + 1
            shutil.copy2(LIBRARY_FOLDERS, LIBRARY_FOLDERS.with_name('libraryfolders.vdf.before-%s' % TOOL_ID))
            LIBRARY_FOLDERS.write_text(folders[:close] + '\t\t\t"%s"\t\t"%s"\n' % (args.appid, size) + folders[close:])
            log('libraryfolders.vdf: %s added' % args.appid)
    if was_running:
        start_steam()


def cmd_status(_args):
    tool = TOOLS / TOOL_ID
    log('tool: %s' % ('installed at %s' % tool if (tool / 'run').is_file() else 'not installed'))
    for appid, name in sorted(mappings(CONFIG.read_text()).items()):
        if name != TOOL_ID:
            continue
        acf = steam_manifest(appid)
        game = game_folder(appid) if acf else None
        state = 'not installed' if not game else (
            'native engine installed in %s' % game if (game / SCRIPT).is_file() else 'no native engine in %s' % game)
        log('app %s: %s' % (appid, state))
    log('NotProton: %s' % ('found' if NOTPROTON.is_dir() else 'not found (Steam ignores the tool without it)'))


def cmd_uninstall(args):
    text = CONFIG.read_text()
    if mappings(text).get(args.appid) == TOOL_ID:
        was_running = quit_steam()
        text = set_mapping(CONFIG.read_text(), args.appid, False)
        CONFIG.write_text(text)
        if was_running:
            start_steam()
    if steam_manifest(args.appid):
        game = game_folder(args.appid)
        listed = game / NATIVE_LIST
        for rel in (listed.read_text().split('\n') if listed.is_file() else []):
            if rel and (game / rel).is_file():
                (game / rel).unlink()
        listed.unlink(missing_ok=True)
    log('app %s: mapping and native files removed' % args.appid)
    if TOOL_ID not in mappings(text).values():
        shutil.rmtree(TOOLS / TOOL_ID, ignore_errors=True)
        log('tool removed')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    p = sub.add_parser('install')
    p.add_argument('appid')
    p.add_argument('--build', type=Path, required=True)
    p.add_argument('--bridge', type=Path, required=True)
    p.add_argument('--game', type=Path)
    p.set_defaults(run=cmd_install)
    p = sub.add_parser('map')
    p.add_argument('appid')
    p.add_argument('--game', type=Path)
    p.add_argument('--manifest', type=Path)
    p.set_defaults(run=cmd_map)
    p = sub.add_parser('uninstall')
    p.add_argument('appid')
    p.set_defaults(run=cmd_uninstall)
    sub.add_parser('status').set_defaults(run=cmd_status)
    args = parser.parse_args()
    if not getattr(args, 'appid', '0').isdigit():
        parser.error('APPID is a Steam app id')
    args.run(args)


if __name__ == '__main__':
    main()
