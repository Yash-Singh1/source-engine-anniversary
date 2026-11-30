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
