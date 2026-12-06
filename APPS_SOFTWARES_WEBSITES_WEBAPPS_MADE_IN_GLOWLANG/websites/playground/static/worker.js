// Web Worker for the static Studio: runs GlowLang compiled to WebAssembly
// (make wasm) in the visitor's browser. A message {id, op, code} gets a reply
// with the same fields the server's /api/<op> route sends.
importScripts('glowlang.js');

const FILE = '/playground.glow';
const wasm = WebAssembly.compileStreaming(fetch('glowlang.wasm'));
const helpers = Promise.all(['parsers.glow', 'static_api.glow'].map(f => fetch(f).then(r => r.text())));

// A fresh instance per call: callMain ends the runtime, and nothing is left
// over from the last program. The compiled module is reused, so this is quick.
async function glow(args, files) {
  const [mod, [parsers, api]] = await Promise.all([wasm, helpers]);
  let stdout = '', stderr = '';
  const m = await GlowLang({
    print: s => { stdout += s + '\n'; },
    printErr: s => { stderr += s + '\n'; },
    instantiateWasm: (imports, done) => {
      WebAssembly.instantiate(mod, imports).then(inst => done(inst, mod));
      return {};
    },
  });
  m.FS.writeFile('/parsers.glow', parsers);
  m.FS.writeFile('/static_api.glow', api);
  for (const name in files) m.FS.writeFile(name, files[name]);
  const t0 = performance.now();
  let code;
  try { code = m.callMain(args); }
  catch (e) {
    // os.exit() ends the program with an ExitStatus exception.
    if (typeof e.status === 'number') code = e.status;
    else { stderr += String(e) + '\n'; code = 1; }
  }
  return { code, stdout, stderr, ms: Math.round(performance.now() - t0) };
}

const clean = s => s.replace(/\x1b\[[0-9;]*m/g, '').split(FILE).join('playground.glow');

// static_api.glow runs the server's GlowLang parsers and formatter on text.
async function staticApi(op, text) {
  const r = await glow(['run', '/static_api.glow', op, '/input.txt'], { '/input.txt': text });
  if (r.code !== 0) throw new Error(clean(r.stderr));
  return r.stdout;
}

const ops = {
  async run(code) {
    const r = await glow(['run', FILE], { [FILE]: code });
    return { ok: r.code === 0, code: r.code, timed_out: false, stdout: r.stdout, stderr: clean(r.stderr), elapsed_ms: r.ms };
  },
  async check(code) {
    const r = await glow(['check', FILE], { [FILE]: code });
    const diagnostics = r.code === 0 ? [] : [JSON.parse(await staticApi('check', r.stderr))];
    return { ok: r.code === 0, diagnostics };
  },
  async fmt(code) {
    const done = await staticApi('fmt', code);
    const r = await glow(['check', FILE], { [FILE]: done });
    if (r.code !== 0) return { ok: false, code, stderr: "does not pass 'glowlang check' when formatted" };
    return { ok: true, code: done, stderr: '' };
  },
  async bytecode(code) {
    const chk = await glow(['check', FILE], { [FILE]: code });
    if (chk.code !== 0) return { ok: false, blocks: [], stderr: clean(chk.stderr), elapsed_ms: 0 };
    const r = await glow(['--dump-bc', FILE], { [FILE]: code });
    const blocks = JSON.parse(await staticApi('bytecode', r.stdout));
    return { ok: r.code === 0, blocks, raw: r.stdout, stderr: clean(r.stderr), elapsed_ms: r.ms };
  },
  async profile(code) {
    const r = await glow(['profile', FILE], { [FILE]: code });
    const report = clean(r.stdout + '\n' + r.stderr).trim();
    const p = JSON.parse(await staticApi('profile', report));
    return { ok: r.code === 0, functions: p.functions, hotspots: p.hotspots, report, stderr: clean(r.stderr), elapsed_ms: r.ms };
  },
};

onmessage = async e => {
  const { id, op, code } = e.data;
  try { postMessage({ id, ...(await ops[op](code)) }); }
  catch (err) { postMessage({ id, ok: false, error: String(err && err.message || err) }); }
};
