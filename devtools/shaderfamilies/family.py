#!/usr/bin/env python3
"""Shader families: one program for every combo of a shader, compiled once.

A family source (materialsystem/stdshaders/*_family.fxc) starts with
    // FAMILY: "<vcs name>" "<the shader's .fxc>" "<first combo register>"
    // FAMILY_BOOL: <combo>|!<combo>|<combo>!=<v>|<combo>==<v> ...   (optional)
    // FAMILY_BOOL_BASE: <n>                    (optional: the FAMILY_BOOL registers from b<n>, past the shader's own)
    // FAMILY_INT: <combo> ...                  (optional)
    // FAMILY_ONLY: <combo>=<value> ...         (optional)
    // FAMILY_SPECIALIZE: <combo> ...           (optional)
and uses the shader's combo names as values. Each combo with more than one value is an element of the float
array g_FamilyCombo (common_family_fxc.h) from that register on, in the order shaderapi numbers combos (dynamic
first, then static); a combo with one value is that literal. FB_<combo> is bool register b<i> for the i-th
FAMILY_BOOL item, true when the combo is not 0 (FB_NOT_<combo> for !<combo>, true when it is 0; FB_<combo>_NOT_<v> and
FB_<combo>_IS_<v> for <combo>!=<v> and <combo>==<v>): ps_3_0 allows texture reads with implicit gradients at computed
coordinates only under static (bool) flow control. A bool register is an expression of the combos (MtlFamilyBool),
which tometal evaluates for each member. FI_<combo> is int register i<n> holding the combo for each FAMILY_INT combo, for
a loop count (rep / loop take one); the vertex shader's start at i1 (ToGL's light count is i0).
A FAMILY_ONLY combo is that literal in the program: the program serves only the
combos with that value, the others keep their own programs, or another program of the same source given as
FAMILY.fxc@<combo>=<value>[,...] (more FAMILY_ONLY values: a shader whose combo changes a sampler's type is one program per
value; tometal takes the first program a combo is a member of). The program is compiled with D3DX9_42
(fxcclient) and goes through tometal's usual D3D9 -> GLSL -> MSL path at runtime; tometal fills g_FamilyCombo
from the static and dynamic combo index of the shader shaderapi asks for. FAMILY_SPECIALIZE combos are also function
constants: tometal builds the program's general pipelines ahead for each set of their values that a kept combo has (the
table's variants) and a draw takes the one its combo's values select.

auto:<vcs name>[@<combo>=<value>,...] in place of a family source converts the shader's source with includes inlined:
  - an #if/#elif on combos inside a function becomes an if: on a bool register holding the expression when the block
    samples a texture, takes a gradient or returns (ps_3_0), else a [branch] if on the float combos;
  - an #elif in such a chain that only pinned combos decide is left out when false and is the chain's else when true;
  - a variable declared inside such a block (or several, `float3 a, b;`) is declared before it (zero) and assigned
    inside;
  - an #if on combos outside functions keeps every branch's declarations; a macro it defines differently per branch
    becomes a select of the branches' values, and a file-scope `static const` of combos a macro;
  - a combo that bounds a for loop is an int register (FAMILY_INT).
A shader that does not convert (a sampler or input whose type changes with a combo, a combo inside an expression split
across #if lines) is refused; @<combo>=<value> pins such a combo, one program per value.

    family.py build OUT.h FAMILY.fxc[@<combo>=<value>,...]|auto:<vcs name>[@...] ...   compile the families, write tometal's table
    family.py asm FAMILY.fxc|auto:<vcs name>                                          print the compiled program
    family.py source auto:<vcs name>                                                  print the converted source
    family.py check [--list LIST]...  [--sample N] FAMILY.fxc|auto:<vcs name> ...      each member combo (the pair lists'
        drawn combos, or N kept combos) compiled from the family source with its values as literals against retail's program
"""
import argparse
import random
import re
import sys
from functools import cache
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import combos
import fxcclient
import stock
import vcs

REPO = Path(__file__).resolve().parents[2]
TEXTURE_READ = re.compile(r"\btex(1D|2D|3D|CUBE)\w*\s*\(|\b(ddx|ddy|fwidth)\w*\s*\(")
# ToGL translates vertex constants c0..c227 and keeps c226 and c227 for the clip planes (DXABSTRACT_VS_PARAM_SLOTS).
CONSTANT_LIMIT = {"vs": 226, "ps_3_0": 224, "ps": 32}
# Pipelines built ahead for each variant of a FAMILY_SPECIALIZE program: keep it a handful.
MAX_VARIANTS = 16
# MtlFamilyBool's program (tometal/mtlinternal.h): a value stack of ints.
OPS = {"combo": 1, "num": 2, "!": 3, "&&": 4, "||": 5, "==": 6, "!=": 7, "<": 8, ">": 9, "<=": 10, ">=": 11, "?": 12,
       "+": 13, "-": 14, "*": 15, "neg": 16}


class NotStraightforward(Exception):
    pass


# ---- preprocessor expressions over combos

TOKEN = re.compile(r"\s*(\d+|[A-Za-z_]\w*|&&|\|\||==|!=|<=|>=|[!<>()?:+\-*])")
BINARY = [("||",), ("&&",), ("==", "!="), ("<", ">", "<=", ">="), ("+", "-"), ("*",)]


def parse_expr(text):
    """An #if expression as a tree: ("num", v), ("name", n), ("!", a), ("neg", a), (op, a, b), ("?", c, a, b)."""
    tokens, pos = [], 0
    text = re.sub(r"//.*", "", text).strip()
    while pos < len(text):
        m = TOKEN.match(text, pos)
        if not m:
            raise NotStraightforward(f"expression {text!r}")
        tokens.append(m.group(1))
        pos = m.end()
        while pos < len(text) and text[pos].isspace():
            pos += 1
    at = [0]

    def peek():
        return tokens[at[0]] if at[0] < len(tokens) else None

    def take(want=None):
        t = peek()
        if t is None or (want and t != want):
            raise NotStraightforward(f"expression {text!r}")
        at[0] += 1
        return t

    def ternary():
        c = binary(0)
        if peek() == "?":
            take()
            a = ternary()
            take(":")
            return ("?", c, a, ternary())
        return c

    def binary(level):
        if level == len(BINARY):
            return unary()
        node = binary(level + 1)
        while peek() in BINARY[level]:
            op = take()
            node = (op, node, binary(level + 1))
        return node

    def unary():
        t = take()
        if t == "!":
            return ("!", unary())
        if t == "-":
            return ("neg", unary())
        if t == "(":
            node = ternary()
            take(")")
            return node
        if t == "defined":
            if peek() == "(":
                take()
                name = take()
                take(")")
            else:
                name = take()
            return ("defined", name)
        if t.isdigit():
            return ("num", int(t))
        if re.match(r"[A-Za-z_]\w*$", t):
            return ("name", t)
        raise NotStraightforward(f"expression {text!r}")

    node = ternary()
    if peek() is not None:
        raise NotStraightforward(f"expression {text!r}")
    return node


def eval_expr(node, values):
    kind = node[0]
    if kind == "num":
        return node[1]
    if kind == "combo":
        return values[node[1]]
    if kind == "!":
        return int(not eval_expr(node[1], values))
    if kind == "neg":
        return -eval_expr(node[1], values)
    if kind == "?":
        return eval_expr(node[2] if eval_expr(node[1], values) else node[3], values)
    a, b = eval_expr(node[1], values), eval_expr(node[2], values)
    return int({"&&": bool(a) and bool(b), "||": bool(a) or bool(b), "==": a == b, "!=": a != b, "<": a < b, ">": a > b,
                "<=": a <= b, ">=": a >= b, "+": a + b, "-": a - b, "*": a * b}[kind])


