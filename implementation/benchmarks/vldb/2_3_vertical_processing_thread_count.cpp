#include <span>
#include <filesystem>
#include <iostream>
#include <array>
#include <chrono>
#include <nlohmann/json.hpp>
#include <vector>
#include "memory/column.hpp"
#include <perfcpp/event_provider.h>
#include <algorithm>
#include <unistd.h>
#include <regex>
#include <random>
#include <print>

#include "benchmark/benchmark.hpp"
#include "benchmark/consumers.hpp"
#include "transform/dedup/delta/reduplication_buffer.hpp"
#include "transform/dedup/delta/reduplication_planner.hpp"
#include "transform/dedup/delta/reduplication_worker.hpp"
#include "transform/dedup/delta/reduplication_iterator.hpp"
#include "transform/dedup/planner/cost_model.hpp"


#include "transform/dedup/planner/planner_types.hpp"
#include "transform/dedup/planner/planner.hpp"
#include "transform/dedup/memory/delta_column.hpp"
#include "transform/dedup/delta/encode.hpp"

#include "benchmark/benchmark.hpp"

#include <sched.h>

#define CHUNKSIZE_IN_BYTES 4096

template <class S>
concept HasGetSpan = requires(const S& s) { { s.get_span() }; };

template <HasGetSpan S>
auto to_span(const S& s) -> decltype(s.get_span()) { return s.get_span(); }

template <class T>
std::span<const T> to_span(std::span<const T> s) { return s; }

// Wrap-or-move into DevourableSpan<ValueT>
template <class ValueT, class U>
static inline DevourableSpan<ValueT, reduplication::SlotMetaData> to_consumable(U&& u) noexcept{
    using span_t = DevourableSpan<ValueT, reduplication::SlotMetaData>;
    using UU = std::remove_cvref_t<U>;
    if constexpr (std::is_same_v<UU, span_t>) {
        static_assert(!std::is_const_v<std::remove_reference_t<U>>,
                      "Iterator must yield a movable (non-const) DevourableSpan<T>.");
        return std::move(u);                   // move from iterator element
    } else {
        return span_t(to_span(std::forward<U>(u))); // wrap raw span-like
    }
}

void insert_flattened(nlohmann::json& target,
                      const nlohmann::json& source,
                      const std::string& prefix,
                      char path_separator = '.')  // or keep '/' if you prefer
{
    nlohmann::json flat = source.flatten(); // keys are JSON pointers like "/foo/bar"
    for (auto& [k, v] : flat.items())
    {
        // k is something like "/foo/bar"
        // drop the leading '/'
        std::string key_path = (k.size() > 0 && k[0] == '/') ? k.substr(1) : k;

        // replace '/' with custom separator if desired
        if (path_separator != '/')
        {
            std::replace(key_path.begin(), key_path.end(), '/', path_separator);
        }

        // build final key: prefix + key_path
        std::string final_key = prefix + key_path;

        // insert into target
        target[final_key] = v;
    }
}


template<class T, template<class...> class U>
inline constexpr bool is_instance_of_v = std::false_type{};

template<template<class...> class U, class... Vs>
inline constexpr bool is_instance_of_v<U<Vs...>,U> = std::true_type{};

// N_TENANTS x chunk_count vector of delta counts
// find which tenant is the best base chunk for each chunk position
std::vector<std::vector<uint32_t>> generate_tenant_delta_counts(const std::vector<Column<CHUNKSIZE_IN_BYTES>>& tenant_columns) {

    assert(!tenant_columns.empty());
    assert(tenant_columns[0].num_chunks() != 0);
    std::vector<std::vector<uint32_t>> tenant_delta_counts (tenant_columns.size(),
        std::vector<uint32_t>(tenant_columns[0].num_chunks(), 0u));

    for (const size_t chunk_id: std::views::iota(0uz, tenant_columns[0].num_chunks())) {
        for(const size_t base_tenant_id: std::views::iota(0uz, tenant_columns.size())) {
            for(const size_t compare_tenant_id: std::views::iota(base_tenant_id + 1, tenant_columns.size())) {
                auto const& base_chunk = tenant_columns[base_tenant_id].chunk_as_span<uint64_t const>(chunk_id);
                auto const& compare_chunk = tenant_columns[compare_tenant_id].chunk_as_span<uint64_t const>(chunk_id);

                uint32_t delta_count = 0;
                for (auto const [l,r]:  std::views::zip(base_chunk, compare_chunk)) {
                    if (l != r) { ++delta_count; }
                }
                tenant_delta_counts[base_tenant_id][chunk_id] += delta_count;
                tenant_delta_counts[compare_tenant_id][chunk_id] += delta_count;
            }
        }
    }
    return tenant_delta_counts;
}

