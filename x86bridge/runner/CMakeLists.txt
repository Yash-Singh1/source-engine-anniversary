add_executable(x86bridge-run main.cpp stage.cpp)
target_compile_features(x86bridge-run PRIVATE cxx_std_20)
target_compile_options(x86bridge-run PRIVATE -Wall -Wextra -Wno-deprecated-declarations)
target_link_libraries(x86bridge-run PRIVATE x86bridge_pe x86bridge_platform x86bridge "-framework CoreFoundation")
# Installed in <game>/bin/x86bridge, it uses the tier0 and vstdlib of <game>/bin. A build
# tree has none there and falls through to the paths that togl/CMakeLists.txt appends.
set_property(TARGET x86bridge-run PROPERTY BUILD_RPATH "@executable_path/..")
set_target_properties(x86bridge-run PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
