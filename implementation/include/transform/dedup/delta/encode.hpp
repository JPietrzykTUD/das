#pragma once
#include <chrono>
#include <condition_variable>
#include <deque>
#include <expected>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <ranges>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "memory/column.hpp"
#include "transform/dedup/delta/delta_types.hpp"
#include "transform/dedup/memory/delta_column.hpp"
#include "transform/dedup/planner/planner_types.hpp"

template <class PlanConfigT>
struct ChunkDeltaDeduplicator {


    DeltaEncodedColumn<PlanConfigT::general_params_t::chunk_size> encode(
        Column<PlanConfigT::general_params_t::chunk_size> column,
        ChunkDeltaPlan const & plan,
        bool empty_delta_compaction
    ) {
        using delta_t = typename PlanConfigT::general_params_t::delta_type;

        DeltaEncodedColumn<PlanConfigT::general_params_t::chunk_size> delta_column(std::move(column));
        delta_column.set_last_chunk_value_count(plan.last_chunk_value_count());
        auto delta_count_it = plan.delta_counts.rbegin();
        for (auto [plan_idx, parent_idx] : (plan | std::views::enumerate) | std::views::reverse) {
            
            if (parent_idx == ChunkDeltaPlan::npos) {
                if (empty_delta_compaction) {
                    // If we employ compaction, and this node is a supernode, we have to update the children to accomodate all mirrored, transitive children as well
                    delta_column.chunk(plan_idx).set_child_count(plan.child_counts[plan_idx] + plan.transitive_child_counts[plan_idx]);
                } else {
                    delta_column.chunk(plan_idx).set_child_count(plan.child_counts[plan_idx]);
                }
                ++delta_count_it;
                continue;
            }
            auto const& parent_chunk = delta_column.template chunk_as_span<typename PlanConfigT::general_params_t::value_type>(parent_idx);
            auto const& current_chunk = delta_column.template chunk_as_span<typename PlanConfigT::general_params_t::value_type>(plan_idx);

            std::size_t const predicted_delta_count = *delta_count_it++;

            std::size_t const delta_count = (predicted_delta_count > 0) ? predicted_delta_count : 1; // Ensure we allocate space for at least one delta to avoid zero-sized allocations
            
            auto effective_parent = (empty_delta_compaction && plan.mirror_nodes.contains(parent_idx) ? plan.mirror_nodes.at(parent_idx) : parent_idx);
            DeltaOrRawChunk delta_chunk(effective_parent, delta_count * sizeof(delta_t), column.alignment());
            if (empty_delta_compaction) {
                // If we employ compaction, and this node is a supernode, we have to update the children to accomodate all mirrored, transitive children as well
                delta_chunk.set_child_count(plan.child_counts[plan_idx] + plan.transitive_child_counts[plan_idx]);
            } else {
                delta_chunk.set_child_count(plan.child_counts[plan_idx]);
            }
            
            if ( empty_delta_compaction && plan.mirror_nodes.contains(plan_idx) ) {
                delta_chunk.set_mirror_parent( plan.mirror_nodes.at(plan_idx) );
            }
            auto out_begin = delta_chunk.template as_span<delta_t>().begin();
            auto out_end   = out_begin + predicted_delta_count;
            auto out       = out_begin;

            const std::size_t count = std::min(parent_chunk.size(), current_chunk.size());
            for (std::size_t i = 0; i < count; ++i) {
                if (current_chunk[i] != parent_chunk[i]) {
                    if (out == out_end) {
                        throw std::runtime_error("Delta encoding produced more deltas than predicted");
                    } 
                    std::construct_at(std::to_address(out++), delta_t{static_cast<typename delta_t::offset_t>(i), current_chunk[i]});
                    // std::construct_at(std::to_address(delta_chunk_it++), delta_t{current_chunk[i], static_cast<typename delta_t::offset_t>(i)});
                }
            }
            delta_chunk.resize(static_cast<uint32_t>(std::distance(out_begin, out)) * sizeof(delta_t));
            delta_column.replace_chunk(plan_idx, std::move(delta_chunk));
            delta_column.increase_delta_chunk_count();
        }
        return delta_column;
    }

