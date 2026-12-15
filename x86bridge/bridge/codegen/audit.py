#!/usr/bin/env python3
"""Inventory the actual generator decisions and flag ABI crossings for review."""

import argparse
import collections
import csv
from fnmatch import fnmatchcase
import json
import re
import subprocess
from pathlib import Path
from types import SimpleNamespace

import generate as gen
from audit_pe import factory_slots


CALL = re.compile(
    r'trace (g2h|h2g) ([\w:]+) from ([^\s]+)|'
    r'unsupported ([\w:]+) \(version ([^,]+), slot (\d+)\):[^\n]*?; called from (\S+)|'
    r'unsupported host call ([\w:]+):|unsupported guest method: ([\w:]+)|'
    r'factory: no adapter for (?:mod )?interface (\w+)'
)
ARRAY_NAME = re.compile(r'weights?|bones?|list|array|indices|vertices|verts|buffer|samples|'
                        r'p[A-Z]\w*s$', re.I)
OUT_NAME = re.compile(r'^out|^(?:p+|[fni])?out|output|result|dest', re.I)
HANDLE_NAME = re.compile(r'^(?:.*::)?\w+__$')


def tsv(path, rows):
    if not rows:
        path.unlink(missing_ok=True)
        return
    with path.open('w', newline='') as output:
        columns = dict.fromkeys(key for row in rows for key in row)
        writer = csv.DictWriter(output, fieldnames=columns, delimiter='\t', lineterminator='\n')
        writer.writeheader()
        writer.writerows(rows)


def reverse(direction):
    return {'g2h': 'h2g', 'h2g': 'g2h'}.get(direction, '')


def nested(t):
    while t:
        yield t
        t = t.get('pointee') or t.get('element')


def records(t):
    return [part['record'] for part in nested(t) if part['kind'] == 'record']


def type_facts(t):
    if not t:
        return ''
    return '/'.join(
        f"{part['kind']}{part.get('size', '')}"
        + (f"@{part['align']}" if part.get('align') else '')
        + (f":{part['count']}" if 'count' in part else '')
        + (':signed' if part.get('signed') else ':unsigned' if 'signed' in part else '')
        + (f":enum={part['enum']}" if 'enum' in part else '')
        for part in nested(t)
    )


def policy(conv):
    p = {
        gen.PodValueConv: 'podvalue', gen.PodPtrConv: 'podptr', gen.PtrPtrConv: 'ptrarray',
        gen.FieldCopyConv: 'field-copy', gen.FnPtrConv: 'fnptr', gen.KeyValuesConv: 'kv',
        gen.TypedVoidConv: 'typed', gen.IfaceByNameConv: 'iface-by-name',
        gen.KeptStringConv: 'kept-string', gen.HolderConv: 'holder', gen.UtlVectorConv: 'utlvector',
    }.get(type(conv), type(conv).__name__.removesuffix('Conv').lower())
    if getattr(conv, 'out', False) or getattr(conv, 'out_only', False):
        p += ':out'
    return p


def count_text(count):
    if count is None:
        return '1 (default)'
    index, value = count
    if index == 'const':
        return value
    if index == 'self':
        return f'self.{value}'
    if index == 'nul':
        return 'up to a null element'
    if index == 'deref':
        return f'*#{value} after the call'
    return f'#{index} {value}'


def copy_back(conv, context, parameter):
    if isinstance(conv, gen.PodPtrConv):
        if context.direction == 'g2h':
            return 'shared'
        return '' if conv.const else 'inout'
    if isinstance(conv, (gen.BufConv, gen.WBufConv)):
        if isinstance(conv, gen.BufConv) and context.direction == 'g2h':
            return 'shared'
        return 'inout'
    if isinstance(conv, (gen.MirrorConv, gen.CustomConv)):
        return 'shared/hooks'
    post = conv.g2h_post if context.direction == 'g2h' else conv.h2g_post
    return 'out' if post(context, parameter) and 'out' in policy(conv) else (
        'inout' if post(context, parameter) else '')


