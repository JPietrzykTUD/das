#pragma once
#include <atomic>
#include <concepts>
#include <cstddef>
#include <format>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <queue>
#include <unordered_set>
#include <utility>
#include <vector>
#include <type_traits>
#include <set>
#include <fstream>

#include "transform/dedup/delta/delta_types.hpp"

#include <cstdio>
#include <memory>

struct PcloseDeleter {
    void operator()(FILE* f) const noexcept {
        if (f) pclose(f);
    }
};

using PipePtr = std::unique_ptr<FILE, PcloseDeleter>;
using PcloseFn = int(*)(FILE*);

using plan_chunk_idx_t = uint32_t;
template <class T>
concept TriviallyCopyable = std::is_trivially_copyable_v<T>;

namespace serialize_helper {
    inline bool write_bytes(std::ostream& os, void const * data, size_t size) {
        os.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
        return os.good();
    }
    inline bool read_bytes(std::istream& is, void * data, size_t size) {
        is.read(reinterpret_cast<char*>(data), static_cast<std::streamsize>(size));
        return is.good();
    }

    template <TriviallyCopyable T>
    inline bool write_value(std::ostream&, T const &);
    template <TriviallyCopyable T>
    inline bool read_value(std::istream&, T &);
    template <typename T>
    inline bool write_value(std::ostream&, std::vector<T> const &);
    template <typename T>
    inline bool read_value(std::istream&, std::vector<T> &);
    template <typename KeyT, typename ValueT>
    inline bool write_value(std::ostream&, std::unordered_map<KeyT, ValueT> const &);
    template <typename KeyT, typename ValueT>
    inline bool read_value(std::istream&, std::unordered_map<KeyT, ValueT> &);
    template <typename T>
    inline bool write_value(std::ostream&, std::unordered_set<T> const &);
    template <typename T>
    inline bool read_value(std::istream&, std::unordered_set<T> &);
    template <typename T>
    inline bool write_value(std::ostream&, std::set<T> const &);
    template <typename T>
    inline bool read_value(std::istream&, std::set<T> &);
    
    template <TriviallyCopyable T>
    inline bool write_value(std::ostream& os, T const& value) {
        return write_bytes(os, &value, sizeof(T));
    }

    template <TriviallyCopyable T>
    inline bool read_value(std::istream& is, T & value) {
        is.read(reinterpret_cast<char*>(&value), static_cast<std::streamsize>(sizeof(T)));
        return is.good();
    }

    template <typename T>
    inline bool write_value(std::ostream& os, std::vector<T> const& vec) {
        size_t size = vec.size();
        if (!write_value(os, size)) {
            return false;
        }
        if (size > 0) {
            return write_bytes(os, vec.data(), sizeof(T) * size);
        }
        return true;
    }

    template <typename T>
    inline bool read_value(std::istream& is, std::vector<T> & vec) {
        size_t size = 0;
        if (!read_value(is, size)) {
            return false;
        }
        vec.resize(size);
        if (size > 0) {
            return read_bytes(is, vec.data(), sizeof(T) * size);
        }
        return true;
    }

    template <typename KeyT, typename ValueT>
    inline bool write_value(std::ostream& os, std::unordered_map<KeyT, ValueT> const & map) {
        size_t size = map.size();
        if (!write_value(os, size)) {
            return false;
        }
        if (size > 0) {
            for (auto const & [k, v]: map) {
                if (!write_value(os, k)) {
                    return false;
                }
                if (!write_value(os, v)) {
                    return false;
                }
            }
        }
        return true;
    }

    template <typename KeyT, typename ValueT>
    inline bool read_value(std::istream& is,  std::unordered_map<KeyT, ValueT> & map) {
        size_t size = 0;
        if (!read_value(is, size)) {
            return false;
        }
        for (size_t i = 0; i < size; ++i) {
            KeyT k;
            ValueT v;
            if (!read_value(is, k)) {
                return false;
            }
            if (!read_value(is, v)) {
                return false;
            }
            map.emplace(std::move(k), std::move(v));
        }
        return true;
    }

    template <typename T>
    inline bool write_value(std::ostream& os, std::unordered_set<T> const & set) {
        size_t size = set.size();
        if (!write_value(os, size)) {
            return false;
        }
        if (size > 0) {
            for (auto const & v: set) {
                if (!write_value(os, v)) {
                    return false;
                }
            }
        }
        return true;
    }

