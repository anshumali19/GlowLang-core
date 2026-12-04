/* GlowLang Playground */
(function () {
    'use strict';

    const EXAMPLES = /* EXAMPLES_JSON_START */ {
        "hello": "show \"Hello from GlowLang!\"\nshow \"Welcome to the playground.\"",
        "fibonacci": "func fib(n):\n    when n <= 1:\n        return n\n    end\n    return fib(n - 1) + fib(n - 2)\nend\n\nfor i from 0 to 10:\n    show f\"fib({i}) = {fib(i)}\"\nend",
        "factorial": "func factorial(n):\n    when n <= 1:\n        return 1\n    end\n    return n * factorial(n - 1)\nend\n\nfor i from 1 to 10:\n    show f\"{i}! = {factorial(i)}\"\nend",
        "list_ops": "let nums = [30, 10, 50, 20, 40]\nshow \"Original:\", nums\nnums.push(60)\nshow \"After push:\", nums\nshow \"Length:\", len(nums)\nshow \"First:\", nums[0], \"Last:\", nums[-1]\nshow \"Slice [1:4]:\", nums[1:4]\nnums.sort()\nshow \"Sorted:\", nums\nnums.reverse()\nshow \"Reversed:\", nums",
        "dict_ops": "let person = {\"name\": \"Asha\", \"age\": 28, \"city\": \"Lucknow\"}\nshow \"Name:\", person[\"name\"]\nshow \"Age:\", person[\"age\"]\nshow \"Keys:\", sorted(person.keys())\nshow \"Has city?\", \"city\" in person\nperson[\"role\"] = \"Engineer\"\nshow \"Role:\", person[\"role\"]",
        "classes": "blueprint Animal:\n    action init(name, sound):\n        self.name = name\n        self.sound = sound\n    end\n\n    action speak():\n        show f\"{self.name} says {self.sound}\"\n    end\nend\n\nlet dog = Animal(\"Rex\", \"Woof!\")\nlet cat = Animal(\"Whiskers\", \"Meow!\")\ndog.speak()\ncat.speak()",
        "closures": "func make_counter():\n    let count = 0\n    return lambda():\n        count = count + 1\n        return count\n    end\nend\n\nlet counter = make_counter()\nshow counter()\nshow counter()\nshow counter()\n\nfunc apply(f, x):\n    return f(x)\nend\n\nlet double = lambda(x): x * 2\nshow \"Double 5 =\", apply(double, 5)",
        "natural": "let x = 42\n\nwhen x > 10:\n    show \"x is big\"\neif x > 5:\n    show \"x is medium\"\notherwise:\n    show \"x is small\"\nend\n\nevery i in [1, 2, 3, 4, 5]:\n    show f\"Count: {i}\"\nend\n\nrepeat 3 times:\n    show \"Hello!\"\nend",
        "fstrings": "let name = \"GlowLang\"\nlet version = \"1.14\"\nshow f\"Welcome to {name} {version}!\"\n\nlet text = \"Hello, World!\"\nshow f\"First 5: {text[0:5]}\"\nshow f\"Last 6: {text[7:]}\"\nshow f\"Upper: {text.upper()}\"\nshow f\"Length: {len(text)}\"",
        "listcomp": "let squares = [x * x for each x in [1, 2, 3, 4, 5]]\nshow \"Squares:\", squares\n\nlet evens = [x for each x in [1, 2, 3, 4, 5, 6, 7, 8] when x % 2 == 0]\nshow \"Evens:\", evens\n\nlet words = [\"hello\", \"world\", \"glow\"]\nlet uppers = [w.upper() for each w in words]\nshow \"Upper:\", uppers",
        "trycatch": "func divide(a, b):\n    when b == 0:\n        throw \"Division by zero!\"\n    end\n    return a / b\nend\n\ntry:\n    show divide(10, 2)\n    show divide(10, 0)\ncatch e:\n    show \"Caught error:\", e\nend\n\nshow \"Program continues after error handling.\"",
        "spawn": "func worker(name, n):\n    let i = 0\n    while i < n:\n        show f\"Thread {name}: {i}\"\n        i = i + 1\n    end\nend\n\nspawn worker(\"A\", 3)\nspawn worker(\"B\", 3)\nthreads.join_all()\nshow \"Done.\""
    } /* EXAMPLES_JSON_END */;

    const editor = document.getElementById('code-editor');
    const output = document.getElementById('output');
    const lineNumbers = document.getElementById('line-numbers');
    const runBtn = document.getElementById('run-btn');
    const fmtBtn = document.getElementById('fmt-btn');
    const clearBtn = document.getElementById('clear-btn');
    const examplesSelect = document.getElementById('examples-select');
    const themeToggle = document.getElementById('theme-toggle');
    const status = document.getElementById('status');

    let glowModule = null;
    let liveServer = false;

    // ---- Line numbers ----
    function updateLineNumbers() {
        const lines = editor.value.split('\n').length;
        let html = '';
        for (let i = 1; i <= lines; i++) html += i + '\n';
        lineNumbers.textContent = html;
    }

    editor.addEventListener('input', updateLineNumbers);
    editor.addEventListener('scroll', () => {
        lineNumbers.scrollTop = editor.scrollTop;
    });
    updateLineNumbers();

    // ---- Tab key support ----
    editor.addEventListener('keydown', (e) => {
        if (e.key === 'Tab') {
            e.preventDefault();
            const start = editor.selectionStart;
            const end = editor.selectionEnd;
            editor.value = editor.value.substring(0, start) + '    ' + editor.value.substring(end);
            editor.selectionStart = editor.selectionEnd = start + 4;
            updateLineNumbers();
        }
    });

    // ---- Run code ----
    function appendOutput(text, cls) {
        const span = document.createElement('span');
        if (cls) span.className = cls;
        span.textContent = text;
        output.appendChild(span);
        output.scrollTop = output.scrollHeight;
    }

    async function runCode() {
        const code = editor.value;
        if (!code.trim()) return;

        output.textContent = '';
        status.textContent = 'Running…';
        runBtn.disabled = true;

        // Save to localStorage
        try { localStorage.setItem('glow_code', code); } catch (e) { /* ignore */ }

        if (liveServer) {
            try {
                const resp = await fetch('/api/run', {
                    method: 'POST',
                    headers: { 'Content-Type': 'application/json' },
                    body: JSON.stringify({ code: code })
                });
                const data = await resp.json();
                if (data.stdout) appendOutput(data.stdout, '');
                if (data.stderr) appendOutput(data.stderr, 'output-error');
                if (data.timed_out) {
                    appendOutput('\nExecution stopped after reaching the time limit.\n', 'output-error');
                } else if (data.ok) {
                    appendOutput(`\nFinished in ${data.elapsed_ms} ms\n`, 'output-info');
                } else {
                    appendOutput(`\nExited with code ${data.code}\n`, 'output-error');
                }
            } catch (err) {
                appendOutput('Request error: ' + err.message + '\n', 'output-error');
            }
        } else if (glowModule && glowModule._glow_main) {
            try {
                glowModule.ccall('glow_main', 'number', ['number', 'number'], [0, 0]);
            } catch (err) {
                appendOutput('Runtime error: ' + err.message + '\n', 'output-error');
            }
        } else {
            appendOutput('No runtime connected.\nStart the local playground server from the repository root:\n\n  glowlang run examples/playground/server.glow\n\nand open http://localhost:8090 in your browser.\n', 'output-info');
        }

        status.textContent = liveServer ? 'Ready (local runtime)' : 'Ready';
        runBtn.disabled = false;
    }

    async function formatCode() {
        const code = editor.value;
        if (!code.trim() || !liveServer) return;
        status.textContent = 'Formatting…';
        try {
            const resp = await fetch('/api/fmt', {
                method: 'POST',
                headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify({ code: code })
            });
            const data = await resp.json();
            if (data.ok && typeof data.code === 'string') {
                editor.value = data.code;
                updateLineNumbers();
                status.textContent = 'Formatted';
                return;
            }
            if (data.stderr) appendOutput(data.stderr, 'output-error');
        } catch (err) {
            appendOutput('Format error: ' + err.message + '\n', 'output-error');
        }
        status.textContent = liveServer ? 'Ready (local runtime)' : 'Ready';
    }

    runBtn.addEventListener('click', runCode);
    if (fmtBtn) fmtBtn.addEventListener('click', formatCode);

    // ---- Keyboard shortcut ----
    document.addEventListener('keydown', (e) => {
        if ((e.ctrlKey || e.metaKey) && e.key === 'Enter') {
            e.preventDefault();
            runCode();
        } else if (e.shiftKey && e.altKey && (e.key === 'F' || e.key === 'f')) {
            e.preventDefault();
            formatCode();
        }
    });

    // ---- Clear ----
    clearBtn.addEventListener('click', () => {
        output.textContent = '';
    });

    // ---- Examples ----
    examplesSelect.addEventListener('change', () => {
        const key = examplesSelect.value;
        if (key && EXAMPLES[key]) {
            editor.value = EXAMPLES[key];
            updateLineNumbers();
            examplesSelect.value = '';
        }
    });

    // ---- Theme toggle ----
    themeToggle.addEventListener('click', () => {
        const current = document.documentElement.getAttribute('data-theme');
        document.documentElement.setAttribute('data-theme', current === 'light' ? '' : 'light');
        themeToggle.textContent = current === 'light' ? '◑' : '◐';
    });

    // ---- Restore saved code ----
    try {
        const saved = localStorage.getItem('glow_code');
        if (saved) {
            editor.value = saved;
            updateLineNumbers();
        }
    } catch (e) { /* ignore */ }

    // ---- Connect to local runtime or WASM ----
    async function initRuntime() {
        status.textContent = 'Connecting…';
        if (window.location.protocol === 'http:' || window.location.protocol === 'https:') {
            try {
                const resp = await fetch('/api/health');
                if (resp.ok) {
                    const info = await resp.json();
                    if (info && info.live) {
                        liveServer = true;
                        status.textContent = 'Ready (local runtime)';
                        return;
                    }
                }
            } catch (_) { /* try WASM next */ }
        }
        try {
            const script = document.createElement('script');
            script.src = '../../bin/glowlang.js';
            script.onload = () => {
                if (typeof Module !== 'undefined') {
                    glowModule = Module;
                    status.textContent = 'WASM loaded — Ready';
                }
            };
            script.onerror = () => {
                status.textContent = 'Offline — run `glowlang run examples/playground/server.glow`';
            };
            document.head.appendChild(script);
        } catch (e) {
            status.textContent = 'Offline';
        }
    }

    initRuntime();

    // ---- Gutter resize ----
    const gutter = document.getElementById('gutter');
    let isResizing = false;
    gutter.addEventListener('mousedown', (e) => {
        isResizing = true;
        document.body.style.cursor = 'col-resize';
        document.body.style.userSelect = 'none';
    });
    document.addEventListener('mousemove', (e) => {
        if (!isResizing) return;
        const workspace = document.getElementById('workspace');
        const rect = workspace.getBoundingClientRect();
        const pct = ((e.clientX - rect.left) / rect.width) * 100;
        const editorPanel = document.getElementById('editor-panel');
        const outputPanel = document.getElementById('output-panel');
        editorPanel.style.flex = 'none';
        editorPanel.style.width = pct + '%';
        outputPanel.style.flex = '1';
    });
    document.addEventListener('mouseup', () => {
        isResizing = false;
        document.body.style.cursor = '';
        document.body.style.userSelect = '';
    });
})();
