#!/bin/sh
# Prepares tests/yabridge.test.js on Linux (CI job "yabridge"): Wine and
# yabridge at the pins in tests/yabridge.env (SHA-256 checked), a Wine
# prefix, the test CLAP (tests/test_plugins.c) built for Windows with MinGW
# and put where a Windows installer puts CLAP plugins, then yabridgectl
# makes its Linux side in ~/.clap/yabridge.
#   tests/yabridge-ci.sh <cmake build dir> <work dir>
# Writes OROS_YABRIDGE_PLUGINS, PATH, WINEPREFIX and WINELOADER to
# $GITHUB_ENV when it is set, else prints them.
set -eu
B=$(cd "${1:?build dir}" && pwd)
mkdir -p "${2:?work dir}"
W=$(cd "$2" && pwd)
. "$(dirname "$0")/yabridge.env"

fetch() { # url sha256 file
	curl -fsSL --retry 4 -o "$3" "$1"
	echo "$2  $3" | sha256sum -c -
}
fetch "$WINE_URL" "$WINE_SHA256" "$W/wine.tar.xz"
fetch "$YABRIDGE_URL" "$YABRIDGE_SHA256" "$W/yabridge.tar.gz"
mkdir -p "$W/wine" "$HOME/.local/share"
tar -xJf "$W/wine.tar.xz" -C "$W/wine" --strip-components=1
rm -rf "$HOME/.local/share/yabridge"
tar -xzf "$W/yabridge.tar.gz" -C "$HOME/.local/share"

export PATH="$W/wine/bin:$HOME/.local/share/yabridge:$PATH"
export WINEPREFIX="$W/prefix" WINELOADER="$W/wine/bin/wine" WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml="
wine wineboot -i
wineserver -w

CLAP="$WINEPREFIX/drive_c/Program Files/Common Files/CLAP"
mkdir -p "$CLAP"
x86_64-w64-mingw32-gcc -O2 -shared -static-libgcc -I"$B/_deps/clap-src/include" \
	"$(dirname "$0")/test_plugins.c" -o "$CLAP/oros-test.clap"
yabridgectl add "$CLAP"
yabridgectl sync
ls -l "$HOME/.clap/yabridge"

out=${GITHUB_ENV:-/dev/stdout}
{
	echo "OROS_YABRIDGE_PLUGINS=$HOME/.clap/yabridge"
	echo "PATH=$PATH"
	echo "WINEPREFIX=$WINEPREFIX"
	echo "WINELOADER=$WINELOADER"
	echo "WINEDEBUG=-all"
} >> "$out"
