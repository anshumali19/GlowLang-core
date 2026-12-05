# Chapter 8: Web Applications, WebSockets, Authentication, and Security

GlowLang's networking stack combines C socket and OpenSSL primitives (`http`, `ssl`, `ws_native`, `crypto`) with idiomatic standard-library frameworks (`lib/web.glow`, `lib/websocket.glow`, `lib/jwt.glow`, `lib/oauth.glow`, `lib/schema.glow`). Because every inbound connection runs on its own thread and yields the Global Interpreter Lock during socket reads and writes, a single GlowLang process can serve HTTP APIs, Server-Side Rendered HTML, and persistent WebSocket streams without callback pyramids.

---

## 8.1 Outbound HTTP and URL Handling (`http.request` and `lib/url.glow`)

### Parsing and Constructing URLs Safely

Never build query strings by concatenating unescaped user input. `lib/url.glow` parses, joins, and encodes URLs and query parameters according to RFC 3986:

```glow
import "url"

let built = url.build({
    "scheme": "https",
    "host": "api.example.com",
    "port": 8443,
    "path": "/v2/search",
    "query": {"q": "register vm & jit", "tag": ["fast", "native"]}
})
show built

let parts = url.parse(built)
show parts["host"], parts["port"], parts["params"]["q"]
```

### Making HTTP and HTTPS Client Requests

`http.request(method, url, options = none)` speaks HTTP/1.1 over plain TCP or TLS (verifying server certificates via OpenSSL by default), decodes chunked transfer bodies, follows redirects, and rejects CRLF header injection:

- **Options dict:** `"headers"` (`dict`), `"body"` (`string`), `"timeout"` (seconds, default `30`), `"follow_redirects"` (`true`), `"max_redirects"` (`10`), `"verify"` (`true`).
- **Return dict:** `{"status": int, "body": string, "headers": dict, "url": string}`.

When transient network blips are expected, wrap `http.request` in `retry.call` from `lib/retry.glow` for exponential backoff with jitter.

---

## 8.2 Building HTTP Services with `GlowWeb` (`lib/web.glow`)

`use "web"` (or `use "lib/web.glow"`) provides `Server`, `Router`, `Request`, `Response`, `MiddlewareChain`, and `serve_static`.

### Routes, Handler Return Values, and Automatic `405` Responses

A `Server(port)` registers routes via `.get`, `.post`, `.put`, `.patch`, `.del`, or `.route` (any method). Both registration styles work:
- Direct call: `server.get("/users/:id", handler)`
- Decorator: `@server.get("/users/:id")` directly above `func handler(req, res):`

Handlers may take **one parameter `(req)`** or **two parameters `(req, res)`**:
- If a handler mutates `res` (`res.status(201).send_json(obj)`, `res.html(markup)`, `res.text(plain)`, `res.redirect(url)`), that response is sent.
- Otherwise, `GlowWeb` inspects the handler's return value automatically: a `dict` or `list` is serialized as `application/json`; a string starting with `<` is sent as `text/html`; a string starting with `{` or `[` is sent as `application/json`; any other string is sent as `text/plain`.
- If a client requests a known path with an unsupported HTTP verb (for example, `DELETE` on a `GET`-only route), `GlowWeb` automatically replies with **`405 Method Not Allowed`** and the exact `Allow` header.

### Sub-Routers, Middleware, Cookies, and Static Files

- **`Router()`:** Group related routes under a prefix (`api.set_prefix("/api/v1")`) and mount them with `server.use_router(api)`. Exact path segments always win over `:param` dynamic segments.
- **Middleware (`use_before` / `use_after`):** A `before` hook runs prior to route matching; if it sends a response on `res` (for example `res.status(401).send_json(...)`), route dispatch is skipped! Use `req.set_context("user", claims)` and `req.get_context("user")` to pass authenticated state downstream.
- **Hardened Cookies (`res.set_cookie`):** Defaults to `HttpOnly; SameSite=Lax; Path=/` and validates cookie names and values against header/semicolon injection.
- **Path-Traversal-Safe Static Files (`server.set_static(dir)`):** `static_file_path` rejects `..`, backslashes, drive colons, NUL bytes, and percent-encoded traversal sequences (`%2e`, `%2f`, `%5c`, `%00`) before touching the filesystem.