// for each chunk, select the tenant with the lowest delta count as best base
std::vector<size_t> select_best_tenant_per_chunk(const std::vector<std::vector<uint32_t>>& delta_distances_per_tenant_chunk) {
    assert(!delta_distances_per_tenant_chunk.empty());

    std::vector<size_t> best_tenant_per_chunk;
    const size_t chunk_count = delta_distances_per_tenant_chunk[0].size();
    for(const size_t chunk_id: std::views::iota(0uz, chunk_count)) {

        uint32_t min_val = std::numeric_limits<uint32_t>::max();
        size_t best_tenant_id = 0;
        for (const auto& [tenant_id, column]: delta_distances_per_tenant_chunk | std::views::enumerate) {
            const uint32_t val = column[chunk_id];
            if (val < min_val) {
                min_val = val;
                best_tenant_id = tenant_id;
            }
        }
        best_tenant_per_chunk.push_back(best_tenant_id);
    }
    return best_tenant_per_chunk;
}

// move best chunks into consolidated column temporarily for planning,
// other chunks are moved out temporarily
std::tuple<Column<CHUNKSIZE_IN_BYTES>, std::vector<std::unordered_map<size_t, typename Column<CHUNKSIZE_IN_BYTES>::chunk_t>>> consolidate_tenant_columns(
    std::vector<Column<CHUNKSIZE_IN_BYTES>>&& tenant_columns, const std::vector<size_t>& best_tenant_per_chunk) {

    Column<CHUNKSIZE_IN_BYTES> consolidated_column(tenant_columns[0].size_bytes());
    std::vector<std::unordered_map<size_t, typename Column<CHUNKSIZE_IN_BYTES>::chunk_t>> displaced_chunks_per_tenant{tenant_columns.size()};

    for (const size_t tenant_id: std::views::iota(0uz, tenant_columns.size())) {

        for (const size_t chunk_id: std::views::iota(0uz, tenant_columns[tenant_id].num_chunks())) {
            if (best_tenant_per_chunk[chunk_id] == tenant_id) {
                // move best chunk into consolidated column
                consolidated_column._chunks[chunk_id] = std::move(tenant_columns[tenant_id]._chunks[chunk_id]);
            } else {
                // move out displaced chunk
                displaced_chunks_per_tenant[tenant_id].emplace(chunk_id, std::move(tenant_columns[tenant_id]._chunks[chunk_id]));
            }
        }
        tenant_columns[tenant_id]._chunks.clear(); // all chunks moved out
    }
    return {std::move(consolidated_column), std::move(displaced_chunks_per_tenant)};
}


template <typename KernelT>
nlohmann::json measure_raw(Column<CHUNKSIZE_IN_BYTES> & column, KernelT & kernel,
    auto const start_time, const std::string_view log_prefix , size_t tenant_id){

    nlohmann::json measurement;

    std::jthread thread{[&](std::stop_token st){

        const auto single_measurement_start_time = std::chrono::system_clock::now();

        std::array<char, 4> spinner = {'|', '/', '-', '\\'};
        double throughput{};
        size_t memory_usage_bytes{};
        double memory_integral{};
        { // RAW data
            #ifdef INCLUDE_PERF
            auto consumer_event_count = perf::MultiThreadEventCounter{counter_definitions, 1/*consumer_thread_count*/};
            consumer_event_count.add(PERF_METRICS);
            #endif
            Measurement<> mr;
            bool stable = false;
            bool skip_perf = false;
            while(!stable && !st.stop_requested()) {
                kernel.reset();
                auto const iteration = mr.count();
                std::cout << log_prefix << ", " << kernel.fn_name() << " [" << spinner[iteration % spinner.size()] << "] Measuring... (samples: " << iteration
                << "). Throughput: " << throughput << " GB/s" << ". Memory: " << memory_usage_bytes << " bytes" << ". Memory Integral: " << memory_integral << " MB*s" << std::flush;
                #ifdef INCLUDE_PERF
                try {
                    if(!skip_perf) consumer_event_count.start(0);
                } catch (...) {
                    skip_perf = true;
                }
                #endif
                auto start = std::chrono::high_resolution_clock::now();
                for (auto current_span: column.template spans<uint64_t const>()) {
                    kernel.consume_span(to_consumable<uint64_t const>(current_span));
                }
                auto end = std::chrono::high_resolution_clock::now();
                #ifdef INCLUDE_PERF
                try {
                    if(!skip_perf) consumer_event_count.stop(0);
                } catch (...) {
                    skip_perf = true;
                }
                #endif
                stable = mr.add_measurement(end - start);
                {
                    ScopedCoutSilencer silence;

                    if constexpr (std::is_same_v<typename KernelT::ret_t, uint64_t>) {
                        // xor
                        std::cout << kernel.get_result() << std::endl;
                    } else {
                        // log1p, sqrtN, hashprobe
                        double max_val = std::numeric_limits<double>::lowest();
                        for (auto v : kernel.get_result()) {
                            if (v > max_val) {
                                max_val = v;
                            }
                        }
                        std::cout << max_val << std::endl;
                    }
                }
                throughput = (static_cast<double>(column.physical_size_bytes()) / 1'000'000'000.0) / (mr.median_ms() / 1'000.0); // GB/s
                memory_usage_bytes = column.physical_size_bytes() ;
                memory_integral = (static_cast<double>(memory_usage_bytes) / 1'000'000.0) * (mr.median_ms() / 1000.0); // MB*s
            }
            #ifdef INCLUDE_PERF
            auto consumer_perf_results = skip_perf ? perf::CounterResult{} : consumer_event_count.result();
            #endif
            measurement = nlohmann::json{
                {"start_time", std::format("{:%Y-%m-%d %H:%M}", start_time)},
                {"this_measurement_start_time", std::format("{:%Y-%m-%d %H:%M}", std::chrono::zoned_time{std::chrono::current_zone(), single_measurement_start_time})},
                {"max_distance", 0},
                {"benchmark", kernel.fn_name()},
                {"mode", "raw"},
                {"memory_usage_column_bytes", column.physical_size_bytes()},
                {"memory_usage_deduplication_bytes", 0},
                {"throughput_gbps", throughput},
                {"memory_usage_bytes", memory_usage_bytes},
                {"memory_integral_mb_X_s", memory_integral},
                {"deduplication_threshold", 0.0},
                {"measurements", mr.to_json(true)},
                #ifdef INCLUDE_PERF
                {"consumer_event_counts", nlohmann::json(std::unordered_map(consumer_perf_results.begin(), consumer_perf_results.end()))},
                {"consumer_skipped_perf", skip_perf},
                #endif
                {"redup_cache_slots_count", 0},
                {"redup_tenant_slots_count", 0},
                {"tenant_id", tenant_id},
                {"tenant_empty_delta_count", 0},
                {"reduplication_worker", 0}
            };
            std::cout << std::endl;
            return measurement;
        }
    }};

    thread.join();
    return measurement;
}

