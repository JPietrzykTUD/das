#pragma once

#include <cstdint>
#include <ranges>
#include <thread>

#include "memory/column.hpp"
#include "memory/iterators.hpp"
#include "transform/dedup/planner/planner_types.hpp"

template <class PlanConfigT, class LeftExtent, class RightExtent>
auto plan_linear_chunk_delta_deduplication(
    Column<PlanConfigT::general_params_t::chunk_size> const& column,
    PlanConfigT const& config, LeftExtent left_extent, RightExtent right_extent,
    bool do_edge_compensation = true,
    size_t partition_start = 0, size_t partition_end = std::numeric_limits<size_t>::max()
) {
    auto chunk_window_view = windowed_chunks(
        column.template spans<typename PlanConfigT::general_params_t::value_type>(partition_start, partition_end), 
        left_extent, right_extent, do_edge_compensation
    );
    const size_t num_chunks = column.num_chunks();
    ChunkDeltaPlan plan{num_chunks};

    auto const max_window_size = [](LeftExtent l, RightExtent r, size_t chunk_count) {
        if constexpr (std::integral<LeftExtent> && std::integral<RightExtent>) {
            return static_cast<size_t>(l + r);
        } else {
            return chunk_count - 1;
        }
    }(left_extent, right_extent, num_chunks);

    for (auto [current_chunk_idx, current_chunk, neighbor_chunk_iterable] : chunk_window_view) {
        double best_cost = std::numeric_limits<double>::infinity();
        ChunkDeltaPlan::value_type best_parent_id = ChunkDeltaPlan::npos;
        decltype(config.count_deltas(current_chunk, current_chunk)) best_delta_count = std::numeric_limits<decltype(config.count_deltas(current_chunk, current_chunk))>::max();
        if (!config.can_be_delta(plan, current_chunk_idx)) {
            plan.add(ChunkDeltaPlan::npos, current_chunk_idx, 0);
            continue;
        }
        for (auto [neighbor_chunk_idx, neighbor_chunk] : neighbor_chunk_iterable) {
            // std::cout << "Considering chunk " << current_chunk_idx << "(" << current_chunk.data() << ") with neighbor " << neighbor_chunk_idx << "(" << neighbor_chunk.data() << ")" << std::endl;
            auto const delta_count = config.count_deltas(current_chunk, neighbor_chunk);
            if (config.accept_candidate_linear(plan, current_chunk_idx, neighbor_chunk_idx, delta_count, current_chunk.size())) {
                auto const cost_estimate = config.estimate_costs(
                    delta_count,
                    // PlanConfigT::general_params_t::chunk_element_count,
                    (std::max(current_chunk_idx, neighbor_chunk_idx) - std::min(current_chunk_idx, neighbor_chunk_idx))
                    // max_window_size
                );
                if (cost_estimate < best_cost) {
                    best_cost = cost_estimate;
                    best_parent_id = neighbor_chunk_idx;
                    best_delta_count = delta_count;
                }
                if (best_delta_count == 0) {
                    // cannot do better than this
                    break;
                }
            }
        }
        plan.add(best_parent_id, current_chunk_idx, best_delta_count);
    }
    plan._last_chunk_value_count = column.back().template element_count<typename PlanConfigT::general_params_t::value_type>();
    return plan;
}


static inline std::uint64_t W(std::uint64_t i) noexcept {
    // prefix work for rows [0, i): sum_{r=0}^{i-1} r
    return i * (i - 1) / 2;
}

static std::uint64_t invW(std::uint64_t t) {
    // Find largest i such that W(i) <= t (i in [0..])
    // i ~ floor((1 + sqrt(1 + 8t)) / 2)
    long double x = (1.0L + std::sqrt(1.0L + 8.0L * (long double)t)) / 2.0L;
    std::uint64_t i = (std::uint64_t)x;

    // Correct for rounding
    while (i > 0 && W(i) > t) --i;
    while (W(i + 1) <= t) ++i;
    return i;
}

