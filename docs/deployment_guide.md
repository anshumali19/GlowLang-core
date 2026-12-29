# Deploying a GlowLang program

Three ways to get a program onto another computer, and how to run a web app on
a server.

| Way | What the other computer needs |
|---|---|
| One file: `glowlang package app.glow` | nothing: GlowLang and the libraries are inside |
| Your source files | GlowLang ([getting started](getting_started.md)) |
| A container | Docker |

## One file

```bash
glowlang package app.glow                       # makes ./app (app.exe on Windows)
glowlang package app.glow --target linux-x64    # for another system
```

The targets are `linux-x64`, `macos-arm64`, `macos-x64` and `windows-x64`.
Errors show source lines from the packaged program and its bundled modules.
Files the program reads while it runs, such as templates and a database, are not
inside: copy them next to it. More in
[Shipping a script as one file](shell_scripting.md#shipping-a-script-as-one-file).

`glowlang build --c app.glow` also makes one file, with typed functions compiled
to C. It builds only for the system it runs on and needs a C compiler there.

## A web app on a Linux server

### 1. Copy it

```bash
scp app server:/opt/myapp/
```

Run it as a user of its own, with no login:

```bash
sudo useradd --system --home /opt/myapp --shell /usr/sbin/nologin myapp
sudo mkdir -p /opt/myapp/data && sudo chown myapp /opt/myapp/data
```

### 2. Keep it running with systemd

`/etc/systemd/system/myapp.service`:

```ini
[Unit]
Description=My GlowLang app
After=network.target

[Service]
User=myapp
WorkingDirectory=/opt/myapp
ExecStart=/opt/myapp/app
Environment=PORT=8000
Environment=DB_PATH=/opt/myapp/data/app.db
EnvironmentFile=/etc/myapp.env
Restart=on-failure
RestartSec=5

[Install]
WantedBy=multi-user.target
```

Put secrets in `/etc/myapp.env`, readable only by root (`chmod 600`), one
`NAME=value` per line. Then:

```bash
sudo systemctl enable --now myapp
systemctl status myapp
journalctl -u myapp -f          # what the program prints
```

`PORT` and `DB_PATH` are read by the program with `os.getenv`, as the project
made by `glowlang new` does.

### 3. HTTPS with a reverse proxy

A GlowLang server speaks HTTP. A proxy in front of it adds HTTPS. With Caddy,
the whole configuration is:

```
app.example.com {
    reverse_proxy 127.0.0.1:8000
}
```

With nginx:

```nginx
server {
    listen 80;
    server_name app.example.com;

    location / {
        proxy_pass http://127.0.0.1:8000;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
        proxy_set_header Upgrade $http_upgrade;        # for WebSockets
        proxy_set_header Connection $connection_upgrade;
    }
}

map $http_upgrade $connection_upgrade {
    default upgrade;
    ''      "";
}
```

and `sudo certbot --nginx -d app.example.com` for the certificate.

Leave the app on its default address, which only this computer can reach. Set
the host to `0.0.0.0` only when other computers must connect to it directly.

## Docker

The repository's [`deploy/Dockerfile`](../deploy/Dockerfile) builds GlowLang and
makes an image with the standard library in it, which runs as a user without
root rights:

```bash
docker build -t glowlang -f deploy/Dockerfile .
```

An image for your own app starts from that one:

```dockerfile
FROM glowlang
COPY --chown=glowuser . /app
ENV HOST=0.0.0.0 PORT=8080
CMD ["run", "app.glow"]
```

In a container the app must listen on `0.0.0.0`, or the published port does not
reach it. [`deploy/docker-compose.yml`](../deploy/docker-compose.yml) is a
complete example: an app, a health check, limits for memory and CPU, a volume
for the database and a daily backup.

## Before you go live

- `glowlang test` passes, and `Glow.lock` is committed.
- SQL gets values only as parameters; passwords are stored with
  `hash.password`.
- Secrets come from the environment, not from the code.
- There is a `/health` route, and something asks it regularly.
- The database is backed up, and you have restored a backup once.
- You know what the server does when the disk is full and when the process is
  killed.

[Production notes](production_deployment.md) covers SQLite settings, limits and
watching a running server.
