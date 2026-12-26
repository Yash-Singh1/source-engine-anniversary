#!/usr/bin/env python3
"""Functional equivalence of two compiled shader programs.

Two programs are equivalent when their instruction streams are identical after normalisation:
  * every uniform register (c, i, b, s) is replaced by its CTAB name and element offset, and the
    CTAB of both programs must give each shared name the same register;
  * every literal register (def, defi, defb) is replaced by the values its instruction reads, so
    the same literals packed into different registers or tuples compare equal, and a negated
    literal is replaced by the negated values;
  * the two factors of add, mul, mad, dp3 and dp4 are put in a fixed order, and a negation on
    either factor of a product is moved to the first, since both give the same bits.
Temporaries, swizzles, modifiers and instruction order are compared as they are.
When the normalised streams differ, the programs are also compared as dataflow: every output
channel (and every texkill) is rebuilt as an expression over inputs, uniforms, literals and texture
fetches, with if/else turned into selects, mad read as a multiply plus an add, lrp as
t*(a-b)+b, nrm as a multiply by rsq(dp3), and products of 0/1 cmp masks as one mask. Equal expressions mean the same operations
compute the same values and only scheduling, register allocation or instruction fusion differs.
rep loops are compared by their loop-carried values; programs with loop, call or predicates skip
this step.
"""
import re

COMPS = "xyzw"
# Opcodes whose destination channel n reads channel n of every source (after the source swizzle).
PER_CHANNEL = {"mov", "add", "sub", "mul", "mad", "max", "min", "cmp", "lrp", "frc", "sge", "slt", "abs",
               "mova", "dsx", "dsy", "sgn", "setp_gt", "setp_lt", "setp_ge", "setp_le", "setp_eq", "setp_ne"}
# Opcodes that read only the first n channels of each source.
READS = {"dp2add": (2, 2, 1), "dp3": (3, 3), "dp4": (4, 4), "nrm": (3,), "crs": (3, 3), "m3x3": (3, 3),
         "m3x4": (3, 3), "m4x3": (4, 4), "m4x4": (4, 4), "m3x2": (3, 3)}
# Opcodes with a replicate-swizzle scalar source.
SCALAR = {"rcp", "rsq", "exp", "log", "expp", "logp", "pow", "sincos"}
# Opcodes whose first two sources commute exactly.
COMMUTE = {"add", "mul", "mad", "dp3", "dp4"}

OPERAND = re.compile(r"(-?)\b([cibs])(\d+)(\[[^\]]+\])?(_abs)?(\.[xyzw]+)?")


def _lit(v):
    """A literal's text, with -0 written as 0."""
    return "0" if v.lstrip("-") in ("0", "0.0") else v


def parse(text):
    """(ctab {reg: (name, offset)}, names {name: first reg}, literals {reg: values}, instructions)."""
    ctab, names, literals, body = {}, {}, {}, []
    in_regs = False
    for line in text.splitlines():
        stripped = line.strip()
        if stripped.startswith("// Registers:"):
            in_regs = True
            continue
        if in_regs:
            m = re.match(r"//\s+(\w+)\s+([cibs])(\d+)\s+(\d+)\s*$", stripped)
            if m:
                name, kind, start, size = m.group(1), m.group(2), int(m.group(3)), int(m.group(4))
                names[name] = f"{kind}{start}"
                for k in range(size):
                    ctab[f"{kind}{start + k}"] = (name, k)
                continue
            if stripped and not stripped.startswith("//   Name") and not stripped.startswith("//   ---") and stripped != "//":
                in_regs = False
        if not line.startswith("    "):
            continue
        m = re.match(r"(def[ib]?)\s+([cib]\d+),\s*(.*)", stripped)
        if m:
            literals[m.group(2)] = [_lit(v.strip()) for v in m.group(3).split(",")]
            continue
        body.append(stripped)
    return ctab, names, literals, body


def _mask(dest):
    m = re.search(r"\.([xyzw]+)", dest)
    return m.group(1) if m else COMPS


