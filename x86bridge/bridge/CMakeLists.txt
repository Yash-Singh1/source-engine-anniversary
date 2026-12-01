# Source interface bridge: generated call adapters + proxy runtime. See ../docs/native-abi-adapters.md.
add_library(x86bridge_bridge_rt STATIC runtime/runtime.cpp)
target_compile_features(x86bridge_bridge_rt PUBLIC cxx_std_17)
target_compile_options(x86bridge_bridge_rt PRIVATE -Wall -Wextra)
target_include_directories(x86bridge_bridge_rt PUBLIC runtime "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(x86bridge_bridge_rt PUBLIC x86bridge)

# Host view of the engine's SDK headers: the same defines the engine is built with.
set(X86B_SDK_ROOT "${PROJECT_SOURCE_DIR}/..")
set(x86b_sdk_defines DX_TO_GL_ABSTRACTION GL_GLEXT_PROTOTYPES OSX=1 _OSX=1 POSIX=1 _POSIX=1
    PLATFORM_POSIX=1 PLATFORM_64BITS=1 GNUC NO_HOOK_MALLOC NO_MEMOVERRIDE_NEW_DELETE=1 NDEBUG
    BYTEMATCH_RETAIL=1 USE_SDL=1 VERSION_SAFE_STEAM_API_INTERFACES)
set(x86b_sdk_includes public common public/tier0 public/tier1 game/shared game/client game/server
    public/game/client public/game/server)
list(TRANSFORM x86b_sdk_includes PREPEND "${X86B_SDK_ROOT}/")

file(GLOB x86b_generated CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/generated/*.cpp")
add_library(x86bridge_abi STATIC ${x86b_generated} runtime/sdk_weak.cpp runtime/sdk_conv.cpp)
target_compile_features(x86bridge_abi PUBLIC cxx_std_17)
target_compile_definitions(x86bridge_abi PRIVATE ${x86b_sdk_defines})
target_include_directories(x86bridge_abi PUBLIC generated PRIVATE gen ${x86b_sdk_includes})
target_include_directories(x86bridge_abi SYSTEM PRIVATE /opt/homebrew/include /opt/homebrew/include/SDL2)
target_compile_options(x86bridge_abi PRIVATE -fsigned-char -fms-extensions -Wno-everything)
target_link_libraries(x86bridge_abi PUBLIC x86bridge_bridge_rt)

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
  add_dependencies(x86b_bridge_tests x86b_bt_guest)
  add_test(NAME x86bridge-bridge COMMAND x86b_bridge_tests "${bt_dir}")
  set_tests_properties(x86bridge-bridge PROPERTIES TIMEOUT 60)

  # Link check for the SDK adapters: every generated interface descriptor resolves.
  add_executable(x86b_bridge_link_check tests/link_check.cpp tests/sdk_link_stubs.cpp)
  target_compile_definitions(x86b_bridge_link_check PRIVATE ${x86b_sdk_defines})
  target_include_directories(x86b_bridge_link_check PRIVATE gen ${x86b_sdk_includes})
  target_include_directories(x86b_bridge_link_check SYSTEM PRIVATE /opt/homebrew/include /opt/homebrew/include/SDL2)
  target_compile_options(x86b_bridge_link_check PRIVATE -fsigned-char -fms-extensions -Wno-everything)
  target_link_libraries(x86b_bridge_link_check PRIVATE x86bridge_abi)
  add_test(NAME x86bridge-bridge-link COMMAND x86b_bridge_link_check)
endif()
