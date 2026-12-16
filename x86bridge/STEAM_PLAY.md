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

Then follow the section for your kind of mod.

## Standalone games on Steam

For mods released as their own Steam game with only a Windows version, such as Entropy : Zero 2:

1. Open the game's **Properties > Compatibility** in Steam, tick **Force the use of a specific Steam Play
   compatibility tool** and choose **Source engine (native macOS)**. Steam downloads the Windows release.
2. Press Play.

## Sourcemods

For mods you download and unpack yourself, such as most mods from ModDB:

1. Once: open **Source SDK Base 2013 Singleplayer** (a free app under **Library > Tools**), set its
   **Properties > Compatibility** to **Source engine (native macOS)** as above, and let Steam install it.
2. Unpack the mod into `~/Library/Application Support/Steam/steamapps/sourcemods/`, so that its `gameinfo.txt`
   is at `sourcemods/<mod>/gameinfo.txt`.
3. Restart Steam. The mod appears in the library. Press Play.

A mod whose `gameinfo.txt` has `SteamAppId 220` starts through Half-Life 2 instead, so it needs Half-Life 2
installed with this engine (see the README).

## Good to know

- Logs: `~/Library/Logs/source_native.log` (what Steam asked for) and `~/Library/Logs/source_native-<app id>.log`
  (the game's console).
- The mod's Windows side keeps its own Wine prefix in `~/Library/Application Support/x86bridge/wine`.
- Remove the tool with `python3 x86bridge/host/steam_play.py uninstall`.
