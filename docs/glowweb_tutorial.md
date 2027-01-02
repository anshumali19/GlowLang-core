# GlowWeb Tutorial

GlowWeb is the web framework that comes with GlowLang (`lib/web.glow`): routes, JSON, cookies,
templates and WebSockets. The [web guide](web_guide.md) builds an API with a database and tests
step by step; this page describes the parts.

## Quick Start

### Using the GlowWeb Library
```glow
use "lib/web.glow"

let app = Server(8080)

app.route("/", func(req): "<h1>Welcome to GlowLang</h1>")
app.route("/api/health", func(req): {"status": "ok"})

app.start()
```

`Server(0)` listens on a free port that the system picks. `app.bind()` starts
listening at once and returns the port; `start()` calls it when you have not.
Tests use this so they never clash over a fixed port:

```glow
let app = Server(0)
let port = app.bind()
spawn app.start()
let res = http.request("GET", "http://127.0.0.1:" + string(port) + "/")
```

`bind()` throws if the port is taken.

A slow or oversized client cannot tie the server up. These limits may be
changed before `start()`:

| Field | Default | What it limits |
|---|---|---|
| `app.timeout` | 10 | seconds a new connection has to begin its request, then to send the headers, and the longest pause while it sends the body; then the connection is closed |
| `app.max_body` | 10 MB | the largest request body in bytes; a larger one is answered with 413 before it is read |
| `app.max_connections` | 500 | connections open at once, WebSockets and idle keep-alive ones included; more wait to be accepted until one closes |

Headers over 64 KB are answered with 431, a `Content-Length` that is not one
plain number with 400, and a chunked body with 411 (send a `Content-Length`).
Requests that are still arriving may hold 100 times `max_body` in all; over
that, 503. A client that takes nothing of its answer for 60 seconds is cut
off. A connection holds a thread only while a request on it is answered (at
most 100 at once, WebSockets included): one that is still sending its
request, is slow to read its answer, or is idle between requests, waits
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

```glow
@app.get("/notes/:id")
func note(req):
    give back {"id": req.params["id"]}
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
request could otherwise add its own headers to the response. The same happens
when the status is not a number of three digits. `Content-Length` is always
counted by the server, and answers with status 204 or 304 are sent without a
body.

```glow
@app.get("/login")
func login(req, res):
    res.set_cookie("session", "s3cret", {"max_age": 86400, "secure": true})
    res.text("logged in")
end

@app.get("/me")
func me(req):
    give back {"session": req.cookies()["session"] ?? none}
end
```

### HTML pages from templates
`import "template"` fills Mustache-style templates (`{{name}}`,
`{{#list}}...{{/list}}`; see the language reference). Values are
HTML-escaped, so text from users cannot add tags to the page. Compile a
template once, outside the handler:

```glow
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

```glow
import "schema"
let new_note = {"type": "object", "required": ["text"], "additionalProperties": false,
    "properties": {"text": {"type": "string", "minLength": 1, "maxLength": 500}}}

@app.post("/notes")
func add_note(req, res):
    let problems = schema.validate(req.json_body(), new_note)
    when len(problems) > 0:
        res.status(400).send_json({"errors": problems})
        give back none
    end
    res.send_json({"saved": true})
end
```

A body that is not JSON is answered with 400 when the handler does not catch
the error of `req.json_body()`. Any other error in a handler or a middleware
is answered with 500 and printed.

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

## Without GlowWeb: the `http` functions

GlowWeb is built on these functions, and a program can use them directly:

| Function | Description |
|----------|-------------|
| `http.listen(port, host)` | Create a TCP listener on the given port; 0 picks a free port, -1 means it failed. Without `host` only this computer can connect; `"0.0.0.0"` opens it to every network |
| `http.port(server)` | The port a listener is bound to |
| `http.accept(server)` | Wait for a connection |
| `http.read(client, seconds, max_body)` | Read one whole HTTP request as a string; `none` when the client closes or, with `seconds`, is too slow |
| `http.send(client, data)` | Send data to the client |
| `http.close(handle)` | Close a server or client connection |
| `http.request(method, url, headers, body)` | Make an HTTP request to another server |

Each connection gets its own thread here, so a slow client does not hold up the others:

```glow
func handle(client):
    attempt:
        let req = http.read(client, 10)
        when req != none:
            let path = req.split(" ")[1]
            let body = json.stringify({"path": path})
            http.send(client, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                      string(body.byte_len()) + "\r\nConnection: close\r\n\r\n" + body)
        end
    always:
        http.close(client)
    end
end

let server = http.listen(8080)
loop when true:
    let client = http.accept(server)
    when client >= 0:
        spawn handle(client)
    end
end
```

`Content-Length` counts bytes, so it uses `byte_len()`: `len()` counts characters, and text such as
`é` has more bytes than characters. Without `Content-Length` the client must wait for the connection
to close. GlowWeb takes care of all of this, of keep-alive and of limits on what a client may send.
