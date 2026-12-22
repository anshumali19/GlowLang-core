# Chapter 7: SQLite, PostgreSQL, ORM, and Data Integrity

Data corruption and SQL injection happen when database access is bolted on clumsily or when values are pasted into SQL strings. GlowLang takes the opposite path: **SQLite 3** is linked straight into the C runtime for zero-setup embedded storage, **PostgreSQL** speaks the native v3 wire protocol directly over sockets and OpenSSL without needing `libpq` installed, and `lib/orm.glow` layers schemas, query builders, transactions, and reversible migrations on top.

---

## 7.1 Embedded SQLite (`sqlite`)

The global `sqlite` module (`src/stdlib.c`) wraps SQLite's C API directly. Every `SQLiteHandle` integrates with GlowLang's `with` statement so database connections close deterministically even if an error is thrown.

### Opening, Configuring WAL & Foreign Keys, and Binding Parameters

By default, SQLite leaves foreign-key enforcement off for historical backwards compatibility, and uses rollback-journal mode on disk. On every file-backed database used by a server or concurrent CLI tool, enable `WAL` (Write-Ahead Logging) and `foreign_keys = ON` right after opening:

```glow
let db_file = fs.join(os.temp_dir(), f"glow_ch7_{os.pid()}.db")

try:
    with sqlite.open(db_file) as db:
        sqlite.exec(db, """
            PRAGMA journal_mode = WAL;
            PRAGMA foreign_keys = ON;
            CREATE TABLE accounts (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                email TEXT NOT NULL UNIQUE,
                cents INTEGER NOT NULL DEFAULT 0
            );
            CREATE TABLE transfers (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                from_id INTEGER NOT NULL REFERENCES accounts(id),
                to_id INTEGER NOT NULL REFERENCES accounts(id),
                cents INTEGER NOT NULL
            );
        """)

        # Positional `?` parameters (list):
        sqlite.exec(db, "INSERT INTO accounts (email, cents) VALUES (?, ?)", ["asha@example.com", 50_000])
        let asha_id = sqlite.last_insert_id(db)

        # Named `:key` parameters (dict):
        sqlite.exec(
            db,
            "INSERT INTO accounts (email, cents) VALUES (:email, :cents)",
            {"email": "dev'; DROP TABLE accounts; --@example.com", "cents": 12_500}
        )
        let dev_id = sqlite.last_insert_id(db)

        # Atomic transfer inside BEGIN IMMEDIATE ... COMMIT:
        sqlite.exec(db, "BEGIN IMMEDIATE")
        try:
            sqlite.exec(db, "UPDATE accounts SET cents = cents - ? WHERE id = ?", [5_000, asha_id])
            sqlite.exec(db, "UPDATE accounts SET cents = cents + ? WHERE id = ?", [5_000, dev_id])
            sqlite.exec(db, "INSERT INTO transfers (from_id, to_id, cents) VALUES (?, ?, ?)", [asha_id, dev_id, 5_000])
            sqlite.exec(db, "COMMIT")
        catch err:
            sqlite.exec(db, "ROLLBACK")
            throw err
        end

        let rows = sqlite.query(db, "SELECT id, email, cents FROM accounts ORDER BY id")
        show "Accounts:", len(rows), "Asha cents:", rows[0]["cents"], "Dev cents:", rows[1]["cents"]
    end
finally:
    for each suffix in ["", "-wal", "-shm"]:
        when fs.exists(db_file + suffix):
            fs.remove(db_file + suffix)
        end
    end
end
```

### Key Details of `sqlite.*`

1. **`sqlite.exec(db, sql, params = none)`:**
   - When `params` is `none`, runs `sqlite3_exec`, which supports **multi-statement DDL scripts** separated by `;` (as in the `PRAGMA` + `CREATE TABLE` block above).
   - When `params` is a `list` (`?` placeholders) or `dict` (`:name` placeholders — pass keys without the leading `:` in your dict, as shown above!), `sqlite.exec` prepares a single statement via `sqlite3_prepare_v2`, binds every value by exact SQLite type (`INTEGER`, `FLOAT`, `TEXT`, `NULL`), steps it, and returns `sqlite3_changes(db)`.
