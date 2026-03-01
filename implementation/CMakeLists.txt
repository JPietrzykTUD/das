find_package(Threads REQUIRED)

# set this to compile in and use perf in kernels
# add_definitions(-DINCLUDE_PERF)
FetchContent_Declare(
    perf-cpp-external
    GIT_REPOSITORY https://github.com/jmuehlig/perf-cpp
    GIT_TAG        v0.12.4
)

FetchContent_MakeAvailable(perf-cpp-external)
include_directories(${perf-cpp-external_SOURCE_DIR}/include)


# make verbose
set(CMAKE_VERBOSE_MAKEFILE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)


add_executable(example example.cpp)
set_target_properties(example PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
)
target_include_directories(example PRIVATE include)
set_target_properties(example PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/"
)
target_compile_options(example PRIVATE
    -O3
    -DNDEBUG
    -march=native
    -mtune=native
    -Wno-interference-size
    -fvisibility=hidden
    -fno-semantic-interposition        # GCC (ignored by Clang)
    -fno-plt                           # dynlink call indirection reduction (GCC)
    -ffunction-sections
    -fdata-sections
    ${LOG_LEVEL_STR}
)
target_link_options(example PRIVATE
    -Wl,--gc-sections
    -static-libstdc++
    -static-libgcc
)
target_link_libraries(example PRIVATE Threads::Threads nlohmann_json::nlohmann_json perf-cpp)


add_subdirectory(benchmarks)
