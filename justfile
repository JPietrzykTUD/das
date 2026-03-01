prepare-datasets:
    wget -O das_encoded_files.zip https://zenodo.org/api/records/18922687/files/das_encoded_files.zip/content
    unzip das_encoded_files.zip
    rm das_encoded_files.zip

build:
    cmake \
        -DCMAKE_BUILD_TYPE:STRING=Debug \
        -DCMAKE_EXPORT_COMPILE_COMMANDS:BOOL=TRUE \
        -DCMAKE_C_COMPILER:FILEPATH=/usr/bin/clang \
        -DCMAKE_CXX_COMPILER:FILEPATH=/usr/bin/clang++ \
        --no-warn-unused-cli \
        -S . \
        -B ./build \
        -G Ninja

    /usr/bin/cmake \
        --build ./build \
        --config Debug \
        -j \
        --target example --

build-benchmarks:
    cmake \
        -DCMAKE_BUILD_TYPE:STRING=Debug \
        -DCMAKE_EXPORT_COMPILE_COMMANDS:BOOL=TRUE \
        -DCMAKE_C_COMPILER:FILEPATH=/usr/bin/clang \
        -DCMAKE_CXX_COMPILER:FILEPATH=/usr/bin/clang++ \
        --no-warn-unused-cli \
        -S . \
        -B ./build \
        -G Ninja

    /usr/bin/cmake \
        --build ./build \
        --config Debug \
        -j \
        --target vldb_0_overhead_benchmark vldb_1_horizontal_processing_inf_chains_benchmark vldb_2_1_vertical_processing_threshold_benchmark vldb_2_3_vertical_processing_thread_count_benchmark vldb_3_combined_benchmark  --
