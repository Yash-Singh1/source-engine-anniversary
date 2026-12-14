// x86b_make_prefix: the Wine prefix template that ships in x86bwine/prefix, made at build time.
//
//     x86b_make_prefix <x86bhost.exe> <wine.inf> <prefix.inf> <new prefix directory>
//
// wineboot cannot run in an embedded process (it starts processes), so this does the part
// of its DefaultInstall the guest uses, by Wine's own setupapi in an embedded process:
// wine.inf's registry sections and DLL registration (prefix.inf names the sections). Wine's
// fake DLL install registers the COM classes (MMDevAPI's) of every shipped DLL with a copy of
// it in system32; the copies become Wine's placeholders, which load the builtin. The font
// list win32u keeps of this machine's fonts goes: the player's machine makes its own. Run
// wineserver -w afterwards: the server writes the registry when it exits.
#include "internal.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr uint32_t InfStyleWin4 = 2, SpinstRegistry = 0x4, SpinstRegsvr = 0x40;
constexpr uint32_t HkeyCurrentUser = 0x80000001, HkeyLocalMachine = 0x80000002;
constexpr uint32_t KeyAllAccess = 0xf003f, KeyWow64_64Key = 0x100;

[[noreturn]] void fail(const char *what) {
    fprintf(stderr, "x86b_make_prefix: %s (%s)\n", what, x86bp_error());
    std::exit(1);
}

x86b_gptr api(const char *dll, const char *name) {
    const auto fn = pe::win32(dll, name);
    if (!fn) fail((std::string(dll) + " lacks " + name).c_str());
    return fn;
}

uint32_t call(x86b_gptr fn, std::initializer_list<uint32_t> words) {
    return pe::call(fn, X86B_STDCALL, X86B_RET_U32, words).u32;
}

// SetupInstallFromInfSection on wine.inf plus our sections.
void install(const char *wineInf, const fs::path &ours, const char *section, uint32_t flags) {
    const auto inf = call(api("setupapi.dll", "SetupOpenInfFileW"),
                          {pe::copyW(pe::windowsPath(wineInf)), 0, InfStyleWin4, 0});
    if (!inf || inf == pe::Invalid) fail("cannot open wine.inf");
    if (!call(api("setupapi.dll", "SetupOpenAppendInfFileW"), {pe::copyW(pe::windowsPath(ours.string())), inf, 0}))
        fail("cannot append our INF");
    if (!call(api("setupapi.dll", "SetupInstallFromInfSectionW"),
              {0, inf, pe::copyW(section), flags, 0, 0, 0, 0, 0, 0, 0}))
        fail(section);
    pe::call(api("setupapi.dll", "SetupCloseInfFile"), X86B_STDCALL, X86B_RET_NONE, {inf});
}

// The fake DLL copies become placeholders (WineFakeDlls with source "*").
void placeholders(const char *wineInf, const fs::path &prefix) {
    const auto inf = prefix / "placeholders.inf";
    std::ofstream out(inf);
    out << "[Version]\nSignature=\"$CHICAGO$\"\n[X86bridgePlaceholders]\nWineFakeDlls=Placeholders\n[Placeholders]\n";
    size_t count = 0;
    for (const auto &entry : fs::directory_iterator(prefix / "drive_c/windows/system32"))
        if (entry.is_regular_file()) {
            out << "11,," << entry.path().filename().string() << ",*\n";
            ++count;
        }
    out.close();
    if (!count) fail("no DLLs were registered");
    install(wineInf, inf, "X86bridgePlaceholders", SpinstRegsvr);
    fs::remove(inf);
    printf("x86b_make_prefix: %zu DLLs registered\n", count);
}

// The values win32u added for this machine's fonts, in the three keys it keeps them in.
void forgetFonts() {
    const auto open = api("advapi32.dll", "RegOpenKeyExW"), enumValue = api("advapi32.dll", "RegEnumValueW");
    const auto remove = api("advapi32.dll", "RegDeleteValueW"), close = api("advapi32.dll", "RegCloseKey");
    const auto key = pe::heapAlloc(4, true), name = pe::heapAlloc(1024, true), length = pe::heapAlloc(4, true);
    std::vector<x86b_gptr> names;
    if (call(open, {HkeyCurrentUser, pe::copyW("Software\\Wine\\Fonts\\External Fonts"), 0, KeyAllAccess, key}))
        return;
    const auto external = pe::at<uint32_t>(key, 0);
    for (uint32_t i = 0;; ++i) {
        pe::at<uint32_t>(length, 0) = 512;
        if (call(enumValue, {external, i, name, length, 0, 0, 0, 0})) break;
        const auto copy = pe::heapAlloc(1024);
        memcpy(pe::guest<char>(copy), pe::guest<char>(name), 1024);
        names.push_back(copy);
    }
    for (const char *path : {"Software\\Microsoft\\Windows NT\\CurrentVersion\\Fonts",
                             "Software\\Microsoft\\Windows\\CurrentVersion\\Fonts"}) {
        if (call(open, {HkeyLocalMachine, pe::copyW(path), 0, KeyAllAccess | KeyWow64_64Key, key})) continue;
        const auto fonts = pe::at<uint32_t>(key, 0);
        for (const auto value : names) call(remove, {fonts, value});
        call(close, {fonts});
    }
    for (const auto value : names) call(remove, {external, value});
    call(close, {external});
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "usage: x86b_make_prefix <x86bhost.exe> <wine.inf> <prefix.inf> <new prefix>\n");
        return 2;
    }
    setenv("WINEPREFIX", argv[4], 1);
    if (x86b_init() != 0) fail("cannot start the core");
    x86bp_config config{};
    config.main_image = argv[1];
    if (x86bp_init(&config) != 0) fail("cannot start Wine");

    install(argv[2], argv[3], "X86bridgePrefix", SpinstRegistry | SpinstRegsvr);
    placeholders(argv[2], argv[4]);
    forgetFonts();
    x86bp_shutdown();
    return 0;
}