    DeltaEncodedColumn<PlanConfigT::general_params_t::chunk_size> encode_with_tenants(
        Column<PlanConfigT::general_params_t::chunk_size> column,
        ChunkDeltaPlan const & plan,
        bool empty_delta_compaction,
        std::vector<std::unordered_map<size_t, typename Column<PlanConfigT::general_params_t::chunk_size>::chunk_t>> const& leftover_chunks_per_tenant
    ) {

        // first we perform horizontal deduplication across tenants, while we still have access to the
        // original raw chunks

        // for each raw chunk, add |number of tenants| optional delta chunks to the column in a separate buffer
        // these will be nullopt if the tenant is the main chunk, or a delta chunk if the tenant has a different version
        std::span<const Chunk> chunks = column.chunks();
        // N_TENANTX x N_CHUNKS
        std::vector<std::vector<DeltaOrRawChunk>> optional_delta_chunks_per_tenant{leftover_chunks_per_tenant.size()};
        for(auto [chunk_id, raw_parent_chunk]: chunks | std::views::enumerate) {
            // for each tenant
            for (const auto& [tenant_id, tenant_leftover_chunks] : leftover_chunks_per_tenant | std::views::enumerate) {
                auto it = tenant_leftover_chunks.find(chunk_id);
                // if this chunk is not part of the main delta chain, dedup it against the main chunk
                if (it != tenant_leftover_chunks.end()) {
                    // take raw chunks and deduplicate into delta chunk
                    const Chunk& raw_child_chunk = it->second;

                    using delta_t = typename PlanConfigT::general_params_t::delta_type;
                    // not necessary, since we know the tenant deltas are always dead-ends
                    // if (parent_chunk == ChunkDeltaPlan::npos) {
                    //     if (empty_delta_compaction) {
                    //         // If we employ compaction, and this node is a supernode, we have to update the children to accomodate all mirrored, transitive children as well
                    //         delta_column.chunk(plan_idx).set_child_count(plan.child_counts[plan_idx] + plan.transitive_child_counts[plan_idx]);
                    //     } else {
                    //         delta_column.chunk(plan_idx).set_child_count(plan.child_counts[plan_idx]);
                    //     }
                    //     ++delta_count_it;
                    //     continue;
                    // }

                    // depends on which tenant
                    auto const& current_chunk = raw_child_chunk.as_span<uint64_t>();
                    auto const& parent_chunk = raw_parent_chunk.as_span<uint64_t>();
                    
                    // don't know for each tenant, we'll just have to use scratch space later
                    // std::size_t const predicted_delta_count = *delta_count_it++;
                    // std::size_t const delta_count = (predicted_delta_count > 0) ? predicted_delta_count : 1; // Ensure we allocate space for at least one delta to avoid zero-sized allocations
                    
                    auto effective_parent = (empty_delta_compaction && plan.mirror_nodes.contains(chunk_id) ? plan.mirror_nodes.at(chunk_id) : chunk_id);
                    // allocate full 512 deltas to resize later.
                    // TODO: handle threshold here, only dedup tenant if it makes sense
                    DeltaOrRawChunk delta_chunk(effective_parent, 512 * sizeof(delta_t), column.alignment());
                    
                    // not doing this since tenant deltas are dead ends
                    // if (empty_delta_compaction) {
                    //     // If we employ compaction, and this node is a supernode, we have to update the children to accomodate all mirrored, transitive children as well
                    //     delta_chunk.set_child_count(plan.child_counts[plan_idx] + plan.transitive_child_counts[plan_idx]);
                    // } else {
                    //     delta_chunk.set_child_count(plan.child_counts[plan_idx]);
                    // }
                    
                    // not doing this because tenant deltas are not part of the plan
                    // if ( empty_delta_compaction && plan.mirror_nodes.contains(plan_idx) ) {
                    //     delta_chunk.set_mirror_parent( plan.mirror_nodes.at(plan_idx) );
                    // }
                    auto out_begin = delta_chunk.template as_span<delta_t>().begin();
                    auto out_end   = out_begin + 512;
                    auto out       = out_begin;

                    const std::size_t count = std::min(parent_chunk.size(), current_chunk.size());
                    for (std::size_t i = 0; i < count; ++i) {
                        if (current_chunk[i] != parent_chunk[i]) {
                            if (out == out_end) {
                                throw std::runtime_error("Delta encoding produced more deltas than predicted");
                            } 
                            std::construct_at(std::to_address(out++), delta_t{static_cast<typename delta_t::offset_t>(i), current_chunk[i]});
                            // std::construct_at(std::to_address(delta_chunk_it++), delta_t{current_chunk[i], static_cast<typename delta_t::offset_t>(i)});
                        }
                    }
                    delta_chunk.resize(static_cast<uint32_t>(std::distance(out_begin, out)) * sizeof(delta_t));
                    
                    // instead of replacing, we are adding to a list of optional tenant specializations
                    // delta_column.replace_chunk(plan_idx, std::move(delta_chunk));
                    //delta_column.increase_delta_chunk_count();

                    optional_delta_chunks_per_tenant[tenant_id].emplace_back(std::move(delta_chunk));
                } else {

                    auto effective_parent = (empty_delta_compaction && plan.mirror_nodes.contains(chunk_id) ? plan.mirror_nodes.at(chunk_id) : chunk_id);

                    // if this chunk is part of the main delta chain, add a zero sized delta
                    DeltaOrRawChunk delta_chunk(effective_parent, 0, column.alignment());

                    optional_delta_chunks_per_tenant[tenant_id].emplace_back(std::move(delta_chunk));
                }
            }
        }

        // perform normal encoding, invalidating raw column
        DeltaEncodedColumn<PlanConfigT::general_params_t::chunk_size> delta_column = encode(std::move(column), plan, empty_delta_compaction);
        delta_column.set_optional_tenant_deltas(std::move(optional_delta_chunks_per_tenant));

        return delta_column;
    }

