#!/usr/bin/env python3
"""Generate the x86bridge Source interface adapters.

Inputs: two abidump JSON files (guest = i686 MSVC view of the SDK/Mapbase headers the mod
was built with, host = arm64 view of this tree's headers), the interface list and the
annotation file. Output: C++ sources for bridge/generated (or bridge/tests/generated) and a
coverage table. See ../../DESIGN.md.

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
        self.fields = {}           # (record, field) -> (policy, args)
        self.record_versions = []  # (record, factory name)
        if path and os.path.exists(path):
            self.parse(path)

    def parse(self, path):
        for lineno, raw in enumerate(open(path), 1):
            # '#' starts a comment unless it is a parameter index (#0).
            line = re.sub(r'(^|\s)#(\s|$).*', '', raw.rstrip('\n')).strip()
            if not line:
                continue
            words = shlex.split(line)
            head = words[0]
            if head == 'mirror':
                self.mirror.update(words[1:])
            elif head == 'type':
                self.types[words[1]] = (words[2], kv(words[3:]))
            elif head == 'field':
                rec, _, field = words[1].rpartition('::')
                self.fields[(rec, field)] = (words[2], kv(words[3:]))
            elif head == 'factory-record':
                self.record_versions += [(words[1], v) for v in words[2:]]
            elif head == 'iface':
                args = kv(words[2:])
                d = args.get('dir', 'both')
                self.iface_dir[words[1]] = set() if d == 'none' else ({'g2h', 'h2g'} if d == 'both' else {d})
            elif '::' in head:
                # The interface ends at the last '::' before the parameter list, which can hold
                # qualified types of its own.
                name, paren, params = head.partition('(')
                iface, _, selector = name.rpartition('::')
                selector += paren + params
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

    def g2h_post(self, ctx, var):
        return []

    def h2g_post(self, ctx, var):
        return []

    def g2h_ret(self, ctx, call):
        raise Unsupported(f'{type(self).__name__} cannot be a return value')

    def h2g_ret(self, ctx):
        raise Unsupported(f'{type(self).__name__} cannot be a return value')

    def g2h_param(self, ctx, i, var):
        raise Unsupported(f'{type(self).__name__} cannot be a parameter')

    def h2g_param(self, ctx, var):
        raise Unsupported(f'{type(self).__name__} cannot be a parameter')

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


def widen_from_guest(g, h, expr):
    """A guest's 32-bit unsigned long (-1 as an invalid index or handle) is the host's 64-bit -1."""
    if g['kind'] == 'int' and not g.get('signed') and not g.get('wchar') and g.get('size', 4) == 4 and (h.get('size') or 4) > 4:
        return f'xb::widen({expr})'
    return expr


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
        return [f'auto {var} = {widen_from_guest(g, h, scalar_cast_from_guest(g, f"xb::arg(t, {i})"))};'], f'({hs}){var}', 1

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
        return [], 'X86B_RET_U32', f'({hs})({widen_from_guest(g, h, scalar_cast_from_guest(g, "r.u32"))})'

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
        size = self.size_expr(ctx) if self.count else 'sizeof(*r_)'
        return [f'{{ {ps} *r_ = {call}; x86b_gptr g_ = x86b_guest(r_); xb::ret_u32(t, g_ || !r_ ? g_ : xb::ret_slot(r_, {size})); }}'], 'RET_U32'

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
        # A pointer into guest memory (often a buffer the guest passed in) goes back as is.
        return [f'{{ const char *r_ = {call}; x86b_gptr g_ = x86b_guest(r_); xb::ret_u32(t, g_ ? g_ : xb::intern(r_)); }}'], 'RET_U32'

    def h2g_ret(self, ctx):
        return [], 'X86B_RET_U32', f'({spell(self.h)})xb::gptr<const char>(r.u32)'


class KeptStringConv(StringConv):
    """A string the guest keeps after the call (save/restore field names go into the mod's
    symbol table): an interned window copy, never per-call scratch."""

    def h2g_param(self, ctx, var):
        return [f'c.u32({var} ? (x86b_guest({var}) ? x86b_guest({var}) : xb::intern({var})) : 0u);']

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
        return [f'xb::WStr {var}(xb::arg(t, {i}));'], f'({spell(self.h)})({var}.get())', 1

    def h2g_param(self, ctx, var):
        return [f'c.ptr(c.wstr({var}));']

    def g2h_ret(self, ctx, call):
        return [f'xb::ret_u32(t, xb::intern_w({call}));'], 'RET_U32'

    def h2g_ret(self, ctx):
        return [], 'X86B_RET_U32', f'({spell(self.h)})xb::wstr_from_guest_ring(r.u32)'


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


def hooks_expr(t):
    """Per-type hook object for a pointer's pointee (named records only)."""
    p = t.get('pointee', {})
    if p.get('kind') == 'record':
        return f'XB_TYPE({cstr(p["record"])})'
    return 'nullptr'


class OpaqueConv(PtrConv):
    def hooks(self):
        return hooks_expr(self.h)

    def g2h_param(self, ctx, i, var):
        if self.is_ref:
            return [f'auto *{var} = ({self.pointee_spelling()} *)xb::opaque_to_host(xb::arg(t, {i}), {self.hooks()});'], f'*{var}', 1
        return [f'auto {var} = ({spell(self.h)})xb::opaque_to_host(xb::arg(t, {i}), {self.hooks()});'], var, 1

    def h2g_param(self, ctx, var):
        return [f'c.u32(xb::opaque_to_guest((const void *){self.host_ptr(var)}, {self.hooks()}));']

    def g2h_ret(self, ctx, call):
        ref = '&' if self.is_ref else ''
        return [f'xb::ret_u32(t, xb::opaque_to_guest((const void *){ref}({call}), {self.hooks()}));'], 'RET_U32'

    def h2g_ret(self, ctx):
        if self.is_ref:
            return [], 'X86B_RET_U32', f'*({self.pointee_spelling()} *)xb::opaque_to_host(r.u32, {self.hooks()})'
        return [], 'X86B_RET_U32', f'({spell(self.h)})xb::opaque_to_host(r.u32, {self.hooks()})'


class MirrorConv(PtrConv):
    """Object the engine keeps in the mod's layout in the window: same object both ways."""

    def hooks(self):
        return hooks_expr(self.h)

    def g2h_param(self, ctx, i, var):
        ps = self.pointee_spelling()
        return [f'auto *{var} = ({ps} *)xb::mirror_to_host(xb::arg(t, {i}), {self.hooks()});'], self.host_from(var), 1

    def h2g_param(self, ctx, var):
        return [f'c.u32(c.mirror((const void *){self.host_ptr(var)}, {self.hooks()}));']

    def g2h_ret(self, ctx, call):
        ref = '&' if self.is_ref else ''
        return [f'xb::ret_u32(t, xb::mirror_to_guest((const void *){ref}({call}), {self.hooks()}));'], 'RET_U32'

    def h2g_ret(self, ctx):
        ps = self.pointee_spelling()
        return [], 'X86B_RET_U32', self.host_from(f'({ps} *)xb::mirror_to_host(r.u32, {self.hooks()})')


class CustomConv(PtrConv):
    """Hand-written converter in bridge/runtime/sdk_conv.h: h2g copies the record into the
    window (xbsdk::<name>_to_guest), g2h treats it as a mirror (the guest's object is in the
    i386 layout the engine reads)."""

    def __init__(self, g, h, name):
        super().__init__(g, h)
        self.name = name

    def g2h_param(self, ctx, i, var):
        ps = self.pointee_spelling()
        return [f'auto *{var} = ({ps} *)xb::mirror_to_host(xb::arg(t, {i}), {hooks_expr(self.h)});'], self.host_from(var), 1

    def h2g_param(self, ctx, var):
        ps = self.pointee_spelling().replace('const ', '')
        return [f'c.u32(xbsdk::{self.name}_to_guest(c, const_cast<{ps} *>({self.host_ptr(var)})));']

    # Returned objects are engine-owned and kept in guest layout (bf_write from
    # UserMessageBegin): same object both ways.
    def g2h_ret(self, ctx, call):
        return MirrorConv.g2h_ret(self, ctx, call)

    def h2g_ret(self, ctx):
        return MirrorConv.h2g_ret(self, ctx)

    def hooks(self):
        return hooks_expr(self.h)


class HolderConv(PtrConv):
    """A guest object the engine reads or fills through a native stand-in (runtime/sdk_conv.h):
    xbsdk::<name>(guest) builds it, get() is the native pointer (null for a null guest
    pointer), copy_back() writes the engine's changes into the guest object."""

    def __init__(self, g, h, name):
        super().__init__(g, h)
        self.name = name

    def g2h_param(self, ctx, i, var):
        return [f'xbsdk::{self.name} {var}(xb::arg(t, {i}));'], self.host_from(f'{var}.get()'), 1

    def g2h_post(self, ctx, var):
        return [f'{var}.copy_back();']


# Element types of CUtlVector parameters that are the same bytes in both ABIs.
SCALAR_ELEMS = {'int', 'unsigned int', 'short', 'unsigned short', 'char', 'unsigned char', 'signed char',
                'float', 'double', 'bool', 'byte', 'uint8', 'int8', 'uint16', 'int16', 'uint32', 'int32',
                'uint64', 'int64'}


class UtlVectorConv(PtrConv):
    """CUtlVector<T> & / * the callee reads, appends to or replaces: a native vector holding the
    guest's elements for the call, whose contents replace the guest's afterwards (grown through
    the mod's heap, runtime/utl_i386.h). T is a plain value of identical layout or a pointer to
    a bridged interface."""

    def __init__(self, g, h, elem, iface):
        super().__init__(g, h)
        self.elem = elem      # host element spelling
        self.iface = iface    # bridged interface of a pointer element, else None

    def g2h_param(self, ctx, i, var):
        if self.iface:
            ctx.needs.add(self.iface)
            decl = f'xbsdk::UtlVectorIfaces<::{self.iface}> {var}(xb::arg(t, {i}), IF_{mangle(self.iface)});'
        else:
            decl = f'xbsdk::UtlVectorValues<{self.elem}> {var}(xb::arg(t, {i}));'
        return [decl], self.host_from(f'{var}.get()'), 1

    def g2h_post(self, ctx, var):
        return [f'{var}.copy_back();']


