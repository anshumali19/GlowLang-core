# GlowLang WASM Deployment Guide

> **Experimental.** CI does not build or test the WebAssembly target, so it
> may not compile or may lack features (the native runtime links OpenSSL and
> SQLite, which must also be compiled for WebAssembly). Use the native
> releases for anything that matters.

## Building the WASM Target

GlowLang compiles to WebAssembly using Emscripten:

```bash
# Install Emscripten
# See: https://emscripten.org/docs/getting_started/downloads.html

# Build WASM
make wasm

# Output files:
# bin/glowlang.js    - JavaScript loader
# bin/glowlang.wasm  - WebAssembly binary
```

## Running the Playground

The GlowLang Playground Studio is written in GlowLang and runs natively on the VM:

```bash
./bin/glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/websites/playground/playground.glow
# Open http://127.0.0.1:8090
```

To stage the experimental WebAssembly runtime artifacts separately:

```bash
bash scripts/deploy_wasm.sh
python3 -m http.server 8080 -d build/wasm_demo
```

## Embedding in Web Apps

```html
<script src="glowlang.js"></script>
<script>
Module.onRuntimeInitialized = function() {
    // Execute GlowLang code
    Module.ccall('glow_main', 'number', ['number', 'number'], [0, 0]);
};
</script>
```

## WASM Limitations

- **No filesystem access**: `fs.read/write` are not available in WASM
- **No threading**: `spawn` is not supported (SharedArrayBuffer required)
- **No native HTTP**: `http.get/post` use browser `fetch()` instead of sockets
- **No SQLite**: ORM operations are not available
- **Memory limit**: Default 256MB heap, configurable via Emscripten flags
- **No JIT**: The JIT compiler is disabled in WASM builds

## Static Hosting of WASM Artifacts

`build/wasm_demo/` holds `glowlang.js` and `glowlang.wasm` when built with Emscripten:

```bash
cp -r build/wasm_demo/ docs/wasm_demo/
git add docs/wasm_demo/ && git commit -m "Stage WASM demo"
git push
```