    template <typename T>
    inline bool read_value(std::istream& os, std::unordered_set<T> & set) {
        size_t size = 0;
        if (!read_value(os, size)) {
            return false;
        }
        for (size_t i = 0; i < size; ++i) {
            T v;
            if (!read_value(os, v)) {
                return false;
            }
            set.insert(std::move(v));
        }
        return true;
    }

    template <typename T>
    inline bool write_value(std::ostream& os, std::set<T> const & set) {
        size_t size = set.size();
        if (!write_value(os, size)) {
            return false;
        }
        if (size > 0) {
            for (auto const & v: set) {
                if (!write_value(os, v)) {
                    return false;
                }
            }
        }
        return true;
    }

    template <typename T>
    inline bool read_value(std::istream& os, std::set<T> & set) {
        size_t size = 0;
        if (!read_value(os, size)) {
            return false;
        }
        for (size_t i = 0; i < size; ++i) {
            T v;
            if (!read_value(os, v)) {
                return false;
            }
            set.insert(std::move(v));
        }
        return true;
    }
}


/**
 * @brief A delta-encoding plan for a sequence of chunks.
 *
 * A plan is a *forest* (set of trees) over chunks 0..M-1 using parents pointers.
 * For chunk @c j:
 *  - @c parents[j] == npos  => j is a base chunk (stored raw).
 *  - @c parents[j] == i     => j is delta-encoded against its parent i (i < j).
 *
 */
struct ChunkDeltaPlan {
    using value_type = plan_chunk_idx_t;
    using container_type = std::vector<value_type>;
    using size_type = container_type::size_type;
    using difference_type = container_type::difference_type;
    using reference = container_type::reference;
    using const_reference = container_type::const_reference;
    using pointer = container_type::pointer;
    using const_pointer = container_type::const_pointer;
    using iterator = container_type::iterator;
    using const_iterator = container_type::const_iterator;
    using reverse_iterator = container_type::reverse_iterator;
    using const_reverse_iterator = container_type::const_reverse_iterator;

    // Sentinel for "no parent" (i.e., the chunk is a base page).
    static constexpr plan_chunk_idx_t npos = static_cast<plan_chunk_idx_t>(-1);

    /**
     * @brief Parent links for each chunk.
     *
     * Size is the number of chunks (M). The value at index j is either npos
     * (chunk j is a base) or an index i < j (chunk j delta-encodes from i).
     * Chunk ID is of type uint32_t, so we can address 4.194.304 chunks (with at least 4KB data),
     * resulting in a maximum size of 16TB data.
     */
    size_t _chunk_count = 0;
    std::vector<plan_chunk_idx_t> parents;
    std::unordered_map<plan_chunk_idx_t, std::unordered_set<plan_chunk_idx_t>> in_edges;
    std::unordered_map<plan_chunk_idx_t, std::set<plan_chunk_idx_t>> empty_delta_supernode;
    std::unordered_map<plan_chunk_idx_t, plan_chunk_idx_t> mirror_nodes;
    std::vector<size_t> child_counts;
    std::vector<size_t> transitive_child_counts;
    std::vector<size_t> delta_counts;
    std::vector<size_t> chain_lengths;
    size_t _last_chunk_value_count;
    size_t _plan_size;

    [[nodiscard]] bool serialize(std::ostream& os) const {
        using namespace serialize_helper;
        if (!write_value(os, _chunk_count)) {
            return false;
        }
        if (!write_value(os, parents)) {
            return false;
        }
        if (!write_value(os, in_edges)) {
            return false;
        }
        if (!write_value(os, empty_delta_supernode)) {
            return false;
        }
        if (!write_value(os, mirror_nodes)) {
            return false;
        }
        if (!write_value(os, child_counts)) {
            return false;
        }
        if (!write_value(os, transitive_child_counts)) {
            return false;
        }
        if (!write_value(os, delta_counts)) {
            return false;
        }
        if (!write_value(os, chain_lengths)) {
            return false;
        }
        if (!write_value(os, _last_chunk_value_count)) {
            return false;
        }
        if (!write_value(os, _plan_size)) {
            return false;
        }
        return true;
    }