class KeyValuesConv(PtrConv):
    """KeyValues trees (runtime/sdk_conv.cpp): the mod has its own symbol table and allocator,
    so each crossing copies the tree. mode=in: the callee reads it; inout: the callee changes it
    and the caller's tree is updated afterwards; own: the callee takes it and frees it when done,
    so the caller's tree is freed; keep: the callee keeps it as long as an object it made, so the
    caller's tree stays allocated (callers go on using it, as they can natively). Returned trees
    belong to the caller (copied, the callee's freed)."""

    def __init__(self, g, h, mode):
        super().__init__(g, h)
        if mode not in ('in', 'inout', 'own', 'keep'):
            raise Unsupported(f'KeyValues mode {mode}')
        self.mode = mode

    def ptr_expr(self, var):
        return f'const_cast<::KeyValues *>({self.host_ptr(var)})'

    def g2h_param(self, ctx, i, var):
        return [f'x86b_gptr {var}_g = xb::arg(t, {i});', f'::KeyValues *{var} = xbsdk::kv_to_host({var}_g);'], \
            self.host_from(var), 1

    def g2h_post(self, ctx, var):
        if self.mode == 'own':
            return [f'xbsdk::kv_free_guest({var}_g);']
        if self.mode == 'keep':
            return []
        if self.mode == 'inout':
            return [f'xbsdk::kv_assign_guest({var}_g, {var});', f'xbsdk::kv_free_host({var});']
        return [f'xbsdk::kv_free_host({var});']

    def h2g_param(self, ctx, var):
        return [f'x86b_gptr {var}_g = xbsdk::kv_to_guest({self.host_ptr(var)});', f'c.u32({var}_g);']

    def h2g_post(self, ctx, var):
        if self.mode in ('own', 'keep'):
            return [f'xbsdk::kv_free_host({self.host_ptr(var)});']
        if self.mode == 'inout':
            return [f'xbsdk::kv_assign_host({self.ptr_expr(var)}, {var}_g);', f'xbsdk::kv_free_guest({var}_g);']
        return [f'xbsdk::kv_free_guest({var}_g);']

    # Returns: mode=own hands the tree to the caller (copied, the callee's freed); otherwise
    # the callee keeps it and the caller gets a copy made once per tree.
    def g2h_ret(self, ctx, call):
        if self.mode == 'own':
            return [f'{{ auto *r_ = {call}; xb::ret_u32(t, xbsdk::kv_to_guest(r_)); xbsdk::kv_free_host(r_); }}'], 'RET_U32'
        return [f'xb::ret_u32(t, xbsdk::kv_to_guest_cached({call}));'], 'RET_U32'

    def h2g_ret(self, ctx):
        if self.mode == 'own':
            return [], 'X86B_RET_U32', '[&] { ::KeyValues *h_ = xbsdk::kv_to_host(r.u32); xbsdk::kv_free_guest(r.u32); return h_; }()'
        return [], 'X86B_RET_U32', 'xbsdk::kv_to_host_cached(r.u32)'


class TypedVoidConv(PtrConv):
    """void * whose record type the bridge names around the call (`method record type=`, RecordScope):
    the candidates are listed in the annotation; the record is converted into scratch for the
    guest and back after the call (runtime/sdk_conv.cpp typed_to_guest). Window pointers pass."""

    def __init__(self, g, h, entries, out):
        super().__init__(g, h)
        self.entries = entries  # [(name, gsize, hsize, rid or None)]
        self.out = out          # the callee only fills the record: the guest starts from zeros

    def g2h_param(self, ctx, i, var):
        return [f'void *{var} = x86b_host(xb::arg(t, {i}));'], var, 1

    def h2g_param(self, ctx, var):
        rows = []
        for name, gsize, hsize, rid in self.entries:
            conv = f'fc_{rid}_to_guest, fc_{rid}_to_host' if rid else 'nullptr, nullptr'
            rows.append(f'{{{cstr(name)}, {gsize}, {hsize}, {conv}}}')
        return [f'static const xbsdk::TypedRecord {var}_t[] = {{{", ".join(rows)}, {{nullptr, 0, 0, nullptr, nullptr}}}};',
                f'c.u32(xbsdk::typed_to_guest(c, (void *){var}, {var}_t, {str(self.out).lower()}));']


class IntLikeConv(Conv):
    """Class wrapping one 32-bit integer whose host width differs (CBaseHandle), or a plain
    integer typedef wider on the host (vgui::HFont), including by reference."""
    dwords = 1

    def __init__(self, g, h, get):
        super().__init__(g, h)
        self.get = get  # accessor for the integer value, '' for a plain integer type
        self.ref = h['kind'] in ('ref', 'ptr')
        self.const = g.get('pointee', {}).get('const', False) if self.ref else True
        self.is_ptr = h['kind'] == 'ptr'
        base = h['pointee'] if self.ref else h
        self.base = spell(base).replace('const ', '')

    def val(self, expr):
        return f'({expr}).{self.get}' if self.get else f'({expr})'

    @property
    def sret(self):
        return bool(self.get) and not self.ref

    @property
    def retkind(self):
        return 'RET_SRET' if self.sret else 'RET_U32'

    def g2h_param(self, ctx, i, var):
        if not self.ref:
            return [f'{self.base} {var} = xb::intlike_from<{self.base}>(xb::arg(t, {i}));'], var, 1
        lines = [f'uint32_t *{var}_g = xb::gptr<uint32_t>(xb::arg(t, {i}));',
                 f'{self.base} {var} = xb::intlike_from<{self.base}>({var}_g ? *{var}_g : 0);']
        return lines, (f'({var}_g ? &{var} : nullptr)' if self.is_ptr else var), 1

    def g2h_post(self, ctx, var):
        if self.ref and not self.const:
            return [f'if ({var}_g) *{var}_g = (uint32_t){self.val(var)};']
        return []

    def h2g_param(self, ctx, var):
        if not self.ref:
            return [f'c.u32((uint32_t){self.val(var)});']
        p = var if self.is_ptr else f'(&{var})'
        lines = [f'x86b_gptr {var}_g = {p} ? xb::Scratch::alloc(4, 4) : 0;',
                 f'if ({var}_g) *xb::gptr<uint32_t>({var}_g) = (uint32_t){self.val("*" + p)};',
                 f'c.u32({var}_g);']
        return lines

    def h2g_post(self, ctx, var):
        if self.ref and not self.const:
            p = var if self.is_ptr else f'(&{var})'
            return [f'if ({var}_g) *{p} = xb::intlike_from<{self.base}>(*xb::gptr<uint32_t>({var}_g));']
        return []

    def g2h_ret(self, ctx, call):
        if self.ref:
            # Reference to the host's value: the guest gets a pointer to a per-thread copy.
            target = f'*({call})' if self.is_ptr else f'({call})'
            return [f'{{ uint32_t v_ = (uint32_t){self.val(target)}; xb::ret_u32(t, xb::ret_slot(&v_, 4)); }}'], 'RET_U32'
        if not self.get:
            return [f'xb::ret_u32(t, (uint32_t)({call}));'], 'RET_U32'
        return [f'{{ uint32_t v_ = (uint32_t){self.val("(" + call + ")")}; memcpy(x86b_host(sret), &v_, 4); xb::ret_u32(t, sret); }}'], 'RET_SRET'

    def h2g_ret(self, ctx):
        if self.ref:
            # The guest returns a pointer to its 32-bit value; the host gets a per-thread copy.
            expr = f'xb::ret_ring<{self.base}>(xb::intlike_from<{self.base}>(r.u32 ? *xb::gptr<uint32_t>(r.u32) : 0))'
            return [], 'X86B_RET_U32', expr if not self.is_ptr else f'&{expr}'
        if not self.get:
            return [], 'X86B_RET_U32', f'({self.base})r.u32'
        return [f'x86b_gptr sret = c.sret(4);'], 'X86B_RET_U32', f'xb::intlike_from<{self.base}>(*xb::gptr<uint32_t>(sret))'


class FieldCopyConv(Conv):
    """Record whose layout differs only in pointer width (or narrow integers): converted field
    by field into a temporary on the callee's side and back after the call (generated
    fc_<record>_to_host / _to_guest in records.cpp). Not for records the callee keeps."""

    def __init__(self, g, h, rec, fid, byval):
        super().__init__(g, h)
        self.rec = rec
        self.fid = fid
        self.byval = byval
        if byval:
            self.const = True
            self.ref = self.is_ptr = False
            self.hs = spell(h)
        else:
            self.ref = True
            self.is_ptr = h['kind'] == 'ptr'
            self.const = g['pointee'].get('const', False)
            self.hs = spell(h['pointee']).replace('const ', '')
        self.gsize = (g if byval else g['pointee'])['size']
        # Annotated 'out': the callee fills the record and the caller may not have set its
        # pointer fields (garbage in an uninitialized trace_t). Plain fields cross as usual;
        # pointer fields go in as null and come back only when the callee set them.
        self.out_only = False
        # Annotated count=: an array of that many records (SurfInfo *pInfos, int nMaxInfos).
        self.count = None
        # Annotated 'snapshot' on a returned pointer or reference: the guest gets a copy in the
        # per-thread return ring (xb::ret_slot), read right after the call.
        self.snapshot = False

    @property
    def dwords(self):
        return (self.gsize + 3) // 4 if self.byval else 1

    def _array_g2h(self, ctx, i, var):
        n = f'(size_t)({ctx.count_expr(self.count)})'
        lines = [f'x86b_gptr {var}_g = xb::arg(t, {i});',
                 f'size_t {var}_n = {var}_g ? {n} : 0;',
                 f'std::vector<std::max_align_t> {var}_buf(({var}_n * sizeof({self.hs})) / sizeof(std::max_align_t) + 1);',
                 f'auto *{var}_h = reinterpret_cast<{self.hs} *>({var}_buf.data());',
                 f'for (size_t i_ = 0; i_ < {var}_n; ++i_) fc_{self.fid}{"_out_in" if self.out_only else ""}_to_host('
                 f'{var}_g + x86b_gptr(i_ * {self.gsize}), {var}_h + i_);']
        return lines, f'({var}_g ? {var}_h : nullptr)', 1

    def g2h_param(self, ctx, i, var):
        if self.count is not None:
            return self._array_g2h(ctx, i, var)
        lines = [f'alignas(16) unsigned char {var}_raw[sizeof({self.hs})] = {{}};',
                 f'auto *{var}_h = reinterpret_cast<{self.hs} *>({var}_raw);']
        if self.byval:
            lines.append(f'fc_{self.fid}_to_host(x86b_get_reg(t, X86B_ESP) + {4 * (i + 1)}, {var}_h);')
            return lines, f'*{var}_h', self.dwords
        lines.append(f'x86b_gptr {var}_g = xb::arg(t, {i});')
        # out: the guest's pointer fields are garbage here; they stay null on the host side.
        lines.append(f'if ({var}_g) fc_{self.fid}{"_out_in" if self.out_only else ""}_to_host({var}_g, {var}_h);')
        return lines, (f'({var}_g ? {var}_h : nullptr)' if self.is_ptr else f'*{var}_h'), 1

    @property
    def out_infix(self):
        return '_out' if self.out_only else ''

    def g2h_post(self, ctx, var):
        if self.byval or self.const:
            return []
        if self.count is not None:
            return [f'for (size_t i_ = 0; i_ < {var}_n; ++i_) fc_{self.fid}_to_guest({var}_h + i_, '
                    f'{var}_g + x86b_gptr(i_ * {self.gsize}));']
        return [f'if ({var}_g) fc_{self.fid}_to_guest({var}_h, {var}_g);']

    def h2g_param(self, ctx, var):
        if self.byval:
            return [f'{{ x86b_gptr tmp_ = xb::Scratch::alloc({self.gsize}, 8); fc_{self.fid}_to_guest(&{var}, tmp_); '
                    f'c.bytes(x86b_host(tmp_), {self.gsize}); }}']
        p = var if self.is_ptr else f'(&{var})'
        if self.count is not None:
            return [f'size_t {var}_n = {p} ? (size_t)({ctx.count_expr(self.count)}) : 0;',
                    f'x86b_gptr {var}_g = {var}_n ? xb::Scratch::alloc({self.gsize} * {var}_n, 8) : 0;',
                    f'for (size_t i_ = 0; i_ < {var}_n; ++i_) fc_{self.fid}{self.out_infix}_to_guest(({p}) + i_, '
                    f'{var}_g + x86b_gptr(i_ * {self.gsize}));',
                    f'c.u32({var}_g);']
        return [f'x86b_gptr {var}_g = {p} ? xb::Scratch::alloc({self.gsize}, 8) : 0;',
                f'if ({var}_g) fc_{self.fid}{self.out_infix}_to_guest({p}, {var}_g);',
                f'c.u32({var}_g);']

    def h2g_post(self, ctx, var):
        if self.byval or self.const:
            return []
        p = var if self.is_ptr else f'(&{var})'
        if self.count is not None:
            return [f'for (size_t i_ = 0; i_ < {var}_n; ++i_) fc_{self.fid}{self.out_infix}_to_host('
                    f'{var}_g + x86b_gptr(i_ * {self.gsize}), const_cast<{self.hs} *>({p}) + i_);']
        return [f'if ({var}_g) fc_{self.fid}{self.out_infix}_to_host({var}_g, const_cast<{self.hs} *>({p}));']

    # By-value returns go through the MSVC hidden return pointer.
    @property
    def sret(self):
        return self.byval

    @property
    def retkind(self):
        return 'RET_SRET' if self.byval else 'RET_U32'

    def g2h_ret(self, ctx, call):
        if self.snapshot:
            ref = '&' if not self.is_ptr else ''
            return [f'{{ const {self.hs} *r_ = {ref}({call}); x86b_gptr g_ = 0;',
                    f'  if (r_) {{ g_ = xb::ret_slot(xb::zero_block, {self.gsize}); fc_{self.fid}_to_guest(r_, g_); }}',
                    '  xb::ret_u32(t, g_); }'], 'RET_U32'
        if not self.byval:
            raise Unsupported('returns a converted record by reference')
        return [f'{{ {self.hs} r_ = {call}; fc_{self.fid}_to_guest(&r_, sret); xb::ret_u32(t, sret); }}'], 'RET_SRET'

    def h2g_ret(self, ctx):
        if not self.byval:
            raise Unsupported('returns a converted record by reference')
        return ([f'x86b_gptr sret = c.sret({self.gsize});'], 'X86B_RET_U32',
                f'[&] {{ alignas(16) unsigned char raw_[sizeof({self.hs})] = {{}}; fc_{self.fid}_to_host(sret, raw_); '
                f'return *reinterpret_cast<{self.hs} *>(raw_); }}()')


