// The modules the engine provides (tier0, vstdlib, GameUI, steam_api without Steam) as i386 DLLs that Wine's
// loader maps like any other: each function export is `jmp [slot]` through a slot the host
// fills, and each data export is DataSize zeroed bytes. Wine binds imports only to PE files,
// so the images are written to the stub directory and loaded from there before any mod DLL;
// a mod importing or loading the module by name then gets the loaded one.
#include "internal.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <unistd.h>

namespace fs = std::filesystem;

namespace pe {
namespace {

std::string stubDirectory;

constexpr uint32_t FileAlign = 0x200, SectionAlign = 0x1000, Thunk = 6;

uint32_t align(uint32_t value, uint32_t to) { return (value + to - 1) & ~(to - 1); }

struct Writer {
    std::vector<uint8_t> bytes;
    void put(uint32_t offset, const void *data, size_t size) {
        if (bytes.size() < offset + size) bytes.resize(offset + size);
        memcpy(bytes.data() + offset, data, size);
    }
    template<class T> void put(uint32_t offset, T value) { put(offset, &value, sizeof(value)); }
};

struct Layout {
    uint32_t text, exports, data, slots, dataExports, reloc, end;
    uint32_t exportSize, relocSize;
};

// The image: .text (thunks), .rdata (exports), .data (slots, then the data exports) and .reloc.
std::vector<uint8_t> image(const std::string &dll, const std::vector<std::string> &functions,
                           const std::vector<const char *> &data, uint32_t imageBase, Layout &layout) {
    const auto count = uint32_t(functions.size() + data.size());
    struct Name { std::string text; uint16_t index; };
    std::vector<Name> names;
    for (size_t i = 0; i < functions.size(); ++i) names.push_back({functions[i], uint16_t(i)});
    for (size_t i = 0; i < data.size(); ++i) names.push_back({data[i], uint16_t(functions.size() + i)});
    std::sort(names.begin(), names.end(), [](const Name &a, const Name &b) { return a.text < b.text; });

    layout.text = SectionAlign;
    const uint32_t textSize = std::max<uint32_t>(1, uint32_t(functions.size()) * Thunk);
    layout.exports = align(layout.text + textSize, SectionAlign);
    // Directory, functions, name pointers, ordinals, the DLL name, then the names.
    const uint32_t functionsTable = layout.exports + 40, namesTable = functionsTable + 4 * count,
                   ordinalsTable = namesTable + 4 * count, dllName = ordinalsTable + 2 * count;
    uint32_t strings = dllName + uint32_t(dll.size()) + 1;
    for (const auto &name : names) strings += uint32_t(name.text.size()) + 1;
    layout.exportSize = strings - layout.exports;
    layout.data = align(strings, SectionAlign);
    layout.slots = layout.data;
    layout.dataExports = align(layout.slots + uint32_t(functions.size()) * 4, 16);
    layout.reloc = align(layout.dataExports + uint32_t(data.size()) * DataSize, SectionAlign);

    // Base relocations: each thunk's slot address, in blocks per 4K page.
    std::vector<uint8_t> reloc;
    for (uint32_t page = layout.text & ~0xfffu; page < layout.text + textSize; page += 0x1000) {
        std::vector<uint16_t> entries;
        for (uint32_t i = 0; i < functions.size(); ++i) {
            const auto field = layout.text + i * Thunk + 2;
            if ((field & ~0xfffu) == page) entries.push_back(uint16_t(0x3000 | (field & 0xfff)));
        }
        if (entries.empty()) continue;
        if (entries.size() & 1) entries.push_back(0);
        const uint32_t header[2]{page, uint32_t(8 + entries.size() * 2)};
        reloc.insert(reloc.end(), reinterpret_cast<const uint8_t *>(header), reinterpret_cast<const uint8_t *>(header + 2));
        reloc.insert(reloc.end(), reinterpret_cast<const uint8_t *>(entries.data()),
                     reinterpret_cast<const uint8_t *>(entries.data() + entries.size()));
    }
    layout.relocSize = uint32_t(reloc.size());
    layout.end = align(layout.reloc + std::max<uint32_t>(1, layout.relocSize), SectionAlign);

    // File offsets: headers, then each section's raw data (.data's exports stay virtual).
    struct Section { const char *name; uint32_t rva, virtualSize, rawSize, characteristics; };
    const Section sections[] = {
        {".text", layout.text, textSize, align(textSize, FileAlign), 0x60000020},
        {".rdata", layout.exports, layout.exportSize, align(layout.exportSize, FileAlign), 0x40000040},
        {".data", layout.data, layout.dataExports - layout.data + uint32_t(data.size()) * DataSize,
         align(uint32_t(functions.size()) * 4 + 1, FileAlign), 0xc0000040},
        {".reloc", layout.reloc, std::max<uint32_t>(1, layout.relocSize), align(std::max<uint32_t>(1, layout.relocSize), FileAlign),
         0x42000040},
    };
    Writer w;
    const uint32_t pe = 0x40, optional = pe + 24, sectionTable = optional + 224;
    w.put<uint16_t>(0, 0x5a4d);
    w.put<uint32_t>(0x3c, pe);
    w.put<uint32_t>(pe, 0x4550);
    w.put<uint16_t>(pe + 4, 0x14c);                     // i386
    w.put<uint16_t>(pe + 6, uint16_t(std::size(sections)));
    w.put<uint16_t>(pe + 20, 224);
    w.put<uint16_t>(pe + 22, 0x2102);                   // executable, 32-bit, DLL
    w.put<uint16_t>(optional, 0x10b);
    w.put<uint32_t>(optional + 4, sections[0].rawSize);
    w.put<uint32_t>(optional + 8, sections[2].rawSize);
    w.put<uint32_t>(optional + 20, layout.text);        // BaseOfCode
    w.put<uint32_t>(optional + 24, layout.data);        // BaseOfData
    w.put<uint32_t>(optional + 28, imageBase);
    w.put<uint32_t>(optional + 32, SectionAlign);
    w.put<uint32_t>(optional + 36, FileAlign);
    w.put<uint16_t>(optional + 40, 4);                  // OS and subsystem version 4.0
    w.put<uint16_t>(optional + 48, 4);
    w.put<uint32_t>(optional + 56, layout.end);         // SizeOfImage
    w.put<uint32_t>(optional + 60, FileAlign);          // SizeOfHeaders
    w.put<uint16_t>(optional + 68, 2);                  // GUI
    w.put<uint16_t>(optional + 70, 0x40);               // dynamic base
    w.put<uint32_t>(optional + 72, 0x100000);
    w.put<uint32_t>(optional + 76, 0x1000);
    w.put<uint32_t>(optional + 80, 0x100000);
    w.put<uint32_t>(optional + 84, 0x1000);
    w.put<uint32_t>(optional + 92, 16);                 // data directories
    w.put<uint32_t>(optional + 96, layout.exports);
    w.put<uint32_t>(optional + 100, layout.exportSize);
    w.put<uint32_t>(optional + 96 + 5 * 8, layout.reloc);
    w.put<uint32_t>(optional + 100 + 5 * 8, layout.relocSize);
    uint32_t raw = FileAlign;
    std::vector<uint32_t> rawOffsets;
    for (size_t i = 0; i < std::size(sections); ++i) {
        const auto &s = sections[i];
        const uint32_t entry = sectionTable + uint32_t(i) * 40;
        char name[8]{};
        memcpy(name, s.name, strlen(s.name));
        w.put(entry, name, 8);
        w.put<uint32_t>(entry + 8, s.virtualSize);
        w.put<uint32_t>(entry + 12, s.rva);
        w.put<uint32_t>(entry + 16, s.rawSize);
        w.put<uint32_t>(entry + 20, raw);
        w.put<uint32_t>(entry + 36, s.characteristics);
        rawOffsets.push_back(raw);
        raw += s.rawSize;
    }
    const auto file = [&](size_t section, uint32_t rva) { return rawOffsets[section] + rva - sections[section].rva; };

    for (uint32_t i = 0; i < functions.size(); ++i) {
        const uint8_t jump[2]{0xff, 0x25}; // jmp dword ptr [slot]
        w.put(file(0, layout.text + i * Thunk), jump, 2);
        w.put<uint32_t>(file(0, layout.text + i * Thunk + 2), imageBase + layout.slots + i * 4);
    }

    w.put<uint32_t>(file(1, layout.exports + 12), dllName);
    w.put<uint32_t>(file(1, layout.exports + 16), 1);   // ordinal base
    w.put<uint32_t>(file(1, layout.exports + 20), count);
    w.put<uint32_t>(file(1, layout.exports + 24), count);
    w.put<uint32_t>(file(1, layout.exports + 28), functionsTable);
    w.put<uint32_t>(file(1, layout.exports + 32), namesTable);
    w.put<uint32_t>(file(1, layout.exports + 36), ordinalsTable);
    for (uint32_t i = 0; i < functions.size(); ++i) w.put<uint32_t>(file(1, functionsTable + 4 * i), layout.text + i * Thunk);
    for (uint32_t i = 0; i < data.size(); ++i)
        w.put<uint32_t>(file(1, functionsTable + 4 * (uint32_t(functions.size()) + i)), layout.dataExports + i * DataSize);
    w.put(file(1, dllName), dll.c_str(), dll.size() + 1);
    uint32_t text = dllName + uint32_t(dll.size()) + 1;
    for (uint32_t i = 0; i < names.size(); ++i) {
        w.put<uint32_t>(file(1, namesTable + 4 * i), text);
        w.put<uint16_t>(file(1, ordinalsTable + 2 * i), names[i].index);
        w.put(file(1, text), names[i].text.c_str(), names[i].text.size() + 1);
        text += uint32_t(names[i].text.size()) + 1;
    }
    if (!reloc.empty()) w.put(file(3, layout.reloc), reloc.data(), reloc.size());
    w.bytes.resize(raw);
    return w.bytes;
}

uint32_t apiStub(x86b_thread *thread, void *context) {
    const auto &api = *static_cast<const Api *>(context);
    uint32_t result = api.failure;
    if (api.handler) {
        result = api.handler(thread, api);
    } else {
        static std::mutex warningsLock;
        static std::vector<const Api *> warned;
        std::lock_guard lock(warningsLock);
        if (std::find(warned.begin(), warned.end(), &api) == warned.end()) {
            warned.push_back(&api);
            log(std::string("unsupported: ") + api.name);
        }
        if (api.result == X86B_RET_FLOAT || api.result == X86B_RET_DOUBLE) x86b_set_st0(thread, 0);
    }
    if (api.result != X86B_RET_NONE) x86b_set_reg(thread, X86B_EAX, result);
    return api.convention == X86B_CDECL ? 0 : api.words * 4;
}

} // namespace

bool store(const std::filesystem::path &path, const std::vector<uint8_t> &bytes) {
    std::ifstream in(path, std::ios::binary);
    if (in) {
        std::vector<uint8_t> current((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (current == bytes) return true;
    }
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const auto temporary = path.string() + "." + std::to_string(getpid());
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
        if (!out) return false;
    }
    fs::rename(temporary, path, ec);
    return !ec;
}

void setStubDirectory(const std::string &directory) { stubDirectory = directory; }

bool loadBuiltin(const std::string &dll, const std::vector<std::string> &functions,
                 const std::vector<const char *> &data, Builtin &out) {
    if (stubDirectory.empty()) return false;
    Layout layout{};
    const auto bytes = image(dll, functions, data, 0x10000000, layout);
    const auto path = fs::path(stubDirectory) / dll;
    if (!store(path, bytes)) {
        log("cannot write " + path.string());
        return false;
    }
    out.base = x86bp_load(path.c_str());
    if (!out.base) {
        log(std::string(x86bp_error()));
        return false;
    }
    out.slots.clear();
    out.data.clear();
    for (uint32_t i = 0; i < functions.size(); ++i) out.slots.push_back(out.base + layout.slots + 4 * i);
    for (uint32_t i = 0; i < data.size(); ++i) out.data.push_back(out.base + layout.dataExports + i * DataSize);
    return true;
}

bool loadSourceModules(const std::string &binDirectory, const std::string &processImage) {
    for (const char *dll : {"tier0.dll", "vstdlib.dll", "steam_api.dll", "discord-rpc.dll"}) {
        if (!strcmp(dll, "steam_api.dll") && loadSteamApi(binDirectory, processImage)) continue;
        const auto table = sourceTable(dll);
        std::vector<std::string> names;
        for (size_t i = 0; i < table.size; ++i) names.push_back(table.data[i].name);
        const auto data = sourceData(dll);
        Builtin module;
        if (!loadBuiltin(dll, names, data, module)) return false;
        for (size_t i = 0; i < table.size; ++i) {
            const auto stub = x86b_make_host_stub(apiStub, const_cast<Api *>(&table.data[i]), table.data[i].name);
            if (!stub) return false;
            at<x86b_gptr>(module.slots[i], 0) = stub;
        }
        for (size_t i = 0; i < data.size(); ++i)
            if (!initSourceData(data[i], module.data[i])) return false;
    }
    return true;
}

} // namespace pe

extern "C" x86b_gptr x86bp_builtin(const char *dll, const char *const *names, const x86b_gptr *functions,
                                   unsigned count) {
    std::vector<std::string> exports(names, names + count);
    pe::Builtin module;
    if (!pe::loadBuiltin(dll, exports, {}, module)) return 0;
    for (unsigned i = 0; i < count; ++i) pe::at<x86b_gptr>(module.slots[i], 0) = functions[i];
    return module.base;
}
