#!/usr/bin/env bash
# Deploy GlowLang WASM playground
set -euo pipefail
cd "$(dirname "$0")/.."

echo "Building WASM target..."
make wasm

echo "Copying artifacts to build/wasm_demo/..."
mkdir -p build/wasm_demo
cp bin/glowlang.js build/wasm_demo/
cp bin/glowlang.wasm build/wasm_demo/

echo "WASM runtime artifacts ready in build/wasm_demo/"
echo "For the full interactive GlowLang Playground Studio, run:"
echo "  ./bin/glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/websites/playground/playground.glow"