class PtrPtrConv(PtrConv):
    """T ** / T *& with T an interface, opaque type or string: an array of guest pointers."""

    def __init__(self, g, h, elem, count, inout):
        super().__init__(g, h)
        self.elem = elem      # ('iface', name) | ('opaque', hooks) | ('string', None)
        self.count = count
        self.inout = inout
        self.count_sub = 0
        self.out = False  # ptrarray out=1: the callee fills the array; what the caller passes is garbage
        inner = h['pointee']
        self.inner = spell(inner)  # host element type, e.g. "IMaterial *"

    def to_host(self, g):
        k, v = self.elem
        if k == 'iface':
            return f'xb::to_host<::{v}>({g}, IF_{mangle(v)})'
        if k == 'string':
            return f'xb::gptr<const char>({g})'
        if k == 'pod':
            return f'x86b_host({g})'
        if k == 'mirror':
            return f'xb::mirror_to_host({g}, {v})'
        return f'xb::opaque_to_host({g}, {v})'

    def to_guest(self, hv):
        k, v = self.elem
        if k == 'iface':
            return f'xb::to_guest(const_cast<::{v} *>({hv}), IF_{mangle(v)})'
        if k == 'string':
            return f'xb::intern({hv})'
        if k == 'pod':
            return f'x86b_guest({hv})'
        if k == 'mirror':
            return f'xb::mirror_to_guest((const void *)({hv}), {v})'
        return f'xb::opaque_to_guest((const void *)({hv}), {v})'

    def n(self, ctx):
        if self.count and self.count[0] == 'nul':
            raise Unsupported('a null-terminated pointer array is only a return value')
        n = ctx.count_expr(self.count)
        if self.count_sub:
            return f'(size_t)(({n}) > {self.count_sub} ? ({n}) - {self.count_sub} : 0)'
        return f'(size_t)({n})' if self.count else '(size_t)1'

    def elem_type(self):
        return self.inner.replace('const *', '*') if self.inner.endswith('const *') else self.inner

    def g2h_param(self, ctx, i, var):
        if self.elem[0] == 'iface':
            ctx.needs.add(self.elem[1])
        et = self.elem_type()
        lines = [f'uint32_t *{var}_g = xb::gptr<uint32_t>(xb::arg(t, {i}));',
                 f'size_t {var}_n = {var}_g ? {self.n(ctx)} : 0;',
                 f'xb::Temp<xb_id<{et}>> {var}({var}_n);']
        if self.out:
            lines.append(f'for (size_t i_ = 0; i_ < {var}_n; ++i_) {var}[i_] = nullptr;')
        else:
            lines.append(f'for (size_t i_ = 0; i_ < {var}_n; ++i_) {var}[i_] = (xb_id<{et}>){self.to_host(f"{var}_g[i_]")};')
        expr = f'({var}_g ? {var}.data() : nullptr)' if not self.is_ref else f'{var}[0]'
        return lines, expr, 1

    def g2h_post(self, ctx, var):
        if not self.inout:
            return []
        return [f'for (size_t i_ = 0; i_ < {var}_n; ++i_) {var}_g[i_] = {self.to_guest(f"{var}[i_]")};']

    def h2g_param(self, ctx, var):
        if self.elem[0] == 'iface':
            ctx.needs.add(self.elem[1])
        p = var if not self.is_ref else f'(&{var})'
        return [f'size_t {var}_n = {p} ? {self.n(ctx)} : 0;',
                f'x86b_gptr {var}_g = {var}_n ? xb::Scratch::alloc(4 * {var}_n, 4) : 0;',
                f'for (size_t i_ = 0; i_ < {var}_n; ++i_) xb::gptr<uint32_t>({var}_g)[i_] = '
                + ('0;' if self.out else f'{self.to_guest(f"({p})[i_]")};'),
                f'c.u32({var}_g);']

    def g2h_ret(self, ctx, call):
        # The guest gets a window copy of the array (per-thread ring, xb::ret_slot) with a null
        # element after the last.
        if self.elem[0] == 'iface':
            ctx.needs.add(self.elem[1])
        if self.count and self.count[0] == 'nul':
            count = ['size_t n_ = 0;', 'if (r_) while (r_[n_]) ++n_;']
        else:
            count = [f'size_t n_ = r_ ? {self.n(ctx)} : 0;']
        return ([f'{{ auto *r_ = {call};'] + ['  ' + l for l in count] +
                ['  xb::Temp<uint32_t> g_(n_ + 1);',
                 f'  for (size_t i_ = 0; i_ < n_; ++i_) g_[i_] = {self.to_guest("r_[i_]")};',
                 '  g_[n_] = 0;',
                 '  xb::ret_u32(t, r_ ? xb::ret_slot(g_.data(), 4 * (n_ + 1)) : 0); }'], 'RET_U32')

    def h2g_ret(self, ctx):
        # The host gets a per-thread array (xb::ret_ptr_array) with a null element after the last.
        if self.elem[0] == 'iface':
            ctx.needs.add(self.elem[1])
        hs = spell(self.h)
        if self.count and self.count[0] == 'nul':
            count = 'size_t n_ = 0; while (g_[n_]) ++n_;'
        else:
            count = f'size_t n_ = {self.n(ctx)};'
        return [], 'X86B_RET_U32', (
            f'[&] {{ const uint32_t *g_ = xb::gptr<uint32_t>(r.u32); if (!r.u32) return ({hs})nullptr; {count} '
            f'void **h_ = xb::ret_ptr_array(n_); for (size_t i_ = 0; i_ < n_; ++i_) h_[i_] = (void *)({self.to_host("g_[i_]")}); '
            f'h_[n_] = nullptr; return ({hs})h_; }}()')

    def h2g_post(self, ctx, var):
        if not self.inout:
            return []
        p = var if not self.is_ref else f'(&{var})'
        et = self.elem_type()
        return [f'for (size_t i_ = 0; i_ < {var}_n; ++i_) ({p})[i_] = (xb_id<{et}>){self.to_host(f"xb::gptr<uint32_t>({var}_g)[i_]")};']


class FnPtrConv(Conv):
    """Function pointer: guest functions become host trampolines and host functions guest
    stubs (generated per function type in fnptrs.cpp)."""
    dwords = 1
    retkind = 'RET_U32'

    def __init__(self, g, h, fid):
        super().__init__(g, h)
        self.fid = fid

    def g2h_param(self, ctx, i, var):
        return [f'auto {var} = ({spell(self.h)})fp_{self.fid}_to_host(xb::arg(t, {i}));'], var, 1

    def h2g_param(self, ctx, var):
        return [f'c.u32(fp_{self.fid}_to_guest((void *){var}));']

    def g2h_ret(self, ctx, call):
        return [f'xb::ret_u32(t, fp_{self.fid}_to_guest((void *)({call})));'], 'RET_U32'

    def h2g_ret(self, ctx):
        return [], 'X86B_RET_U32', f'({spell(self.h)})fp_{self.fid}_to_host(r.u32)'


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


class NullConv(Conv):
    """A returned pointer the engine never sets (annotation 'null', with the reason): the call
    is made and the guest gets null."""
    dwords = 1
    retkind = 'RET_U32'

    def g2h_ret(self, ctx, call):
        return [f'(void)({call});', 'xb::ret_u32(t, 0);'], 'RET_U32'

    def h2g_ret(self, ctx):
        return [], 'X86B_RET_U32', f'({spell(self.h)})nullptr'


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
# Element counts after a pointer to plain values: nEdicts, count, numVerts, nPoints.
COUNT_NAME = re.compile(r'^(n[A-Z_]|num|count|cnt|iCount)|[Cc]ount|Num[A-Z]')
NOT_COUNT_NAME = re.compile(r'(level|index|flag|mask|mode|type|priority|frame|face|mip|node|id$)', re.I)
BYTE_COUNT_NAME = re.compile(r'(size|bytes|len)', re.I)  # a count only of 1-byte elements


