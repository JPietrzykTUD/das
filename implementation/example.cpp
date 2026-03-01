#include <cstdint>
#include <span>
#include <filesystem>
#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <vector>
#include "memory/column.hpp"
#include <algorithm>
#include <unistd.h>
#include <print>

#include "transform/dedup/delta/reduplication_buffer.hpp"
#include "transform/dedup/delta/reduplication_planner.hpp"
#include "transform/dedup/delta/reduplication_worker.hpp"
#include "transform/dedup/delta/reduplication_iterator.hpp"
#include "transform/dedup/planner/cost_model.hpp"


#include "transform/dedup/planner/planner_types.hpp"
#include "transform/dedup/planner/planner.hpp"
#include "transform/dedup/memory/delta_column.hpp"
#include "transform/dedup/delta/encode.hpp"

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


int main(int argc, char* argv[]) {

    // return 0;

    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " <column path>" << std::endl;
        return 1;
    }
    std::filesystem::path column_path = argv[1];

    if (!std::filesystem::is_regular_file(column_path)) {
        throw std::runtime_error("Data file not found: " + column_path.string());
    }

    auto original_column = Column<CHUNKSIZE_IN_BYTES>::create_from_file(column_path, std::align_val_t{64});

    const size_t N_TENANTS = 2;
    std::vector<Arena> tenant_arenas;
    tenant_arenas.resize(N_TENANTS);
    std::vector<Column<CHUNKSIZE_IN_BYTES>> tenant_columns;
    auto bounds = std::ranges::minmax(original_column.spans<uint64_t>() | std::views::join);

    tenant_columns.emplace_back(Column<CHUNKSIZE_IN_BYTES>::deep_copy_with_arena(original_column, tenant_arenas[0]));
    tenant_columns.emplace_back(Column<CHUNKSIZE_IN_BYTES>::deep_copy_with_arena(original_column, tenant_arenas[1]));
    // simple example tenant difference
    tenant_columns[1].chunk(10).as_span<uint64_t>()[10] = 100;

    uint64_t reference_result_tenant_1 = 0;
    for (auto current_span: tenant_columns[0].template spans<uint64_t const>()) {
        for (const uint64_t value: to_consumable<uint64_t const>(current_span).get_span()){
            reference_result_tenant_1 += value;
        }
    }
    std::println("Tenant 1 result: {}", reference_result_tenant_1);

    uint64_t reference_result_tenant_2 = 0;
    for (auto current_span: tenant_columns[1].template spans<uint64_t const>()) {
        for (const uint64_t value: to_consumable<uint64_t const>(current_span).get_span()){
            reference_result_tenant_2 += value;
        }
    }
    std::println("Tenant 2 result: {}", reference_result_tenant_2);


    { // deduped
        const std::vector<std::vector<uint32_t>> delta_distances_per_tenant_chunk = generate_tenant_delta_counts(tenant_columns);

        std::vector<size_t> best_tenant_per_chunk = select_best_tenant_per_chunk(delta_distances_per_tenant_chunk);


        const double threshold = 0.3;

        const size_t max_distance = 8192 * 2;
        const double cache_slot_multiplier = 2.0;

        const size_t worker_count = 2;

        // must deep copy here since we are moving out chunks in defragmentation
        std::vector<Column<CHUNKSIZE_IN_BYTES>> tenant_columns_working_copy;
        for(size_t tenant_id = 0; tenant_id < N_TENANTS; ++tenant_id) {
            tenant_columns_working_copy.emplace_back(Column<CHUNKSIZE_IN_BYTES>::deep_copy(tenant_columns[tenant_id]));
        }

        // move best chunks into consolidated column temporarily for planning,
        // other chunks are moved out temporarily
        auto [consolidated_moved_column, leftover_chunks_per_tenant] = consolidate_tenant_columns(std::move(tenant_columns_working_copy), best_tenant_per_chunk);


        auto plan_config = create_chunk_delta_plan_config<uint64_t const, CHUNKSIZE_IN_BYTES>(
            linear_access{},
            PageDeltaCount{}, CostEstimateFun{},
            1, // partition count
            threshold
        );
        std::println("Planning");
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

        const size_t tenant_id = 0;

        auto le_span = encoded_column.get_span_for_tenant(1);

        reduplication::planner::ReduplicationPlanner reduplication_planner_new{encoded_column, le_span, tenant_id, max_distance, worker_count, 0, cache_slot_multiplier};
        team_buffer_t<uint64_t, CHUNKSIZE_IN_BYTES> buffer_cache_new(reduplication_planner_new);
        reduplication::ReduplicationThreadPool<decltype(buffer_cache_new), decltype(encoded_column)> producer_thread_pool_new(buffer_cache_new);
        using IteratorType_new = reduplication::TeamLinearReduplicationInputIterator<decltype(buffer_cache_new), decltype(encoded_column)>;

        auto decode_iterator = encoded_column.template decode_range_v3<
            decltype(reduplication_planner_new),
            decltype(buffer_cache_new),
            decltype(producer_thread_pool_new),
            IteratorType_new>
            (reduplication_planner_new, buffer_cache_new, producer_thread_pool_new, tenant_id);


        uint64_t reference_result_tenant_2_deduped = 0;
        for (auto current_span: tenant_columns[1].template spans<uint64_t const>()) {
            for (const uint64_t value: to_consumable<uint64_t const>(current_span).get_span()){
                reference_result_tenant_2_deduped += value;
            }
        }
        std::println("Deduped Tenant 2 result: {}", reference_result_tenant_2_deduped);

        if(reference_result_tenant_2 != reference_result_tenant_2_deduped){
            throw std::runtime_error("Inconsistent result");
        }

        std::println("Tenant 1 size: {} bytes", tenant_columns[0].physical_size_bytes());
        std::println("Tenant 2 size: {} bytes", tenant_columns[1].physical_size_bytes());
        std::println("Deduped Tenant 2 size: {} bytes", encoded_column.physical_size_bytes());
        exit(0);
    }
    return 0;
}
