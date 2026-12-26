# Source Engine - HL2 Anniversary Edition

This branch is a decomp of HL2 Anniversary Edition built off the TF2 2018 Source Engine leak and `nillerusr`'s build system ported to MacOS. If you're looking for the decomp of Half-Life 2's 20th Anniversary Update Source Engine, see the [`bytematch`](https://github.com/Yash-Singh1/source-engine-anniversary/tree/bytematch) branch.

## Building & Installing

Clone the repository with its submodules and run every command below from inside it:

```sh
git clone --recursive https://github.com/Yash-Singh1/source-engine-anniversary.git
cd source-engine-anniversary
```

If you already cloned without `--recursive`, run `git submodule update --init --recursive` inside the repository.

Install the dependencies with [Homebrew](https://brew.sh):

```sh
brew install pkg-config python3 sdl2 freetype fontconfig jpeg-turbo libpng
```

or with [MacPorts](https://www.macports.org) (make sure `/opt/local/bin` is on your `PATH` when running `waf configure`):

```sh
sudo port install pkgconfig libsdl2 freetype fontconfig libjpeg-turbo libpng
```

Then build and install:

```sh
python3 ./waf configure -T release --prefix='' --build-games=hl2_complete
python3 ./waf build
python3 ./waf install --destdir="$HOME/Library/Application Support/Steam/steamapps/common/Half-Life 2" # replace destdir with whereever your steam installation directory for HL2 is stored if you want to install it there
```

## Launching

Press **Play** in Steam, or run from the game directory:

```sh
./hl2_launcher -game hl2_complete
```

## Half-Life: Source

Install Half-Life: Source in Steam. It shares the `Half-Life 2` folder with HL2 and keeps its own game libraries in `hl1/bin`.

After cloning the repository and installing the [dependencies](#building--installing), run these commands from the repository. Adjust `--destdir` if your Steam library is elsewhere.

```sh
python3 ./waf configure -T release --prefix='' --build-games=hl1
python3 ./waf build
python3 ./waf install --destdir="$HOME/Library/Application Support/Steam/steamapps/common/Half-Life 2"
```

Press **Play** on Half-Life: Source in Steam or run this from the `Half-Life 2` folder.

```sh
./hl2_launcher -game hl1
```

## Portal

Install Portal in Steam. After cloning the repository and installing the [dependencies](#building--installing), run these commands from the repository. Adjust `--destdir` if your Steam library is elsewhere.

```sh
python3 ./waf configure -T release --prefix='' --build-games=portal
python3 ./waf build
python3 ./waf install --destdir="$HOME/Library/Application Support/Steam/steamapps/common/Portal"
```

Press **Play** on Portal in Steam or run this from the `Portal` folder.

```sh
./hl2_launcher -game portal
```

## Renderer

The game renders with Metal on macOS 11 or later and falls back to OpenGL if Metal cannot start. To choose the renderer yourself, change **Renderer** in the video options and restart the game, or add `-metal` or `-opengl` to the launch options.

On 64-bit macOS, frames longer than 50 ms are logged to the console and to `~/Library/Caches/tometal/hitches.log`. The previous 128 KiB log is kept as `hitches.log.1`. Use `host_hitch_ms` for the main thread and `mtl_hitch_ms` for Metal. Set either to `0` to disable its reports. Times for file reads and waits are included in the work that triggered them. The present thread can wait for a drawable while the game continues rendering.

## Windows-only mods

Mods that ship only Windows game code run through x86bridge. To start them from Steam, see
[x86bridge/STEAM_PLAY.md](x86bridge/STEAM_PLAY.md).
