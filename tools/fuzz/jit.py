#!/usr/bin/env python3
"""Runs random programs compiled and interpreted; the output must be the same.

Each program has functions with loops that mix whole numbers, numbers with a
fraction, texts, bools, none, lists, dicts, buffers, objects, methods and small
functions. They are called many times: first with values of the usual kinds, so
that the JIT compiles them for these, and then with surprises. The build
under test makes the fast copy of a loop at once (LOOP_HOT_ROUNDS=1), so that
short programs reach it. A third of the programs also run with a garbage
collection after every 64 KB of allocation, which checks the heap each time.

One in ten has a function with 80 to 400 more statements, so that the
compiler's arrays grow while it works.

A program that crashes, or whose outputs differ, is saved as
fuzz-jit-SEED.glow, with every line removed that is not needed to show it.

    make fuzz-jit                                    # one minute
    make fuzz-jit JIT_SECONDS=3600
    python3 tools/fuzz/jit.py --seed 1234 --count 1  # one program again
"""

import argparse
import concurrent.futures
import os
import random
import subprocess
import sys
import tempfile
import time

INTS = ["0", "1", "2", "3", "-1", "-7", "50", "255", "65536", "2147483647", "2147483648"]
BIG = ["140737488355327", "140737488355328", "(-140737488355328)", "(-140737488355328)", "9007199254740993", "10 ** 20"]
FLOATS = ["0.5", "1.5", "-2.25", "0.1", "2.0", "3.125"]
ODD_FLOATS = ["9007199254740991.5", "9007199254740990.0", "3e15", "1e18", "9.3e18", "1e300", "1e-300", "-0.0", "INF", "NAN", "NAN", "140737488355327.5"]
TEXTS = ['""', '"a"', '"b"', '"z"', '"0"', '" "', '"ab"', '"az"', '"é"', '"a b-c 09"', '"éabcdé"', "ROPE", "ZERO"]
BOOLS = ["true", "false"]
OTHER = ["none", "[1, 2]", '{"k": 1}', "C0", "bump"]
KINDS = ["int", "float", "text", "bool"]
FIELDS = ["a", "b", "c"]


