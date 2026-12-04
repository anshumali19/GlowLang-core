# GlowLang Playground Studio

Interactive browser IDE and VM inspector written in GlowLang (`playground.glow`,
`studio_ui.glow` and `catalog.glow`), with no external frontend build step or
static asset folder.

## Start

```bash
glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/websites/playground/playground.glow
```

Open `http://localhost:8090`. Options: `--port <port>`, `--timeout <seconds>`,
`--db <sqlite-file>`.

## Features

- **Run (`Ctrl+Enter`):** Executes code in a time-limited child process and
  reports `stdout`, `stderr`, exit status and wall time in milliseconds.
- **Format (`Alt+Shift+F`):** Formats source in-process using
  `lib/formatter.glow`.
- **Live syntax check:** Highlights syntax error lines directly in the editor
  gutter as you type (`/api/check`).
- **VM Bytecode tab:** Disassembles compiled register bytecode per function and
  `Main` (`/api/bytecode`).
- **Profiler tab:** Runs `glowlang profile` and plots per-function self/total
  time bars alongside line counts (`/api/profile`).
- **SQLite Snippets (`/s/:id`):** Saves named programs into SQLite with
  shareable local permalinks.