    static ChunkDeltaPlan deserialize(std::istream& is) {
        ChunkDeltaPlan plan;
        using namespace serialize_helper;
        if (!read_value(is, plan._chunk_count)) {
            throw std::runtime_error("Failed to deserialize ChunkDeltaPlan: unable to read _chunk_count");
        }
        if (!read_value(is, plan.parents)) {
            throw std::runtime_error("Failed to deserialize ChunkDeltaPlan: unable to read parents");
        }
        if (!read_value(is, plan.in_edges)) {
            throw std::runtime_error("Failed to deserialize ChunkDeltaPlan: unable to read in_edges");
        }
        if (!read_value(is, plan.empty_delta_supernode)) {
            throw std::runtime_error("Failed to deserialize ChunkDeltaPlan: unable to read empty_delta_supernode");
        }
        if (!read_value(is, plan.mirror_nodes)) {
            throw std::runtime_error("Failed to deserialize ChunkDeltaPlan: unable to read mirror_nodes");
        }
        if (!read_value(is, plan.child_counts)) {
            throw std::runtime_error("Failed to deserialize ChunkDeltaPlan: unable to read child_counts");
        }
        if (!read_value(is, plan.transitive_child_counts)) {
            throw std::runtime_error("Failed to deserialize ChunkDeltaPlan: unable to read transitive_child_counts");
        }
        if (!read_value(is, plan.delta_counts)) {
            throw std::runtime_error("Failed to deserialize ChunkDeltaPlan: unable to read delta_counts");
        }
        if (!read_value(is, plan.chain_lengths)) {
            throw std::runtime_error("Failed to deserialize ChunkDeltaPlan: unable to read chain_lengths");
        }
        if (!read_value(is, plan._last_chunk_value_count)) {
            throw std::runtime_error("Failed to deserialize ChunkDeltaPlan: unable to read _last_chunk_value_count");
        }
        if (!read_value(is, plan._plan_size)) {
            throw std::runtime_error("Failed to deserialize ChunkDeltaPlan: unable to read _plan_size");
        }
        return plan;
    }

    auto get_chain_length(plan_chunk_idx_t chunk_idx) const -> size_t {
        return chain_lengths[chunk_idx];
    }

    auto get_max_chain_length() const -> size_t {
        return *std::max_element(chain_lengths.begin(), chain_lengths.end());
    }

    [[nodiscard]] size_t last_chunk_value_count() const noexcept {
        return _last_chunk_value_count;
    }

    ChunkDeltaPlan() noexcept = default;
    explicit ChunkDeltaPlan(std::size_t num_chunks) noexcept
        : _chunk_count(num_chunks), _last_chunk_value_count(0), _plan_size(0) {
        _plan_size = num_chunks;
        parents.resize(num_chunks, 0);
        child_counts.resize(num_chunks, 0);
        transitive_child_counts.resize(num_chunks, 0);
        delta_counts.resize(num_chunks, 0);
        chain_lengths.resize(num_chunks, 0);
        for (size_t i = 0; i < num_chunks; ++i) {
            in_edges = {};
        }
    }

    size_t chunk_count() const noexcept {
        return _chunk_count;
    }

    static ChunkDeltaPlan deep_copy(ChunkDeltaPlan const& other) {
        ChunkDeltaPlan copy;
        copy.parents = other.parents;
        copy.in_edges = other.in_edges;
        copy.delta_counts = other.delta_counts;
        copy._last_chunk_value_count = other._last_chunk_value_count;
        copy._plan_size = other._plan_size;
        copy.child_counts = other.child_counts;
        copy.chain_lengths = other.chain_lengths;
        return copy;
    }