class Gen:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.odd = self.r.choice([0, 0, 0.01, 0.05])   # how often a value of another kind is used
        self.lines = []

    def pick(self, *weighted):
        """Calls one of (weight, function)."""
        return self.r.choices([f for _, f in weighted], [w for w, _ in weighted])[0]()

    def put(self, ind, *lines):
        self.lines += ["    " * ind + line for line in lines]

    def literal(self, kind):
        r = self.r
        if kind == "int":
            return r.choice(BIG if r.random() < 0.05 else INTS)
        if kind == "float":
            return r.choice(ODD_FLOATS if r.random() < 0.08 else FLOATS)
        return r.choice({"text": TEXTS, "bool": BOOLS, "other": OTHER}[kind])

    # -- expressions ---------------------------------------------------------
    def expr(self, kind, depth=0):
        r = self.r
        if r.random() < self.odd:
            kind = r.choice(KINDS + ["other"])
        if kind == "other":
            return self.literal(kind)
        if depth > 2:
            return self.atom(kind)
        return getattr(self, kind)(depth + 1)

    def atom(self, kind):
        r = self.r
        names = self.names[kind]
        k = r.random()
        if names and k < 0.6:
            return r.choice(names)
        if k < 0.75:
            return f"{self.obj()}.{self.field[kind]}"
        return self.literal(kind) if k > 0.85 else self.element(kind)

    def element(self, kind):
        return {"int": lambda: f"xs[{self.index()}]", "float": lambda: f"ys[{self.index()}]",
                "text": lambda: f"{self.r.choice(['ts', 'ts', 's', 'c', 'p.c', 'l'])}[{self.index()}]",
                "bool": lambda: f"gs[{self.index()}]"}[kind]()

    def index(self):
        r = self.r
        i = r.choice(self.names["int"])
        return r.choice([f"{i} % 6", f"{i} % 6", f"({i} + 1) % 5", "0", "-1"]) if r.random() < 0.995 else i

    def obj(self):
        r = self.r
        return r.choice(["p", "p", "q", "os[" + self.index() + "]", "p.o"]) if r.random() < 0.98 else r.choice(["s", "n"])

    def int(self, d):
        e = lambda: self.expr("int", d)
        r = self.r
        return self.pick(
            (30, lambda: self.atom("int")),
            (3, lambda: "D.n"),
            (30, lambda: f"({e()} {r.choice('+-')} {e()})"),
            (6, lambda: f"({e()} * {r.choice(['2', '3', '-1', '7'])})"),
            (10, lambda: f"({e()} {r.choice(['%', '//'])} {r.choice(['2', '3', '7', '8', '-3', '-1', '64', '1000003', f'({e()} % 5 + 1)'])})"),
            (6, lambda: f"({e()} {r.choice('&|^')} {e()})"),
            (3, lambda: f"({e()} {r.choice(['<<', '>>'])} {r.choice(['1', '3', '16', f'({e()} % 9)', f'({e()} & 63)'])})"),
            (3, lambda: f"(-{e()})"),
            (3, lambda: f"(~{e()})"),
            (4, lambda: f"{r.choice(['down', 'steps', 'even', 'three'])}({e()} % 30, {e()})"),
            (3, lambda: f"typed({e()}, {self.expr('float', 2)})"),
            (6, lambda: f"len({r.choice(['s', 'c', 'xs', 'ts', 'd'])})"),
            (6, lambda: f"{r.choice(['min', 'max', 'math.min', 'math.max'])}({e()}, {e()})"),
            (3, lambda: f"{r.choice(['abs', 'math.abs'])}({e()})"),
            (5, lambda: f'(d[{self.expr("text", d)}] ?? {r.choice(INTS)})'),
            (8, lambda: f'(d[{e()} % {r.choice(["3", "6"])}] ?? {r.choice(INTS)})'),
            (5, lambda: f'(d.{r.choice("abc")} ?? {r.choice(INTS)})'),
            (4, lambda: f"b[{self.index()}]"),
            (3, lambda: f"int({self.expr('float', 2)} % 1000)"),
            (6, lambda: f"{r.choice(['int', 'floor', 'ceil', 'round', 'math.floor', 'math.ceil', 'math.round'])}({self.expr(r.choice(['float', 'float', 'int']), d)})"),
            (6, lambda: f"ord({self.expr('text', d)})"),
            (8, lambda: f"{r.choice(['h0', 'h1'])}({e()}, {e()})"),
            (6, lambda: f"{r.choice(['w0', 'w1', 'GW'])}({e()}, {e()})"),
            (6, lambda: f"{self.obj()}.{r.choice(['get', 'add', 'move'])}({e()})"))

    def float(self, d):
        e = lambda: self.expr(self.r.choice(["float", "float", "int"]), d)
        r = self.r
        return self.pick(
            (30, lambda: self.atom("float")),
            (35, lambda: f"({e()} {r.choice('+-')} {self.expr('float', d)})"),
            (10, lambda: f"({self.expr('float', d)} * {r.choice(['0.5', '-1', '1.25'])})"),
            (8, lambda: f"({e()} / {r.choice(['2', '3.0', '0.5', '7', self.atom('float')])})"),
            (4, lambda: f"(-{e()})"),
            (6, lambda: f"{r.choice(['min', 'max', 'math.min', 'math.max'])}({e()}, {e()})"),
            (3, lambda: f"{r.choice(['abs', 'math.abs'])}({e()})"),
            (6, lambda: f"math.sqrt({e()})"),
            (6, lambda: f"math.{r.choice(['sin', 'cos', 'tan', 'exp', 'log'])}({e()})"),
            (6, lambda: f"float({e()})"),
            (4, lambda: r.choice(["math.pi", "math.e", "D.f", "D.n"])),
            (2, lambda: f"({e()} * {r.choice(['1e15', '94906267.0', '4.5e15', '1.5e18', '1e19'])})"),
            (6, lambda: f"h2({e()}, {e()})"))

    def atom_name(self):
        return self.r.choice(self.names[self.r.choice(KINDS)])

    def text(self, d):
        r = self.r
        e = lambda: self.expr("text", d)
        return self.pick(
            (45, lambda: self.atom("text")),
            (15, lambda: self.literal("text")),
            (8, lambda: f"({e()} + {e()})[{r.choice(['0:4', '1:3', '-3:'])}]"),
            (6, lambda: f"str({self.expr(r.choice(KINDS), 2)})"),
            (5, lambda: f"{e()}.{r.choice(['upper', 'trim'])}()"),
            (6, lambda: f"chr({self.expr('int', d)} % {r.choice(['128', '90', '300'])})"),
            (8, lambda: f"h3({e()}, {e()})"),
            (8, lambda: 'f"' + "".join("{%s}%s" % (self.atom_name(), r.choice(["", "-", ", "])) for _ in range(r.choice([1, 2, 3, 5, 20]))) + '"'),
            (4, lambda: "(" + " + ".join(['"="'] + [self.atom_name() for _ in range(r.choice([2, 3, 5, 20]))]) + ")"))

    def bool(self, d):
        r = self.r
        k = r.choice(["int", "int", "int", "float", "text", "bool"])
        same = r.choice([k, k, k, r.choice(KINDS)])
        c = lambda: self.expr("bool", d)
        any_kind = lambda: r.choice([f"zs[{self.index()}]", f"zs[{self.index()}]", self.atom(r.choice(KINDS))])
        order = ["==", "!="] if "bool" in (k, same) or (k == "text") != (same == "text") else ["==", "!=", "<", ">", "<=", ">="]
        return self.pick(
            (60, lambda: f"({self.expr(k, d)} {r.choice(order)} {self.expr(same, d)})"),
            (15, lambda: self.atom("bool")),
            (6, lambda: f"({r.choice(['c', 'p.c', self.element('text')])} {r.choice(['==', '!=', '<', '>='])} {r.choice(TEXTS[1:8])})"),
            (6, lambda: f"({any_kind()} {r.choice(['==', '!='])} {any_kind()})"),
            (6, lambda: f"({r.choice([any_kind(), any_kind(), 'q', 'p.o'])} {r.choice(['==', '!='])} none)"),
            (6, lambda: f"same({any_kind()}, {any_kind()})"),
            (8, lambda: f"(not {self.condition(d)})"),
            (12, lambda: f"({c()} {r.choice(['and', 'or'])} {c()})"),
            (4, lambda: f"({self.expr('text', d)} in {r.choice(['ts', 's', 'd'])})"),
            (4, lambda: f"({self.expr('int', d)} % {r.choice(['4', '1030'])} in d)"))

    def condition(self, d=0):
        """A bool, or any other value used as one."""
        if self.r.random() < 0.15:
            return f"zs[{self.index()}]"
        return self.expr("bool" if self.r.random() < 0.8 else self.r.choice(KINDS), d)

    # -- statements ----------------------------------------------------------
    def whole(self, d=0):
        """A whole number to keep. A text that got here by surprise raises an error
        instead of doubling in every round, and no number grows without end."""
        return f"{self.expr('int', d)} % {self.r.choice(['7', '50', '100003', '100003', '562949953421312'])}"

    def assign(self, ind):
        r = self.r
        kind = r.choice(["int", "int", "int", "float", "float", "text", "text", "bool"])
        value = self.whole() if kind == "int" else self.expr(kind)
        self.put(ind, f"{r.choice(self.sets[kind])} = {value}")

    def store(self, ind):
        r = self.r
        kind = r.choice(KINDS)
        e = self.whole(1) if kind == "int" else self.expr(kind, 1)
        self.put(ind, r.choice([
            f"{self.obj()}.{self.field[kind]} = {e}",
            f"{self.obj()}.{self.field[kind]} = {e}",
            f"{dict(zip(KINDS, ['xs', 'ys', 'ts', 'gs']))[kind]}[{self.index()}] = {e}",
            f"d[{self.expr('text', 2)}] = {self.whole(2)}",
            f"d[{self.expr('int', 2)} % {r.choice(['3', '6'])}] = {self.whole(2)}",
            f'd.remove("{r.choice("abc")}")',
            r.choice([f"math.sqrt = {'SQRT' if r.random() < 0.9 else r.choice(['math.floor', 'bump'])}", f"math.sin = {'SIN' if r.random() < 0.9 else r.choice(['math.cos', 'bump'])}"]),
            r.choice(["D.f = 0.5", "D.f = 1.5", "D.n = 4", f"D.n = {self.whole(2)}", 'D.remove("g")', f"D[{self.expr('text', 2)}] = 3", 'D = {"n": 3, "f": 1.5}', 'D = {"f": 1.5, "n": 3, "g": 1.5}']),
            f"b[{self.index()}] = {self.expr('int', 2)} % 1000",
            f"q = {r.choice(['p', 'os[' + self.index() + ']', 'q.o'])}",
            f"l = {r.choice(['ts', 's', 'ts', 'xs', self.expr('text', 2)])}",
            f"{self.obj()}.o = {r.choice(['p', 'q', 'p', 'q', 'none'])}",
            r.choice([f"{r.choice(['w0', 'w1', 'GW'])} = {r.choice(['h0', 'h1', 'max', 'FV[n % 5]', 'lambda(u, v): u - v'])}", f"n = {self.whole(2)}", f"m = {self.whole(2)}"]),
            f"{self.obj()}.put({self.whole(2)})", f"{self.obj()}.move({self.whole(2)})"]))

    def when(self, ind, depth):
        self.put(ind, f"when {self.condition()}:")
        self.block(ind + 1, depth + 1, 2)
        if self.r.random() < 0.4:
            self.put(ind, "otherwise:")
            self.block(ind + 1, depth + 1, 2)
        self.put(ind, "end")

    def turn(self):
        """After some rounds, a surprise in the middle of the loop."""
        r = self.r
        kind = r.choice(KINDS)
        place = r.choice([f"{self.r.choice(self.sets[kind])}", f"{r.choice(['p', 'q'])}.{self.field[kind]}",
                          f"{dict(zip(KINDS, ['xs', 'ys', 'ts', 'gs']))[kind]}[{r.randrange(6)}]"])
        return [f"when {r.choice(self.names['int'])} == {r.choice(['3', '17', '25'])}:",
                f"    {place} = {self.surprise(kind)}", "end"]

    def rare(self, ind):
        r = self.r
        lines = r.choice([
            [f"when {self.condition()}:", "    " + r.choice(["stop", "skip", "return [n, x, c, g]"]), "end"],
            [f"when len(xs) < 40:", f"    xs.append({self.whole(2)})", "end"],
            ["when len(ts) > 6:", "    ts.pop()", "end"],
            ["try:", f"    n = {self.whole()}", f"    when {self.condition()}:", '        throw "t"', "    end",
             "catch e:", "    c = str(e)[0:9]", "end"],
            ["for each [u, v] in [[n, 1], [m, 2], [3, n]]:", f"    m = (m + u * 3 - v) % {r.choice(['50', '100003'])}", "end"],
            [f"for each u, v in {r.choice(['xs', 'd'])}:", "    n = (n + v) % 1000", "    c = str(u)", "end"],
            ["try:", f"    for each u, v in steps(n % 7, {r.choice(['-1', 'm % 7'])}):", "        n = (n * 3 + u * v) % 1000",
             f"        when {self.condition()}:", "            stop", "        end", "    end", "catch e:", "    c = str(e)[0:9]", "end"],
            [f"let w = [n, {self.expr('int', 2)}, m]", f"w[{r.choice('012')}] = {self.expr('int', 2)}", f"m = (w[{r.choice('012')}] + w[1] - len(w)) % 1000"],
            ["n = add_all(n % 20)"],
            *[self.turn()] * 6,
            [f"m = sum([v % 9 for each v in xs when {self.expr('bool', 2)}])"],
            [f"n = (lambda(v): v + m)({self.whole(2)}) % 100003"],
            [f"GN = {self.expr('int')} % 1000", f"GT = {self.expr('text', 2)}"],
            [f"c = c + {self.literal('text')}", "when len(c) > 300:", '    c = ""', "end"],
            [f"c = {self.atom('text')}", f"c = c + {self.element('text')}", f"c = {self.literal('text')} + c"]])
        self.put(ind, *lines)

    def crowd(self, ind):
        """Many values at once: more than there are CPU registers, or than a fast loop can have."""
        r = self.r
        terms = [f"{r.choice(self.names['int'])} % {r.randint(2, 99)}" for _ in range(r.choice([6, 12, 24]))]
        self.put(ind, f"n = ({' + '.join(terms)}) % 1000", f"g = same({self.expr('bool', 2)}, {self.atom('bool')})")

    def block(self, ind, depth, most):
        for _ in range(self.r.randint(1, most)):
            self.pick((50, lambda: self.assign(ind)), (22, lambda: self.store(ind)),
                      (20, lambda: self.when(ind, depth) if depth < 3 else self.assign(ind)),
                      (8, lambda: self.rare(ind)), (4, lambda: self.crowd(ind)),
                      (7, lambda: self.loop(ind, depth) if depth < 2 else self.assign(ind)))

    def loop(self, ind, depth):
        r = self.r
        self.loops += 1
        i = f"i{self.loops}"
        rounds = r.choice([30, 60]) if depth == 0 else r.choice([1, 3, 8])
        kept = {k: list(v) for k, v in self.names.items()}
        kind = r.random()
        last = []
        if kind < 0.5:
            end = r.choice([str(rounds), str(rounds), "len(s)", "len(xs)"])
            self.put(ind, f"let {i} = 0", f"while {i} < {end}{r.choice(['', '', '', ' and n != 77'])}:")
            self.names["int"] += [i, i]
            if r.random() < 0.5:
                self.put(ind + 1, f"{i} = {i} + 1")
            else:   # where a `skip` does not pass it by
                last = [f"{i} = {i} + 1"]
        elif kind < 0.75:
            self.put(ind, f"every {i} from 0 to {rounds}:")
            self.names["int"] += [i, i]
        else:
            over, of = r.choice([*[(f"range({r.choice([rounds, 'len(s)', f'0, {rounds}, 3', f'{rounds}, 0, -1', 'n % 40', 'm % 50, 9, -2'])})", "int")] * 4, ("xs + xs", "int"), ("xs", "int"), ("ys", "float"), ("ts + ts", "text"), ("s", "text"), ("gs", "bool")])
            at = f"{i}_at" if r.random() < 0.3 else ""
            self.put(ind, f"for each {at and at + ', '}{i} in {over}:")
            self.names["int"] += [at, at] if at else []
            self.names[of] += [i, i]
        start = len(self.lines)
        self.block(ind + 1, depth + 1, r.choice([1, 2, 5]))
        if last:
            self.lines[start:] = [line.replace("skip", "m = m + 1") for line in self.lines[start:]]
        self.put(ind + 1, *last)
        # Numbers may not grow without end, and a text not either.
        self.put(ind + 1, "when abs(x) > 1000000:", "    x = 0.5", "end")
        self.put(ind, "end")
        self.names = kept

    # -- the program ---------------------------------------------------------
    def surprise(self, kind):
        """An unusual value where one of this kind is expected: another kind, or a limit of its own."""
        r = self.r
        if r.random() < 0.5:
            return self.literal(r.choice(KINDS + ["other"]))
        return r.choice({"int": BIG, "float": ODD_FLOATS, "text": ["ROPE", "ZERO", '"é"', '"éabcdé"', '""', '"ab"', "ROPE + str(GN)"], "bool": BOOLS}[kind])

    def call(self, k, surprises):
        """A call of fK; that many of its arguments, list items and fields are surprises."""
        r = self.r
        long = [t for t in TEXTS if len(t) > 6 or t in ("ROPE", "ZERO")]
        lists = [KINDS] + [[kind] * 6 for kind in KINDS] + [KINDS] * 6   # the arguments, the lists, the fields of the objects
        values = [[self.literal(kind) for kind in kinds] for kinds in lists]
        values[0][2] = r.choice(long)
        for v in values[3], *values[5:]:   # some texts made by this call, not literals
            v[2] = v[2] if r.random() < 0.7 else f"str(GN) + {v[2]}"
        for _ in range(surprises):
            at = r.randrange(len(lists))
            n = r.randrange(len(lists[at]))
            values[at][n] = self.surprise(lists[at][n])
        objects = [f"C0({', '.join(v)})" for v in values[5:]]
        if surprises and r.random() < 0.4:
            objects[r.randrange(6)] = r.choice(["C1(1, 0.5, \"a\", true)", "C2(1, 0.5, \"a\", true)", self.literal(r.choice(KINDS + ["other"]))])
        lists = [f"[{', '.join(v)}]" for v in values[1:5]]
        if r.random() < 0.3:   # what has lived through collections
            objects[0:2] = ["OLD[0]", "OLD[1]"]
            lists[2] = "OLD_TS"
        mixed = [self.literal(r.choice(KINDS + ["other"])) for _ in range(6)]
        return f"run(f{k}, [{', '.join(values[0])}], {', '.join(lists)}, [{', '.join(mixed)}], [{', '.join(objects)}])"

    def small(self, name, kind):
        """A function that can be written into a loop. Without u * v, which can be a text of 2 GB."""
        r = self.r
        self.put(0, f"func {name}(u, v):")
        value = {"int": lambda: f"(u {r.choice(['+', '-', '&', '%'])} {r.choice(['v', '3', '7'])})",
                 "float": lambda: f"(u {r.choice(['+ v', '- v', '- 0.5', '* 0.5'])}) / 2",
                 "text": lambda: r.choice(["u", "v", "(u + v)[0:5]"])}[kind]
        if r.random() < 0.6:
            self.put(1, f"when u {r.choice(['<', '>', '==', '!='])} v:", f"    return {value()}", "end")
        self.put(1, f"return {value()}")
        self.put(0, "end")

    def calls(self):
        """Functions that call themselves or each other, last of all or not, one
        with declared types, one whose variable a lambda changes, and one with a
        list that never leaves it."""
        r = self.r
        self.put(0, "func down(u, v):", "    when u < 1:", "        return v", "    end",
                 f"    return down(u - 1, v {r.choice(['+ u', '- 1', '+ 0.5'])})", "end",
                 "func steps(u, v):", "    when u < 2:", "        return u", "    end",
                 f"    return steps(u - 1, v) {r.choice(['+ 1', '- u', '+ v % 7'])}", "end",
                 # Its first test may let a caller do without the call.
                 "func first(u, v):", f"    when {r.choice(['u', 'u', 'v'])} {r.choice(['<', '>', '<=', '>=', '==', '!='])} {r.choice([0, 1, 2, 5, -3, 32767, -32768])}:",
                 f"        return {r.choice(['u', 'v', '7', '-1'])}", "    end", "    when v < 1:", "        return u", "    end",
                 f"    return first(u {r.choice(['- 1', '+ 1', '/ 2'])}, v - 1) + 1", "end",
                 "func even(u, v):", "    when u < 1:", "        return v % 5", "    end", "    return odd(u - 1, v)", "end",
                 "func odd(u, v):", "    when u < 1:", "        return -1", "    end", "    return even(u - 1, v)", "end",
                 "func typed(u: int, v: float) -> int:", f"    let w: int = u {r.choice(['+', '-', '*'])} 3",
                 "    when v > 1.0:", "        return w", "    end", "    return u", "end",
                 "func steps(u, v):", "    every k from 0 to u:", "        when k == v:", '            throw "at " + str(k)', "        end",
                 "        yield k * 5 + v", "    end", "end",
                 "func add_all(u):", "    let total = 0", "    let add = lambda(v):", "        total = total + v",
                 "        return total", "    end", "    every k from 0 to u:", "        add(k)", "        total = total + 1", "    end", "    return total", "end",
                 "func three(u, v):", "    let w = [u, v, 3]", f"    w[{r.randrange(3)}] = {r.choice(['u + v', '7', 'v'])}",
                 f"    return w[{r.randrange(3)}] + w[{r.randrange(3)}] * len(w)", "end")

    def blueprint(self, k):
        r = self.r
        fields = FIELDS + ["g"]
        r.shuffle(fields)
        parent = f" extends C{k - 1}" if k and r.random() < 0.4 else ""
        self.put(0, f"class C{k}{parent}:")
        self.put(1, "func init(a, b, c, g):")
        for n in range(r.choice([0, 0, 9])):   # so that a field is not at the same place in every class
            self.put(2, f"self.e{n} = {n}")
        for f in fields:
            self.put(2, f"self.{f} = {f}")
        self.put(2, "self.o = self")
        self.put(1, "end")
        for name, body in (("get", f"return v + {k}"), ("add", f"return self.a {r.choice('+-')} v"),
                           ("put", r.choice(["self.a = v", "self.b = v / 2", f"self.a = v % {k + 5}"]))):
            if not parent or r.random() < 0.6:
                self.put(1, f"func {name}(v):", "    " + body, "end")
        # Its first test may let a caller do without the call.
        if not parent or r.random() < 0.6:
            self.put(1, "func deep(v):", f"    when v {r.choice(['<', '>', '<=', '>=', '==', '!='])} {r.randint(-1, 5)}:", f"        return {r.choice(['v', '7', '-1'])}", "    end",
                     "    when v < -3:", "        return 0", "    end", f"    return self.deep(v - 1) + {r.choice(['1', 'v'])}", "end")
        # Writes fields, and may then meet something it cannot do.
        if not parent or r.random() < 0.6:
            small = lambda: r.choice(["v", str(r.randint(-3, 9))])   # so that no field doubles in every round
            e = lambda: r.choice(["self.a", "self.b", "v", "self.o.a", str(r.randint(-3, 9))])
            self.put(1, "func move(v):")
            for _ in range(r.randint(1, 4)):
                line = r.choice([f"self.a = {e()} {r.choice('+-')} {small()}", f"self.a = {e()} * {e()} % 1000", f"self.b = {e()} {r.choice('+-/')} {small()}", f"self.o.a = {e()}", "self.g = v > self.a", "self.a = v * 2 ** 44", f"self.b = {r.choice(['none', '2 ** 47', 'self.c', 'self.a'])}"])
                self.put(2, *([f"when {e()} {r.choice(['<', '>', '=='])} {e()}:", "    " + line, "end"] if r.random() < 0.4 else [line]))
            self.put(1, f"    return {r.choice(['v', 'self.a', 'self.a + v'])}", "end")
        self.put(1, "func all():", "    return [self.a, self.b, self.c, self.g]", "end")
        self.put(0, "end")

    def methods(self, k):
        """A short loop that calls methods, in which a field gets a value of
        another kind, or a number close to where another way of counting starts."""
        r = self.r
        self.put(0, f"func m{k}(p, q, n, at, odd):", "    let t = 0", "    let i = 0", "    try:", "        while i < n:", "            i = i + 1")
        self.put(3, "when i == at:", f"    {r.choice('pq')}.{r.choice('abb')} = odd", "end")
        for _ in range(r.randint(1, 2)):
            call = f"{r.choice('ppq')}.{r.choice(['move', 'move', 'put', 'get', 'add', 'deep'])}({r.choice(['i % 7', '1', '2 - i % 5', '0.5', 't % 9'])})"
            self.put(3, r.choice([call, f"t = (t + {call}) % 1000"]) if ".put" not in call else call)
        self.put(2, "end")
        self.put(1, "catch e:", '    show "error", e', "end", "show i, t, p.all(), q.all()")
        self.put(0, "end")
        for _ in range(6):
            p, q = (f"C{r.choice([0, 0, 0, 1, 2])}({r.choice(INTS)}, {r.choice(FLOATS)}, \"a\", true)" for _ in "pq")
            odd = r.choice(['"x"', "none", "true", "[1]", "0", "0.5"] + BIG + ODD_FLOATS)
            self.put(0, f"let mp = {p}", f"m{k}(mp, {r.choice(['mp', q, q])}, 12000, {r.choice([0, 11990, 11500])}, {odd})")

    def function(self, k):
        r = self.r
        self.loops = 0
        self.field = {"int": "a", "float": "b", "text": "c", "bool": "g"}
        self.names = {"int": ["n", "m", "n"], "float": ["x", "y"], "text": ["c", "s"], "bool": ["g"]}
        self.sets = {"int": ["n", "m"], "float": ["x", "y"], "text": ["c"], "bool": ["g"]}
        if r.random() < 0.3:
            self.names["int"].append("GN"), self.sets["int"].append("GN")
            self.names["text"].append("GT"), self.sets["text"].append("GT")
        self.put(0, f"func f{k}(n, x, s, g, xs, ys, ts, gs, zs, os):")
        self.put(1, "let m = 0", "let y = 0.5", 'let c = "a"', "let p = os[0]", "let q = os[1]", "let l = ts",
                 # Functions in variables: after some calls others than the compiled code knows.
                 "let w0 = FV[RUNS // 30 % 5]", f"let w1 = lambda(u, v): {r.choice(['u + v', 'u - 1', 'u * 0.5', 'u + n', 'u % 7 + GN'])}",
                 r.choice(['let d = {"a": 1, "b": 2}', 'let d = json.parse("{\\"b\\": 1, \\"a\\": 2}")']), 'let b = buffer.zeros(6, "int32")')
        if r.random() < 0.05:
            for _ in range(r.randint(80, 400)):
                self.assign(1)
        for _ in range(r.randint(1, 2)):
            self.loop(1, 0)
        self.put(1, "return [n, m, x, y, c, g, type(n), type(x), type(c), d, b.to_list(), p.all(), q.all()]")
        self.put(0, "end")

    def fields(self):
        r = self.r
        owner = r.choice(["D", "math"])
        label = r.choice(['"abc"', '"z"', 'ZERO', 'ROPE', '"\u00e9"'])
        step = r.randint(2, 9)
        # First run a stable loop. Later calls change the field or mutate its alias.
        self.put(0, f"{owner}.label = {label}", f"{owner}.items = [2, 4, 6]",
                 "func read_fields(n):", "    let total = 0", "    let i = 0", "    while i < n:",
                 f"        total = total + len({owner}.label) + {owner}.items[i % 3]",
                 "        i = i + 1", "    end", "    return total", "end",
                 "func fields(n):", f"    let a = {owner}.items", "    let total = 0",
                 "    let i = 0", "    while i < n:",
                 f"        total = total + len({owner}.label) + len({owner}.items) + {owner}.items[i % 3]",
                 f"        when i % {step} == 0:",
                 "            a.append(i)", "            a[0] = i",
                 f"            total = total + len({owner}.items) + {owner}.items[0]",
                 f'            {owner}.label = {owner}.label + "x"',
                 f"            {owner}.items = [i, 2, 3]", f"            a = {owner}.items",
                 "        end", "        i = i + 1", "    end", "    return total", "end",
                 "show read_fields(300)", "show fields(80)", "show read_fields(100)")

    def program(self):
        r = self.r
        self.put(0, "use json", "let INF = 1e300 * 1e300", "let NAN = INF - INF", 'let ZERO = json.parse("\\"a\\\\u0000b\\"")', 'let ROPE = ""',
                 "repeat 300 times:", '    ROPE = ROPE + "ab z"', "end", "let GN = 1", 'let GT = "a"',
                 "func bump(v):", "    return v + 1", "end", "let SQRT = math.sqrt", "let SIN = math.sin", 'let D = {"f": 1.5, "n": 3, "g": 1.5}',
                 "func same(u, v):", "    return u == v", "end")
        for name, kind in (("h0", "int"), ("h1", "int"), ("h2", "float"), ("h3", "text")):
            self.small(name, kind)
        self.calls()
        self.put(0, "every k from 1 to 200:", "    first(k % 9, 6)", "end")
        for _ in range(8):
            u, v = (r.choice(["0", "1", "3", "4.0", "0.5", "2 ** 47", "true", "none", '"a"']) for _ in "uv")
            self.put(0, "try:", f"    show first({u}, {v if v != '2 ** 47' else 9})", "catch e:", '    show "error", e', "end")
        for k in range(3):
            self.blueprint(k)
        self.put(0, "let FV = [h0, lambda(u, v): u + v, h1, min, C0]", "let GW = h1", "let RUNS = 0")
        self.put(0, 'let OLD = [C0(1, 0.5, "a", true), C0(2, 1.5, "b", false)]', 'let OLD_TS = ["a", "b", "c", "d", "ab", "e"]')
        for k in range(2):
            self.methods(k)
        for k in range(2):
            self.function(k)
        self.put(0, "func run(f, a, xs, ys, ts, gs, zs, os):", "    RUNS = RUNS + 1", "    try:", "        show f(a[0], a[1], a[2], a[3], xs, ys, ts, gs, zs, os)",
                 "    catch e:", '        show "error", e', "    end", "    show xs, ys, ts, gs, GN, GT", "    for each o in os:", "        try:", "            show o.all()",
                 "        catch e:", '            show "no object"', "        end", "    end", "end")
        for k in range(2):
            # The usual values until the function is compiled for them, then surprises.
            self.put(0, "every t from 0 to 54:", "    " + self.call(k, 0), "end")
            for _ in range(20):
                self.put(0, self.call(k, r.choice([1, 1, 2, 4])))
        if r.randrange(3) == 0:
            self.fields()
        return self.lines