    auto encode_for_random(
        Column<PlanConfigT::general_params_t::chunk_size>&& column,
        ChunkDeltaPlan&& plan) {
        using delta_t = typename PlanConfigT::general_params_t::delta_type;
        std::vector<std::pair<size_t, DeltaOrRawChunk>> encoded_chunks;

        DeltaEncodedColumn<PlanConfigT::general_params_t::chunk_size> delta_column(std::move(column));
        auto add_to_frontier = [](size_t node, std::queue<size_t>& frontier, std::unordered_map<plan_chunk_idx_t, std::unordered_set<plan_chunk_idx_t>>& in_edges) {
            for (size_t target : in_edges.at(node)) {
                frontier.push(target);
            }
        };

        /**
         * For random access, we perform a BFS for every base page. This allows us to free space after every fully encoded tree.
         * We cannot linearly encode, since pageneighbors may jump arbitrarily in any direction.
         */
        for (auto [base_idx, parent] : plan.parents | std::views::enumerate) {
            // We found a basepage, that foots a cluster
            if (parent == ChunkDeltaPlan::npos) {
                std::queue<size_t> frontier;
                // Add all known in-edges
                add_to_frontier(base_idx, frontier, plan.in_edges);
                while (!frontier.empty()) {
                    const auto plan_idx = frontier.front();
                    const auto parent_idx = plan.parents[plan_idx];
                    frontier.pop();

                    // Explore all neighbors / incoming edges for this node
                    add_to_frontier(plan_idx, frontier, plan.in_edges);

                    // Process the current chunk and its parent
                    auto const& parent_chunk = delta_column.template chunk_as_span<typename PlanConfigT::general_params_t::value_type>(parent_idx);
                    auto const& current_chunk = delta_column.template chunk_as_span<typename PlanConfigT::general_params_t::value_type>(plan_idx);
                    auto delta_count = plan.delta_counts[plan_idx];
                    DeltaOrRawChunk delta_chunk(parent_idx, (delta_count)*PlanConfigT::general_params_t::delta_record_bytes, column.alignment());

                    auto delta_chunk_it = delta_chunk.template as_span<delta_t>().begin();
                    const std::size_t count = std::min(parent_chunk.size(), current_chunk.size());
                    for (std::size_t i = 0; i < count; ++i) {
                        if (current_chunk[i] != parent_chunk[i]) {
                            std::construct_at(std::to_address(delta_chunk_it++), delta_t{static_cast<typename delta_t::offset_t>(i), current_chunk[i]});
                            // std::construct_at(std::to_address(delta_chunk_it++), delta_t{current_chunk[i], static_cast<typename delta_t::offset_t>(i)});
                        }
                    }
                    encoded_chunks.emplace_back(plan_idx, std::move(delta_chunk));
                }
                for (auto& rep : encoded_chunks) {
                    delta_column.replace_chunk(rep.first, std::move(rep.second));
                }
                encoded_chunks.clear();
            }
        }
        return delta_column;
    }

