find_program(X86B_GUEST_CLANG NAMES clang HINTS /opt/homebrew/opt/llvm/bin REQUIRED)
find_program(X86B_GUEST_OBJCOPY NAMES llvm-objcopy HINTS /opt/homebrew/opt/llvm/bin REQUIRED)
find_program(X86B_GUEST_DLLTOOL NAMES llvm-dlltool HINTS /opt/homebrew/opt/llvm/bin REQUIRED)
find_program(X86B_GUEST_LINK NAMES lld-link HINTS /opt/homebrew/opt/lld/bin REQUIRED)

set(guest_blob "${CMAKE_CURRENT_BINARY_DIR}/guest.bin")
add_custom_command(
  OUTPUT "${guest_blob}"
  COMMAND "${X86B_GUEST_CLANG}" -target i686-pc-windows-msvc -c "${CMAKE_CURRENT_SOURCE_DIR}/guest.S" -o guest.obj
  COMMAND "${X86B_GUEST_OBJCOPY}" --dump-section ".text=${guest_blob}" guest.obj guest-copy.obj
  DEPENDS guest.S
  VERBATIM
)
add_custom_target(x86b_guest_fixture DEPENDS "${guest_blob}")

add_executable(x86b_core_tests core_tests.cpp)
target_compile_features(x86b_core_tests PRIVATE cxx_std_20)
target_compile_options(x86b_core_tests PRIVATE -Wall -Wextra)
target_link_libraries(x86b_core_tests PRIVATE x86bridge x86bwine)
target_compile_definitions(x86b_core_tests PRIVATE X86B_HOST_EXE="${X86B_HOST_EXE}")
add_dependencies(x86b_core_tests x86b_guest_fixture)

# Guest DLLs for the Wine tests: system.dll (C, MinGW) and the assembly fixtures with an
# MSVC-style delay import and export forwarders.
set(guest "${CMAKE_CURRENT_BINARY_DIR}/guest")
set(guest_src "${CMAKE_CURRENT_SOURCE_DIR}/guest")
file(MAKE_DIRECTORY "${guest}")
file(WRITE "${guest}/fixture_dep.def" "LIBRARY fixture_dep.dll\nEXPORTS\n    add42 @7\n")
file(WRITE "${guest}/kernel.def"
  "LIBRARY kernel32.dll\nEXPORTS\n    RaiseException@16\n    RtlUnwind@16\n    ResolveDelayLoadedAPI@24\n")
file(WRITE "${guest}/fixture.def" "LIBRARY fixture.dll\nEXPORTS\n    raise_probe\n    fault_probe\n"
  "    unwind_probe\n    wrap_probe\n    delay_probe\n    thread_probe=_thread_probe@4\n"
  "    forward_name=fixture_dep.add42\n    forward_ordinal=fixture_dep.#7\n")
add_custom_command(
  OUTPUT "${guest}/system.dll"
  COMMAND "${X86B_MINGW_CC}" -O2 -shared -o system.dll "${guest_src}/system.c" -lws2_32 -lwinmm -lgdi32 -luser32
  DEPENDS "${guest_src}/system.c"
  WORKING_DIRECTORY "${guest}"
  VERBATIM)
add_custom_command(
  OUTPUT "${guest}/fixture.dll" "${guest}/fixture_dep.dll"
  COMMAND "${X86B_GUEST_CLANG}" --target=i686-pc-windows-msvc -c "${guest_src}/fixture_dep.S" -o fixture_dep.obj
  COMMAND "${X86B_GUEST_CLANG}" --target=i686-pc-windows-msvc -c "${guest_src}/fixture.S" -o fixture.obj
  COMMAND "${X86B_GUEST_LINK}" /dll /noentry /machine:x86 /safeseh:no /def:fixture_dep.def
          /out:fixture_dep.dll fixture_dep.obj
  COMMAND "${X86B_GUEST_DLLTOOL}" -m i386 -k -d kernel.def -l kernel.lib
  COMMAND "${X86B_GUEST_LINK}" /dll /entry:DllMain@12 /machine:x86 /safeseh:no /delayload:fixture_dep.dll
          /def:fixture.def /out:fixture.dll fixture.obj fixture_dep.lib kernel.lib
  DEPENDS "${guest_src}/fixture.S" "${guest_src}/fixture_dep.S"
  WORKING_DIRECTORY "${guest}"
  VERBATIM)