# The GC finds its roots on the real stack, so not on AddressSanitizer's own.
os.environ.setdefault("ASAN_OPTIONS", "detect_leaks=0:detect_stack_use_after_return=0:hard_rss_limit_mb=1500")


def output(glow, path, seconds, **env):
    """(exit code, output) of a program, or None when it takes too long."""
    try:
        p = subprocess.run([glow, path], capture_output=True, timeout=seconds, stdin=subprocess.DEVNULL, env={**os.environ, **env})
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return None


def compare(glow, lines, path, env):
    """The interpreted and the compiled output; None for a program that is too slow or needs too much memory."""
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    # A lower limit than the compiled run has, or chance decides which of the two goes over it.
    want = output(glow, path, 5, GLOW_NOJITEXEC="1", ASAN_OPTIONS=os.environ["ASAN_OPTIONS"].replace("_mb=1500", "_mb=1000"))
    # A text that doubles in a loop reaches 2 GB. The message has the process number, so two never match.
    if want and b"hard rss limit exhausted" in want[1]:
        return None
    have = want and output(glow, path, 60, **env)
    # Checking the collector can take minutes. That is no difference if the interpreter needs as long with it.
    if want and not have and env and not output(glow, path, 60, GLOW_NOJITEXEC="1", **env):
        return None
    return want and (want, have)