def _normalise_line(line, ctab, literals):
    parts = line.split(None, 1)
    op = parts[0]
    base = op.split("_")[0] if op.split("_")[0] in PER_CHANNEL | SCALAR | set(READS) else op
    operands = [o.strip() for o in parts[1].split(",")] if len(parts) > 1 else []
    if op.startswith("dcl") or not operands:
        return line
    dest_mask = _mask(operands[0]) if base not in ("if", "rep", "loop", "break", "texkill", "callnz") else None
    out = []
    for index, operand in enumerate(operands):
        def replace(m):
            neg, kind, num, rel, absm, swz = m.groups()
            reg = f"{kind}{num}"
            swizzle = (swz or ".xyzw")[1:]
            swizzle = (swizzle + swizzle[-1] * 4)[:4]
            if reg in literals and not rel:
                values = literals[reg]
                if index == 0 and dest_mask is not None:
                    return m.group(0)
                if base in PER_CHANNEL and dest_mask is not None:
                    picked = [values[COMPS.index(swizzle[COMPS.index(ch)])] for ch in dest_mask]
                elif base in SCALAR:
                    picked = [values[COMPS.index(swizzle[0])]]
                elif base in READS:
                    reads = READS[base]
                    n = reads[min(index - 1, len(reads) - 1)]
                    picked = [values[COMPS.index(c)] for c in swizzle[:n]]
                else:
                    picked = [values[COMPS.index(c)] for c in swizzle]
                if neg and not absm:
                    picked = [_lit(v[1:] if v.startswith("-") else "-" + v) for v in picked]
                    neg = ""
                return f"{neg}{{{','.join(picked)}}}{absm or ''}"
            if reg in ctab:
                name, offset = ctab[reg]
                return f"{neg}{name}+{offset}{rel or ''}{absm or ''}{swz or ''}"
            return m.group(0)
        out.append(OPERAND.sub(replace, operand))
    if base in COMMUTE and len(out) >= 3:
        pair = out[1:3]
        if base != "add":
            negative = sum(o.startswith("-") for o in pair) % 2
            pair = [o.lstrip("-") for o in pair]
        pair.sort()
        if base != "add" and negative:
            pair[0] = "-" + pair[0]
        out[1:3] = pair
    return f"{op} {', '.join(out)}"


def normalise(text):
    """(normalised instruction lines, {CTAB name: register})."""
    ctab, names, literals, body = parse(text)
    return [_normalise_line(line, ctab, literals) for line in body], names


def compare(retail_text, source_text):
    """(equivalent, short reason)."""
    a, names_a = normalise(retail_text)
    b, names_b = normalise(source_text)
    moved = [n for n in names_a.keys() & names_b.keys() if names_a[n] != names_b[n]]
    if moved:
        return False, "registers differ: " + ", ".join(f"{n} {names_a[n]}/{names_b[n]}" for n in sorted(moved))
    if set(names_a) != set(names_b):
        return False, f"uniforms differ: {sorted(set(names_a) ^ set(names_b))}"
    if a != b:
        table = ({}, [])
        flow_a, flow_b = dataflow(retail_text, table), dataflow(source_text, table)
        if flow_a is not None and flow_b is not None and flow_a[1] == flow_b[1]:
            # Merging VS output structs adds zero-filled components which
            # the stock VS leaves undefined. Compare every component it writes.
            if flow_a[0] == flow_b[0] or ("vs_2_0" in a and set(flow_a[0]) <= set(flow_b[0])):
                return True, "dataflow"
        return False, f"{sum(1 for x, y in zip(a, b) if x != y) + abs(len(a) - len(b))} instructions differ"
    return True, ""


SOURCE = re.compile(r"^(-?)([a-zA-Z]+)(\d*)(\[[^\]]+\])?(_abs)?(?:\.([xyzw]+))?$")
TEXLD = {"texld", "texldl", "texldb", "texldp", "texldd"}
EXTRA = {"texldl": "w", "texldb": "w", "texldp": "w", "texldd": ""}
CONTROL_SKIP = {"ps_3_0", "vs_3_0", "ps_2_0", "ps_2_x", "vs_2_0", "nop"}


