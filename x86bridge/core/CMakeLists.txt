add_library(x86bridge STATIC x86bridge.cpp darwin.cpp memory.cpp profile.cpp crashlog.cpp)
add_dependencies(x86bridge x86b_fex)
target_compile_features(x86bridge PRIVATE cxx_std_20)
target_compile_options(x86bridge PRIVATE -Wall -Wextra -fno-strict-aliasing)
target_include_directories(x86bridge PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_include_directories(x86bridge SYSTEM PRIVATE
  "${X86B_FEX_SOURCE}/FEXCore/include"
  "${X86B_FEX_SOURCE}/FEXHeaderUtils"
  "${X86B_FEX_SOURCE}/CodeEmitter"
  "${X86B_FEX_SOURCE}/External/fmt/include"
  "${X86B_FEX_SOURCE}/External/SoftFloat-3e/include"
  "${X86B_FEX_SOURCE}/External/unordered_dense/include"
  "${fex_build}/include"
  "${fex_build}/generated"
)
# FEX public headers contain build-dependent layouts.
target_compile_definitions(x86bridge PRIVATE
  ARCHITECTURE_arm64=1 FEX_DARWIN=1 FEX_DISABLE_TELEMETRY=1 JIT_ARM64 _LARGEFILE64_SOURCE
  FEX_HAS_PRESERVE_ALL_ATTR=1 "FEX_PRESERVE_ALL_ATTR=__attribute__((preserve_all))"
  FEXCORE_HAS_PRESERVE_ALL_ATTR=1 "FEXCORE_PRESERVE_ALL_ATTR=__attribute__((preserve_all))"
)
target_link_libraries(x86bridge PRIVATE ${fex_archives})
