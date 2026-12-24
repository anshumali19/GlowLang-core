#!/usr/bin/env python3
"""Calls every built-in function and method with odd arguments.

For each function of each built-in module, and for each kind of value, it
writes one program of random calls: huge and negative numbers, nan, empty and
very long text, lists and dicts that contain themselves, buffers, tensors,
functions that throw. GlowLang must answer each call or raise an error. A
crash or undefined behaviour in C fails the run, and the call that caused it
is printed.

    make fuzz-builtins
    python3 tools/fuzz/builtins.py --glow bin/glowlang_ubsan --seed 1234
    python3 tools/fuzz/builtins.py --only '^math'        # only these targets

The programs run with module permissions: they can write only in their own
temporary folder, connect only to 127.0.0.1 and start no process.
"""

import argparse
import concurrent.futures
import os
import pathlib
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time

HELPERS = '''class C:
    func init(x):
        self.x = x
    end
end
func boom(...a):
    throw "boom"
end
func own_list():
    let l = [1]
    l.push(l)
    return l
end
func own_dict():
    let d = {"k": 1}
    d["d"] = d
    return d
end
func rope():
    let s = "ab"
    repeat 6 times:
        s = s + s + "\u00e9"
    end
    return s
end
func long_list():
    return [i for each i in range(3000)]
end
func gen():
    yield 1
    yield 2
end
func set_item(o, i, v):
    o[i] = v
    return o
end
func set_slice(o, a, b, v):
    o[a:b] = v
    return o
end
let inf = 1e308 * 10
let nan = inf - inf
let first = int(os.args[0])
let last = int(os.args[1])
'''

NUMBERS = ['0', '1', '-1', '2', '3', '4', '5', '7', '16', '100', '255', '65536', '65537',
           '2147483647', '2147483648', '-2147483648', '4294967296', '281474976710656',
           '4611686018427387904', '2**63', '2**100', '-(2**100)', '0.5', '-0.0', '1e300',
           'nan', 'inf', '-inf']
TEXTS = ['""', '"a"', '"\u00e9\u20ac\U0001f600"', 'chr(0) + "b"', '"x" * 5000', '"-1"', '"float32"',
         '"int32"', '"uint8"', '"%s%d{}"', '"t.txt"', '"(a|b)*c"', '"2026-12-23"', 'rope()']
OBJECTS = ['none', 'true', 'false', '[]', '[1, 2, 3]', '[65536, 65536]', '[0]', '[-1, 4]',
           '["a", "b"]', '[none]', '[[1, 2], [3]]', 'own_list()', 'long_list()', '{}', '{"a": 1}',
           '{"a": {"b": [1]}}', 'own_dict()', 'set([1, "a"])', 'tensor.zeros(4)',
           'tensor.ones(100)', 'tensor.reshape(tensor.zeros(4), [2, 2])', 'buffer("float32", 4)',
           'buffer("uint8", 3)', 'buffer("int32", 0)', 'buffer("float32", 3000)',
           'packed_int(3)', 'packed_float(3)', 'text_builder()', '"ab".encode("utf-8")',
           'lambda(x): x', 'lambda(a, b): 1', 'boom', 'len', 'C(1)', 'C', 'gen()',
           'threads.lock()', 'range(5)', 'date.now()']
VALUES = NUMBERS + TEXTS + OBJECTS
RECEIVERS = ['"a,b"', '""', '"\u00e9\u20ac\U0001f600"', 'rope()', '"x" * 5000', '[1, 2, 3]', '["b", "a"]',
             '[]', 'own_list()', 'long_list()', '{"a": 1}', '{}', 'own_dict()', 'set([1, 2])',
             'tensor.ones(4)', 'buffer("float32", 4)', 'buffer("uint8", 0)',
             'buffer("float32", 3000)', 'text_builder()', 'packed_int(4)', 'gen()',
             'threads.lock()', '1', '2**100', '1.5', 'C(1)', 'date.now()', '"ab".encode("utf-8")']
