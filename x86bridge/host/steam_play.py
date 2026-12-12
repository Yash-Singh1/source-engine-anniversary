#!/usr/bin/env python3
"""Entropy : Zero 2 on the native macOS engine as a Steam Play tool, for Steam with NotProton.

usage: steam_play.py install --build <waf install --destdir> --bridge <x86bridge build> [--game DIR]
       steam_play.py map [--manifest <appmanifest_1583720.acf>]
       steam_play.py status
       steam_play.py uninstall

install    put the native engine (hl2_osx, bin/*.dylib, the x86bridge libraries) and ez2_mac.sh into the game's
           Steam install folder, and write the tool to Steam's compatibilitytools.d
map        quit Steam (never while a game it started runs), make the tool Entropy : Zero 2's compatibility tool
           (CompatToolMapping in config/config.vdf), record the install folder as installed from --manifest when
           Steam has no manifest for it, and start Steam again in the background
status     the tool, the mapping, the install folder and NotProton
uninstall  remove the mapping, the tool and the native files (the game's own files stay)

Entropy : Zero 2 (app 1583720) ships only Windows and Linux builds. NotProton switches on Steam for Mac's
compatibility-tool support; with this tool chosen, Play on the game's own Steam entry runs
`run <verb> <install>/hl2.exe -game EntropyZero2` (or a DLC's -game), and the tool starts ez2_mac.sh with those
arguments. The native launcher sees the mod's Windows client.dll and runs it through x86bridge. Redistributable
installers Steam runs through the tool exit 0 at once. Playtime, Cloud and the overlay go through the real entry.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

APPID = '1583720'
NAME = 'Entropy : Zero 2'
INSTALLDIR = 'EntropyZero2'
TOOL_ID = 'entropyzero2_native'
DISPLAY = 'Entropy : Zero 2 (native macOS)'
SCRIPT = 'ez2_mac.sh'
NATIVE_LIST = '.native_files'
STEAM = Path.home() / 'Library/Application Support/Steam'
STEAM_APP = Path('/Applications/Steam.app')
TOOLS = STEAM / 'compatibilitytools.d'
CONFIG = STEAM / 'config/config.vdf'
LIBRARY_FOLDERS = STEAM / 'steamapps/libraryfolders.vdf'
LIBRARY = Path('/Volumes/Expansion/SteamLibrary')
NOTPROTON = Path.home() / 'Library/Application Support/notproton'

DECLARATION = '''"compatibilitytools"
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
''' % (TOOL_ID, DISPLAY)

MANIFEST = '''"manifest"
{
  "version" "2"
  "commandline" "/run %verb%"
}
'''

# Steam starts the tool through /bin/sh, which loses DYLD_*: ez2_mac.sh puts the overlay back from
# STEAM_DYLD_INSERT_LIBRARIES, as hl2.sh does.
RUN = r'''#!/bin/sh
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

# Redistributable installers and helpers are not the game.
case $(basename "$exe" | tr '[:upper:]' '[:lower:]') in
  hl2.exe) ;;
  *) echo "  not the game, skipped" >> "$log"; exit 0 ;;
esac
if [ "${SteamAppId-%(appid)s}" != %(appid)s ]; then
  echo "  app $SteamAppId is not %(name)s" >> "$log"
  exit 1
fi

game=${STEAM_COMPAT_INSTALL_PATH:-$(dirname "$exe")}
if [ ! -x "$game/%(script)s" ]; then
  echo "  $game/%(script)s missing: run steam_play.py install" >> "$log"
  exit 1
fi
echo "  %(script)s $*" >> "$log"
cd "$game" || exit 1
exec "$game/%(script)s" "$@"
''' % {'id': TOOL_ID, 'display': DISPLAY, 'appid': APPID, 'name': NAME, 'script': SCRIPT}

LAUNCH = r'''#!/bin/sh
# %(name)s on the native macOS engine; the mod's Windows game libraries run through x86bridge.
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
log="$HOME/Library/Logs/%(id)s-game.log"
echo "$(date '+%%F %%T') hl2_osx $*" > "$log"
exec "$root/hl2_osx" "$@" >> "$log" 2>&1
''' % {'name': NAME, 'id': TOOL_ID, 'game': INSTALLDIR}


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


def mapping_entry(pad):
    return ('%s"%s"\n%s{\n%s\t"name"\t\t"%s"\n%s\t"config"\t\t""\n%s\t"priority"\t\t"250"\n%s}\n'
            % (pad, APPID, pad, pad, TOOL_ID, pad, pad, pad))


def set_mapping(text, on):
    start, end = steam_block(text)
    mapping = key_block(text, 'CompatToolMapping', start, end)
    if mapping is None:
        if not on:
            return text
        pad = '\t' * 4
        block = '%s"CompatToolMapping"\n%s{\n%s%s}\n' % (pad, pad, mapping_entry(pad + '\t'), pad)
        return text[:start + 1] + block + text[start + 1:]
    m_start, m_end = mapping[0] + 1, mapping[1] - 1
    app = key_block(text, APPID, m_start, m_end)
    if app is not None:
        line = text.rfind('\n', 0, text.rfind('"%s"' % APPID, m_start, app[0])) + 1
        tail = app[1] + 1 if text[app[1]:app[1] + 1] == '\n' else app[1]
        text = text[:line] + text[tail:]
        m_end -= tail - line
    if on:
        close = text.rfind('\n', 0, m_end) + 1
        text = text[:close] + mapping_entry('\t' * 5) + text[close:]
    return text


def mapped(text):
    start, end = steam_block(text)
    mapping = key_block(text, 'CompatToolMapping', start, end)
    app = mapping and key_block(text, APPID, mapping[0] + 1, mapping[1] - 1)
    if not app:
        return None
    m = re.search(r'"name"\s*"([^"]*)"', text[app[0]:app[1]])
    return m and m.group(1)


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


# ---- the install folder -------------------------------------------------------------------------------------------

def game_folder(override=None):
    if override:
        return Path(override)
    for line in LIBRARY_FOLDERS.read_text(errors='replace').splitlines():
        m = re.search(r'"path"\s*"([^"]*)"', line)
        if m and (Path(m.group(1)) / 'steamapps' / ('appmanifest_%s.acf' % APPID)).is_file():
            return Path(m.group(1)) / 'steamapps/common' / INSTALLDIR
    return LIBRARY / 'steamapps/common' / INSTALLDIR


def cmd_install(args):
    game = game_folder(args.game)
    if not (game / 'hl2.exe').is_file():
        sys.exit('%s has no hl2.exe: install %s first' % (game, NAME))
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
    previous = game / NATIVE_LIST
    for rel in (previous.read_text().split('\n') if previous.is_file() else []):
        if rel and (game / rel).is_file() and not any(rel == str(r) for _, r in files):
            (game / rel).unlink()
    installed = []
    for source, rel in files:
        target = game / rel
        if target.is_symlink() or target.exists():
            target.unlink()
        shutil.copy2(source, target)
        installed.append(str(rel))
    (game / SCRIPT).write_text(LAUNCH)
    (game / SCRIPT).chmod(0o755)
    installed.append(SCRIPT)
    previous.write_text('\n'.join(installed) + '\n')
    log('native engine installed in %s (%d files)' % (game, len(installed)))

    tool = TOOLS / TOOL_ID
    tool.mkdir(parents=True, exist_ok=True)
    (tool / 'compatibilitytool.vdf').write_text(DECLARATION)
    (tool / 'toolmanifest.vdf').write_text(MANIFEST)
    (tool / 'run').write_text(RUN)
    (tool / 'run').chmod(0o755)
    log('tool written: %s (Steam lists it after its next start)' % tool)


def appmanifest(game, source):
    """Steam's manifest for a folder that already holds the public depots: the one the game was installed with."""
    acf = game.parent.parent / ('appmanifest_%s.acf' % APPID)
    if acf.exists():
        return None
    if not source or not source.is_file():
        sys.exit('Steam has no manifest for %s: pass --manifest <appmanifest_%s.acf> or install the game from Steam'
                 % (game, APPID))
    text = source.read_text()
    if not re.search(r'"StateFlags"\s*"4"', text):
        sys.exit('%s is not a finished install' % source)
    return acf, text