    void add(ChunkDeltaPlan::value_type parent_id, ChunkDeltaPlan::value_type base_id, size_t delta_count) {
        parents[base_id] = parent_id;
        if (parent_id != ChunkDeltaPlan::npos) {
            in_edges[parent_id].insert(base_id);
            
            delta_counts[base_id] = delta_count;
            ++child_counts[parent_id];
            if (delta_count == 0) {
                size_t last_zero_delta_parent = parent_id;
                size_t current_parent = parent_id;
                size_t parent_deltas = 0;
                

                while (parent_deltas == 0) {
                    parent_deltas = (current_parent == ChunkDeltaPlan::npos) ? std::numeric_limits<size_t>::max() : delta_counts[current_parent];
                    if (parent_deltas == 0) {
                        last_zero_delta_parent = current_parent;
                        current_parent = parents[current_parent];
                    }
                }
                if (current_parent == ChunkDeltaPlan::npos) {
                    current_parent = last_zero_delta_parent;
                }
                empty_delta_supernode[current_parent].insert(base_id);
                mirror_nodes[base_id] = current_parent;
                if (current_parent != parent_id && current_parent != ChunkDeltaPlan::npos) {
                    ++transitive_child_counts[current_parent];
                }

                // chain_lengths[base_id] = chain_lengths[current_parent];
                chain_lengths[base_id] = chain_lengths[parent_id];

            } else {
                if (mirror_nodes.contains(parent_id)) {
                    ++transitive_child_counts[mirror_nodes.at(parent_id)];
                }
                chain_lengths[base_id] = (chain_lengths[parent_id] + 1);
            }
        } else {
            delta_counts[base_id] = 0;
        }
    }

    void concurrent_add(ChunkDeltaPlan::value_type parent_id, ChunkDeltaPlan::value_type base_id, size_t delta_count) {
        parents[base_id] = parent_id;
        if (parent_id != ChunkDeltaPlan::npos) {
            delta_counts[base_id] = delta_count;
            // multiple threads can add children of the same parent concurrently
            std::atomic_ref<size_t> child_count_atomic(child_counts[parent_id]);
            child_count_atomic.fetch_add(1, std::memory_order_relaxed);
        } else {
            delta_counts[base_id] = 0;
        }
    }

    void concurrent_finalize(bool do_empty_delta_compaction) {
        // Add all in_edges
        for (size_t chunk_id = 0; chunk_id < _chunk_count; ++chunk_id) {
            const size_t delta_count = delta_counts[chunk_id];
            const size_t parent_id = parents[chunk_id];
            if (parent_id != ChunkDeltaPlan::npos) {
                in_edges[parent_id].insert(chunk_id);
                if (do_empty_delta_compaction) {
                    if (delta_count == 0) {
                        size_t last_zero_delta_parent = parent_id;
                        size_t current_parent = parent_id;
                        size_t parent_deltas = 0;

                        while (parent_deltas == 0) {
                            parent_deltas = (current_parent == ChunkDeltaPlan::npos) ? std::numeric_limits<size_t>::max() : delta_counts[current_parent];
                            if (parent_deltas == 0) {
                                last_zero_delta_parent = current_parent;
                                current_parent = parents[current_parent];
                            }
                        }
                        if (current_parent == ChunkDeltaPlan::npos) {
                            current_parent = last_zero_delta_parent;
                        }
                        empty_delta_supernode[current_parent].insert(chunk_id);
                        mirror_nodes[chunk_id] = current_parent;
                        if (current_parent != parent_id && current_parent != ChunkDeltaPlan::npos) {
                            ++transitive_child_counts[current_parent];
                        }
                    } else {
                        if (mirror_nodes.contains(parent_id)) {
                            ++transitive_child_counts[mirror_nodes.at(parent_id)];
                        }
                    }
                }
            }
        }
    }

