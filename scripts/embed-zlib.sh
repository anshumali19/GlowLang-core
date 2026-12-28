#!/bin/sh
# Keep build --c usable without the zlib development package.
set -eu
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
(cd "$dir" && "$1" x "$3")
"$1" rcs "$2" "$dir"/*.o
