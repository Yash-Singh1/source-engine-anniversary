// Build a game root for the guest engine that never writes into the mod or Half-Life 2 folders.
#pragma once

#include <filesystem>
#include <string>

namespace x86bridge {

struct StageRequest {
    std::filesystem::path mod;      // the mod directory, which holds gameinfo.txt
    std::filesystem::path hl2;      // the Half-Life 2 install, which holds hl2/, platform/, ...
    std::filesystem::path engine;   // the guest build, which holds hl2.exe and bin/
    std::filesystem::path stage;    // empty: a per-mod directory (see defaultStage)
    std::string modName;            // empty: the name of the mod directory
    bool fresh = false;             // remove <stage>/root first, saves and configs included
};

struct Stage {
    std::filesystem::path root;     // <stage>/root, the guest engine's base directory
    std::filesystem::path mod;      // the staged mod directory inside root
    std::filesystem::path source;   // the resolved mod directory
    std::filesystem::path hl2;      // the resolved Half-Life 2 directory
};

// The per-mod stage under $X86B_STAGE_ROOT, by default
// ~/Library/Application Support/x86bridge. Throws std::runtime_error.
std::filesystem::path defaultStage(const std::filesystem::path &mod);

// Create or refresh a stage. Existing copies (saves, configs, caches) are kept.
// Throws std::runtime_error with a message for the user.
Stage buildStage(const StageRequest &request);

} // namespace x86bridge