def evidence(log_root):
    counts = collections.Counter()
    methods = collections.Counter()
    if log_root:
        for log in sorted(log_root.rglob('*.log')):
            with log.open(errors='replace') as source:
                for line in source:
                    for match in CALL.finditer(line):
                        direction, traced, caller, stub, version, slot, stub_caller, host, hand, factory = match.groups()
                        if traced:
                            key = ('trace', direction, traced, '', '', caller)
                        elif stub:
                            key = ('stub', 'g2h', stub, version, slot, stub_caller)
                        elif host:
                            key = ('stub', 'h2g', host, '', '', '')
                        elif hand:
                            key = ('manual-stub', 'g2h', hand, '', '', '')
                        else:
                            key = ('factory-missing', '', factory, '', '', '')
                        counts[(str(log.relative_to(log_root)), *key)] += 1
                        methods[key[1], key[2], key[4]] += 1
    rows = [dict(zip(('log', 'kind', 'call', 'method', 'version', 'slot', 'caller', 'lines'),
                     (*key, n))) for key, n in counts.items()]
    return methods, rows


def image_evidence(binaries, readobj, roots):
    rows = []
    for binary in binaries:
        output = subprocess.check_output([readobj, '--coff-imports', '--coff-exports', binary], text=True)
        image = binary.read_bytes()
        dll = ''
        for line in output.splitlines():
            line = line.strip()
            if line in ('Import {', 'DelayImport {', 'DelayImportTable {', 'Export {'):
                kind = line.split()[0].lower()
                dll = ''
            if line.startswith('Name: '):
                dll = line[6:]
                if kind == 'export':
                    rows.append(dict(binary=binary.name, kind=kind, dll='', value=dll))
            if line.startswith('Symbol: '):
                rows.append(dict(binary=binary.name, kind=kind, dll=dll, value=line[8:]))
        for iface, (_, versions) in roots.items():
            for version in versions:
                if version.encode() + b'\0' in image:
                    rows.append(dict(binary=binary.name, kind='version-string', dll=iface, value=version))
    return rows