add_custom_target(x86b_guest_dlls DEPENDS "${guest}/system.dll" "${guest}/fixture.dll")

# The guest Steam path (pe/steamclient.cpp): a game directory with a mod-style steam_api.dll, and
# the stand-in for Steam for Mac's steamclient.dylib that lsteamclient's Unix half loads there.
set(steam_game "${CMAKE_CURRENT_BINARY_DIR}/steam-game")
set(steam_client "${CMAKE_CURRENT_BINARY_DIR}/steamclient")
file(MAKE_DIRECTORY "${steam_game}")
add_custom_command(
  OUTPUT "${steam_game}/steam_api.dll"
  COMMAND "${X86B_MINGW_CC}" -O2 -shared -o steam_api.dll "${CMAKE_CURRENT_SOURCE_DIR}/steam/steam_api.c" -ladvapi32 -lshell32
  DEPENDS steam/steam_api.c
  WORKING_DIRECTORY "${steam_game}"
  VERBATIM)
add_custom_target(x86b_steam_game DEPENDS "${steam_game}/steam_api.dll")
add_library(x86b_fake_steamclient SHARED steam/steamclient.cpp)
target_compile_features(x86b_fake_steamclient PRIVATE cxx_std_20)
set_target_properties(x86b_fake_steamclient PROPERTIES OUTPUT_NAME steamclient PREFIX "" SUFFIX ".dylib"
  LIBRARY_OUTPUT_DIRECTORY "${steam_client}")

add_executable(x86b_wine_tests wine_tests.cpp)
target_compile_options(x86b_wine_tests PRIVATE -Wall -Wextra)
target_link_libraries(x86b_wine_tests PRIVATE x86bridge_pe)
add_dependencies(x86b_wine_tests x86b_guest_dlls x86b_wine_prefix x86b_steam_game x86b_fake_steamclient)

add_test(NAME x86bridge-core COMMAND x86b_core_tests "${guest_blob}" core)
add_test(NAME x86bridge-null-fault COMMAND x86b_core_tests "${guest_blob}" fault)
add_test(NAME x86bridge-round-trip COMMAND x86b_core_tests "${guest_blob}" bench)
add_test(NAME x86bridge-wine COMMAND x86b_wine_tests "${X86B_HOST_EXE}" "${guest}" run)
add_test(NAME x86bridge-system-call COMMAND x86b_wine_tests "${X86B_HOST_EXE}" "${guest}" bench)
add_test(NAME x86bridge-exit COMMAND x86b_wine_tests "${X86B_HOST_EXE}" "${guest}" exit)
add_test(NAME x86bridge-steam COMMAND x86b_wine_tests "${X86B_HOST_EXE}" "${steam_game}" steam)

# Every run starts from a new prefix, made from the template as a player's first run does.
add_test(NAME x86bridge-new-prefix COMMAND "${CMAKE_COMMAND}" -E rm -rf "${CMAKE_BINARY_DIR}/wineprefix")
set_tests_properties(x86bridge-new-prefix PROPERTIES FIXTURES_SETUP wineprefix)
set_tests_properties(x86bridge-wine x86bridge-system-call x86bridge-exit PROPERTIES TIMEOUT 60
  ENVIRONMENT "${X86B_TEST_ENV}" FIXTURES_REQUIRED wineprefix)
# Never the real Steam client: lsteamclient loads the stand-in.
set_tests_properties(x86bridge-steam PROPERTIES TIMEOUT 60 FIXTURES_REQUIRED wineprefix
  ENVIRONMENT "${X86B_TEST_ENV};STEAM_COMPAT_CLIENT_INSTALL_PATH=${steam_client};SteamAppId=243730")
# The core tests start Wine without x86bp_init, which copies the template: a prefix of their own.
set_tests_properties(x86bridge-core x86bridge-null-fault x86bridge-round-trip PROPERTIES TIMEOUT 60
  ENVIRONMENT "WINEPREFIX=${CMAKE_BINARY_DIR}/wineprefix-core")
