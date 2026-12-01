#!/usr/bin/env python3
"""Generate the x86bridge Source interface adapters.

Inputs: two abidump JSON files (guest = i686 MSVC view of the SDK/Mapbase headers the mod
was built with, host = arm64 view of this tree's headers), the interface list and the
annotation file. Output: C++ sources for bridge/generated (or bridge/tests/generated) and a
coverage table. See docs/native-abi-adapters.md.

Guest slots always come from the guest dump's MSVC vftable layout. Host methods are matched
to guest methods by name and signature, never by slot number.
"""
import argparse
import collections
import json
import os
import re
import shlex
import sys

# ------------------------------------------------------------------------------------------
# annotations


class Annotations:
    def __init__(self, path):
        self.mirror = set()
        self.types = {}            # type/typedef name -> (policy, args)
        self.iface_dir = {}        # iface -> set of directions
        self.methods = []          # (iface, selector, target, policy, args)
        if path and os.path.exists(path):
            self.parse(path)

    def parse(self, path):
        for lineno, raw in enumerate(open(path), 1):
            line = raw.split('#', 1)[0].strip()
            if not line:
                continue
            words = shlex.split(line)
            head = words[0]
            if head == 'mirror':
                self.mirror.update(words[1:])
            elif head == 'type':
                self.types[words[1]] = (words[2], kv(words[3:]))
            elif head == 'iface':
                args = kv(words[2:])
                d = args.get('dir', 'both')
                self.iface_dir[words[1]] = set() if d == 'none' else ({'g2h', 'h2g'} if d == 'both' else {d})
            elif '::' in head:
                iface, _, selector = head.rpartition('::')
                if len(words) < 3:
                    sys.exit(f'{path}:{lineno}: expected "<Iface>::<method> <target> <policy>"')
                self.methods.append((iface, selector, words[1], words[2], kv(words[3:])))
            else:
                sys.exit(f'{path}:{lineno}: cannot parse {line!r}')

    def for_method(self, iface_names, m):
        """Annotations that apply to method m of an interface whose class chain is iface_names."""
        out = []
        for iface, selector, target, policy, args in self.methods:
            if iface not in iface_names and iface != '*':
                continue
            if '(' in selector:
                if selector != m['key']:
                    continue
            elif selector != m['name']:
                continue
            out.append((target, policy, args))
        return out


def kv(words):
    out = {}
    for w in words:
        k, _, v = w.partition('=')
        out[k] = v
    return out


# ------------------------------------------------------------------------------------------
# helpers

def mangle(name):
    return re.sub(r'[^A-Za-z0-9_]', '_', name.replace('::', '__'))


