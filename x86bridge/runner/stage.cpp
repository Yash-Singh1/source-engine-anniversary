// The staging of stage.py, shipped inside x86bridge-run.
//
//     <stage>/root/hl2.exe, bin    links into the guest engine build
//     <stage>/root/{hl2,episodic,ep2,platform,...}
//                                  real directories with one link per Half-Life 2 file
//     <stage>/root/<mod>           real directory; large content is linked, everything the
//                                  engine writes is a real file or directory
//
// Files the engine rewrites in place (cfg, sound caches, node graphs, saves) are copied.
// A refresh updates the links and keeps existing copies.
#include "stage.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace x86bridge {
namespace {

// Half-Life 2 directories every stage mirrors. gameinfo.txt can name more.
constexpr const char *Content[] = {"hl2", "episodic", "ep2", "platform"};
// Mod directories whose own entries are linked one by one, so new files land in the stage.
constexpr std::string_view Shallow[] = {"bin", "resource", "scripts", "sound", "custom", "screenshots"};
// Mod directories that exist in every stage.
constexpr const char *Scratch[] = {"cfg", "custom", "save", "screenshots", "maps", "maps/graphs", "maps/soundcache"};
constexpr int MaxDepth = 32;

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

// Engine-written files that live among read-only content.
bool engineWrites(const fs::path &file) {
    const auto suffix = lower(file.extension().string());
    return suffix == ".cache" || suffix == ".dt" || suffix == ".cfg" || suffix == ".vdf" ||
           suffix == ".db" || suffix == ".lst";
}

std::vector<fs::path> entries(const fs::path &directory) {
    std::vector<fs::path> result;
    for (const auto &entry : fs::directory_iterator(directory)) result.push_back(entry.path());
    std::sort(result.begin(), result.end());
    return result;
}

void link(const fs::path &target, const fs::path &name) {
    const auto status = fs::symlink_status(name);
    if (fs::is_symlink(status)) {
        if (fs::read_symlink(name) == target) return;
        fs::remove(name);
    } else if (fs::exists(status)) {
        return; // A real file the engine or an earlier run owns.
    }
    fs::create_symlink(target, name);
}

void copyFile(const fs::path &source, const fs::path &destination) {
    if (!fs::is_regular_file(source)) return;
    if (fs::is_symlink(fs::symlink_status(destination))) fs::remove(destination);
    if (fs::exists(destination)) return;
    // Rename into place: an interrupted copy must not pass for the engine's own file.
    auto partial = destination;
    partial += ".x86b-partial";
    fs::remove(partial);
    fs::copy_file(source, partial);
    fs::permissions(partial, fs::perms::owner_write, fs::perm_options::add);
    fs::rename(partial, destination);
}

void realDirectory(const fs::path &path) {
    if (fs::is_symlink(fs::symlink_status(path))) fs::remove(path);
    fs::create_directories(path);
}

// Real directories, linked files. Engine-written files are copied.
void mirror(const fs::path &source, const fs::path &destination, int depth = 0) {
    if (depth > MaxDepth) throw std::runtime_error("directory links form a loop: " + source.string());
    realDirectory(destination);
    const bool config = lower(source.filename().string()) == "cfg";
    for (const auto &entry : entries(source)) {
        const auto target = destination / entry.filename();
        if (fs::is_directory(entry)) mirror(entry, target, depth + 1);
        else if (config || engineWrites(entry)) copyFile(entry, target);
        else link(entry, target);
    }
}

// Real directories, copied files.
void copyTree(const fs::path &source, const fs::path &destination, int depth = 0) {
    if (depth > MaxDepth) throw std::runtime_error("directory links form a loop: " + source.string());
    realDirectory(destination);
    for (const auto &entry : entries(source)) {
        const auto target = destination / entry.filename();
        if (fs::is_directory(entry)) copyTree(entry, target, depth + 1);
        else copyFile(entry, target);
    }
}

void stageMod(const fs::path &source, const fs::path &destination) {
    realDirectory(destination);
    for (const char *name : Scratch) realDirectory(destination / name);
    for (const auto &entry : entries(source)) {
        // Windows mods spell directory names in any case.
        const auto key = lower(entry.filename().string());
        const auto target = destination / entry.filename();
        if (!fs::is_directory(entry)) {
            if (engineWrites(entry)) copyFile(entry, target);
            else link(entry, target);
        } else if (key == "cfg" || key == "save") {
            copyTree(entry, destination / key);
        } else if (key == "maps") {
            for (const auto &item : entries(entry)) {
                const auto itemKey = lower(item.filename().string());
                if (fs::is_directory(item) && (itemKey == "graphs" || itemKey == "soundcache"))
                    copyTree(item, destination / key / itemKey);
                else
                    link(item, destination / key / item.filename());
            }
        } else if (key == "mapbase") {
            // The engine writes sound caches beside the Mapbase VPKs.
            mirror(entry, target);
        } else if (std::find(std::begin(Shallow), std::end(Shallow), key) != std::end(Shallow)) {
            realDirectory(destination / key);
            for (const auto &item : entries(entry)) link(item, destination / key / item.filename());
        } else {
            link(entry, target);
        }
    }
}

// Top-level directory names that gameinfo.txt search paths can reach from the base
// directory. Any word that is not a directory of the install is ignored by the caller.
std::set<std::string> namedDirectories(const fs::path &gameinfo) {
    std::ifstream input(gameinfo);
    std::set<std::string> result;
    constexpr std::string_view AllSource = "|all_source_engine_paths|";
    for (std::string line; std::getline(input, line);) {
        if (const auto comment = line.find("//"); comment != line.npos) line.resize(comment);
        for (size_t begin = 0; (begin = line.find_first_not_of(" \t\r\"{}", begin)) != line.npos;) {
            const auto end = std::min(line.find_first_of(" \t\r\"{}", begin), line.size());
            std::string word = line.substr(begin, end - begin);
            begin = end;
            if (lower(word).starts_with(AllSource)) word.erase(0, AllSource.size());
            word = word.substr(0, word.find_first_of("/\\"));
            if (word.empty() || word == "." || word == ".." || word.find_first_of("|:*?") != word.npos) continue;
            result.insert(word);
        }
    }
    return result;
}

// True when `path` is `directory` or lies beneath it, whatever the spelling.
bool within(fs::path path, const fs::path &directory) {
    for (;;) {
        std::error_code ec;
        if (fs::equivalent(path, directory, ec)) return true;
        if (path == path.parent_path()) return false;
        path = path.parent_path();
    }
}

// Remove links to source files that no longer exist, such as after a mod update.
void prune(const fs::path &root, const std::vector<fs::path> &sources) {
    std::vector<fs::path> stale;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (!entry.is_symlink()) continue;
        std::error_code ec;
        if (fs::exists(entry.path(), ec) || ec) continue;
        const auto target = fs::read_symlink(entry.path()).string();
        for (const auto &source : sources) {
            if (target.starts_with(source.string() + '/')) {
                stale.push_back(entry.path());
                break;
            }
        }
    }
    for (const auto &path : stale) fs::remove(path);
}