2. **`sqlite.query(db, sql, params = none)` vs. `sqlite.step_query(db, sql, params = none)`:**
   - `sqlite.query` materializes and returns all matching rows as a `list` of `dict`s (`[{"id": 1, ...}, ...]`), preserving full 64-bit integer precision across GlowLang's numeric tower.
   - When scanning hundreds of thousands of rows, `sqlite.step_query` returns a lazy `SQLiteIter` cursor that fetches **one row at a time** inside `every row in sqlite.step_query(...):` without holding the entire result set in memory:

```glow
with sqlite.open(":memory:") as db:
    sqlite.exec(db, "CREATE TABLE readings (seq INTEGER, val REAL)")
    every i from 1 to 100:
        sqlite.exec(db, "INSERT INTO readings VALUES (?, ?)", [i, i * 1.5])
    end

    let total = 0.0
    every row in sqlite.step_query(db, "SELECT val FROM readings WHERE seq > ?", [50]):
        total += row["val"]
    end
    show "Streamed sum (51..100):", total
end
```

---

## 7.2 PostgreSQL Without External Drivers (`pg` and `lib/postgres.glow`)

Most languages require compiling against `libpq` or installing a binary C extension to speak to PostgreSQL. GlowLang implements the **PostgreSQL v3 frontend/backend wire protocol** natively in `src/stdlib.c` (`pg`), including TLS (`sslmode` `"disable"`, `"allow"`, `"prefer"`, `"require"`, `"verify-ca"`, `"verify-full"`), `SCRAM-SHA-256` and `MD5` authentication, extended-protocol `$1, $2` parameter binding, automatic PostgreSQL array and `json`/`jsonb` conversion, and nested `SAVEPOINT` transactions via `lib/postgres.glow`.

### Connecting, Querying, and Handling `SQLSTATE` Codes

Import `lib/postgres.glow` (`use "postgres"`) rather than calling low-level `pg.*` handles directly. `postgres.connect(target)` accepts a `"postgresql://..."` URL, an options `dict`, or `none` (which reads `DATABASE_URL` from the environment):

Set `BOOK_TEST_DATABASE_URL` to the connection URI of a disposable
PostgreSQL database with permission to create tables. Each run inserts
another invoice. The transaction passes its connection to the callback.
Starting with an empty table, the first run prints `Acme Corp enterprise PO-8821`
and `Total cents: 12500000`. A second run prints a total of 25000000.

```glow
# book: check-only
use "postgres"

let conn = postgres.connect(os.getenv("BOOK_TEST_DATABASE_URL"))
try:
    # Multi-statement DDL uses .script() (simple query protocol):
    conn.script("""
        CREATE TABLE IF NOT EXISTS invoices (
            id BIGSERIAL PRIMARY KEY,
            customer TEXT NOT NULL,
            tags TEXT[] NOT NULL,
            meta JSONB NOT NULL,
            amount_cents BIGINT NOT NULL
        );
    """)

    # .transaction() commits on return, rolls back on throw, and uses SAVEPOINT when nested!
    let created = conn.transaction(lambda(tx):
        return tx.insert("invoices", {
            "customer": "Acme Corp",
            "tags": ["enterprise", "annual"],
            "meta": {"currency": "INR", "po": "PO-8821"},
            "amount_cents": 125_000_00
        })
    end)

    # Extended query protocol ($1, $2) — arrays and JSONB decode into native lists and dicts:
    let one = conn.one("SELECT customer, tags, meta FROM invoices WHERE id = $1", [created["id"]])
    show one["customer"], one["tags"][0], one["meta"]["po"]

    let total = conn.value("SELECT COALESCE(SUM(amount_cents), 0) FROM invoices WHERE customer = $1", ["Acme Corp"])
    show "Total cents:", total
catch err:
    # Inspect the 5-character PostgreSQL SQLSTATE (e.g. "23505" for unique_violation):
    when postgres.error_code(err) == "23505":
        show "Duplicate invoice"
    otherwise:
        throw err
    end
finally:
    conn.close()
end
```

