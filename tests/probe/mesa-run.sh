#!/bin/sh
# Run a command against the local Wildcat Mesa development build when it is
# present, otherwise against the installed Debian Wildcat packages.
set -eu

MESA=${MESA:-/root/mesa}
BUILD=${BUILD:-b-wildcat}

if [ -d "$MESA/$BUILD/meson-private" ]; then
	exec env -C "$MESA" meson devenv -C "$BUILD" "$@"
fi

exec "$@"
