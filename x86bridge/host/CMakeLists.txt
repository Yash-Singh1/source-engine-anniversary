# libx86bridge_host.dylib: the bridge inside the native engine process. tier0 loads
# it from its own directory the first time a mod's bin holds a PE32 game DLL.
add_library(x86bridge_host SHARED host.cpp)
target_compile_features(x86bridge_host PRIVATE cxx_std_20)
target_compile_options(x86bridge_host PRIVATE -Wall -Wextra -fvisibility=hidden)
target_include_directories(x86bridge_host PUBLIC .)
target_link_libraries(x86bridge_host PRIVATE x86bridge_pe x86bridge)
# Export the bridge's C API (x86bh_*, the core's x86b_* and the loader's
# x86bp_*) for the adapters linked into the engine; FEX and fmt stay private.
target_link_options(x86bridge_host PRIVATE "LINKER:-exported_symbol,_x86b*")
set_target_properties(x86bridge_host PROPERTIES
  OUTPUT_NAME x86bridge_host
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
  INSTALL_NAME_DIR "@rpath")

# libsteam_api.dylib for test stages (steam_offline.cpp): offline, never reaches the Steam
# client. stage_native.py copies it into every stage.
add_library(x86bridge_steam_offline SHARED steam_offline.cpp)
target_compile_features(x86bridge_steam_offline PRIVATE cxx_std_17)
set_target_properties(x86bridge_steam_offline PROPERTIES
  OUTPUT_NAME steam_api
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/steam_offline"
  INSTALL_NAME_DIR "@rpath")

# libx86bridge_mute.dylib for test runs with the sound system on (run_native.py
# --muted-sound): every audio output stays at volume 0.
add_library(x86bridge_mute SHARED mute.c)
target_link_libraries(x86bridge_mute PRIVATE "-framework AudioToolbox" "-framework OpenAL")
target_compile_options(x86bridge_mute PRIVATE -Wno-deprecated-declarations)
