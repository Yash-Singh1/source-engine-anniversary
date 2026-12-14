"""Read primary MSVC i386 vftables of known RTBR export objects."""

import struct


# Concrete classes behind the Mapbase factory exports. An RTTI name anchors the
# table, while the abidump supplies the expected interface slot labels.
FACTORIES = {
    'CHLClient': 'IBaseClientDLL',
    'CClientEntityList': 'IClientEntityList',
    'CGameClientExports': 'IGameClientExports',
    'CPrediction': 'IPrediction',
    'CServerGameDLL': 'IServerGameDLL',
    'CServerGameEnts': 'IServerGameEnts',
    'CServerGameClients': 'IServerGameClients',
    'CPlayerInfoManager': 'IPlayerInfoManager',
}


class Image:
    def __init__(self, path):
        self.data = path.read_bytes()
        pe = self.u32(0x3c)
        optional = pe + 24
        if self.data[pe:pe + 4] != b'PE\0\0' or self.u16(optional) != 0x10b:
            raise ValueError(f'{path}: expected a PE32 image')
        self.base = self.u32(optional + 28)
        start = optional + self.u16(pe + 20)
        self.sections = []
        for offset in range(start, start + 40 * self.u16(pe + 6), 40):
            _, rva, size, raw = struct.unpack_from('<IIII', self.data, offset + 8)
            executable = bool(self.u32(offset + 36) & 0x20000000)
            self.sections.append((self.base + rva, raw, size, executable))

    def u16(self, offset):
        return struct.unpack_from('<H', self.data, offset)[0]

    def u32(self, offset):
        return struct.unpack_from('<I', self.data, offset)[0]

    def address(self, offset):
        return next((va + offset - raw for va, raw, size, _ in self.sections
                     if raw <= offset < raw + size), None)

    def code_offset(self, address):
        return next((raw + address - va for va, raw, size, executable in self.sections
                     if executable and va <= address < va + size), None)

    def references(self, address):
        pattern = struct.pack('<I', address)
        start = 0
        while (offset := self.data.find(pattern, start)) != -1:
            if offset % 4 == 0:
                yield offset
            start = offset + 1

    def vftables(self, class_name):
        tag = b'.?AV' + class_name.encode() + b'@@\0'
        offset = self.data.find(tag)
        if offset < 8 or (type_addr := self.address(offset - 8)) is None:
            return
        for ref in self.references(type_addr):
            # MSVC i386 CompleteObjectLocator: signature, base offset,
            # construction offset, type descriptor, class descriptor.
            loc = ref - 12
            if loc < 0 or self.data[loc:ref] != bytes(12):
                continue
            locator = self.address(loc)
            if locator is None:
                continue
            for p in self.references(locator):
                if self.address(p + 4) is not None:
                    yield p + 4


def factory_slots(path, interfaces):
    image = Image(path)
    for concrete, iface in FACTORIES.items():
        methods = interfaces.get(iface, {})
        tables = [t['slots'] for t in methods.get('vftables', []) if t['offset'] == 0]
        if not tables:
            continue
        for vfptr in image.vftables(concrete):
            for slot, method in enumerate(tables[0]):
                address = image.u32(vfptr + 4 * slot)
                offset = image.code_offset(address)
                if offset is None:
                    break
                code = image.data[offset:offset + 12]
                ret = code[0] in (0xc2, 0xc3)
                yield dict(binary=path.name, class_name=concrete, interface=iface, method=method,
                           vfptr_rva=f'0x{image.address(vfptr) - image.base:x}', slot=slot,
                           target_rva=f'0x{address - image.base:x}', prefix=code.hex(' '),
                           immediate_return=ret)