OPERATORS = ['+', '-', '*', '/', '//', '%', '**', '==', '<', 'in', '&', '|', '<<', '>>']
MODULES = ['tensor', 'math', 'json', 'hash', 'crypto', 're_native', 'date', 'sqlite', 'fs', 'os',
           'threads', 'http', 'net', 'net_fast', 'tcp', 'ssl', 'redis', 'pg', 'media', 'debug',
           'collision', 'ws_native', 'base64']
# These end the program, wait for ever, or belong to the inside of a worker.
SKIP = {'os.exit', 'os.sleep', 'os.chdir', 'os.read_stdin', 'input', 'ask', 'threads.join_all',
        '__glow_worker_take', '__glow_worker_give', '__glow_worker_call'}
KEYWORDS = set('''match case enum show print write when if eif otherwise else elif while until repeat
    times for every each in is from to func action can lambda yield with as gives let return true
    false and or not stop break skip continue try catch finally throw import class blueprint trait
    extends use spawn whenever choose option give back hand out using attempt always loop end def pass none'''.split())
# 2**(2**100) and 1 << 2147483647 are only slow: the answer has that many digits.
SLOW = re.compile(r'\*\* \((2147|4294|2814|4611|2\*\*|65536|65537|255)|<< \((2147|4294|2814|4611|2\*\*|65536|65537)')


def find_targets(glow, source):
    """The names of all built-in functions, and every word that could be a method's name."""
    with tempfile.TemporaryDirectory() as folder:
        listing = pathlib.Path(folder, 'list.glow')
        listing.write_text(''.join(
            f'try:\n    show "{m}", ",".join({m}.keys())\ncatch e:\nend\n' for m in MODULES))
        out = subprocess.run([glow, 'run', str(listing)], capture_output=True, text=True).stdout
    functions = [f'{line.split(" ", 1)[0]}.{name}' for line in out.splitlines()
                 for name in line.split(' ', 1)[1].split(',')]
    functions += sorted(set(re.findall(r'var_set\("([a-z_]\w*)", *native_func_new', source)))
    words = set(re.findall(r'"([a-z_][a-z_0-9]{1,18})"', source)) - KEYWORDS
    return [f for f in functions if f not in SKIP], sorted(words)


def arguments(rng, count, method):
    """Mostly the shape a call expects (an object, then numbers), sometimes anything."""
    kind = rng.random()
    if kind < 0.3:
        return [rng.choice(VALUES) for _ in range(count)]
    if kind < 0.65:
        args = [rng.choice(NUMBERS if i or method else OBJECTS) for i in range(count)]
        if count > 3 and rng.random() < 0.4:
            args[3] = rng.choice(OBJECTS)
        return args
    return [rng.choice(TEXTS if kind < 0.8 else OBJECTS if kind < 0.9 else NUMBERS)
            for _ in range(count)]


