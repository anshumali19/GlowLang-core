# Apps, Softwares, Websites & WebApps Made in GlowLang

Verified applications, developer tools, web apps, and system programs built in
GlowLang. Every project in this directory runs on GlowLang 1.15.0.

## Directory Layout

### `websites/`
- **[`websites/playground/`](websites/playground/README.md) — GlowLang Playground Studio:**
  Interactive browser IDE, live syntax checker, in-process formatter, VM
  register bytecode disassembler, function/line profiler, and SQLite snippet
  permalink store, served directly from GlowLang (`playground.glow`).
  ```bash
  glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/websites/playground/playground.glow
  ```

### `webapps/`
- **[`webapps/glowcrm/`](webapps/glowcrm/README.md) — GlowCRM:**
  Full SQLite + REST API + single-page CRM (companies, contacts, deal pipeline,
  notes, CSV export, and 136 automated store + API checks).
  ```bash
  cd APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/webapps/glowcrm
  glowlang run server.glow 8090 crm.db --seed
  ```
- **[`webapps/inventory-system/`](webapps/inventory-system/README.md) — Inventory Management System:**
  Browser dashboard + JSON API backed by SQLite (`server.glow`), interactive
  terminal menu (`inventory.glow`), and scripted run (`demo.glow`).
- **`webapps/churn-predictor/` — Customer Churn Predictor:**
  Neural-network churn prediction API + SQLite prediction log (`churn_api.glow`)
  and web dashboard (`public/index.html`).
- **`webapps/api-and-dashboards/` — Web APIs & Dashboards:**
  `crud_app.glow`, `dashboard.glow`, `web_crud_api.glow`, `web_api.glow`,
  `web_server.glow`, `rest_api.glow`, `glowguard_demo.glow`, and
  `enterprise_sovereign_pipeline.glow`.

### `apps/`
- **[`apps/glowbot/`](apps/glowbot/README.md) — GlowBot:**
  Command-line Gmail sender with OAuth 2.0 PKCE sign-in and optional AI draft generation.
- **`apps/cli-task-manager/cli_app.glow`:** Command-line task manager built on `lib/cli.glow`.
- **`apps/gui-and-reactive/`:** `gui_demo.glow` and `reactive_ui.glow`.

### `softwares/`
- **[`softwares/tools/`](softwares/tools/README.md) — Single-File CLI Utilities:**
  `apicheck.glow`, `backup.glow`, `csvclean.glow`, `logsum.glow` and
  `renamer.glow` (each shippable as one binary with `glowlang package`).
- **`softwares/mini-compiler/` — Mini Compiler in GlowLang:**
  Lexer, parser, AST analyzer and evaluator (`compiler.glow`,
  `compilertest.glow`).
- **`softwares/systems-and-ml/` — Concurrency, Databases, Tensors & Language Tour:**
  `hello.glow`, `tour.glow`, `async_job_queue.glow`, `job_queue.glow`,
  `realtime_system.glow`, `orm_advanced.glow`, `database_crud.glow`,
  `tensor_demo.glow`, `transformer_demo.glow`, `csv_ai_training.glow`, and more.
