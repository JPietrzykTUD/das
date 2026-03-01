#pragma once

#include <memory>
#include <new>
#include <ranges>


#include "memory/column.hpp"
#include "transform/dedup/delta/delta_types.hpp"
#include "transform/dedup/planner/planner_types.hpp"
#include "transform/dedup/memory/delta_column_traits.hpp"
#include "transform/dedup/delta/reduplication_buffer.hpp"
// #include "transform/dedup/delta/utils2.hpp"
// #include "transform/dedup/delta/utils3.hpp"

template <typename ParentIdT = std::uint32_t,
          ParentIdT NposVal  = std::numeric_limits<ParentIdT>::max()>
class DeltaChunk : public MemoryChunk {
    public:
        using traits = DeltaEncodedChunkTraits;
    public:
        explicit DeltaChunk(uint32_t size_in_bytes,
                            std::align_val_t alignment = std::align_val_t{64})
            : MemoryChunk(size_in_bytes, alignment),
              _parent_id(NposVal) {}
              
        explicit DeltaChunk(ParentIdT parent_id,
                            uint32_t size_in_bytes,
                            std::align_val_t alignment)
            : MemoryChunk(size_in_bytes, alignment),
              _parent_id(parent_id) {}

        // Steal bytes from a raw Chunk.
        explicit DeltaChunk(Chunk&& ch) noexcept {
            auto parts = std::move(ch).release_raw();
            _data      = std::move(parts.data);
            _size      = parts.size;
            _parent_id = NposVal;
            _mirror_parent_id = NposVal;
        }

        DeltaChunk(DeltaChunk const&)            = delete;
        DeltaChunk& operator=(DeltaChunk const&) = delete;
        DeltaChunk(DeltaChunk&&)                 noexcept = default;
        DeltaChunk& operator=(DeltaChunk&&)      noexcept = default;

        using MemoryChunk::as_span;
        using MemoryChunk::data;
        using MemoryChunk::element_count;
        using MemoryChunk::release_raw;
        using MemoryChunk::resize;
        using MemoryChunk::size_bytes;

        std::size_t physical_size() const noexcept {
            return MemoryChunk::physical_size() + sizeof(ParentIdT)*2 + sizeof(size_t);
        }
        // Delta metadata
        ParentIdT        parent_id() const noexcept { return _parent_id; }
        ParentIdT        mirror_parent_id() const noexcept { return _mirror_parent_id; }
        bool             is_encoded() const noexcept { return _parent_id != NposVal; }
        bool             is_mirror() const noexcept { return _mirror_parent_id != NposVal; }
        size_t           children_count() const noexcept { return _child_count; }
        void             set_child_count(size_t c) noexcept { _child_count = c; }

        // If this chunk is an EmptyDelta offender, it should be portrayed by its mirror parent.
        void set_mirror_parent( ParentIdT mirror_parent ) {
            _mirror_parent_id = mirror_parent;
        }

        void             set_parent_id(ParentIdT pid) noexcept { _parent_id = pid; }
        static constexpr ParentIdT npos() noexcept { return NposVal; }

    private:
        ParentIdT _parent_id{ NposVal };
        size_t    _child_count{0};
        ParentIdT _mirror_parent_id{ NposVal };
};
using DeltaOrRawChunk = DeltaChunk<>;

template <uint32_t ChunkSizeInBytes>
class DeltaEncodedColumn : public Column<ChunkSizeInBytes, DeltaOrRawChunk> {
    private:
        std::size_t _delta_chunks_count{0};
        std::size_t _last_chunk_value_count{0};
        // N_TENANTS x N_CHUNKS
        std::vector<std::vector<DeltaOrRawChunk>> _tenant_deltas;
    public:
        using traits = DeltaEncodedColumnTraits<ChunkSizeInBytes>;
        template <typename T>
        using delta_t = typename traits::template delta_t<T>;
        using Base = Column<ChunkSizeInBytes, DeltaOrRawChunk>;
        using Base::Base; // inherit Column's constructors

        // Optional: re-expose frequently used Base members (not strictly needed)
        using Base::num_chunks;
        using Base::chunk;
        using Base::chunks;
        using Base::chunk_as_span;
        using Base::size_bytes;
        using Base::physical_size_bytes;
        using Base::alignment;

        // Iterator alias specialized for this DeltaEncodedColumn
        // template <typename ValueT>
        // using Iterator = LinearDecoderInputIterator<ValueT, ChunkSizeInBytes, DeltaEncodedColumn<ChunkSizeInBytes>>;
        // template <typename ValueT>
        // using IteratorV3 = LinearReduplicationInputIterator<ValueT, ChunkSizeInBytes, DeltaEncodedColumn<ChunkSizeInBytes>, SingleStreamSlotMeta>;

        void increase_delta_chunk_count() {
            ++_delta_chunks_count;
        }

        auto delta_chunks_count() const noexcept {
            return _delta_chunks_count;
        }

        void set_last_chunk_value_count(std::size_t count) {
            _last_chunk_value_count = count;
        }

        std::size_t last_chunk_value_count() const noexcept {
            return _last_chunk_value_count;
        }

        // template <typename Iter, typename Sent>
        // struct PrefetchableRange {
        //     Iter it;
        //     Sent sent;

        //     // Prefetch/prime API (call this explicitly at the right time)
        //     void prefetch() { it.prefetch(); }

