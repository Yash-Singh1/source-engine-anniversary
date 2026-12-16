#!/bin/sh
set -e

git submodule update --init

export HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_INSTALL_UPGRADE=1 HOMEBREW_NO_INSTALLED_DEPENDENTS_CHECK=1
if [ "$(uname -m)" = x86_64 ]; then
	# Homebrew no longer bottles Intel macOS: anything it installs compiles from source with its
	# whole dependency tree. Use the runner's libraries and build SDL2 from its release instead.
	sdl=SDL2-2.32.10
	curl -fsSL -o "$RUNNER_TEMP/$sdl.tar.gz" "https://github.com/libsdl-org/SDL/releases/download/release-2.32.10/$sdl.tar.gz"
	echo "5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165  $RUNNER_TEMP/$sdl.tar.gz" | shasum -a 256 -c -
	tar xzf "$RUNNER_TEMP/$sdl.tar.gz" -C "$RUNNER_TEMP"
	cmake -S "$RUNNER_TEMP/$sdl" -B "$RUNNER_TEMP/$sdl/build" -DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_INSTALL_PREFIX="$RUNNER_TEMP/sdl2" -DSDL_TEST=OFF -DSDL_STATIC=OFF
	cmake --build "$RUNNER_TEMP/$sdl/build" -j"$(sysctl -n hw.ncpu)"
	cmake --install "$RUNNER_TEMP/$sdl/build"
	export PKG_CONFIG_PATH="$RUNNER_TEMP/sdl2/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
else
	brew install pkg-config sdl2 freetype fontconfig jpeg-turbo libpng
fi

python3 ./waf configure -T release --prefix='' --build-games=hl2_complete --disable-warns "$@"
python3 ./waf build
