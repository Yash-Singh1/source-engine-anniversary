#!/bin/sh
set -e

git submodule update --init

# Use what the runner already has: Homebrew no longer bottles Intel macOS, so an upgrade there
# compiles the whole dependency tree from source.
export HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_INSTALL_UPGRADE=1 HOMEBREW_NO_INSTALLED_DEPENDENTS_CHECK=1
brew install pkg-config sdl2 freetype fontconfig jpeg-turbo libpng

python3 ./waf configure -T release --prefix='' --build-games=hl2_complete --disable-warns "$@"
python3 ./waf build
