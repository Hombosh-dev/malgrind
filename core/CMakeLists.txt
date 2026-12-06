add_library(malgrind_core src/profiler.cpp src/command.cpp src/events.cpp src/leakscan.cpp)
target_include_directories(malgrind_core PUBLIC include)
target_compile_features(malgrind_core PUBLIC cxx_std_20)

malgrind_add_test(core tests/test_core.cpp)
target_link_libraries(test_core PRIVATE malgrind_core)

add_executable(bench_leakscan tests/bench_leakscan.cpp)
target_link_libraries(bench_leakscan PRIVATE malgrind_core)
target_compile_options(bench_leakscan PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-O2> $<$<CXX_COMPILER_ID:MSVC>:/O2>)
