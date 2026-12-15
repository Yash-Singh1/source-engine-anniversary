add_library(x86bridge_pe STATIC module.cpp builtin.cpp source.cpp steamclient.cpp)
target_compile_features(x86bridge_pe PUBLIC cxx_std_20)
target_include_directories(x86bridge_pe PUBLIC . ../include)
target_link_libraries(x86bridge_pe PUBLIC x86bridge x86bwine)

# The prefix template in x86bwine/prefix (prefix.cpp), which a new prefix starts as.
add_executable(x86b_make_prefix prefix.cpp)
target_link_libraries(x86b_make_prefix PRIVATE x86bridge_pe)
set(prefix_dir "${X86B_WINE_DIR}/prefix")
add_custom_command(OUTPUT "${prefix_dir}/system.reg"
  COMMAND "${CMAKE_COMMAND}" -E rm -rf "${prefix_dir}.new" "${prefix_dir}"
  COMMAND "${CMAKE_COMMAND}" -E env WINEDEBUG=fixme-all $<TARGET_FILE:x86b_make_prefix> "${X86B_HOST_EXE}" "${X86B_WINE_BUILD}/loader/wine.inf"
          "${PROJECT_SOURCE_DIR}/wine/prefix.inf" "${prefix_dir}.new"
  COMMAND "${CMAKE_COMMAND}" -E env "WINEPREFIX=${prefix_dir}.new" "${X86B_WINE_DIR}/bin/wineserver" -w
  COMMAND "${CMAKE_COMMAND}" -E rename "${prefix_dir}.new" "${prefix_dir}"
  DEPENDS x86b_make_prefix "${X86B_HOST_EXE}" "${PROJECT_SOURCE_DIR}/wine/prefix.inf"
          "${PROJECT_SOURCE_DIR}/wine/runtime.list"
          "${X86B_WINE_DIR}/lib/wine/aarch64-unix/ntdll.so"
  VERBATIM)
add_custom_target(x86b_wine_prefix ALL DEPENDS "${prefix_dir}/system.reg")
