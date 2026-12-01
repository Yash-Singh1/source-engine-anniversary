cmake_minimum_required(VERSION 3.22)
set(CMAKE_OSX_ARCHITECTURES arm64 CACHE STRING "x86bridge host architecture")
set(CMAKE_OSX_DEPLOYMENT_TARGET 15.0 CACHE STRING "Minimum macOS version")
project(x86bridge LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR NOT CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
  message(FATAL_ERROR "x86bridge requires macOS arm64")
endif()
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(X86B_FEX_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty-fex" CACHE PATH "Pinned FEX checkout")
if(NOT EXISTS "${X86B_FEX_SOURCE}/FEXCore/CMakeLists.txt")
  message(FATAL_ERROR "FEX checkout missing. See core/NOTES.md.")
endif()

# Fixes to the pinned checkout, applied in place once (see core/NOTES.md).
foreach(patch fex-x32-guest-base-register.patch)
  set(patch "${CMAKE_CURRENT_SOURCE_DIR}/core/patches/${patch}")
  execute_process(COMMAND git -C "${X86B_FEX_SOURCE}" apply --reverse --check "${patch}"
                  RESULT_VARIABLE applied OUTPUT_QUIET ERROR_QUIET)
  if(NOT applied EQUAL 0)
    execute_process(COMMAND git -C "${X86B_FEX_SOURCE}" apply "${patch}" RESULT_VARIABLE failed)
    if(failed)
      message(FATAL_ERROR "Cannot apply ${patch} to ${X86B_FEX_SOURCE}")
    endif()
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${patch}")
endforeach()

# The Darwin FEX build assumes it owns the CMake source and binary roots.
include(ExternalProject)
set(fex_build "${CMAKE_CURRENT_BINARY_DIR}/fex")
set(fex_archives
  FEXCore/Source/libFEXCore.a
  FEXCore/Source/libFEXCore_Base.a
  FEXCore/Source/libJemallocDummy.a
  External/fmt/libfmt.a
  External/xxhash/cmake_unofficial/libxxhash.a
  External/cephes/libcephes_128bit.a
  External/SoftFloat-3e/libsoftfloat_3e.a
)
list(TRANSFORM fex_archives PREPEND "${fex_build}/")
ExternalProject_Add(x86b_fex
  SOURCE_DIR "${X86B_FEX_SOURCE}"
  BINARY_DIR "${fex_build}"
  CMAKE_ARGS
    -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}
    -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
    -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
    -DCMAKE_OSX_ARCHITECTURES=arm64
    -DCMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}
    -DCMAKE_DISABLE_FIND_PACKAGE_fmt=ON
    -DCMAKE_DISABLE_FIND_PACKAGE_xxhash=ON
    -DENABLE_LTO=OFF
    -DENABLE_FEX_ALLOCATOR=OFF
    -DENABLE_JEMALLOC_GLIBC_ALLOC=OFF
    -DBUILD_TESTING=OFF
    -DBUILD_FEXCONFIG=OFF
    -DENABLE_CCACHE=OFF
    -DENABLE_GDB_SYMBOLS=OFF
    -DENABLE_ASSERTIONS=OFF
    -DENABLE_OFFLINE_TELEMETRY=OFF
  BUILD_COMMAND "${CMAKE_COMMAND}" --build <BINARY_DIR> --target FEXCore FEXCore_Base JemallocDummy cephes_128bit softfloat_3e fmt xxhash
  BUILD_BYPRODUCTS ${fex_archives}
  # Let ninja in the FEX tree notice patched or updated sources.
  BUILD_ALWAYS ON
  INSTALL_COMMAND ""
)

add_subdirectory(core)
add_subdirectory(pe)
add_subdirectory(host)
add_subdirectory(platform)
add_subdirectory(runner)
set(X86B_NATIVE_SOURCE_BUILD "" CACHE PATH "Native arm64 Source build for the optional host togl renderer")
if(X86B_NATIVE_SOURCE_BUILD)
  add_subdirectory(togl)
endif()

option(X86B_BUILD_TESTS "Build standalone i386 guest and host tests" ON)
if(X86B_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    add_test(NAME runner_stage COMMAND Python3::Interpreter
             "${CMAKE_CURRENT_SOURCE_DIR}/runner/test_stage.py" "$<TARGET_FILE:x86bridge-run>")
  endif()
endif()

# Source interface adapters (generated) and their runtime; after tests/ for the guest toolchain.
add_subdirectory(bridge)
