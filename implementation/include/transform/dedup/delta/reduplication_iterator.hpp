#pragma once

#include "transform/dedup/delta/reduplication_planner.hpp"
#include "transform/dedup/delta/reduplication_buffer.hpp"
#include "transform/dedup/delta/reduplication_worker.hpp"

namespace reduplication {
    template <class BufferCacheType, class DeltaEncodedColumnType>
    class SingleLinearReduplicationInputIterator {
        public:
            using ValueType = typename BufferCacheType::ValueType;
            consteval static size_t ChunkSizeBytes() { return BufferCacheType::ChunkSizeBytes(); }
            using DeltaType = typename DeltaEncodedColumnType::template delta_t<ValueType>;
            using ThreadPoolType = ReduplicationThreadPool<BufferCacheType, DeltaEncodedColumnType>;
            using PlannerType = reduplication::planner::ReduplicationPlanner;
        
            // --- Iterator traits ---
            using value_type = DevourableSpan<ValueType, SlotMetaData>;
            using difference_type = std::ptrdiff_t;
            using pointer = value_type*;
            using reference = value_type;   
            using iterator_category = std::input_iterator_tag;
            using iterator_concept = std::input_iterator_tag;
            struct sentinel_t {};

        public:
            reference operator*() noexcept {
                auto const chunk_id = _current_read_chunk_index;
                auto const & current_chunk = _delta_column->chunk(chunk_id);
                if (_reduplication_plan->has_chunk_mapping(chunk_id)) {
                    // A Tenant chunk is an empty delta to the main chain
                    auto const & chunk_position_descriptor = _reduplication_plan->get_chunk_position(chunk_id);
                    if (chunk_position_descriptor.read_from_local()) {
                        LOG_INFO_FMT("Reading chunk {} from local index {} of worker {}", chunk_id, chunk_position_descriptor.slot_index, chunk_position_descriptor.worker_id);
                        return _buffer_cache->get_thread_local_devourable_span(
                            current_chunk.is_mirror() ? current_chunk.mirror_parent_id() : chunk_id,
                            chunk_position_descriptor
                        );
                    } else {
                        LOG_INFO_FMT("Reading chunk {} from origin", chunk_id);
                        /* read_from_origin */
                        return value_type{
                            _delta_column->chunk(current_chunk.mirror_parent_id()).template as_span<ValueType const>()
                        };
                        // return _buffer_cache->get_tenant_devourable_span(
                        //     chunk_id,
                        //     chunk_position_descriptor.slot_index
                        // );

                    }
                } else if (!current_chunk.is_encoded()) {
                    if (_delta_column->tenant_has_delta(_tenant_id, chunk_id)) {
                        LOG_INFO_FMT("Reading chunk {} from tenant index {}", chunk_id, _current_tenant_read_idx);
                        return _buffer_cache->get_tenant_devourable_span(
                            chunk_id,
                            _current_tenant_read_idx++
                        );
                    } else {
                        // is Basepage
                        LOG_INFO_FMT("Reading chunk {} from as basepage", chunk_id);
                        return value_type{
                            current_chunk.template as_span<ValueType const>()
                        };
                    }
                } else  {
                    LOG_INFO_FMT("Reading chunk {} from tenant index {}", chunk_id, _current_tenant_read_idx);
                    return _buffer_cache->get_tenant_devourable_span(
                        chunk_id,
                        _current_tenant_read_idx++
                    );
                }
            }

            reference operator*() const noexcept {
                return const_cast<SingleLinearReduplicationInputIterator*>(this)->operator*();
            }

            SingleLinearReduplicationInputIterator& operator++() noexcept {
                ++_current_read_chunk_index;
                return *this;
            }

            SingleLinearReduplicationInputIterator operator++(int) noexcept {
                auto temp = *this;
                ++(*this);
                return temp;
            }

            friend bool operator==(SingleLinearReduplicationInputIterator const & it, sentinel_t) noexcept {
                return !it._delta_column || it._current_read_chunk_index >= it._num_chunks;
            }

            size_t physical_size_bytes() const noexcept {
                return sizeof(*this) + _reduplication_plan->physical_size_bytes() + _buffer_cache->physical_size_bytes();
            }