template <class PlanConfigT, class LeftExtent, class RightExtent>
auto plan_linear_chunk_delta_deduplication_concurrent(
    Column<PlanConfigT::general_params_t::chunk_size> const& column,
    PlanConfigT const& config, LeftExtent left_extent, RightExtent right_extent,
    bool do_edge_compensation = true,
    size_t concurrency = (std::thread::hardware_concurrency() ? (std::thread::hardware_concurrency() >> 1) : 1),
    size_t partition_start = 0, size_t partition_end = std::numeric_limits<size_t>::max()
) {
    auto chunk_window_view = windowed_chunks(column.template spans<typename PlanConfigT::general_params_t::value_type>(partition_start, partition_end), left_extent, right_extent, do_edge_compensation);
    const size_t num_chunks = column.num_chunks();
    concurrency = std::min(concurrency, num_chunks);
    ChunkDeltaPlan plan{num_chunks};
    
    auto const max_window_size = [](LeftExtent l, RightExtent r, size_t chunk_count) {
        if constexpr (std::integral<LeftExtent> && std::integral<RightExtent>) {
            return static_cast<size_t>(l + r);
        } else {
            return chunk_count - 1;
        }
    }(left_extent, right_extent, num_chunks);

    auto concurrent_loop = [&](const size_t tid) {
        size_t chunk_id = tid;
        while (chunk_id < num_chunks) {
            if (!config.can_be_delta(plan, chunk_id)) {
                plan.concurrent_add(ChunkDeltaPlan::npos, chunk_id, 0);
                chunk_id += concurrency;
                continue;
            }
            auto current_chunk = std::get<1>(chunk_window_view[chunk_id]);
            auto neighbor_chunk_iterable = std::get<2>(chunk_window_view[chunk_id]);
            double best_cost = std::numeric_limits<double>::infinity();
            ChunkDeltaPlan::value_type best_parent_id = ChunkDeltaPlan::npos;
            decltype(config.count_deltas(current_chunk, current_chunk)) best_delta_count = std::numeric_limits<decltype(config.count_deltas(current_chunk, current_chunk))>::max();
            for (auto [neighbor_chunk_idx, neighbor_chunk] : neighbor_chunk_iterable) {
                auto const delta_count = config.count_deltas(current_chunk, neighbor_chunk);
                if (config.accept_candidate_linear_concurrent(chunk_id, neighbor_chunk_idx, delta_count, current_chunk.size())) {
                    auto const cost_estimate = config.estimate_costs(
                        delta_count,
                        (std::max(chunk_id, neighbor_chunk_idx) - std::min(chunk_id, neighbor_chunk_idx))
                    );
                    if (cost_estimate < best_cost) {
                        best_cost = cost_estimate;
                        best_parent_id = neighbor_chunk_idx;
                        best_delta_count = delta_count;
                    }
                    if (best_delta_count == 0) {
                        // cannot do better than this
                        break;
                    }
                }
            }
            plan.concurrent_add(best_parent_id, chunk_id, best_delta_count);
            chunk_id += concurrency;
        }
    };
    /*
    auto concurrent_loop = [&](const size_t thread_partition_start, const size_t thread_partition_end) {
        for (size_t thread_idx = thread_partition_start; thread_idx < thread_partition_end; ++thread_idx) {
            auto current_chunk_idx = std::get<0>(chunk_window_view[thread_idx]);
            auto current_chunk = std::get<1>(chunk_window_view[thread_idx]);
            auto neighbor_chunk_iterable = std::get<2>(chunk_window_view[thread_idx]);

            double best_cost = std::numeric_limits<double>::infinity();
            ChunkDeltaPlan::value_type best_parent_id = ChunkDeltaPlan::npos;
            decltype(config.count_deltas(current_chunk, current_chunk)) best_delta_count = std::numeric_limits<decltype(config.count_deltas(current_chunk, current_chunk))>::max();
            if (!config.can_be_delta(plan, current_chunk_idx)) {
                plan.concurrent_add(ChunkDeltaPlan::npos, current_chunk_idx, 0);
                continue;
            }
            for (auto [neighbor_chunk_idx, neighbor_chunk] : neighbor_chunk_iterable) {
                // std::cout << "Considering chunk " << current_chunk_idx << "(" << current_chunk.data() << ") with neighbor " << neighbor_chunk_idx << "(" << neighbor_chunk.data() << ")" << std::endl;
                auto const delta_count = config.count_deltas(current_chunk, neighbor_chunk);
                if (config.accept_candidate_linear_concurrent(current_chunk_idx, neighbor_chunk_idx, delta_count, current_chunk.size())) {
                    auto const cost_estimate = config.estimate_costs(
                        delta_count,
                        // PlanConfigT::general_params_t::chunk_element_count,
                        (std::max(current_chunk_idx, neighbor_chunk_idx) - std::min(current_chunk_idx, neighbor_chunk_idx))
                        // max_window_size
                    );
                    if (cost_estimate < best_cost) {
                        best_cost = cost_estimate;
                        best_parent_id = neighbor_chunk_idx;
                        best_delta_count = delta_count;
                    }
                }
                if (best_delta_count == 0) {
                    // cannot do better than this
                    break;
                }
            }
            plan.concurrent_add(best_parent_id, current_chunk_idx, best_delta_count);
        }
    };
    */
    
    std::vector<std::thread> pool;
    // const size_t chunks_per_thread = std::ceil((static_cast<double>(num_chunks) / concurrency));
    for (size_t t_id = 0; t_id < concurrency; ++t_id) {
        // const size_t t_start = t_id * chunks_per_thread;
        // const size_t t_end = ((t_start + chunks_per_thread) > num_chunks) ? num_chunks : (t_start + chunks_per_thread);
        // pool.emplace_back(concurrent_loop, t_start, t_end);
        pool.emplace_back(concurrent_loop, t_id);
    }
    for (auto& worker : pool) {
        worker.join();
    }

    plan.concurrent_finalize(true);

    plan._last_chunk_value_count = column.back().template element_count<typename PlanConfigT::general_params_t::value_type>();
    return plan;
}