    void to_graphviz(const size_t reject_threshold, const std::string fname, bool empty_delta_compaction, bool render = false, const std::string ext = "") {
        auto add_to_frontier = [](size_t node, std::vector<bool>& visited, std::queue<size_t>& frontier, std::unordered_map<plan_chunk_idx_t, std::unordered_set<plan_chunk_idx_t>>& in_edges) {
            if (in_edges.contains(node)) {
                for (size_t target : in_edges.at(node)) {
                    if (!visited[target]) {
                        frontier.push(target);
                        visited[target] = true;
                    }
                }
            }
        };
        std::vector<std::string> subgraphs;
        size_t cluster_idx = 0;

        for (auto [i, parent] : parents | std::views::enumerate) {
            if (parent == ChunkDeltaPlan::npos) {
                std::stringstream ss;
                ss << "subgraph cluster_" << cluster_idx++ << " {" << std::endl
                   << " color=\"black\";" << std::endl;
                std::vector<bool> visited;
                visited.resize(_plan_size);
                std::queue<size_t> frontier;
                // Add Root as visited
                visited[i] = true;
                // Add all known in-edges as visited
                add_to_frontier(i, visited, frontier, in_edges);
                while (!frontier.empty()) {
                    auto current = frontier.front();
                    frontier.pop();
                    add_to_frontier(current, visited, frontier, in_edges);

                    if (empty_delta_compaction) {
                        // We only need to draw an edge for physical nodes
                        if (delta_counts[current] > 0) {
                            const auto current_parent = parents[current];
                            if (mirror_nodes.find(current_parent) != mirror_nodes.end()) {
                                // Parrent is an empty-delta-chain node, which is not present
                                ss << " " << current << " -> " << mirror_nodes[current_parent] << ";" << std::endl;
                            } else {
                                // Parrent is physically reconstructable
                                ss << " " << current << " -> " << parents[current] << ";" << std::endl;
                            }
                        } else {
                            // std::cout << "Skipping Node " << current << " as Mirror." << std::endl;
                        }
                    } else {
                        ss << " " << current << " -> " << parents[current] << ";" << std::endl;
                    }
                }
                ss << "} " << std::endl;
                subgraphs.emplace_back(ss.str());
            }
        }

        // std::cerr << "write to " << fname << ".dot" << std::endl;
        std::ofstream dotfile(fname + ".dot", std::ios::trunc);
        dotfile << "digraph \"Plan\" {" << std::endl;

        dotfile << " no_deltas [shape=circle, penwidth=1,style=filled,fillcolor=\"#FFFFFF\"];" << std::endl;
        dotfile << " max_deltas [shape=circle, penwidth=1,style=filled,fillcolor=\"#858585\"];" << std::endl;
        auto get_gradient = [](double ratio) -> std::string {
            const size_t base_val = 255;                                            // White
            const double target_val = 85;                                           // Some grey
            const uint16_t ratio_val = base_val - ratio * (base_val - target_val);  // Interpolate
            std::stringstream rgb;
            rgb << "#" << std::hex << ratio_val << ratio_val << ratio_val;
            return rgb.str();
        };

        for (size_t i = 0; i < parents.size(); ++i) {
            std::string shape;
            double pwidth;
            std::string color;
            const bool is_basepage = parents[i] == ChunkDeltaPlan::npos;
            if (is_basepage) {
                shape = "cylinder";
                pwidth = 2.5;
                color = get_gradient(0);
            } else {
                shape = "circle";
                pwidth = 1.0;
                color = get_gradient(static_cast<double>(delta_counts[i]) / reject_threshold);
            }
            if (delta_counts[i] > 0 || is_basepage) {
                if (empty_delta_compaction) {
                    auto super_node = empty_delta_supernode.find(i);
                    if (super_node != empty_delta_supernode.end()) {
                        std::stringstream labelstream;
                        size_t count = 0;
                        labelstream << "<b>" << i << "</b><br/>";
                        for (auto mirror_child : super_node->second) {
                            labelstream << mirror_child << " ";
                            if (++count % 5 == 0) {
                                labelstream << "<br/>";
                            }
                        }
                        labelstream << "<br/>(+" << super_node->second.size() << " mirrors)";
                        dotfile << std::format("  {} [shape={}, penwidth={}, style=filled, fillcolor=\"{}\", label=<{}>];", i, shape, pwidth, color, labelstream.str()) << std::endl;
                    } else {
                        dotfile << std::format("  {} [shape={}, penwidth={}, style=filled, fillcolor=\"{}\"];", i, shape, pwidth, color) << std::endl;
                    }

                } else {
                    dotfile << std::format("  {} [shape={}, penwidth={}, style=filled, fillcolor=\"{}\"];", i, shape, pwidth, color) << std::endl;
                }
            }
        }
        dotfile << std::endl;

        for (auto& sg : subgraphs) {
            dotfile << sg << std::endl;
        }

        dotfile << "}" << std::endl;
        dotfile.close();

        if (render) {
            std::vector<std::string> exts;
            if (ext.empty()) {
                exts = {"png", "pdf"};
            } else {
                exts.push_back(ext);
            }
            for (auto e : exts) {
                const std::string cmd(std::format("dot -T{} {}.dot -o {}.{}", e, fname, fname, e));
                std::string result;
                // std::unique_ptr<FILE, decltype(&pclose)> pipe(popen(cmd.c_str(), "r"), pclose);
                std::unique_ptr<FILE, PcloseFn> pipe(popen(cmd.c_str(), "r"),
                                     static_cast<PcloseFn>(pclose));
                if (!pipe) {
                    throw std::runtime_error("popen() failed!");
                }
            }
        }
    }