Notice two helper functions on `postgres` that work completely offline as well:
- `postgres.ident(name)` safely double-quotes dynamic table or column identifiers (`"order\"id"` -> `"\"order\"\"id\""`) when a query must select a dynamic column name (since SQL parameter placeholders `$1` / `?` bind *values*, never table or column names).
- `postgres.error_code(err)` extracts the 5-character `SQLSTATE` code from a PostgreSQL error message (or `none` if absent).

```glow
use "postgres"

show postgres.ident("user_events")
show postgres.ident("weird\"col")
```

---

## 7.3 Schemas, Query Builders, and Migrations (`lib/orm.glow`)

When an application grows past a handful of SQL statements, `lib/orm.glow` provides a structured SQLite toolkit with four components:

1. **`Schema(table_name)`** — declares typed columns (`.string`, `.integer`, `.real`, `.boolean`, `.blob`), constraints (`required`, `unique`, `default`, `foreign_key`), and automatic `created_at` / `updated_at` timestamps (`.enable_timestamps()`), while automatically adding `id INTEGER PRIMARY KEY AUTOINCREMENT`.
2. **`Migration(version, description)`** — pairs forward `.up(sql)` and reversible `.down(sql)` DDL statements tracked in a `_migrations` table (`orm.run_migrations()` and `orm.rollback(target_version)`).
3. **`Query(table_name)`** (`orm.find(table)`) — composable, injection-safe `SELECT` / `COUNT` / `DELETE` builder supporting `.where_eq`, `.where_gt`, `.where_lt`, `.where_like`, `.where_in`, `.join`, `.left_join`, `.order_by`, `.limit`, and `.offset`, always keeping SQL text and bound parameter lists separate.
4. **`Transaction(orm)`** — integrates directly with `with Transaction(orm) as tx:` to commit on block exit or roll back automatically when an exception unwinds the block.

Here is a complete, runnable schema + migration + query-builder + transaction workflow against `:memory:`:

```glow
use "lib/orm.glow"

let orm = ORM(":memory:")
try:
    let users = Schema("users")
    users.string("email", {"required": true, "unique": true})
    users.string("plan", {"default": "starter"})
    users.integer("seats", {"default": 1})
    users.enable_timestamps()

    orm.register(users)
    orm.migrate()

    # Add a versioned schema migration:
    let m1 = Migration(1, "add index on plan")
    m1.up("CREATE INDEX idx_users_plan ON users(plan)")
    m1.down("DROP INDEX idx_users_plan")
    orm.add_migration(m1)
    orm.run_migrations()

    # batch_insert runs its own transaction internally:
    orm.batch_insert("users", [
        {"email": "ana@acme.io", "plan": "team", "seats": 12},
        {"email": "ben@beta.io", "plan": "starter", "seats": 1}
    ])

    # Group multiple individual writes atomically with Transaction(orm):
    with Transaction(orm):
        orm.insert("users", {"email": "cyrus@core.io", "plan": "team", "seats": 25})
        orm.update_where("users", {"seats": 16}, {"email": "ana@acme.io"})
    end

    let q = (
        orm.find("users")
        .select("email, seats")
        .where_eq("plan", "team")
        .where_gt("seats", 15)
        .order_by("seats", "DESC")
    )

    let matches = orm.exec_query(q)
    show "Large team accounts:", len(matches), matches[0]["email"], matches[0]["seats"]
finally:
    orm.close()
end
```

---

## 7.4 Summary

- Enable `PRAGMA journal_mode = WAL` and `PRAGMA foreign_keys = ON` on disk-backed SQLite databases, and always pass values via `[...]` (`?`) or `{...}` (`:name`) bound parameter arguments.
- Use `sqlite.step_query` to stream large result sets in constant memory.
- `lib/postgres.glow` speaks PostgreSQL v3 directly over TCP/TLS with `$1, $2` extended queries, native array/JSONB marshaling, and nested `SAVEPOINT` transactions.
- `lib/orm.glow` adds declarative `Schema` definitions, parameterized `Query` builders, versioned `Migration` rollbacks, and `with Transaction(orm):` blocks.
