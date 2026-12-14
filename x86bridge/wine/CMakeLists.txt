# libx86bwine.dylib: Wine's WoW64 thunks (dlls/wow64, dlls/wow64win) built as Unix code
# for the host process, with the pieces of the 64-bit ntdll they use. LGPL, kept out of
# the bridge libraries so it can be replaced. It links Wine's ntdll.so and win32u.so,
# and holds the WoW64 CPU backend over the bridge core (cpu.c), whose x86b_* functions it
# finds in the process.

set(X86B_WINE_SOURCE "/Volumes/Storage/sco/ref/wine-upstream" CACHE PATH "Wine source at the pinned tag")
set(X86B_WINE_BUILD "/Volumes/Storage/sco/ref/wine-build" CACHE PATH "Wine build directory (i386 PE + host Unix)")
set(X86B_WINE_TAG wine-12.0-rc2)

if(NOT EXISTS "${X86B_WINE_SOURCE}/dlls/wow64/syscall.c")
  message(FATAL_ERROR "Wine checkout missing. See DESIGN.md.")
endif()

# Our patches on the pinned tag, applied in place once.
file(GLOB wine_patches "${CMAKE_CURRENT_SOURCE_DIR}/patches/*.patch")
list(SORT wine_patches)
foreach(patch ${wine_patches})
  execute_process(COMMAND git -C "${X86B_WINE_SOURCE}" apply --reverse --check "${patch}"
                  RESULT_VARIABLE applied OUTPUT_QUIET ERROR_QUIET)
  if(NOT applied EQUAL 0)
    execute_process(COMMAND git -C "${X86B_WINE_SOURCE}" apply "${patch}" RESULT_VARIABLE failed)
    if(failed)
      message(FATAL_ERROR "Cannot apply ${patch} to ${X86B_WINE_SOURCE}")
    endif()
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${patch}")
endforeach()

# Wine itself: i386 PE DLLs, ntdll.so, win32u.so, the other Unix libraries and wineserver.
if(NOT EXISTS "${X86B_WINE_BUILD}/Makefile")
  file(MAKE_DIRECTORY "${X86B_WINE_BUILD}")
  execute_process(COMMAND "${X86B_WINE_SOURCE}/configure" --enable-archs=i386,aarch64 --without-x
                          --without-wayland --disable-tests
                  WORKING_DIRECTORY "${X86B_WINE_BUILD}" RESULT_VARIABLE failed)
  if(failed)
    message(FATAL_ERROR "Wine configure failed in ${X86B_WINE_BUILD}")
  endif()
endif()
add_custom_target(x86b_wine_build
  COMMAND make -j16
  WORKING_DIRECTORY "${X86B_WINE_BUILD}"
  BYPRODUCTS "${X86B_WINE_BUILD}/dlls/ntdll/ntdll.so" "${X86B_WINE_BUILD}/dlls/win32u/win32u.so"
  USES_TERMINAL)

set(wine_sources
  dlls/wow64/file.c dlls/wow64/process.c dlls/wow64/registry.c dlls/wow64/security.c
  dlls/wow64/sync.c dlls/wow64/syscall.c dlls/wow64/system.c dlls/wow64/virtual.c
  dlls/wow64win/gdi.c dlls/wow64win/syscall.c dlls/wow64win/user.c
  dlls/ntdll/alpc.c dlls/ntdll/exception.c dlls/ntdll/process.c)
list(TRANSFORM wine_sources PREPEND "${X86B_WINE_SOURCE}/")
add_library(x86bwine SHARED ${wine_sources} glue.c cpu.c)
# The WoW64 thunks have their own.
set_source_files_properties("${X86B_WINE_SOURCE}/dlls/ntdll/exception.c" PROPERTIES
  COMPILE_DEFINITIONS __wine_spec_unimplemented_stub=ntdll_spec_unimplemented_stub)
add_dependencies(x86bwine x86b_wine_build)
target_include_directories(x86bwine PRIVATE
  "${X86B_WINE_BUILD}/include" "${X86B_WINE_SOURCE}/include"
  "${X86B_WINE_SOURCE}/dlls/wow64" "${X86B_WINE_SOURCE}/dlls/wow64win" "${X86B_WINE_SOURCE}/dlls/ntdll"
  "${PROJECT_SOURCE_DIR}/include")
target_compile_definitions(x86bwine PRIVATE __WINESRC__ WINE_UNIX_LIB)
target_compile_options(x86bwine PRIVATE -std=gnu23 -include wine/unixlib.h -fshort-wchar
  -fno-strict-aliasing -Wno-format -Wno-macro-redefined -Wno-unused-variable)
target_link_libraries(x86bwine PRIVATE
  "${X86B_WINE_BUILD}/dlls/ntdll/ntdll.so" "${X86B_WINE_BUILD}/dlls/win32u/win32u.so")
# The core's functions resolve against the process that loads the library.
set(core_imports x86b_base x86b_call x86b_current_thread x86b_get_reg x86b_set_reg x86b_invalidate_code
  x86b_save_state x86b_load_state x86b_make_host_stub x86b_set_fs_base x86b_set_system x86b_simulate x86b_stop)
list(TRANSFORM core_imports PREPEND "LINKER:-U,_")
target_link_options(x86bwine PRIVATE -Wl,-dead_strip ${core_imports}
  "LINKER:-exported_symbol,_Wow64*" "LINKER:-exported_symbol,_x86bwine_*" "LINKER:-exported_symbol,_sdwhwin32"
  "LINKER:-exported_symbol,_BTCpu*" "LINKER:-exported_symbol,___wine_get_unix_opcode")
set_target_properties(x86bwine PROPERTIES
  OUTPUT_NAME x86bwine
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
  INSTALL_NAME_DIR "@rpath"
  BUILD_RPATH "${X86B_WINE_BUILD}/dlls/ntdll;${X86B_WINE_BUILD}/dlls/win32u")

# x86bhost.exe: the i386 main image Wine starts the process from, next to the library.
find_program(X86B_MINGW_CC NAMES i686-w64-mingw32-gcc REQUIRED)
set(X86B_HOST_EXE "${CMAKE_BINARY_DIR}/x86bhost.exe")
add_custom_command(OUTPUT "${X86B_HOST_EXE}"
  COMMAND "${X86B_MINGW_CC}" -O2 -nostdlib -Wl,-e,_start@0 -Wl,--large-address-aware
          -Wl,--stack,0x100000 -Wl,--subsystem,windows -o "${X86B_HOST_EXE}" "${CMAKE_CURRENT_SOURCE_DIR}/exe/x86bhost.c"
  DEPENDS exe/x86bhost.c
  VERBATIM)
add_custom_target(x86bhost_exe DEPENDS "${X86B_HOST_EXE}")
add_dependencies(x86bwine x86bhost_exe)
set(X86B_HOST_EXE "${X86B_HOST_EXE}" PARENT_SCOPE)
