# Made in GlowLang

Apps, web apps, websites and tools written in GlowLang.

## Directory Layout

### `websites/`
- **[`websites/playground/`](websites/playground/README.md): GlowLang Playground:**
  a web page to write and run GlowLang, with a syntax checker, formatter,
  bytecode view, profiler and shareable snippets, served by `playground.glow`.
  ```bash
  glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/websites/playground/playground.glow
  ```

### `webapps/`
- **[`webapps/glowcrm/`](webapps/glowcrm/README.md): GlowCRM:**
  companies, contacts, deals, notes and CSV export: a JSON API on SQLite and
  a web page, with 136 checks.
  ```bash
  cd APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/webapps/glowcrm
  glowlang run server.glow 8090 crm.db --seed
  ```
- **[`webapps/inventory-system/`](webapps/inventory-system/README.md): Inventory:**
  a web page and JSON API on SQLite (`server.glow`), a terminal menu
  (`inventory.glow`) and a scripted run (`demo.glow`).
- **`webapps/churn-predictor/`: Churn predictor:**
  a small neural network behind a JSON API that logs its predictions in SQLite
  (`churn_api.glow`), and a web page (`public/index.html`).
- **`webapps/api-and-dashboards/`: small APIs and dashboards:**
  `crud_app.glow`, `dashboard.glow`, `web_crud_api.glow`, `web_api.glow`,
  `web_server.glow`, `rest_api.glow`, `glowguard_demo.glow`, and
  `enterprise_sovereign_pipeline.glow`.

### `apps/`
- **[`apps/glowbot/`](apps/glowbot/README.md): GlowBot:**
  sends email from your Gmail on the command line, after showing it to you.
- **`apps/cli-task-manager/cli_app.glow`:** a command-line task manager built on `lib/cli.glow`.
- **`apps/gui-and-reactive/`:** `gui_demo.glow` and `reactive_ui.glow`.

### `softwares/`
- **[`softwares/tools/`](softwares/tools/README.md): command-line tools:**
  `apicheck.glow`, `backup.glow`, `csvclean.glow`, `logsum.glow` and
  `renamer.glow` (each can be packaged as one file with `glowlang package`).
- **`softwares/mini-compiler/`: a small compiler:**
  lexer, parser and evaluator (`compiler.glow`, `compilertest.glow`).
- **`softwares/systems-and-ml/`: threads, databases, tensors and a tour of the language:**
  `hello.glow`, `tour.glow`, `async_job_queue.glow`, `job_queue.glow`,
  `realtime_system.glow`, `orm_advanced.glow`, `database_crud.glow`,
  `tensor_demo.glow`, `transformer_demo.glow`, `csv_ai_training.glow`, and more.