template <typename KernelT, typename decode_iterator_type>
nlohmann::json measure_dedup(
    Column<CHUNKSIZE_IN_BYTES> & column,
    KernelT & kernel,
    auto& execution_planner, auto& buffer_cache, auto& producer_thread_pool,
    auto& encoded_column, size_t tenant_id,
    auto const start_time, const std::string_view log_prefix
){

    nlohmann::json measurement;

    size_t iterator_physical_size =  execution_planner.physical_size_bytes() + buffer_cache.physical_size_bytes();

    std::jthread thread{[&](std::stop_token st){

        const auto single_measurement_start_time = std::chrono::system_clock::now();

        std::array<char, 4> spinner = {'|', '/', '-', '\\'};

        #ifdef INCLUDE_PERF
        auto producer_event_counters = perf::MultiThreadEventCounter{counter_definitions, static_cast<uint16_t>(producer_thread_pool.nworkers())/*producer_thread_count*/};
        auto consumer_event_counters = perf::MultiThreadEventCounter{counter_definitions, 1/*consumer_thread_count*/};
        producer_event_counters.add(PERF_METRICS);
        consumer_event_counters.add(PERF_METRICS);
        #endif

        double throughput{};
        size_t memory_usage_bytes{};
        double memory_integral{};

        Measurement<> mr;
        bool stable = false;
        bool first_run = true;
        bool skip_perf = false;
        while(!stable && !st.stop_requested()) {
            buffer_cache.reset();
            auto decode_iterator = encoded_column.template decode_range_v3<
                decltype(execution_planner),
                decltype(buffer_cache),
                decltype(producer_thread_pool),
                decode_iterator_type>
                (execution_planner, buffer_cache, producer_thread_pool, tenant_id
                    #ifdef INCLUDE_PERF
                    , &producer_event_counters
                    #endif
                );
            kernel.reset();
            auto const iteration = mr.count();
            std::cout << log_prefix << kernel.fn_name() << " [" << spinner[iteration % spinner.size()] << "] Measuring... (samples: " << iteration
            << "). Throughput: " << throughput << " GB/s" << ". Memory: " << memory_usage_bytes << " bytes" << ". Memory Integral: " << memory_integral << " MB*s" << std::flush;

            #ifdef INCLUDE_PERF
            try {
                if(!skip_perf) consumer_event_counters.start(0);
            } catch (...) {
                skip_perf = true;
            }
            #endif
            auto start = std::chrono::high_resolution_clock::now();
            for (auto current_span: decode_iterator) {
                kernel.consume_span(to_consumable<uint64_t const>(current_span));
            }
            auto end = std::chrono::high_resolution_clock::now();
            #ifdef INCLUDE_PERF
            try {
                if(!skip_perf) consumer_event_counters.stop(0);
            } catch (...) {
                skip_perf = true;
            }
            #endif
            stable = mr.add_measurement(end - start);
            {
                ScopedCoutSilencer silence;
                if constexpr (std::is_same_v<typename KernelT::ret_t, uint64_t>) {
                    // xor
                    std::cout << kernel.get_result() << std::endl;
                } else {
                    // log1p, sqrtN, hashprobe
                    double max_val = std::numeric_limits<double>::lowest();
                    for (auto v : kernel.get_result()) {
                        if (v > max_val) {
                            max_val = v;
                        }
                    }
                    std::cout << max_val << std::endl;
                }
            }
            throughput = (static_cast<double>(column.physical_size_bytes()) / 1'000'000'000.0) / (mr.median_ms() / 1'000.0); // GB/s
            memory_usage_bytes = encoded_column.physical_size_bytes() + iterator_physical_size;
            memory_integral = (static_cast<double>(memory_usage_bytes) / 1'000'000.0) * (mr.median_ms() / 1000.0); // MB*s
        }

        #ifdef INCLUDE_PERF
        auto producer_result = producer_thread_pool.skip_perf() ? perf::CounterResult{} : producer_event_counters.result();
        auto consumer_result = skip_perf ? perf::CounterResult{} : consumer_event_counters.result();
        #endif
        measurement = nlohmann::json{
            {"start_time", std::format("{:%Y-%m-%d %H:%M}", start_time)},
            {"this_measurement_start_time", std::format("{:%Y-%m-%d %H:%M}", std::chrono::zoned_time{std::chrono::current_zone(), single_measurement_start_time})},
            {"benchmark", kernel.fn_name()},
            {"mode", "deduplicated_dynamic_cache"},
            {"memory_usage_column_bytes", encoded_column.physical_size_bytes()},
            {"memory_usage_deduplication_bytes", iterator_physical_size},
            {"throughput_gbps", throughput},
            {"memory_usage_bytes", memory_usage_bytes},
            {"memory_integral_mb_X_s", memory_integral},
            {"measurements", mr.to_json(true)},
            #ifdef INCLUDE_PERF
            {"producer_event_counts", nlohmann::json(std::unordered_map(producer_result.begin(), producer_result.end()))},
            {"consumer_event_counts", nlohmann::json(std::unordered_map(consumer_result.begin(), consumer_result.end()))},
            {"producer_skipped_perf", producer_thread_pool.skip_perf()},
            {"consumer_skipped_perf", skip_perf},
            #endif
            {"redup_cache_slots_count", buffer_cache.slots_count()},
            {"redup_tenant_slots_count", buffer_cache.tenant_slots_count()},
            {"tenant_id", tenant_id},
            {"tenant_empty_delta_count", execution_planner.chunk_position_map_size()},
            {"reduplication_worker", producer_thread_pool.nworkers()}
        };
        std::cout << std::endl;
    }};

    thread.join();
    return measurement;
}

