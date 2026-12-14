# x86bwine/, the LGPL part, replaceable as a whole and shipped beside the bridge libraries:
#   libx86bwine.dylib  Wine's WoW64 thunks (dlls/wow64, dlls/wow64win) built as Unix code for
#                      the host process, and the WoW64 CPU backend over the bridge core (cpu.c)
#   x86bhost.exe       the process image (pe/)
#   bin, lib/wine, share/wine
#                      Wine's own runtime in its installed layout, picked by runtime.py from
#                      the build tree: wineserver, ntdll.so and the other Unix libraries, the
#                      i386 DLLs the mods load (runtime.list and their imports), .nls, fonts
#   prefix/            the registry a new WINEPREFIX starts from (pe/prefix.cpp)
#   notices/           licenses, our Wine patches and where the source is

set(X86B_WINE_SOURCE "/Volumes/Storage/sco/ref/wine-upstream" CACHE PATH "Wine source at the pinned tag")
set(X86B_WINE_BUILD "/Volumes/Storage/sco/ref/wine-build" CACHE PATH "Wine build directory (i386 PE + host Unix)")
set(X86B_WINE_TAG wine-12.0-rc2)

if(NOT EXISTS "${X86B_WINE_SOURCE}/dlls/wow64/syscall.c")
  message(FATAL_ERROR "Wine checkout missing. See DESIGN.md.")
endif()

# Our patches on the pinned tag, applied in place once. The checkout must be the tag, or the
# tag with exactly this series (applied or committed); a temporary index computes both trees.
file(GLOB wine_patches "${CMAKE_CURRENT_SOURCE_DIR}/patches/*.patch")
list(SORT wine_patches)
set(wine_git "${CMAKE_COMMAND}" -E env "GIT_INDEX_FILE=${CMAKE_BINARY_DIR}/wine-patches.index"
    git -C "${X86B_WINE_SOURCE}")
execute_process(COMMAND git -C "${X86B_WINE_SOURCE}" rev-parse "${X86B_WINE_TAG}^{tree}"
                OUTPUT_VARIABLE wine_tag_tree OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND ${wine_git} read-tree ${X86B_WINE_TAG} COMMAND_ERROR_IS_FATAL ANY)
foreach(patch ${wine_patches})
  execute_process(COMMAND ${wine_git} apply --cached "${patch}" COMMAND_ERROR_IS_FATAL ANY)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${patch}")
endforeach()
execute_process(COMMAND ${wine_git} write-tree
                OUTPUT_VARIABLE wine_patched_tree OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND ${wine_git} read-tree HEAD COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND ${wine_git} add -A . COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND ${wine_git} write-tree
                OUTPUT_VARIABLE wine_tree OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
file(REMOVE "${CMAKE_BINARY_DIR}/wine-patches.index")
if(wine_tree STREQUAL wine_tag_tree)
  foreach(patch ${wine_patches})
    execute_process(COMMAND git -C "${X86B_WINE_SOURCE}" apply "${patch}" COMMAND_ERROR_IS_FATAL ANY)
  endforeach()
elseif(NOT wine_tree STREQUAL wine_patched_tree)
  message(FATAL_ERROR "${X86B_WINE_SOURCE} is neither ${X86B_WINE_TAG} nor ${X86B_WINE_TAG} with wine/patches")
endif()

# FreeType for win32u's fonts, a dylib that needs nothing outside the system.
include(ExternalProject)
set(freetype_source "${PROJECT_SOURCE_DIR}/../thirdparty/freetype")
set(freetype_install "${CMAKE_BINARY_DIR}/freetype/install")
set(X86B_FREETYPE "${freetype_install}/lib/libfreetype.6.dylib")
ExternalProject_Add(x86b_freetype
  SOURCE_DIR "${freetype_source}"
  BINARY_DIR "${CMAKE_BINARY_DIR}/freetype/build"
  INSTALL_DIR "${freetype_install}"
  CMAKE_ARGS
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_INSTALL_PREFIX=<INSTALL_DIR>
    -DCMAKE_INSTALL_NAME_DIR=@rpath
    -DCMAKE_OSX_ARCHITECTURES=arm64
    -DCMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}
    -DBUILD_SHARED_LIBS=ON -DCMAKE_POLICY_VERSION_MINIMUM=3.5
    -DFT_REQUIRE_ZLIB=ON -DFT_DISABLE_BZIP2=ON -DFT_DISABLE_PNG=ON
    -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_BROTLI=ON
  BUILD_BYPRODUCTS "${X86B_FREETYPE}")