def fold(node):
    """The tree with its constant parts evaluated."""
    if node[0] in ("num", "combo"):
        return node
    kids = [fold(n) for n in node[1:]]
    if all(k[0] == "num" for k in kids):
        return ("num", eval_expr((node[0],) + tuple(kids), {}))
    if node[0] in ("&&", "||"):
        for k in kids:
            if k[0] == "num" and bool(k[1]) == (node[0] == "||"):
                return ("num", int(node[0] == "||"))
        rest = [k for k in kids if k[0] != "num"]
        if len(rest) == 1:
            return ("!=", rest[0], ("num", 0)) if rest[0][0] == "combo" else rest[0]
    if node[0] == "?" and kids[0][0] == "num":
        return kids[1] if kids[0][1] else kids[2]
    return (node[0],) + tuple(kids)


def expr_program(node):
    """The tree as MtlFamilyBool's program: (op, argument) pairs, postfix."""
    kind = node[0]
    if kind == "num":
        return [OPS["num"], node[1]]
    if kind == "combo":
        return [OPS["combo"], node[2]]
    out = []
    for n in node[1:]:
        out += expr_program(n)
    return out + [OPS[kind], 0]


@cache
def shader_sources():
    directory = REPO / "materialsystem/stdshaders"
    return {f.stem.lower(): f for f in directory.glob("*.fxc")}


def shader_source(name):
    sources = shader_sources()
    for candidate in (name, re.sub(r"_ps(?:20b?|30)$", "_ps2x", name), re.sub(r"_vs30$", "_vs20", name),
                      re.sub(r"_vs(?:20|30)$", "_vsxx", name)):
        if candidate in sources:
            return sources[candidate]
    raise SystemExit(f"{name}: shader source not found")


def code_part(line):
    return re.sub(r"//.*", "", line)


DECL = re.compile(r"^(\s*)(?:const\s+)?([A-Za-z_]\w*)\s+([A-Za-z_]\w*)\s*(\[[^\]]*\])?\s*(=|;)")
NAMES_DECL = re.compile(r"^\s*(?:const\s+)?([A-Za-z_]\w*)\s+([A-Za-z_]\w*(?:\s*,\s*[A-Za-z_]\w*)+)\s*;")
NOT_TYPES = {"return", "else", "if", "for", "while", "do", "case", "goto", "typedef", "in", "out", "inout", "uniform",
             "static", "discard", "break", "continue", "struct", "register", "clip"}
SAMPLER_TYPES = re.compile(r"^sampler")
FILE_DECL = re.compile(r"^\s*(?:static\s+)?(?:const\s+)?(?:uniform\s+)?[A-Za-z_]\w*\s+([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*(?::|=|;)")


def merge_bindings(text, structs):
    """Keep the widest view of each varying and alias narrower uses with a swizzle."""
    for name in sorted(structs):
        pattern = rf"\bstruct\s+{name}\s*\{{([^{{}}]*)\}}\s*;"
        matches = list(re.finditer(pattern, text))
        if not matches:
            continue
        body = "\n".join(m[1] for m in matches)
        fields = {}
        member = re.compile(r"^\s*((?:half|float)([1-4]?))\s+(\w+)\s*:\s*((?:TEXCOORD|COLOR)\d*)\s*;", re.I | re.M)
        # Remaining #if branches are compile-time platform/profile or
        # pinned choices. Never alias declarations across opposite arms.
        guards = {}
        for m in member.finditer(body):
            path = []
            for cond in re.finditer(r"^\s*#\s*(if|ifdef|ifndef|else|elif|endif)\b", body[:m.start()], re.M):
                if cond[1] == "endif":
                    path.pop()
                elif cond[1] in ("else", "elif"):
                    path[-1] = (path[-1][0], cond.start())
                else:
                    path.append((cond.start(), cond.start()))
            groups = fields.setdefault(m[4].upper(), [])
            guards[m] = dict(path)
            for group in groups:
                if not guards[group[0]] or all(all(guards[other].get(k, v) == v for k, v in path) for other in group):
                    group.append(m)
                    break
            else:
                groups.append([m])
        aliases = {}
        for group in (g for groups in fields.values() for g in groups if len(g) > 1):
            widest = max(group, key=lambda m: int(m[2] or 1))
            for m in group:
                if m == widest:
                    continue
                body = body.replace(m[0], "", 1)
                if m[3] != widest[3]:
                    view = widest[3]
                    if m[2] != widest[2]:
                        view += "." + "xyzw"[:int(m[2] or 1)]
                    aliases[m[3]] = view
        text = re.sub(pattern, "", text)
        pos = matches[0].start()
        text = text[:pos] + "struct " + name + "\n{" + body + "};" + text[pos:]

        for field, view in aliases.items():
            # Only rewrite accesses on variables of this type.
            for var in set(re.findall(rf"\b{name}\s+(\w+)", text)):
                text = text[:pos] + re.sub(rf"\b{var}\.{field}\b", f"{var}.{view}", text[pos:])

    # Constants overlaid by mutually exclusive branches share one allocation.
    const = re.compile(r"^\s*const\s+((?:float|HALF)([1-4]?))\s+(\w+)(\[\d+\])?\s*:\s*register\(\s*(\w+)\s*\)\s*;", re.M)
    regs = {}
    for m in const.finditer(text):
        regs.setdefault(m[5], []).append(m)
    for group in regs.values():
        if len(group) < 2 or not any(m[3] in ("SeamlessScale", "g_Time") or m[3].startswith("g_Outline") or m[3] == "g_EdgeSoftnessParms" for m in group):
            continue
        widest = max(group, key=lambda m: (bool(m[4]), m[2]))
        for m in group:
            if m == widest:
                continue
            view = widest[3] + ("[0]" if widest[4] else "")
            if m[2] < widest[2]:
                view += "." + "xyzw"[:int(m[2] or 1)]
            text = text.replace(m[0], "\n#define " + m[3] + " " + view)
    return text


