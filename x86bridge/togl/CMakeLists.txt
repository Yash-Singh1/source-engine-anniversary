enable_language(OBJCXX)
find_package(SDL2 CONFIG REQUIRED)
find_program(X86B_GUEST_CLANG NAMES clang HINTS /opt/homebrew/opt/llvm/bin REQUIRED)
find_program(X86B_GUEST_OBJCOPY NAMES llvm-objcopy HINTS /opt/homebrew/opt/llvm/bin REQUIRED)
find_program(X86B_XXD NAMES xxd REQUIRED)

set(guest_batch "${CMAKE_CURRENT_BINARY_DIR}/togl_guest.inc")
add_custom_command(
  OUTPUT "${guest_batch}"
  BYPRODUCTS togl_guest.obj togl_guest.bin togl_guest-copy.obj
  COMMAND "${X86B_GUEST_CLANG}" -target i686-pc-windows-msvc -c
          "${CMAKE_CURRENT_SOURCE_DIR}/guest_batch.S" -o togl_guest.obj
  COMMAND "${X86B_GUEST_OBJCOPY}" --dump-section .text=togl_guest.bin togl_guest.obj togl_guest-copy.obj
  COMMAND "${X86B_XXD}" -i togl_guest.bin "${guest_batch}"
  DEPENDS guest_batch.S guest_layout.h commands.inc
  WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
  VERBATIM
)

set(source "${PROJECT_SOURCE_DIR}/..")
set(togl "${source}/togl/linuxwin")
add_library(x86bridge_native_togl STATIC
  bridge.cpp launcher.cpp "${guest_batch}"
  "${togl}/dx9asmtogl2.cpp" "${togl}/dxabstract.cpp"
  "${togl}/glentrypoints.cpp" "${togl}/glmgr.cpp" "${togl}/glmgrbasics.cpp"
  "${togl}/cglmtex.cpp" "${togl}/cglmfbo.cpp" "${togl}/cglmprogram.cpp"
  "${togl}/cglmbuffer.cpp" "${togl}/cglmquery.cpp"
  "${source}/appframework/glmrendererinfo_osx.mm"
)
target_compile_features(x86bridge_native_togl PRIVATE cxx_std_17)
target_include_directories(x86bridge_native_togl PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}"
  "${source}/public" "${source}/public/tier0" "${source}/public/tier1"
  "${source}/common" "${PROJECT_SOURCE_DIR}/platform" "${PROJECT_SOURCE_DIR}/include")
target_compile_definitions(x86bridge_native_togl PRIVATE
  DX_TO_GL_ABSTRACTION GL_GLEXT_PROTOTYPES USE_SDL=1 TOGL_DLL_EXPORT=1
  PLATFORM_64BITS=1 OSX=1 _OSX=1 POSIX=1 _POSIX=1 PLATFORM_POSIX=1 GNUC
  NO_HOOK_MALLOC NO_MEMOVERRIDE_NEW_DELETE=1 BYTEMATCH_RETAIL=1 RAD_TELEMETRY_DISABLED
  X86BRIDGE_NATIVE_TOGL _DLL_EXT=.dylib)
target_compile_options(x86bridge_native_togl PRIVATE -fsigned-char -fno-strict-aliasing
  -Wno-deprecated-declarations -Wno-unknown-pragmas)
foreach(lib tier0 vstdlib tier1 tier2 mathlib)
  set(extension a)
  if(lib STREQUAL tier0 OR lib STREQUAL vstdlib)
    set(extension dylib)
  endif()
  set(path "${X86B_NATIVE_SOURCE_BUILD}/${lib}/lib${lib}.${extension}")
  if(NOT EXISTS "${path}")
    message(FATAL_ERROR "Build the native Source target ${lib} first (missing ${path})")
  endif()
  target_link_libraries(x86bridge_native_togl PRIVATE "${path}")
endforeach()
target_link_libraries(x86bridge_native_togl PRIVATE SDL2::SDL2 iconv
  "-framework OpenGL" "-framework CoreFoundation" "-framework Carbon" "-framework Cocoa" "-framework IOKit")
target_include_directories(x86bridge_native_togl INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")

target_link_libraries(x86bridge-run PRIVATE x86bridge_native_togl)
target_compile_definitions(x86bridge-run PRIVATE X86BRIDGE_NATIVE_TOGL)
foreach(lib tier0 vstdlib)
  set_property(TARGET x86bridge-run APPEND PROPERTY BUILD_RPATH "${X86B_NATIVE_SOURCE_BUILD}/${lib}")
endforeach()
