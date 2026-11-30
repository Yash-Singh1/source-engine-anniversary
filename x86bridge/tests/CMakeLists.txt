find_program(X86B_GUEST_CLANG NAMES clang HINTS /opt/homebrew/opt/llvm/bin REQUIRED)
find_program(X86B_GUEST_OBJCOPY NAMES llvm-objcopy HINTS /opt/homebrew/opt/llvm/bin REQUIRED)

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
target_link_libraries(x86b_core_tests PRIVATE x86bridge)
add_dependencies(x86b_core_tests x86b_guest_fixture)

add_test(NAME x86bridge-core COMMAND x86b_core_tests "${guest_blob}" core)
add_test(NAME x86bridge-null-fault COMMAND x86b_core_tests "${guest_blob}" fault)
add_test(NAME x86bridge-round-trip COMMAND x86b_core_tests "${guest_blob}" bench)

set_tests_properties(x86bridge-core x86bridge-null-fault x86bridge-round-trip PROPERTIES TIMEOUT 30)

get_filename_component(guest_llvm_bin "${X86B_GUEST_CLANG}" DIRECTORY)
find_program(X86B_GUEST_NM NAMES llvm-nm HINTS "${guest_llvm_bin}" REQUIRED)
find_program(X86B_GUEST_READOBJ NAMES llvm-readobj HINTS "${guest_llvm_bin}" REQUIRED)

set(bench_source "${PROJECT_SOURCE_DIR}/proto-guest")
set(bench_out "${CMAKE_CURRENT_BINARY_DIR}/kernel-bench")
set(bench_blob "${bench_out}/kernels.bin")
set(bench_headers "${bench_out}/concat.inc" "${bench_out}/kernel_offsets.h")
add_custom_command(
  OUTPUT "${bench_blob}" ${bench_headers}
  BYPRODUCTS "${bench_out}/kernels.obj" "${bench_out}/copy.obj"
  COMMAND bash "${bench_source}/build-bench-guest.sh" "${bench_out}"
          "${X86B_GUEST_CLANG}" "${X86B_GUEST_OBJCOPY}" "${X86B_GUEST_NM}" "${X86B_GUEST_READOBJ}"
  DEPENDS "${bench_source}/build-bench-guest.sh" "${bench_source}/kernels.cpp"
          "${bench_source}/kernels.h" "${PROJECT_SOURCE_DIR}/../mathlib/mathlib_base.cpp"
  VERBATIM
)

add_executable(x86b_kernel_bench "${bench_source}/benchmark.cpp" "${bench_source}/kernels.cpp" ${bench_headers})
target_compile_features(x86b_kernel_bench PRIVATE cxx_std_20)
target_compile_options(x86b_kernel_bench PRIVATE -Wall -Wextra -O3 -ffp-contract=off -fno-slp-vectorize)
target_include_directories(x86b_kernel_bench PRIVATE "${bench_out}")
target_link_libraries(x86b_kernel_bench PRIVATE x86bridge)

add_test(NAME x86bridge-kernels COMMAND x86b_kernel_bench "${bench_blob}")
set_tests_properties(x86bridge-kernels PROPERTIES TIMEOUT 30)

if(TARGET x86bridge_native_togl)
  add_executable(x86b_native_togl_tests native_togl.cpp)
  target_link_libraries(x86b_native_togl_tests PRIVATE x86bridge_native_togl x86bridge_platform)
  foreach(lib tier0 vstdlib)
    set_property(TARGET x86b_native_togl_tests APPEND PROPERTY BUILD_RPATH "${X86B_NATIVE_SOURCE_BUILD}/${lib}")
  endforeach()
  add_test(NAME x86bridge-native-togl COMMAND x86b_native_togl_tests)
  add_test(NAME x86bridge-native-togl-unbatched COMMAND x86b_native_togl_tests)
  set_tests_properties(x86bridge-native-togl PROPERTIES TIMEOUT 30
    ENVIRONMENT "SDL_VIDEODRIVER=offscreen;SDL_AUDIODRIVER=dummy;X86B_TOGL_BATCH=1")
  set_tests_properties(x86bridge-native-togl-unbatched PROPERTIES TIMEOUT 30
    ENVIRONMENT "SDL_VIDEODRIVER=offscreen;SDL_AUDIODRIVER=dummy;X86B_TOGL_BATCH=0")
endif()