class Converter:
    """auto: the shader's source, includes inlined, with its combos as draw-time values (see the module comment)."""

    def __init__(self, fam, demote=()):
        self.fam = fam
        self.demote = set(demote)	# chains (their #if lines) that take a [branch] if though they sample
        self.bool_chains = []
        self.chain_bools = {}		# #if line of a chain -> the bool registers (indices) its tests use
        self.cur_chain = None
        self.profile = fam.target
        self.variable = {name: slot for name, lo, hi, slot in fam.vars if slot >= 0}
        self.literal = {name: fam.only.get(name, lo) for name, lo, hi, slot in fam.vars if slot < 0}
        self.index = {name: i for i, (name, lo, hi, slot) in enumerate(fam.vars)}
        self.defines = {}		# object-like macros seen so far: name -> [bodies]
        self.derived = {}		# macros of combos: name -> tree
        self.bools = []			# (canonical text, resolved tree)
        self.ints = []
        self.predefined = {
            "FAMILY_COMBO_REG", "FAMILY_COMBO_REGS", "FAMILY_BOOLS", "CENTROIDMASK", "main", "SHADER_MODEL_" + fam.cfg.profile.upper()}
        self.structs = set()	# structs with members under #if on combos (their locals start zeroed)

    def resolve(self, node, depth=0):
        """A tree over combos and numbers only (macros expanded), or NotStraightforward."""
        if depth > 32:
            raise NotStraightforward("macro recursion")
        kind = node[0]
        if kind == "name":
            n = node[1]
            if n in self.variable:
                return ("combo", n, self.index[n])
            if n in self.literal:
                return ("num", self.literal[n])
            if n in self.derived:
                if self.derived[n][0] == "name":
                    raise NotStraightforward(f"{n} in a combo expression is not an expression of the combos")
                return self.derived[n]
            bodies = self.defines.get(n)
            if bodies is None or len(set(bodies)) != 1:
                raise NotStraightforward(f"{n} in a combo expression is not one macro")
            return self.resolve(parse_expr(bodies[0]), depth + 1)
        if kind == "num":
            return node
        if kind == "defined":
            return ("num", int(self.is_defined(node[1])))
        return (kind,) + tuple(self.resolve(n, depth + 1) for n in node[1:])

    def is_defined(self, name):
        return name in self.variable or name in self.literal or name in self.defines or name in self.predefined

    def c_expr(self, expr):
        """An #if expression as code: defined() folded (the preprocessor's answer there)."""
        expr = re.sub(r"\bdefined\s*\(\s*(\w+)\s*\)|\bdefined\s+(\w+)",
                      lambda m: str(int(self.is_defined(m.group(1) or m.group(2)))), code_part(expr))
        return re.sub(r"\b[A-Z_]\w*\b", lambda m: m[0] if self.is_defined(m[0]) or m[0] in self.derived else "0", expr.strip())

    def uses(self, text):
        names = set(re.findall(r"[A-Za-z_]\w*", code_part(text)))
        return bool(names & (set(self.variable) | set(self.derived)))

    def convert(self):
        fam = self.fam
        source = stock.source(fam.cfg, combos.read_input(fam.cfg.path))
        raw = combos.read_input(REPO / "materialsystem/stdshaders/common_family_fxc.h") + source
        lines = [line.rstrip("\n") for line in raw]
        self.text = "".join(source)
        n = len(lines)
        ps3 = self.profile == "ps_3_0"

        # Pass 1: block comments, brace contexts, function bodies, preprocessor chains.
        code = []
        block = False
        for line in lines:
            c = line
            if block:
                if "*/" in c:
                    c = c.split("*/", 1)[1]
                    block = False
                else:
                    code.append("")
                    continue
            while "/*" in code_part(c):
                head, rest = c.split("/*", 1)
                if "*/" in rest:
                    c = head + " " + rest.split("*/", 1)[1]
                else:
                    c = head
                    block = True
            code.append(code_part(c))
        depth_at = [0] * n		# brace depth at the line's start
        kind_at = [None] * n	# the outermost brace's kind there: struct, init, function
        open_at = [None] * n	# the line whose { opened the innermost brace
        functions = {}
        struct_at = {}			# line of a struct's { -> its name
        closes = {}				# line of a function's closing } -> its return type
        stack, stmt, fn, ret = [], "", None, None
        for i, c in enumerate(code):
            depth_at[i] = len(stack)
            kind_at[i] = stack[0][0] if stack else None
            open_at[i] = stack[-1][1] if stack else None
            if c.lstrip().startswith("#"):
                continue
            if stack and stack[0][0] == "function" and fn:
                functions[fn] = functions.get(fn, "") + c + "\n"
            for ch in c:
                if ch == "{":
                    if not stack:
                        kind = "struct" if re.search(r"\bstruct\b", stmt) else "init" if "=" in stmt else "function"
                        names = re.findall(r"([A-Za-z_]\w*)\s*\(", stmt)
                        fn = names[0] if kind == "function" and names else None
                        rm = re.search(rf"([A-Za-z_]\w*)\s+{fn}\s*\(", stmt) if fn else None
                        ret = rm.group(1) if rm else None
                        sm = re.search(r"\bstruct\s+(\w+)", stmt)
                        if kind == "struct" and sm:
                            struct_at[i] = sm.group(1)
                    else:
                        kind = stack[-1][0]
                    stack.append((kind, i))
                elif ch == "}":
                    if not stack:
                        raise NotStraightforward("unbalanced braces")
                    top = stack.pop()
                    if not stack:
                        stmt = ""
                        if top[0] == "function" and ret and ret != "void" and c.strip() == "}" and \
                                re.search(r"\breturn\b", functions.get(fn, "")):
                            closes[i] = ret
                elif ch == ";" and not stack:
                    stmt = ""
                elif not stack:
                    stmt += ch
            if not stack:
                stmt += " "
        if stack:
            raise NotStraightforward("unbalanced braces (braces inside #if branches)")
        sampling = {f for f, body in functions.items() if TEXTURE_READ.search(body)} | {"DoFlashlight"}
        changed = True
        while changed:
            changed = False
            for f, body in functions.items():
                if f not in sampling and any(re.search(rf"\b{s}\s*\(", body) for s in sampling):
                    sampling.add(f)
                    changed = True
        chain_end, pp, chain_alone = {}, [], {}
        for i, c in enumerate(code):
            m = re.match(r"^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b", c)
            if not m:
                continue
            if m.group(1) in ("if", "ifdef", "ifndef"):
                pp.append(i)
                chain_alone[i] = True
            elif m.group(1) in ("elif", "else") and pp:
                chain_alone[pp[-1]] = False
            elif m.group(1) == "endif":
                if not pp:
                    raise NotStraightforward("unbalanced #if")
                chain_end[pp.pop()] = i

        def chain_lines(first):
            """The chain's own #if/#elif lines (not those of chains nested in it), with the others blanked."""
            level, own = 0, []
            for k in range(first, chain_end[first] + 1):
                m = re.match(r"^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b", code[k])
                if m and m.group(1) in ("if", "ifdef", "ifndef"):
                    level += 1
                    own.append(code[k] if level == 1 else "")
                elif m and m.group(1) == "endif":
                    level -= 1
                    own.append("")
                else:
                    own.append(code[k] if m and level == 1 else "")
            return [""] * first + own

        def samples(first, last):
            for c in code[first:last + 1]:
                if TEXTURE_READ.search(c) or (ps3 and re.search(r"\breturn\b", c)):
                    return True
                if any(re.search(rf"\b{s}\s*\(", c) for s in sampling):
                    return True
            return False

        # Pass 2: emit.
        out, inserts = [], []		# inserts: (out index, line)
        hoisted = {}				# (block line, name) -> type
        chains = []					# open #if chains
        file_groups = []			# open file-scope chains: dict(combo, conds, branch)
        fdefs, fdecls, functions_by_signature = {}, {}, {}		# under the outermost open file-scope #if on combos: name -> [(condition, body | out index)]
        fsamplers = {}				# sampler register -> (type, name) declared under file-scope #if on combos
        for i, line in enumerate(lines):
            c = code[i]
            m = re.match(r"^\s*#\s*(if|ifdef|ifndef|elif|else|endif|define|undef)\b(.*)$", c)
            in_function = kind_at[i] == "function"
            if m:
                kind, expr = m.group(1), m.group(2).strip()
                if kind in ("define", "undef"):
                    dm = re.match(r"^([A-Za-z_]\w*)(\(?)\s*(.*)$", expr)
                    if not dm:
                        out.append(line)
                        continue
                    name, func, body = dm.group(1), dm.group(2), dm.group(3).strip()
                    guard = kind == "define" and not body and re.match(rf"^\s*#\s*ifndef\s+{name}\b", code[i - 1])
                    if any(g["combo"] for g in file_groups) and not func and not in_function and not guard:
                        if kind == "undef":
                            raise NotStraightforward(f"#undef {name} inside an #if on combos")
                        fdefs.setdefault(name, []).append((self.file_condition(file_groups), body, len(out)))
                        out.append("")
                        continue
                    if kind == "undef":
                        self.defines.pop(name, None)
                        self.derived.pop(name, None)
                    elif not func:
                        self.defines.setdefault(name, []).append(body)
                        if body and self.uses(body):
                            try:
                                self.derived[name] = self.resolve(parse_expr(body))
                            except NotStraightforward:
                                self.derived[name] = ("name", name)		# used in code only
                    out.append(line)
                    continue
                combo = kind in ("if", "elif") and self.uses(expr)
                if kind in ("if", "ifdef", "ifndef"):
                    constant = self.constant_chain(i, chain_end[i], chain_lines(i)) if combo else None
                    if not combo or constant is not None:
                        chains.append(dict(combo=False, constant=constant, taken=kind == "if" and self.always(expr)))
                        file_groups.append(dict(combo=False))
                        out.append(f"#if {constant.pop(0)}" if constant is not None else line)
                        continue
                    if not in_function:
                        if kind_at[i] == "struct" and open_at[i] in struct_at:
                            self.structs.add(struct_at[open_at[i]])
                        if not any(g["combo"] for g in file_groups):
                            fdefs, fdecls, functions_by_signature = {}, {}, {}
                        file_groups.append(dict(combo=True, conds=[expr], branch=0))
                        chains.append(dict(combo="file"))
                        continue
                    end = chain_end[i]
                    mode = "bool" if ps3 and samples(i, end) and i not in self.demote else "float"
                    if mode == "bool":
                        self.bool_chains.append(i)
                    chains.append(dict(combo=True, mode=mode, depth=depth_at[i], out=len(out), line=i))
                    self.cur_chain = i
                    file_groups.append(dict(combo=False))
                    out.append(self.branch_line(mode, expr, False, chain_alone[i]))
                    continue
                if not chains:
                    raise NotStraightforward("unbalanced #if")
                ch = chains[-1]
                if ch["combo"] and ch.get("dead"):
                    out.append("#endif")
                    ch["dead"] = False
                if ch["combo"] and (ch.get("done") or (kind == "elif" and not combo)):
                    # A branch of a chain on combos that a pinned combo decides: one never taken is left out, one always
                    # taken is the chain's else.
                    value = 0 if ch.get("done") or kind == "else" else self.constant_value(expr)
                    if value is None:
                        raise NotStraightforward(f"#elif {expr} mixes combos and other macros")
                    if kind == "endif":
                        pass
                    elif not value:
                        out.append("#if 0")
                        ch["dead"] = True
                        continue
                    else:
                        ch["done"] = True
                        kind = "else"
                if kind == "elif":
                    if not ch["combo"] and combo and ch.get("constant") is None and ch.get("taken"):
                        out.append("#elif 0")		# after a branch the pinned combos always take
                        continue
                    if not ch["combo"] and not combo and ch.get("constant") is None and self.always(expr):
                        ch["taken"] = True
                    if bool(ch["combo"]) != combo and ch.get("constant") is None:
                        raise NotStraightforward(f"#elif {expr} mixes combos and other macros")
                    if ch["combo"] == "file":
                        g = file_groups[-1]
                        g["conds"].append(expr)
                        g["branch"] += 1
                    elif ch["combo"]:
                        self.cur_chain = ch["line"]
                        out.append(self.branch_line(ch["mode"], expr, True))
                    else:
                        out.append(f"#elif {ch['constant'].pop(0)}" if ch.get("constant") is not None else line)
                    continue
                if kind == "else":
                    if ch["combo"] == "file":
                        g = file_groups[-1]
                        g["conds"].append(None)
                        g["branch"] += 1
                    elif ch["combo"]:
                        out.append("} else {")
                    else:
                        out.append(line)
                    continue
                chains.pop()
                g = file_groups.pop()
                if ch["combo"] == "file":
                    if not any(g["combo"] for g in file_groups):
                        self.merge_functions(out, functions_by_signature)
                        for at, text in sorted(self.merged(out, fdefs, fdecls), key=lambda x: -x[0]):
                            out.insert(at, text)
                            inserts = [(k + (k >= at), d) for k, d in inserts]
                elif ch["combo"]:
                    out.append("}")
                else:
                    out.append(line)
                continue
            if not in_function:
                sm = re.match(r"^\s*static\s+const\s+\w+\s+(\w+)\s*=\s*(.*);\s*$", c)
                if depth_at[i] == 0 and sm and self.uses(sm.group(2)):
                    out.append(f"#define {sm.group(1)} ( {sm.group(2)} )")
                    try:
                        self.derived[sm.group(1)] = self.resolve(parse_expr(sm.group(2)))
                    except NotStraightforward:
                        self.derived[sm.group(1)] = ("name", sm.group(1))
                    continue
                if not c.lstrip().startswith("#") and self.uses(c):
                    raise NotStraightforward(f"a combo outside a function body: {line.strip()}")
                if not depth_at[i] and any(g["combo"] for g in file_groups):
                    struct = re.match(r"\s*struct\s+(\w+)", c)
                    if struct:
                        self.structs.add(struct[1])
                    # An overload with different arguments remains an overload.
                    # Two conditional definitions of one signature need a dispatcher.
                    header = re.fullmatch(r"\s*(\w+)\s+(\w+)\s*\(([^()]*)\)\s*(:\s*\w+)?\s*", c)
                    if header:
                        signature = " ".join(c.split())
                        functions_by_signature.setdefault(signature, []).append(
                            (header, self.file_condition(file_groups), len(out)))
                fm = FILE_DECL.match(c)
                sm = re.match(r"^\s*(sampler\w*)\s+(\w+)\s*:\s*register\s*\(\s*s(\d+)\s*\)", c)
                if sm and any(g["combo"] for g in file_groups):
                    # Samplers on one register under different conditions are one sampler (a combo uses one of them).
                    typ, name, reg = sm.groups()
                    first = fsamplers.setdefault(reg, (typ, name))
                    if first != (typ, name):
                        if {first[0], typ} not in ({"sampler", "sampler2D"}, {typ}):
                            raise NotStraightforward(f"s{reg} is a {first[0]} and a {typ} under #if on combos")
                        out.append(f"#define {name} {first[1]}" if name != first[1] else "")
                        continue
                elif fm and depth_at[i] == 0 and any(g["combo"] for g in file_groups):
                    fdecls.setdefault(fm.group(1), []).append((self.file_condition(file_groups), len(out)))
                out.append(line)
                continue
            # A function body line: a final return (a function whose returns are all under ifs that are no longer folded),
            # loop bounds, declarations inside converted blocks, locals of structs with members under #if on combos.
            last = next((l for l in reversed(out) if code_part(l).strip()), "")
            if i in closes and closes[i] != "LPREVIEW_PS_OUT" and not re.match(r"^\s*return\b", code_part(last)):
                out.append(f"\treturn ( {closes[i]} )0;")
                out.append(line)
                continue
            zm = re.match(r"^(\s*)([A-Za-z_]\w*)\s+([A-Za-z_]\w*)\s*;", c)
            if zm and zm.group(2) in self.structs:
                line = f"{zm.group(1)}{zm.group(2)} {zm.group(3)} = ( {zm.group(2)} )0;"
                c = line
            for name in self.variable:
                if re.search(rf"\bfor\s*\(.*<=?\s*\(?\s*{name}\s*\)?\s*;", c):
                    if name not in self.ints:
                        self.ints.append(name)
                    line = re.sub(rf"(<=?\s*\(?\s*){name}\b", rf"\1FI_{name}", line)
                    if "[loop]" not in line:
                        line = re.sub(r"\bfor\s*\(", "[loop] for (", line, count=1)
                    c = code_part(line)
            target = next((ch for ch in chains if ch["combo"] is True and ch["depth"] == depth_at[i]), None)
            nm = NAMES_DECL.match(c)
            if target and nm and nm.group(1) not in NOT_TYPES and not SAMPLER_TYPES.match(nm.group(1)):
                typ = nm.group(1)
                for name in re.split(r"\s*,\s*", nm.group(2)):
                    key = (open_at[i], name)
                    if key in hoisted:
                        if not self.base_types(hoisted[key]) & self.base_types(typ):
                            raise NotStraightforward(f"{name} declared with two types under #if")
                    else:
                        hoisted[key] = typ
                        inserts.append((target["out"], f"{typ} {name} = ({typ})0;"))
                out.append("")
                continue
            dm = DECL.match(c)
            if target and dm and dm.group(2) not in NOT_TYPES and not c.strip().startswith("#"):
                indent, typ, name, array, eq = dm.groups()
                if SAMPLER_TYPES.match(typ):
                    raise NotStraightforward(f"a sampler declared under #if: {line.strip()}")
                if eq == "=" and re.match(r"\s*\{[^{}]*\}\s*;", c[dm.end():]):
                    line = line[:dm.end()] + re.sub(r"\{([^{}]*)\}", rf"{typ}(\1)", line[dm.end():], count=1)
                    c = code_part(line)
                level, top_comma = 0, False
                for ch_ in c[dm.end():].split(";")[0]:
                    level += {"(": 1, ")": -1}.get(ch_, 0)
                    top_comma = top_comma or (ch_ == "," and level == 0)
                if top_comma:
                    raise NotStraightforward(f"several declarations on one line: {line.strip()}")
                if array and eq == "=":
                    raise NotStraightforward(f"an initialised array under #if: {line.strip()}")
                key = (open_at[i], name)
                decl = f"{typ} {name}{array};" if array else f"{typ} {name} = ({typ})0;"
                if key in hoisted:
                    if not self.base_types(hoisted[key]) & self.base_types(typ):
                        raise NotStraightforward(f"{name} declared with two types under #if")
                else:
                    hoisted[key] = typ
                    inserts.append((target["out"], decl))
                if eq == "=":
                    out.append(indent + name + " =" + line[line.index("=", len(indent) + len(typ)) + 1:])
                else:
                    out.append("")
                continue
            out.append(line)
        if chains:
            raise NotStraightforward("unbalanced #if")
        for at, decl in sorted(inserts, key=lambda x: -x[0]):
            out.insert(at, decl)
        return merge_bindings("\n".join(out) + "\n", self.structs)

    def bool_register(self, tree):
        key = repr(tree)
        index = next((i for i, (k, _) in enumerate(self.bools) if k == key), len(self.bools))
        self.chain_bools.setdefault(self.cur_chain, set()).add(index)
        for i, (k, _) in enumerate(self.bools):
            if k == key:
                return i
        self.bools.append((key, tree))
        return len(self.bools) - 1

    def bool_for(self, expr):
        """(tree, negated): x and !x, x == v and x != v as one tree and whether the expression is its negation."""
        tree, negated = fold(self.resolve(parse_expr(expr))), False
        while True:
            if tree[0] == "!":
                tree, negated = tree[1], not negated
            elif tree[0] in ("==", "!=") and tree[2] == ("num", 0) and tree[1][0] == "combo":
                tree, negated = tree[1], negated != (tree[0] == "==")
            elif tree[0] == "==":
                tree, negated = ("!=",) + tree[1:], not negated
            else:
                break
        return tree, negated

    def branch_line(self, mode, expr, elif_, alone=False):
        """An #if / #elif as code. A bool test is one register alone (fxc keeps only `if (b)` static): a lone #if on the
        negation of another test's expression takes the else of that register, any other negation its own."""
        head = "} else " if elif_ else ""
        if mode == "bool":
            tree, negated = self.bool_for(expr)
            if tree[0] == "num":
                return f"{head}if ( {'true' if bool(tree[1]) != negated else 'false'} ) {{"
            if negated and alone:
                return f"if ( FAMILY_EB{self.bool_register(tree)} ) {{ }} else {{"
            return f"{head}if ( FAMILY_EB{self.bool_register(fold(self.resolve(parse_expr(expr))))} ) {{"
        return f"{head}FAMILY_BRANCH if ( {self.c_expr(expr)} ) {{"

    def constant_value(self, expr):
        """A preprocessor condition's value when the variable combos do not decide it, else None."""
        try:
            tree = fold(self.resolve(parse_expr(expr)))
        except NotStraightforward:
            return None
        return int(bool(tree[1])) if tree[0] == "num" else None

    def always(self, expr):
        """Whether a preprocessor condition is true whatever the variable combos are."""
        try:
            tree = fold(self.resolve(parse_expr(expr)))
        except NotStraightforward:
            return False
        return tree[0] == "num" and bool(tree[1])

    def base_types(self, typ):
        """A type name and what it can be a macro for (HALF4: half4 or float4)."""
        names, todo = set(), [typ]
        while todo and len(names) < 16:
            t = todo.pop()
            if t not in names:
                names.add(t)
                todo += [b for b in self.defines.get(t, []) if re.match(r"^\w+$", b)]
        return names

    def constant_chain(self, first, end, code):
        """The values of an #if chain's conditions when every one is a constant once the combos are in (pinned combos,
        literals), else None: such a chain stays a preprocessor #if."""
        values = []
        for c in code[first:end + 1]:
            m = re.match(r"^\s*#\s*(if|elif)\b(.*)$", c)
            if m:
                try:
                    tree = fold(self.resolve(parse_expr(m.group(2))))
                except NotStraightforward:
                    return None
                if tree[0] != "num":
                    return None
                values.append(int(bool(tree[1])))
        return values

    def file_condition(self, groups):
        """The condition under which a line inside file-scope #if chains on combos is compiled, as code."""
        parts = []
        for g in groups:
            if not g["combo"]:
                continue
            parts += [f"!( {self.c_expr(c)} )" for c in g["conds"][:g["branch"]]]
            if g["conds"][g["branch"]] is not None:
                parts.append(f"( {self.c_expr(g['conds'][g['branch']])} )")
        return " && ".join(parts) or "1"

    def merge_functions(self, out, functions):
        for signature, cases in functions.items():
            if len(cases) < 2:
                continue
            header = cases[0][0]
            name, params = header[2], header[3].strip()
            if header[1] == "void" or re.search(r"\b(inout|out)\b|[=\[\]]", params):
                raise NotStraightforward(f"cannot dispatch {signature}")
            args = ", ".join(p.split()[-1] for p in params.split(",") if p.strip())
            out.extend([signature, "{"])
            for k, (decl, cond, at) in enumerate(cases):
                impl = f"{name}__impl{k}"
                out[at] = f"{decl[1]} {impl}( {params} )"
                call = f"return {impl}( {args} );"
                if k < len(cases) - 1:
                    # A static bool branch also permits texture reads in the callee.
                    tree = fold(self.resolve(parse_expr(cond)))
                    call = f"if ( FAMILY_EB{self.bool_register(tree)} ) {call}"
                out.append("    " + call)
            out.append("}")

    def merged(self, out, fdefs, fdecls):
        """The outermost file-scope #if on combos ends. A name declared or defined under more than one condition becomes
        a macro selecting its values: each declaration renamed (<name>__f<k>), each definition's body; where none
        applies, its earlier definition, or one of the values (code there does not use it, unless it tests it)."""
        merged = []
        for name in list(dict.fromkeys(list(fdecls) + list(fdefs))):
            decls, defs = fdecls.get(name, []), fdefs.get(name, [])
            if len(decls) + len(defs) < 2 and not defs:
                continue
            values = []
            for k, (cond, at) in enumerate(decls):
                out[at] = re.sub(rf"\b{name}\b", f"{name}__f{k}", out[at], count=1)
                values.append((at, cond, f"{name}__f{k}"))
            values += [(at, cond, f"( {body or 1} )") for cond, body, at in defs]
            for cond, body, at in defs:
                out[at] = ""
            values.sort(key=lambda v: v[0])
            before = self.defines.get(name)
            if before:
                fallback = f"( {before[-1] or 1} )"
            else:
                if defs and re.search(rf"#\s*if(n?def\s+{name}\b|.*\bdefined\s*\(?\s*{name}\b)", self.text):
                    raise NotStraightforward(f"{name} is defined under an #if on combos, and tested")
                fallback = values[-1][2]
            text = fallback
            for at, cond, value in reversed(values):
                text = f"( ( {cond} ) ? {value} : {text} )"
            # After its last declaration or definition (code inside the #if uses it there).
            last = max(v[0] for v in values) + 1
            merged.append((last, f"#define {name} {text}"))
            if before:
                merged.append((last, f"#undef {name}"))
            if defs:
                self.defines[name] = [text]
            try:
                self.derived[name] = self.resolve(parse_expr(text))
            except NotStraightforward:
                self.derived[name] = ("name", name)
        return merged


