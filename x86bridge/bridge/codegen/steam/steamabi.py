#!/usr/bin/env python3
"""Write pe/steam_abi.inc: the guest Steam interface tables, keyed by interface version.

Input: abidump --calls dumps of Steamworks header sets compiled for i686-pc-windows-msvc
(regen.sh). Each `#define STEAMXXX_INTERFACE_VERSION "..."` names the ISteamXxx class
defined just above it in the same header; that class's vftable, in slot order, with each
method's stack bytes and return convention as clang's code generator reports them, becomes
one table. Nothing here is typed by hand except overrides.txt (the values a few methods
return instead of zero).

A version found in several sets must have the same machine-level layout in each (checked);
the first set listed wins. SteamClient() and the SteamXxx() accessor exports of the first
set (SDK 2013's steam_api.dll) hand out that set's versions.
"""
import argparse
import json
import os
import re
import sys

DEFINE = re.compile(r'^\s*#define\s+(STEAM\w*?)_INTERFACE_VERSION\s+"([^"]+)"', re.M)
CLASS = re.compile(r'^class\s+(ISteam\w+)\s*(?:$|[:{])', re.M)
ACCESSOR = re.compile(r'S_API\s+(ISteam\w+)\s*\*\s*S_CALLTYPE\s+(Steam\w+)\s*\(\s*\)\s*;')
RET = {'void': 'Void', 'eax': 'Eax', 'edx:eax': 'EdxEax', 'st0': 'St0', 'sret': 'Sret'}


def lineno(text, pos):
    return text.count('\n', 0, pos) + 1