template <class PlanConfigT, class LeftExtent, class RightExtent>
auto plan_linear_chunk_delta_deduplication_concurrent_chain_aware(
    Column<PlanConfigT::general_params_t::chunk_size> const& column,
    PlanConfigT const& config, LeftExtent left_extent, RightExtent right_extent,
    bool do_edge_compensation = true,
    size_t concurrency = (std::thread::hardware_concurrency() ? (std::thread::hardware_concurrency() >> 1) : 1),
    size_t partition_start = 0, size_t partition_end = std::numeric_limits<size_t>::max()
) {
    auto chunk_window_view = windowed_chunks(column.template spans<typename PlanConfigT::general_params_t::value_type>(partition_start, partition_end), left_extent, right_extent, do_edge_compensation);
    const size_t num_chunks = column.num_chunks();
    concurrency = std::min(concurrency, num_chunks);
    ChunkDeltaPlan plan{num_chunks};
    
    auto const max_window_size = [](LeftExtent l, RightExtent r, size_t chunk_count) {
        if constexpr (std::integral<LeftExtent> && std::integral<RightExtent>) {
            return static_cast<size_t>(l + r);
        } else {
            return chunk_count - 1;
        }
    }(left_extent, right_extent, num_chunks);


    struct NeighborInfo {
        plan_chunk_idx_t neighbor_chunk_idx;
        size_t delta_count;
    };
    struct ByDeltaThenChunk {
        bool operator()(NeighborInfo const& a, NeighborInfo const& b) const noexcept {
            if (a.delta_count < b.delta_count) {
                return true;
            } else if (a.delta_count > b.delta_count) {
                return false;
            } else {
                if (a.neighbor_chunk_idx > b.neighbor_chunk_idx) {
                    return true;
                } 
                return false;
            }
        }
    };
    using NeighborSet = std::set<NeighborInfo, ByDeltaThenChunk>;
    std::vector<NeighborSet> chunk_accepted_neighbors(num_chunks);

    auto concurrent_loop = [&](const size_t tid) {
        size_t chunk_id = tid;
        while (chunk_id < num_chunks) {
            auto current_chunk_idx = std::get<0>(chunk_window_view[chunk_id]);

            if (!config.can_be_delta(plan, current_chunk_idx)) {
                chunk_id += concurrency;
                continue;
            }
            
            auto current_chunk = std::get<1>(chunk_window_view[chunk_id]);
            auto neighbor_chunk_iterable = std::get<2>(chunk_window_view[chunk_id]);
            auto & ranked_candidates = chunk_accepted_neighbors[current_chunk_idx];
            for (auto [neighbor_chunk_idx, neighbor_chunk]: neighbor_chunk_iterable) {
                auto const delta_count = config.count_deltas(current_chunk, neighbor_chunk);
                if (config.accept_candidate_linear_concurrent(current_chunk_idx, neighbor_chunk_idx, delta_count, current_chunk.size())) {
                    ranked_candidates.insert(NeighborInfo{static_cast<plan_chunk_idx_t>(neighbor_chunk_idx), delta_count});
                }
            }

            chunk_id += concurrency;
        }
    };

    std::vector<std::thread> pool;
    for (size_t t_id = 0; t_id < concurrency; ++t_id) {
        pool.emplace_back(concurrent_loop, t_id);
    }
    for (auto& worker : pool) {
        worker.join();
    }

    for (size_t chunk_idx = 0; chunk_idx < num_chunks; ++chunk_idx) {
        auto& ranked_candidates = chunk_accepted_neighbors[chunk_idx];
        if (ranked_candidates.empty()) {
            plan.add(ChunkDeltaPlan::npos, chunk_idx, 0);
        } else {
            bool added = false;
            for (const auto& candidate : ranked_candidates) {
                if (config.accept_candidate_linear(plan, chunk_idx, candidate.neighbor_chunk_idx, candidate.delta_count, column.chunk(chunk_idx).template element_count<typename PlanConfigT::general_params_t::value_type>())) {
                    plan.add(candidate.neighbor_chunk_idx, chunk_idx, candidate.delta_count);
                    added = true;
                    break;
                }
            }
            if (!added) {
                plan.add(ChunkDeltaPlan::npos, chunk_idx, 0);
            }
        }
    }
    plan._last_chunk_value_count = column.back().template element_count<typename PlanConfigT::general_params_t::value_type>();
    return plan;
}