def cstr(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'


def spell(t):
    return t['spelling']


def is_iface_record(t, ifaces):
    return t.get('kind') == 'record' and t.get('record') in ifaces


class Unsupported(Exception):
    pass


# ------------------------------------------------------------------------------------------
# record layout identity

class Layouts:
    def __init__(self, guest, host):
        self.g = guest['records']
        self.h = host['records']
        self.cache = {}

    def identical(self, name, hname=None):
        hname = hname or name
        key = (name, hname)
        if key in self.cache:
            return self.cache[key]
        self.cache[key] = False  # recursion guard
        ok = self._identical(self.g.get(name), self.h.get(hname))
        self.cache[key] = ok
        return ok

    def _identical(self, g, h):
        if not g or not h:
            return False
        if g['size'] != h['size'] or g['dynamic'] or h['dynamic']:
            return False
        if len(g['fields']) != len(h['fields']) or len(g['bases']) != len(h['bases']):
            return False
        for gb, hb in zip(g['bases'], h['bases']):
            if gb['offset'] != hb['offset'] or not self.identical(gb['name'], hb['name']):
                return False
        for gf, hf in zip(g['fields'], h['fields']):
            if gf['offset_bits'] != hf['offset_bits'] or gf.get('bit_width') != hf.get('bit_width'):
                return False
            if not self.same_scalar_type(gf['type'], hf['type']):
                return False
        return True

    def same_scalar_type(self, g, h):
        if g['kind'] != h['kind']:
            return False
        k = g['kind']
        if k in ('int', 'bool', 'float', 'double', 'ldouble', 'simd'):
            return g.get('size') == h.get('size') and not g.get('wchar') and not h.get('wchar')
        if k == 'array':
            return g.get('count') == h.get('count') and self.same_scalar_type(g['element'], h['element'])
        if k == 'record':
            return g.get('complete') and h.get('complete') and self.identical(g['record'], h['record'])
        return False  # pointers, references, member pointers


# ------------------------------------------------------------------------------------------
# conversions


class Conv:
    """How one parameter or return value crosses. Subclasses emit code for both directions."""
    annotated = False
    heuristic = False

    def __init__(self, g, h):
        self.g, self.h = g, h

    @property
    def dwords(self):
        size = self.g.get('size') or 4
        return (size + 3) // 4


def scalar_cast_from_guest(g, expr):
    size = g.get('size', 4)
    if g['kind'] == 'bool':
        return f'(({expr}) & 0xff) != 0'
    signed = g.get('signed', False)
    if g.get('wchar'):
        return f'(wchar_t)(uint16_t)({expr})'
    if size == 1:
        return f'({"int8_t" if signed else "uint8_t"})({expr})'
    if size == 2:
        return f'({"int16_t" if signed else "uint16_t"})({expr})'
    return f'({"int32_t" if signed else "uint32_t"})({expr})'


class ScalarConv(Conv):
    def g2h_param(self, ctx, i, var):
        g, h = self.g, self.h
        hs = spell(h)
        k = g['kind']
        if k == 'float':
            return [f'float {var}; {{ uint32_t w = xb::arg(t, {i}); memcpy(&{var}, &w, 4); }}'], f'({hs}){var}', 1
        if k in ('double', 'ldouble'):
            return [f'double {var}; {{ uint64_t w = xb::arg(t, {i}) | (uint64_t(xb::arg(t, {i + 1})) << 32); memcpy(&{var}, &w, 8); }}'], f'({hs}){var}', 2
        if g.get('size') == 8:
            return [f'uint64_t {var} = xb::arg(t, {i}) | (uint64_t(xb::arg(t, {i + 1})) << 32);'], f'({hs}){var}', 2
        return [f'auto {var} = {scalar_cast_from_guest(g, f"xb::arg(t, {i})")};'], f'({hs}){var}', 1

    def h2g_param(self, ctx, var):
        g, h = self.g, self.h
        k = g['kind']
        if k == 'float':
            return [f'c.f32((float){var});']
        if k in ('double', 'ldouble'):
            return [f'c.f64((double){var});']
        if g.get('size') == 8:
            return [f'c.u64((uint64_t){var});']
        if k == 'bool':
            return [f'c.u32({var} ? 1u : 0u);']
        if h.get('size', 4) > 4:
            return [f'c.u32(xb::narrow((uint64_t){var}, {str(bool(g.get("signed"))).lower()}, {cstr(ctx.what)}));']
        if g.get('wchar'):
            return [f'c.u32((uint16_t){var});']
        return [f'c.u32((uint32_t){var});']

    def g2h_ret(self, ctx, call):
        g, h = self.g, self.h
        k = g['kind']
        if k in ('float', 'double', 'ldouble'):
            return [f'xb::ret_fp(t, (double)({call}));'], 'RET_FLOAT' if k == 'float' else 'RET_DOUBLE'
        if g.get('size') == 8:
            return [f'xb::ret_u64(t, (uint64_t)({call}));'], 'RET_U64'
        if k == 'bool':
            return [f'xb::ret_u32(t, ({call}) ? 1u : 0u);'], 'RET_U32'
        if h.get('size', 4) > 4:
            return [f'xb::ret_u32(t, xb::narrow((uint64_t)({call}), {str(bool(g.get("signed"))).lower()}, {cstr(ctx.what)}));'], 'RET_U32'
        return [f'xb::ret_u32(t, (uint32_t)({call}));'], 'RET_U32'

    def h2g_ret(self, ctx):
        g, h = self.g, self.h
        hs = spell(h)
        k = g['kind']
        if k == 'float':
            return [], 'X86B_RET_FLOAT', f'({hs})r.f'
        if k in ('double', 'ldouble'):
            return [], 'X86B_RET_DOUBLE', f'({hs})r.d'
        if g.get('size') == 8:
            return [], 'X86B_RET_U64', f'({hs})r.u64'
        return [], 'X86B_RET_U32', f'({hs})({scalar_cast_from_guest(g, "r.u32")})'

    @property
    def retkind(self):
        k = self.g['kind']
        if k == 'float':
            return 'RET_FLOAT'
        if k in ('double', 'ldouble'):
            return 'RET_DOUBLE'
        return 'RET_U64' if self.g.get('size') == 8 else 'RET_U32'


class PodValueConv(Conv):
    """Record passed by value with identical layout on both sides."""

    def g2h_param(self, ctx, i, var):
        hs = spell(self.h)
        return [f'auto {var} = xb::load<{hs}>(xb::arg_addr(t, {i}));'], var, self.dwords

    def h2g_param(self, ctx, var):
        return [f'c.bytes(&{var}, sizeof({var}));']

    def g2h_ret(self, ctx, call):
        hs = spell(self.h)
        return [f'{{ {hs} r_ = {call}; memcpy(x86b_host(sret), &r_, sizeof(r_)); xb::ret_u32(t, sret); }}'], 'RET_SRET'

    def h2g_ret(self, ctx):
        hs = spell(self.h)
        return [f'x86b_gptr sret = c.sret(sizeof({hs}));'], 'X86B_RET_U32', f'xb::load<{hs}>(x86b_host(sret))'

    retkind = 'RET_SRET'
    sret = True


class PtrConv(Conv):
    """Base for pointer and reference kinds."""
    dwords = 1
    retkind = 'RET_U32'

    @property
    def is_ref(self):
        return self.h['kind'] in ('ref', 'rref')

    def pointee_spelling(self):
        return spell(self.h['pointee'])

    def host_from(self, expr_ptr):
        """C++ expression turning a host pointer expression into the host parameter value."""
        return f'*{expr_ptr}' if self.is_ref else expr_ptr

    def host_ptr(self, var):
        return f'&{var}' if self.is_ref else var


class PodPtrConv(PtrConv):
    def __init__(self, g, h, count=None, const=False):
        super().__init__(g, h)
        self.count = count
        self.const = const

    def size_expr(self, ctx):
        ps = self.pointee_spelling()
        base = 'char' if self.h['pointee']['kind'] == 'void' else ps
        n = ctx.count_expr(self.count) if self.count else '1'
        return f'sizeof({base}) * (size_t)({n})'

    def g2h_param(self, ctx, i, var):
        ps = self.pointee_spelling()
        return [f'auto *{var} = xb::gptr<{ps}>(xb::arg(t, {i}));'], self.host_from(var), 1

    def h2g_param(self, ctx, var):
        p = self.host_ptr(var)
        fn = 'in' if self.const else 'inout'
        cast = '(const void *)' if self.const else '(void *)'
        return [f'c.ptr(c.{fn}({cast}{p}, {self.size_expr(ctx)}));']

    def g2h_ret(self, ctx, call):
        ps = self.pointee_spelling()
        if self.is_ref:
            return [f'{{ {ps} &r_ = {call}; x86b_gptr g_ = x86b_guest(&r_); xb::ret_u32(t, g_ ? g_ : xb::ret_slot(&r_, sizeof(r_))); }}'], 'RET_U32'
        return [f'{{ {ps} *r_ = {call}; x86b_gptr g_ = x86b_guest(r_); xb::ret_u32(t, g_ || !r_ ? g_ : xb::ret_slot(r_, sizeof(*r_))); }}'], 'RET_U32'

    def h2g_ret(self, ctx):
        ps = self.pointee_spelling()
        return [], 'X86B_RET_U32', self.host_from(f'xb::gptr<{ps}>(r.u32)')


class StringConv(PtrConv):
    """const char * (NUL-terminated)."""

    def g2h_param(self, ctx, i, var):
        return [f'const char *{var} = xb::gptr<const char>(xb::arg(t, {i}));'], f'({spell(self.h)}){var}', 1

    def h2g_param(self, ctx, var):
        return [f'c.ptr(c.str({var}));']

    def g2h_ret(self, ctx, call):
        return [f'xb::ret_u32(t, xb::intern({call}));'], 'RET_U32'

    def h2g_ret(self, ctx):
        return [], 'X86B_RET_U32', f'({spell(self.h)})xb::gptr<const char>(r.u32)'


class BufConv(PtrConv):
    """Mutable char / byte buffer with a size parameter."""

    def __init__(self, g, h, count):
        super().__init__(g, h)
        self.count = count

    def g2h_param(self, ctx, i, var):
        ps = self.pointee_spelling()
        return [f'auto *{var} = xb::gptr<{ps}>(xb::arg(t, {i}));'], var, 1

    def h2g_param(self, ctx, var):
        n = ctx.count_expr(self.count)
        return [f'c.ptr(c.inout((void *){var}, ({var} && ({n}) > 0) ? (size_t)({n}) : 0));']


class WStringConv(PtrConv):
    def g2h_param(self, ctx, i, var):
        return [f'xb::WStr {var}(xb::arg(t, {i}));'], f'{var}.get()', 1

    def h2g_param(self, ctx, var):
        return [f'c.ptr(c.wstr({var}));']

    def g2h_ret(self, ctx, call):
        return [f'xb::ret_u32(t, xb::intern_w({call}));'], 'RET_U32'

    def h2g_ret(self, ctx):
        return [], 'X86B_RET_U32', 'xb::wstr_from_guest_ring(r.u32)'


class WBufConv(PtrConv):
    def __init__(self, g, h, count, unit_bytes):
        super().__init__(g, h)
        self.count = count
        self.unit_bytes = unit_bytes

    def units(self, ctx):
        n = ctx.count_expr(self.count)
        return f'((size_t)({n}) / 2)' if self.unit_bytes else f'(size_t)({n})'

    def g2h_param(self, ctx, i, var):
        # Host writes wchar_t (4 bytes); convert back to the guest's UTF-16 afterwards.
        return [f'xb::WBuf {var}(xb::arg(t, {i}), {self.units(ctx)});'], f'{var}.get()', 1

    def g2h_size_fix(self):
        return self.unit_bytes

    def h2g_param(self, ctx, var):
        return [f'c.ptr(c.wbuf({var}, {self.units(ctx)}, true));']


class OpaqueConv(PtrConv):
    def g2h_param(self, ctx, i, var):
        if self.is_ref:
            return [f'auto *{var} = ({self.pointee_spelling()} *)xb::opaque_to_host(xb::arg(t, {i}));'], f'*{var}', 1
        return [f'auto {var} = ({spell(self.h)})xb::opaque_to_host(xb::arg(t, {i}));'], var, 1

    def h2g_param(self, ctx, var):
        return [f'c.u32(xb::opaque_to_guest((const void *){self.host_ptr(var)}));']

    def g2h_ret(self, ctx, call):
        ref = '&' if self.is_ref else ''
        return [f'xb::ret_u32(t, xb::opaque_to_guest((const void *){ref}({call})));'], 'RET_U32'

    def h2g_ret(self, ctx):
        if self.is_ref:
            return [], 'X86B_RET_U32', f'*({self.pointee_spelling()} *)xb::opaque_to_host(r.u32)'
        return [], 'X86B_RET_U32', f'({spell(self.h)})xb::opaque_to_host(r.u32)'


class MirrorConv(PtrConv):
    def g2h_param(self, ctx, i, var):
        ps = self.pointee_spelling()
        return [f'auto *{var} = ({ps} *)xb::mirror_to_host(xb::arg(t, {i}));'], self.host_from(var), 1

    def h2g_param(self, ctx, var):
        name = self.h['pointee'].get('record', '?')
        return [f'c.u32(xb::mirror_to_guest({self.host_ptr(var)}, {cstr(name)}));']

    def g2h_ret(self, ctx, call):
        name = self.h['pointee'].get('record', '?')
        if self.is_ref:
            return [f'xb::ret_u32(t, xb::mirror_to_guest(&({call}), {cstr(name)}));'], 'RET_U32'
        return [f'xb::ret_u32(t, xb::mirror_to_guest({call}, {cstr(name)}));'], 'RET_U32'

    def h2g_ret(self, ctx):
        ps = self.pointee_spelling()
        return [], 'X86B_RET_U32', self.host_from(f'({ps} *)xb::mirror_to_host(r.u32)')


class IfaceConv(PtrConv):
    def __init__(self, g, h, iface):
        super().__init__(g, h)
        self.iface = iface

    def info(self):
        return f'IF_{mangle(self.iface)}'

    def cls(self):
        return '::' + self.iface

    def g2h_param(self, ctx, i, var):
        ctx.needs.add(self.iface)
        return [f'auto *{var} = xb::to_host<{self.cls()}>(xb::arg(t, {i}), {self.info()});'], self.host_from(var), 1

    def h2g_param(self, ctx, var):
        ctx.needs.add(self.iface)
        return [f'c.u32(xb::to_guest(const_cast<{self.cls()} *>(static_cast<const {self.cls()} *>({self.host_ptr(var)})), {self.info()}));']

    def g2h_ret(self, ctx, call):
        ctx.needs.add(self.iface)
        ref = '&' if self.is_ref else ''
        return [f'xb::ret_u32(t, xb::to_guest(const_cast<{self.cls()} *>(static_cast<const {self.cls()} *>({ref}({call}))), {self.info()}));'], 'RET_U32'

    def h2g_ret(self, ctx):
        ctx.needs.add(self.iface)
        return [], 'X86B_RET_U32', self.host_from(f'xb::to_host<{self.cls()}>(r.u32, {self.info()})')


class IfaceByNameConv(PtrConv):
    """void * holding an interface named by a string parameter (QueryInterface, factories)."""

    def __init__(self, g, h, name_param):
        super().__init__(g, h)
        self.name_param = name_param

    def g2h_ret(self, ctx, call):
        return [f'xb::ret_u32(t, xb::wrap_native_by_name({ctx.param_expr(self.name_param)}, (void *)({call})));'], 'RET_U32'

    def h2g_ret(self, ctx):
        return [], 'X86B_RET_U32', f'({spell(self.h)})xb::wrap_guest_by_name({ctx.param_expr(self.name_param)}, r.u32)'


class FactoryConv(Conv):
    dwords = 1
    retkind = 'RET_U32'

    def g2h_param(self, ctx, i, var):
        return [f'auto {var} = ({spell(self.h)})xb::factory_to_host(xb::arg(t, {i}));'], var, 1

    def h2g_param(self, ctx, var):
        return [f'c.u32(xb::factory_to_guest((xb::CreateFn){var}));']

    def g2h_ret(self, ctx, call):
        return [f'xb::ret_u32(t, xb::factory_to_guest((xb::CreateFn)({call})));'], 'RET_U32'

    def h2g_ret(self, ctx):
        return [], 'X86B_RET_U32', f'({spell(self.h)})xb::factory_to_host(r.u32)'


class HandleConv(Conv):
    dwords = 1
    retkind = 'RET_U32'

    def __init__(self, g, h, domain):
        super().__init__(g, h)
        self.domain = domain

    def g2h_param(self, ctx, i, var):
        return [f'auto {var} = ({spell(self.h)})xb::handle_to_host(xb::arg(t, {i}), {cstr(self.domain)});'], var, 1

    def h2g_param(self, ctx, var):
        return [f'c.u32(xb::handle_to_guest((uint64_t){var}, {cstr(self.domain)}));']

    def g2h_ret(self, ctx, call):
        return [f'xb::ret_u32(t, xb::handle_to_guest((uint64_t)({call}), {cstr(self.domain)}));'], 'RET_U32'

    def h2g_ret(self, ctx):
        return [], 'X86B_RET_U32', f'({spell(self.h)})xb::handle_to_host(r.u32, {cstr(self.domain)})'


class SkipConv(Conv):
    """Pass a null/zero value (unused parameters such as reserved pointers)."""

    def g2h_param(self, ctx, i, var):
        return [], f'({spell(self.h)})0', self.dwords

    def h2g_param(self, ctx, var):
        return [f'c.u32(0);'] * self.dwords


class VoidConv(Conv):
    retkind = 'RET_NONE'

    def g2h_ret(self, ctx, call):
        return [f'{call};'], 'RET_NONE'

    def h2g_ret(self, ctx):
        return [], 'X86B_RET_NONE', None


# ------------------------------------------------------------------------------------------
# classification


SIZE_NAME = re.compile(r'(max|len|size|count|bytes|buflen|nchars|cch|cb)', re.I)


class Classifier:
    def __init__(self, ann, layouts, bridged, guest, host):
        self.ann = ann
        self.layouts = layouts
        self.bridged = bridged      # set of interface names with adapters
        self.ghost = guest
        self.hhost = host
        self.known_dynamic = set(guest['interfaces']) | set(host['interfaces'])

    def type_policy(self, g, h):
        names = list(h.get('typedefs', [])) + list(g.get('typedefs', []))
        for side in (h, g):
            if side.get('kind') == 'record':
                names.append(side.get('record'))
            if side.get('kind') in ('ptr', 'ref') and side.get('pointee', {}).get('kind') == 'record':
                names.append(side['pointee'].get('record') + '*')
        for n in names:
            if n in self.ann.types:
                return self.ann.types[n]
        return None

    def classify(self, g, h, ctx, policy=None, ret=False):
        """Returns a Conv or raises Unsupported(reason)."""
        if policy is None:
            tp = self.type_policy(g, h)
            if tp:
                policy = tp
        if policy:
            conv = self.from_policy(g, h, ctx, *policy)
            conv.annotated = True
            return conv
        gk, hk = g['kind'], h['kind']
        if gk != hk and not (gk in ('ptr', 'ref') and hk in ('ptr', 'ref')):
            raise Unsupported(f'kind differs: guest {g["spelling"]} ({gk}) vs host {h["spelling"]} ({hk})')
        if gk == 'void':
            return VoidConv(g, h)
        if gk in ('bool', 'int', 'float', 'double', 'ldouble'):
            if 'anonymous' in h['spelling'] or 'unnamed' in h['spelling']:
                raise Unsupported(f'unnamed type {h["spelling"]}')
            if gk in ('float', 'double', 'ldouble') and g.get('size') != h.get('size') and gk != 'ldouble':
                raise Unsupported('floating size differs')
            if g.get('size', 4) > 4 and g.get('size') != h.get('size'):
                raise Unsupported(f'integer width {g.get("size")} vs {h.get("size")}')
            conv = ScalarConv(g, h)
            if g.get('size', 4) < (h.get('size') or 4) and gk == 'int' and not g.get('wchar'):
                conv.heuristic = True  # long / size_t narrowed to the guest's 32 bits
            return conv
        if gk == 'record':
            if not g.get('complete') or not h.get('complete'):
                raise Unsupported(f'incomplete record by value {g["spelling"]}')
            if self.layouts.identical(g['record'], h['record']):
                return PodValueConv(g, h)
            raise Unsupported(f'record {g["record"]} by value with different layout')
        if gk == 'fnptr':
            raise Unsupported(f'function pointer {h["spelling"]} needs an annotation')
        if gk in ('ptr', 'ref', 'rref'):
            return self.classify_pointer(g, h, ctx, ret)
        raise Unsupported(f'{gk} type {h["spelling"]}')

    def classify_pointer(self, g, h, ctx, ret):
        gp, hp = g.get('pointee'), h.get('pointee')
        if not gp or not hp:
            raise Unsupported('pointer depth')
        pk = gp['kind']
        const = gp.get('const', False)
        if pk == 'void':
            if not ret and h['kind'] == 'ptr' and ctx.next_size_param():
                conv = BufConv(g, h, ctx.next_size_param()) if not const else PodPtrConv(g, h, ctx.next_size_param(), True)
                conv.heuristic = True
                return conv
            conv = OpaqueConv(g, h)
            conv.heuristic = True
            return conv
        if pk == 'int' and gp.get('canon') in ('char', 'const char'):
            if const:
                return StringConv(g, h)
            if ret:
                raise Unsupported('returns a mutable char *')
            n = ctx.next_size_param()
            if n:
                conv = BufConv(g, h, n)
                conv.heuristic = True
                return conv
            if ctx.direction == 'g2h':
                # The buffer is guest memory; the host writes into it directly.
                conv = BufConv(g, h, None)
                conv.heuristic = True
                return conv
            raise Unsupported('char * without a size parameter needs an annotation')
        if pk == 'int' and gp.get('wchar'):
            if const:
                return WStringConv(g, h)
            if ret:
                raise Unsupported('returns a mutable wchar_t *')
            n = ctx.next_size_param()
            if n:
                conv = WBufConv(g, h, n, 'byte' in n[1].lower() or 'sizeof' in n[1].lower())
                conv.heuristic = True
                return conv
            raise Unsupported('wchar_t * buffer without a size parameter needs an annotation')
        if pk in ('bool', 'int', 'float', 'double'):
            if gp.get('size') != hp.get('size'):
                raise Unsupported(f'pointer to {hp["spelling"]} with different width')
            return PodPtrConv(g, h, None, const)
        if pk == 'record':
            rec = gp['record']
            hrec = hp.get('record')
            if rec in self.ann.mirror or hrec in self.ann.mirror:
                return MirrorConv(g, h)
            if gp.get('dynamic') or hp.get('dynamic') or rec in self.known_dynamic:
                if rec in self.bridged:
                    return IfaceConv(g, h, rec)
                raise Unsupported(f'polymorphic {rec} is not bridged')
            if not gp.get('complete') and not hp.get('complete'):
                if '<' in rec:
                    raise Unsupported(f'uninstantiated template {rec}')
                return OpaqueConv(g, h)
            if gp.get('complete') and hp.get('complete') and self.layouts.identical(rec, hrec):
                return PodPtrConv(g, h, None, const)
            if not gp.get('complete') or not hp.get('complete'):
                raise Unsupported(f'{rec} complete on one side only')
            raise Unsupported(f'pointer to {rec} with different layout')
        if pk in ('ptr', 'fnptr'):
            raise Unsupported(f'pointer to pointer {h["spelling"]} needs an annotation')
        raise Unsupported(f'pointer to {pk}')

    def from_policy(self, g, h, ctx, policy, args):
        count = ctx.param_ref(args['count']) if 'count' in args else None
        if policy == 'opaque':
            return OpaqueConv(g, h)
        if policy == 'string':
            return StringConv(g, h)
        if policy == 'wstring':
            return WStringConv(g, h)
        if policy == 'buf':
            if count is None:
                raise Unsupported('buf annotation without count')
            if g.get('pointee', {}).get('const'):
                return PodPtrConv(g, h, count, True)
            return BufConv(g, h, count)
        if policy == 'wbuf':
            if count is None:
                raise Unsupported('wbuf annotation without count')
            return WBufConv(g, h, count, args.get('unit') == 'bytes')
        if policy == 'podptr':
            return PodPtrConv(g, h, count, g.get('pointee', {}).get('const', False))
        if policy == 'mirror':
            return MirrorConv(g, h)
        if policy == 'factory':
            return FactoryConv(g, h)
        if policy == 'iface':
            name = args.get('type') or g['pointee']['record']
            if name not in self.bridged:
                raise Unsupported(f'annotated interface {name} is not bridged')
            return IfaceConv(g, h, name)
        if policy == 'iface_by_name':
            return IfaceByNameConv(g, h, ctx.param_ref(args['name']))
        if policy == 'handle':
            return HandleConv(g, h, args.get('domain', 'handle'))
        if policy == 'int':
            return ScalarConv(g, h)
        if policy == 'skip':
            return SkipConv(g, h)
        if policy == 'unsupported':
            raise Unsupported(args.get('reason', 'annotated unsupported'))
        raise Unsupported(f'unknown policy {policy}')


class MethodCtx:
    """Per-method state used while classifying parameters."""

    def __init__(self, what, direction, params, index, var_prefix):
        self.what = what
        self.direction = direction
        self.params = params
        self.index = index
        self.var_prefix = var_prefix
        self.needs = set()

    def next_size_param(self):
        if self.index is None:
            return None
        nxt = self.index + 1
        if nxt < len(self.params):
            p = self.params[nxt]
            t = p['type']
            if t['kind'] == 'int' and SIZE_NAME.search(p['name']):
                return (nxt, p['name'])
        return None

    def param_ref(self, spec):
        if spec.isdigit():
            return ('const', spec)
        if spec.startswith('#'):
            i = int(spec[1:])
            return (i, self.params[i]['name'])
        for i, p in enumerate(self.params):
            if p['name'] == spec:
                return (i, spec)
        raise Unsupported(f'annotation names unknown parameter {spec}')

    dword_index = None

    def count_expr(self, ref):
        """Integer value of a size/count parameter, usable before that parameter is converted."""
        if ref is None:
            return '1'
        if ref[0] == 'const':
            return ref[1]
        if self.dword_index is not None:
            return f'(int32_t)xb::arg(t, {self.dword_index[ref[0]]})'
        return f'{self.var_prefix}{ref[0]}'

    def param_expr(self, ref):
        return f'{self.var_prefix}{ref[0]}'


# ------------------------------------------------------------------------------------------
# method matching


def match_methods(gi, hi):
    """guest key -> (host method, quality)."""
    hosts = hi['methods']
    by_key = {m['key']: m for m in hosts}
    used = set()
    result = {}
    pending = []
    for gm in gi['methods']:
        hm = by_key.get(gm['key'])
        if hm and hm['key'] not in used:
            result[gm['key']] = (hm, 'exact')
            used.add(hm['key'])
        else:
            pending.append(gm)
    for gm in pending:
        if gm['dtor']:
            hm = next((m for m in hosts if m['dtor']), None)
            result[gm['key']] = (hm, 'dtor') if hm else (None, 'missing')
            continue
        cands = [m for m in hosts if m['key'] not in used and m['name'] == gm['name']
                 and len(m['params']) == len(gm['params']) and m['const'] == gm['const']]
        if len(cands) != 1:
            cands = [m for m in hosts if m['key'] not in used and m['name'] == gm['name']
                     and len(m['params']) == len(gm['params'])]
        if len(cands) == 1:
            result[gm['key']] = (cands[0], 'loose')
            used.add(cands[0]['key'])
        else:
            result[gm['key']] = (None, 'missing' if not cands else 'ambiguous')
    return result


# ------------------------------------------------------------------------------------------
# generator


class Generator:
    def __init__(self, args):
        self.args = args
        self.guest = json.load(open(args.guest))
        self.host = json.load(open(args.host))
        self.ann = Annotations(args.annotations)
        self.layouts = Layouts(self.guest, self.host)
        self.ns = args.namespace
        self.roots = self.read_roots(args.interfaces)
        self.coverage = []
        self.notes = []

    def read_roots(self, path):
        roots = collections.OrderedDict()
        for line in open(path):
            line = line.split('#', 1)[0].strip()
            if not line:
                continue
            parts = line.split()
            name, d = parts[0], parts[1]
            versions = [] if len(parts) < 3 or parts[2] == '-' else parts[2].split(',')
            dirs = {'g2h', 'h2g'} if d == 'both' else {d}
            roots[name] = (dirs, versions)
        return roots

    # -- direction closure --
    def compute_dirs(self):
        gi, hi = self.guest['interfaces'], self.host['interfaces']
        common = [n for n in gi if n in hi]
        self.only_one_side = sorted((set(gi) | set(hi)) - set(common))
        dirs = {n: set() for n in common}
        for n, (d, _) in self.roots.items():
            if n in dirs:
                dirs[n] |= d
            else:
                self.notes.append(f'root {n} is missing on the {"host" if n in gi else "guest"} side')
        changed = True

        def refs(t):
            if t['kind'] in ('ptr', 'ref') and t.get('pointee', {}).get('kind') == 'record':
                return t['pointee']['record']
            if t['kind'] in ('ptr',) and t.get('pointee', {}).get('kind') == 'ptr':
                inner = t['pointee'].get('pointee', {})
                if inner.get('kind') == 'record':
                    return inner['record']
            return None

        while changed:
            changed = False
            for n in common:
                for d in list(dirs[n]):
                    for m in gi[n]['methods']:
                        r = refs(m['ret'])
                        targets = []
                        if r in dirs:
                            targets.append((r, d))
                        for p in m['params']:
                            r = refs(p['type'])
                            if r in dirs:
                                targets.append((r, 'h2g' if d == 'g2h' else 'g2h'))
                        for r, rd in targets:
                            if r in self.ann.iface_dir:
                                continue
                            if rd not in dirs[r]:
                                dirs[r].add(rd)
                                changed = True
        for n, d in self.ann.iface_dir.items():
            if n in dirs:
                dirs[n] = set(d)
        self.dirs = {n: d for n, d in dirs.items() if d}
        self.bridged = set(self.dirs)

    def chain_names(self, iface):
        names = [iface]
        for b in self.guest['interfaces'][iface]['bases']:
            names.append(b['name'])
        return names

    # -- per method classification --
    def classify_method(self, iface, gm, hm, direction, cls):
        """Returns (convs, ret_conv, annotated, heuristic, method_ann) or raises Unsupported."""
        what = f'{iface}::{gm["name"]}'
        anns = self.ann.for_method(self.chain_names(iface), gm)
        method_ann = {}
        param_pol = {}
        for target, policy, args in anns:
            if target == 'method':
                if policy == 'unsupported':
                    raise Unsupported(args.get('reason', 'annotated unsupported'))
                method_ann[policy] = args
            else:
                param_pol[target] = (policy, args)
        if hm is None:
            raise Unsupported('no matching host method')
        if len(gm['params']) != len(hm['params']):
            raise Unsupported('parameter count differs')
        if direction == 'g2h' and hm['access'] != 'public':
            raise Unsupported(f'host method is {hm["access"]}')
        prefix = 'p' if direction == 'g2h' else 'a'
        convs = []
        annotated = bool(method_ann)
        heuristic = False
        for i, (gp, hp) in enumerate(zip(gm['params'], hm['params'])):
            ctx = MethodCtx(what, direction, hm['params'], i, prefix)
            pol = param_pol.get(gp['name']) or param_pol.get(hp['name']) or param_pol.get(f'#{i}')
            try:
                conv = cls.classify(gp['type'], hp['type'], ctx, pol)
            except Unsupported as e:
                raise Unsupported(f'param {i} {hp["name"]} ({hp["type"]["spelling"]}): {e}')
            if isinstance(conv, IfaceByNameConv) or isinstance(conv, VoidConv):
                raise Unsupported(f'param {i}: policy not valid for a parameter')
            annotated |= conv.annotated or pol is not None
            heuristic |= conv.heuristic
            convs.append(conv)
        ctx = MethodCtx(what, direction, hm['params'], None, prefix)
        try:
            ret = cls.classify(gm['ret'], hm['ret'], ctx, param_pol.get('ret'), ret=True)
        except Unsupported as e:
            raise Unsupported(f'return {hm["ret"]["spelling"]}: {e}')
        if isinstance(ret, (BufConv, WBufConv, SkipConv)):
            raise Unsupported('buffer policy on a return value')
        annotated |= ret.annotated or 'ret' in param_pol
        heuristic |= ret.heuristic
        if gm['variadic']:
            if not gm['params'] or not isinstance(convs[-1], StringConv):
                raise Unsupported('variadic method without a trailing format string')
            annotated = annotated
        return convs, ret, annotated, heuristic, method_ann

    # -- guest stack accounting for unsupported stubs --
    def guest_pop(self, gm):
        total = 0
        if gm['ret']['kind'] == 'record':
            total += 4
        for p in gm['params']:
            t = p['type']
            size = t.get('size') or 4
            total += (size + 3) // 4 * 4
        return total

    def guest_retkind(self, gm):
        t = gm['ret']
        k = t['kind']
        if k == 'void':
            return 'RET_NONE'
        if k == 'record':
            return 'RET_SRET'
        if k == 'float':
            return 'RET_FLOAT'
        if k in ('double', 'ldouble'):
            return 'RET_DOUBLE'
        if k in ('int', 'bool') and t.get('size') == 8:
            return 'RET_U64'
        return 'RET_U32'

    # -- emit --
    def run(self):
        self.compute_dirs()
        cls = Classifier(self.ann, self.layouts, self.bridged, self.guest, self.host)
        self.cls = cls
        os.makedirs(self.args.out, exist_ok=True)
        names = sorted(self.bridged)
        groups = collections.OrderedDict()
        per_file = self.args.per_file
        for i, n in enumerate(names):
            groups.setdefault(i // per_file, []).append(n)
        outputs = {}
        for gi, members in groups.items():
            body = []
            for n in members:
                body.append(self.emit_iface(n))
            outputs[f'ifaces_{gi:02d}.cpp'] = self.file_header() + '\n'.join(body) + f'\n}} // namespace {self.ns}\n'
        outputs['xbgen.h'] = self.emit_header(names)
        outputs['versions.cpp'] = self.emit_versions(names)
        outputs['coverage.tsv'] = self.emit_coverage()
        outputs['coverage.txt'] = self.emit_summary()
        # Remove stale outputs.
        for f in os.listdir(self.args.out):
            if f.startswith('ifaces_') and f not in outputs:
                os.remove(os.path.join(self.args.out, f))
        for f, text in outputs.items():
            path = os.path.join(self.args.out, f)
            old = open(path).read() if os.path.exists(path) else None
            if old != text:
                with open(path, 'w') as fh:
                    fh.write(text)
        sys.stdout.write(outputs['coverage.txt'])

    def file_header(self):
        inc = self.args.include
        return (f'// Generated by bridge/gen/generate.py. Do not edit.\n'
                f'#include "{inc}"\n#include "xb.h"\n#include "xbgen.h"\n#include <stdarg.h>\n\n'
                f'#pragma clang diagnostic ignored "-Wunused-parameter"\n'
                f'#pragma clang diagnostic ignored "-Wunused-variable"\n'
                f'#pragma clang diagnostic ignored "-Woverloaded-virtual"\n'
                f'#pragma clang diagnostic ignored "-Wcast-qual"\n\n'
                f'namespace {self.ns} {{\n\n')

    def emit_header(self, names):
        lines = ['// Generated by bridge/gen/generate.py. Do not edit.', '#pragma once', '#include "xb.h"', '',
                 f'namespace {self.ns} {{']
        for n in names:
            lines.append(f'extern const xb::IfaceInfo IF_{mangle(n)}; // {n}: {"+".join(sorted(self.dirs[n]))}')
        lines.append('// Registers every factory name below with xb::register_versions.')
        lines.append('void register_versions();')
        lines.append(f'}} // namespace {self.ns}')
        return '\n'.join(lines) + '\n'

    def emit_versions(self, names):
        lines = ['// Generated by bridge/gen/generate.py. Do not edit.', '#include "xbgen.h"', '',
                 f'namespace {self.ns} {{', 'static const xb::VersionEntry kVersions[] = {']
        for n, (d, versions) in self.roots.items():
            if n not in self.bridged:
                continue
            for v in versions:
                lines.append(f'    {{{cstr(v)}, &IF_{mangle(n)}}},')
        lines.append('    {nullptr, nullptr}};')
        lines.append('void register_versions() { xb::register_versions(kVersions, sizeof(kVersions) / sizeof(kVersions[0]) - 1); }')
        lines.append(f'}} // namespace {self.ns}')
        return '\n'.join(lines) + '\n'

    def emit_iface(self, name):
        gi = self.guest['interfaces'][name]
        hi = self.host['interfaces'][name]
        dirs = self.dirs[name]
        m = mangle(name)
        cxx = '::' + name
        out = [f'// ==== {name} ({"+".join(sorted(dirs))}) ' + '=' * 40]
        matches = match_methods(gi, hi)
        gmethods = {gm['key']: gm for gm in gi['methods']}
        vt_code = 'nullptr'
        nvt = 0
        if 'g2h' in dirs:
            out.append(self.emit_g2h(name, gi, hi, matches, gmethods))
            vt_code = f'kVT_{m}'
            nvt = len(gi.get('vftables', []))
        make_host = 'nullptr'
        destroy_host = 'nullptr'
        if 'h2g' in dirs:
            code, ok = self.emit_h2g(name, gi, hi, matches)
            out.append(code)
            if ok:
                make_host = f'make_host_{m}'
                destroy_host = f'destroy_host_{m}'
        # Bases: bridged interfaces among the guest base subobjects, unambiguous on the host.
        host_base_names = collections.Counter(b['name'] for b in hi['bases'])
        seen = set()
        bases = []
        for b in gi['bases']:
            bn = b['name']
            if bn in seen or bn not in self.bridged or b.get('virtual') or host_base_names[bn] != 1:
                continue
            seen.add(bn)
            bases.append(f'    {{&IF_{mangle(bn)}, {b["offset"]}, [](void *p) -> void * {{ return static_cast<::{bn} *>(static_cast<{cxx} *>(p)); }}}},')
        if bases:
            out.append(f'static const xb::BaseInfo kBases_{m}[] = {{\n' + '\n'.join(bases) + '\n};')
        out.append(f'static xb::IfaceState kState_{m};')
        out.append(f'const xb::IfaceInfo IF_{m} = {{{cstr(name)}, {gi["size"]}, {nvt}, {vt_code}, {make_host}, {destroy_host}, '
                   f'{len(bases)}, {f"kBases_{m}" if bases else "nullptr"}, &kState_{m}}};\n')
        return '\n'.join(out)

    # ---- guest -> host ----
    def emit_g2h(self, name, gi, hi, matches, gmethods):
        m = mangle(name)
        lines = []
        stubs = {}   # (offset, key) -> (fn, ctx)
        stats = collections.Counter()
        done_keys = {}
        for vt in gi.get('vftables', []):
            off = vt['offset']
            for slot, key in enumerate(vt['slots']):
                if (off, key) in stubs:
                    continue
                gm = gmethods.get(key) if key else None
                if key == '~' or (gm and gm['dtor']):
                    ident = f'u_{m}_{off}_{slot}'
                    lines.append(self.unsupported_info(ident, name, '~', slot, 4, 'RET_U32', False,
                                                       'guest deleting a native object; ignored'))
                    stubs[(off, key)] = ('xb::g2h_unsupported', f'&{ident}', f'{name}::~')
                    done_keys.setdefault('~', ('dtor', 'guest destructor call is ignored'))
                    continue
                if gm is None:
                    ident = f'u_{m}_{off}_{slot}'
                    lines.append(self.unsupported_info(ident, name, str(key), slot, 0, 'RET_U32', False, 'slot without a method'))
                    stubs[(off, key)] = ('xb::g2h_unsupported', f'&{ident}', f'{name}::?')
                    continue
                hm, quality = matches.get(key, (None, 'missing'))
                fn = f'g2h_{m}_{off}_{slot}'
                try:
                    convs, ret, annotated, heuristic, mann = self.classify_method(name, gm, hm, 'g2h', self.cls)
                    lines.append(self.emit_g2h_stub(fn, name, gm, hm, convs, ret, off, mann))
                    stubs[(off, key)] = (fn, 'nullptr', f'{name}::{gm["name"]}')
                    status = 'annotated' if annotated else ('heuristic' if heuristic else 'auto')
                    if quality == 'loose':
                        status += '+loose'
                    done_keys.setdefault(key, (status, ''))
                except Unsupported as e:
                    ident = f'u_{m}_{off}_{slot}'
                    reason = str(e)
                    lines.append(self.unsupported_info(ident, name, gm['name'], slot, self.guest_pop(gm),
                                                       self.guest_retkind(gm), gm['variadic'], reason))
                    stubs[(off, key)] = ('xb::g2h_unsupported', f'&{ident}', f'{name}::{gm["name"]}')
                    done_keys.setdefault(key, ('unsupported', reason))
        for key, (status, reason) in done_keys.items():
            self.coverage.append((name, 'g2h', key, status, reason))
        tables = []
        for vi, vt in enumerate(gi.get('vftables', [])):
            off = vt['offset']
            entries = []
            for key in vt['slots']:
                fn, ctx, dbg = stubs[(off, key)]
                entries.append(f'    {{{fn}, {ctx}, {cstr(dbg)}}},')
            lines.append(f'static const xb::GuestSlot kSlots_{m}_{vi}[] = {{\n' + '\n'.join(entries) + '\n};')
            tables.append(f'{{{off}, {len(vt["slots"])}, kSlots_{m}_{vi}}}')
        lines.append(f'static const xb::GuestVTable kVT_{m}[] = {{{", ".join(tables)}}};')
        return '\n'.join(lines)

    def unsupported_info(self, ident, iface, method, slot, pop, ret, variadic, reason):
        return (f'static std::atomic<uint32_t> n_{ident}{{0}};\n'
                f'static const xb::UnsupportedInfo {ident} = {{{cstr(iface)}, {cstr(method)}, {cstr(reason)}, {slot}, {pop}, '
                f'xb::{ret}, {str(bool(variadic)).lower()}, &n_{ident}}};')

    def emit_g2h_stub(self, fn, iface, gm, hm, convs, ret, off, mann):
        cxx = '::' + iface
        what = f'{iface}::{gm["name"]}'
        variadic = gm['variadic']
        lines = [f'static uint32_t {fn}(x86b_thread *t, void *) {{']
        index = 1 if variadic else 0
        sret = getattr(ret, 'sret', False)
        pop_extra = 0
        if sret:
            lines.append(f'    x86b_gptr sret = xb::arg(t, {index});')
            index += 1
            pop_extra = 4
        ctx = MethodCtx(what, 'g2h', hm['params'], None, 'p')
        ctx.dword_index = {}
        k = index
        for i, conv in enumerate(convs):
            ctx.dword_index[i] = k
            k += conv.dwords
        args = []
        dw = 0
        for i, conv in enumerate(convs):
            pre, expr, n = conv.g2h_param(ctx, index, f'p{i}')
            lines += ['    ' + l for l in pre]
            args.append(expr)
            index += n
            dw += n
        pop = 0 if variadic else 4 * dw + pop_extra
        retkind = getattr(ret, 'retkind', 'RET_U32')
        if isinstance(ret, VoidConv):
            retkind = 'RET_NONE'
        lines.insert(1, f'    auto *self = xb::self<{cxx}>(t, {off}, {cstr(what)}, {str(variadic).lower()});')
        lines.insert(2, f'    if (!self) return xb::bad_this(t, {cstr(what)}, {pop}, xb::{retkind});')
        if variadic:
            fmt_var = f'p{len(convs) - 1}'
            lines.append(f'    char fmtbuf_[4096];')
            lines.append(f'    xb::format_guest(fmtbuf_, sizeof(fmtbuf_), {fmt_var}, t, {index});')
            args[-1] = '"%s"'
            args.append('fmtbuf_')
        decl = hm['class']
        call = f'static_cast<::{decl} *>(self)->{hm["name"]}({", ".join(args)})'
        body, _ = ret.g2h_ret(ctx, call)
        lines.append('    XB_TRY')
        lines += ['        ' + l for l in body]
        lines.append(f'    XB_CATCH(t, {cstr(what)})')
        retire = mann.get('retire')
        if retire is not None:
            target = retire.get('param', retire.get('', ''))
            lines += self.g2h_retire(mann, hm, convs)
        lines.append(f'    return {pop};')
        lines.append('}')
        return '\n'.join(lines)

    def g2h_retire(self, mann, hm, convs):
        args = mann['retire']
        what = args.get('param')
        out = []
        for i, (p, conv) in enumerate(zip(hm['params'], convs)):
            if p['name'] == what and isinstance(conv, IfaceConv):
                out.append(f'    xb::retire_native((void *)static_cast<::{conv.iface} *>(p{i}), &IF_{mangle(conv.iface)});')
        return out

    # ---- host -> guest ----
    def emit_h2g(self, name, gi, hi, matches):
        m = mangle(name)
        cxx = '::' + name
        if not hi.get('default_ctor', True) or hi.get('final'):
            self.coverage.append((name, 'h2g', '*', 'unsupported', 'host interface cannot be subclassed'))
            return f'// {name}: no host proxy (cannot subclass)', False
        # host key -> guest method
        rev = {}
        for gkey, (hm, q) in matches.items():
            if hm is not None:
                rev.setdefault(hm['key'], (gkey, q))
        gmethods = {gm['key']: gm for gm in gi['methods']}
        cls_name = f'HP_{m}'
        lines = [f'struct {cls_name} final : public {cxx}, public xb::HostProxy {{',
                 f'    explicit {cls_name}(x86b_gptr g) : xb::HostProxy(g, &IF_{m}) {{}}']
        dtor_slot = -1
        dtor_off = 0
        gd = next((gm for gm in gi['methods'] if gm['dtor']), None)
        if gd is not None and 'slot' in gd:
            dtor_slot, dtor_off = gd['slot'], gd['this_offset']
        if hi.get('dtor_virtual'):
            lines.append(f'    ~{cls_name}() override {{ host_proxy_destroyed(this, {dtor_off}, {dtor_slot}); }}')
        else:
            lines.append(f'    ~{cls_name}() {{ host_proxy_destroyed(this, {dtor_off}, {dtor_slot}); }}')
        for hm in hi['methods']:
            if hm['dtor']:
                continue
            key = hm['key']
            gkey, quality = rev.get(key, (None, None))
            gm = gmethods.get(gkey) if gkey else None
            if gm is None and not hm['pure']:
                continue  # keep the host's own implementation
            sig = self.host_signature(hm)
            if sig is None:
                self.coverage.append((name, 'h2g', key, 'unsupported', 'host signature not expressible'))
                continue
            what = f'{name}::{hm["name"]}'
            body = None
            status, reason = None, ''
            if gm is None:
                status, reason = 'host-only', 'not in the guest version of this interface'
            else:
                try:
                    convs, ret, annotated, heuristic, mann = self.classify_method(name, gm, hm, 'h2g', self.cls)
                    body = self.emit_h2g_body(name, gm, hm, convs, ret, mann)
                    status = 'annotated' if annotated else ('heuristic' if heuristic else 'auto')
                    if quality == 'loose':
                        status += '+loose'
                except Unsupported as e:
                    status, reason = 'unsupported', str(e)
            if body is None:
                body = [f'xb::h2g_unsupported({cstr(name)}, {cstr(hm["name"])}, {cstr(reason)}, __builtin_return_address(0));',
                        f'return xb::Zero<{self.ret_spelling(hm)}>::get();']
            self.coverage.append((name, 'h2g', key, status, reason))
            lines.append(f'    {sig} {{')
            lines += ['        ' + l for l in body]
            lines.append('    }')
        lines.append('};')
        lines.append(f'static void *make_host_{m}(x86b_gptr g, xb::HostProxy **base) {{ auto *p = new {cls_name}(g); *base = p; '
                     f'return static_cast<{cxx} *>(p); }}')
        lines.append(f'static void destroy_host_{m}(xb::HostProxy *base) {{ delete static_cast<{cls_name} *>(base); }}')
        return '\n'.join(lines), True

    def ret_spelling(self, hm):
        return hm['ret']['spelling']

    def host_signature(self, hm):
        ret = hm['ret']['spelling']
        params = []
        for i, p in enumerate(hm['params']):
            s = p['type']['spelling']
            if '(anonymous' in s or '(unnamed' in s:
                return None
            if '(' in s or '[' in s:
                params.append(f'xb_id<{s}> a{i}')
            else:
                params.append(f'{s} a{i}')
        if hm['variadic']:
            params.append('...')
        const = ' const' if hm['const'] else ''
        return f'auto {hm["name"]}({", ".join(params)}){const} -> {ret} override'

    def emit_h2g_body(self, iface, gm, hm, convs, ret, mann):
        what = f'{iface}::{hm["name"]}'
        variadic = gm['variadic']
        slot, off = gm.get('slot'), gm.get('this_offset')
        if slot is None:
            raise Unsupported('no guest vftable location')
        lines = []
        if variadic:
            last = f'a{len(convs) - 1}'
            lines.append(f'va_list ap_; va_start(ap_, {last}); const char *text_ = xb::vformat_tmp({last}, ap_); va_end(ap_);')
        lines.append(f'xb::Call c(this, {off}, {slot}, {cstr(what)}, {str(variadic).lower()});')
        pre, runkind, result = ret.h2g_ret(MethodCtx(what, 'h2g', hm['params'], None, 'a'))
        lines += pre
        ctx = MethodCtx(what, 'h2g', hm['params'], None, 'a')
        for i, conv in enumerate(convs):
            if variadic and i == len(convs) - 1:
                lines.append('c.ptr(c.str("%s"));')
                lines.append('c.ptr(c.str(text_));')
                continue
            lines += conv.h2g_param(ctx, f'a{i}')
        if result is None:
            lines.append(f'c.run({runkind});')
        else:
            lines.append(f'x86b_value r = c.run({runkind});')
            if runkind == 'X86B_RET_U32' and not getattr(ret, 'sret', False):
                lines.append('(void)r;')
        retire = mann.get('retire')
        if retire is not None and retire.get('param') == 'this':
            lines.append(f'auto keep_ = {"r" if result else "0"}; (void)keep_;')
            lines.append(f'xb::retire_guest(guest_, &IF_{mangle(iface)});')
        if result is not None:
            lines.append(f'return {result};')
        return lines

    # ---- coverage ----
    def emit_coverage(self):
        rows = ['interface\tdirection\tmethod\tstatus\treason']
        for r in self.coverage:
            rows.append('\t'.join(str(x).replace('\t', ' ') for x in r))
        return '\n'.join(rows) + '\n'

    def emit_summary(self):
        by = collections.defaultdict(collections.Counter)
        for iface, d, key, status, reason in self.coverage:
            base = status.split('+')[0]
            by[d][base] += 1
            by[d]['total'] += 1
        lines = [f'interfaces bridged: {len(self.bridged)} '
                 f'(g2h {sum(1 for d in self.dirs.values() if "g2h" in d)}, h2g {sum(1 for d in self.dirs.values() if "h2g" in d)})']
        for d in ('g2h', 'h2g'):
            c = by[d]
            parts = ', '.join(f'{k} {c[k]}' for k in ('auto', 'heuristic', 'annotated', 'unsupported', 'host-only', 'dtor') if c[k])
            lines.append(f'{d}: {c["total"]} methods: {parts}')
        reasons = collections.Counter()
        for iface, d, key, status, reason in self.coverage:
            if status == 'unsupported':
                reasons[re.sub(r'^param \d+ \S+ \(.*?\): |^return .*?: ', '', reason)[:90]] += 1
        lines.append('top unsupported reasons:')
        for r, n in reasons.most_common(25):
            lines.append(f'  {n:5d}  {r}')
        if self.only_one_side:
            lines.append('present on one side only: ' + ', '.join(self.only_one_side))
        lines += self.notes
        return '\n'.join(lines) + '\n'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mode', default='sdk')
    ap.add_argument('--guest', required=True)
    ap.add_argument('--host', required=True)
    ap.add_argument('--interfaces', required=True)
    ap.add_argument('--annotations')
    ap.add_argument('--out', required=True)
    ap.add_argument('--include', default='bridge_sdk.h')
    ap.add_argument('--namespace', default='xbgen')
    ap.add_argument('--per-file', type=int, default=12)
    Generator(ap.parse_args()).run()


if __name__ == '__main__':
    main()