def cstr(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'


def load_overrides(path):
    out = {}
    with open(path) as f:
        for raw in f:
            line = raw.split('#', 1)[0].strip()
            if not line:
                continue
            key, value = line.split(None, 1)
            value = value.strip()
            if value.startswith('"'):
                out[key] = ('String', json.loads(value))
            else:
                out[key] = ('Int', int(value, 0))
    return out


def is_char_ptr(t):
    return t.get('kind') == 'ptr' and t.get('pointee', {}).get('char') and t['pointee'].get('size') == 1


def method_row(cls, m, overrides, used):
    call = m.get('call')
    if call is None:
        raise SystemExit(f'{cls}::{m["name"]}: no call facts (abidump without --calls?)')
    if not call['callee_pops']:
        raise SystemExit(f'{cls}::{m["name"]}: caller-cleanup virtual (variadic?) not supported')
    ret = call['ret']
    value, arg, text = 'Zero', 0, ''
    key = f'{cls}::{m["name"]}'
    rt = m['ret']
    if key in overrides:
        value, data = overrides[key]
        used.add(key)
        if value == 'String':
            if not is_char_ptr(rt):
                raise SystemExit(f'{key}: string override on a method returning {rt["spelling"]}')
            text = data
        else:
            if ret not in ('eax', 'edx:eax'):
                raise SystemExit(f'{key}: integer override on a {ret} return')
            arg = data
    elif rt.get('kind') == 'ptr':
        # GetISteamXxx(hUser, hPipe, pchVersion): the interface named by the version argument.
        word = 1 if ret == 'sret' else 0
        for p in m['params']:
            if p['name'] == 'pchVersion' and is_char_ptr(p['type']):
                value, arg = 'Interface', word
                break
            word += (p['type'].get('size', 4) + 3) // 4
        else:
            if is_char_ptr(rt):
                value = 'String'
    return (f'{{{cstr(m["name"])}, {call["stack"]}, Ret::{RET[ret]}, {call.get("sret_size", 0)}, '
            f'Value::{value}, {arg}, {cstr(text) if value == "String" else "nullptr"}}}')


def interfaces_of(name, dump_path, header_dir):
    """(version, class name, header, methods in slot order) for every version define."""
    dump = json.load(open(dump_path))
    if not dump.get('microsoft') or 'i686' not in dump.get('target', '') and 'i386' not in dump.get('target', ''):
        raise SystemExit(f'{dump_path}: not an i686 MSVC dump')
    classes = dump['interfaces']
    found, skipped = [], []
    for header in sorted(os.listdir(header_dir)):
        if not header.endswith('.h'):
            continue
        path = os.path.join(header_dir, header)
        text = open(path, encoding='latin-1').read()
        defs = [(m.start(), m.group(1), m.group(2)) for m in DEFINE.finditer(text)]
        decls = [(lineno(text, m.start()), m.group(1)) for m in CLASS.finditer(text)]
        for pos, prefix, version in defs:
            line = lineno(text, pos)
            cls = next((c for c in classes if c.lower() == 'i' + prefix.lower()), None)
            if cls is None:
                skipped.append(f'{version} ({header}: no class I{prefix})')
                continue
            info = classes[cls]
            # The define belongs to the nearest class definition above it; it must be the
            # one the compiler saw (headers keep older layouts under #if).
            above = [l for l, c in decls if c == cls and l < line]
            if (os.path.realpath(info['file']) != os.path.realpath(path) or not above
                    or above[-1] != info['line']):
                skipped.append(f'{version} ({header}:{line}: its class is not the compiled {cls})')
                continue
            tables = info.get('vftables') or []
            if len(tables) != 1 or tables[0]['offset'] != 0:
                raise SystemExit(f'{cls}: expected one vftable at offset 0')
            by_slot = {m['slot']: m for m in info['methods'] if 'slot' in m}
            slots = tables[0]['slots']
            methods = []
            for i, key in enumerate(slots):
                if key == '~':
                    # MSVC's virtual deleting destructor: thiscall with one int (the delete
                    # flags), returns this. Fixed by the ABI; abidump has no decl for it.
                    methods.append({'name': '~', 'key': '~', 'params': [], 'ret': {'kind': 'void'},
                                    'call': {'stack': 4, 'ret': 'eax', 'callee_pops': True}})
                    continue
                if i not in by_slot or by_slot[i]['key'] != key:
                    raise SystemExit(f'{cls}: slot {i} ({key}) has no dumped method')
                methods.append(by_slot[i])
            found.append((version, cls, f'{name}:{header}', methods))
    return found, skipped


def accessors(header_dir):
    out = []
    for header in ('steam_api.h', 'steam_gameserver.h'):
        path = os.path.join(header_dir, header)
        if os.path.exists(path):
            out += ACCESSOR.findall(open(path, encoding='latin-1').read())
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--overrides', required=True)
    ap.add_argument('--set', action='append', required=True, help='name=dump.json=header_dir')
    a = ap.parse_args()
    overrides = load_overrides(a.overrides)
    used = set()

    chosen = {}  # version -> (cls, origin, methods, rows)
    notes = []
    first_dir = None
    for spec in a.set:
        name, dump, header_dir = spec.split('=', 2)
        first_dir = first_dir or header_dir
        found, skipped = interfaces_of(name, dump, header_dir)
        notes += [f'{name}: skipped {s}' for s in skipped]
        for version, cls, origin, methods in found:
            rows = [method_row(cls, m, overrides, used) for m in methods]
            facts = [(m['call']['stack'], m['call']['ret'], m['call'].get('sret_size', 0)) for m in methods]
            if version in chosen:
                if chosen[version][4] != facts:
                    raise SystemExit(f'{version}: {chosen[version][1]} and {origin} disagree on the call layout')
                continue
            chosen[version] = (cls, origin, methods, rows, facts)
    unused = set(overrides) - used
    if unused:
        raise SystemExit(f'overrides match no method: {sorted(unused)}')

    acc = []
    for cls, fn in accessors(first_dir):
        versions = [v for v, c in chosen.items() if c[0] == cls and c[1].startswith(a.set[0].split('=')[0] + ':')]
        if len(versions) != 1:
            notes.append(f'accessor {fn}: no single {cls} version in the first set')
            continue
        acc.append((fn, versions[0]))

    lines = ['// Generated by x86bridge/bridge/codegen/steam/regen.sh (steamabi.py). Do not edit.',
             '// Sets: ' + ', '.join(s.split('=')[0] + ' = ' + s.split('=', 2)[2] for s in a.set)]
    lines += ['// ' + n for n in notes]
    lines.append('')
    for version in sorted(chosen):
        cls, origin, methods, rows, _ = chosen[version]
        ident = re.sub(r'\W', '_', version)
        lines.append(f'// {version}: {cls} ({origin})')
        lines.append(f'constexpr SteamMethod steam_{ident}[] = {{')
        lines += [f'    {r},' for r in rows]
        lines.append('};')
    lines.append('constexpr SteamInterface steamInterfaces[] = {')
    for version in sorted(chosen):
        cls, origin, methods, _, _ = chosen[version]
        ident = re.sub(r'\W', '_', version)
        lines.append(f'    {{{cstr(version)}, {cstr(cls)}, steam_{ident}, {len(methods)}}},')
    lines.append('};')
    lines.append('// SteamXxx() exports of SDK 2013\'s steam_api.dll and the versions they return.')
    lines.append('constexpr SteamAccessor steamAccessors[] = {')
    for fn, version in sorted(acc):
        lines.append(f'    {{{cstr(fn)}, {cstr(version)}}},')
    lines.append('};')
    with open(a.out, 'w') as f:
        f.write('\n'.join(lines) + '\n')
    print(f'{a.out}: {len(chosen)} interface versions, {len(acc)} accessors')
    for n in notes:
        print('  ' + n)


if __name__ == '__main__':
    sys.exit(main())
