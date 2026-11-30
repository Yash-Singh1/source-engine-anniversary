#include "internal.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>

namespace pe {
namespace {
struct Directory { uint32_t rva, size; };
struct Section {
    char name[8];
    uint32_t virtualSize, rva, rawSize, rawOffset;
    uint32_t relocations, lines;
    uint16_t relocationCount, lineCount;
    uint32_t flags;
};
static_assert(sizeof(Section) == 40);

struct Image {
    const Module &module;

    template<class T> const T *view(uint32_t rva, size_t count = 1) const {
        if (rva > module.size || count > (module.size - rva) / sizeof(T))
            return nullptr;
        return guest<T>(module.base + rva);
    }

    template<class T> bool read(uint32_t rva, T &value) const {
        const void *data = view<uint8_t>(rva, sizeof(T));
        if (!data) return false;
        memcpy(&value, data, sizeof(T));
        return true;
    }

    template<class T> bool write(uint32_t rva, T value) const {
        const void *data = view<uint8_t>(rva, sizeof(T));
        if (!data) return false;
        memcpy(const_cast<void *>(data), &value, sizeof(T));
        return true;
    }

    const char *string(uint32_t rva, uint32_t end = 0) const {
        const char *data = view<char>(rva);
        if (!end) end = static_cast<uint32_t>(module.size);
        return data && rva < end && end <= module.size && memchr(data, 0, end - rva)
            ? data : nullptr;
    }
};

template<class T> bool readFile(const std::vector<uint8_t> &file, size_t offset, T &value) {
    if (offset > file.size() || sizeof(T) > file.size() - offset) return false;
    memcpy(&value, file.data() + offset, sizeof(T));
    return true;
}

struct Header {
    uint32_t preferred = 0, entry = 0, imageSize = 0, headerSize = 0;
    std::array<Directory, 16> dirs{};
    std::vector<Section> sections;
};

bool readHeader(const std::vector<uint8_t> &file, bool executable, Header &header) {
    uint16_t mz, machine, magic, sectionCount, optionalSize, flags;
    uint32_t nt, signature, dirCount, alignment;
    if (!readFile(file, 0, mz) || mz != 0x5a4d ||
        !readFile(file, 0x3c, nt) || nt > file.size() || file.size() - nt < 24 ||
        !readFile(file, nt, signature) || signature != 0x4550 ||
        !readFile(file, nt + 4, machine) || machine != 0x14c ||
        !readFile(file, nt + 6, sectionCount) || !sectionCount || sectionCount > 96 ||
        !readFile(file, nt + 20, optionalSize) || optionalSize < 96 ||
        !readFile(file, nt + 22, flags) || !(flags & 0x2000) != executable)
        return false;
    const size_t opt = size_t(nt) + 24;
    if (!readFile(file, opt, magic) || magic != 0x10b ||
        !readFile(file, opt + 16, header.entry) ||
        !readFile(file, opt + 28, header.preferred) ||
        !readFile(file, opt + 32, alignment) || alignment < 4096 ||
        !readFile(file, opt + 56, header.imageSize) || !header.imageSize ||
        !readFile(file, opt + 60, header.headerSize) ||
        !readFile(file, opt + 92, dirCount) || header.headerSize > header.imageSize ||
        header.headerSize > file.size() || header.entry >= header.imageSize ||
        opt + optionalSize + sectionCount * sizeof(Section) > header.headerSize ||
        dirCount > (unsigned(optionalSize) - 96) / 8)
        return false;

    for (unsigned i = 0; i < std::min<unsigned>(dirCount, header.dirs.size()); ++i) {
        auto &dir = header.dirs[i];
        if (!readFile(file, opt + 96 + i * 8, dir)) return false;
        if (i != 4 && (dir.rva > header.imageSize || dir.size > header.imageSize - dir.rva))
            return false;
    }
    for (unsigned i = 0; i < sectionCount; ++i) {
        Section section;
        if (!readFile(file, opt + optionalSize + i * sizeof(Section), section) ||
            section.rva < header.headerSize || section.rva > header.imageSize ||
            std::max(section.rawSize, section.virtualSize) > header.imageSize - section.rva ||
            section.rawOffset > file.size() || section.rawSize > file.size() - section.rawOffset)
            return false;
        for (auto &previous : header.sections) {
            if (section.rva < previous.rva + std::max(previous.rawSize, previous.virtualSize) &&
                previous.rva < section.rva + std::max(section.rawSize, section.virtualSize))
                return false;
        }
        header.sections.push_back(section);
    }
    return true;
}

bool relocate(const Image &image, Directory dir, uint32_t delta) {
    if (!delta) return true;
    if (!dir.rva || !dir.size) return false;
    const uint32_t end = dir.rva + dir.size;
    while (dir.rva < end) {
        uint32_t page, bytes;
        if (end - dir.rva < 8 || !image.read(dir.rva, page) ||
            !image.read(dir.rva + 4, bytes) || bytes < 8 ||
            bytes > end - dir.rva || bytes % 2)
            return false;
        const uint32_t blockEnd = dir.rva + bytes;
        for (uint32_t offset = dir.rva + 8; offset < blockEnd; offset += 2) {
            uint16_t item, word;
            uint32_t dword;
            if (!image.read(offset, item)) return false;
            const uint32_t target = page + (item & 0xfff);
            if (target < page) return false;
            switch (item >> 12) {
            case 0: break;
            case 1:
            case 2:
                if (!image.read(target, word) ||
                    !image.write<uint16_t>(target, word + ((item >> 12 == 1) ? delta >> 16 : delta)))
                    return false;
                break;
            case 3:
                if (!image.read(target, dword) || !image.write(target, dword + delta)) return false;
                break;
            case 4: {
                uint16_t adjustment;
                offset += 2;
                if (offset >= blockEnd || !image.read(offset, adjustment) || !image.read(target, word))
                    return false;
                const uint32_t full = (uint32_t(word) << 16) + int16_t(adjustment) + delta + 0x8000;
                if (!image.write<uint16_t>(target, full >> 16)) return false;
                break;
            }
            default: return false;
            }
        }
        dir.rva = blockEnd;
    }
    return true;
}

bool readExports(Module &module, const Image &image, Directory dir) {
    if (!dir.rva) return true;
    uint32_t table[10];
    if (dir.size < sizeof(table) || !image.read(dir.rva, table)) return false;
    const uint32_t ordinalBase = table[4], count = table[5], names = table[6];
    const auto *functions = image.view<uint32_t>(table[7], count);
    const auto *nameRvas = image.view<uint32_t>(table[8], names);
    const auto *ordinals = image.view<uint16_t>(table[9], names);
    if (!functions || !nameRvas || !ordinals || count > 65536 ||
        uint64_t(ordinalBase) + count > 65537)
        return false;
    std::vector<Symbol> byOrdinal(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (!functions[i]) continue;
        auto &symbol = byOrdinal[i];
        symbol.ordinal = ordinalBase + i;
        if (functions[i] >= dir.rva && functions[i] < dir.rva + dir.size) {
            const char *forwarder = image.string(functions[i], dir.rva + dir.size);
            if (!forwarder) return false;
            symbol.forwarder = forwarder;
        } else {
            if (!image.view<char>(functions[i])) return false;
            symbol.address = module.base + functions[i];
        }
    }
    for (uint32_t i = 0; i < names; ++i) {
        const char *name = image.string(nameRvas[i]);
        if (!name || ordinals[i] >= count || !functions[ordinals[i]]) return false;
        auto symbol = byOrdinal[ordinals[i]];
        symbol.name = name;
        module.exports.push_back(std::move(symbol));
    }
    for (auto &symbol : byOrdinal)
        if (symbol.address || !symbol.forwarder.empty()) module.exports.push_back(std::move(symbol));
    return true;
}

bool readImports(Module &module, const Image &image, Directory dir, bool delayed) {
    if (!dir.rva) return true;
    const unsigned descriptorSize = delayed ? 32 : 20;
    const uint32_t end = dir.rva + dir.size;
    for (uint32_t rva = dir.rva; rva < end && end - rva >= descriptorSize; rva += descriptorSize) {
        uint32_t fields[8]{};
        memcpy(fields, image.view<char>(rva, descriptorSize), descriptorSize);
        if (std::all_of(std::begin(fields), std::end(fields), [](uint32_t v) { return !v; }))
            return true;
        const bool va = delayed && !(fields[0] & 1);
        const auto rvaOf = [&](uint32_t value) { return value && va ? value - module.base : value; };
        const uint32_t nameRva = rvaOf(fields[delayed ? 1 : 3]);
        const char *dll = nameRva ? image.string(nameRva) : nullptr;
        uint32_t iat = rvaOf(fields[delayed ? 3 : 4]);
        uint32_t lookup = rvaOf(fields[delayed ? 4 : 0]);
        if (!lookup) lookup = iat;
        const auto handle = delayed ? rvaOf(fields[2]) : 0;
        if (!dll || !*dll || !iat || (handle && !image.view<uint32_t>(handle))) return false;
        for (;; iat += 4, lookup += 4) {
            uint32_t thunk;
            if (!image.read(lookup, thunk) || !image.view<uint32_t>(iat)) return false;
            if (!thunk) break;
            Import import;
            import.dll = dll;
            import.delayed = delayed;
            import.delayModule = handle ? module.base + handle : 0;
            import.symbol.address = module.base + iat;
            if (thunk & 0x80000000) {
                import.symbol.ordinal = thunk & 0xffff;
            } else {
                const uint32_t hintRva = rvaOf(thunk);
                if (!image.view<uint16_t>(hintRva)) return false;
                const char *name = image.string(hintRva + 2);
                if (!name || !*name) return false;
                import.symbol.name = name;
            }
            module.imports.push_back(std::move(import));
        }
    }
    return false;
}

bool readTls(Module &module, const Image &image, Directory dir) {
    if (!dir.rva) return true;
    uint32_t tls[6];
    if (dir.size < sizeof(tls) || !image.read(dir.rva, tls) ||
        tls[1] < tls[0] || uint64_t(tls[1] - tls[0]) + tls[4] > module.size ||
        (tls[1] != tls[0] && !image.view<char>(tls[0] - module.base, tls[1] - tls[0])) ||
        !image.view<uint32_t>(tls[2] - module.base))
        return false;
    uint32_t index = 0;
    for (const auto &other : modules) {
        if (other->tlsIndex != Invalid) index = std::max(index, other->tlsIndex + 1);
    }
    if (index == SlotCount || !image.write(tls[2] - module.base, index)) return false;
    module.tlsIndex = index;
    module.tlsTemplate = tls[0];
    module.tlsBytes = tls[1] - tls[0];
    module.tlsZero = tls[4];
    if (tls[3]) {
        uint32_t callback;
        uint32_t offset = tls[3] - module.base;
        do {
            if (!image.read(offset, callback)) return false;
            if (callback) {
                if (!image.view<char>(callback - module.base)) return false;
                module.callbacks.push_back(callback);
            }
            offset += 4;
        } while (callback);
    }
    return true;
}
} // namespace

bool loadImage(Module &module) {
    std::ifstream stream(module.path, std::ios::binary | std::ios::ate);
    const auto size = stream.tellg();
    if (size <= 0 || size > 512 * 1024 * 1024) {
        error("cannot read " + module.path.string());
        return false;
    }
    std::vector<uint8_t> file(static_cast<size_t>(size));
    stream.seekg(0);
    Header header;
    if (!stream.read(reinterpret_cast<char *>(file.data()), size) || !readHeader(file, module.executable, header)) {
        error("invalid i386 image: " + module.path.string());
        return false;
    }
    module.size = header.imageSize;
    constexpr int rw = X86B_PROT_R | X86B_PROT_W;
    if (header.preferred >= 65536 && header.preferred % 65536 == 0)
        module.base = x86b_map(header.preferred, module.size, rw);
    if (!module.base && header.dirs[5].size)
        module.base = mapAligned(module.size, rw);
    if (!module.base) {
        error("cannot map " + module.name);
        return false;
    }
    const Image image{module};
    if (header.entry) module.entry = module.base + header.entry;
    memcpy(guest<void>(module.base), file.data(), header.headerSize);
    for (const auto &section : header.sections) {
        if (section.rawSize)
            memcpy(guest<void>(module.base + section.rva), file.data() + section.rawOffset, section.rawSize);
    }
    if (!relocate(image, header.dirs[5], module.base - header.preferred) ||
        !readExports(module, image, header.dirs[0]) ||
        !readImports(module, image, header.dirs[1], false) ||
        !readImports(module, image, header.dirs[13], true) ||
        !readTls(module, image, header.dirs[9])) {
        error("invalid PE directories in " + module.name);
        return false;
    }
    return true;
}

bool protectImage(Module &module) {
    const Image image{module};
    uint32_t nt, headers;
    uint16_t count, optional;
    if (!image.read(0x3c, nt) || !image.read(nt + 6, count) ||
        !image.read(nt + 20, optional) || !image.read(nt + 84, headers))
        return false;
    std::vector<int> logical((module.size + 4095) / 4096);
    std::fill_n(logical.begin(), (headers + 4095) / 4096, X86B_PROT_R);
    for (unsigned i = 0; i < count; ++i) {
        Section section;
        if (!image.read(nt + 24 + optional + i * sizeof(Section), section)) return false;
        const uint32_t bytes = std::max(section.virtualSize, section.rawSize);
        if (!bytes) continue;
        int prot = 0;
        if (section.flags & 0x20000000) prot |= X86B_PROT_X;
        if (section.flags & 0x40000000) prot |= X86B_PROT_R;
        if (section.flags & 0x80000000) prot |= X86B_PROT_W;
        for (size_t page = section.rva / 4096; page <= (section.rva + bytes - 1) / 4096; ++page)
            logical[page] |= prot;
    }
    for (auto flags : logical) {
        const auto protection = flags & X86B_PROT_X ? (flags & X86B_PROT_W ? 0x40 : flags & X86B_PROT_R ? 0x20 : 0x10)
                              : flags & X86B_PROT_W ? 4 : flags & X86B_PROT_R ? 2 : 1;
        module.pages.push_back(protection);
    }
    // Pass exact 4 KiB ranges so FEX only decodes executable guest pages.
    // The core applies the union to each shared 16 KiB host page.
    for (size_t first = 0, last; first < logical.size(); first = last) {
        for (last = first + 1; last < logical.size() && logical[last] == logical[first]; ++last) {}
        const auto address = module.base + first * 4096;
        const auto size = (last - first) * 4096;
        if (x86b_protect(address, size, logical[first])) return false;
        if (logical[first] & X86B_PROT_X) x86b_invalidate_code(address, size);
    }
    return true;
}
} // namespace pe
