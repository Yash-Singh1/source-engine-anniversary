# The guest window and the bridge's arena in it (../include/guestwindow.h).
add_library(x86bridge_window STATIC guestwindow.cpp)
target_compile_features(x86bridge_window PRIVATE cxx_std_17)
target_compile_options(x86bridge_window PRIVATE -Wall -Wextra)
target_link_libraries(x86bridge_window PUBLIC x86bridge_pe x86bridge)

# libx86bridge_host.dylib: the bridge inside the native engine process. tier1's
# Sys_LoadModule loads it from its own directory the first time a mod's bin holds a
# PE32 game DLL in place of a native library.
add_library(x86bridge_host SHARED host.cpp)
target_compile_features(x86bridge_host PRIVATE cxx_std_20)
target_compile_options(x86bridge_host PRIVATE -Wall -Wextra -fvisibility=hidden)
target_include_directories(x86bridge_host PUBLIC .)
target_link_libraries(x86bridge_host PRIVATE x86bridge_window x86bridge_pe x86bridge "-framework CoreFoundation")
# SDL's message box types; the functions come from the engine's SDL at run time.
target_include_directories(x86bridge_host PRIVATE "${PROJECT_SOURCE_DIR}/../thirdparty/SDL-src/include")
# Export the bridge's C API (x86bh_*, the core's x86b_*, the loader's x86bp_* and the
# window's GuestWindow_*/GuestHeap_*) for the adapters; FEX and fmt stay private.
target_link_options(x86bridge_host PRIVATE "LINKER:-exported_symbol,_x86b*" "LINKER:-exported_symbol,_GuestWindow_*"
                    "LINKER:-exported_symbol,_GuestHeap_*" "LINKER:-exported_symbol,_g_pGuestWindowBase")
# libx86bwine.dylib and Wine's runtime are in x86bwine/ beside it, in the build as when shipped.
set_target_properties(x86bridge_host PROPERTIES
  OUTPUT_NAME x86bridge_host
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
  INSTALL_NAME_DIR "@rpath"
  BUILD_WITH_INSTALL_RPATH ON
  INSTALL_RPATH "@loader_path/x86bwine")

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
target_link_libraries(x86bridge_mute PRIVATE "-framework AudioToolbox" "-framework AudioUnit" "-framework OpenAL")
target_compile_options(x86bridge_mute PRIVATE -Wno-deprecated-declarations)

# libx86bridge_waitdebugger.dylib (run_native.py --lldb): the game waits before main()
# until lldb has attached (waitdebugger.c says why lldb attaches instead of launching).
add_library(x86bridge_waitdebugger SHARED waitdebugger.c)

# libx86bridge_inputtest.dylib (X86B_EXTRA_INSERT for run_native.py): keeps cursor changes in
# the game process and injects SDL input on commands echoed to the console (inputtest.c).
find_package(PkgConfig)
if(PkgConfig_FOUND)
  pkg_check_modules(X86B_SDL2 IMPORTED_TARGET sdl2)
endif()
if(X86B_SDL2_FOUND)
  add_library(x86bridge_inputtest SHARED inputtest.c)
  target_link_libraries(x86bridge_inputtest PRIVATE PkgConfig::X86B_SDL2 "-framework ApplicationServices")
endif()

# libx86bridge_nofocus.dylib (run_native.py): the game can never activate, take key focus or
# show its windows to the user.
add_library(x86bridge_nofocus SHARED nofocus.m)
target_link_libraries(x86bridge_nofocus PRIVATE "-framework Cocoa" "-framework Carbon")