def crashed(ran):
    """Whether the interpreter itself was stopped by a signal or a sanitizer, not by an error in the program."""
    return ran[0] < 0 or b"Sanitizer" in ran[1] or b"runtime error:" in ran[1]


def shrink(glow, lines, path, env, crash):
    """Removes lines while the outputs still differ and the program still parses, or while it still crashes."""
    def differs(some):
        got = compare(glow, some, path, env)
        return got and (crashed(got[0]) if crash else got[0] != got[1] and got[0][0] == 0)
    size, end = len(lines) // 2, time.time() + 30
    while size:
        i = 0
        while i < len(lines) and time.time() < end:
            shorter = lines[:i] + lines[i + size:]
            if differs(shorter):
                lines = shorter
            else:
                i += size
        size //= 2
    return lines


def check(glow, seed, folder):
    """'same', 'slow' (or too large), 'error' (the program does not run at all) or 'differs'."""
    path = os.path.join(folder, f"{seed}.glow")
    env = {"GLOWLANG_GC_STRESS": "1", "GLOW_GC_VERIFY": "1"} if seed % 3 == 0 else {}
    lines = Gen(seed).program()
    try:
        got = compare(glow, lines, path, env)
        if not got:
            return "slow"
        want, have = got
        if want == have and not crashed(want):
            return "same" if want[0] == 0 else "error"
        have = have or ("none: it does not end", b"")
        a, b = (x[1].decode("utf-8", "replace").split("\n") + ["(end)"] for x in (want, have))
        k = next((k for k, (u, v) in enumerate(zip(a, b)) if u != v), 0)
        print(f"seed {seed}: {'crashes' if crashed(want) else 'differs'}, see fuzz-jit-{seed}.glow\n  interpreted, exit {want[0]}: {a[k][:300]}\n"
              f"  compiled, exit {have[0]}: {b[k][:300]}", flush=True)
        with open(f"fuzz-jit-{seed}.glow", "w", encoding="utf-8") as f:
            f.write("\n".join(shrink(glow, lines, path, env, crashed(want))) + "\n")
        return "differs"
    finally:
        os.remove(path)