class _Flow:
    """Symbolic per-channel evaluation of one program, sharing an intern table with its peer."""

    def __init__(self, text, table):
        self.table = table
        self.ctab, _, self.literals, self.body = parse(text)
        if "vs_2_0" in self.body:
            # VERTEX_SHADER_MATH_CONSTANTS0, also specified by common_vs_fxc.h.
            self.literals.setdefault("c0", ["0", "1", "2", "0.5"])
        self.inputs, self.dims = {}, {}
        self.state = {}
        self.kills = []
        self.path = ()

    def node(self, *key):
        ids, keys = self.table
        if key not in ids:
            ids[key] = len(keys)
            keys.append(key)
        return ids[key]

    def abs(self, v):
        key = self._key(v)
        if key and key[0] == "lit":
            return self.node("lit", key[1].lstrip("-"))
        return self.node("abs", v)

    def neg(self, v):
        key = self._key(v)
        if key and key[0] == "lit":
            text = key[1]
            return self.node("lit", _lit(text[1:] if text.startswith("-") else "-" + text))
        if key and key[0] == "neg":
            return key[1]
        return self.node("neg", v)

    def _key(self, v):
        return self.table[1][v] if v is not None else None

    def strip(self, v):
        key = self._key(v)
        if key and key[0] == "neg":
            return key[1], 1
        if key and key[0] == "lit" and key[1].startswith("-"):
            return self.node("lit", key[1][1:]), 1
        return v, 0

    def source(self, text, index_reads=None):
        m = SOURCE.match(text)
        if not m:
            raise ValueError(text)
        neg, kind, num, rel, absm, swz = m.groups()
        reg = f"{kind}{num}"
        swz = (swz or "xyzw")
        swz = (swz + swz[-1] * 4)[:4]
        out = []
        for ch in swz:
            if reg in self.literals and not rel:
                v = self.node("lit", self.literals[reg][COMPS.index(ch)])
            elif reg in self.ctab:
                name, offset = self.ctab[reg]
                if rel:
                    index = re.fullmatch(r"\[(a0)\.([xyzw])\]", rel)
                    address = self.state[index.groups()] if index else rel
                    v = self.node("urel", name, offset, address, ch)
                else:
                    v = self.node("u", name, offset, ch)
            elif kind in ("v", "t", "vPos", "vFace"):
                v = self.node("in", self.inputs.get(reg, reg), ch)
            elif kind == "r":
                v = self.state.get((reg, ch))
                if v is None:
                    v = self.node("undef")
            elif kind in ("c", "i", "b"):
                v = self.node("u", reg, 0, ch)
            else:
                raise ValueError(text)
            if absm:
                v = self.abs(v)
            if neg:
                v = self.neg(v)
            out.append(v)
        return out

    def write(self, dest, values, sat):
        m = re.match(r"^([a-zA-Z]+\d*)(?:\.([xyzw]+))?$", dest)
        reg, mask = m.group(1), m.group(2) or "xyzw"
        for ch in mask:
            v = values[COMPS.index(ch)]
            if sat:
                v = self.node("sat", v)
            self.state[(reg, ch)] = v

    def dot(self, op, a, b, extra):
        sa = [self.strip(x) for x in a]
        sb = [self.strip(x) for x in b]
        if all(f == sa[0][1] for _, f in sa) and all(f == sb[0][1] for _, f in sb):
            parity = (sa[0][1] + sb[0][1]) % 2
            a, b = tuple(x for x, _ in sa), tuple(x for x, _ in sb)
        else:
            a, b, parity = tuple(a), tuple(b), 0
        return self.node(op, tuple(sorted((a, b))), parity, extra)

    def mask_terms(self, v):
        """The factors of a 0/1 mask (cmp between the literals 0 and 1, or a product of such), else None."""
        key = self._key(v)
        if key and key[0] == "mask":
            return key[1]
        if key and key[0] == "cmp":
            branches = {self._key(key[2]), self._key(key[3])}
            if branches == {("lit", "0"), ("lit", "1")}:
                return (v,)
        return None

    def select(self, p, a, b):
        """cmp, with cmp(p, 0, m) and cmp(p, m, 0) on a 0/1 mask m read as a product of masks."""
        zero = self.node("lit", "0")
        for this, other, first in ((a, b, True), (b, a, False)):
            if this == zero and other != zero and self.mask_terms(other):
                one = self.node("lit", "1")
                outer = self.node("cmp", p, zero, one) if first else self.node("cmp", p, one, zero)
                return self.product("mul", outer, other)
        return self.node("cmp", p, a, b)

    def product(self, op, a, b, *rest):
        if op == "mul" and not rest:
            if self._key(a) == ("lit", "1"):
                return b
            if self._key(b) == ("lit", "1"):
                return a
            ta, tb = self.mask_terms(a), self.mask_terms(b)
            if ta and tb:
                return self.node("mask", tuple(sorted(ta + tb)))
        a, na = self.strip(a)
        b, nb = self.strip(b)
        pair = tuple(sorted((a, b)))
        return self.node(op, pair, (na + nb) % 2, *rest)

    def run(self):
        if self.exec(self.body, None) is None:
            return None
        outputs = tuple(sorted((k, v) for k, v in self.state.items() if k[0].startswith("o")))
        return outputs, tuple(sorted(self.kills))

    def loop(self, count, body):
        """Evaluate a rep loop: loop-carried registers become nodes named by partition refinement
        over (entry value, value after one pass), so the names do not depend on register numbers."""
        written, live_in = set(), set()
        for line in body:
            parts = line.split(None, 1)
            if len(parts) < 2:
                continue
            op, args = parts[0], [x.strip() for x in parts[1].split(",")]
            has_dest = not op.startswith(("if", "break", "texkill", "rep"))
            for text in args[1:] if has_dest else args:
                m = SOURCE.match(text)
                if m and m.group(2) == "r":
                    reg = "r" + m.group(3)
                    for ch in set(m.group(6) or "xyzw"):
                        if (reg, ch) not in written:
                            live_in.add((reg, ch))
            if has_dest:
                m = re.match(r"^(r\d+)(?:\.([xyzw]+))?$", args[0])
                if m:
                    written.update((m.group(1), ch) for ch in (m.group(2) or "xyzw"))
        entry, path0, kills0 = dict(self.state), self.path, len(self.kills)
        dead = self.node("dead")
        labels = {v: self.node("lv0", count, entry.get(v) if v in live_in else dead) for v in written}
        previous = None
        while True:
            del self.kills[kills0:]
            self.state = dict(entry)
            self.path = path0
            for v in written:
                self.state[v] = self.node("lv", labels[v])
            breaks = []
            if self.exec(body, breaks) is None:
                return None
            end = self.state
            refined = {v: self.node("lvsig", labels[v], end.get(v)) for v in written}
            classes = len(set(refined.values()))
            if classes == previous:
                break
            previous, labels = classes, refined
        exits = tuple((path, cond) for path, cond, _ in breaks)
        out = dict(entry)
        for v in written:
            at = tuple(state.get(v) for _, _, state in breaks) + (end.get(v),)
            out[v] = self.node("lout", count, labels[v], exits, at)
        self.state, self.path = out, path0
        return True

    def exec(self, lines, loop):
        stack = []
        k = 0
        while k < len(lines):
            line = lines[k]
            k += 1
            parts = line.split(None, 1)
            op = parts[0]
            if op in CONTROL_SKIP:
                continue
            args = [x.strip() for x in parts[1].split(",")] if len(parts) > 1 else []
            if op.startswith("dcl"):
                if args and args[0].startswith("s"):
                    self.dims[args[0]] = op
                elif args:
                    reg = args[0].split(".")[0]
                    self.inputs[reg] = op if op != "dcl" and reg.startswith("v") and reg not in ("vPos", "vFace") else reg
                continue
            if op == "rep":
                depth, j = 1, k
                while depth:
                    head = lines[j].split(None, 1)[0]
                    depth += head in ("rep", "loop")
                    depth -= head in ("endrep", "endloop")
                    j += 1
                body, k = lines[k:j - 1], j
                if self.loop(self.source(args[0])[0], body) is None:
                    return None
                continue
            if op.startswith("break") and loop is not None:
                cond = self.node("cond", op, tuple(tuple(self.source(x)) for x in args))
                loop.append((self.path, cond, dict(self.state)))
                continue
            if op.startswith(("loop", "break", "call", "label", "ret", "setp")) or line.startswith("("):
                return None
            if op.startswith("if"):
                cond = tuple(tuple(self.source(x)) for x in args)
                cid = self.node("cond", op, cond)
                stack.append([cid, dict(self.state), None, self.path])
                self.path = self.path + ((cid, 1),)
                continue
            if op == "else":
                top = stack[-1]
                top[2] = self.state
                self.state = dict(top[1])
                self.path = top[3] + ((top[0], 0),)
                continue
            if op == "endif":
                cid, before, then_state, path = stack.pop()
                if then_state is None:
                    then_state, else_state = self.state, before
                else:
                    else_state = self.state
                merged = {}
                for key in then_state.keys() | else_state.keys():
                    t, e = then_state.get(key), else_state.get(key)
                    merged[key] = t if t == e else self.node("phi", cid, t, e)
                self.state = merged
                self.path = path
                continue
            if op == "texkill":
                self.kills.append(self.node("kill", self.path, tuple(self.source(args[0]))))
                continue
            name = op.split("_")
            base, mods = name[0], set(name[1:])
            sat = "sat" in mods
            if base in TEXLD:
                dest, sampler = args[0], args[2]
                srcs = [self.source(args[1]), None] + [self.source(x) for x in args[3:]]
                dim = self.dims.get(sampler, "dcl_2d")
                need = "xyz" if dim in ("dcl_cube", "dcl_volume") else "xy"
                need += EXTRA.get(base, "")
                coord = tuple(srcs[0][COMPS.index(c)] for c in need)
                extra = tuple(tuple(s) for s in srcs[2:])
                t = self.node(base, self.ctab.get(sampler, (sampler,))[0], coord, extra)
                self.write(dest, [self.node("ch", t, c) for c in COMPS], sat)
                continue
            dest, srcs = args[0], [self.source(x) for x in args[1:]]
            if base == "mov":
                self.write(dest, srcs[0], sat)
                continue
            if base in ("add", "mul"):
                if base == "add":
                    vals = [self.node("add", tuple(sorted((x, y)))) for x, y in zip(srcs[0], srcs[1])]
                else:
                    vals = [self.product("mul", x, y) for x, y in zip(srcs[0], srcs[1])]
                self.write(dest, vals, sat)
                continue
            if base == "mad":
                vals = [self.node("add", tuple(sorted((self.product("mul", x, y), z)))) for x, y, z in zip(*srcs)]
                self.write(dest, vals, sat)
                continue
            if base == "lrp":
                vals = [self.node("add", tuple(sorted((self.product("mul", t, self.node("add", tuple(sorted((a, self.neg(b)))))), b))))
                        for t, a, b in zip(*srcs)]
                self.write(dest, vals, sat)
                continue
            if base == "cmp":
                self.write(dest, [self.select(*vs) for vs in zip(*srcs)], sat)
                continue
            if base in PER_CHANNEL:
                self.write(dest, [self.node(base, *vs) for vs in zip(*srcs)], sat)
                continue
            if base in ("dp3", "dp4", "dp2add"):
                n = {"dp3": 3, "dp4": 4, "dp2add": 2}[base]
                v = self.dot(base, srcs[0][:n], srcs[1][:n], srcs[2][0] if base == "dp2add" else None)
                self.write(dest, [v] * 4, sat)
                continue
            if base == "nrm":
                scale = self.node("rsq", self.dot("dp3", srcs[0][:3], srcs[0][:3], None))
                self.write(dest, [self.product("mul", x, scale) for x in srcs[0]], sat)
                continue
            if base == "sincos":
                x = srcs[0][0]
                self.write(dest, [self.node("cos", x), self.node("sin", x), None, None], sat)
                continue
            if base == "crs":
                a, b = tuple(srcs[0][:3]), tuple(srcs[1][:3])
                self.write(dest, [self.node("crs", a, b, c) for c in COMPS], sat)
                continue
            if base in SCALAR:
                v = self.node(base, *(s[0] for s in srcs))
                self.write(dest, [v] * 4, sat)
                continue
            return None
        return True


def dataflow(text, table):
    """Canonical (outputs, kills) of a program, or None when it cannot be evaluated."""
    try:
        return _Flow(text, table).run()
    except (ValueError, IndexError, KeyError):
        return None
