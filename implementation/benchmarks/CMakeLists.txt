
# make verbose
set(CMAKE_VERBOSE_MAKEFILE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

function(get_compiler_abbr OUT_VAR)
  set(id "${CMAKE_CXX_COMPILER_ID}")
  if(id STREQUAL "GNU")
    set(abbr "gcc")
  elseif(id STREQUAL "Clang")
    set(abbr "clang")
  elseif(id STREQUAL "AppleClang")
    set(abbr "clang")
  elseif(id STREQUAL "IntelLLVM")
    set(abbr "icx")
  elseif(id STREQUAL "Intel")
    set(abbr "icc")
  else()
    string(TOLOWER "${id}" abbr)
  endif()
  set(${OUT_VAR} "${abbr}" PARENT_SCOPE)
endfunction()


function(add_benchmark_target)
    set(oneValueArgs TARGET_NAME)
    set(multiValueArgs SRC_FILES INCLUDE_FOLDERS)
    cmake_parse_arguments(ARG "" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT ARG_TARGET_NAME)
        message(FATAL_ERROR "add_benchmark_target requires TARGET_NAME")
    endif()

    set(TARGET_NAME "${ARG_TARGET_NAME}_benchmark")
    add_executable(${TARGET_NAME} ${ARG_SRC_FILES})
    set_target_properties(${TARGET_NAME} PROPERTIES
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS NO
    )
    target_include_directories(${TARGET_NAME} PRIVATE
        ${ARG_INCLUDE_FOLDERS}
    )
    get_compiler_abbr(COMP_ABBR)
    set_target_properties(${TARGET_NAME} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/benchmark/${COMP_ABBR}"
    )
    target_compile_options(${TARGET_NAME} PRIVATE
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
    if(DEFINED LOG_LEVEL)
        message(STATUS "Setting log level to ${LOG_LEVEL} for target ${TARGET_NAME}")
        target_compile_definitions(${TARGET_NAME} PRIVATE "LOG_LEVEL=${LOG_LEVEL}")
    endif()
    set_property(TARGET ${TARGET_NAME} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    set_property(TARGET ${TARGET_NAME} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO TRUE)

    target_compile_definitions(${TARGET_NAME} PRIVATE
        CPU_L1D_BYTES=${CPU_L1D_BYTES}
        CPU_L2_BYTES=${CPU_L2_BYTES}
        CPU_L3_BYTES=${CPU_L3_BYTES}
    )
    target_link_options(${TARGET_NAME} PRIVATE
        -Wl,--gc-sections
        -static-libstdc++
        -static-libgcc
    )
    target_link_libraries(${TARGET_NAME} PRIVATE Threads::Threads nlohmann_json::nlohmann_json perf-cpp)

endfunction()

function(add_benchmark_perf_target)
    set(oneValueArgs TARGET_NAME)
    set(multiValueArgs SRC_FILES INCLUDE_FOLDERS)
    cmake_parse_arguments(ARG "" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT ARG_TARGET_NAME)
        message(FATAL_ERROR "add_benchmark_target requires TARGET_NAME")
    endif()

    set(TARGET_NAME "${ARG_TARGET_NAME}_benchmark_perf")
    add_executable(${TARGET_NAME} ${ARG_SRC_FILES})
    set_target_properties(${TARGET_NAME} PROPERTIES
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS NO
    )
    target_include_directories(${TARGET_NAME} PRIVATE
        ${ARG_INCLUDE_FOLDERS}
    )
    get_compiler_abbr(COMP_ABBR)
    set_target_properties(${TARGET_NAME} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/benchmark/${COMP_ABBR}"
    )
    target_compile_options(${TARGET_NAME} PRIVATE
        -O3
        -g
        -fno-omit-frame-pointer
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
    if(DEFINED LOG_LEVEL)
        message(STATUS "Setting log level to ${LOG_LEVEL} for target ${TARGET_NAME}")
        target_compile_definitions(${TARGET_NAME} PRIVATE "LOG_LEVEL=${LOG_LEVEL}")
    endif()
    set_property(TARGET ${TARGET_NAME} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    set_property(TARGET ${TARGET_NAME} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO TRUE)

    target_compile_definitions(${TARGET_NAME} PRIVATE
        CPU_L1D_BYTES=${CPU_L1D_BYTES}
        CPU_L2_BYTES=${CPU_L2_BYTES}
        CPU_L3_BYTES=${CPU_L3_BYTES}
    )

    target_link_options(${TARGET_NAME} PRIVATE
        -Wl,--gc-sections
    )
    target_link_libraries(${TARGET_NAME} PRIVATE Threads::Threads nlohmann_json::nlohmann_json)
endfunction()

function(add_benchmark_debug_target)
    set(oneValueArgs TARGET_NAME)
    set(multiValueArgs SRC_FILES INCLUDE_FOLDERS)
    cmake_parse_arguments(ARG "" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT ARG_TARGET_NAME)
        message(FATAL_ERROR "add_benchmark_debug_target requires TARGET_NAME")
    endif()

    set(TARGET_NAME "${ARG_TARGET_NAME}_benchmark_debug")
    add_executable(${TARGET_NAME} ${ARG_SRC_FILES})
    set_target_properties(${TARGET_NAME} PROPERTIES
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS NO
    )
    target_include_directories(${TARGET_NAME} PRIVATE
        ${ARG_INCLUDE_FOLDERS}
    )

    get_compiler_abbr(COMP_ABBR)
    set_target_properties(${TARGET_NAME} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/benchmark/${COMP_ABBR}"
    )

    target_compile_options(${TARGET_NAME} PRIVATE
        -O0
        -g
        -fno-omit-frame-pointer
        -DLOG_LEVEL=2
        -DDEBUG
        # -ULOG_LEVEL
        -DDEBUG_DEADLOCK=1
        -march=native
        -Wno-interference-size
        ${LOG_LEVEL_STR}
    )
    if(DEFINED LOG_LEVEL)
        message(STATUS "Setting log level to ${LOG_LEVEL} for target ${TARGET_NAME}")
        target_compile_definitions(${TARGET_NAME} PRIVATE "LOG_LEVEL=${LOG_LEVEL}")
    endif()
    target_compile_definitions(${TARGET_NAME} PRIVATE
        CPU_L1D_BYTES=${CPU_L1D_BYTES}
        CPU_L2_BYTES=${CPU_L2_BYTES}
        CPU_L3_BYTES=${CPU_L3_BYTES}
    )

    target_link_libraries(${TARGET_NAME} PRIVATE Threads::Threads nlohmann_json::nlohmann_json perf-cpp)
endfunction()

function(add_benchmark_inspection_threads_target)
    set(oneValueArgs TARGET_NAME)
    set(multiValueArgs SRC_FILES INCLUDE_FOLDERS)
    cmake_parse_arguments(ARG "" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT ARG_TARGET_NAME)
        message(FATAL_ERROR "add_benchmark_inspection_threads_target requires TARGET_NAME")
    endif()

    set(TARGET_NAME "${ARG_TARGET_NAME}_inspect_threads")
    add_executable(${TARGET_NAME} ${ARG_SRC_FILES})
    set_target_properties(${TARGET_NAME} PROPERTIES
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS NO
    )
    target_include_directories(${TARGET_NAME} PRIVATE
        ${ARG_INCLUDE_FOLDERS}
    )

    get_compiler_abbr(COMP_ABBR)
    set_target_properties(${TARGET_NAME} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/benchmark/${COMP_ABBR}"
    )

    target_compile_options(${TARGET_NAME} PRIVATE
        -O1
        -g
        -fno-omit-frame-pointer
        -fsanitize=thread,undefined
        -mavx512f
        -march=native
        -Wno-interference-size
        ${LOG_LEVEL_STR}
    )
    target_link_options(${TARGET_NAME} PRIVATE
        -fsanitize=thread,undefined
    )
    if(DEFINED LOG_LEVEL)
        message(STATUS "Setting log level to ${LOG_LEVEL} for target ${TARGET_NAME}")
        target_compile_definitions(${TARGET_NAME} PRIVATE "LOG_LEVEL=${LOG_LEVEL}")
    endif()
    set_property(TARGET ${TARGET_NAME} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    set_property(TARGET ${TARGET_NAME} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO TRUE)

    target_compile_definitions(${TARGET_NAME} PRIVATE
        CPU_L1D_BYTES=${CPU_L1D_BYTES}
        CPU_L2_BYTES=${CPU_L2_BYTES}
        CPU_L3_BYTES=${CPU_L3_BYTES}
    )

    target_link_libraries(${TARGET_NAME} PRIVATE Threads::Threads nlohmann_json::nlohmann_json)
endfunction()


function(add_benchmark_inspection_address_target)
    set(oneValueArgs TARGET_NAME)
    set(multiValueArgs SRC_FILES INCLUDE_FOLDERS)
    cmake_parse_arguments(ARG "" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if (NOT ARG_TARGET_NAME)
        message(FATAL_ERROR "add_benchmark_inspection_address_target requires TARGET_NAME")
    endif()

    set(TARGET_NAME "${ARG_TARGET_NAME}_inspect_address")
    add_executable(${TARGET_NAME} ${ARG_SRC_FILES})
    set_target_properties(${TARGET_NAME} PROPERTIES
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS NO
    )
    target_include_directories(${TARGET_NAME} PRIVATE
        ${ARG_INCLUDE_FOLDERS}
    )

    get_compiler_abbr(COMP_ABBR)
    set_target_properties(${TARGET_NAME} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/benchmark/${COMP_ABBR}"
    )

    target_compile_options(${TARGET_NAME} PRIVATE
        -O1
        -g
        -fno-omit-frame-pointer
        -fsanitize=address,undefined
        -mavx512f
        -march=native
        -Wno-interference-size
        ${LOG_LEVEL_STR}
    )
    target_link_options(${TARGET_NAME} PRIVATE
        -fsanitize=address,undefined
    )
    if(DEFINED LOG_LEVEL)
        message(STATUS "Setting log level to ${LOG_LEVEL} for target ${TARGET_NAME}")
        target_compile_definitions(${TARGET_NAME} PRIVATE "LOG_LEVEL=${LOG_LEVEL}")
    endif()
    set_property(TARGET ${TARGET_NAME} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    set_property(TARGET ${TARGET_NAME} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO TRUE)
    target_compile_definitions(${TARGET_NAME} PRIVATE
        CPU_L1D_BYTES=${CPU_L1D_BYTES}
        CPU_L2_BYTES=${CPU_L2_BYTES}
        CPU_L3_BYTES=${CPU_L3_BYTES}
    )
    target_link_libraries(${TARGET_NAME} PRIVATE Threads::Threads nlohmann_json::nlohmann_json)
endfunction()


add_benchmark_target(
    TARGET_NAME vldb_0_overhead
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/vldb/0_overhead.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
add_benchmark_debug_target(
    TARGET_NAME vldb_0_overhead
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/vldb/0_overhead.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

add_benchmark_target(
    TARGET_NAME vldb_1_horizontal_processing_inf_chains
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/vldb/1_horizontal_processing.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
add_benchmark_debug_target(
    TARGET_NAME vldb_1_horizontal_processing_inf_chains
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/vldb/1_horizontal_processing.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

add_benchmark_target(
    TARGET_NAME vldb_2_1_vertical_processing_threshold
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/vldb/2_1_vertical_processing_threshold.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
add_benchmark_debug_target(
    TARGET_NAME vldb_2_1_vertical_processing_threshold
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/vldb/2_1_vertical_processing_threshold.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
add_benchmark_target(
    TARGET_NAME vldb_2_2_vertical_processing_chain_lengths
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/vldb/2_2_vertical_processing_chain_lengths.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
add_benchmark_debug_target(
    TARGET_NAME vldb_2_2_vertical_processing_chain_lengths
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/vldb/2_2_vertical_processing_chain_lengths.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
add_benchmark_target(
    TARGET_NAME vldb_2_3_vertical_processing_thread_count
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/vldb/2_3_vertical_processing_thread_count.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
add_benchmark_debug_target(
    TARGET_NAME vldb_2_3_vertical_processing_thread_count
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/vldb/2_3_vertical_processing_thread_count.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

add_benchmark_target(
    TARGET_NAME vldb_3_combined
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/vldb/3_combined.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
add_benchmark_debug_target(
    TARGET_NAME vldb_3_combined
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/vldb/3_combined.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

add_benchmark_target(
    TARGET_NAME analysis
    SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/analyze/data_analysis.cpp
    INCLUDE_FOLDERS ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
