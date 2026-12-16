#!/usr/bin/env python3
"""Windows-only Source games on Steam (standalone Source mods such as Entropy : Zero 2) on the native macOS engine,
as one Steam Play tool for Steam with NotProton.

usage: steam_play.py install [--build <waf install --destdir>] [--bridge <x86bridge build>] [--tools DIR]
       steam_play.py map APPID [--game DIR --manifest <appmanifest_APPID.acf>]
       steam_play.py status
       steam_play.py uninstall [APPID]

install    write the tool, with the native engine (hl2_osx, bin/*.dylib, the x86bridge libraries and Wine in
           bin/x86bwine) inside it, to Steam's compatibilitytools.d (or --tools); Steam lists it as "Source engine
           (native macOS)" after its next start. Without --build it runs this repository's `waf install` into a
           temporary folder; --bridge defaults to x86bridge/build
map        quit Steam (never while a game it started runs), make the tool the game's compatibility tool
           (CompatToolMapping in config/config.vdf) and start Steam again in the background; choosing the tool in
           the game's Properties > Compatibility does the same. With --manifest, a folder that already holds the
           game's current depots is recorded as installed from that manifest
status     the tool, the games mapped to it, and NotProton
uninstall  remove the game's mapping, or with no APPID the tool and every mapping to it

NotProton switches on Steam for Mac's compatibility-tool support. With the tool chosen for a game, Steam installs the
game's Windows release and Play runs `run <verb> <install>/<game>.exe <arguments>` (hl2.exe -game <mod>, a DLC's
-game, the player's launch options). The tool never writes into the game's folder: it links the folder's entries
into ~/Library/Caches/source_native/<app id>, adds its own hl2_osx and native libraries to that root's bin, and
starts the engine there with Steam's arguments. The native launcher sees the mod's Windows client.dll and runs it
through x86bridge. Sourcemods that name Source SDK Base 2013 Singleplayer (243730) run the same way once that app
is mapped: Steam starts its hl2.exe with -game <the mod's folder>. An exe with no Source game directory beside it
and no -game (a redistributable installer) exits 0 at once.
Saves and settings land in the game's folder through the links; playtime, Cloud and the overlay go through the
game's own entry.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

TOOL_ID = 'source_native'
REPO = Path(__file__).resolve().parents[2]
DISPLAY = 'Source engine (native macOS)'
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

# Steam starts the tool through /bin/sh, which loses DYLD_*: the overlay comes back from STEAM_DYLD_INSERT_LIBRARIES,
# as hl2.sh does.
RUN = r"""#!/bin/sh
# %(display)s Steam Play tool. Steam runs: run <verb> <Windows exe> [arguments], SteamAppId set.
tool=$(cd "${0%%/*}" && pwd)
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