    auto full_decode(
        DeltaEncodedColumn<PlanConfigT::general_params_t::chunk_size> const& delta_column) {
        Column<PlanConfigT::general_params_t::chunk_size> decoded_column(delta_column.num_chunks() * PlanConfigT::general_params_t::chunk_element_count * sizeof(typename PlanConfigT::general_params_t::value_type), delta_column.alignment());
        for (auto const& [chunk_idx, chunk] : (delta_column | std::views::enumerate)) {
            if (chunk.is_encoded()) {
                auto const& parent_chunk = decoded_column.template chunk_as_span<typename PlanConfigT::general_params_t::value_type>(chunk.parent_id());
                std::span<typename PlanConfigT::general_params_t::value_type> target_chunk = decoded_column.template chunk_as_span<typename PlanConfigT::general_params_t::value_type>(chunk_idx);
                typename PlanConfigT::general_params_t::delta_type::offset_t pos = 0;
                std::memcpy(target_chunk.data(), parent_chunk.data(), parent_chunk.size_bytes());  // Copy the parent chunk as a base
                for (auto const& delta_value : chunk.template as_span<typename PlanConfigT::general_params_t::delta_type>()) {
                    target_chunk[delta_value._offset] = delta_value._delta;
                }
            } else {
                auto const& parent_chunk = delta_column.template chunk_as_span<typename PlanConfigT::general_params_t::value_type>(chunk_idx);
                std::span<typename PlanConfigT::general_params_t::value_type> target_chunk = decoded_column.template chunk_as_span<typename PlanConfigT::general_params_t::value_type>(chunk_idx);
                std::memcpy(target_chunk.data(), parent_chunk.data(), parent_chunk.size_bytes());  // Copy the parent chunk as a base
            }
        }
        return decoded_column;
    }

    // auto begin(
    //     DeltaEncodedColumn<PlanConfigT::general_params_t::chunk_size> const & delta_column
    // ) {
    //     return
    //         ChunkDecodeInputIterator<
    //             typename PlanConfigT::general_params_t::value_type,
    //             typename PlanConfigT::general_params_t::delta_type,
    //             PlanConfigT::general_params_t::chunk_size
    //         >::begin(delta_column, )
    // }
};

/**
 * Reallocate all raw+delta chunks for the consolidated column and each tenant, so that
 * relevant data is consecutive in memory and cache friendly to access linearly.
 * 
 * Before this call, all raw chunks were taken from different tenant raw columns and are fragmented.
 */
