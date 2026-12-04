# GlowLang Inventory Management System

- `inventory.glow` – interactive menu app; saves to `inventory.json` next to where you run it
- `server.glow` + `index.html` – web app (browser dashboard + JSON API, SQLite in `inventory.db`)
- `run-web.bat` – double-click on Windows to start the server and open the browser
- `demo.glow` – scripted in-memory demo of the same operations

## Features
Add items (SKU, name, qty, price, reorder level; duplicates rejected), sell and
restock with stock checks, remove items, report with total stock value,
low-stock list, activity log, automatic save/load as JSON.

## Run
Install the toolchain (https://github.com/anshumali19/GlowLang-docs):

    gdu.exe install glowlang      # Windows

Then, from this folder:

    glowlang server.glow          # then open http://localhost:8080
    glowlang inventory.glow       # terminal menu
    glowlang demo.glow

## Tested
Run against a GlowLang build from GlowLang-core (main, Nov 2026) on Linux:
demo output and a scripted menu session (add, sell, oversell refusal, report,
history, save, reload) match hand-calculated results. Not tested on Windows.
Note: f-strings can't contain string literals, so fields use dot access (`{it.name}`).

## Web API
GET /api/items, /api/report, /api/log; POST /api/items, /api/sell, /api/restock, /api/remove (JSON bodies).
The web server was tested on Linux (API via curl, UI in headless Chrome).

## Ideas
CSV export, authentication, search/filter, categories.