# Wine itself: i386 PE DLLs, ntdll.so, win32u.so, the other Unix libraries and wineserver,
# for the engine's minimum macOS. Optional host libraries the runtime does not ship are off,
# so the build does not depend on what Homebrew happens to have.
# The aarch64 PE side (built by --enable-archs, not shipped) needs LLVM's dlltool.
find_program(X86B_LLVM_DLLTOOL NAMES llvm-dlltool HINTS /opt/homebrew/opt/llvm/bin REQUIRED)
get_filename_component(llvm_bin "${X86B_LLVM_DLLTOOL}" DIRECTORY)
set(wine_env MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET} "PATH=$ENV{PATH}:${llvm_bin}")
set(wine_configure_args --enable-archs=i386,aarch64 --disable-tests
  --without-x --without-wayland --without-cups --without-dbus --without-gnutls --without-sdl
  --without-vulkan --without-opencl --without-gstreamer --without-ffmpeg --without-krb5
  --without-gssapi --without-netapi --without-pcap --without-pcsclite --without-sane
  --without-gphoto --without-usb --without-v4l2 --without-capi --without-inotify
  "FREETYPE_CFLAGS=-I${freetype_install}/include/freetype2"
  # The rpath is for sfnt2fon, the build tool that links FreeType; win32u dlopens it.
  "FREETYPE_LIBS=-L${freetype_install}/lib -Wl,-rpath,${freetype_install}/lib -lfreetype")
string(REPLACE ";" " " wine_configure_text "MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET};${wine_configure_args}")
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/wine-configure.txt" CONTENT "${wine_configure_text}\n")
add_custom_command(OUTPUT "${X86B_WINE_BUILD}/Makefile"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${X86B_WINE_BUILD}"
  COMMAND "${CMAKE_COMMAND}" -E chdir "${X86B_WINE_BUILD}"
          "${CMAKE_COMMAND}" -E env ${wine_env} "${X86B_WINE_SOURCE}/configure" ${wine_configure_args}
  DEPENDS "${CMAKE_BINARY_DIR}/wine-configure.txt" "${X86B_FREETYPE}"
  VERBATIM USES_TERMINAL)
add_custom_target(x86b_wine_build
  COMMAND "${CMAKE_COMMAND}" -E env ${wine_env} make -j16
  WORKING_DIRECTORY "${X86B_WINE_BUILD}"
  DEPENDS "${X86B_WINE_BUILD}/Makefile"
  BYPRODUCTS "${X86B_WINE_BUILD}/dlls/ntdll/ntdll.so" "${X86B_WINE_BUILD}/dlls/win32u/win32u.so"
             "${X86B_WINE_BUILD}/include/config.h"
  USES_TERMINAL)
add_dependencies(x86b_wine_build x86b_freetype)

# The directory that ships beside the bridge libraries: Wine's runtime (runtime.py), this
# library, the process image and the prefix template. LGPL, replaceable as a whole.
set(X86B_WINE_DIR "${CMAKE_BINARY_DIR}/x86bwine")
set(X86B_WINE_DIR "${X86B_WINE_DIR}" PARENT_SCOPE)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_target(x86b_wine_runtime
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/runtime.py"
          --build "${X86B_WINE_BUILD}" --source "${X86B_WINE_SOURCE}" --tag ${X86B_WINE_TAG}
          --roots "${CMAKE_CURRENT_SOURCE_DIR}/runtime.list"
          --freetype "${X86B_FREETYPE}" --freetype-source "${freetype_source}"
          --fex-source "${X86B_FEX_SOURCE}" --patches "${CMAKE_CURRENT_SOURCE_DIR}/patches"
          --out "${X86B_WINE_DIR}"
  BYPRODUCTS "${X86B_WINE_DIR}/lib/wine/aarch64-unix/ntdll.so" "${X86B_WINE_DIR}/bin/wineserver"
  VERBATIM)
add_dependencies(x86b_wine_runtime x86b_wine_build)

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
add_dependencies(x86bwine x86b_wine_runtime)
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
  LIBRARY_OUTPUT_DIRECTORY "${X86B_WINE_DIR}"
  INSTALL_NAME_DIR "@rpath"
  BUILD_WITH_INSTALL_RPATH ON
  INSTALL_RPATH "@loader_path/lib/wine/aarch64-unix")

# x86bhost.exe: the i386 main image Wine starts the process from, next to the library.
find_program(X86B_MINGW_CC NAMES i686-w64-mingw32-gcc REQUIRED)
set(X86B_HOST_EXE "${X86B_WINE_DIR}/x86bhost.exe")
add_custom_command(OUTPUT "${X86B_HOST_EXE}"
  COMMAND "${X86B_MINGW_CC}" -O2 -nostdlib -Wl,-e,_start@0 -Wl,--large-address-aware
          -Wl,--stack,0x100000 -Wl,--subsystem,windows -o "${X86B_HOST_EXE}" "${CMAKE_CURRENT_SOURCE_DIR}/exe/x86bhost.c"
  DEPENDS exe/x86bhost.c
  VERBATIM)
add_custom_target(x86bhost_exe DEPENDS "${X86B_HOST_EXE}")
add_dependencies(x86bwine x86bhost_exe)
set(X86B_HOST_EXE "${X86B_HOST_EXE}" PARENT_SCOPE)