    /**
     * @brief Compute the estimated heap size of the plan.
     *
     * This includes the size of the parents vector and the ChunkDeltaPlan object itself.
     * For calculating the size of the vector we use its capacity.
     */
    __attribute__((always_inline)) inline auto heap_size(this auto&& self) {
        return self.parents.capacity() * sizeof(typename decltype(parents)::value_type) + sizeof(decltype(self));
    }

    template <size_t ChunkSizeInBytes, size_t DeltaSize, typename DataT = uint64_t>
    size_t get_size_per_chunk(size_t chunk_idx) const {
        if (parents[chunk_idx] == npos) {
            if (chunk_idx == parents.size() - 1) {
                return _last_chunk_value_count * sizeof(DataT);
            }
            return ChunkSizeInBytes;
        }
        return delta_counts[chunk_idx] * DeltaSize;
    }

    [[nodiscard]] iterator begin() noexcept { return parents.begin(); }
    [[nodiscard]] const_iterator begin() const noexcept { return parents.begin(); }
    [[nodiscard]] const_iterator cbegin() const noexcept { return parents.cbegin(); }

    [[nodiscard]] iterator end() noexcept { return parents.end(); }
    [[nodiscard]] const_iterator end() const noexcept { return parents.end(); }
    [[nodiscard]] const_iterator cend() const noexcept { return parents.cend(); }

    [[nodiscard]] reverse_iterator rbegin() noexcept { return parents.rbegin(); }
    [[nodiscard]] const_reverse_iterator rbegin() const noexcept { return parents.rbegin(); }
    [[nodiscard]] const_reverse_iterator crbegin() const noexcept { return parents.crbegin(); }

    [[nodiscard]] reverse_iterator rend() noexcept { return parents.rend(); }
    [[nodiscard]] const_reverse_iterator rend() const noexcept { return parents.rend(); }
    [[nodiscard]] const_reverse_iterator crend() const noexcept { return parents.crend(); }

    [[nodiscard]] size_type size() const noexcept { return parents.size(); }
    [[nodiscard]] bool empty() const noexcept { return parents.empty(); }
    [[nodiscard]] pointer data() noexcept { return parents.data(); }
    [[nodiscard]] const_pointer data() const noexcept { return parents.data(); }
    [[nodiscard]] reference operator[](size_type i) noexcept { return parents[i]; }
    [[nodiscard]] const_reference operator[](size_type i) const noexcept { return parents[i]; }
    [[nodiscard]] reference front() noexcept { return parents.front(); }
    [[nodiscard]] const_reference front() const noexcept { return parents.front(); }
    [[nodiscard]] reference back() noexcept { return parents.back(); }
    [[nodiscard]] const_reference back() const noexcept { return parents.back(); }
};

struct linear_access {};
struct random_access {};
template <class T>
concept AccessPattern =
    std::same_as<T, linear_access> || std::same_as<T, random_access>;

template <typename ValueT, uint32_t ChunkSizeInBytes, AccessPattern AccessPatternTag>
struct GeneralChunkDeltaPlannerConstants {
    using value_type = ValueT;
    static constexpr uint32_t chunk_size = ChunkSizeInBytes;
    static constexpr uint32_t chunk_element_count = ChunkSizeInBytes / sizeof(ValueT);
    static constexpr size_t element_bytes = sizeof(ValueT);
    using delta_type = Delta<ValueT, smallest_uint_t<chunk_element_count>>;
    static constexpr size_t delta_record_bytes = sizeof(delta_type);
    using access_pattern_tag = AccessPatternTag;
};

template <class F, class... Args>
concept DeltaEstimatorFor =
    std::regular_invocable<const F&, Args...> &&
    std::convertible_to<std::invoke_result_t<const F&, Args...>, std::size_t>;

template <class F, class... Args>
concept CostEstimatorFor =
    std::regular_invocable<const F&, Args...> &&
    std::totally_ordered<std::invoke_result_t<const F&, Args...>>;