template <class PlanConfigT, typename... Args>
auto plan_chunk_random_delta_deduplication(Column<PlanConfigT::general_params_t::chunk_size> const& column, PlanConfigT const& config, Args&&... args) {
    auto chunk_window_view = windowed_chunks(column.template spans<typename PlanConfigT::general_params_t::value_type>(), std::forward<Args>(args)...);
    const size_t num_chunks = column.num_chunks();
    ChunkDeltaPlan plan{num_chunks};

    for (auto [current_chunk_idx, current_chunk, neighbor_chunk_iterable] : chunk_window_view) {
        double best_cost = std::numeric_limits<double>::infinity();
        ChunkDeltaPlan::value_type best_parent_id = ChunkDeltaPlan::npos;
        decltype(config.count_deltas(current_chunk, current_chunk)) best_delta_count = std::numeric_limits<decltype(config.count_deltas(current_chunk, current_chunk))>::max();
        for (auto [neighbor_chunk_idx, neighbor_chunk] : neighbor_chunk_iterable) {
            auto const delta_count = config.count_deltas(current_chunk, neighbor_chunk);
            if (config.accept_candidate(plan, current_chunk_idx, neighbor_chunk_idx, delta_count, current_chunk.size())) {
                auto const cost_estimate = config.estimate_costs(plan, delta_count, current_chunk_idx, neighbor_chunk_idx);
                if (cost_estimate < best_cost) {
                    best_cost = cost_estimate;
                    best_parent_id = neighbor_chunk_idx;
                    best_delta_count = delta_count;
                }
            }
        }
        plan.add(best_parent_id, current_chunk_idx, best_delta_count);
    }
    plan._last_chunk_value_count = column.back().template element_count<typename PlanConfigT::general_params_t::value_type>();
    return plan;
}