def cmd_map(args):
    if not (TOOLS / TOOL_ID / 'run').is_file():
        sys.exit('run install first')
    game = game_folder()
    acf = appmanifest(game, args.manifest)
    was_running = quit_steam()
    shutil.copy2(CONFIG, CONFIG.with_name('config.vdf.before-%s' % TOOL_ID))
    text = CONFIG.read_text()
    new = set_mapping(text, True)
    if new != text:
        CONFIG.write_text(new)
    log('%s compatibility tool: %s' % (NAME, mapped(new) or 'none'))
    if acf:
        path, text = acf
        path.write_text(text)
        log('wrote %s' % path)
        folders = LIBRARY_FOLDERS.read_text()
        apps = library_apps_block(folders, game.parent.parent.parent)
        if apps and not re.search(r'"%s"\s*"' % APPID, folders[apps[0]:apps[1]]):
            size = re.search(r'"SizeOnDisk"\s*"(\d+)"', text).group(1)
            close = folders.rfind('\n', 0, apps[1] - 1) + 1
            shutil.copy2(LIBRARY_FOLDERS, LIBRARY_FOLDERS.with_name('libraryfolders.vdf.before-%s' % TOOL_ID))
            LIBRARY_FOLDERS.write_text(folders[:close] + '\t\t\t"%s"\t\t"%s"\n' % (APPID, size) + folders[close:])
            log('libraryfolders.vdf: %s added' % APPID)
    if was_running:
        start_steam()


def cmd_status(_args):
    tool = TOOLS / TOOL_ID
    game = game_folder()
    log('tool: %s' % ('installed at %s' % tool if (tool / 'run').is_file() else 'not installed'))
    log('%s mapped to: %s' % (NAME, mapped(CONFIG.read_text()) or 'nothing'))
    log('install folder: %s (%s)' % (game, 'native engine installed' if (game / SCRIPT).is_file() else 'no native engine'))
    log('NotProton: %s' % ('found' if NOTPROTON.is_dir() else 'not found (Steam ignores the tool without it)'))


def cmd_uninstall(_args):
    if mapped(CONFIG.read_text()) == TOOL_ID:
        was_running = quit_steam()
        CONFIG.write_text(set_mapping(CONFIG.read_text(), False))
        if was_running:
            start_steam()
    shutil.rmtree(TOOLS / TOOL_ID, ignore_errors=True)
    game = game_folder()
    listed = game / NATIVE_LIST
    for rel in (listed.read_text().split('\n') if listed.is_file() else []):
        if rel and (game / rel).is_file():
            (game / rel).unlink()
    listed.unlink(missing_ok=True)
    log('tool and native files removed')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    p = sub.add_parser('install')
    p.add_argument('--build', type=Path, required=True)
    p.add_argument('--bridge', type=Path, required=True)
    p.add_argument('--game', type=Path)
    p.set_defaults(run=cmd_install)
    p = sub.add_parser('map')
    p.add_argument('--manifest', type=Path)
    p.set_defaults(run=cmd_map)
    for name, run in (('status', cmd_status), ('uninstall', cmd_uninstall)):
        sub.add_parser(name).set_defaults(run=run)
    args = parser.parse_args()
    args.run(args)


if __name__ == '__main__':
    main()