Here is a complete, live loopback test starting a `GlowWeb` server on a background thread, exercising middleware, `:id` route parameters, cookies, JSON responses, and `405` enforcement:

```glow
use "lib/web.glow"

let port = 29911
let base = f"http://127.0.0.1:{port}"
let server = Server(port)

server.use_before(lambda(req, res):
    req.set_context("request_id", "req-001")
end)

server.use_after(lambda(req, res):
    res.header("X-Request-Id", req.get_context("request_id"))
end)

let api = Router()
api.set_prefix("/api")
api.get("/items/:id", lambda(req, res):
    res.set_cookie("seen", req.params["id"], {"max_age": 3600})
    return {"id": int(req.params["id"]), "q": req.query_params.get("q", "none")}
end)
server.use_router(api)

spawn server.start()
try:
    # Wait until the listener accepts connections:
    let ready = false
    every attempt from 1 to 100:
        try:
            let probe = http.request("GET", base + "/api/items/42?q=fast", {"timeout": 1})
            when probe["status"] == 200:
                let body = json.parse(probe["body"])
                show "200 JSON:", body["id"], body["q"]
                ready = true
                stop
            end
        catch e:
            os.sleep(25)
        end
    end
    assert(ready, "server must start")

    let wrong_method = http.request("DELETE", base + "/api/items/42", {"timeout": 2})
    show "Wrong method status:", wrong_method["status"]
finally:
    server.running = false
    try:
        http.request("GET", base + "/api/items/1", {"timeout": 1})
    catch e:
    end
end
```

---

## 8.3 Real-Time RFC 6455 WebSockets (`lib/websocket.glow`)

`GlowWeb` integrates directly with `lib/websocket.glow` via `server.websocket(path, handler)` (or standalone via `websocket.serve(port, handler)`). Both text frames, binary frames, JSON messages, ping/pong heartbeats, and clean close codes are handled natively in C (`src/websocket.c`):

```glow
use "lib/web.glow"

let ws_port = 29912
let srv = Server(ws_port)

srv.websocket("/echo", lambda(ws):
    while ws.is_open():
        let msg = ws.receive(2)
        when msg is none or msg["type"] == "close":
            stop
        end
        when msg["type"] == "text":
            let payload = json.parse(msg["data"])
            ws.send_json({"echo": payload["ping"].upper()})
        end
    end
end)

spawn srv.start()
try:
    let connected = false
    let client = none
    every attempt from 1 to 100:
        try:
            client = websocket.connect(f"ws://127.0.0.1:{ws_port}/echo", {"timeout": 2})
            connected = true
            stop
        catch e:
            os.sleep(25)
        end
    end
    assert(connected, "websocket must connect")

    client.send_json({"ping": "glowlang"})
    let reply = client.receive_json(2)
    show "WebSocket reply:", reply["echo"]
    client.close(1000, "done")
finally:
    srv.running = false
    try:
        http.request("GET", f"http://127.0.0.1:{ws_port}/", {"timeout": 1})
    catch e:
    end
end
```

---

## 8.4 Passwords, Constant-Time Comparisons, JWT, and OAuth

Security bugs rarely stem from broken ciphers; they come from hashing passwords with fast digests like SHA-256, comparing HMACs with `==`, accepting `"alg": "none"` in JWTs, or trusting unvalidated JSON request bodies. GlowLang's crypto and auth libraries block each of those pitfalls by construction:

### 1. Password Storage (`crypto.password_hash` / `lib/crypto.glow`)
Never store a password with `crypto.sha256`. Use `crypto.password_hash(password)` (or `hash.password(password)` from `lib/crypto.glow`), which runs **600,000 iterations of PBKDF2-HMAC-SHA256** with a fresh CSPRNG salt while releasing the GIL, and verify with constant-time `crypto.password_check(password, stored)`:

