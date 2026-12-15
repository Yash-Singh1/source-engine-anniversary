# Source interface bridge: generated call adapters + proxy runtime.
add_library(x86bridge_bridge_rt STATIC runtime/runtime.cpp runtime/abi_guard.cpp runtime/proxy_guard.cpp)
target_compile_features(x86bridge_bridge_rt PUBLIC cxx_std_17)
target_compile_options(x86bridge_bridge_rt PRIVATE -Wall -Wextra)
target_include_directories(x86bridge_bridge_rt PUBLIC runtime "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(x86bridge_bridge_rt PUBLIC x86bridge)

# Host view of the engine's SDK headers: the same defines the engine is built with.
set(X86B_SDK_ROOT "${PROJECT_SOURCE_DIR}/..")
set(x86b_sdk_defines DX_TO_GL_ABSTRACTION GL_GLEXT_PROTOTYPES OSX=1 _OSX=1 POSIX=1 _POSIX=1
    PLATFORM_POSIX=1 PLATFORM_64BITS=1 GNUC NO_HOOK_MALLOC NO_MEMOVERRIDE_NEW_DELETE=1 NDEBUG
    USE_SDL=1 VERSION_SAFE_STEAM_API_INTERFACES)
set(x86b_sdk_includes public common public/tier0 public/tier1 game/shared game/client game/server
    public/game/client public/game/server)
list(TRANSFORM x86b_sdk_includes PREPEND "${X86B_SDK_ROOT}/")

file(GLOB x86b_generated CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/generated/*.cpp")
add_library(x86bridge_abi STATIC ${x86b_generated} runtime/sdk_weak.cpp runtime/sdk_conv.cpp runtime/shader_conv.cpp runtime/mesh_conv.cpp runtime/datamap_conv.cpp runtime/aliases.cpp runtime/modeldata.cpp runtime/engine_refs.cpp)
target_compile_features(x86bridge_abi PUBLIC cxx_std_17)
target_compile_definitions(x86bridge_abi PRIVATE ${x86b_sdk_defines})
target_include_directories(x86bridge_abi PUBLIC generated PRIVATE codegen ${x86b_sdk_includes} "${PROJECT_SOURCE_DIR}/pe")
target_include_directories(x86bridge_abi SYSTEM PRIVATE /opt/homebrew/include /opt/homebrew/include/SDL2)
target_compile_options(x86bridge_abi PRIVATE -fsigned-char -fms-extensions -Wno-everything)
target_link_libraries(x86bridge_abi PUBLIC x86bridge_bridge_rt)
# Out-of-line SDK code the converters call (tier1 bit buffers, KeyValues, CUtlBuffer):
# the native engine build when there is one, else test stubs.
# waf's default output directory is build; this tree has used build-arm64.
if(EXISTS "${X86B_SDK_ROOT}/build/tier1/libtier1.a")
  set(x86b_default_engine_build "${X86B_SDK_ROOT}/build")
else()
  set(x86b_default_engine_build "${X86B_SDK_ROOT}/build-arm64")
endif()
set(X86B_ENGINE_BUILD "${x86b_default_engine_build}" CACHE PATH "Native arm64 engine waf build (tier1, mathlib, tier0, vstdlib)")
if(EXISTS "${X86B_ENGINE_BUILD}/tier1/libtier1.a")
  set(x86b_engine_libs "${X86B_ENGINE_BUILD}/tier1/libtier1.a" "${X86B_ENGINE_BUILD}/mathlib/libmathlib.a"
      "${X86B_ENGINE_BUILD}/tier0/libtier0.dylib" "${X86B_ENGINE_BUILD}/vstdlib/libvstdlib.dylib" iconv)
  set(x86b_sdk_stub_defs "")
else()
  set(x86b_engine_libs "")
  set(x86b_sdk_stub_defs X86B_SDK_STUBS)
endif()

# ---- standalone tests: i686 test DLL through the PE loader, no game needed ----
if(X86B_BUILD_TESTS)
  find_program(X86B_GUEST_CLANG NAMES clang HINTS /opt/homebrew/opt/llvm/bin REQUIRED)
  find_program(X86B_LLD_LINK NAMES lld-link HINTS /opt/homebrew/opt/lld/bin /opt/homebrew/opt/llvm/bin REQUIRED)
  set(bt_dir "${CMAKE_CURRENT_BINARY_DIR}/bt")
  set(bt_dll "${bt_dir}/bt_guest.dll")
  add_custom_command(
    OUTPUT "${bt_dll}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${bt_dir}"
    COMMAND "${X86B_GUEST_CLANG}" --target=i686-pc-windows-msvc -x c++ -std=c++17 -O2 -fno-exceptions
            -fno-rtti -ffreestanding -fms-extensions -fno-stack-protector -Wall -Wno-unused-function
            -I "${CMAKE_CURRENT_SOURCE_DIR}/tests" -c "${CMAKE_CURRENT_SOURCE_DIR}/tests/bt_guest.cpp"
            -o "${bt_dir}/bt_guest.obj"
    COMMAND "${X86B_LLD_LINK}" /dll /nodefaultlib /entry:DllMain@12 /machine:x86 /safeseh:no
            "/out:${bt_dll}" "${bt_dir}/bt_guest.obj"
    DEPENDS tests/bt_guest.cpp tests/bridgetest.h
    VERBATIM)
  add_custom_target(x86b_bt_guest DEPENDS "${bt_dll}")

  file(GLOB bt_generated CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/generated/*.cpp")
  add_executable(x86b_bridge_tests tests/bridge_tests.cpp ${bt_generated})
  target_compile_features(x86b_bridge_tests PRIVATE cxx_std_20)
  target_compile_options(x86b_bridge_tests PRIVATE -Wall -Wextra -Wno-unused-parameter)
  target_include_directories(x86b_bridge_tests PRIVATE tests tests/generated)
  target_link_libraries(x86b_bridge_tests PRIVATE x86bridge_bridge_rt x86bridge_pe x86bridge)
  target_compile_definitions(x86b_bridge_tests PRIVATE X86B_HOST_EXE="${X86B_HOST_EXE}")
  add_dependencies(x86b_bridge_tests x86b_bt_guest)
  add_test(NAME x86bridge-bridge COMMAND x86b_bridge_tests "${bt_dir}")
  set_tests_properties(x86bridge-bridge PROPERTIES TIMEOUT 60 ENVIRONMENT "${X86B_TEST_ENV}" FIXTURES_REQUIRED wineprefix)
  add_test(NAME x86bridge-bridge-guard COMMAND x86b_bridge_tests "${bt_dir}")
  set_tests_properties(x86bridge-bridge-guard PROPERTIES TIMEOUT 60
                       ENVIRONMENT "X86B_ABI_GUARD=${CMAKE_CURRENT_BINARY_DIR}/abi-guard-test;${X86B_TEST_ENV}" FIXTURES_REQUIRED wineprefix)

  # SDK smoke test: guest DLL compiled against the Mapbase v7.0 headers the mod uses.
  set(X86B_GUEST_SDK "/Volumes/Storage/sco/ref/mapbase-v7.0/sp/src" CACHE PATH "Guest SDK (Mapbase v7.0) source tree")
  set(X86B_MINGW_INCLUDE "/opt/homebrew/opt/mingw-w64/toolchain-i686/i686-w64-mingw32/include" CACHE PATH "MinGW i686 C headers")
  if(EXISTS "${X86B_GUEST_SDK}/public/tier0/platform.h" AND EXISTS "${X86B_MINGW_INCLUDE}")
    set(sdk_guest_includes public common public/tier0 public/tier1 game/shared public/game/client)
    list(TRANSFORM sdk_guest_includes PREPEND "-I${X86B_GUEST_SDK}/")
    set(bt_sdk_dll "${bt_dir}/bt_sdk_guest.dll")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_custom_command(
      OUTPUT "${bt_sdk_dll}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${bt_dir}"
      COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/codegen/ssemath_fix.py" "${X86B_GUEST_SDK}"
              "${bt_dir}/ssemath-probe.h"
      COMMAND "${X86B_GUEST_CLANG}" --target=i686-pc-windows-msvc -x c++ -std=c++14 -O2 -fno-exceptions -fno-rtti
              -fms-extensions -fms-compatibility -fno-stack-protector -Wno-everything -D__GNUC__=4
              -D__GNUC_MINOR__=2 -D_X86_ -DWIN32 -D_WINDOWS -DNDEBUG -DCOMPILER_MSVC -DMAPBASE
              -DRAD_TELEMETRY_DISABLED -D_CRT_SECURE_NO_WARNINGS -DCLIENT_DLL
              -I "${CMAKE_CURRENT_SOURCE_DIR}/codegen/compat" ${sdk_guest_includes} -I "${bt_dir}"
              -include "${CMAKE_CURRENT_SOURCE_DIR}/codegen/guest-prelude.h"
              -isystem "${X86B_MINGW_INCLUDE}"
              -c "${CMAKE_CURRENT_SOURCE_DIR}/tests/bt_sdk_guest.cpp" -o "${bt_dir}/bt_sdk_guest.obj"
      COMMAND "${X86B_LLD_LINK}" /dll /nodefaultlib /entry:DllMain@12 /machine:x86 /safeseh:no
              "/out:${bt_sdk_dll}" "${bt_dir}/bt_sdk_guest.obj"
      DEPENDS tests/bt_sdk_guest.cpp codegen/guest-prelude.h codegen/ssemath_fix.py
      VERBATIM)
    add_custom_target(x86b_bt_sdk_guest DEPENDS "${bt_sdk_dll}")
    add_executable(x86b_bridge_sdk_tests tests/bridge_sdk_tests.cpp tests/sdk_link_stubs.cpp)
    target_compile_features(x86b_bridge_sdk_tests PRIVATE cxx_std_17)
    target_compile_definitions(x86b_bridge_sdk_tests PRIVATE ${x86b_sdk_defines})
    target_include_directories(x86b_bridge_sdk_tests PRIVATE codegen ${x86b_sdk_includes})
    target_include_directories(x86b_bridge_sdk_tests SYSTEM PRIVATE /opt/homebrew/include /opt/homebrew/include/SDL2)
    # The SDK headers do not build as C++20 (rewritten comparison operators); x86bridge_pe asks for 20.
    target_compile_options(x86b_bridge_sdk_tests PRIVATE -std=gnu++17 -fsigned-char -fms-extensions -Wno-everything)
    target_compile_definitions(x86b_bridge_sdk_tests PRIVATE ${x86b_sdk_stub_defs} X86B_HOST_EXE="${X86B_HOST_EXE}")
    target_link_libraries(x86b_bridge_sdk_tests PRIVATE x86bridge_abi x86bridge_window x86bridge_pe x86bridge ${x86b_engine_libs})
    add_dependencies(x86b_bridge_sdk_tests x86b_bt_sdk_guest)
    add_test(NAME x86bridge-bridge-sdk COMMAND x86b_bridge_sdk_tests "${bt_dir}")
    set_tests_properties(x86bridge-bridge-sdk PROPERTIES TIMEOUT 60 ENVIRONMENT "${X86B_TEST_ENV}" FIXTURES_REQUIRED wineprefix)

    # A mod shader library: built like SDK shader libraries (FAST_MATERIALVAR_ACCESS), driven the
    # way the material system drives one.
    set(bt_shader_dll "${bt_dir}/bt_shader_guest.dll")
    add_custom_command(
      OUTPUT "${bt_shader_dll}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${bt_dir}"
      COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/codegen/ssemath_fix.py" "${X86B_GUEST_SDK}"
              "${bt_dir}/ssemath-probe.h"
      COMMAND "${X86B_GUEST_CLANG}" --target=i686-pc-windows-msvc -x c++ -std=c++14 -O2 -fno-exceptions -fno-rtti
              -fms-extensions -fms-compatibility -fno-stack-protector -Wno-everything -D__GNUC__=4
              -D__GNUC_MINOR__=2 -D_X86_ -DWIN32 -D_WINDOWS -DNDEBUG -DCOMPILER_MSVC -DMAPBASE
              -DRAD_TELEMETRY_DISABLED -D_CRT_SECURE_NO_WARNINGS -DFAST_MATERIALVAR_ACCESS -DGAME_SHADER_DLL
              -I "${CMAKE_CURRENT_SOURCE_DIR}/codegen/compat" ${sdk_guest_includes} -I "${bt_dir}"
              -include "${CMAKE_CURRENT_SOURCE_DIR}/codegen/guest-prelude.h"
              -isystem "${X86B_MINGW_INCLUDE}"
              -c "${CMAKE_CURRENT_SOURCE_DIR}/tests/bt_shader_guest.cpp" -o "${bt_dir}/bt_shader_guest.obj"
      COMMAND "${X86B_LLD_LINK}" /dll /nodefaultlib /entry:DllMain@12 /machine:x86 /safeseh:no
              "/out:${bt_shader_dll}" "${bt_dir}/bt_shader_guest.obj"
      DEPENDS tests/bt_shader_guest.cpp codegen/guest-prelude.h codegen/ssemath_fix.py
      VERBATIM)
    add_custom_target(x86b_bt_shader_guest DEPENDS "${bt_shader_dll}")
    add_executable(x86b_bridge_shader_tests tests/bridge_shader_tests.cpp tests/sdk_link_stubs.cpp)
    target_compile_features(x86b_bridge_shader_tests PRIVATE cxx_std_17)
    target_compile_definitions(x86b_bridge_shader_tests PRIVATE ${x86b_sdk_defines})
    target_include_directories(x86b_bridge_shader_tests PRIVATE codegen runtime ${x86b_sdk_includes})
    target_include_directories(x86b_bridge_shader_tests SYSTEM PRIVATE /opt/homebrew/include /opt/homebrew/include/SDL2)
    target_compile_options(x86b_bridge_shader_tests PRIVATE -std=gnu++17 -fsigned-char -fms-extensions -Wno-everything)
    target_compile_definitions(x86b_bridge_shader_tests PRIVATE ${x86b_sdk_stub_defs} X86B_HOST_EXE="${X86B_HOST_EXE}")
    target_link_libraries(x86b_bridge_shader_tests PRIVATE x86bridge_abi x86bridge_window x86bridge_pe x86bridge ${x86b_engine_libs})
    add_dependencies(x86b_bridge_shader_tests x86b_bt_shader_guest)
    add_test(NAME x86bridge-bridge-shader COMMAND x86b_bridge_shader_tests "${bt_dir}")
    set_tests_properties(x86bridge-bridge-shader PROPERTIES TIMEOUT 60 ENVIRONMENT "${X86B_TEST_ENV}" FIXTURES_REQUIRED wineprefix)
  endif()

  # Link check for the SDK adapters: every generated interface descriptor resolves.
  add_executable(x86b_bridge_link_check tests/link_check.cpp tests/sdk_link_stubs.cpp)
  target_compile_definitions(x86b_bridge_link_check PRIVATE ${x86b_sdk_defines})
  target_include_directories(x86b_bridge_link_check PRIVATE codegen ${x86b_sdk_includes})
  target_include_directories(x86b_bridge_link_check SYSTEM PRIVATE /opt/homebrew/include /opt/homebrew/include/SDL2)
  target_compile_options(x86b_bridge_link_check PRIVATE -std=gnu++17 -fsigned-char -fms-extensions -Wno-everything)
  target_compile_definitions(x86b_bridge_link_check PRIVATE ${x86b_sdk_stub_defs})
  target_link_libraries(x86b_bridge_link_check PRIVATE x86bridge_abi x86bridge_window ${x86b_engine_libs})
  add_test(NAME x86bridge-bridge-link COMMAND x86b_bridge_link_check)
endif()

# ---- libx86bridge_abi.dylib: the adapters inside the native engine process ----
# libx86bridge_host.dylib loads it from its own directory when the bridge starts
# (engine/abi_module.cpp). It takes the core and loader from the host library, and
# tier0, vstdlib, tier1 and mathlib from the native engine build.
if(EXISTS "${X86B_ENGINE_BUILD}/tier1/libtier1.a")
  add_library(x86bridge_abi_module SHARED engine/abi_module.cpp engine/convars.cpp engine/datatables.cpp engine/edicts.cpp engine/globals.cpp engine/models.cpp engine/records.cpp engine/saverestore.cpp engine/speech.cpp engine/sync.cpp runtime/runtime.cpp runtime/abi_guard.cpp runtime/proxy_guard.cpp
              runtime/sdk_conv.cpp runtime/shader_conv.cpp runtime/mesh_conv.cpp runtime/datamap_conv.cpp runtime/aliases.cpp runtime/modeldata.cpp runtime/engine_refs.cpp runtime/sdk_weak.cpp "${X86B_SDK_ROOT}/public/dt_send.cpp"
              "${X86B_SDK_ROOT}/public/dt_recv.cpp" "${X86B_SDK_ROOT}/public/dt_utlvector_common.cpp" ${x86b_generated})
  target_compile_features(x86bridge_abi_module PRIVATE cxx_std_17)
  target_compile_definitions(x86bridge_abi_module PRIVATE ${x86b_sdk_defines})
  target_include_directories(x86bridge_abi_module PRIVATE generated runtime codegen ${x86b_sdk_includes}
                             "${PROJECT_SOURCE_DIR}/include" "${PROJECT_SOURCE_DIR}/host" "${PROJECT_SOURCE_DIR}/pe")
  target_include_directories(x86bridge_abi_module SYSTEM PRIVATE /opt/homebrew/include /opt/homebrew/include/SDL2)
  target_compile_options(x86bridge_abi_module PRIVATE -fsigned-char -fms-extensions -fvisibility=hidden
                         -Wno-everything)
  target_link_libraries(x86bridge_abi_module PRIVATE x86bridge_host ${x86b_engine_libs})
  # It sits next to tier0, vstdlib and the host library in the game's bin directory.
  set_target_properties(x86bridge_abi_module PROPERTIES
    OUTPUT_NAME x86bridge_abi
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    INSTALL_NAME_DIR "@rpath"
    BUILD_WITH_INSTALL_RPATH ON
    INSTALL_RPATH "@loader_path")
endif()
