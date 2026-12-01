// Links every generated SDK adapter and checks the factory names resolve. No guest code runs.
#include "xb.h"
#include "xbgen.h"

#include <cstdio>

int main() {
    xbgen::register_versions();
    const char *names[] = {"VEngineClient014", "VEngineServer021", "VFileSystem022", "VEngineCvar004",
                           "VMaterialSystem080", "VGUI_Surface030", "VClient017", "ServerGameDLL009",
                           "ServerGameEnts001", "ServerGameClients004", "VClientEntityList003",
                           "Camo_IMaterialProxy003", "ShaderDLL004", "GameClientExports001"};
    int missing = 0;
    for (auto *n : names) {
        const xb::IfaceInfo *info = xb::iface_for_version(n);
        if (!info) {
            fprintf(stderr, "no adapter for %s\n", n);
            ++missing;
        } else {
            printf("%-28s %-30s g2h vftables %u, h2g %s\n", n, info->name, info->nvtables,
                   info->make_host ? "yes" : "no");
        }
    }
    return missing ? 1 : 0;
}
