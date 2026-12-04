# GlowCRM

A small CRM written in GlowLang: companies, contacts, deals with a pipeline,
and notes, stored in SQLite, with a JSON API and a web page.

## Run it

```
cd testingGlow\crm
glowlang run server.glow                      # http://localhost:8090, data in crm.db
glowlang run server.glow 8090 crm.db --seed   # first run: add sample data
glowlang run server.glow 9000 other.db        # another port / database file
```

Open http://localhost:8090. Stop the server with Ctrl+C.

## Test it

```
glowlang run tests/test_store.glow   # the data layer, in memory (76 checks)
glowlang run tests/test_api.glow     # starts a server on port 18431 and calls every route (60 checks)
```

Both exit with code 1 if a check fails.

## Files

| File | What it does |
|---|---|
| `server.glow` | Reads the port, database file and `--seed`, then serves |
| `lib/store.glow` | Tables, validation, search, dashboard numbers, CSV export |
| `lib/http_server.glow` | Reads whole HTTP requests, routes `/api/x/:id` patterns, writes responses |
| `lib/api.glow` | The routes |
| `lib/seed.glow` | Sample data |
| `public/index.html` | The web page (no build step, no external files) |

## API

All bodies are JSON. Errors come back as `{"error": "..."}` with 400 (bad
data), 404 (no such record or route), 405 (wrong method) or 409 (duplicate
company name).

| Method | Path | Notes |
|---|---|---|
| GET | `/api/stats` | Counts, pipeline by stage, open and won value, win rate, deals closing within 30 days, recent notes |
| GET | `/api/companies` | `?q=` `&limit=` `&offset=` |
| GET | `/api/contacts` | `?q=` (name, email or company) `&status=` `&company_id=` |
| GET | `/api/deals` | `?q=` `&stage=` `&contact_id=` `&company_id=` |
| GET | `/api/notes` | `?contact_id=` `&deal_id=` `&company_id=` |
| POST | `/api/<kind>` | Create; returns 201 and the record |
| GET | `/api/<kind>/:id` | Companies, contacts and deals include their related records and notes |
| PUT | `/api/<kind>/:id` | Changes only the fields sent; `null` clears a field |
| DELETE | `/api/<kind>/:id` | |
| GET | `/api/export/contacts.csv` | All contacts as CSV |

Rules: contact `status` is lead, prospect, customer or inactive; deal
`stage` is new, qualified, proposal, negotiation, won or lost; `value` is a
number of 0 or more; `close_date` is `YYYY-MM-DD`; a note must belong to a
contact, deal or company. Changing a deal's stage adds a note recording it.
Deleting a company or contact keeps its deals and contacts (the link is
cleared) but deletes its notes.

Every value reaches SQLite as a bound parameter, so names such as
`O'Brien` are stored as typed and cannot change the SQL.

## GlowLang behaviours this ran into

Worked around here, so the CRM runs on GlowLang 1.6.0. The first two are
fixed in GlowLang-core PR #83 (not yet released); the workarounds keep
working after the fix.

- `http.read` returns at most about 4 KB per call, so the server reads in a
  loop until it has the headers and `Content-Length` bytes of body.
- `d.has(key)` is false when the key is present with the value `none`
  (JSON `null`), although `d.keys()` lists it. `has_key` in `lib/store.glow`
  checks `keys()` instead.
- The else-if keyword is `eif`; `elif` is a syntax error (PR #83 makes the
  error message say so).
- `http.request` always returns the body as text; the test client parses
  JSON itself.
