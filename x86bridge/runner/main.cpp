// x86bridge-run: start the PE32 guest engine (hl2.exe) on the macOS main thread.
#ifdef X86BRIDGE_NATIVE_TOGL
#include "x86bridge_togl.h"
#endif
#include "quiet_crashes.h"
#include "x86bridge_pe.h"
#include "x86bridge_platform.h"

#include <mach-o/dyld.h>
#include <sandbox.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {
constexpr char Usage[] =
    "usage: x86bridge-run [options] <game root> -game <mod directory> [engine arguments]\n"
    "  The game root holds hl2.exe and bin/ (the guest build) next to the content folders.\n"
    "options, before the game root:\n"
    "  --background         unattended run: no focus, pointer, clipboard, dialogs or sound\n"
    "  --deny-write <dir>   make every write beneath <dir> fail (repeatable)\n"
    "  --timeout <seconds>  end the process after this long\n"
    "  --profile <file>     sample guest and host CPU time into <file>\n"
    "  --require-image <name>\n"
    "                       refuse to start unless a loaded dylib's path contains <name>\n";

void logLine(const char *line) {
    fprintf(stderr, "%s\n", line);
}

[[noreturn]] void fail(const std::string &message) {
    fprintf(stderr, "x86bridge-run: %s\n", message.c_str());
    std::exit(1);
}

void exitProcess(uint32_t code, void *) {
    // Other guest threads are still running, so leave without unwinding any of them.
    x86b_profile_write();
    fflush(nullptr);
    _exit(static_cast<int>(code & 0xff));
}

std::string windowsPath(const fs::path &path) {
    std::string result = "Z:" + path.string();
    std::replace(result.begin(), result.end(), '/', '\\');
    return result;
}

// Quote one argument by the rules the MSVC CRT uses to split a command line.
std::string quoteArgument(std::string_view argument) {
    if (!argument.empty() && argument.find_first_of(" \t\"") == argument.npos)
        return std::string(argument);
    std::string result = "\"";
    size_t slashes = 0;
    for (const char c : argument) {
        if (c == '\\') {
            ++slashes;
        } else {
            if (c == '"') result.append(slashes + 1, '\\');
            slashes = 0;
        }
        result += c;
    }
    result.append(slashes, '\\');
    return result + '"';
}

bool imageLoaded(std::string_view name) {
    for (uint32_t i = 0; i < _dyld_image_count(); ++i)
        if (const char *path = _dyld_get_image_name(i); path && strstr(path, name.data())) return true;
    return false;
}