def used_registers(listing, combo):
    """Past the last float constant register a program uses: its constant table's (but g_FamilyCombo, at c<combo>),
    and every one its instructions and defs name (the table leaves some out)."""
    end = 0
    for m in re.finditer(r"^//\s+(\w+)\s+c(\d+)\s+(\d+)\s*$", listing, re.M):
        if m.group(1) != "g_FamilyCombo":
            end = max(end, int(m.group(2)) + int(m.group(3)))
    for line in listing.splitlines():
        if not line.lstrip().startswith("//"):
            end = max([end] + [int(n) + 1 for n in re.findall(r"\bc(\d+)\b", line) if int(n) < combo])
    return end


class Family:
    def ident(self):
        return self.name + self.ident_suffix

    def __init__(self, path):
        path, _, variant = path.partition("@")
        self.ident_suffix = ""
        self.auto_source = None
        self.int_combos = False
        self.demote = set()
        if path.startswith("auto:"):
            self.path, self.name, self.register, lines = None, path[5:], None, [""]
            self.cfg = combos.Config(shader_source(self.name), self.name)
        else:
            self.path = Path(path).resolve()
            lines = self.path.read_text(encoding="latin-1").splitlines()
            m = re.match(r'^//\s*FAMILY:\s*"(\w+)"\s+"([^"]+)"\s+"c(\d+)"', lines[0])
            if not m:
                raise SystemExit(f"{path}: no FAMILY line")
            self.name, self.register = m.group(1), int(m.group(3))
            self.cfg = combos.Config(self.path.parent / m.group(2), self.name)
        self.target = {"ps":"ps_3_0","vs":"vs_3_0"}[self.cfg.profile[:2]]
        self.only = {}
        for item in filter(None, variant.split(",")):
            name, _, value = item.partition("=")
            self.only[name] = int(value)
            self.ident_suffix += f"_{name}{value}"
        for line in lines[1:]:
            m = re.match(r"^//\s*FAMILY_ONLY:\s*(.*)$", line)
            if m:
                for item in m.group(1).split():
                    name, _, value = item.partition("=")
                    self.only[name] = int(value)
        # (name, lo, hi, slot): slot -1 is a literal combo (lo, or its FAMILY_ONLY value)
        self.vars = []
        slots = 0
        for name, lo, hi in self.cfg.defines:
            if name in self.only:
                if not lo <= self.only[name] <= hi:
                    raise SystemExit(f"{path}: FAMILY_ONLY {name} is out of its range")
                self.vars.append((name, lo, hi, -1))
            elif lo == hi:
                self.vars.append((name, lo, hi, -1))
            else:
                self.vars.append((name, lo, hi, slots))
                slots += 1
        self.regs = max(1, (slots + 3) // 4)
        names = [v[0] for v in self.vars]
        for name in self.only:
            if name not in names:
                raise SystemExit(f"{path}: FAMILY_ONLY {name} is not a combo")
        # The bool registers: (macro, tree over the combos); FAMILY_BOOL items NAME (the combo is not 0), !NAME (it is 0),
        # NAME!=<v>, NAME==<v>.
        self.bools = []
        for line in lines[1:]:
            m = re.match(r"^//\s*FAMILY_BOOL:\s*(.*)$", line)
            if not m:
                continue
            for item in m.group(1).split():
                bm = re.match(r"^(!?)(\w+?)(?:(==|!=)(\d+))?$", item)
                if not bm or bm.group(2) not in names:
                    raise SystemExit(f"{path}: FAMILY_BOOL {item} is not a combo")
                name, value = bm.group(2), int(bm.group(4)) if bm.group(3) else 0
                equal = bm.group(1) == "!" or bm.group(3) == "=="
                macro = f"FB_{name}_{'IS' if equal else 'NOT'}_{value}" if value else f"FB_NOT_{name}" if equal else f"FB_{name}"
                self.bools.append((macro, ("==" if equal else "!=", self.combo_node(name), ("num", value))))
        self.bool_base = 0
        for line in lines[1:]:
            m = re.match(r"^//\s*FAMILY_BOOL_BASE:\s*(\d+)\s*$", line)
            if m:
                self.bool_base = int(m.group(1))
        self.ints = []
        for line in lines[1:]:
            m = re.match(r"^//\s*FAMILY_INT:\s*(.*)$", line)
            if m:
                self.ints += m.group(1).split()
        for name in self.ints:
            if name not in names:
                raise SystemExit(f"{path}: FAMILY_INT {name} is not a combo")
        self.int_base = 1 if self.cfg.profile.startswith("vs") else 0
        self.spec = []
        for line in lines[1:]:
            m = re.match(r"^//\s*FAMILY_SPECIALIZE:\s*(.*)$", line)
            if m:
                self.spec += m.group(1).split()
        for name in self.spec:
            if next((v[3] for v in self.vars if v[0] == name), -1) < 0:
                raise SystemExit(f"{path}: FAMILY_SPECIALIZE {name} is not a combo with more than one value")
        self.variants = self.spec_variants() if self.spec else []
        if len(self.variants) > MAX_VARIANTS:
            raise SystemExit(f"{path}: FAMILY_SPECIALIZE gives {len(self.variants)} variants, more than {MAX_VARIANTS}")
        if self.path:
            self.check_limits()

    def combo_node(self, name):
        i, (_, lo, hi, slot) = next((i, v) for i, v in enumerate(self.vars) if v[0] == name)
        return ("combo", name, i) if slot >= 0 else ("num", self.only.get(name, lo))

    def check_limits(self):
        if self.bool_base + len(self.bools) > 16:
            raise NotStraightforward(f"{len(self.bools)} bool registers from b{self.bool_base}: more than b15")
        if self.int_base + len(self.ints) > 16:
            raise NotStraightforward("too many int registers")

    def spec_variants(self):
        """The values of the FAMILY_SPECIALIZE combos that the program's kept combos have, sorted."""
        found = set()
        for combo in self.members():
            values = self.cfg.values(combo)
            found.add(tuple(values[name] for name in self.spec))
        return sorted(found)

    def members(self):
        """The kept combos this program serves."""
        data, dynamic, keys, where = vcs.retail(self.name)
        if (self.cfg.total, self.cfg.num_dynamic) != vcs.header(data)[1:3]:
            raise ValueError(f"{self.name}: VCS combo counts differ from the index classes")
        blocks = {}
        for key, target in keys:
            if target not in blocks:
                blocks[target] = sorted(vcs.static_combo(data, target, *where[target], dynamic))
            for index in blocks[target]:
                combo = key * dynamic + index
                if self.includes(combo):
                    yield combo

    def includes(self, combo):
        if not self.only:
            return True
        values = self.cfg.values(combo)
        return all(values[name] == value for name, value in self.only.items())

    def source(self):
        """(directory, file name) of the program's source: the family source, or auto:'s conversion."""
        if self.path:
            return self.path.parent, self.path.name
        if self.auto_source is None:
            conv = Converter(self, self.demote)
            text = conv.convert()
            self.bool_chains = conv.bool_chains
            self.chain_bools = conv.chain_bools
            self.bools = [(f"FAMILY_EB{i}", tree) for i, (_, tree) in enumerate(conv.bools)]
            self.ints = conv.ints
            own = [int(b) for name, b in re.findall(r"\bbool\s+(\w+)\s*:\s*register\s*\(\s*b(\d+)\s*\)", text)
                   if not name.startswith("g_FamilyBool") and len(re.findall(rf"\b{name}\b", text)) > 1]
            self.bool_base = max(own) + 1 if own else 0
            directory = fxcclient.WORK / "family"
            directory.mkdir(exist_ok=True)
            name = f"{self.ident()}.fxc"
            (directory / name).write_text(text, encoding="latin-1")
            self.auto_source = (directory, name)
        return self.auto_source

    def macros(self, values=None):
        """The /D list: draw-time registers, or with values (a combo's) every combo, bool and int as a literal."""
        out = [("FAMILY_BRANCH", "" if values is not None else "[branch]"), ("FAMILY_COMBO_REG", f"c{self.register}"), ("FAMILY_COMBO_REGS", self.regs),
               ("FAMILY_BOOLS", len(self.bools)), ("CENTROIDMASK", self.cfg.centroid)]
        for name, lo, hi, slot in self.vars:
            if values is not None:
                value = str(values[name])
            else:
                value = str(self.only.get(name, lo)) if slot < 0 else f"(g_FamilyCombo[{slot // 4}].{'xyzw'[slot % 4]})"
                if slot >= 0 and self.int_combos:
                    value = f"((int){value})"
            out.append((name, value))
        for i, (macro, tree) in enumerate(self.bools):
            out.append((macro, ("true" if eval_expr(tree, values) else "false") if values is not None
                        else f"(g_FamilyBool{min(self.bool_base + i, 15)})"))
        for i, name in enumerate(self.ints):
            out.append((f"FI_{name}", str(values[name]) if values is not None else f"(g_FamilyInt{self.int_base + i})"))
        out += [("main", "main"), ("SHADER_MODEL_" + self.cfg.profile.upper(), 1)]
        return out

    def compile(self, server):
        limit = CONSTANT_LIMIT.get(self.target, CONSTANT_LIMIT[self.target[:2]])
        if self.path:
            if self.register + self.regs > limit:
                raise SystemExit(f"{self.path.name}: combo registers c{self.register}.. pass c{limit - 1}")
            return self._compile(server)
        # auto: its combo registers past every register a first compile (with them at the top of the profile's) shows
        # the program using.
        self.source()
        self.register = limit - self.regs
        listing = server.disassemble(self._compile(server))
        self.register = used_registers(listing, self.register)
        if self.register + self.regs > limit:
            raise NotStraightforward("no constant registers left for its combos")
        return self._compile(server)

    def first_compile(self, server):
        """auto: as compile, the combos ints when a float makes a call ambiguous (an overload on int and bool), and with
        more bool tests than registers, sampling chains that fxc takes as [branch] ifs (the samples' coordinates are
        inputs) moved off the bools, last first."""
        if not self.path:
            for _ in range(17):
                try:
                    code = self.compile(server)
                    if self.bool_base + len(self.bools) <= 16:
                        self.check_limits()
                        return code
                    break
                except NotStraightforward as e:
                    m = re.search(r"X4509: invalid register semantic 'b(\d+)'", str(e))
                    if "X3067" in str(e) and not self.int_combos:
                        self.int_combos = True
                    elif m:
                        # A bool tested under the source's own dynamic flow control: those chains take [branch] ifs.
                        k = int(m.group(1)) - self.bool_base
                        lines = {line for line, used in self.chain_bools.items() if k in used} - self.demote
                        if not lines:
                            raise
                        self.demote |= lines
                        self.auto_source = None
                    else:
                        raise
            for line in reversed(self.bool_chains):
                if self.bool_base + len(self.bools) <= 16:
                    break
                self.demote.add(line)
                self.auto_source = None
                try:
                    self.compile(server)
                except NotStraightforward:
                    self.demote.discard(line)
                    self.auto_source = None
                    self.source()
        code = self.compile(server)
        self.check_limits()
        return code

    def _compile(self, server, values=None):
        directory, source = self.source()
        hr, code, errors = server.compile(directory, source, self.target, self.macros(values))
        if hr:
            if not self.path and values is None:
                last = [l for l in errors.strip().splitlines() if "error" in l] or errors.strip().splitlines() or [""]
                raise NotStraightforward(f"compile failed ({hr:#x}): {last[0][-300:]}")
            raise SystemExit(f"{source}: compile failed ({hr:#x})\n{errors}")
        return code


def fnv1a64(code):
    value = 14695981039346656037
    for byte in code:
        value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
    return value


def stock_hashes(fam):
    """Only bytecode from stock combos covered by this set of pins.

    Aliases share a block of dynamic programs but can have different static
    combo values. A given block needs indexing only once per family.
    """
    data, dynamic, keys, where = vcs.retail(fam.name)
    if (fam.cfg.total, fam.cfg.num_dynamic) != vcs.header(data)[1:3]:
        raise ValueError(f"{fam.name}: VCS combo counts differ from the index classes")
    fam.centroid = vcs.header(data)[4]
    static_pins = {n: fam.only[n] for n, _, _ in fam.cfg.static if n in fam.only}
    dynamic_pins = {n: fam.only[n] for n, _, _ in fam.cfg.dynamic if n in fam.only}

    def matches(combo, pins):
        values = fam.cfg.values(combo)
        return all(values[n] == v for n, v in pins.items())

    keep = {i for i in range(dynamic) if matches(i, dynamic_pins)}
    blocks = {target for key, target in keys if matches(key * dynamic, static_pins)}
    unique = set()
    for target in sorted(blocks):
        for index, code in vcs.static_combo(data, target, *where[target], dynamic).items():
            if index in keep:
                unique.add(code)
    if not unique:
        raise ValueError(f"{fam.ident()}: no stock members")
    return sorted(map(fnv1a64, unique))


def table(families, codes):
    lines = ["// Generated by devtools/shaderfamilies/family.py from materialsystem/stdshaders/*_family.fxc and auto: families: do not edit.",
             "// Trailing fields are static count, dynamic count, sorted FNV-1a hashes, hash count, source model and centroid mask.", ""]
    for fam, code in zip(families, codes):
        ident = fam.ident()
        hashes = stock_hashes(fam)
        lines.append(f"static const uint64 s_family_{ident}_hashes[] = {{")
        for i in range(0, len(hashes), 5):
            lines.append("\t" + ", ".join(f"0x{h:016x}ULL" for h in hashes[i:i + 5]) + ",")
        lines.append("};")
        words = [int.from_bytes(code[i:i + 4], "little") for i in range(0, len(code), 4)]
        lines.append(f"static const uint32 s_family_{ident}_code[] = {{")
        for i in range(0, len(words), 8):
            lines.append("\t" + ", ".join(f"0x{w:08x}" for w in words[i:i + 8]) + ",")
        lines.append("};")
        lines.append(f"static const MtlFamilyCombo s_family_{ident}_combos[] = {{")
        for name, lo, hi, slot in fam.vars:
            n = fam.int_base + fam.ints.index(name) if name in fam.ints else -1
            spec = fam.spec.index(name) if name in fam.spec else -1
            lines.append(f'\t{{ "{name}", {lo}, {hi}, {slot}, {n}, {fam.only.get(name, lo)}, {spec} }},')
        lines.append("};")
        if fam.bools:
            programs = [expr_program(tree) for _, tree in fam.bools]
            lines.append(f"static const int16 s_family_{ident}_boolcode[] = {{")
            for p in programs:
                lines.append("\t" + ", ".join(str(x) for x in p) + ",")
            lines.append("};")
            lines.append(f"static const MtlFamilyBool s_family_{ident}_bools[] = {{")
            first = 0
            for i, p in enumerate(programs):
                lines.append(f"\t{{ {fam.bool_base + i}, {first}, {len(p) // 2} }},")
                first += len(p)
            lines.append("};")
        if fam.variants:
            lines.append(f"static const uint8 s_family_{ident}_variants[] = {{")
            for v in fam.variants:
                lines.append("\t" + ", ".join(str(x) for x in v) + ",")
            lines.append("};")
        lines.append("")
    lines.append("static const MtlFamilyInfo s_mtlFamilies[] = {")
    for fam in families:
        ident = fam.ident()
        bools = (f"s_family_{ident}_bools, ARRAYSIZE( s_family_{ident}_bools ), s_family_{ident}_boolcode, " if fam.bools
                 else "nullptr, 0, nullptr, ")
        variants = (f"s_family_{ident}_variants, {len(fam.variants)}, {len(fam.spec)}" if fam.variants else "nullptr, 0, 0")
        lines.append(f'\t{{ "{fam.name}", {"true" if fam.cfg.profile.startswith("vs") else "false"}, '
                     f"s_family_{ident}_code, ARRAYSIZE( s_family_{ident}_code ), {fam.register}, {fam.regs}, "
                     f"s_family_{ident}_combos, ARRAYSIZE( s_family_{ident}_combos ), {bools}{variants}, "
                     f"{fam.cfg.total // fam.cfg.num_dynamic}, {fam.cfg.num_dynamic}, "
                     f"s_family_{ident}_hashes, ARRAYSIZE( s_family_{ident}_hashes ), {fam.cfg.profile[3]}, {fam.centroid} }},")
    lines.append("};")
    return "\n".join(lines) + "\n"


def drawn_combos(lists):
    """{shader name: combos} the pair lists name (glshaders.cfg: the static index counts combos, so a combo is the sum)."""
    out = {}
    for path in lists:
        text = Path(path).read_text(errors="replace")
        for block in re.findall(r'"\d+"\s*\{(.*?)\}', text, re.S):
            kv = dict(re.findall(r'"(\w+)"\s+"([^"]*)"', block))
            for st in ("vs", "ps"):
                if st in kv:
                    out.setdefault(kv[st], set()).add(int(kv[st + "_static"]) + int(kv[st + "_dynamic"]))
    return out


OUTPUT = re.compile(r"^\s*(?:dcl_\w+\s+)?(?:mov|dcl_\w+)\s+(o(?:_[\w+]+|\d+|T\d|D\d|C\d|Fog|Pts|Depth))\b")


def outputs_by_semantic(listing):
    """A vs_3_0 listing with its output registers named by their semantics (ToGL links varyings by semantic, and fxc
    numbers the registers of a family's larger output struct differently)."""
    names = {}
    for sem, reg in re.findall(r"^\s*dcl_(\w+)\s+o(\d+)", listing, re.M):
        names.setdefault(reg, []).append(sem)
    if not names:
        return listing
    return re.sub(r"\bo(\d+)\b", lambda m: "o_" + "+".join(names.get(m.group(1), [m.group(1)])), listing)


def extra_outputs_out(retail, family):
    """The family listing without the outputs retail's program does not write (the members of an output struct that
    other combos' branches write; zero here, and tometal binds a member's own outputs only)."""
    written = {m.group(1) for m in map(OUTPUT.match, retail.splitlines()) if m}
    written |= set(re.findall(r"\b(o(?:_[\w+]+|\d+|T\d|D\d|C\d|Fog|Pts|Depth))\b", retail))
    family = re.sub(r"__f\d+\b", "", family)		# a name declared under more than one condition (Converter.merged)
    return "\n".join(l for l in family.splitlines() if not ((m := OUTPUT.match(l)) and m.group(1) not in written))


def by_register(listing):
    """Views overlaid on a constant or sampler register can have different names."""
    return re.sub(r"^(//\s+)\w+(\s+)([cs]\d+)(\s+\d+\s*)$", r"\1binding_\3\2\3\4", listing, flags=re.M)


def check(families, lists, sample, jobs, diff=False):
    """Each member combo compiled from the family source with literal values, against retail's program."""
    import equiv
    drawn = drawn_combos(lists) if lists else {}
    pool = fxcclient.Pool(jobs)
    bad_total = 0
    try:
        server = pool.servers[0]
        for fam in families:
            try:
                fam.first_compile(server)
            except NotStraightforward as e:
                print(f"{fam.ident()}: no automatic family: {e}")
                bad_total += 1
                continue
            data, dynamic_count, keys, where = vcs.retail(fam.name)
            targets = dict(keys)
            members = list(fam.members())
            if lists:
                want = sorted(set(members).intersection(drawn.get(fam.name, ())))
            elif sample and sample < len(members):
                want = sorted(random.Random(42).sample(members, sample))
            else:
                want = members
            if not want:
                raise SystemExit(f"{fam.ident()}: no matching members")

            def one(server, combo):
                key = combo // dynamic_count
                if key not in targets:
                    return combo, "not in retail"
                block = vcs.static_combo(data, targets[key], *where[targets[key]], dynamic_count)
                code = block.get(combo % dynamic_count)
                if code is None:
                    return combo, "not in retail"
                directory, source = fam.source()
                hr, out, errors = server.literal(directory, source, fam.cfg.profile, fam.macros(fam.cfg.values(combo)), code)
                if hr:
                    return combo, "compile failed: " + next((line for line in errors.splitlines() if "error" in line), errors.strip()[-300:])
                if out == code:
                    return combo, None
                a = outputs_by_semantic(server.disassemble(code))
                b = extra_outputs_out(a, outputs_by_semantic(server.disassemble(out)))
                a, b = by_register(a), by_register(b)
                same, reason = equiv.compare(a, b)
                if not same and diff:
                    import difflib
                    reason += "\n" + "\n".join(difflib.unified_diff(equiv.normalise(a)[0], equiv.normalise(b)[0], "retail",
                                                                      "family", lineterm="", n=1))
                return combo, None if same else reason

            results = list(pool.map(one, want))
            bad = [(c, r) for c, r in results if r]
            bad_total += len(bad)
            print(f"{fam.ident()}: {len(results) - len(bad)}/{len(results)} combos equivalent to retail")
            for c, r in bad[:1 if diff else 4]:
                print(f"    combo {c} {fam.cfg.values(c)}: {r}")
    finally:
        pool.close()
    return 1 if bad_total else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build")
    b.add_argument("--jobs", type=int, choices=range(1, 7), default=6)
    b.add_argument("out", type=Path)
    b.add_argument("sources", nargs="+")
    a = sub.add_parser("asm")
    a.add_argument("source")
    s = sub.add_parser("source")
    s.add_argument("source")
    c = sub.add_parser("check")
    c.add_argument("sources", nargs="+")
    c.add_argument("--list", dest="lists", action="append", default=[])
    c.add_argument("--sample", type=int, default=0)
    c.add_argument("--jobs", type=int, choices=range(1, 7), default=6)
    c.add_argument("--diff", action="store_true", help="print the normalised difference of a mismatching combo")
    args = parser.parse_args()
    if args.cmd == "check":
        if args.sample < 0:
            parser.error("--sample must be nonnegative")
        return check([Family(s) for s in args.sources], args.lists, args.sample, args.jobs, args.diff)
    if args.cmd == "source":
        fam = Family(args.source)
        try:
            print(fam.source()[0].joinpath(fam.source()[1]).read_text(encoding="latin-1"))
        except NotStraightforward as e:
            raise SystemExit(f"{fam.name}: no automatic family: {e}")
        return 0
    if args.cmd == "asm":
        server = fxcclient.Server()
        try:
            fam = Family(args.source)
            try:
                print(server.disassemble(fam.first_compile(server)))
            except NotStraightforward as e:
                raise SystemExit(f"{fam.name}: no automatic family: {e}")
            return 0
        finally:
            server.close()

    def compile_family(server, fam):
        try:
            return fam.first_compile(server)
        except NotStraightforward as e:
            raise SystemExit(f"{fam.ident()}: no automatic family: {e}")

    families = [Family(s) for s in args.sources]
    if len({f.ident() for f in families}) != len(families):
        parser.error("duplicate family identifier")
    pool = fxcclient.Pool(min(args.jobs, len(families)))
    try:
        codes = list(pool.map(compile_family, families))
        server = pool.servers[0]
        args.out.write_text(table(families, codes))
        for fam, code in zip(families, codes):
            listing = server.disassemble(code)
            m = re.search(r"approximately \d+ instruction slots used( \(\d+ texture, \d+ arithmetic\))?", listing)
            print(f"{fam.ident()}: {len(code)} bytes, {m.group(0) if m else '?'}; combos from c{fam.register}, {fam.regs} registers"
                  + (f", {len(fam.bools)} bools from b{fam.bool_base}" if fam.bools else ""))
    finally:
        pool.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
