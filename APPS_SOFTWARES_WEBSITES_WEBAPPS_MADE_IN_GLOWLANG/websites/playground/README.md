# GlowLang Playground Studio

Interactive browser IDE and VM inspector written in GlowLang (`playground.glow`,
`studio_ui.glow` and `catalog.glow`), with no external frontend build step,
static asset folder or third-party requests.

## Start

```bash
glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/websites/playground/playground.glow
```

Open `http://localhost:8090`. Options: `--port <port>`, `--timeout <seconds>`,
`--db <sqlite-file>`.

## Features

- **Run (`Ctrl+Enter`):** Executes code in a time-limited child process and
  reports `stdout`, `stderr`, exit status and wall time in milliseconds. A
  runtime error marks its line in the editor and links to it.
- **Guided tour:** Ten short steps through the language, each with a runnable
  program (`playground_tour()` in `catalog.glow`). Start it from the sidebar,
  the console or the command palette (`Ctrl+K`), or open `/?view=tour`.
- **Format (`Alt+Shift+F`):** Formats source in-process using
  `lib/formatter.glow`.
- **Live syntax check:** Highlights syntax error lines directly in the editor
  gutter as you type (`/api/check`).
- **Share:** The Share button copies a link that holds the code
  (`/#code=...`), so nothing is stored on the server. The Share tab can also
  save a program into SQLite under a short `/s/:id` link.
- **Remembers your code:** The last program and the theme are kept in the
  browser's local storage. The theme follows the system setting until you pick
  one.
- **VM Bytecode tab:** Disassembles compiled register bytecode per function and
  `Main` (`/api/bytecode`).
- **Profiler tab:** Runs `glowlang profile` and plots per-function self/total
  time bars alongside line counts (`/api/profile`).
- **Keyboard and small screens:** Buttons, tabs, the tour and error links all
  work from the keyboard; the pane splitter needs a mouse. Tab
  indents in the editor; press Escape and then Tab to move focus out. Below
  860 px the examples open as a drawer from the sidebar button.

## Static build (no server)

The same Studio can run as a static site, where GlowLang runs in the
visitor's browser, compiled to WebAssembly (`docs/wasm_deployment.md`):

```bash
make wasm
glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/websites/playground/build_static.glow
```

This writes `build/playground-static/`, which any static host can serve
(`build_static.glow [out-dir] [wasm-dir]` to change the folders). The page
sends run, check, format, bytecode and profile requests to a Web Worker
(`static/worker.js`) instead of `/api/*`. The worker runs the WebAssembly
build and `static_api.glow`, which uses the server's own parsers
(`parsers.glow`) and formatter.

Differences from the server:

- A run is stopped after 10 seconds by ending the worker, and output printed
  before that is lost.
- No SQLite short links; the `#code=` links work.
- No threads, child processes or network, so the "Concurrent Threads"
  example is left out.
- The first run downloads `glowlang.wasm`, about 5 MB.
- On Vercel, the link at the bottom right shows the newest GlowLang version. It
  is read from `src/version.h` on main through the rewrite in `vercel.json`.
