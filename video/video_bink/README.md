# video_bink (native macOS)

Plays Bink 1 (`.bik`) videos: start-up videos listed in a game's
`media/StartupVids.txt` and video materials (`IVideoMaterial`, used by
`VideoPanel`, `playvideo`, `logic_playmovie` and `vgui_movie_display`).
There is no Bink SDK for arm64 macOS, so `ffmpeg_bink_video.cpp` decodes with
FFmpeg's `bink` demuxer and `binkvideo` / `binkaudio_dct` / `binkaudio_rdft`
decoders. Bink 2 (`KB2` files) is not supported by FFmpeg and does not play.

## Dependency

FFmpeg 5.1 or newer, found with pkg-config: `libavformat`, `libavcodec`,
`libavutil`, `libswscale`, `libswresample`. `waf configure` checks for them;
without them the build goes on and only `video_bink` is left out (the engine
then logs `Can't find module - video_bink` and skips `.bik` videos). Build
directories configured before `video_bink` existed look FFmpeg up when they
build.

```sh
brew install ffmpeg              # or: sudo port install ffmpeg
```

The libraries are linked dynamically by their install names (for Homebrew,
`/opt/homebrew/opt/ffmpeg/lib/...`), so they must be present where the game
runs.

## Licence

FFmpeg's Bink code is LGPL, but the libraries are only LGPL when FFmpeg is
configured without `--enable-gpl`. Homebrew's `ffmpeg` is configured with
`--enable-gpl --enable-version3` (x264, x265 and others), and its libraries
report `GPL version 3 or later` (`avcodec_license()`; the module prints it in
developer mode). That is fine for a local build. Anything you distribute that
links those libraries falls under GPLv3 terms, which conflict with the Source
SDK licence.

To ship `video_bink`, build an LGPL FFmpeg that holds only what Bink needs
(about 2.6 MB of libraries, seconds to build) and point pkg-config at it:

```sh
./configure --prefix="$PWD/../ffmpeg-lgpl" --enable-shared --disable-static \
    --disable-programs --disable-doc --disable-network --disable-autodetect \
    --disable-everything --disable-avdevice --disable-avfilter \
    --enable-demuxer=bink --enable-decoder=bink,binkaudio_dct,binkaudio_rdft \
    --enable-protocol=file --enable-swscale --enable-swresample
make -j && make install
PKG_CONFIG_PATH="$PWD/../ffmpeg-lgpl/lib/pkgconfig" ./waf configure ...
```

`configure` must report `License: LGPL version 2.1 or later`. Ship the five
dylibs next to `libvideo_bink.dylib` (with their install names changed to
`@loader_path/...`), with FFmpeg's licence and a way to get its source, as
the LGPL requires.

## Behaviour

- A worker thread demuxes and decodes ahead (about 8 frames and 0.25 s of
  audio). The main thread shows the newest frame that is due on the playback
  clock, converts it to BGRA straight into the procedural texture's bits with
  libswscale, and uploads only the video rectangle.
- Audio is the first audio track, converted to 16-bit stereo at its own rate
  and played through an AudioQueue at the `volume` ConVar's level. The clock
  starts with the queue. Samples are placed on the clock's timeline by their
  timestamps, so a late buffer is padded with silence and the stale samples are
  skipped instead of drifting.
- Full-screen playback is skipped with Esc, Enter or Space (the common video
  input handler) and ends at the last frame or the end of the sound, whichever
  is later. Materials loop (`LOOP_VIDEO`, `SetLooping`) without a gap, pause,
  seek (`SetTime`, `SetFrame`), and honour `NO_AUDIO`,
  `DONT_AUTO_START_VIDEO` and `TEXTURES_ACTUAL_SIZE`. FFmpeg's Bink demuxer
  only seeks to the first frame, so a seek decodes forward from there (about
  250 1080p frames per CPU second) and waits at most 3 s for the target frame.
- `-bink_dump <dir>` writes the back buffer of full-screen playback as PPM
  every `-bink_dump_interval` seconds (default 0.5) of video time and logs the
  frame time, the clock and the host time of each, plus a summary line (frames
  shown and dropped, audio underrun).