template <class PlanConfigT>
void optimize_encoded_chunk_allocations(DeltaEncodedColumn<PlanConfigT::general_params_t::chunk_size>& column, Arena& arena) {
    
    using storage_ptr = ChunkAllocation<std::byte>;

    size_t total_column_size = 0;
    for(DeltaOrRawChunk& chunk: column._chunks){
        total_column_size += round_up_to(chunk.size_bytes(), column.alignment());
    }
    arena.resize(total_column_size);

    // allocate delta and raw chunks in two separate areas within the arena. This
    // should keep the consumer's CPU cache cleaner since it won't prefetch any deltas
    // it will never read.

    // all raw
    for(auto& chunk: column._chunks){
        if(chunk.is_encoded()){continue;};
        
        auto current_data = chunk.data();

        storage_ptr new_allocation = storage_ptr{chunk.size_bytes(), arena, column.alignment()};
        assert(std::holds_alternative<std::byte*>(new_allocation.data));
        std::memcpy(new_allocation.get(), current_data, chunk.size_bytes());

        chunk.swap_raw(std::move(new_allocation), chunk.size_bytes());
    }
    // all delta
    for(auto& chunk: column._chunks){
        if(!chunk.is_encoded()){continue;};

        auto current_data = chunk.data();

        storage_ptr new_allocation = storage_ptr{chunk.size_bytes(), arena, column.alignment()};
        assert(std::holds_alternative<std::byte*>(new_allocation.data));
        std::memcpy(new_allocation.get(), current_data, chunk.size_bytes());

        chunk.swap_raw(std::move(new_allocation), chunk.size_bytes());
    }

}


template <class PlanConfigT, typename ColumnT>
void calculate_fragmentation(ColumnT& column) {

    std::vector<size_t> distances{};
    std::vector<bool> distance_is_positive{};
    std::byte* prev_chunk_end = column._chunks[0].data() + column._chunks[0].size_bytes();
    for(auto [chunk_id, chunk]: column._chunks | std::views::drop(1) | std::views::enumerate){
        const auto chunk_start = chunk.data();
        const auto chunk_end = chunk.data() + chunk.size_bytes();
        distances.push_back(std::abs(chunk_start - prev_chunk_end));
        distance_is_positive.push_back(!std::signbit(chunk_start - prev_chunk_end));
        prev_chunk_end = chunk_end;
    }

    const double avg_chunk_distance = std::accumulate(distances.cbegin(), distances.cend(), 0) / static_cast<double>(column.num_chunks()-1);
    const double positive_distance_ratio = std::accumulate(distance_is_positive.cbegin(), distance_is_positive.cend(), 0) / static_cast<double>(column.num_chunks()-1);
    std::cerr << std::format("average distance between chunks: {}, ratio positive chunk distance: {}", avg_chunk_distance, positive_distance_ratio) << std::endl;

}


// /**
//  * @brief Fixed sized fifo cache for reconstructed chunks
//  */
// template <typename ValueT, uint32_t ChunkSizeInBytes>
// class ReconstructionCache {
//     static constexpr std::size_t npos = std::numeric_limits<std::size_t>::max();
//     public:
//         /**
//          * @brief Get a valid span from the _cache that is either the reconstructed chunk or a chunk that can be overwritten.
//          * @returns std::pair<std::span<ValueT>, bool> containing a valid span and a bool indicating whether the chunk is ready to read (true) or not (false).
//          */
//         std::pair<std::span<ValueT>, bool> get_write_span(std::size_t column_index) {
//             if (auto it = _column_index_to_cache_index_map.find(column_index); it != _column_index_to_cache_index_map.end()) {
//                 // Hit: return existing chunk, ready to read.
//                 return { _cache[it->second].template as_span<ValueT>(), true };
//             }

