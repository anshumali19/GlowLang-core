#!/usr/bin/env bash
# Builds static OpenSSL libraries for WebAssembly, for `make wasm`.
# Needs emcc on PATH (source emsdk_env.sh first) and git.
#   scripts/build-wasm-openssl.sh [install-dir]   (default: build/wasm-openssl)
set -euo pipefail

VERSION=openssl-3.5.9
PREFIX=$(mkdir -p "${1:-build/wasm-openssl}" && cd "${1:-build/wasm-openssl}" && pwd)
SRC="$PREFIX/src"

[ -d "$SRC" ] || git clone -q --depth 1 -b "$VERSION" https://github.com/openssl/openssl.git "$SRC"
cd "$SRC"
# No threads, assembly, engines or shared objects: none of them exist in a browser.
# Randomness comes from getentropy(), which Emscripten maps to crypto.getRandomValues.
# Not emconfigure: it sets CROSS_COMPILE to emcc's path, which turns CC=emcc into "ememcc".
./Configure linux-x32 no-asm no-threads no-shared no-dso no-engine no-afalgeng \
    no-tests no-apps no-docs no-ui-console --prefix="$PREFIX" --libdir=lib \
    CC=emcc AR=emar RANLIB=emranlib
make -j"$(nproc)" build_libs
make install_dev
