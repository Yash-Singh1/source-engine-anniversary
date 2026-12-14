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

add_executable(x86b_wine_tests wine_tests.cpp)
target_compile_options(x86b_wine_tests PRIVATE -Wall -Wextra)
target_link_libraries(x86b_wine_tests PRIVATE x86bridge_pe)
add_dependencies(x86b_wine_tests x86b_guest_dlls x86b_wine_prefix)

add_test(NAME x86bridge-core COMMAND x86b_core_tests "${guest_blob}" core)
add_test(NAME x86bridge-null-fault COMMAND x86b_core_tests "${guest_blob}" fault)
add_test(NAME x86bridge-round-trip COMMAND x86b_core_tests "${guest_blob}" bench)
add_test(NAME x86bridge-wine COMMAND x86b_wine_tests "${X86B_HOST_EXE}" "${guest}" run)
add_test(NAME x86bridge-system-call COMMAND x86b_wine_tests "${X86B_HOST_EXE}" "${guest}" bench)
add_test(NAME x86bridge-exit COMMAND x86b_wine_tests "${X86B_HOST_EXE}" "${guest}" exit)

# Every run starts from a new prefix, made from the template as a player's first run does.
add_test(NAME x86bridge-new-prefix COMMAND "${CMAKE_COMMAND}" -E rm -rf "${CMAKE_BINARY_DIR}/wineprefix")
set_tests_properties(x86bridge-new-prefix PROPERTIES FIXTURES_SETUP wineprefix)
set_tests_properties(x86bridge-wine x86bridge-system-call x86bridge-exit PROPERTIES TIMEOUT 60
  ENVIRONMENT "${X86B_TEST_ENV}" FIXTURES_REQUIRED wineprefix)
# The core tests start Wine without x86bp_init, which copies the template: a prefix of their own.
set_tests_properties(x86bridge-core x86bridge-null-fault x86bridge-round-trip PROPERTIES TIMEOUT 60
  ENVIRONMENT "WINEPREFIX=${CMAKE_BINARY_DIR}/wineprefix-core")