//             // Miss: need a slot. If the FIFO position currently holds a key, evict it.
//             const std::size_t ord = _order_idx;
//             const std::size_t cache_slot;
//             const std::size_t column_idx_insert = _column_index_insert_order[ord];
//             if (column_idx_insert != npos) {
//                 cache_slot = _column_index_to_cache_index_map[column_idx_insert];
//                 _column_index_to_cache_index_map.erase(column_idx_insert);
//             } else {
//                 cache_slot = ord;
//             }
//             _column_index_to_cache_index_map[column_index] = cache_slot;
//             _column_index_insert_order[ord] = column_index;
//             inc_order_idx();

//             // Return a writable span for caller to reconstruct into
//             return { _cache[cache_slot].template as_span<ValueT>(), false };
//         }
//     private:
//         void inc_order_idx() {
//             _order_idx = (_order_idx + 1) % _capacity;
//         }
//     public:
//         explicit ReconstructionCache(std::size_t capacity)
//         : _capacity(capacity),
//           _cache(capacity),
//           _column_index_insert_order(capacity, npos){
//             if (capacity == 0) {
//                 throw std::runtime_error("ReconstructionCache capacity must be greater than 0");
//             }
//             _column_index_to_cache_index_map.reserve(capacity);

//           }

//     private:
//         std::size_t const _capacity;
//         std::vector<Chunk<ChunkSizeInBytes>> _cache;
//         std::vector<std::size_t> _column_index_insert_order;
//         std::unordered_map<std::size_t, std::size_t> _column_index_to_cache_index_map; // column index to cache index
//         std::size_t _order_idx = 0;
// };

// template <typename ValueT, uint32_t ChunkSizeInBytes, class AccessPatternTag>
// class DeltaDecoder;

// template <typename ValueT, uint32_t ChunkSizeInBytes>
// class DeltaDecoder<ValueT, ChunkSizeInBytes, linear_access> {
//     using params_t = typename PlannerParams<ValueT, ChunkSizeInBytes, linear_access>::general_params_t;
//     using delta_t  = typename params_t::delta_type;

//     public:
//         DeltaDecoder(
//             Plan const & plan,
//             Column<ChunkSizeInBytes> & column,
//             PlannerParams<ValueT, ChunkSizeInBytes, linear_access> const & params,
//             size_t max_retention_window
//         )
//         : _reconstruction_cache(max_retention_window),
//           _plan(plan),
//           _column(column),
//           _params(params)
//         { }

//     private:
//         std::span<ValueT> reconstruct_chunk(std::size_t chunk_index) {
//             auto const parent_idx = _plan[chunk_index];
//             if (parent_idx == Plan::npos) {
//                 return _plan.template chunk_as_span<ValueT>(chunk_index);
//             }
//             auto [cache_span, parent_in_cache] = _reconstruction_cache.get_span(parent_idx);

//             auto base_chunk_span =
//                 (parent_in_cache)
//                 ? cache_span
//                 : _column.template chunk_as_span<ValueT>(parent_idx);

//             auto delta_chunk_span = _column.template chunk_as_span<delta_t>(chunk_index);
//             auto working_set_chunk_span = _working_set[_latest_write_index].template as_span<ValueT>();
//             std::memcpy(working_set_chunk_span.data(), base_chunk_span.data(), base_chunk_span.size_bytes());
//             for (auto const & delta: delta_chunk_span) {
//                 working_set_chunk_span[delta.offset] = delta.value;
//             }
//             _latest_write_index = (_latest_write_index + 1) % _max_retention_window;
//             _reconstructed_column_index_to_working_set_index
//             return working_set_chunk_span;
//         }
//     private:
//         ReconstructionCache<ValueT, ChunkSizeInBytes> _reconstruction_cache;
//         Plan const & _plan;
//         Column<ChunkSizeInBytes> & _column;
//         PlannerParams<ValueT, ChunkSizeInBytes, linear_access> const & _params;
// };