class Classifier:
    def __init__(self, ann, layouts, bridged, guest, host, fnptrs=None, records=None):
        self.fnptrs = fnptrs
        self.records = records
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
            if side.get('kind') in ('ptr', 'ref'):
                pointee = side.get('pointee', {})
                if pointee.get('kind') == 'record':
                    names.append(pointee.get('record') + '*')
                names += [n + '*' for n in pointee.get('typedefs', [])]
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
            conv = self.from_policy(g, h, ctx, *policy, ret=ret)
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
            return self.fieldcopy(g, h, g['record'], True)
        if gk == 'fnptr':
            return self.classify_fnptr(g, h, ctx, ret)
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
                conv = StringConv(g, h)
                conv.heuristic = True
                return conv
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
                conv = WStringConv(g, h)  # interned UTF-16 copy for the guest
                conv.heuristic = True
                return conv
            n = ctx.next_size_param()
            if n:
                conv = WBufConv(g, h, n, 'byte' in n[1].lower() or 'sizeof' in n[1].lower())
                conv.heuristic = True
                return conv
            raise Unsupported('wchar_t * buffer without a size parameter needs an annotation')
        if pk in ('bool', 'int', 'float', 'double'):
            if gp.get('size') != hp.get('size'):
                raise Unsupported(f'pointer to {hp["spelling"]} with different width')
            return self.pod_array(g, h, ctx, ret, const)
        if pk == 'record':
            rec = gp['record']
            hrec = hp.get('record')
            if rec.endswith('__'):
                # DECLARE_POINTER_HANDLE( X ): an index or cookie typed as a pointer to a dummy
                # struct; never dereferenced, so it crosses as an opaque value.
                return OpaqueConv(g, h)
            if rec in self.ann.mirror or hrec in self.ann.mirror:
                return MirrorConv(g, h)
            if not ret and rec.startswith('CUtlVector<') and rec == hrec:
                conv = self.utlvector(g, h, rec)
                if conv:
                    return conv
            if gp.get('dynamic') or hp.get('dynamic') or rec in self.known_dynamic:
                if rec in self.bridged:
                    return IfaceConv(g, h, rec)
                raise Unsupported(f'polymorphic {rec} is not bridged')
            if not gp.get('complete') and not hp.get('complete'):
                if '<' in rec:
                    raise Unsupported(f'uninstantiated template {rec}')
                return OpaqueConv(g, h)
            if gp.get('complete') and hp.get('complete') and self.layouts.identical(rec, hrec):
                return self.pod_array(g, h, ctx, ret, const)
            if not gp.get('complete') or not hp.get('complete'):
                raise Unsupported(f'{rec} complete on one side only')
            if ret:
                raise Unsupported(f'returns a pointer to {rec} (different layout)')
            return self.fieldcopy(g, h, rec, False)
        if pk == 'ptr':
            return self.classify_ptrptr(g, h, ctx, ret, None)
        if pk == 'fnptr':
            raise Unsupported(f'pointer to function pointer {h["spelling"]}')
        raise Unsupported(f'pointer to {pk}')

    def utlvector(self, g, h, rec):
        """UtlVectorConv for CUtlVector<T> with a default allocator, else None."""
        elem = rec[len('CUtlVector<'):-1].strip()
        if ',' in elem or '<' in elem:
            return None
        if elem.endswith('*'):
            name = elem[:-1].strip()
            return UtlVectorConv(g, h, elem, name) if name in self.bridged else None
        if elem in SCALAR_ELEMS:
            return UtlVectorConv(g, h, elem, None)
        gr, hr = self.ghost['records'].get(elem), self.hhost['records'].get(elem)
        if gr and hr and not gr.get('dynamic') and self.layouts.identical(elem):
            return UtlVectorConv(g, h, elem, None)
        return None

    def pod_array(self, g, h, ctx, ret, const):
        """Pointer to plain values: one element, or as many as an element-count parameter that
        follows it says (const unsigned short *pEdictIndices, int nEdicts)."""
        if not ret and h['kind'] == 'ptr':
            n = ctx.next_count_param(g.get('pointee', {}).get('size', 0))
            if n:
                conv = PodPtrConv(g, h, n, const)
                conv.heuristic = True
                return conv
        return PodPtrConv(g, h, None, const)

    def fieldcopy(self, g, h, rec, byval):
        fid, info = self.records(rec)
        if isinstance(info, str):
            raise Unsupported(f'{rec} with different layout: {info}')
        conv = FieldCopyConv(g, h, rec, fid, byval)
        conv.heuristic = info['pointers']
        if byval and (h.get('size') or 0) and not g.get('trivial_copy', True):
            raise Unsupported(f'{rec} by value is not trivially copyable')
        return conv

    def classify_ptrptr(self, g, h, ctx, ret, count, annotated=False):
        """T ** and T *& where T is an interface, a mirrored, opaque or incomplete type, void or
        const char. A returned array needs its length annotated (ret ptrarray count=...)."""
        if ret and (count is None or h['kind'] != 'ptr'):
            raise Unsupported(f'returns a pointer to pointer {h["spelling"]}')
        inner_g, inner_h = g['pointee'], h['pointee']
        target_g, target_h = inner_g.get('pointee', {}), inner_h.get('pointee', {})
        k = target_g.get('kind')
        inout = not inner_g.get('const', False)
        elem = None
        if k == 'record':
            rec = target_g['record']
            if rec in self.bridged:
                elem = ('iface', rec)
            elif rec in self.ann.mirror:
                elem = ('mirror', hooks_expr(inner_h))
            elif not target_g.get('complete') and not target_h.get('complete') and '<' not in rec:
                elem = ('opaque', hooks_expr(inner_h))
            elif rec.endswith('__'):
                # DECLARE_POINTER_HANDLE( X ): struct X__ { int unused; } *X, a handle value.
                elem = ('opaque', hooks_expr(inner_h))
            elif (annotated and target_g.get('complete') and target_h.get('complete')
                  and self.layouts.identical(rec, target_h.get('record'))):
                # Pointers to plain records (Vector *): window addresses either way. Only on
                # request: an out array the engine allocates (CreateDebugMesh) is not in the window.
                elem = ('pod', None)
        elif k == 'void':
            elem = ('opaque', 'nullptr')
        elif k == 'int' and target_g.get('canon') == 'const char':
            elem = ('string', None)
            inout = inout and ctx.direction == 'h2g'
        if elem is None:
            raise Unsupported(f'pointer to pointer {h["spelling"]} needs an annotation')
        heuristic = False
        if count is None and h['kind'] == 'ptr':
            count = ctx.next_size_param()
            heuristic = True
        conv = PtrPtrConv(g, h, elem, count, inout)
        conv.heuristic = heuristic
        return conv

    def classify_fnptr(self, g, h, ctx, ret):
        fid, info = self.fnptrs(g, h)
        # A function crossing g2h as a parameter (or h2g as a return) is called by the host:
        # it needs a trampoline (the 'h2g' calling direction). The other way needs a stub.
        need = 'h2g' if (ctx.direction == 'g2h') != ret else 'g2h'
        if isinstance(info[need], str):
            raise Unsupported(f'function pointer {h["spelling"]}: {info[need]}')
        return FnPtrConv(g, h, fid)
    def from_policy(self, g, h, ctx, policy, args, ret=False):
        count = ctx.param_ref(args['count']) if 'count' in args else None
        if policy == 'opaque':
            return OpaqueConv(g, h)
        if policy == 'string':
            return KeptStringConv(g, h) if args.get('kept') else StringConv(g, h)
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
        if policy == 'custom':
            return CustomConv(g, h, args['name'])
        if policy == 'holder':
            return HolderConv(g, h, args['name'])
        if policy == 'kv':
            return KeyValuesConv(g, h, args.get('mode', 'in'))
        if policy == 'typed':
            entries = []
            for name in args.get('types', '').split(','):
                gr, hr = self.ghost['records'].get(name), self.hhost['records'].get(name)
                if not gr or not hr:
                    raise Unsupported(f'typed: no layout for {name} (add its header to sdk_headers.h)')
                if self.layouts.identical(name):
                    entries.append((name, gr['size'], hr['size'], None))
                    continue
                rid, info = self.records(name)
                if isinstance(info, str):
                    raise Unsupported(f'typed: {name}: {info}')
                entries.append((name, gr['size'], hr['size'], rid))
            return TypedVoidConv(g, h, entries, args.get('out') == '1')
        if policy == 'intlike':
            return IntLikeConv(g, h, args.get('get', ''))
        if policy == 'ptrarray':
            if 'pointee' not in g or 'pointee' not in h:
                raise Unsupported(f"ptrarray on {h['spelling']}, not a pointer to pointers")
            conv = self.classify_ptrptr(g, h, ctx, ret, count, annotated=True)
            conv.count_sub = int(args.get('count_sub', '0'))
            if args.get('out') == '1':
                if not conv.inout:
                    raise Unsupported(f"ptrarray out=1 on {h['spelling']}: the array is const")
                conv.out = True
            if args.get('in') == '1':
                conv.inout = False  # the callee only reads the array: nothing to copy back
            return conv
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
        if policy in ('out', 'records'):
            # out: the callee fills the record(s); records: an array of field-copied records.
            conv = self.classify(g, h, ctx)
            if not isinstance(conv, FieldCopyConv) or conv.byval or (policy == 'out' and conv.const):
                raise Unsupported(f"'{policy}' on {h['spelling']}: not a field-copied record")
            conv.out_only = policy == 'out'
            conv.count = count
            return conv
        if policy == 'snapshot':
            if not ret or h['kind'] not in ('ptr', 'ref') or g['pointee'].get('kind') != 'record':
                raise Unsupported("'snapshot' is for a returned pointer or reference to a record")
            conv = self.fieldcopy(g, h, g['pointee']['record'], False)
            conv.snapshot = True
            return conv
        if policy == 'null':
            if not ret:
                raise Unsupported("'null' is for a return value")
            return NullConv(g, h)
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

    def next_count_param(self, elem_size=0):
        """An int right after (or before) this parameter named like an element count, else None.
        Byte sizes count only arrays of 1-byte elements."""
        if self.index is None:
            return None
        for nxt in (self.index + 1, self.index - 1):  # (T *p, int n) or (int n, T *p)
            if 0 <= nxt < len(self.params):
                p = self.params[nxt]
                name = p['name']
                if p['type']['kind'] != 'int' or NOT_COUNT_NAME.search(name):
                    continue
                if BYTE_COUNT_NAME.search(name) and elem_size != 1:
                    continue
                if COUNT_NAME.search(name) or (elem_size == 1 and BYTE_COUNT_NAME.search(name)):
                    return (nxt, name)
        return None

    def param_ref(self, spec):
        if spec.isdigit():
            return ('const', spec)
        if spec == 'nul':
            # A returned array that ends with a null element.
            return ('nul', None)
        if spec.startswith('*'):
            # The value an int * parameter points to after the call (GetObjectList's count).
            return ('deref', self.param_ref(spec[1:])[0])
        if spec.startswith('self.'):
            # A call on the object itself (the callee's own count: GetActiveObjectCount()).
            return ('self', spec[5:])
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
        if ref[0] == 'self':
            return f'(int)(self->{ref[1]})' if self.direction == 'g2h' else f'(int)(this->{ref[1]})'
        if ref[0] == 'deref':
            if self.dword_index is not None:
                g = f'xb::arg(t, {self.dword_index[ref[1]]})'
                return f'({g} ? *xb::gptr<int32_t>({g}) : 0)'
            return f'({self.var_prefix}{ref[1]} ? *{self.var_prefix}{ref[1]} : 0)'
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
# guest implementations

