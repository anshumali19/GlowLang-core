# GlowWeb Tutorial — Web Development in GlowLang

## Introduction

GlowWeb provides HTTP server capabilities built on GlowLang's native `http.*` API.
It supports routing, request handling, and concurrent client processing via `spawn`.

## Quick Start

### Hello World Server
```
let server = http.listen(8080)
show "Server running on port 8080"

while true:
    let client = http.accept(server)
    when client >= 0:
        let request = http.read(client)
        http.send(client, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n\r\nHello from GlowLang!")
        http.close(client)
    end
end
```

### Using the GlowWeb Library
```
use "lib/web.glow"

let app = Server(8080)

app.route("/", lambda(req): "<h1>Welcome to GlowLang</h1>")
app.route("/api/health", lambda(req): '{"status":"ok"}')

app.start()
```

`Server(0)` listens on a free port that the system picks. `app.bind()` starts
listening at once and returns the port; `start()` calls it when you have not.
Tests use this so they never clash over a fixed port:

```
let app = Server(0)
let port = app.bind()
spawn app.start()
let res = http.request("GET", "http://127.0.0.1:" + str(port) + "/")
```

`bind()` throws if the port is taken.

A slow or oversized client cannot tie the server up. These limits may be
changed before `start()`:

| Field | Default | What it limits |
|---|---|---|
| `app.timeout` | 10 | seconds a new connection has to begin its request, then to send the headers, and the longest pause while it sends the body; then the connection is closed |
| `app.max_body` | 10 MB | the largest request body in bytes; a larger one is answered with 413 before it is read |
| `app.max_connections` | 500 | connections open at once, WebSockets and idle keep-alive ones included; more wait to be accepted until one closes |

Headers over 64 KB are answered with 431. A connection holds a thread only
while a request on it is answered (at most 100 at once, WebSockets
included): one that has sent nothing yet, or is idle between requests, waits
without one.

A server only accepts connections from this computer unless you ask for more:
`Server(8080, "0.0.0.0")` lets every network reach it. Do that for a server
that others must reach directly, or one in a container; a server behind a
reverse proxy on the same machine needs no host.

### Path parameters
A part of a route path that starts with `:` matches any one part of the
request path, and what it matched is in `req.params`, decoded
(`/files/my%20notes` gives `"my notes"`). Query parameters, in
`req.query_params`, are decoded too, with `+` as a space. Routes without such
parts are tried first, so `/notes/latest` wins over `/notes/:id`.

```
@app.get("/notes/:id")
func note(req):
    return {"id": req.params["id"]}
end
```

Besides `get`, `post`, `put` and `del` there is `patch`, for changing part
of a resource. A request for a path that has routes, but none for its
method, gets `405 Method Not Allowed` with an `Allow` header listing the
methods that path takes; a path with no routes gets `404`.

### Cookies
`req.cookies()` gives the request's cookies as a dict.
`res.set_cookie(name, value, options)` sets one; it is `HttpOnly` (scripts in
the page cannot read it), `SameSite=Lax` and `Path=/` unless the options say
otherwise: `max_age` (seconds), `path`, `domain`, `secure`, `http_only`,
`same_site`. `res.clear_cookie(name)` removes it. A name or value with
spaces, quotes, commas, semicolons or characters outside ASCII is refused
with an error, so a value cannot add headers of its own. A header set with
`res.header` or `res.redirect` that holds a line break is not sent: the
client gets `500` and the server prints an error, because text from a
request could otherwise add its own headers to the response.

```
@app.get("/login")
func login(req, res):
    res.set_cookie("session", "s3cret", {"max_age": 86400, "secure": true})
    res.text("logged in")
end

@app.get("/me")
func me(req):
    return {"session": req.cookies()["session"] ?? none}
end
```

### HTML pages from templates
`import "template"` fills Mustache-style templates (`{{name}}`,
`{{#list}}...{{/list}}`; see the language reference). Values are
HTML-escaped, so text from users cannot add tags to the page. Compile a
template once, outside the handler:

```
import "template"
let notes_page = template.compile(fs.read("views/notes.html"))

@app.get("/notes")
func notes(req, res):
    res.html(notes_page.render({"notes": [{"text": "buy milk"}]}))
end
```

