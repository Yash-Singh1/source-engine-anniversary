# libx86bridge_host.dylib: the bridge inside the native engine process. tier0 loads
# it from its own directory the first time a mod's bin holds a PE32 game DLL.
add_library(x86bridge_host SHARED host.cpp)
target_compile_features(x86bridge_host PRIVATE cxx_std_20)
target_compile_options(x86bridge_host PRIVATE -Wall -Wextra -fvisibility=hidden)
target_include_directories(x86bridge_host PUBLIC .)
target_link_libraries(x86bridge_host PRIVATE x86bridge_pe x86bridge)
# Export the bridge's C API (x86bh_*, the core's x86b_* and the loader's
# x86bp_*) for the adapters linked into the engine; FEX and fmt stay private.
target_link_options(x86bridge_host PRIVATE "LINKER:-exported_symbol,_x86b*")
set_target_properties(x86bridge_host PROPERTIES
  OUTPUT_NAME x86bridge_host
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
  INSTALL_NAME_DIR "@rpath")
