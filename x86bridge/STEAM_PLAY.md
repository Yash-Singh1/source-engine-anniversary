# Windows-only Source mods from Steam (NotProton)

Most Source mods ship only Windows game code (`bin/client.dll`, `bin/server.dll`). This engine runs that
code through x86bridge, and the **Source engine (native macOS)** Steam Play tool lets Steam for Mac start those
mods with Play, like on Windows.

## Once

1. Install [NotProton](https://github.com/NotProtonNot/NotProton), which switches on Steam Play in Steam for Mac:
   `brew install --cask notprotonnot/notproton/notproton`
2. Build the engine and the bridge, and make the tool from them. Run this in the repository:
   ```sh
   brew install pkg-config sdl2 freetype fontconfig jpeg-turbo libpng cmake ninja llvm lld mingw-w64 bison
   python3 ./waf configure -T release --prefix='' --build-games=hl2_complete
   python3 ./waf build
   python3 ./waf install --destdir=install
   cmake -S x86bridge -B x86bridge/build -G Ninja -DCMAKE_BUILD_TYPE=Release
   cmake --build x86bridge/build
   python3 x86bridge/host/steam_play.py install --build install --bridge x86bridge/build
   ```
   `waf install` puts the finished engine in the `install` folder; the last command copies it and the bridge
   into Steam's `compatibilitytools.d`. The bridge's first build downloads and compiles Wine, which takes a while.
3. Restart Steam. The tool is listed as **Source engine (native macOS)**.
4. Most mods run on **Source SDK Base 2013 Singleplayer**, a free app under **Library > Tools**. Open its
   **Properties > Compatibility**, tick **Force the use of a specific Steam Play compatibility tool** and choose
   **Source engine (native macOS)**. Steam downloads the Windows release.

## Each mod

1. Unpack the mod into `~/Library/Application Support/Steam/steamapps/sourcemods/`, so that its `gameinfo.txt`
   is at `sourcemods/<mod>/gameinfo.txt`.
2. Restart Steam. The mod appears in the library. Press Play.

Mods whose `gameinfo.txt` has `SteamAppId 220` start through Half-Life 2 instead. They need Half-Life 2 itself
to run this engine (see the README).

Standalone Source games on Steam that only have a Windows release (such as Entropy : Zero 2) work the same way:
choose the tool in the game's own **Properties > Compatibility**.

## Good to know

- Logs: `~/Library/Logs/source_native.log` (what Steam asked for) and `~/Library/Logs/source_native-<app id>.log`
  (the game's console).
- The mod's Windows side keeps its own Wine prefix in `~/Library/Application Support/x86bridge/wine`.
- Remove the tool with `python3 x86bridge/host/steam_play.py uninstall`.