# The game's exe sits beside its Source game directories. Steam names the game with -game for a
# sourcemods entry or a DLC; otherwise it is the directory beside the exe whose gameinfo.txt has the
# Windows bin/client.dll.
game=$(cd "$(dirname "$exe")" 2>/dev/null && pwd)
case " $* " in
  *" -game "*) ;;
  *)
    mod=
    for dir in "$game"/*/; do
      [ -f "$dir/gameinfo.txt" ] && [ -f "$dir/bin/client.dll" ] || continue
      name=$(basename "$dir")
      [ -z "$mod" ] && mod=$name
      [ "$(echo "$name" | tr '[:upper:]' '[:lower:]')" = "$(basename "$game" | tr '[:upper:]' '[:lower:]')" ] && mod=$name
    done
    if [ -z "$mod" ]; then
      echo "  no Source game beside it, skipped" >> "$log"
      exit 0
    fi
    set -- -game "$mod" "$@" ;;
esac

# The game folder seen through links, with the native engine in its bin.
root="$HOME/Library/Caches/%(id)s/${SteamAppId:-$(basename "$game")}"
mkdir -p "$root/bin" || exit 1
for link in "$root"/* "$root"/bin/*; do
  [ -L "$link" ] && [ ! -e "$link" ] && rm -f "$link"
done
for entry in "$game"/*; do
  name=$(basename "$entry")
  [ "$name" = bin ] && continue
  ln -sfn "$entry" "$root/$name"
done
# The game's Windows GameUI.dll stays out: the mod's DLLs load GameUI by <cwd>/bin path first,
# and x86bridge gives them the native one only when that path misses.
rm -f "$root/bin/GameUI.dll" "$root/bin/gameui.dll"
for entry in "$game"/bin/* "$tool"/bin/*; do
  name=$(basename "$entry")
  case "$name" in [Gg][Aa][Mm][Ee][Uu][Ii].[Dd][Ll][Ll]) continue ;; esac
  [ -e "$entry" ] && ln -sfn "$entry" "$root/bin/$name"
done
ln -sfn "$tool/hl2_osx" "$root/hl2_osx"

if [ -n "$STEAM_DYLD_INSERT_LIBRARIES" ] && [ -z "$DYLD_INSERT_LIBRARIES" ]; then
  export DYLD_INSERT_LIBRARIES="$STEAM_DYLD_INSERT_LIBRARIES"
fi
export DYLD_LIBRARY_PATH="$root/bin${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
# A Windows mod's own Steam calls reach Steam through lsteamclient, which loads steamclient.dylib from here.
if [ ! -f "$STEAM_COMPAT_CLIENT_INSTALL_PATH/steamclient.dylib" ]; then
  export STEAM_COMPAT_CLIENT_INSTALL_PATH="$HOME/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS"
fi
ulimit -n 2048
cd "$root" || exit 1
game_log="$HOME/Library/Logs/%(id)s-${SteamAppId:-$(basename "$game")}.log"
echo "  $root: hl2_osx $*" >> "$log"
echo "$(date '+%%F %%T') hl2_osx $*" > "$game_log"
exec "$root/hl2_osx" "$@" >> "$game_log" 2>&1
""" % {'id': TOOL_ID, 'display': DISPLAY}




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


# Wine and its glue, LGPL, in a directory of their own (x86bridge/wine/CMakeLists.txt makes it).
WINE_DIR = 'x86bwine'
WINE_FILES = ('libx86bwine.dylib', 'x86bhost.exe', 'bin/wineserver', 'lib/wine/aarch64-unix/ntdll.so',
              'lib/wine/i386-windows/kernel32.dll', 'share/wine/nls/locale.nls', 'prefix/system.reg',
              'steamclient.dll', 'lib/wine/i386-windows/lsteamclient.dll', 'lib/wine/aarch64-unix/lsteamclient.so',
              'notices/SOURCE.txt')


def cmd_install(args):
    if args.build:
        write_tool(args.build.resolve(), args.bridge.resolve(), args.tools)
        return
    with tempfile.TemporaryDirectory() as build:
        subprocess.run([sys.executable, 'waf', 'install', '--destdir=' + build], cwd=REPO, check=True,
                       stdout=subprocess.DEVNULL)
        write_tool(Path(build), args.bridge.resolve(), args.tools)


def write_tool(build, bridge, tools):
    files = [(build / 'hl2_osx', Path('hl2_osx'))]
    files += [(lib, Path('bin') / lib.name) for lib in sorted((build / 'bin').glob('*.dylib'))]
    files += [(bridge / name, Path('bin') / name) for name in ('libx86bridge_host.dylib', 'libx86bridge_abi.dylib')]
    files += [(bridge / WINE_DIR / name, None) for name in WINE_FILES]
    for source, _ in files:
        if not source.is_file():
            sys.exit('missing %s' % source)
    files = [(source, rel) for source, rel in files if rel]
    # A test stage's install carries the offline Steam stub in place of the engine's libsteam_api.
    if b'x86b_offline_steam' in (build / 'bin/libsteam_api.dylib').read_bytes():
        sys.exit('%s is the offline test stub: run `waf install` again' % (build / 'bin/libsteam_api.dylib'))
    tool = tools / TOOL_ID
    shutil.rmtree(tool / 'bin', ignore_errors=True)
    (tool / 'bin').mkdir(parents=True)
    for source, rel in files:
        target = tool / rel
        target.unlink(missing_ok=True)
        shutil.copy2(source, target)
    shutil.copytree(bridge / WINE_DIR, tool / 'bin' / WINE_DIR, symlinks=True)
    (tool / 'compatibilitytool.vdf').write_text(DECLARATION)
    (tool / 'toolmanifest.vdf').write_text(MANIFEST)
    (tool / 'run').write_text(RUN)
    (tool / 'run').chmod(0o755)
    size = sum(f.stat().st_size for f in tool.rglob('*') if f.is_file() and not f.is_symlink())
    wine = sum(f.stat().st_size for f in (tool / 'bin' / WINE_DIR).rglob('*') if f.is_file() and not f.is_symlink())
    log('tool written with the native engine: %s, %.0f MB (Wine %.0f MB); Steam lists it after its next start'
        % (tool, size / 1e6, wine / 1e6))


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
    if not (TOOLS / TOOL_ID / 'hl2_osx').is_file():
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
    log('tool: %s' % ('installed at %s' % tool if (tool / 'hl2_osx').is_file() else 'not installed'))
    for appid, name in sorted(mappings(CONFIG.read_text()).items()):
        if name == TOOL_ID:
            acf = steam_manifest(appid)
            log('app %s: %s' % (appid, game_folder(appid) if acf else 'not installed'))
    log('NotProton: %s' % ('found' if NOTPROTON.is_dir() else 'not found (Steam ignores the tool without it)'))


def cmd_uninstall(args):
    text = CONFIG.read_text()
    apps = [args.appid] if args.appid else [a for a, name in mappings(text).items() if name == TOOL_ID]
    apps = [a for a in apps if mappings(text).get(a) == TOOL_ID]
    if apps:
        was_running = quit_steam()
        text = CONFIG.read_text()
        for appid in apps:
            text = set_mapping(text, appid, False)
        CONFIG.write_text(text)
        if was_running:
            start_steam()
        log('mapping removed: %s' % ', '.join(apps))
    if not args.appid:
        shutil.rmtree(TOOLS / TOOL_ID, ignore_errors=True)
        shutil.rmtree(Path.home() / 'Library/Caches' / TOOL_ID, ignore_errors=True)
        log('tool removed')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    p = sub.add_parser('install')
    p.add_argument('--build', type=Path, help='a waf install --destdir (default: run waf install)')
    p.add_argument('--bridge', type=Path, default=REPO / 'x86bridge/build')
    p.add_argument('--tools', type=Path, default=TOOLS)
    p.set_defaults(run=cmd_install)
    p = sub.add_parser('map')
    p.add_argument('appid')
    p.add_argument('--game', type=Path)
    p.add_argument('--manifest', type=Path)
    p.set_defaults(run=cmd_map)
    p = sub.add_parser('uninstall')
    p.add_argument('appid', nargs='?')
    p.set_defaults(run=cmd_uninstall)
    sub.add_parser('status').set_defaults(run=cmd_status)
    args = parser.parse_args()
    if not (getattr(args, 'appid', None) or '0').isdigit():
        parser.error('APPID is a Steam app id')
    args.run(args)


if __name__ == '__main__':
    main()