fs::path existingDirectory(const fs::path &path, const char *what) {
    std::error_code ec;
    const auto result = fs::canonical(path, ec);
    if (ec || !fs::is_directory(result))
        throw std::runtime_error(std::string(what) + " is not a directory: " + path.string());
    return result;
}

std::string directoryName(const fs::path &path) {
    auto normal = fs::absolute(path).lexically_normal();
    if (!normal.has_filename()) normal = normal.parent_path();
    return normal.filename().string();
}

} // namespace

fs::path defaultStage(const fs::path &mod) {
    fs::path base;
    if (const char *root = std::getenv("X86B_STAGE_ROOT"); root && *root) {
        base = root;
    } else {
        const char *home = std::getenv("HOME");
        if (!home || !*home) throw std::runtime_error("HOME is not set; set X86B_STAGE_ROOT");
        base = fs::path(home) / "Library/Application Support/x86bridge";
    }
    // Mods with the same directory name get separate stages. The volume ignores case.
    uint32_t hash = 2166136261u;
    for (const unsigned char c : lower(existingDirectory(mod, "the mod").string())) hash = (hash ^ c) * 16777619u;
    char suffix[16];
    std::snprintf(suffix, sizeof(suffix), "-%08x", hash);
    // The guest's paths are limited to 260 characters, so only the start of the name is used.
    std::string name = directoryName(mod);
    if (size_t length = 20; name.size() > length) {
        while (length && (name[length] & 0xc0) == 0x80) --length; // Whole UTF-8 characters.
        name.resize(length);
    }
    return fs::absolute(base / (name + suffix)).lexically_normal();
}

