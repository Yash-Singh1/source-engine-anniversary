/* steamclient.dll, the module a 32-bit game's steam_api.dll loads from the registry's
 * SteamClientDll, in the role of Steam's legacycompat steamclient.dll under Proton. Every
 * export forwards to lsteamclient.dll (steamclient.def). lsteamclient places the interface
 * vtables of older SDKs in this module's .data, where some games check that they point. */
__attribute__((used)) unsigned char interface_memory[0x10000] = {1};

int __stdcall DllMain(void *module, unsigned reason, void *reserved)
{
    (void)module;
    (void)reason;
    (void)reserved;
    return 1;
}
