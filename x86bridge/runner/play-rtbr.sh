#!/bin/bash
# Play RTBR interactively from the staged game root (see stage.py): normal
# window, focus, input and sound. Saves and config live in the stage, never in
# the mod or Steam folders. Extra arguments go to the engine (e.g. -fullscreen).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
stage="${RTBR_STAGE:-/Volumes/Storage/sco/mods/rtbr-stage}"
mod="${RTBR_ROOT:-/Volumes/Storage/sco/mods/rtbr/RaisingTheBarRedux_Release}"
steam="${HL2_ROOT:-/Volumes/Expansion/SteamLibrary/steamapps/common/Half-Life 2}"
runner="${X86B_RUNNER:-$here/../build/x86bridge-run}"
cd "$stage/root"
exec "$runner" --deny-write "$mod" --deny-write "$steam" \
    "$stage/root" -game rtbr -windowed -w 1920 -h 1080 -novid -condebug "$@"
