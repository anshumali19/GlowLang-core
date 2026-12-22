# Inventory

- `server.glow` and `index.html`: a web page and JSON API; data in `inventory.db` (SQLite)
- `inventory.glow`: a menu in the terminal; saves to `inventory.json` in the current folder
- `demo.glow`: the same operations as a script, in memory
- `run-web.bat`: on Windows, starts the server and opens the browser

## Features
Add items (SKU, name, qty, price, reorder level; duplicates rejected), sell and
restock with stock checks, remove items, report with total stock value,
low-stock list, activity log, automatic save/load as JSON.

## Run
From this folder, with [GlowLang installed](../../../README.md#-install):

    glowlang run server.glow      # then open http://localhost:8080
    glowlang run inventory.glow
    glowlang run demo.glow

## Web API
GET /api/items, /api/report, /api/log; POST /api/items, /api/sell, /api/restock, /api/remove (JSON bodies).