def write_calls(target, words, count, seed):
    rng = random.Random(f'{seed} {target}')
    calls = []
    if target not in RECEIVERS:
        for _ in range(count):
            n = rng.choices(range(7), [1, 6, 8, 8, 5, 2, 3])[0]
            calls.append(f'{target}({", ".join(arguments(rng, n, False))})')
    else:
        for word in words:
            for _ in range(max(1, count // 500)):
                n = rng.choices(range(4), [2, 5, 3, 1])[0]
                calls.append(f'({target}).{word}({", ".join(arguments(rng, n, True))})')
        for _ in range(count // 8):
            a, b, c = (rng.choice(VALUES) for _ in range(3))
            op = rng.choice(OPERATORS)
            calls.append(rng.choice([
                f'({target})[{a}]', f'({target})[{a}:{b}]', f'({target}) {op} ({a})',
                f'({a}) {op} ({target})', f'set_item({target}, {a}, {b})',
                f'set_slice({target}, {a}, {b}, {c})']))
    return [c for c in calls if not SLOW.search(c)]


def run(glow, folder, first, last, seconds):
    """Runs the calls numbered first to last - 1; returns (crashed, stderr)."""
    work = folder / 'work'
    env = dict(os.environ, HOME=str(folder), UBSAN_OPTIONS='print_stacktrace=1',
               ASAN_OPTIONS='allocator_may_return_null=1:detect_leaks=0:max_allocation_size_mb=1000')
    command = ['timeout', '-k', '2', str(seconds), glow, 'run', '--allow', 'read:/', '--allow',
               f'write:{work}', '--allow', 'env:*', '--allow', 'net:127.0.0.1', '--allow',
               'listen', '../calls.glow', str(first), str(last)]
    done = subprocess.run(command, cwd=work, env=env, stdin=subprocess.DEVNULL,
                          stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    text = done.stderr.decode('utf-8', 'replace')
    # 124 and 137: out of time. That, or asking for more memory than there is
    # (a long list times 65536), is not a crash.
    stopped = done.returncode in (0, 124, 137) or 'Fatal: out of memory' in text
    crashed = not stopped or 'ERROR: AddressSanitizer' in text
    return crashed, text


def fuzz(glow, target, calls, seconds):
    """Returns the problems found in one target's calls."""
    folder = pathlib.Path(tempfile.mkdtemp(prefix='fuzz-builtins-'))
    try:
        (folder / 'work').mkdir()
        (folder / 'work' / 't.txt').write_text('hello')
        (folder / 'calls.glow').write_text(HELPERS + ''.join(
            f'when first <= {i} and {i} < last:\n    try:\n        let r = {call}\n'
            f'        when type(r) != "generator":\n            len(str(r))\n        end\n'
            f'    catch e:\n        str(e)\n    end\nend\n' for i, call in enumerate(calls)),
            encoding='utf-8')
        first, last = 0, len(calls)
        crashed, text = run(glow, folder, first, last, seconds)
        problems = sorted(set(re.findall(r'(\S+:\d+:\d+: runtime error: .*)', text)))
        while crashed and last - first > 1:
            middle = (first + last) // 2
            for half in ((first, middle), (middle, last)):
                failed, half_text = run(glow, folder, *half, seconds)
                if failed:
                    (first, last), text = half, half_text
                    break
            else:
                break       # it needs calls from both halves
        if crashed:
            what = calls[first] if last - first == 1 else f'calls {first} to {last - 1}'
            problems.append(f'crash in {what}\n{text.split("Shadow bytes")[0][-3000:]}')
        return [f'{target}: {p}' for p in problems]
    finally:
        shutil.rmtree(folder, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description='Call every built-in with odd arguments.')
    parser.add_argument('--glow', default='bin/glowlang_ubsan', help='a build with -fsanitize=address,undefined')
    parser.add_argument('--seed', type=int, default=int(time.time()))
    parser.add_argument('--calls', type=int, default=1000, help='calls per function')
    parser.add_argument('--seconds', type=int, default=60, help='time limit per target')
    parser.add_argument('--only', default='', help='regular expression: fuzz only these targets')
    args = parser.parse_args()
    glow = os.path.abspath(args.glow)
    root = pathlib.Path(__file__).resolve().parents[2]
    source = ''.join(p.read_text(encoding='utf-8', errors='replace')
                     for p in sorted((root / 'src').glob('*.[cy]')))
    functions, words = find_targets(glow, source)
    targets = [t for t in functions + RECEIVERS if re.search(args.only, t)]
    if len(functions) < 100 or not targets:
        sys.exit(f'fuzz-builtins: found only {len(functions)} functions and {len(targets)} targets')
    print(f'fuzz-builtins: {len(targets)} targets, seed {args.seed}', flush=True)
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        jobs = [pool.submit(fuzz, glow, t, write_calls(t, words, args.calls, args.seed), args.seconds)
                for t in targets]
        for job in jobs:
            for problem in job.result():
                failed += 1
                print(problem, flush=True)
    print(f'fuzz-builtins: {failed} problems')
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
