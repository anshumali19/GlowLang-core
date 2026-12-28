# Getting Started with GlowLang

This guide installs GlowLang, runs a first program and shows the basics of the language.

---

## Install on Windows: Microsoft Store

On Windows, install GlowLang from the Microsoft Store. There is nothing to build:

- Store page: **[apps.microsoft.com/detail/9P2D8F466LBX](https://apps.microsoft.com/detail/9P2D8F466LBX)** (Store ID `9P2D8F466LBX`), or
- from a terminal:

  ```powershell
  winget install --id 9P2D8F466LBX --source msstore
  ```

The Store version is signed by Microsoft, so Windows runs it without SmartScreen or Smart App Control warnings, and the Store keeps it up to date. Afterwards `glowlang` and `gdu` work in every terminal (no PATH changes), and the Start menu has a **GlowLang** entry that opens the REPL. Check it:

```powershell
gdu --version
```

Then skip ahead to [Your First Program](#your-first-program).

## Install on Linux

```bash
mkdir -p ~/glowlang
curl -fsSL https://github.com/anshumali19/GlowLang-packages/releases/latest/download/glowlang-linux-x64.tar.gz | tar -xz -C ~/glowlang
echo 'export PATH="$HOME/glowlang:$PATH"' >> ~/.bashrc && export PATH="$HOME/glowlang:$PATH"
glowlang --version
```

The Linux build runs on x64 with glibc 2.35 or newer (Ubuntu 22.04+, Debian 12+, Fedora 36+) and needs SQLite, which most systems have (`sudo apt-get install libsqlite3-0` if not).

## Install on macOS

```bash
arch=$([ "$(uname -m)" = arm64 ] && echo arm64 || echo x64)
mkdir -p ~/glowlang
curl -fsSL https://github.com/anshumali19/GlowLang-packages/releases/latest/download/glowlang-macos-$arch.tar.gz | tar -xz -C ~/glowlang
echo 'export PATH="$HOME/glowlang:$PATH"' >> ~/.zshrc && export PATH="$HOME/glowlang:$PATH"
glowlang --version
```

This picks the Apple silicon or Intel build. Each archive holds `glowlang`, `gdu` and the standard libraries in `lib/`; keep `lib/` next to `glowlang`. All downloads, with SHA-256 checksums, are on the [releases page](https://github.com/anshumali19/GlowLang-packages/releases/latest). To work on GlowLang itself, build from source as described below.

---

## Prerequisites (building from source)

Ensure your system has the following installed:

| Tool | Version | Purpose |
|------|---------|---------|
| `gcc` | 9+ | C compiler for building GlowLang |
| `flex` | 2.6+ | Lexer generator |
| `bison` | 3.5+ | Parser generator |
| `libssl-dev` | 1.1+ | OpenSSL bindings (crypto, HTTPS) |
| `libsqlite3-dev` | 3.30+ | SQLite database support |
| `zlib1g-dev` | | gzip compression |
| `make` | 4.0+ | Build automation |

### Install on Ubuntu/Debian
```bash
sudo apt update
sudo apt install gcc flex bison libssl-dev libsqlite3-dev zlib1g-dev make
```

### Install on Fedora/RHEL
```bash
sudo dnf install gcc flex bison openssl-devel sqlite-devel zlib-devel zlib-static make
```

### Install on macOS
```bash
brew install flex bison openssl sqlite
```

---

## Building GlowLang

Clone the repository and build from source:

```bash
git clone https://github.com/anshumali19/GlowLang-core.git
cd GlowLang-core
make
```

This produces the GlowLang binary at `./bin/glowlang`.

Verify your installation:
```bash
./bin/glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/softwares/systems-and-ml/hello.glow
```

---

## Your First Program

Create a file called `hello.glow`:

```glow
# hello.glow — Your first GlowLang program

let name = "World"
show f"Hello, {name}!"

# Define a function
func greet(person):
    give back "Welcome to GlowLang, " + person + "!"
end

show greet("Developer")
```

Run it:
```bash
./bin/glowlang hello.glow
```

**Output:**
```
Hello, World!
Welcome to GlowLang, Developer!
```

---

## Core Concepts at a Glance

### Variables
```glow
let x = 42              # Integer
let pi = 3.14159        # Float
let name = "GlowLang"   # String
let active = true       # Boolean
let items = [1, 2, 3]   # List
let config = {"key": "value"}  # Dictionary
```

### Output
```glow
show "Hello, World!"
show "Value:", x
show f"Pi is approximately {pi}"
```

### Functions
`func`, `action` and `can` mean the same:

```glow
func add(a, b):
    give back a + b
end

action multiply(a, b):
    give back a * b
end

show add(3, 4)        # 7
show multiply(3, 4)   # 12
```

### Control Flow
Conditions can be written in two styles:

```glow
# Traditional style
if x > 10:
    show "Large"
otherwise:
    show "Small"
end

# Natural-language style
when x > 10:
    show "Large"
eif x > 5:
    show "Medium"
otherwise:
    show "Small"
end
```

### Loops
```glow
# Loop while a condition is true
let i = 0
loop when i < 5:
    show i
    i = i + 1
end

# For-each loop
let fruits = ["apple", "banana", "cherry"]
for each fruit in fruits:
    show fruit
end

# Range loop
every i from 0 to 9:
    show i
end
```

### Classes and Objects
```glow
blueprint Animal:
    func init(name, sound):
        self.name = name
        self.sound = sound
    end

    func speak():
        show f"{self.name} says {self.sound}!"
    end
end

let dog = Animal("Rex", "Woof")
dog.speak()   # Rex says Woof!
```

### Error Handling
```glow
attempt:
    let result = 10 / 0
catch e:
    show "Error caught:", e
end
```

---

## Interactive REPL

Launch the REPL for interactive exploration:

```bash
./bin/glowlang
```

Type an expression to see its value:

```
glow> let xs = [3, 1, 2]
glow> sorted(xs)
[1, 2, 3]
glow> func double(x):
....      return x * 2
....  end
glow> double(21)
42
```

- An expression on its own shows its value (unless it is `none`).
- A block (`func`, `when`, `for`, `blueprint`, ...) continues on `....` lines until its `end`, and so does a line that leaves a bracket open.
- To give up on an unfinished block, press Enter on two empty lines, or Ctrl+C.
- Up and Down bring back earlier lines, also from earlier sessions (they are kept in
  `~/.glowlang_history` on Linux and macOS; the Windows console keeps its own). Left, Right,
  Home, End, Backspace and Delete edit the line; Ctrl+A and Ctrl+E jump to its start and end,
  Ctrl+U and Ctrl+K delete to them, Ctrl+L clears the screen, Tab puts in four spaces, and
  Ctrl+D on an empty line quits.
- An error is reported and the session carries on. Type `exit` to quit.
- `glowlang repl < session.glow` runs a file as if it were typed in, without the prompts.

---

## Starting a Project

```bash
glowlang new myapi            # a web API: sign-up, login, SQLite, tests
glowlang new mytool --cli     # or a command-line tool
cd myapi
glowlang test                 # runs the test_*.glow files
glowlang check app.glow       # finds syntax errors and undefined names, runs nothing
glowlang watch app.glow       # runs the app again on every save
glowlang fmt                  # re-indents every .glow file here
glowlang profile app.glow     # lists hot lines and time per function
glowlang package app.glow     # one executable to copy anywhere
glowlang build --c app.glow   # the same, typed functions compiled to C
```

See [Testing your code](testing_your_code.md) and
[Shipping a script as one file](shell_scripting.md#shipping-a-script-as-one-file).

## Standard Modules

`import` a module by name to use it:

```glow
import "toml"
import "log"
let config = toml.parse("[server]\nport = 8080\n")
log.info("starting", {"port": config["server"]["port"]})
```

Among them: `csv`, `toml`, `yaml`, `ini`, `xml` and `dotenv` for files and
settings; `template`, `markdown`, `msgpack`, `schema`, `url` and `retry` for web apps;
`cron` and `datetime` for times; `decimal` for money; `textwrap` and `humanize` for text;
`mail` for sending email, `one_time` for sign-in codes; `parallel` for worker pools across CPU cores; `log`,
`lru`, `collections`, `semver`, `diff`, `stats` and `re`. Each is described in
the [language reference](language_reference.md#18-standard-library).

---

## Running Examples

The repository has example programs, among them:

```bash
# Interactive Playground Studio
./bin/glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/websites/playground/playground.glow

# Web API server
./bin/glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/webapps/api-and-dashboards/web_api.glow

# AI/Tensor computation
./bin/glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/softwares/systems-and-ml/ai_demo.glow

# Async concurrency
./bin/glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/softwares/systems-and-ml/async_system.glow

# Database operations
./bin/glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/softwares/systems-and-ml/database_crud.glow
```

---

## Project Structure

A typical GlowLang project looks like this:

```
my_project/
├── Glow.deps          # Dependencies file
├── Glow.lock          # Lock file for reproducible builds
├── src/
│   ├── main.glow      # Entry point
│   └── utils.glow     # Utility modules
├── lib/
│   └── helpers.glow   # Library code
└── tests/
    └── test_main.glow # Tests
```

### Importing Modules
```glow
# Import a local file
import "lib/helpers.glow"

# Import a package installed with gdu, or a standard module
import "math_tools"
```

---

## Packages with gdu

`gdu`, the GlowLang Dependency Utility, comes with GlowLang:

```bash
gdu search text      # find a package in the registry
gdu install web      # install it and add it to Glow.deps
gdu install          # install everything in Glow.deps
gdu resolve          # write Glow.lock with a checksum per package
gdu list             # list installed packages
```

See [writing a package](package_authoring.md) for versions, the lock file and publishing.

---

## What's Next?

| Guide | Description |
|-------|-------------|
| [Language Reference](language_reference.md) | Every statement, operator and built-in |
| [Async Guide](async_guide.md) | Threads, tasks and parallel work |
| [AI/ML Guide](ai_ml_guide.md) | Tables, models and training in GlowLang |
| [Web Guide](web_guide.md) | Building web servers and APIs |
| [Runtime Internals](runtime_internals.md) | VM, JIT, and GC architecture |
| [Optimization Guide](optimization_guide.md) | Making a program faster |
| [Process Guide](process_guide.md) | Child processes and `parallel.Pool` |
| [Embedding Guide](embedding_guide.md) | Embedding GlowLang in C and C++ |
| [Deployment Guide](deployment_guide.md) | Packaging and deploying GlowLang apps |