Stage buildStage(const StageRequest &request) {
    Stage result;
    result.source = existingDirectory(request.mod, "the mod");
    result.hl2 = existingDirectory(request.hl2, "the Half-Life 2 install");
    const auto engine = existingDirectory(request.engine, "the guest engine");
    if (!fs::is_regular_file(result.source / "gameinfo.txt"))
        throw std::runtime_error("no gameinfo.txt in " + result.source.string());
    if (!fs::is_regular_file(result.hl2 / "hl2/hl2_misc_dir.vpk"))
        throw std::runtime_error("Half-Life 2 is not installed in " + result.hl2.string() +
                                 " (missing hl2/hl2_misc_dir.vpk)");
    if (!fs::is_regular_file(engine / "hl2.exe") || !fs::is_directory(engine / "bin"))
        throw std::runtime_error("the guest engine needs hl2.exe and bin/: " + engine.string());

    const auto stage = fs::weakly_canonical(request.stage.empty() ? defaultStage(request.mod)
                                                                   : fs::absolute(request.stage));
    for (const auto &source : {result.source, result.hl2}) {
        if (within(stage, source) || within(source, stage))
            throw std::runtime_error("the stage " + stage.string() + " must be separate from " + source.string());
    }
    result.root = stage / "root";
    if (fs::exists(result.root) && !(fs::is_directory(result.root) && fs::is_empty(result.root)) &&
        !fs::is_symlink(fs::symlink_status(result.root / "hl2.exe")))
        throw std::runtime_error(result.root.string() + " exists and is not a game stage");
    if (request.fresh) fs::remove_all(result.root); // Removes links themselves; it never follows them.
    realDirectory(result.root);
    link(engine / "hl2.exe", result.root / "hl2.exe");
    link(engine / "bin", result.root / "bin");

    std::string name = request.modName.empty() ? directoryName(request.mod) : request.modName;
    if (name.empty() || name == "." || name == ".." || name.find('/') != name.npos)
        throw std::runtime_error("unusable mod directory name: " + name);
    for (const char *reserved : {"bin", "hl2", "episodic", "ep2", "platform", "hl2.exe"}) {
        if (lower(name) == reserved) {
            name += "_mod";
            break;
        }
    }
    result.mod = result.root / name;

    std::set<std::string> mirrored{"bin", lower(name)};
    for (const char *content : Content) {
        mirrored.insert(content);
        if (fs::is_directory(result.hl2 / content)) mirror(result.hl2 / content, result.root / content);
    }
    for (const auto &content : namedDirectories(result.source / "gameinfo.txt")) {
        if (!fs::is_directory(result.hl2 / content) || !mirrored.insert(lower(content)).second) continue;
        if (within(result.source, result.hl2 / content)) continue;
        mirror(result.hl2 / content, result.root / content);
    }
    stageMod(result.source, result.mod);
    prune(result.root, {result.source, result.hl2, engine});
    return result;
}

} // namespace x86bridge