CLASS_BASES = re.compile(r'\b(class|struct|abstract_class)\s+(?:\w+\s+)*?(\w+)\s*(?:final\s*)?:\s*([^{;()]*)\{')


def guest_implemented(src, interfaces):
    """Interfaces some concrete class in the guest SDK sources derives from, at any depth."""
    by_short = collections.defaultdict(set)
    for name in interfaces:
        by_short[name.split('::')[-1]].add(name)
    bases = collections.defaultdict(set)
    concrete = set()
    for top in ('game', 'public', 'common', 'tier1', 'vgui2'):
        for dirpath, _, files in os.walk(os.path.join(src, top)):
            for f in files:
                if not f.endswith(('.h', '.cpp')):
                    continue
                text = open(os.path.join(dirpath, f), errors='ignore').read()
                text = re.sub(r'//[^\n]*|/\*.*?\*/', '', text, flags=re.S)
                for kind, name, base_list in CLASS_BASES.findall(text):
                    for base in re.findall(r'([\w:]+)\s*(?:<[^>]*>)?\s*(?:,|$)', base_list.strip()):
                        bases[name].add(base.split('::')[-1])
                    if kind != 'abstract_class' and name not in by_short:
                        concrete.add(name)
    found = set()
    seen = set()
    pending = list(concrete)
    while pending:
        for base in bases.get(pending.pop(), ()):
            if base not in seen:
                seen.add(base)
                found |= by_short.get(base, set())
                pending.append(base)
    for name in list(found):
        pending.append(name)
    while pending:
        for b in interfaces[pending.pop()]['bases']:
            if b['name'] in interfaces and b['name'] not in found:
                found.add(b['name'])
                pending.append(b['name'])
    return found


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
        self.guest_implemented = guest_implemented(args.guest_src, self.guest['interfaces']) if args.guest_src else None
        self.coverage = []
        self.notes = []
        self.accessors = {}
        self.robbers = {}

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
            if d not in ('g2h', 'h2g', 'both', 'mirror'):
                sys.exit(f'{path}: bad direction {d} for {name}')
            roots[name] = (dirs, versions)
        return roots

    # -- direction closure --
    def compute_dirs(self):
        self.close_dirs(set())
        if self.guest_implemented is None:
            return
        # Objects the engine hands out (method results, out pointers) and no guest class
        # implements come back from the mod only as the engine's own, which unwrap: they need
        # no host proxy. Callbacks the mod passes in keep theirs.
        gi = self.guest['interfaces']
        handed_out = set()
        for n, d in self.dirs.items():
            if 'g2h' not in d:
                continue
            for m in gi[n]['methods']:
                t = m['ret']
                if t['kind'] in ('ptr', 'ref') and t.get('pointee', {}).get('kind') == 'record':
                    handed_out.add(t['pointee']['record'])
                for p in m['params']:
                    t = p['type']
                    inner = t.get('pointee', {}) if t['kind'] in ('ptr', 'ref') else {}
                    if inner.get('kind') == 'ptr' and inner.get('pointee', {}).get('kind') == 'record':
                        handed_out.add(inner['pointee']['record'])
        blocked = {n for n in handed_out if n not in self.guest_implemented}
        self.close_dirs(blocked)

    def close_dirs(self, blocked):
        """Direction closure from the roots; no guest-to-host direction is inferred for blocked."""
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
                    if d == 'mirror':
                        continue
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
                            # Factory roots keep the direction the inventory gives them.
                            if (r in self.ann.iface_dir or r in self.ann.mirror
                                    or (r in self.roots and (self.roots[r][1] or 'mirror' in self.roots[r][0]))):
                                continue
                            if rd == 'h2g' and r in blocked:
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
        # A hand-written body serves one direction: dir=h2g for the host proxy, else g2h.
        if 'custom' in method_ann and method_ann['custom'].get('dir', 'g2h') != direction:
            del method_ann['custom']
        if hm is None:
            raise Unsupported('no matching host method')
        if len(gm['params']) != len(hm['params']):
            raise Unsupported('parameter count differs')
        if direction == 'h2g' and hm['access'] == 'private':
            raise Unsupported('host method is private')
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
                if 'custom' not in method_ann:
                    raise Unsupported(f'param {i} {hp["name"]} ({hp["type"]["spelling"]}): {e}')
                conv = SkipConv(gp['type'], hp['type'])  # a hand-written body reads it; only its size counts
            if isinstance(conv, IfaceByNameConv) or isinstance(conv, VoidConv):
                raise Unsupported(f'param {i}: policy not valid for a parameter')
            annotated |= conv.annotated or pol is not None
            heuristic |= conv.heuristic
            convs.append(conv)
        ctx = MethodCtx(what, direction, hm['params'], None, prefix)
        try:
            ret = cls.classify(gm['ret'], hm['ret'], ctx, param_pol.get('ret'), ret=True)
        except Unsupported as e:
            if 'custom' not in method_ann:
                raise Unsupported(f'return {hm["ret"]["spelling"]}: {e}')
            ret = SkipConv(gm['ret'], hm['ret'])  # the hand-written body sets EAX itself
        if isinstance(ret, (BufConv, WBufConv, SkipConv)) and 'custom' not in method_ann:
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
        self.fn_registry = collections.OrderedDict()
        self.rec_registry = collections.OrderedDict()
        self.record_notes = {}
        cls = Classifier(self.ann, self.layouts, self.bridged, self.guest, self.host, self.fnptr_info, self.record_info)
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
        outputs['fnptrs.cpp'] = self.emit_fnptrs()
        outputs['records.cpp'] = self.emit_records()
        outputs['xbgen.h'] = self.emit_header(names)
        outputs['versions.cpp'] = self.emit_versions(names)
        outputs['coverage.tsv'] = self.emit_coverage()
        outputs['coverage.txt'] = self.emit_summary()
        outputs['coverage-interfaces.tsv'] = self.emit_iface_coverage()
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
        return (f'// Generated by bridge/codegen/generate.py. Do not edit.\n'
                f'#include "{inc}"\n#include "xb.h"\n#include "xbgen.h"\n'
                + ''.join(f'#include "{x}"\n' for x in self.args.extra_include) +
                f'#include <stdarg.h>\n#include <cstddef>\n#include <vector>\n\n'
                f'#pragma clang diagnostic ignored "-Wunused-parameter"\n'
                f'#pragma clang diagnostic ignored "-Wunused-variable"\n'
                f'#pragma clang diagnostic ignored "-Woverloaded-virtual"\n'
                f'#pragma clang diagnostic ignored "-Wcast-qual"\n\n'
                f'namespace {self.ns} {{\n\n'
                f'// Private host methods (accessor): Tag::pm() gives the member pointer.\n'
                f'template <class Tag, typename Tag::type M> struct Robber {{\n'
                f'    friend typename Tag::type rob(Tag) {{ return M; }}\n}};\n\n')

    def emit_header(self, names):
        lines = ['// Generated by bridge/codegen/generate.py. Do not edit.', '#pragma once', '#include "xb.h"', '',
                 f'namespace {self.ns} {{']
        for n in names:
            lines.append(f'extern const xb::IfaceInfo IF_{mangle(n)}; // {n}: {"+".join(sorted(self.dirs[n]))}')
        for rec, (rid, info) in self.rec_registry.items():
            if not isinstance(info, str):
                lines.append(f'void fc_{rid}_to_host(x86b_gptr guest, void *host);   // {rec}')
                lines.append(f'void fc_{rid}_to_guest(const void *host, x86b_gptr guest);')
                lines.append(f'void fc_{rid}_out_to_host(x86b_gptr guest, void *host);')
                lines.append(f'void fc_{rid}_out_in_to_host(x86b_gptr guest, void *host);')
                lines.append(f'void fc_{rid}_out_to_guest(const void *host, x86b_gptr guest);')
        for key, (fid, info) in self.fn_registry.items():
            lines.append(f'void *fp_{fid}_to_host(x86b_gptr guest_fn);   // {key}')
            lines.append(f'x86b_gptr fp_{fid}_to_guest(void *host_fn);')
        lines.append('// Registers every factory name below with xb::register_versions.')
        lines.append('void register_versions();')
        lines.append('// The descriptor of a bridged class by its qualified name ("IServerNetworkable"), or null.')
        lines.append('const xb::IfaceInfo *iface_by_name(const char *name);')
        lines.append(f'}} // namespace {self.ns}')
        return '\n'.join(lines) + '\n'

    def emit_versions(self, names):
        lines = ['// Generated by bridge/codegen/generate.py. Do not edit.', '#include "xbgen.h"', '#include <string.h>', '']
        if self.ann.record_versions:
            # Engine records a factory hands out whose layout is the same in both ABIs: the mod
            # reads a window alias of the engine's own (runtime/aliases.cpp).
            lines += ['namespace xbsdk {', 'x86b_gptr alias_to_guest(const void *host, size_t record);', '}', '']
        lines += [f'namespace {self.ns} {{', 'static const xb::IfaceInfo *const kByName[] = {']
        for n in sorted(names):
            lines.append(f'    &IF_{mangle(n)},')
        lines.append('};')
        lines.append('const xb::IfaceInfo *iface_by_name(const char *name) {')
        lines.append('    size_t lo = 0, hi = sizeof(kByName) / sizeof(kByName[0]);')
        lines.append('    while (lo < hi) {')
        lines.append('        size_t mid = (lo + hi) / 2;')
        lines.append('        int c = strcmp(kByName[mid]->name, name);')
        lines.append('        if (c == 0) return kByName[mid];')
        lines.append('        if (c < 0) lo = mid + 1; else hi = mid;')
        lines.append('    }')
        lines.append('    return nullptr;')
        lines.append('}')
        lines.append('static const xb::VersionEntry kVersions[] = {')
        for n, (d, versions) in self.roots.items():
            if n not in self.bridged:
                continue
            for v in versions:
                lines.append(f'    {{{cstr(v)}, &IF_{mangle(n)}}},')
        for rec, v in self.ann.record_versions:
            if not self.layouts.identical(rec):
                sys.exit(f'factory-record {rec}: its layout differs between the guest and the host')
            size = self.host['records'][rec]['size']
            lines.append(f'    {{{cstr(v)}, nullptr, [](const void *host) {{ return xbsdk::alias_to_guest(host, {size}); }}}},')
        lines.append('    {nullptr, nullptr}};')
        lines.append('void register_versions() {')
        lines.append('    xb::register_versions(kVersions, sizeof(kVersions) / sizeof(kVersions[0]) - 1);')
        lines.append('    xb::register_ifaces(kByName, sizeof(kByName) / sizeof(kByName[0]));')
        lines.append('}')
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
        if 'g2h' in dirs or 'mirror' in dirs:
            code = self.emit_g2h(name, gi, hi, matches, gmethods)
            for decl, entries in self.accessors.get(name, {}).items():
                out.append(f'struct Acc_{m}__{mangle(decl)} : ::{decl} {{\n' + '\n'.join(entries) + '\n};')
            out += self.robbers.get(name, [])
            out.append(code)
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
            self.coverage.append((name, 'mirror' if self.dirs[name] == {'mirror'} else 'g2h', key, status, reason))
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
        if self.dirs.get(iface) == {'mirror'}:
            lines.insert(1, f'    auto *self = static_cast<{cxx} *>(xb::mirror_self(t, {off}, XB_TYPE({cstr(iface)}), {cstr(what)}, {str(variadic).lower()}));')
        else:
            lines.insert(1, f'    auto *self = xb::self<{cxx}>(t, {off}, {cstr(what)}, {str(variadic).lower()});')
        lines.insert(2, f'    if (!self) return xb::bad_this(t, {cstr(what)}, {pop}, xb::{retkind});')
        if variadic:
            fmt_var = f'p{len(convs) - 1}'
            lines.append(f'    char fmtbuf_[4096];')
            lines.append(f'    xb::format_guest(fmtbuf_, sizeof(fmtbuf_), {fmt_var}, t, {index});')
            args[-1] = '"%s"'
            args.append('fmtbuf_')
        decl = hm['class']
        if hm['access'] in ('protected', 'private'):
            acc = self.accessor(iface, hm)
            call = f'(static_cast<::{decl} *>(self)->*{acc}())({", ".join(args)})'
        else:
            call = f'static_cast<::{decl} *>(self)->{hm["name"]}({", ".join(args)})'
        custom = mann.get('custom')
        if custom is not None:
            # Hand-written body (runtime/sdk_conv.cpp): it reads the guest arguments itself and
            # sets the return value; the generated conversions only size the stack.
            lines = [lines[0], lines[1], lines[2], '    XB_TRY',
                     f'        xbsdk::{custom["name"]}(t, static_cast<::{decl} *>(self));',
                     f'    XB_CATCH(t, {cstr(what)})', f'    return {pop};', '}']
            return '\n'.join(lines)
        body, _ = ret.g2h_ret(ctx, call)
        lines.append('    XB_TRY')
        record = mann.get('record')
        if record is not None:
            # The void * records the call hands the mod's handlers are of this type
            # (typed parameters, runtime/sdk_conv.h).
            lines.append(f'        xbsdk::RecordScope record_({cstr(record["type"])});')
        lines += ['        ' + l for l in body]
        for i, conv in enumerate(convs):
            lines += ['        ' + l for l in conv.g2h_post(ctx, f'p{i}')]
        if self.has_inline_data(iface) and not gm.get('const') and 'keeps-data' not in mann:
            # The mod reads the object's data members inline (IMaterialVar's value): a call that
            # may have changed them refreshes the guest proxy before the mod reads them again.
            lines.append(f'        xb::resync(self, IF_{mangle(iface)});')
        lines.append(f'    XB_CATCH(t, {cstr(what)})')
        retire = mann.get('retire')
        if retire is not None:
            target = retire.get('param', retire.get('', ''))
            lines += self.g2h_retire(mann, hm, convs)
        lines.append(f'    return {pop};')
        lines.append('}')
        return '\n'.join(lines)

    def has_inline_data(self, iface):
        gi = self.guest['interfaces'][iface]
        return 'g2h' in self.dirs.get(iface, ()) and gi['size'] > 4 * len(gi['vftables'])

    def accessor(self, iface, hm):
        """Member pointer to a protected or private host method. Protected: formed inside a
        derived helper struct. Private: named in an explicit instantiation, where access is
        not checked ([temp.explicit]), and handed out by a friend of a tag type."""
        # Derive from the declaring class: a derived interface may hide the name.
        decl = hm['class']
        params = ', '.join(p['type']['spelling'] for p in hm['params'])
        if hm['variadic']:
            params += ', ...' if params else '...'
        const = ' const' if hm['const'] else ''
        ptype = f'xb_id<{hm["ret"]["spelling"]}> (::{decl}::*)({params}){const}'
        if hm['access'] == 'private':
            entries = self.robbers.setdefault(iface, [])
            tag = f'Rob_{mangle(iface)}_{len(entries)}'
            entries.append(f'struct {tag} {{\n    using type = {ptype};\n    friend type rob({tag});\n'
                           f'    static type pm() {{ return rob({tag}{{}}); }}\n}};\n'
                           f'template struct Robber<{tag}, &::{decl}::{hm["name"]}>;')
            return f'{tag}::pm'
        acc = f'Acc_{mangle(iface)}__{mangle(decl)}'
        entries = self.accessors.setdefault(iface, collections.OrderedDict()).setdefault(decl, [])
        idx = len(entries)
        entries.append(f'    static auto pm_{idx}() {{ return static_cast<{ptype}>(&{acc}::{hm["name"]}); }}')
        return f'{acc}::pm_{idx}'

    def fnptr_info(self, g, h):
        key = h['canon']
        if key in self.fn_registry:
            return self.fn_registry[key]
        fid = len(self.fn_registry)
        info = {'g': g.get('fn'), 'h': h.get('fn'), 'spell': h['spelling'], 'h2g': 'pending', 'g2h': 'pending'}
        self.fn_registry[key] = (fid, info)
        gfn, hfn = info['g'], info['h']
        what = f'fnptr {h["spelling"]}'
        if not gfn or not hfn or len(gfn['params']) != len(hfn['params']):
            info['h2g'] = info['g2h'] = 'signature differs'
            return fid, info
        if gfn.get('cc') not in ('cdecl', 'stdcall'):
            info['h2g'] = info['g2h'] = f'calling convention {gfn.get("cc")}'
            return fid, info
        params = [{'name': f'a{i}', 'type': t} for i, t in enumerate(hfn['params'])]
        for d in ('h2g', 'g2h'):
            try:
                convs = []
                for i, (gt, ht) in enumerate(zip(gfn['params'], hfn['params'])):
                    convs.append(self.cls.classify(gt, ht, MethodCtx(what, d, params, i, 'a' if d == 'h2g' else 'p')))
                ret = self.cls.classify(gfn['ret'], hfn['ret'], MethodCtx(what, d, params, None, 'a'), ret=True)
                if getattr(ret, 'sret', False):
                    raise Unsupported('free function returning a record')
                # Dry runs: every conversion must be expressible in this direction.
                dctx = MethodCtx(what, d, params, None, 'a')
                dctx.dword_index = {i: i for i in range(len(params))}
                if d == 'h2g':
                    ret.h2g_ret(dctx)
                    for i, conv in enumerate(convs):
                        conv.h2g_param(dctx, f'a{i}')
                else:
                    ret.g2h_ret(dctx, 'f()')
                    for i, conv in enumerate(convs):
                        conv.g2h_param(dctx, i, f'p{i}')
                if gfn.get('variadic') and (not convs or not isinstance(convs[-1], StringConv)):
                    raise Unsupported('variadic without a trailing format string')
                info[d] = (convs, ret)
            except Unsupported as e:
                info[d] = str(e)
        return fid, info

    def record_info(self, rec):
        """Flatten a record pair into copy items, or return a reason string."""
        if rec in self.rec_registry:
            return self.rec_registry[rec]
        rid = mangle(rec)
        self.rec_registry[rec] = (rid, 'recursive record')
        try:
            items = []
            pointers = self.flatten(rec, rec, 0, 0, items, 0)
            info = {'items': items, 'pointers': pointers,
                    'gsize': self.guest['records'][rec]['size'], 'hsize': self.host['records'][rec]['size']}
        except Unsupported as e:
            info = str(e)
        self.rec_registry[rec] = (rid, info)
        return rid, info

    def flatten(self, top, rec, goff, hoff, items, depth):
        if depth > 6:
            raise Unsupported('nesting too deep')
        if '<' in rec:
            raise Unsupported(f'template {rec}')
        gr, hr = self.guest['records'].get(rec), self.host['records'].get(rec)
        if not gr or not hr:
            raise Unsupported(f'no layout for {rec}')
        if gr['dynamic'] or hr['dynamic']:
            raise Unsupported(f'{rec} has virtual functions')
        if self.layouts.identical(rec):
            items.append(('bytes', goff, hoff, gr['size']))
            return False
        if gr.get('union') or hr.get('union'):
            raise Unsupported(f'union {rec}')
        if len(gr['bases']) != len(hr['bases']):
            raise Unsupported(f'{rec} bases differ')
        pointers = False
        for gb, hb in zip(gr['bases'], hr['bases']):
            if gb['name'] != hb['name'] or gb['offset'] < 0:
                raise Unsupported(f'{rec} bases differ')
            pointers |= self.flatten(top, gb['name'], goff + gb['offset'], hoff + hb['offset'], items, depth + 1)
        # Fields pair up by name. A field only one side has (Mapbase's
        # FlashlightState_t::m_bAlwaysDraw) is left alone: zero on the host, untouched in the guest.
        hfields = {f['name']: f for f in hr['fields']}
        gnames = {f['name'] for f in gr['fields']}
        for extra in [f['name'] for f in gr['fields'] if f['name'] not in hfields] + \
                     [f['name'] for f in hr['fields'] if f['name'] not in gnames]:
            self.record_notes.setdefault(top, set()).add(f'{rec}::{extra} exists on one side only')
            pointers = True  # report as heuristic
        for gf in gr['fields']:
            hf = hfields.get(gf['name'])
            if hf is None:
                continue
            go, ho = goff + gf['offset_bits'] // 8, hoff + hf['offset_bits'] // 8
            if gf.get('bit_width') or hf.get('bit_width'):
                raise Unsupported(f'{rec}::{gf["name"]} is a bit field')
            ann = self.ann.fields.get((rec, gf['name'])) or self.ann.fields.get((top, gf['name']))
            if ann and ann[0] == 'skip':
                continue
            if ann:
                items.append(('ptr', go, ho, self.field_ptr_kind(rec, gf['name'], gf['type'], hf['type'], ann)))
                pointers = True
                continue
            pointers |= self.flatten_value(top, rec, gf['name'], gf['type'], hf['type'], go, ho, items, depth)
        return pointers

    def flatten_value(self, top, rec, name, gt, ht, go, ho, items, depth):
        if self.layouts.same_scalar_type(gt, ht):
            items.append(('bytes', go, ho, gt['size']))
            return False
        if gt['kind'] in ('int', 'bool') and ht['kind'] == gt['kind']:
            # Integer width differs (long, wchar_t): wchar_t is unsigned UTF-16 in the guest.
            signed = bool(gt.get('signed')) and not gt.get('wchar')
            items.append(('int', go, ho, gt['size'], ht['size'], signed))
            return False
        if gt['kind'] == 'record' and ht['kind'] == 'record' and gt.get('complete') and ht.get('complete'):
            return self.flatten(top, gt['record'], go, ho, items, depth + 1)
        if gt['kind'] in ('ptr', 'fnptr') and ht['kind'] == gt['kind']:
            items.append(('ptr', go, ho, self.field_ptr_kind(rec, name, gt, ht, None)))
            return True
        if gt['kind'] == 'array' and ht['kind'] == 'array' and gt.get('count') == ht.get('count') and gt.get('count'):
            ge, he = gt['element'], ht['element']
            gs, hs = gt['size'] // gt['count'], ht['size'] // ht['count']
            pointers = False
            for i in range(gt['count']):
                pointers |= self.flatten_value(top, rec, name, ge, he, go + i * gs, ho + i * hs, items, depth)
            return pointers
        raise Unsupported(f'{rec}::{name} ({ht["spelling"]}) cannot be converted')

    def field_ptr_kind(self, rec, field, gt, ht, ann):
        """(kind, detail) for a pointer field: string, iface X, mirror, opaque, pod size, fn id."""
        if ann:
            policy, args = ann
            if policy == 'iface':
                name = args['type']
                if name not in self.bridged:
                    raise Unsupported(f'{rec}::{field}: {name} is not bridged')
                return ('iface', name)
            if policy in ('opaque', 'mirror'):
                return (policy, hooks_expr(ht))
            if policy == 'string':
                return ('string', None)
            raise Unsupported(f'{rec}::{field}: field policy {policy}')
        if gt['kind'] == 'fnptr':
            fid, info = self.fnptr_info(gt, ht)
            if isinstance(info['h2g'], str) and isinstance(info['g2h'], str):
                raise Unsupported(f'{rec}::{field}: function pointer {info["h2g"]}')
            return ('fn', fid)
        gp, hp = gt.get('pointee', {}), ht.get('pointee', {})
        k = gp.get('kind')
        if k == 'int' and gp.get('canon') in ('char', 'const char'):
            return ('string', None)
        if k == 'void':
            return ('opaque', 'nullptr')
        if k == 'record':
            r = gp['record']
            if r in self.ann.mirror:
                return ('mirror', hooks_expr(ht))
            if r in self.bridged:
                return ('iface', r)
            if gp.get('dynamic') or hp.get('dynamic'):
                raise Unsupported(f'{rec}::{field}: polymorphic {r} is not bridged')
            if not gp.get('complete') and not hp.get('complete'):
                return ('opaque', hooks_expr(ht))
            if r.endswith('__'):
                # DECLARE_POINTER_HANDLE( X ) field: a handle value, never dereferenced.
                return ('opaque', hooks_expr(ht))
            if gp.get('complete') and hp.get('complete') and self.layouts.identical(r, hp.get('record')):
                return ('pod', gp['size'])
            return ('opaque', hooks_expr(ht))
        if k in ('int', 'float', 'double', 'bool') and gp.get('size') == hp.get('size'):
            return ('pod', gp['size'])
        raise Unsupported(f'{rec}::{field} ({ht["spelling"]}) cannot be converted')

    def guest_fields(self, rec, off, prefix, out, depth=0):
        """Leaf fields of a guest record as (name, offset, size), for the ABI guard's reports."""
        gr = self.guest['records'].get(rec)
        if not gr or depth > 6:
            return
        for b in gr['bases']:
            if b['offset'] >= 0:
                self.guest_fields(b['name'], off + b['offset'], prefix, out, depth + 1)
        for f in gr['fields']:
            t = f['type']
            o = off + f['offset_bits'] // 8
            name = prefix + f['name']
            sub = self.guest['records'].get(t.get('record')) if t.get('kind') == 'record' else None
            if sub and t.get('complete') and not sub.get('union') and not sub.get('dynamic'):
                self.guest_fields(t['record'], o, name + '.', out, depth + 1)
            else:
                out.append((name, o, max(1, t.get('size', 0) or 0)))

    def emit_records(self):
        out = ['// Generated by bridge/codegen/generate.py. Do not edit.',
               '// Field-by-field converters for per-call records whose layout differs between the',
               '// guest (i386) and the host (pointer width, narrow integers).']
        out.append(self.file_header().split('namespace')[0] + f'namespace {self.ns} {{\n')
        def ptr_to_host(kind, detail, v):
            if kind == 'string':
                return f'x86b_host({v})'
            if kind == 'iface':
                return f'(void *)xb::to_host<::{detail}>({v}, IF_{mangle(detail)})'
            if kind == 'mirror':
                return f'xb::mirror_to_host({v}, {detail})'
            if kind == 'opaque':
                return f'xb::opaque_to_host({v}, {detail})'
            if kind == 'pod':
                return f'x86b_host({v})'
            return f'fp_{detail}_to_host({v})'
        def ptr_to_guest(kind, detail, p):
            if kind == 'string':
                return f'({p} ? (x86b_guest({p}) ? x86b_guest({p}) : xb::intern((const char *){p})) : 0)'
            if kind == 'iface':
                return f'xb::to_guest((::{detail} *){p}, IF_{mangle(detail)})'
            if kind == 'mirror':
                return f'xb::mirror_to_guest({p}, {detail})'
            if kind == 'opaque':
                return f'xb::opaque_to_guest({p}, {detail})'
            if kind == 'pod':
                return f'({p} ? (x86b_guest({p}) ? x86b_guest({p}) : xb::ret_slot({p}, {detail})) : 0)'
            return f'fp_{detail}_to_guest((void *){p})'
        for rec, (rid, info) in self.rec_registry.items():
            if isinstance(info, str):
                out.append(f'// {rec}: {info}')
                continue
            th, tg = [], []
            oh, og, oi = [], [], []  # 'out' variants: pointer fields in as null, back only when set
            for item in info['items']:
                kind = item[0]
                if kind == 'bytes':
                    _, go, ho, n = item
                    th.append(f'    memcpy(H + {ho}, G + {go}, {n});')
                    tg.append(f'    memcpy(G + {go}, H + {ho}, {n});')
                    oh.append(th[-1])
                    og.append(tg[-1])
                    oi.append(th[-1])
                elif kind == 'int':
                    _, go, ho, gs, hs, signed = item
                    gt = f'{"int" if signed else "uint"}{gs * 8}_t'
                    ht = f'{"int" if signed else "uint"}{hs * 8}_t'
                    th.append(f'    {{ {gt} v; memcpy(&v, G + {go}, {gs}); {ht} w = ({ht})v; memcpy(H + {ho}, &w, {hs}); }}')
                    tg.append(f'    {{ {ht} w; memcpy(&w, H + {ho}, {hs}); {gt} v = ({gt})w; memcpy(G + {go}, &v, {gs}); }}')
                    oh.append(th[-1])
                    og.append(tg[-1])
                    oi.append(th[-1])
                else:
                    _, go, ho, (pk, detail) = item
                    th.append(f'    {{ uint32_t v; memcpy(&v, G + {go}, 4); void *p = {ptr_to_host(pk, detail, "v")}; memcpy(H + {ho}, &p, sizeof(p)); }}')
                    tg.append(f'    {{ const void *p; memcpy(&p, H + {ho}, sizeof(p)); uint32_t v = {ptr_to_guest(pk, detail, "p")}; memcpy(G + {go}, &v, 4); }}')
                    oh.append(f'    {{ uint32_t v; memcpy(&v, G + {go}, 4); if (v) {{ void *p = {ptr_to_host(pk, detail, "v")}; memcpy(H + {ho}, &p, sizeof(p)); }} }}')
                    og.append(f'    memset(G + {go}, 0, 4);')
                    oi.append(f'    memset(H + {ho}, 0, sizeof(void *));')
            out.append(f'// {rec}: guest {info["gsize"]} bytes, host {info["hsize"]} bytes')
            for note in sorted(self.record_notes.get(rec, ())):
                out.append(f'//   note: {note}')
            # ABI guard (X86B_ABI_GUARD): the guest bytes the converters copy, and the guest's
            # fields, so a guest write the copy-back drops can be named.
            spans = []
            for item in info['items']:
                go, n = item[1], (item[3] if item[0] == 'bytes' else item[3] if item[0] == 'int' else 4)
                if spans and spans[-1][0] + spans[-1][1] == go:
                    spans[-1][1] += n
                else:
                    spans.append([go, n])
            gfields = []
            self.guest_fields(rec, 0, '', gfields)
            out.append(f'static const uint16_t rgc_{rid}[][2] = {{' + ', '.join(f'{{{a}, {b}}}' for a, b in spans) + ('' if spans else '{0, 0}') + '};')
            if gfields:
                out.append(f'static const xb::GuardField rgf_{rid}[] = {{' + ', '.join(f'{{"{n}", {o}, {z}}}' for n, o, z in gfields) + '};')
            out.append(f'static const xb::RecordGuard RG_{rid} = {{"{rec}", {info["gsize"]}, {len(spans)}, rgc_{rid}, {len(gfields)}, '
                       + (f'rgf_{rid}' if gfields else 'nullptr') + '};')
            back = f'    if (xb::g_abi_guard) xb::guard_record_back(g, &RG_{rid});'
            fill = f'    if (xb::g_abi_guard) xb::guard_record_fill(g, &RG_{rid});'
            out.append(f'void fc_{rid}_to_host(x86b_gptr g, void *h) {{')
            out.append(back)
            out.append('    auto *G = static_cast<const char *>(x86b_host(g));')
            out.append('    auto *H = static_cast<char *>(h);')
            out += th
            out.append('}')
            out.append(f'void fc_{rid}_to_guest(const void *h, x86b_gptr g) {{')
            out.append(fill)
            out.append('    auto *G = static_cast<char *>(x86b_host(g));')
            out.append('    auto *H = static_cast<const char *>(h);')
            out += tg
            out.append('}')
            out.append(f'void fc_{rid}_out_to_host(x86b_gptr g, void *h) {{')
            out.append(back)
            out.append('    auto *G = static_cast<const char *>(x86b_host(g));')
            out.append('    auto *H = static_cast<char *>(h);')
            out += oh
            out.append('}')
            out.append(f'void fc_{rid}_out_in_to_host(x86b_gptr g, void *h) {{')
            out.append('    auto *G = static_cast<const char *>(x86b_host(g));')
            out.append('    auto *H = static_cast<char *>(h);')
            out += oi
            out.append('}')
            out.append(f'void fc_{rid}_out_to_guest(const void *h, x86b_gptr g) {{')
            out.append(fill)
            out.append('    auto *G = static_cast<char *>(x86b_host(g));')
            out.append('    auto *H = static_cast<const char *>(h);')
            out += og
            out.append('}')
        out.append(f'}} // namespace {self.ns}')
        return '\n'.join(out) + '\n'

    def emit_fnptrs(self):
        out = [f'// Generated by bridge/codegen/generate.py. Do not edit.',
               f'// Function pointer types crossing the boundary: host trampolines for guest functions',
               f'// and guest stubs for host functions.']
        out.append(self.file_header().split('namespace')[0] + f'namespace {self.ns} {{\n')
        for key, (fid, info) in self.fn_registry.items():
            what = f'fnptr {info["spell"]}'
            gfn, hfn = info['g'], info['h']
            stdcall = gfn and gfn.get('cc') == 'stdcall'
            variadic = bool(hfn and hfn.get('variadic'))
            out.append(f'// ---- {key}: h2g {"ok" if not isinstance(info["h2g"], str) else info["h2g"]}, '
                       f'g2h {"ok" if not isinstance(info["g2h"], str) else info["g2h"]}')
            out.append(f'namespace fp_{fid} {{')
            out.append(f'using F = xb_id<{info["spell"]}>;')
            out.append('static std::atomic<x86b_gptr> slots[32];')
            has_table = not isinstance(info['h2g'], str)
            if has_table:
                convs, ret = info['h2g']
                ctx = MethodCtx(what, 'h2g', [{'name': f'a{i}', 'type': t} for i, t in enumerate(hfn['params'])], None, 'a')
                params = []
                for i, t in enumerate(hfn['params']):
                    sp = t['spelling']
                    params.append(f'xb_id<{sp}> a{i}' if ('(' in sp or '[' in sp) else f'{sp} a{i}')
                if variadic:
                    params.append('...')
                out.append(f'template <int N> static xb_id<{hfn["ret"]["spelling"]}> tramp({", ".join(params)}) {{')
                body = []
                if variadic:
                    last = f'a{len(convs) - 1}'
                    body.append(f'va_list ap_; va_start(ap_, {last}); const char *text_ = xb::vformat_tmp({last}, ap_); va_end(ap_);')
                body.append(f'xb::Call c(slots[N].load(), {str(bool(stdcall)).lower()}, {cstr(what)});')
                pre, runkind, result = ret.h2g_ret(ctx)
                body += pre
                for i, conv in enumerate(convs):
                    if variadic and i == len(convs) - 1:
                        body += ['c.ptr(c.str("%s"));', 'c.ptr(c.str(text_));']
                        continue
                    body += conv.h2g_param(ctx, f'a{i}')
                body.append(f'x86b_value r = c.run({runkind}); (void)r;')
                for i, conv in enumerate(convs):
                    body += conv.h2g_post(ctx, f'a{i}')
                if result is not None:
                    body.append(f'return {result};')
                out += ['    ' + l for l in body]
                out.append('}')
                out.append('static void *const table[32] = {' + ', '.join(f'(void *)&tramp<{i}>' for i in range(32)) + '};')
            out.append('} // namespace')
            if not isinstance(info['g2h'], str):
                convs, ret = info['g2h']
                params = [{'name': f'a{i}', 'type': t} for i, t in enumerate(hfn['params'])]
                ctx = MethodCtx(what, 'g2h', params, None, 'p')
                ctx.dword_index = {}
                k = 0
                for i, conv in enumerate(convs):
                    ctx.dword_index[i] = k
                    k += conv.dwords
                lines = [f'static uint32_t fp_{fid}_stub(x86b_thread *t, void *ctx_) {{',
                         f'    auto f_ = (fp_{fid}::F)ctx_;']
                args = []
                index = 0
                for i, conv in enumerate(convs):
                    pre, expr, n = conv.g2h_param(ctx, index, f'p{i}')
                    lines += ['    ' + l for l in pre]
                    args.append(expr)
                    index += n
                if variadic:
                    lines.append('    char fmtbuf_[4096];')
                    lines.append(f'    xb::format_guest(fmtbuf_, sizeof(fmtbuf_), p{len(convs) - 1}, t, {index});')
                    args[-1] = '"%s"'
                    args.append('fmtbuf_')
                body, _ = ret.g2h_ret(ctx, f'f_({", ".join(args)})')
                lines.append('    XB_TRY')
                lines += ['        ' + l for l in body]
                for i, conv in enumerate(convs):
                    lines += ['        ' + l for l in conv.g2h_post(ctx, f'p{i}')]
                lines.append(f'    XB_CATCH(t, {cstr(what)})')
                lines.append(f'    return {4 * index if stdcall and not variadic else 0};')
                lines.append('}')
                out += lines
            table = f'fp_{fid}::table' if has_table else 'nullptr'
            stub = f'fp_{fid}_stub' if not isinstance(info['g2h'], str) else 'nullptr'
            out.append(f'void *fp_{fid}_to_host(x86b_gptr g) {{ return xb::fnptr_to_host(g, fp_{fid}::slots, {table}, {cstr(what)}); }}')
            out.append(f'x86b_gptr fp_{fid}_to_guest(void *f) {{ return xb::fnptr_to_guest(f, fp_{fid}::slots, {table}, {stub}, {cstr(what)}); }}')
            out.append('')
        out.append(f'}} // namespace {self.ns}')
        return '\n'.join(out) + '\n'

    def g2h_retire(self, mann, hm, convs):
        args = mann['retire']
        what = args.get('param')
        out = []
        for i, (p, conv) in enumerate(zip(hm['params'], convs)):
            if (p['name'] == what or what == f'#{i}') and isinstance(conv, IfaceConv):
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
        members = []
        lines = [f'struct {cls_name} final : public {cxx}, public xb::HostProxy {{',
                 f'    explicit {cls_name}(x86b_gptr g) : xb::HostProxy(g, &IF_{m}) {{}}']
        dtor_slot = -1
        dtor_off = 0
        gd = next((gm for gm in gi['methods'] if gm['dtor']), None)
        if gd is not None:
            # The deleting destructor's place comes from the dumped vftable layouts:
            # MicrosoftVTableContext::getMethodVFTableLocation has no entry for it.
            for vt in gi.get('vftables') or []:
                if '~' in vt['slots']:
                    dtor_slot, dtor_off = vt['slots'].index('~'), vt['offset']
                    break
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
                for target, policy, args in self.ann.for_method(self.chain_names(name), hm):
                    if target == 'method' and policy == 'host-default' and hm['ret']['kind'] == 'bool':
                        body = [f'return {str(args["return"] == "true").lower()};']
                        status, reason = 'host-only', 'annotated bool fallback'
            else:
                try:
                    convs, ret, annotated, heuristic, mann = self.classify_method(name, gm, hm, 'h2g', self.cls)
                    body = self.emit_h2g_body(name, gm, hm, convs, ret, mann)
                    if 'cache' in mann:
                        # The guest object's answer never changes (method cache): keep the first.
                        rs = self.ret_spelling(hm)
                        if hm['params'] or '&' in rs or rs == 'void' or not body or not body[-1].startswith('return '):
                            raise Unsupported('cache needs a method without parameters returning a value')
                        if not any(l.startswith('x86b_value r = c.run(') for l in body) or any('sret' in l for l in body):
                            raise Unsupported('cache needs a register return converted from r alone')
                        # Keyed on the guest object's vftable pointer: a proxy can outlive its
                        # object, and a new object at the same address may be another class.
                        # The guest answer (r) is what is kept. Its native form can be a host
                        # proxy, which the bridge buries or retires when that proxy's own guest
                        # object dies, so the answer is mapped again whenever any host proxy
                        # has left the registry since (xb::host_epoch) instead of handing out
                        # a freed proxy.
                        slot = gm.get('slot')
                        conv = body[-1][len('return '):].rstrip(';')
                        # per=object: objects of one class answer differently, one object always
                        # the same (IServerNetworkable::GetServerClass: CServerNetworkProperty in
                        # every entity). Keyed on the proxy instead of the vftable; the bridge
                        # drops the answer when the guest object may have been replaced
                        # (xb::forget_answers).
                        if mann['cache'].get('per') == 'object':
                            ckey, ckeyed = 'answers_', f'cache_{slot}_answers_'
                        else:
                            ckey, ckeyed = 'vfptr_', f'cache_{slot}_vfptr_'
                        body = [f'const uint32_t vfptr_ = *static_cast<const uint32_t *>(x86b_host(guest_));',
                                'const uint32_t epoch_ = xb::host_epoch();',
                                f'if (vfptr_ && {ckeyed} == {ckey}) {{',
                                f'    if (cache_{slot}_epoch_ == epoch_) return cache_{slot}_;',
                                f'    const x86b_value r = cache_{slot}_r_;',
                                f'    cache_{slot}_ = {conv};',
                                f'    cache_{slot}_epoch_ = epoch_;',
                                f'    return cache_{slot}_;',
                                '}'] + body[:-1] + [
                            f'cache_{slot}_ = {conv};', f'cache_{slot}_r_ = r;',
                            f'{ckeyed} = {ckey};', f'cache_{slot}_epoch_ = epoch_;', f'return cache_{slot}_;']
                        # mutable: const methods (IShader::GetNumParams) keep answers too.
                        members.append(f'    mutable {rs} cache_{slot}_{{}};')
                        members.append(f'    mutable x86b_value cache_{slot}_r_{{}};')
                        members.append(f'    mutable uint32_t {ckeyed} = 0;')
                        members.append(f'    mutable uint32_t cache_{slot}_epoch_ = 0;')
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
        if members:
            lines.append('private:')
            lines += members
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
        custom = mann.get('custom')
        if custom is not None:
            # Hand-written body (runtime/sdk_conv.h): the proxy, the guest method's location and
            # the host arguments; it makes the guest call itself.
            if variadic:
                raise Unsupported('custom body for a variadic method')
            args = ''.join(f', a{i}' for i in range(len(convs)))
            lines.append(f'return xbsdk::{custom["name"]}(static_cast<const xb::HostProxy *>(this), {off}, {slot}, '
                         f'{cstr(what)}{args});')
            return lines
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
            lines.append('(void)r;')
        for i, conv in enumerate(convs):
            lines += conv.h2g_post(ctx, f'a{i}')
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

    def emit_iface_coverage(self):
        """One row per interface and direction: how its methods are handled."""
        by = collections.defaultdict(collections.Counter)
        for iface, d, key, status, reason in self.coverage:
            by[(iface, d)][status.split('+')[0]] += 1
        cols = ('auto', 'heuristic', 'annotated', 'unsupported', 'host-only', 'dtor')
        rows = ['interface\tdirection\tversions\troot\tmethods\t' + '\t'.join(cols)]
        for (iface, d), c in sorted(by.items()):
            versions = ','.join(self.roots.get(iface, (None, []))[1]) or '-'
            root = 'root' if iface in self.roots else 'reached'
            rows.append(f'{iface}\t{d}\t{versions}\t{root}\t{sum(c.values())}\t' + '\t'.join(str(c[k]) for k in cols))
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
    ap.add_argument('--guest-src', help='guest SDK src: engine-made objects no guest class implements get no host proxy')
    ap.add_argument('--annotations')
    ap.add_argument('--out', required=True)
    ap.add_argument('--include', default='bridge_sdk.h')
    ap.add_argument('--namespace', default='xbgen')
    ap.add_argument('--per-file', type=int, default=12)
    ap.add_argument('--extra-include', action='append', default=[])
    Generator(ap.parse_args()).run()


if __name__ == '__main__':
    main()