def main():
    ap = argparse.ArgumentParser(description="Compare compiled and interpreted runs of random programs.")
    ap.add_argument("--glow", default="bin/glowlang_ubsan")
    ap.add_argument("--seed", type=int, default=int(time.time()) * 1000)
    ap.add_argument("--count", type=int, help="number of programs (default: as many as fit in --seconds)")
    ap.add_argument("--seconds", type=float, default=60)
    ap.add_argument("--jobs", type=int, default=os.cpu_count())
    ap.add_argument("--print", action="store_true", help="print the program of --seed and stop")
    a = ap.parse_args()
    if a.print:
        print("\n".join(Gen(a.seed).program()))
        return
    print(f"seed {a.seed}", flush=True)
    end = time.time() + a.seconds
    results = {}

    def work(job, folder):
        seed = a.seed + job
        while seed < a.seed + a.count if a.count else time.time() < end:
            results[seed] = check(a.glow, seed, folder)
            seed += a.jobs

    with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for f in [pool.submit(work, job, folder) for job in range(a.jobs)]:
            f.result()
    found = list(results.values())
    bad = found.count("differs")
    print(f"{len(found)} programs, {bad} differ or crash, {found.count('slow')} too slow or too large, {found.count('error')} did not run")
    # Programs that never run would find nothing.
    sys.exit(1 if bad or found.count("same") < len(found) * 0.8 else 0)


if __name__ == "__main__":
    main()