const auto relative_data_files = std::vector<std::filesystem::path>{
    std::filesystem::path{"imdb__movie_info__note.bin"},
    std::filesystem::path{"imdb__title__imdb_index.bin"},
    std::filesystem::path{"imdb__cast_info__role_id.bin"},
    std::filesystem::path{"stack__comment__site_id.bin"},
    std::filesystem::path{"stack__answer__site_id.bin"}
};
const size_t count_configs = relative_data_files.size() * 3 * 8 * 2;
size_t config_i = 0;

void measure(auto const start_time, std::filesystem::path const & binary_data_path, auto & measurements, auto & result_filename) {

    auto column = Column<CHUNKSIZE_IN_BYTES>::create_from_file(binary_data_path, std::align_val_t{64});

    auto const filename = binary_data_path.filename().string();
    auto re = std::regex{"__"};
    std::sregex_token_iterator first{filename.begin(), filename.end(), re, -1}, last;
    std::vector<std::string> tokens{first, last};

    auto const column_name = tokens[2].substr(0, tokens[2].size() - 4);
    auto const table_name = tokens[1];
    auto const database_name = tokens[0];
    auto const fqnd_name = database_name + "." + table_name + "." + column_name;

    auto log_prefix = std::format("\r[{}/{}] - {}: raw data ({} values)",
        config_i, count_configs, fqnd_name, column.size_bytes() / sizeof(uint64_t));


    const auto config_json = nlohmann::json{{"data_file", fqnd_name}};

    const size_t N_TENANTS = 1;
    std::vector<Arena> tenant_arenas;
    tenant_arenas.resize(N_TENANTS);
    std::vector<Column<CHUNKSIZE_IN_BYTES>> tenant_columns;
    for(size_t tenant_id = 0; tenant_id < N_TENANTS; ++tenant_id) {
        tenant_columns.emplace_back(Column<CHUNKSIZE_IN_BYTES>::deep_copy_with_arena(column, tenant_arenas[tenant_id]));
    }

    std::vector<typename AggregationXOR<uint64_t>::ret_t> reference_results_xor;
    std::vector<std::pair<std::unique_ptr<double[]>, std::span<double>>> reference_sinks_convert;
    std::vector<std::pair<std::unique_ptr<JoinResultEntry<size_t>[]>, std::span<JoinResultEntry<size_t>>>> reference_sinks_probe;
    std::vector<std::unordered_map<uint64_t, size_t>> value_to_index_maps;

    // not actually doing anything with tenants but since N_TENANTS=1 this is equal to just doing vertical processing
    for(auto& tenant_column: tenant_columns) {
        typename AggregationXOR<uint64_t>::ret_t reference_result_xor{};
        { // xor raw
            AggregationXOR<uint64_t> xor_kernel{};

            auto result = measure_raw(tenant_column, xor_kernel, start_time, log_prefix, 0 /*tenant-id*/);
            result.update(config_json);
            measurements.push_back(result);
            reference_result_xor = xor_kernel.get_result();
        }
        auto convert_reference_sink = std::make_unique_for_overwrite<double[]>(tenant_column.size_bytes() / sizeof(uint64_t));
        auto convert_reference_sink_span = std::span<double>(convert_reference_sink.get(), tenant_column.size_bytes() / sizeof(uint64_t));
        { // log1p raw
            ConvertLog1P<double> log1p_kernel(convert_reference_sink_span);
            auto result = measure_raw(tenant_column, log1p_kernel, start_time, log_prefix, 0 /*tenant-id*/);
            result.update(config_json);
            measurements.push_back(result);
        }
        auto probe_result_reference_sink = std::make_unique_for_overwrite<JoinResultEntry<size_t>[]>(tenant_column.size_bytes() / sizeof(uint64_t));
        auto probe_result_reference_sink_span = std::span<JoinResultEntry<size_t>>(probe_result_reference_sink.get(), tenant_column.size_bytes() / sizeof(uint64_t));
        std::unordered_map<uint64_t, size_t> value_to_index_map;
        /*
        get a sample of unique values in the column to build the hashmap which is cache-resident (100000 entries)
        */
        {
            size_t idx = 0;
            size_t max_samples = 100000;
            size_t entries = 0;
            for (auto current_span: tenant_column.template spans<uint64_t const>()) {
                for (auto v : current_span) {
                    if (!value_to_index_map.contains(v)) {
                        value_to_index_map.emplace(v, idx);
                        ++entries;
                    }
                    if (entries >= max_samples) {
                        break;
                    }
                    ++idx;
                }
                if (entries >= max_samples) {
                    break;
                }
            }
        }
        const size_t unique_value_count = value_to_index_map.size();
        { // hash probe raw
            HashProber<decltype(value_to_index_map)> hash_kernel(value_to_index_map, probe_result_reference_sink_span);
            auto result = measure_raw(tenant_column, hash_kernel, start_time, log_prefix, 0 /*tenant-id*/);
            result.update(config_json);
            measurements.push_back(result);
        }
        reference_results_xor.push_back(reference_result_xor);
        reference_sinks_convert.push_back(std::make_pair(std::move(convert_reference_sink), std::move(convert_reference_sink_span)));
        reference_sinks_probe.push_back(std::make_pair(std::move(probe_result_reference_sink), std::move(probe_result_reference_sink_span)));
        value_to_index_maps.push_back(value_to_index_map);
    }

    { // deduped
        // N_TENANTS x chunk_count vector of delta counts
        const std::vector<std::vector<uint32_t>> delta_distances_per_tenant_chunk = generate_tenant_delta_counts(tenant_columns);

        std::vector<size_t> best_tenant_per_chunk = select_best_tenant_per_chunk(delta_distances_per_tenant_chunk);

            for(const double threshold: {0.2, 0.3}){
                //
                for(const size_t max_distance: {8192*2}) {
                    //
                    for(const double cache_slot_multiplier: {2.0}){

                        std::vector<Column<CHUNKSIZE_IN_BYTES>> tenant_columns_working_copy_initial;
                        for(size_t tenant_id = 0; tenant_id < N_TENANTS; ++tenant_id) {
                            tenant_columns_working_copy_initial.emplace_back(Column<CHUNKSIZE_IN_BYTES>::deep_copy(tenant_columns[tenant_id]));
                        }
                        auto [consolidated_moved_column_initial, leftover_chunks_per_tenant_initial] = consolidate_tenant_columns(std::move(tenant_columns_working_copy_initial), best_tenant_per_chunk);

                        auto plan_config = create_chunk_delta_plan_config<uint64_t const, CHUNKSIZE_IN_BYTES>(
                            linear_access{},
                            PageDeltaCount{}, CostEstimateFun{},
                            1, // partition count
                            threshold
                        );
                        ChunkDeltaPlan initial_plan = plan_linear_chunk_delta_deduplication_concurrent(consolidated_moved_column_initial, plan_config, max_distance, 0, false);
                        ChunkDeltaPlanMetrics initial_metrics(initial_plan);

                        size_t max_unbound_chain_length = initial_metrics.max_chain_length;

                        for (size_t chain_length: {2uz, 4uz, max_unbound_chain_length+1}) {

                            log_prefix = std::format("\r[{}/{}] - {}: deduplicated data ({} values) ",
                                config_i, count_configs, fqnd_name, column.size_bytes() / sizeof(uint64_t));

                            size_t const effective_max_distance = max_distance; // column.num_chunks();
                            // double const threshold = 0.7;

                            // must deep copy here since we are moving out chunks in defragmentation
                            std::vector<Column<CHUNKSIZE_IN_BYTES>> tenant_columns_working_copy;
                            for(size_t tenant_id = 0; tenant_id < N_TENANTS; ++tenant_id) {
                                tenant_columns_working_copy.emplace_back(Column<CHUNKSIZE_IN_BYTES>::deep_copy(tenant_columns[tenant_id]));
                            }

                            // calculate_fragmentation<decltype(plan_config)>(tenant_columns_working_copy[0]);

                            // move best chunks into consolidated column temporarily for planning,
                            // other chunks are moved out temporarily
                            auto [consolidated_moved_column, leftover_chunks_per_tenant] = consolidate_tenant_columns(std::move(tenant_columns_working_copy), best_tenant_per_chunk);

                            ChunkDeltaPlanConfig<
                                uint64_t,
                                CHUNKSIZE_IN_BYTES,
                                linear_access,
                                PageDeltaCount,
                                CostEstimateFun
                            > plan_config(
                                PageDeltaCount{}, CostEstimateFun{},
                                1,
                                static_cast<size_t>(threshold * 512),
                                1,
                                chain_length
                            );

                            auto plan = plan_linear_chunk_delta_deduplication_concurrent_chain_aware(
                                consolidated_moved_column,
                                plan_config,
                                max_distance,
                                0,
                                false
                            );

                            ChunkDeltaDeduplicator<std::remove_cvref_t<decltype(plan_config)>> deduplicator;

                            // encode main dedup line normally and include optional deltas in the column.
                            // selection will happen at decode time based on tenant id
                            auto encoded_column = deduplicator.encode_with_tenants(std::move(consolidated_moved_column), plan, true, std::move(leftover_chunks_per_tenant));
                            // calculate_fragmentation<decltype(plan_config)>(encoded_column);

                            // WARNING: allocations behind "encoded_column" are now backed by the lifetime of this arena.
                            Arena arena{0}; // will be sized in defragment function
                            optimize_encoded_chunk_allocations<decltype(plan_config)>(encoded_column, arena);
                            // calculate_fragmentation<decltype(plan_config)>(encoded_column);

                            ChunkDeltaPlanMetrics metrics(plan);

                            if(metrics.max_chain_length > chain_length) {
                                throw std::logic_error(std::format("Chain length limit did not work. Max chain length is {}, but limit was {}", metrics.max_chain_length, chain_length));
                            }

                            const auto benchmark_config_output = nlohmann::json{
                                {"data_file", fqnd_name}, {"max_distance", effective_max_distance},
                                {"deduplication_threshold", threshold}, {"plan_metrics", metrics.to_json()},
                                {"cache_slot_multiplier", cache_slot_multiplier}, {"chain_length", chain_length}
                            };
                            for (size_t tenant_id = 0; tenant_id < N_TENANTS; ++tenant_id) {
                                {

                                    auto le_span = encoded_column.get_span_for_tenant(tenant_id);

                                    reduplication::planner::ReduplicationPlanner reduplication_planner_new{encoded_column, le_span, tenant_id, effective_max_distance, 1, 0, cache_slot_multiplier};
                                    solo_buffer_t<uint64_t, CHUNKSIZE_IN_BYTES> buffer_cache_new(reduplication_planner_new);
                                    reduplication::ReduplicationThreadPool<decltype(buffer_cache_new), decltype(encoded_column)> producer_thread_pool_new(buffer_cache_new);
                                    using IteratorType_new = reduplication::SingleLinearReduplicationInputIterator<decltype(buffer_cache_new), decltype(encoded_column)>;

                                    { // xor
                                        AggregationXOR<uint64_t> xor_kernel{};
                                        auto result = measure_dedup<decltype(xor_kernel), IteratorType_new>(column, xor_kernel, reduplication_planner_new, buffer_cache_new, producer_thread_pool_new, encoded_column, tenant_id, start_time, log_prefix);
                                        result.update(benchmark_config_output);
                                        measurements.push_back(result);
                                        if(xor_kernel.get_result() != reference_results_xor[tenant_id]) [[unlikely]] {
                                            result.update(nlohmann::json{{"wrong_result", true}});
                                            // throw std::logic_error(std::format("wrong result for dedup xor dynamic for tenant {}", tenant_id));
                                        }
                                    }
                                    auto convert_dedup_sink = std::make_unique_for_overwrite<double[]>(column.size_bytes() / sizeof(uint64_t));
                                    auto convert_dedup_sink_span = std::span<double>(convert_dedup_sink.get(), column.size_bytes() / sizeof(uint64_t));
                                    { // log1p

                                        ConvertLog1P<double> log1p_kernel(convert_dedup_sink_span);
                                        auto result = measure_dedup<decltype(log1p_kernel), IteratorType_new>(column, log1p_kernel, reduplication_planner_new, buffer_cache_new, producer_thread_pool_new, encoded_column, tenant_id, start_time, log_prefix);
                                        result.update(benchmark_config_output);
                                        measurements.push_back(result);
                                        if(!std::ranges::equal(reference_sinks_convert[tenant_id].second, convert_dedup_sink_span)) [[unlikely]] {
                                            result.update(nlohmann::json{{"wrong_result", true}});
                                            // throw std::logic_error("wrong result for dedup log1p dynamic");
                                        }

                                    }
                                    auto probe_result_dedup_sink = std::make_unique_for_overwrite<JoinResultEntry<size_t>[]>(column.size_bytes() / sizeof(uint64_t));
                                    auto probe_result_dedup_sink_span = std::span<JoinResultEntry<size_t>>(probe_result_dedup_sink.get(), column.size_bytes() / sizeof(uint64_t));
                                    {
                                        HashProber<decltype(value_to_index_maps[tenant_id])> hash_kernel(value_to_index_maps[tenant_id], probe_result_dedup_sink_span);
                                        auto result = measure_dedup<decltype(hash_kernel), IteratorType_new>(column, hash_kernel, reduplication_planner_new, buffer_cache_new, producer_thread_pool_new, encoded_column, tenant_id, start_time, log_prefix);
                                        result.update(benchmark_config_output);
                                        measurements.push_back(result);
                                        if(!std::ranges::equal(reference_sinks_probe[tenant_id].second, probe_result_dedup_sink_span)) [[unlikely]] {
                                            result.update(nlohmann::json{{"wrong_result", true}});
                                            // throw std::logic_error("wrong result for dedup hashprobe dynamic");
                                        }
                                    }
                                    producer_thread_pool_new.teardown();
                                }

                                for (size_t worker_count: {2, 3, 4, 5, 6, 7, 8}) {
                                    // must deep copy here since we are moving out chunks in defragmentation
                                    std::vector<Column<CHUNKSIZE_IN_BYTES>> tenant_columns_working_copy;
                                    for(size_t tenant_id = 0; tenant_id < N_TENANTS; ++tenant_id) {
                                        tenant_columns_working_copy.emplace_back(Column<CHUNKSIZE_IN_BYTES>::deep_copy(tenant_columns[tenant_id]));
                                    }
                                    // calculate_fragmentation<decltype(plan_config)>(tenant_columns_working_copy[0]);

                                    // move best chunks into consolidated column temporarily for planning,
                                    // other chunks are moved out temporarily
                                    auto [consolidated_moved_column, leftover_chunks_per_tenant] = consolidate_tenant_columns(std::move(tenant_columns_working_copy), best_tenant_per_chunk);


                                    auto plan_config = create_chunk_delta_plan_config<uint64_t const, CHUNKSIZE_IN_BYTES>(
                                        linear_access{},
                                        PageDeltaCount{},
                                        CostEstimateFun{},
                                        1, // partition count
                                        threshold
                                    );
                                    ChunkDeltaPlan plan = plan_linear_chunk_delta_deduplication_concurrent(consolidated_moved_column, plan_config, max_distance, 0, false, 48 /*core count of smalles benchmark machine*/);

                                    ChunkDeltaDeduplicator<std::remove_cvref_t<decltype(plan_config)>> deduplicator;

                                    // encode main dedup line normally and include optional deltas in the column.
                                    // selection will happen at decode time based on tenant id
                                    auto encoded_column = deduplicator.encode_with_tenants(std::move(consolidated_moved_column), plan, true, std::move(leftover_chunks_per_tenant));
                                    // calculate_fragmentation<decltype(plan_config)>(encoded_column);

                                    // WARNING: allocations behind "encoded_column" are now backed by the lifetime of this arena.
                                    Arena arena{0}; // will be sized in defragment function
                                    optimize_encoded_chunk_allocations<decltype(plan_config)>(encoded_column, arena);
                                    // calculate_fragmentation<decltype(plan_config)>(encoded_column);

                                    ChunkDeltaPlanMetrics metrics(plan);

                                    const auto benchmark_config_output = nlohmann::json{
                                        {"data_file", fqnd_name}, {"max_distance", effective_max_distance},
                                        {"deduplication_threshold", threshold}, {"plan_metrics", metrics.to_json()},
                                        {"cache_slot_multiplier", cache_slot_multiplier}, {"chain_length", chain_length}
                                    };
                                    auto le_span = encoded_column.get_span_for_tenant(tenant_id);
                                    reduplication::planner::ReduplicationPlanner reduplication_planner_new{encoded_column, le_span, tenant_id, effective_max_distance, worker_count, 0, cache_slot_multiplier};
                                    team_buffer_t<uint64_t, CHUNKSIZE_IN_BYTES> buffer_cache_new(reduplication_planner_new);
                                    reduplication::ReduplicationThreadPool<decltype(buffer_cache_new), decltype(encoded_column)> producer_thread_pool_new(buffer_cache_new);
                                    using IteratorType_new = reduplication::TeamLinearReduplicationInputIterator<decltype(buffer_cache_new), decltype(encoded_column)>;

                                    { // xor
                                        AggregationXOR<uint64_t> xor_kernel{};
                                        auto result = measure_dedup<decltype(xor_kernel), IteratorType_new>(column, xor_kernel, reduplication_planner_new, buffer_cache_new, producer_thread_pool_new, encoded_column, tenant_id, start_time, log_prefix);
                                        result.update(benchmark_config_output);
                                        measurements.push_back(result);
                                        if(xor_kernel.get_result() != reference_results_xor[tenant_id]) [[unlikely]] {
                                            result.update(nlohmann::json{{"wrong_result", true}});
                                            // throw std::logic_error(std::format("wrong result for dedup xor dynamic for tenant {}", tenant_id));
                                        }
                                    }
                                    auto convert_dedup_sink = std::make_unique_for_overwrite<double[]>(column.size_bytes() / sizeof(uint64_t));
                                    auto convert_dedup_sink_span = std::span<double>(convert_dedup_sink.get(), column.size_bytes() / sizeof(uint64_t));
                                    { // log1p

                                        ConvertLog1P<double> log1p_kernel(convert_dedup_sink_span);
                                        auto result = measure_dedup<decltype(log1p_kernel), IteratorType_new>(column, log1p_kernel, reduplication_planner_new, buffer_cache_new, producer_thread_pool_new, encoded_column, tenant_id, start_time, log_prefix);
                                        result.update(benchmark_config_output);
                                        measurements.push_back(result);
                                        if(!std::ranges::equal(reference_sinks_convert[tenant_id].second, convert_dedup_sink_span)) [[unlikely]] {
                                            result.update(nlohmann::json{{"wrong_result", true}});
                                            // throw std::logic_error("wrong result for dedup log1p dynamic");
                                        }

                                    }
                                    auto probe_result_dedup_sink = std::make_unique_for_overwrite<JoinResultEntry<size_t>[]>(column.size_bytes() / sizeof(uint64_t));
                                    auto probe_result_dedup_sink_span = std::span<JoinResultEntry<size_t>>(probe_result_dedup_sink.get(), column.size_bytes() / sizeof(uint64_t));
                                    {
                                        HashProber<decltype(value_to_index_maps[tenant_id])> hash_kernel(value_to_index_maps[tenant_id], probe_result_dedup_sink_span);
                                        auto result = measure_dedup<decltype(hash_kernel), IteratorType_new>(column, hash_kernel, reduplication_planner_new, buffer_cache_new, producer_thread_pool_new, encoded_column, tenant_id, start_time, log_prefix);
                                        result.update(benchmark_config_output);
                                        measurements.push_back(result);
                                        if(!std::ranges::equal(reference_sinks_probe[tenant_id].second, probe_result_dedup_sink_span)) [[unlikely]] {
                                            result.update(nlohmann::json{{"wrong_result", true}});
                                            // throw std::logic_error("wrong result for dedup hashprobe dynamic");
                                        }
                                    }
                                    producer_thread_pool_new.teardown();
                                }
                        // }
                    }
                    config_i+=8;
                }
                    // checkpoint
                    std::ofstream result_file(result_filename);
                    auto result_json = nlohmann::json{};
                    result_json.update(nlohmann::json{{"measurements", measurements}});
                    result_file << result_json.dump(4);
                    result_file.close();
                    std::cerr << "Wrote checkpoint results to file\n";

                }

            }


        }
    }
}