class Audit:
    def __init__(self, args, seen, binary_rows):
        self.generator = gen.Generator(SimpleNamespace(**vars(args), namespace='xbgen'))
        g = self.generator
        g.compute_dirs()
        g.fn_registry = collections.OrderedDict()
        g.rec_registry = collections.OrderedDict()
        g.record_notes = {}
        g.cls = gen.Classifier(g.ann, g.layouts, g.bridged, g.guest, g.host, g.fnptr_info, g.record_info)
        # Use the emitter for statuses as well as classification. It can reject a classified
        # value later, for example when its conversion cannot emit a return.
        for name in sorted(g.bridged):
            g.emit_iface(name)
        self.coverage = {(i, d, m): (s, r) for i, d, m, s, r in g.coverage}
        self.seen = seen
        self.versions = collections.defaultdict(set)
        for row in binary_rows:
            if row['kind'] == 'version-string':
                self.versions[row['dll']].add(row['binary'])
        self.methods = []
        self.values = []
        self.risks = []
        self.layouts = []
        self.fields = []
        self.converter_fields = []
        self.field_crossings = []
        self.inline = []
        reviews = Path(__file__).with_name('audit-reviewed.tsv')
        with reviews.open(newline='') as source:
            self.reviews = list(csv.DictReader(source, delimiter='\t'))
        self.extra = {}
        for side in ('guest', 'host'):
            path = getattr(args, f'{side}_extra')
            self.extra[side] = json.loads(path.read_text()) if path else {}

    def add_risks(self, row, rules):
        method = (row['guest_method'] or row['host_method']).split('(', 1)[0]
        for rule in sorted(set(rules)):
            review = next((r for r in self.reviews if r['rule'] == rule and
                           fnmatchcase(row['interface'], r['interface']) and fnmatchcase(method, r['method']) and
                           fnmatchcase(row['call'], r['call']) and fnmatchcase(row.get('role', ''), r['role'])), {})
            if rule == 'alignment-differs' and row.get('policy') in ('iface', 'handle'):
                review = {'status': 'safe-because', 'evidence':
                          'The adapter sends a proxy or handle, so the native object retains its own alignment.'}
            # Evidence raises priority only if the receiver/path is actually observed.
            # Version strings identify a factory, not an individual vtable call.
            likelihood = 3 if row['log_lines'] else 2 if row['dll_version_string'] else 1
            impact = 1 if rule in ('floating-return', 'hidden-sret', 'wide-stack-value',
                                   'scalar-width-or-sign', 'variadic', 'union-or-bitfield',
                                   'alignment-differs') else 3
            self.risks.append({**row, 'rule': rule, 'likelihood': likelihood, 'impact': impact,
                               'priority': likelihood * impact, 'adapter_status': row['status'],
                               'status': review.get('status', 'needs-runtime-check'),
                               'review_evidence': review.get('evidence', '')})

    def methods_for(self, name):
        g = self.generator
        guest = g.guest['interfaces'].get(name, {})
        host = g.host['interfaces'].get(name, {})
        matches = gen.match_methods(guest, host) if guest and host else {}
        gmethods = {m['key']: m for m in guest.get('methods', [])}
        matched_host = set()
        if not guest and not host:
            for direction in sorted(g.roots[name][0]):
                self.method(name, direction, {'key': '*', 'name': '*', 'params': []}, None,
                            '', '', 'missing-interface', 'class missing from both header views', 'missing')
            return
        slots = collections.defaultdict(list)
        for table in guest.get('vftables', []):
            for slot, key in enumerate(table['slots']):
                slots[key].append((table['offset'], slot))
        for direction in sorted(g.dirs.get(name) or g.roots.get(name, ({'unbridged'}, []))[0]):
            call = 'g2h' if direction == 'mirror' else direction
            for key, gm in gmethods.items():
                hm, quality = matches.get(key, (None, 'missing'))
                if hm:
                    matched_host.add(hm['key'])
                status, reason = self.coverage.get((name, direction, key if call != 'h2g' else
                                                     hm['key'] if hm else key), ('', ''))
                if not status:
                    if not guest or not host:
                        status = 'missing-interface'
                    elif gm['dtor']:
                        status = 'dtor'
                    elif call == 'h2g' and hm is None:
                        status = 'missing-host'
                    else:
                        status, reason = self.coverage.get((name, direction, '*'),
                                                          ('no-adapter', 'no emitted method'))
                locations = slots[key]
                if call == 'h2g' and 'slot' in gm:
                    locations = [(gm['this_offset'], gm['slot'])]
                for offset, slot in locations or [('', '')]:
                    self.method(name, call, gm, hm, offset, slot, status, reason, quality)
            if call == 'g2h':
                for key, locations in slots.items():
                    if key not in gmethods:
                        for offset, slot in locations:
                            self.method(name, call, {'key': key or '?', 'name': key or '?', 'params': []},
                                        None, offset, slot, 'no-adapter', 'slot without a method', 'missing')
            for hm in host.get('methods', []):
                if hm['key'] not in matched_host and (call == 'h2g' or not guest):
                    status, reason = self.coverage.get((name, direction, hm['key']),
                                                       ('host-only', 'host implementation'))
                    self.method(name, call, None, hm, '', '', status, reason, 'missing')

    def method(self, interface, direction, gm, hm, offset, slot, status, reason, match):
        g = self.generator
        m = gm or hm
        label = f"{interface}::{m['name']}"
        traces = self.seen[direction, label, '']
        if slot != '':
            traces += self.seen[direction, label, str(slot)]
        row = dict(interface=interface, call=direction, vfptr=offset, slot=slot,
                   guest_method=gm['key'] if gm else '', host_method=hm['key'] if hm else '',
                   guest_cc=gm.get('cc', '') if gm else '', host_cc=hm.get('cc', '') if hm else '',
                   guest_source=self.location(g.guest, gm), host_source=self.location(g.host, hm),
                   match=match, status=status, reason=reason, log_lines=traces,
                   dll_version_string=','.join(sorted(self.versions[interface])))
        self.methods.append(row)
        rules = []
        if status in ('unsupported', 'no-adapter', 'missing-interface', 'missing-host') or (
                status == 'host-only' and reason not in ('host implementation', 'annotated bool fallback')):
            rules.append('coverage-gap')
        if match == 'loose':
            rules.append('loose-match')
        if gm and hm and gm.get('variadic') != hm.get('variadic'):
            rules.append('variadic-mismatch')
        if m.get('variadic'):
            rules.append('variadic')
        expected = 'cdecl' if m.get('variadic') else 'thiscall'
        if gm and gm.get('cc') and gm['cc'] != expected:
            rules.append('guest-call-convention')
        self.add_risks(row, rules)
        convs, ret, custom = [], None, ''
        if gm and hm and status.split('+')[0] in ('auto', 'annotated', 'heuristic'):
            convs, ret, _, _, annotations = g.classify_method(interface, gm, hm, direction, g.cls)
            custom = annotations.get('custom', {}).get('name', '')
        self.signature(row, gm or {}, hm or {}, convs, ret, custom)

    @staticmethod
    def location(dump, method):
        if not method:
            return ''
        if 'file' in method:
            return f'{method["file"]}:{method["line"]}'
        source = dump.get('interfaces', {}).get(method.get('class'), {}).get('file')
        return f'{source}:{method["line"]}' if source else ''

    def signature(self, row, gm, hm, convs, ret, custom=''):
        gp, hp = gm.get('params', []), hm.get('params', [])
        parent = row
        for i in range(max(len(gp), len(hp))):
            left = gp[i] if i < len(gp) else {}
            right = hp[i] if i < len(hp) else {}
            ctx = gen.MethodCtx(row['guest_method'], row['call'], hp, i, 'a')
            # Keep neighbouring and parallel-array count candidates visible without treating
            # an index or enum as an extent.
            nearby = [p['name'] for p in hp[max(0, i - 3):i + 4] if p is not right and
                      p['type']['kind'] == 'int' and not p['type'].get('enum') and
                      (gen.COUNT_NAME.search(p['name']) and not gen.NOT_COUNT_NAME.search(p['name'])
                       or gen.BYTE_COUNT_NAME.search(p['name']))]
            self.value(parent, f'#{i}', left, right, convs[i] if i < len(convs) else None,
                       ctx, custom, nearby)
        if gm.get('ret') or hm.get('ret'):
            ctx = gen.MethodCtx(row['guest_method'], row['call'], hp, None, 'a')
            self.value(parent, 'ret', {'type': gm.get('ret')}, {'type': hm.get('ret')},
                       ret, ctx, custom, [])

    def value(self, parent, role, gp, hp, conv, ctx, custom, nearby):
        gt, ht = gp.get('type') or {}, hp.get('type') or {}
        name = hp.get('name') or gp.get('name', '')
        flow = reverse(ctx.direction) if role == 'ret' else ctx.direction
        p = f'custom:{custom}' if custom else policy(conv) if conv else parent['status']
        back = '' if role == 'ret' or custom or conv is None else copy_back(conv, ctx, 'a')
        extent = count_text(conv.count) if hasattr(conv, 'count') and not custom else ''
        if p == 'buf' and conv.count is None:
            extent = 'direct (unknown bytes)'
        if getattr(conv, 'count_sub', 0):
            extent += f' - {conv.count_sub}'
        if p == 'holder':
            extent = f'native stand-in {conv.name}'
        if p == 'utlvector':
            extent = 'native vector contents'
        record_g, record_h = records(gt) if gt else [], records(ht) if ht else []
        row = {**parent, 'role': role, 'parameter': name, 'value_flow': flow,
               'guest_type': gt.get('spelling', ''), 'host_type': ht.get('spelling', ''),
               'guest_facts': type_facts(gt), 'host_facts': type_facts(ht),
               'guest_records': ', '.join(record_g), 'host_records': ', '.join(record_h),
               'policy': p, 'generator_policy': policy(conv) if conv else '',
               'callback': f'fnptr:{conv.fid}' if isinstance(conv, gen.FnPtrConv) else '',
               'extent': extent, 'copy_back': back, 'count_candidates': ', '.join(nearby)}
        self.values.append(row)
        rules = []
        if p == 'skip':
            rules.append('parameter-dropped')
        if p == 'opaque' and not any(HANDLE_NAME.fullmatch(n) for n in record_g):
            rules.append('opaque-record' if record_g or record_h else 'opaque-void')
        if p == 'podptr' and record_g and record_h and not self.generator.layouts.identical(
                record_g[-1], record_h[-1]):
            rules.append('podptr-layout')
        if p in ('mirror', 'shared-window'):
            rules.append('inline-layout')
        if p == 'ptrarray' and role != 'ret' and conv.elem[0] == 'pod':
            rules.append('pointer-array-pointee')
        if p in ('podptr', 'field-copy', 'field-copy:out', 'ptrarray', 'ptrarray:out',
                 'intlike', 'buf') and not getattr(conv, 'count', None):
            temporary = p != 'podptr' or ctx.direction == 'h2g' or role == 'ret'
            if temporary and (nearby or ARRAY_NAME.search(name) or role == 'ret' and
                              (gt.get('kind') == 'ptr' or p == 'intlike')):
                rules.append('extent-candidate')
        if (not custom and role != 'ret' and OUT_NAME.search(name) and gt.get('kind') in ('ptr', 'ref')
                and not back and p not in ('iface', 'fnptr', 'factory')):
            rules.append('copy-back-candidate')
        if gt and ht:
            for a, b in zip(nested(gt), nested(ht)):
                if a['kind'] in ('int', 'bool') and b['kind'] in ('int', 'bool'):
                    if a.get('size') != b.get('size') or a.get('signed') != b.get('signed'):
                        rules.append('scalar-width-or-sign')
                if role != 'ret' and (a['kind'] in ('double', 'ldouble') or
                                      a['kind'] == 'int' and a.get('size') == 8):
                    rules.append('wide-stack-value')
                if a.get('align') and b.get('align') and a['kind'] not in ('ptr', 'fnptr') and (
                        a['align'] != b['align']):
                    rules.append('alignment-differs')
        if role == 'ret' and gt.get('kind') in ('float', 'double', 'ldouble', 'record'):
            rules.append('hidden-sret' if gt['kind'] == 'record' else 'floating-return')
        if isinstance(conv, gen.FieldCopyConv) and not custom or p == 'podvalue' or p == 'podptr':
            self.fields_at_crossing(row, record_g, record_h, conv)
        self.add_risks(row, rules)

    def fields_at_crossing(self, row, guest, host, conv):
        if not guest or not host:
            return
        g = self.generator
        gr, hr = g.layouts.g.get(guest[-1]), g.layouts.h.get(host[-1])
        if not gr or not hr:
            return
        if isinstance(conv, gen.FieldCopyConv):
            _, info = g.record_info(conv.rec)
            items = info['items']
        else:
            items = [('bytes', 0, 0, gr['size'])]
        for kind, go, ho, *detail in items:
            item = {**row, 'record': guest[-1], 'guest_offset_bytes': go,
                    'host_offset_bytes': ho, 'field_policy': kind, 'detail': repr(detail)}
            if kind == 'ptr' and detail[0][0] == 'fn':
                item['callback'] = f'fnptr:{detail[0][1]}'
            self.field_crossings.append(item)
            if kind == 'ptr' and detail[0][0] in ('pod', 'opaque', 'string'):
                self.add_risks(item, ['shallow-pointee'])
        if gr.get('union') or hr.get('union') or any('bit_width' in f for f in (*gr['fields'], *hr['fields'])):
            self.add_risks(row, ['union-or-bitfield'])

    def callback_signatures(self):
        for _, (fid, info) in list(self.generator.fn_registry.items()):
            for direction in ('g2h', 'h2g'):
                gfn, hfn = info['g'] or {}, info['h'] or {}
                result = info[direction]
                status, reason = ('unsupported', result) if isinstance(result, str) else ('auto', '')
                row = dict(interface=f'fnptr:{fid}', call=direction, vfptr='', slot='',
                           guest_method=info['spell'], host_method=info['spell'],
                           guest_cc=gfn.get('cc', ''), host_cc=hfn.get('cc', ''),
                           guest_source='', host_source='', match='callback', status=status,
                           reason=reason, log_lines=0, dll_version_string='')
                self.methods.append(row)
                rules = ['coverage-gap'] if reason else []
                if gfn.get('variadic') or hfn.get('variadic'):
                    rules.append('variadic')
                if gfn.get('cc') not in ('cdecl', 'stdcall'):
                    rules.append('guest-call-convention')
                self.add_risks(row, rules)
                def method(fn):
                    return {**fn, 'params': [{'name': f'a{i}', 'type': t}
                                             for i, t in enumerate(fn.get('params', []))]}
                convs, ret = result if not reason else ([], None)
                self.signature(row, method(gfn), method(hfn), convs, ret)

    def manual_callbacks(self):
        side_fields = []
        for dump in self.extra.values():
            types = dump.get('records', {}).get('X86BAuditCallbacks', {}).get('fields', [])
            side_fields.append({f['name']: f['type']['fn'] for f in types})
        if not all(side_fields):
            return
        guest, host = side_fields
        for name, gfn in guest.items():
            hfn = host[name]
            directions = ('g2h', 'h2g') if name == 'CreateInterface' else ('h2g',)
            for direction in directions:
                row = dict(interface='manual callback', call=direction, vfptr='', slot='',
                           guest_method=name, host_method=name, guest_cc=gfn['cc'],
                           host_cc=hfn['cc'], guest_source='', host_source='',
                           match='callback', status='custom', reason='', log_lines=0,
                           dll_version_string='')
                self.methods.append(row)
                def signature(fn):
                    return {**fn, 'params': [{'name': f'a{i}', 'type': t}
                                             for i, t in enumerate(fn['params'])]}
                self.signature(row, signature(gfn), signature(hfn), [], None, name)

    def inline_crossings(self, path):
        with path.open(newline='') as source:
            self.inline = list(csv.DictReader(source, delimiter='\t'))
        # A mirror annotation always gets an inventory entry, even if its backing
        # implementation has yet to be reviewed.
        listed = {row['record'] for row in self.inline}
        for record in sorted(self.generator.ann.mirror - listed):
            self.inline.append(dict(record=record, value_flow='h2g/g2h', storage='mirror',
                                    status='needs-runtime-check', evidence='missing inline review'))

    def record_layouts(self):
        g = self.generator
        left = {**self.extra['guest'].get('records', {}), **g.layouts.g}
        right = {**self.extra['host'].get('records', {}), **g.layouts.h}
        names = set(left) | set(right) | g.ann.mirror
        names.update(self.extra['guest'].get('missing', []))
        names.update(self.extra['host'].get('missing', []))
        layouts = gen.Layouts({'records': left}, {'records': right})
        for record in sorted(names):
            gr, hr = left.get(record, {}), right.get(record, {})
            relation = 'identical' if layouts.identical(record) and gr['align'] == hr['align'] else (
                'different' if gr and hr else 'layout missing')
            mirror = record in g.ann.mirror
            self.layouts.append(dict(record=record, relation=relation, mirror=mirror,
                                     guest_size=gr.get('size', ''), host_size=hr.get('size', ''),
                                     guest_align=gr.get('align', ''), host_align=hr.get('align', ''),
                                     guest_union=gr.get('union', ''), host_union=hr.get('union', ''),
                                     guest_dynamic=gr.get('dynamic', ''), host_dynamic=hr.get('dynamic', ''),
                                     guest_source=self.location(self.extra['guest'], gr),
                                     host_source=self.location(self.extra['host'], hr)))
            for kind in ('bases', 'fields'):
                guest_fields = {f['name'] or f'<anonymous #{i}>': f for i, f in enumerate(gr.get(kind, []))}
                host_fields = {f['name'] or f'<anonymous #{i}>': f for i, f in enumerate(hr.get(kind, []))}
                for name in dict.fromkeys((*guest_fields, *host_fields)):
                    gf, hf = guest_fields.get(name, {}), host_fields.get(name, {})
                    gt, ht = gf.get('type', {}), hf.get('type', {})
                    row = dict(record=record, kind=kind, field=name,
                               guest_offset_bits=gf.get('offset_bits', gf.get('offset', 0) * 8 if gf else ''),
                               host_offset_bits=hf.get('offset_bits', hf.get('offset', 0) * 8 if hf else ''),
                               guest_bit_width=gf.get('bit_width', ''), host_bit_width=hf.get('bit_width', ''),
                               guest_type=gt.get('spelling', gf.get('name', '')),
                               host_type=ht.get('spelling', hf.get('name', '')),
                               guest_facts=type_facts(gt), host_facts=type_facts(ht),
                               guest_records=', '.join(records(gt)) if gt else '',
                               host_records=', '.join(records(ht)) if ht else '',
                               annotation=g.ann.fields.get((record, name), ('', {}))[0])
                    self.fields.append(row)
        for record, (_, info) in sorted(g.rec_registry.items()):
            if isinstance(info, str):
                continue
            for kind, go, ho, *args in info['items']:
                self.converter_fields.append(dict(record=record, guest_offset_bytes=go,
                                                  host_offset_bytes=ho, policy=kind,
                                                  detail=repr(args), risk=(
                                                      'shallow-pointee' if kind == 'ptr' and
                                                      args[0][0] in ('pod', 'opaque', 'string') else '')))


