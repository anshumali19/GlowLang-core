# Building a web API

This guide builds a small API step by step with GlowWeb (`lib/web.glow`), the
web framework that comes with GlowLang: routes, input checks, a SQLite
database, errors and a test. For a finished project with sign-up and login, run
`glowlang new myapi`. The [GlowWeb tutorial](glowweb_tutorial.md) covers the
rest of the framework, such as cookies, templates and limits.

## A first server

```glow
# app.glow
import "web"

let app = Server(8080)

@app.get("/")
func home(req):
    give back "<h1>Hello from GlowLang</h1>"
end

@app.get("/health")
func health(req):
    give back {"ok": true}
end

app.start()
```

```bash
glowlang run app.glow
curl localhost:8080/health        # {"ok": true}
```

A dict or a list is sent as JSON, and a text that starts with `<` as HTML. Each
request is answered on a thread of its own. Only this computer can connect,
unless you ask for more with `Server(8080, "0.0.0.0")`.

## An API with a database

```glow
# items.glow
import "web"
import "schema"

let db = sqlite.open("items.db")
sqlite.exec(db, "CREATE TABLE IF NOT EXISTS items (id INTEGER PRIMARY KEY, name TEXT NOT NULL, price REAL NOT NULL)")

let new_item = {"type": "object", "required": ["name", "price"], "additionalProperties": false,
    "properties": {"name": {"type": "string", "minLength": 1}, "price": {"type": "number", "minimum": 0}}}

let app = Server(8080)

@app.get("/items")
func list_items(req):
    give back sqlite.query(db, "SELECT id, name, price FROM items ORDER BY id")
end

@app.get("/items/:id")
func one_item(req, res):
    let rows = sqlite.query(db, "SELECT id, name, price FROM items WHERE id = ?", [req.params["id"]])
    when len(rows) == 0:
        res.status(404).send_json({"error": "no such item"})
        give back none
    end
    give back rows[0]
end

@app.post("/items")
func add_item(req, res):
    let item = none
    attempt:
        item = req.json_body()
    catch e:
        res.status(400).send_json({"errors": ["the body is not JSON"]})
        give back none
    end
    let problems = schema.validate(item, new_item)
    when len(problems) > 0:
        res.status(400).send_json({"errors": problems})
        give back none
    end
    let rows = sqlite.query(db, "INSERT INTO items (name, price) VALUES (?, ?) RETURNING id", [item["name"], item["price"]])
    res.status(201).send_json({"id": rows[0]["id"]})
end

app.start()
```

```bash
curl -X POST localhost:8080/items -d '{"name":"pen","price":1.5}'    # {"id": 1}
curl localhost:8080/items/1                                          # {"id": 1, "name": "pen", "price": 1.5}
curl -X POST localhost:8080/items -d '{"name":""}'                   # 400 and a list of the problems
```

Three rules this follows:

- **Values reach SQL only as `?` parameters**, never by joining text. A name
  such as `'); DROP TABLE items; --` is then stored as a name.
- **Every body is checked before it is used.** `schema.validate` lists all
  problems at once.
- **The answer says what happened:** 201 for something new, 400 for bad input,
  404 for something that is not there.

A handler that raises an error answers 500 without showing the error to the
client; the server prints it and carries on.

## Something before every request

`use_before` runs a function ahead of the handlers. When it sends an answer,
the request stops there:

```glow
func check_key(req, res):
    when req.path == "/health":
        give back none
    end
    let want = os.getenv("API_KEY") ?? ""
    when len(want) == 0 or not crypto.equal(req.get_header("X-Api-Key") ?? "", want):
        res.status(401).send_json({"error": "missing or wrong X-Api-Key"})
    end
end

app.use_before(check_key)
```

`crypto.equal` takes the same time for every wrong key, so an attacker cannot
guess it letter by letter. For logins with users, use
[JSON Web Tokens](jwt_oauth.md) and `hash.password`, as the `glowlang new`
project does.

## A test

`Server(0)` picks a free port, so tests never collide:

```glow
# test_hello.glow
import "web"

func test_health():
    let app = Server(0)
    app.get("/health", func(req): {"ok": true})
    let port = app.bind()
    spawn app.start()
    let res = http.request("GET", "http://127.0.0.1:" + string(port) + "/health")
    assert(res["status"] == 200, "status")
    assert(json.parse(res["body"])["ok"], "body")
    app.shutdown()
end
```

```bash
glowlang test
```

## Going live

Put the app behind a reverse proxy that handles HTTPS, and keep it running with
systemd or Docker: see the [deployment guide](deployment_guide.md).