int main(int argc, char* argv[]) {

    // return 0;

    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " <data_directory path>" << std::endl;
        return 1;
    }
    std::filesystem::path start_path = argv[1];

    for (auto const& relative_data_file : relative_data_files) {
        if (!std::filesystem::is_regular_file(start_path / relative_data_file)) {
            throw std::runtime_error("Data file not found: " + (start_path / relative_data_file).string());
        }
    }

    {
        std::filesystem::path performance_governer_path{"/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"};
        std::ifstream file{performance_governer_path.string()};
        std::string buf{};
        std::getline(file, buf);
        if(!(buf == "performance")){
            throw std::runtime_error("Performance governor not set to performance");
        }
    }

    #ifdef INCLUDE_PERF
    auto metric_provider = perf::MetricEventProvider{};
    auto perf_provider = perf::PerfSubsystemEventProvider{};
    metric_provider.add_events(counter_definitions);
    perf_provider.add_events(counter_definitions);
    #endif

    //open file for results
    auto now = std::chrono::system_clock::now();
    auto ts  = std::chrono::zoned_time{std::chrono::current_zone(), now};
    auto measurements = nlohmann::json::array();

    auto result_filename = std::format("benchmark_2_3_threads_vertical_results_{:%Y%m%d_%H%M%S}.json", ts.get_local_time());

    for (auto const& relative_data_file : relative_data_files) {
        measure(ts, start_path / relative_data_file, measurements, result_filename);
    }
    auto end_measurement = std::chrono::system_clock::now();
    std::ofstream result_file(result_filename);

    auto result_json = nlohmann::json{};
    result_json.update(nlohmann::json{{"measurements", measurements}});
    result_file << result_json.dump(4);
    result_file.close();
    std::cout << "Benchmark results saved to " << result_filename << std::endl;
    // Report total time taken in hours as double
    std::cout << "Took "
              << std::chrono::duration<double, std::ratio<3600>>(end_measurement - now).count()
              << " hours." << std::endl;
    return 0;
}
