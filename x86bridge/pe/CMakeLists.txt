add_library(x86bridge_pe STATIC module.cpp builtin.cpp source.cpp steam.cpp)
target_compile_features(x86bridge_pe PUBLIC cxx_std_20)
target_include_directories(x86bridge_pe PUBLIC . ../include)
target_link_libraries(x86bridge_pe PUBLIC x86bridge x86bwine)
