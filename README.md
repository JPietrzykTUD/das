# DAS

This repository contains the source code for the VLDB 2026 submission "DAS – Delta-Aware Sharing for Multi-Tenant Cloud Databases".
It provides the library code for encoding and on-the-fly decoding of columnar data in `./implementation/include`, as well as the benchmarking setup used for the evaluation chapter of the paper in `./implementation/benchmarks`.

## Building

The library and benchmarks can be built inside a reproducible containerized environment:

Open a shell inside the build container:
```bash
docker build --tag das_build_environment -f .devcontainer/Dockerfile .
docker run -it -v ./:/DAS/ das_build_environment /bin/bash
```

All consequent steps must be performed in this shell.

Inside the container, build the example binary and all benchmarks:
```bash
# simple example binary
just build
# benchmarks
just build-benchmarks
```

## Data Preparation

All benchmarks are based on a re-encoded subset of data from the [IMDB](https://doi.org/10.14778/2850583.2850594) and [STACK](https://doi.org/10.1145/3448016.3452838) datasets.
The prepared data columns are hosted on [Zenodo](https://zenodo.org/records/18922687) and can be downloaded using:

```bash
just prepare-datasets
```

## Running DAS

Test the example binary:
```bash
./build/example das_artifact/imdb__cast_info__role_id.bin
```

Run a benchmark:
```bash
./build/bin/benchmark/clang/vldb_3_combined_benchmark das_artifact/
# generates ./benchmark_3_combined_results_<timestamp>.json
```