        public:
            #ifndef INCLUDE_PERF
            constexpr SingleLinearReduplicationInputIterator(
                DeltaEncodedColumnType const & delta_column,
                PlannerType const & reduplication_plan,
                BufferCacheType & buffer_cache,
                ThreadPoolType & thread_pool,
                size_t tenant_id = 0
            ) noexcept
            : _delta_column(&delta_column)
            , _buffer_cache(&buffer_cache)
            , _reduplication_plan(&reduplication_plan)
            , _current_read_chunk_index(0)
            , _num_chunks(delta_column.num_chunks())
            , _tenant_id(tenant_id)
            {
                thread_pool.submit(delta_column, reduplication_plan);
            }
            #else
            constexpr SingleLinearReduplicationInputIterator(
                DeltaEncodedColumnType const & delta_column,
                PlannerType const & reduplication_plan,
                BufferCacheType & buffer_cache,
                ThreadPoolType & thread_pool,
                std::optional<perf::MultiThreadEventCounter*> event_counters = std::nullopt,
                size_t tenant_id = 0
            ) noexcept
            : _delta_column(&delta_column)
            , _buffer_cache(&buffer_cache)
            , _reduplication_plan(&reduplication_plan)
            , _current_read_chunk_index(0)
            , _num_chunks(delta_column.num_chunks())
            , _event_counters(event_counters)
            , _tenant_id(tenant_id)
            {
                thread_pool.submit(delta_column, reduplication_plan, event_counters);
            }
            #endif


            SingleLinearReduplicationInputIterator(SingleLinearReduplicationInputIterator const&)            = default;
            SingleLinearReduplicationInputIterator& operator=(SingleLinearReduplicationInputIterator const&) = default;
            SingleLinearReduplicationInputIterator(SingleLinearReduplicationInputIterator&&)                 noexcept = default;
            SingleLinearReduplicationInputIterator& operator=(SingleLinearReduplicationInputIterator&&)      noexcept = default;
        private:
            DeltaEncodedColumnType const * _delta_column{nullptr};
            BufferCacheType * _buffer_cache{nullptr};
            PlannerType const * _reduplication_plan{nullptr};
            size_t _current_read_chunk_index{0};
            size_t _num_chunks{0};
            size_t _tenant_id{0};
            #ifdef INCLUDE_PERF
            std::optional<perf::MultiThreadEventCounter*> _event_counters;
            #endif
            size_t _current_tenant_read_idx{0};
    };



    template <class BufferCacheType, class DeltaEncodedColumnType>
    class TeamLinearReduplicationInputIterator {
        public:
            using ValueType = typename BufferCacheType::ValueType;
            consteval static size_t ChunkSizeBytes() { return BufferCacheType::ChunkSizeBytes(); }
            using DeltaType = typename DeltaEncodedColumnType::template delta_t<ValueType>;
            using ThreadPoolType = ReduplicationThreadPool<BufferCacheType, DeltaEncodedColumnType>;
            using PlannerType = reduplication::planner::ReduplicationPlanner;
        
            // --- Iterator traits ---
            using value_type = DevourableSpan<ValueType, SlotMetaData>;
            using difference_type = std::ptrdiff_t;
            using pointer = value_type*;
            using reference = value_type;   
            using iterator_category = std::input_iterator_tag;
            using iterator_concept = std::input_iterator_tag;
            struct sentinel_t {};

        public:            
            reference operator*() noexcept {
                auto const chunk_id = _current_read_chunk_index;
                auto const & current_chunk = _delta_column->chunk(chunk_id);
                if (_reduplication_plan->has_chunk_mapping(chunk_id)) {
                    // A Tenant chunk is an empty delta to the main chain
                    auto const & chunk_position_descriptor = _reduplication_plan->get_chunk_position(chunk_id);
                    if (chunk_position_descriptor.read_from_local()) {
                        LOG_INFO_FMT("Reading chunk {} from local index {} of worker {}", chunk_id, chunk_position_descriptor.slot_index, chunk_position_descriptor.worker_id);
                        return _buffer_cache->get_thread_local_devourable_span(
                            current_chunk.is_mirror() ? current_chunk.mirror_parent_id() : chunk_id,
                            chunk_position_descriptor
                        );
                    } else if (chunk_position_descriptor.read_from_shared()) {
                        LOG_INFO_FMT("Reading chunk {} from shared index {}", chunk_id, chunk_position_descriptor.slot_index);
                        return _buffer_cache->get_shared_devourable_span(
                            current_chunk.is_mirror() ? current_chunk.mirror_parent_id() : chunk_id,
                            chunk_position_descriptor
                        );
                    } else {
                        LOG_INFO_FMT("Reading chunk {} from origin", chunk_id);
                        /* read_from_origin */
                        return value_type{
                            _delta_column->chunk(current_chunk.mirror_parent_id()).template as_span<ValueType const>()
                        };
                        // return _buffer_cache->get_tenant_devourable_span(
                        //     chunk_id,
                        //     chunk_position_descriptor.slot_index
                        // );

                    }
                } else if (!current_chunk.is_encoded()) {
                    if (_delta_column->tenant_has_delta(_tenant_id, chunk_id)) {
                        LOG_INFO_FMT("Reading chunk {} from tenant index {}", chunk_id, _current_tenant_read_idx);
                        return _buffer_cache->get_tenant_devourable_span(
                            chunk_id,
                            _current_tenant_read_idx++
                        );
                    } else {
                        // is Basepage
                        LOG_INFO_FMT("Reading chunk {} from as basepage", chunk_id);
                        return value_type{
                            current_chunk.template as_span<ValueType const>()
                        };
                    }
                } else  {
                    LOG_INFO_FMT("Reading chunk {} from tenant index {}", chunk_id, _current_tenant_read_idx);
                    return _buffer_cache->get_tenant_devourable_span(
                        chunk_id,
                        _current_tenant_read_idx++
                    );
                }
            }
                
