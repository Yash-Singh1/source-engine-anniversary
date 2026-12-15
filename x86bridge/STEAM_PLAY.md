# Windows-only Source mods from Steam (NotProton)

Most Source mods ship only Windows game code (`bin/client.dll`, `bin/server.dll`). This engine runs that
code through x86bridge, and the **Source engine (native macOS)** Steam Play tool lets Steam for Mac start those
mods with Play, like on Windows.

## Once

1. Install [NotProton](https://github.com/NotProtonNot/NotProton), which switches on Steam Play in Steam for Mac:
   `brew install --cask notprotonnot/notproton/notproton`
2. Install the tool from a build of this repository (the `waf install` folder and the x86bridge build):
   ```sh
   python3 x86bridge/host/steam_play.py install --build <waf install folder> --bridge x86bridge/build
   ```
3. Restart Steam. The tool is listed as **Source engine (native macOS)**.
4. Most mods run on **Source SDK Base 2013 Singleplayer**, a free app under **Library > Tools**. Open its
   **Properties > Compatibility**, tick **Force the use of a specific Steam Play compatibility tool** and choose
   **Source engine (native macOS)**. Steam downloads the Windows release. (`steam_play.py map 243730` does the
   same; it quits and restarts Steam.)

## Each mod

1. Unpack the mod into `~/Library/Application Support/Steam/steamapps/sourcemods/`, so that its `gameinfo.txt`
   is at `sourcemods/<mod>/gameinfo.txt`.
2. Restart Steam. The mod appears in the library. Press Play.

Mods whose `gameinfo.txt` has `SteamAppId 220` start through Half-Life 2 instead. They need Half-Life 2 itself
to run this engine (see the README).

Standalone Source games on Steam that only have a Windows release (such as Entropy : Zero 2) work the same way:
choose the tool in the game's own **Properties > Compatibility**.

## Good to know

- Leave the mod's Steam launch options empty. Steam for Mac cannot start a tool launch that has them
  ("OS Error 260").
- Saves and settings go into the mod's folder, as on Windows.
- A mod's own Steam features (achievements, stats, Workshop) reach Steam through its Windows
  `steam_api.dll` and Proton's lsteamclient, as under Proton. A mod without a `steam_api.dll` runs as on
  Windows without Steam.
- Logs: `~/Library/Logs/source_native.log` (what Steam asked for) and `~/Library/Logs/source_native-<app id>.log`
  (the game's console).
- The mod's Windows side keeps its own Wine prefix in `~/Library/Application Support/x86bridge/wine`.
- Remove the tool with `python3 x86bridge/host/steam_play.py uninstall`.