```glow
use "lib/crypto.glow"

let stored = hash.password("correct-horse-battery-staple")
show "Prefix:", stored.starts_with("pbkdf2_sha256$600000$")
show "Valid: ", hash.check_password("correct-horse-battery-staple", stored)
show "Wrong: ", hash.check_password("wrong-password", stored)
```

### 2. Constant-Time Secret Comparison (`crypto.equal`)
Whenever verifying webhook HMACs, CSRF tokens, or API keys, compare them with `crypto.equal(expected, actual)` (backed by OpenSSL `CRYPTO_memcmp`) so response timing never leaks prefix length:

```glow
let webhook_secret = crypto.random_hex(32)
let body = "{\"event\":\"charge.succeeded\",\"amount\":4900}"
let signature = crypto.hmac(webhook_secret, body, "sha256", "hex")

show "HMAC verified:", crypto.equal(signature, crypto.hmac(webhook_secret, body))
```

### 3. JSON Web Tokens (`lib/jwt.glow`)
`lib/jwt.glow` signs and verifies `HS256`/`384`/`512`, `RS256`/`384`/`512`, and `ES256`/`384` tokens:
- Enforces minimum secret lengths on HMAC keys (`>= 32` bytes for `HS256`).
- Rejects PEM public keys passed to `HS*` algorithms (preventing RSA/HMAC key-confusion attacks) and rejects `"alg": "none"`.
- Validates `exp`, `nbf`, `iss`, `aud`, and required claims automatically:

```glow
import "jwt"

let secret = "0123456789abcdef0123456789abcdef"   # 32-byte HS256 key
let now = jwt.now()
let token = jwt.encode({
    "sub": "user_42",
    "iss": "glow-auth",
    "aud": "glow-api",
    "exp": now + 900
}, secret, "HS256")

let claims = jwt.decode(token, secret, {
    "algorithms": ["HS256"],
    "issuer": "glow-auth",
    "audience": "glow-api",
    "require": ["sub", "exp"]
})
show "Subject:", claims["sub"]
```

*(For OAuth 2.0 login flows with Google, Microsoft, or GitHub — including automatic PKCE `S256` challenges, token refresh, and OIDC JWKS `id_token` verification — see `oauth.provider(name, config)` in `lib/oauth.glow`.)*

---

## 8.5 Validating Untrusted Input (`lib/schema.glow` and `lib/glowguard.glow`)

Before passing `req.json_body()` to your database layer, validate its shape with either JSON Schema 2020-12 (`lib/schema.glow`) or fluent guards (`lib/glowguard.glow`):

```glow
import "schema"

let order_schema = {
    "type": "object",
    "required": ["sku", "qty", "email"],
    "additionalProperties": false,
    "properties": {
        "sku": {"type": "string", "pattern": "^[A-Z0-9-]{3,16}$"},
        "qty": {"type": "integer", "minimum": 1, "maximum": 100},
        "email": {"type": "string", "format": "email"}
    }
}

let good = {"sku": "CAB-100", "qty": 3, "email": "buyer@example.com"}
let bad = {"sku": "!", "qty": 0, "email": "not-an-email"}

show "Good valid:", schema.is_valid(good, order_schema)
show "Bad errors:", len(schema.validate(bad, order_schema))
```

---

## 8.6 Summary

- Use `lib/url.glow` to construct URLs and query strings, and `http.request` for HTTP/HTTPS calls.
- `GlowWeb` (`lib/web.glow`) provides routing, sub-routers, before/after middleware, `HttpOnly` cookies, `405` enforcement, path-traversal-safe static serving, and RFC 6455 WebSocket upgrades.
- Hash passwords exclusively with `crypto.password_hash` / `hash.password`, compare secrets with `crypto.equal`, sign tokens with `lib/jwt.glow`, and validate request payloads with `lib/schema.glow` or `lib/glowguard.glow`.