def main():
    here = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--guest', required=True, type=Path)
    parser.add_argument('--host', required=True, type=Path)
    parser.add_argument('--guest-extra', type=Path)
    parser.add_argument('--host-extra', type=Path)
    parser.add_argument('--interfaces', default=here / 'interfaces.tsv', type=Path)
    parser.add_argument('--annotations', default=here / 'annotations.txt', type=Path)
    parser.add_argument('--out', required=True, type=Path)
    parser.add_argument('--logs', type=Path)
    parser.add_argument('--dll', action='append', type=Path, default=[])
    parser.add_argument('--readobj', default='llvm-readobj')
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    seen, log_rows = evidence(args.logs)
    roots = gen.Generator.read_roots(None, args.interfaces)
    binaries = image_evidence(args.dll, args.readobj, roots)
    audit = Audit(args, seen, binaries)
    vftables = [row for path in args.dll for row in factory_slots(path, audit.generator.guest['interfaces'])]
    for iface in sorted(set(audit.generator.bridged) | set(roots) | set(audit.generator.only_one_side)):
        audit.methods_for(iface)
    audit.callback_signatures()
    audit.manual_callbacks()
    audit.inline_crossings(here / 'audit-inline.tsv')
    audit.record_layouts()
    audit.risks.sort(key=lambda row: -row['priority'])
    for name, rows in [('methods', audit.methods), ('crossings', audit.values), ('risks', audit.risks),
                       ('layouts', audit.layouts), ('fields', audit.fields),
                       ('field-converters', audit.converter_fields),
                       ('field-crossings', audit.field_crossings), ('inline', audit.inline), ('logs', log_rows),
                       ('dll-evidence', binaries), ('dll-vftables', vftables)]:
        tsv(args.out / f'{name}.tsv', rows)
    print(f'{len(audit.methods)} call entries, {len(audit.values)} values, '
          f'{len(audit.layouts)} record types, {len(audit.fields)} fields and bases')
    print(f'{len(audit.field_crossings)} field-copy operations, {len(audit.risks)} rule hits')
    for rule, count in sorted(collections.Counter(row['rule'] for row in audit.risks).items()):
        print(f'{count:5} {rule}')


if __name__ == '__main__':
    main()