// Seatbelt compares resolved paths, so this also covers writes through symlinks.
void denyWrites(const std::vector<fs::path> &directories) {
    if (directories.empty()) return;
    std::string profile = "(version 1)(allow default)(deny file-write*";
    for (const auto &directory : directories) {
        std::string literal;
        for (const char c : directory.string()) {
            if (c == '"' || c == '\\') literal += '\\';
            literal += c;
        }
        profile += " (subpath \"" + literal + "\")";
    }
    profile += ")";
    char *error = nullptr;
    if (sandbox_init(profile.c_str(), 0, &error) != 0)
        fail(std::string("cannot protect the read-only directories: ") + (error ? error : "unknown error"));
}
} // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    bool background = false;
    unsigned timeout = 0;
    const char *profile = nullptr;
    std::vector<fs::path> readOnly;
    int index = 1;
    for (; index < argc && std::string_view(argv[index]).starts_with("--"); ++index) {
        const std::string_view option(argv[index]);
        if (option == "--background") {
            background = true;
        } else if (option == "--deny-write" && index + 1 < argc) {
            std::error_code ec;
            const auto directory = fs::canonical(argv[++index], ec);
            if (ec) fail(std::string("no such directory: ") + argv[index]);
            readOnly.push_back(directory);
        } else if (option == "--require-image" && index + 1 < argc) {
            if (!imageLoaded(argv[++index])) fail(std::string("not loaded: ") + argv[index]);
        } else if (option == "--profile" && index + 1 < argc) {
            profile = argv[++index];
        } else if (option == "--timeout" && index + 1 < argc) {
            timeout = static_cast<unsigned>(std::strtoul(argv[++index], nullptr, 10));
        } else {
            fputs(Usage, stderr);
            return 2;
        }
    }
    if (index >= argc) {
        fputs(Usage, stderr);
        return 2;
    }
    const fs::path root = fs::absolute(argv[index++]).lexically_normal();
    const fs::path executable = root / "hl2.exe";
    const fs::path engineBin = root / "bin";
    if (!fs::is_regular_file(executable) || !fs::is_directory(engineBin))
        fail("the game root needs hl2.exe and bin/: " + root.string());

    // Engine arguments pass through, except that the -game directory becomes a guest path.
    std::string commandLine = quoteArgument(windowsPath(executable));
    fs::path mod;
    for (; index < argc; ++index) {
        std::string argument = argv[index];
        commandLine += ' ' + quoteArgument(argument);
        if (strcasecmp(argument.c_str(), "-game") != 0 || index + 1 >= argc) continue;
        fs::path directory = argv[++index];
        if (directory.is_relative()) {
            // Prefer the caller's directory, then the game root, as hl2.exe resolves it.
            directory = fs::is_directory(directory) ? fs::absolute(directory) : root / directory;
        }
        mod = directory.lexically_normal();
        if (!mod.has_filename()) mod = mod.parent_path();
        commandLine += ' ' + quoteArgument(windowsPath(mod));
    }
    if (mod.empty() || !fs::is_regular_file(mod / "gameinfo.txt"))
        fail("-game <mod directory> with a gameinfo.txt is required");

    // The engine keeps its VPK chunks open. The macOS default is 256 descriptors.
    rlimit files{};
    if (!getrlimit(RLIMIT_NOFILE, &files) && files.rlim_cur < 8192) {
        files.rlim_cur = std::min<rlim_t>(8192, files.rlim_max);
        setrlimit(RLIMIT_NOFILE, &files);
    }
    denyWrites(readOnly);
    if (timeout) alarm(timeout);
    if (background) {
        setenv("SDL_AUDIODRIVER", "dummy", 1);
        setenv("SDL_AUDIO_DRIVER", "dummy", 1);
        setenv("SDL_MAC_BACKGROUND_APP", "1", 1);
    }

    if (background) x86bridge::quietCrashes();
    if (x86b_init()) fail("cannot start the x86 core");
    x86b_set_log(logLine);
    if (x86b_platform_init()) fail("cannot start the SDL platform layer");
    if (background) x86b_platform_set_background();

    const auto modBin = (mod / "bin").string();
    const auto guestBin = engineBin.string();
    const auto executablePath = executable.string();
    const auto rootPath = root.string();
    x86bp_config config{};
    config.bin_directory = modBin.c_str();
    config.executable = executablePath.c_str();
    config.command_line = commandLine.c_str();
    config.resolve = x86b_platform_resolve;
    if (const char *renderer = std::getenv("X86B_TOGL"); renderer && std::string_view(renderer) == "native") {
#ifdef X86BRIDGE_NATIVE_TOGL
        if (!x86b_togl_init(argc, argv)) fail("cannot initialize the native togl bridge");
        config.resolve = x86b_togl_resolve;
#else
        fail("native togl requires X86B_NATIVE_SOURCE_BUILD at configure time");
#endif
    }
    config.log = logLine;
    config.has_module = x86b_platform_has_module;
    config.guest_bin_directory = guestBin.c_str();
    config.exit_process = exitProcess;
    config.current_directory = rootPath.c_str();
    if (x86bp_init(&config)) fail("cannot start the PE layer");

    if (profile && x86b_profile_start(profile)) fail("cannot start the profiler");
    const auto entry = x86bp_load_executable();
    if (!entry) fail(std::string("cannot load hl2.exe: ") + x86bp_error());
    fprintf(stderr, "x86bridge-run: %s\n", commandLine.c_str());

    // The CRT startup routine runs WinMain on this thread and ends in ExitProcess.
    const x86b_call_desc description{X86B_STDCALL, X86B_RET_U32, 0, 0, 0, nullptr, 0};
    const auto result = x86b_call(entry, &description).u32;
    exitProcess(result, nullptr);
}