### Checking request bodies
`import "schema"` checks data against a JSON Schema and lists every problem,
so a handler can answer 400 with all of them at once:

```
import "schema"
let new_note = {"type": "object", "required": ["text"], "additionalProperties": false,
    "properties": {"text": {"type": "string", "minLength": 1, "maxLength": 500}}}

@app.post("/notes")
func add_note(req, res):
    let problems = schema.validate(req.json_body(), new_note)
    when len(problems) > 0:
        res.status(400).send_json({"errors": problems})
        return none
    end
    res.send_json({"saved": true})
end
```

### Starting a project
`glowlang new myapi` makes the folder `myapi` with a working API: sign-up,
login with JWT tokens, passwords stored as salted hashes, notes in SQLite,
and `test_app.glow`, which starts the app and calls every endpoint. Its
settings (the port, the database file and the secret that signs tokens)
are in `.env`, with a secret made for this project; `.gitignore` keeps
that file out of git, and variables set in the environment win over it. Run
`glowlang run test_app.glow`, then change `app.glow` to suit;
`glowlang watch app.glow` runs it and restarts it each time you save. `glowlang
package app.glow` turns it into one file to copy to a server.

## HTTP API Reference

### Core Functions
| Function | Description |
|----------|-------------|
| `http.listen(port, host)` | Create a TCP listener on the given port; 0 picks a free port, -1 means it failed. Without `host` only this computer can connect; `"0.0.0.0"` opens it to every network |
| `http.port(server)` | The port a listener is bound to |
| `http.accept(server)` | Accept an incoming connection (blocking) |
| `http.read(client, seconds, max_body)` | Read one whole HTTP request as a string; `none` when the client closes or, with `seconds`, is too slow |
| `http.send(client, data)` | Send response data to the client |
| `http.close(handle)` | Close a server or client connection |
| `http.request(method, url, headers, body)` | Make an outbound HTTP request |

### Building Responses
```
func send_json(client, status, data):
    let body = json.stringify(data)
    let response = "HTTP/1.1 " + status + "\r\n"
    response = response + "Content-Type: application/json\r\n"
    response = response + "Content-Length: " + len(body) + "\r\n"
    response = response + "\r\n"
    response = response + body
    http.send(client, response)
end
```

### Parsing Requests
```
func parse_request(raw):
    let result = {}
    let lines = raw.split("\n")
    when len(lines) > 0:
        let first_line = lines[0].split(" ")
        when len(first_line) >= 2:
            result["method"] = first_line[0]
            result["path"] = first_line[1]
        end
    end
    return result
end
```

## REST API Pattern
```
let db = sqlite.open("api.db")
sqlite.exec(db, "CREATE TABLE IF NOT EXISTS items (id INTEGER PRIMARY KEY, name TEXT, price REAL)")

func handle_request(client):
    let raw = http.read(client)
    let req = parse_request(raw)
    
    when req["path"] == "/api/items":
        let rows = sqlite.query(db, "SELECT * FROM items")
        send_json(client, "200 OK", rows)
    otherwise:
        send_json(client, "404 Not Found", {"error": "not found"})
    end
    
    http.close(client)
end

let server = http.listen(8080)
while true:
    let client = http.accept(server)
    when client >= 0:
        spawn handle_request(client)
    end
end
```

## Concurrent Request Handling

GlowLang processes requests concurrently using `spawn`:
```
func handle_client(client):
    let request = http.read(client)
    # Process request...
    let response = "HTTP/1.1 200 OK\r\n\r\nOK"
    http.send(client, response)
    http.close(client)
end

let server = http.listen(8080)
while true:
    let client = http.accept(server)
    spawn handle_client(client)
end
```

## JSON API Helpers
```
# Parse JSON request body
let data = json.parse(request_body)

# Build JSON response
let response = json.stringify({"status": "ok", "count": 42})
```

## Best Practices

1. **Always close connections** — use `http.close(client)` after sending response
2. **Use spawn for concurrency** — handle each client in its own thread
3. **Set Content-Length** — always include Content-Length header for proper HTTP
4. **Error handling** — wrap request handlers in try/catch
5. **Database connections** — share a single SQLite connection (WAL mode for concurrency)
6. **Timeouts** — GlowWeb closes slow clients after `app.timeout` seconds; a server of your own can pass `seconds` to `http.read`