        //     // Range API
        //     Iter begin() { return it; }           // returns a (copied) iterator
        //     Sent end()  const { return sent; }

        //     // Optional: const-qualified begin if you need it
        //     Iter begin() const { return it; }
        // };

        // template <typename ValueT>
        // [[nodiscard]] 
        // auto decode_range(std::size_t maximum_window_size, std::size_t worker_count = 1, std::size_t consumer_count = 1) const 
        // -> PrefetchableRange<Iterator<ValueT>, typename Iterator<ValueT>::sentinel_t>
        // {
        //     using Iter     = Iterator<ValueT>;
        //     using Sentinel = typename Iterator<ValueT>::sentinel_t;
        //     return PrefetchableRange<Iter, Sentinel>{
        //         Iter(*this, maximum_window_size, worker_count, consumer_count),
        //         Sentinel{}
        //     };
        // }

        // template <typename ValueT>
        // [[nodiscard]] 
        // auto decode_range(std::size_t maximum_window_size, ChunkDecoderThreadPool & thread_pool, std::size_t consumer_count = 1) const 
        // -> PrefetchableRange<Iterator<ValueT>, typename Iterator<ValueT>::sentinel_t>
        // {
        //     using Iter     = Iterator<ValueT>;
        //     using Sentinel = typename Iterator<ValueT>::sentinel_t;
        //     return PrefetchableRange<Iter, Sentinel>{
        //         Iter(*this, maximum_window_size, thread_pool, consumer_count),
        //         Sentinel{}
        //     };
        // }

        template <
            class ReduplicationExecutionPlannerType, 
            class BufferCacheType, 
            class ReduplicationThreadPoolType,
            class Iter,
            class Sentinel = typename Iter::sentinel_t
        >
        [[nodiscard]] 
        auto decode_range_v3(
            ReduplicationExecutionPlannerType const & execution_plan, 
            BufferCacheType & buffer_cache,
            ReduplicationThreadPoolType & thread_pool,
            size_t tenant_id = 0
            #ifdef INCLUDE_PERF
            ,std::optional<perf::MultiThreadEventCounter*> event_counters = std::nullopt
            #endif
        ) const 
        -> std::ranges::subrange<Iter, Sentinel>
        {
            return std::ranges::subrange<Iter, Sentinel>{
                Iter(
                    *this, 
                    execution_plan, 
                    buffer_cache, 
                    thread_pool, 
                    #ifdef INCLUDE_PERF
                    event_counters, 
                    #endif
                    tenant_id
                ),
                Sentinel{}
            };
        }

        void to_graphviz() const {
            std::ofstream dot("encoded_column.dot", std::ios::trunc);
            dot << "digraph G {" << std::endl;
            auto chs = chunks();
            for ( size_t i = 0; i < chs.size(); ++i ) {
                auto& chunk = chs[i];
                if (chunk.parent_id() != chunk.npos()) {
                    dot << "  " << i << " -> " << chunk.parent_id() << ";" << std::endl;
                }
            }
            dot << "}" << std::endl;
        }
        
        template<typename T>
        auto get(const size_t idx) const {
            const auto chs = chunks();
            const size_t normalizer = ChunkSizeInBytes / sizeof(T);
            const size_t chunk_idx = idx / normalizer;
            const uint16_t chunk_pos = idx % normalizer;
            delta_t<T> cmp{chunk_pos,0};
            if (!chs[chunk_idx].is_encoded()) {
                return chs[chunk_idx].template as_span<T>()[chunk_pos];
            }
            size_t current_idx = chunk_idx;
            while (chs[current_idx].is_encoded()) {
                auto parent_span = chs[current_idx].template as_span<delta_t<T>>();
                auto delta = std::lower_bound( parent_span.begin(), parent_span.end(), cmp );
                // Since its the lower bound, we can also get an element thats greater than our requested index, 
                // iff there is no delta at the requested index
                if ( delta != parent_span.end() && (*delta)._offset == chunk_pos ) {
                    return (*delta)._delta;
                }
                current_idx = chs[current_idx].parent_id();
            }
            return chs[current_idx].template as_span<T>()[chunk_pos];
        }

        // std::vector<std::vector<DeltaOrRawChunk>> _tenant_deltas;
        template<typename T>
        auto tenant_chunk_as_span(size_t const tenant_id, size_t const chunk_id) const {
            return _tenant_deltas[tenant_id][chunk_id].template as_span<T>();
        }

        bool tenant_has_delta(size_t const tenant_id, size_t const chunk_id) const {
            return _tenant_deltas[tenant_id][chunk_id].size_bytes() > 0;
        }

        std::span<const DeltaOrRawChunk> get_span_for_tenant(const size_t tenant_id) const {
            assert(tenant_id < _tenant_deltas.size());
            return std::span(_tenant_deltas[tenant_id].begin(), _tenant_deltas[tenant_id].size());
        }

        void set_optional_tenant_deltas(std::vector<std::vector<DeltaOrRawChunk>>&& deltas) {
            _tenant_deltas = std::move(deltas);
        }

        size_t physical_size_tenant_bytes() const {
            size_t total = 0;
            for (const auto& tenant_chunks : _tenant_deltas) {
                for (const auto& chunk : tenant_chunks) {
                    total += chunk.physical_size();
                }
            }
            return total;
        }
};