            reference operator*() const noexcept {
                return const_cast<TeamLinearReduplicationInputIterator*>(this)->operator*();
            }

            TeamLinearReduplicationInputIterator& operator++() noexcept {
                ++_current_read_chunk_index;
                return *this;
            }

            TeamLinearReduplicationInputIterator operator++(int) noexcept {
                auto temp = *this;
                ++(*this);
                return temp;
            }

            friend bool operator==(TeamLinearReduplicationInputIterator const & it, sentinel_t) noexcept {
                return !it._delta_column || it._current_read_chunk_index >= it._num_chunks;
            }


            size_t physical_size_bytes() const noexcept {
                return sizeof(*this) + _reduplication_plan->physical_size_bytes() + _buffer_cache->physical_size_bytes();
            }
        public:
            #ifndef INCLUDE_PERF
            constexpr TeamLinearReduplicationInputIterator(
                DeltaEncodedColumnType const & delta_column,
                PlannerType const & reduplication_plan,
                BufferCacheType & buffer_cache,
                ThreadPoolType & thread_pool,
                size_t tenant_id = 0
            ) noexcept
            : _delta_column(&delta_column)
            , _buffer_cache(&buffer_cache)
            , _reduplication_plan(&reduplication_plan)
            , _current_read_chunk_index(0)
            , _num_chunks(delta_column.num_chunks())
            , _tenant_id(tenant_id)
            {
                thread_pool.submit(delta_column, reduplication_plan);
            }
            #else
            constexpr TeamLinearReduplicationInputIterator(
                DeltaEncodedColumnType const & delta_column,
                PlannerType const & reduplication_plan,
                BufferCacheType & buffer_cache,
                ThreadPoolType & thread_pool,
                std::optional<perf::MultiThreadEventCounter*> event_counters = std::nullopt,
                size_t tenant_id = 0
            ) noexcept
            : _delta_column(&delta_column)
            , _buffer_cache(&buffer_cache)
            , _reduplication_plan(&reduplication_plan)
            , _current_read_chunk_index(0)
            , _num_chunks(delta_column.num_chunks())
            , _event_counters(event_counters)
            , _tenant_id(tenant_id)
            {
                thread_pool.submit(delta_column, reduplication_plan, event_counters);
            }
            #endif

            TeamLinearReduplicationInputIterator(TeamLinearReduplicationInputIterator const&)            = default;
            TeamLinearReduplicationInputIterator& operator=(TeamLinearReduplicationInputIterator const&) = default;
            TeamLinearReduplicationInputIterator(TeamLinearReduplicationInputIterator&&)                 noexcept = default;
            TeamLinearReduplicationInputIterator& operator=(TeamLinearReduplicationInputIterator&&)      noexcept = default;
        private:
            DeltaEncodedColumnType const * _delta_column{nullptr};
            BufferCacheType * _buffer_cache{nullptr};
            PlannerType const * _reduplication_plan{nullptr};
            size_t _current_read_chunk_index{0};
            size_t _num_chunks{0};
            size_t _tenant_id{0};
            #ifdef INCLUDE_PERF
            std::optional<perf::MultiThreadEventCounter*> _event_counters;
            #endif
            size_t _current_tenant_read_idx{0};
    };
}