template <typename ValueT, uint32_t ChunkSizeInBytes, class AccessPatternTag, class DeltaEstimateFun, class CostEstimateFun>
struct ChunkDeltaPlanConfig {
    using general_params_t = GeneralChunkDeltaPlannerConstants<ValueT, ChunkSizeInBytes, AccessPatternTag>;


    [[no_unique_address]] DeltaEstimateFun _delta_estimator;
    [[no_unique_address]] CostEstimateFun _cost_estimator;
    size_t const _partition_count;
    size_t const _reject_delta_count;
    size_t const _min_distance;
    size_t const _max_chain_length;


    template <class... Args>
    constexpr decltype(auto) count_deltas(Args&&... args) const
        requires DeltaEstimatorFor<DeltaEstimateFun, Args...>
    {
        return std::invoke(_delta_estimator, std::forward<Args>(args)...);
    }

    constexpr bool can_be_delta(ChunkDeltaPlan const& plan, size_t const chunk_idx) const {
        size_t const chunks_per_partition = (plan.chunk_count() / _partition_count);
        if ((chunk_idx % chunks_per_partition) == 0) {
            // if chunk is first in partition, we enforce base chunk
            return false;
        }
        return true;
    }

    constexpr bool accept_candidate(size_t const delta_count) const {
        return delta_count < _reject_delta_count;
    }

    constexpr bool accept_candidate_linear_concurrent(const size_t base_idx, const size_t candidate_idx, size_t const delta_count, size_t const chunk_element_count) const {
        const bool accept_delta = delta_count < _reject_delta_count;
        const bool accept_distance = (base_idx - candidate_idx) >= _min_distance;
        const size_t delta_bytes = delta_count * general_params_t::delta_record_bytes;
        const bool smaller_than_base = delta_bytes < (chunk_element_count * sizeof(ValueT));
        return smaller_than_base && accept_delta && accept_distance;
    }

    constexpr bool accept_candidate_linear(
        ChunkDeltaPlan const & plan, const size_t base_idx, const size_t candidate_idx, size_t const delta_count, size_t const chunk_element_count
    ) const {
        const bool accept_delta = delta_count < _reject_delta_count;
        const bool accept_chain_length = ((plan.get_chain_length(candidate_idx) + 1) < _max_chain_length);
        const bool accept_distance = (base_idx - candidate_idx) >= _min_distance;
        const size_t delta_bytes = delta_count * general_params_t::delta_record_bytes;
        const bool smaller_than_base = delta_bytes < (chunk_element_count * sizeof(ValueT));
        return smaller_than_base && accept_delta && accept_distance && accept_chain_length;        
    }

    constexpr bool accept_candidate(ChunkDeltaPlan& plan, const size_t base_idx, const size_t candidate_idx, const size_t delta_count, size_t const chunk_element_count) const {
        const bool accept_delta_and_non_parent = (plan.parents[candidate_idx] != base_idx) && (delta_count < _reject_delta_count);
        bool no_cycle = true;
        ChunkDeltaPlan::value_type tmp_node = (candidate_idx < plan.parents.size()) ? candidate_idx : ChunkDeltaPlan::npos;
        while (tmp_node != ChunkDeltaPlan::npos) {
            if ((tmp_node > plan.parents.size()) || (tmp_node < plan.parents.size() && plan.parents[tmp_node] == ChunkDeltaPlan::npos)) {
                break;
            } else if (tmp_node == base_idx) {
                no_cycle = false;
                break;
            }
            tmp_node = plan.parents[tmp_node];
        }
        const size_t delta_bytes = delta_count * general_params_t::delta_record_bytes;
        const bool smaller_than_base = delta_bytes < (chunk_element_count * sizeof(ValueT));
        return smaller_than_base && accept_delta_and_non_parent && no_cycle;
    }

    template <class... Args>
    constexpr decltype(auto) estimate_costs(Args&&... args) const
        requires CostEstimatorFor<CostEstimateFun, Args...>
    {
        return std::invoke(_cost_estimator, std::forward<Args>(args)...);
    }
};

template <class ValueT, uint32_t ChunkSizeInBytes, class AccessPatternTag,
          class DeltaEstimateFun, class CostEstimateFun>
