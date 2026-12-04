# GlowLang Browser Playground

Run the interactive GlowLang playground locally from the repository root:

```bash
glowlang run examples/playground/server.glow
```

Then open `http://localhost:8090` in your browser.

- **Run (`Ctrl+Enter`):** Executes the editor buffer in an isolated, time-limited `glowlang` child process (`--timeout 5` seconds by default) and streams back `stdout`, `stderr`, exit status and runtime in milliseconds.
- **Format (`Shift+Alt+F`):** Re-indents the buffer with `glowlang fmt`.
- **Options:** `--port <number>` (default `8090`) and `--timeout <seconds>` (default `5`).
- **Safety:** `/api/run` and `/api/fmt` accept only `localhost` / `127.0.0.1` `Host` headers and cap request bodies at 64 KB. Do not expose this development server directly to untrusted networks.
