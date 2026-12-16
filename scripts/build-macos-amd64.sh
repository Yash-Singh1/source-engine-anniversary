#!/bin/sh
set -e

git submodule update --init

# Install only what the runner lacks and upgrade nothing it has: Homebrew no longer bottles Intel
# macOS, so an upgraded dependency (cmake, pkgconf, ...) compiles from source there.
export HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_INSTALL_UPGRADE=1 HOMEBREW_NO_INSTALLED_DEPENDENTS_CHECK=1
packages="pkg-config sdl2 freetype fontconfig jpeg-turbo libpng"
missing=$({
	brew deps --missing --union --topological $packages
	for p in $packages; do
		brew list --formula --versions "$p" >/dev/null || echo "$p"
	done
} | awk 'NF && !seen[$0]++')
if [ -n "$missing" ]; then
	brew install --ignore-dependencies $missing
fi

python3 ./waf configure -T release --prefix='' --build-games=hl2_complete --disable-warns "$@"
python3 ./waf build