constexpr auto create_chunk_delta_plan_config(AccessPatternTag tag,
                                              DeltaEstimateFun d, CostEstimateFun c, size_t partition_count = 1, double max_delta = 0.8, size_t min_distance = 1, size_t max_chain_length = std::numeric_limits<size_t>::max())
    -> ChunkDeltaPlanConfig<ValueT, ChunkSizeInBytes, AccessPatternTag, DeltaEstimateFun, CostEstimateFun> {
    size_t const reject_delta_count = static_cast<size_t>(static_cast<double>(GeneralChunkDeltaPlannerConstants<ValueT, ChunkSizeInBytes, AccessPatternTag>::chunk_element_count) * max_delta);
    return ChunkDeltaPlanConfig<ValueT, ChunkSizeInBytes, AccessPatternTag, DeltaEstimateFun, CostEstimateFun>(
        std::move(d), std::move(c), partition_count, reject_delta_count, min_distance, max_chain_length);
}

struct ChunkDeltaPlanMetrics {
    ChunkDeltaPlanMetrics() = default;
    explicit ChunkDeltaPlanMetrics(ChunkDeltaPlan const& plan)
    : base_chunks(0),
      delta_chunks(0),
      min_chain_length(std::numeric_limits<size_t>::max()),
      max_chain_length(0),
      avg_chain_length(0.0),
      min_delta_count(std::numeric_limits<size_t>::max()),
      max_delta_count(0),    
      avg_delta_count_complete(0.0),
      avg_delta_count_deltas_only(0.0),
      empty_delta_chunks(0),
      total_delta_count(0),
      super_node_count(0)
    {
        size_t chain_sum = 0;
        std::vector<uint32_t> chains(plan.parents.size(), 0);
        for (auto [chunk_id, parent] : std::views::enumerate(plan.parents)) {
            if (parent == ChunkDeltaPlan::npos) {
                ++base_chunks;
            } else {
                ++delta_chunks;
                auto const delta_count = plan.delta_counts[chunk_id];
                if (delta_count == 0) {
                    // Empty-delta chunk
                    chains[chunk_id] = chains[parent];
                    ++empty_delta_chunks;
                } else {
                    chains[chunk_id] = chains[parent] + 1;
                }
                chain_sum += chains[chunk_id];
                if (chains[chunk_id] > max_chain_length) {
                    max_chain_length = chains[chunk_id];
                }
                if (chains[chunk_id] < min_chain_length) {
                    min_chain_length = chains[chunk_id];
                }
                total_delta_count += delta_count;
                if (delta_count > max_delta_count) {
                    max_delta_count = delta_count;
                }
                if (delta_count < min_delta_count) {
                    min_delta_count = delta_count;
                }

            }
            if ((plan.child_counts[chunk_id] + plan.transitive_child_counts[chunk_id]) > 1) {
                ++super_node_count;
            }
        }
        avg_chain_length = static_cast<double>(chain_sum) / static_cast<double>(plan.parents.size());

        avg_delta_count_complete = static_cast<double>(total_delta_count) / static_cast<double>(plan.parents.size());
        avg_delta_count_deltas_only = (delta_chunks == 0) ? 0.0 : static_cast<double>(total_delta_count) / static_cast<double>(delta_chunks);
    }

    nlohmann::json to_json() const {
        return {
            {"base_chunks", base_chunks},
            {"delta_chunks", delta_chunks},
            {"avg_chain_length", avg_chain_length},
            {"min_chain_length", min_chain_length},
            {"max_chain_length", max_chain_length},
            {"min_delta_count", min_delta_count},
            {"max_delta_count", max_delta_count},
            {"avg_delta_count_complete", avg_delta_count_complete},
            {"avg_delta_count_deltas_only", avg_delta_count_deltas_only},
            {"empty_delta_chunks", empty_delta_chunks},
            {"super_node_count", super_node_count},
            {"total_delta_count", total_delta_count}};
    }

    size_t base_chunks{};
    size_t delta_chunks{};
    size_t min_chain_length{};
    size_t max_chain_length{};
    double avg_chain_length{};
    size_t min_delta_count{};
    size_t max_delta_count{};
    double avg_delta_count_complete{};
    double avg_delta_count_deltas_only{};
    size_t empty_delta_chunks{};
    size_t total_delta_count{};
    size_t super_node_count{0};
};
