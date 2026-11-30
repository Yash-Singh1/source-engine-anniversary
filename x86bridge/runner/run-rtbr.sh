#!/bin/bash
# Unattended RTBR run in the staged game root (see stage.py): the window stays
# invisible and inactive, no sound, no input. Extra arguments go to the engine.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
stage="${RTBR_STAGE:-/Volumes/Storage/sco/mods/rtbr-stage}"
mod="${RTBR_ROOT:-/Volumes/Storage/sco/mods/rtbr/RaisingTheBarRedux_Release}"
steam="${HL2_ROOT:-/Volumes/Expansion/SteamLibrary/steamapps/common/Half-Life 2}"
nofocus="${NOFOCUS_DYLIB:-/Volumes/Expansion/mac-ports/blackmesa-work/playtest/nofocus/libnofocus.dylib}"
runner="${X86B_RUNNER:-$here/../build/x86bridge-run}"
[[ -f "$nofocus" ]] || { echo "missing $nofocus: refusing to open a window" >&2; exit 1; }
cd "$stage/root"
# X86B_RUNNER_OPTS adds runner options, such as --profile <file>.
read -r -a extra <<< "${X86B_RUNNER_OPTS:-}"
# RTBR_SOUND=1 keeps the engine's audio running, still on the silent driver.
sound=(-nosound)
[[ "${RTBR_SOUND:-0}" == 1 ]] && sound=()
exec env DYLD_INSERT_LIBRARIES="$nofocus" SDL_AUDIODRIVER=dummy SDL_AUDIO_DRIVER=dummy \
    "$runner" --background --require-image "${nofocus##*/}" ${extra[@]+"${extra[@]}"} \
    --deny-write "$mod" --deny-write "$steam" \
    --timeout "${RTBR_TIMEOUT:-600}" "$stage/root" -game rtbr \
    -windowed -w "${RTBR_WIDTH:-1280}" -h "${RTBR_HEIGHT:-720}" -novid -nojoy ${sound[@]+"${sound[@]}"} -condebug "$@"
