#pragma once
#include <limits>
#include <cstdint>
#include <cstddef>
#include <vector>
#include <algorithm>
#include <ranges>
#include <unordered_map>
#include <optional>


#include "transform/dedup/memory/delta_column_traits.hpp"
#include "misc/utils.hpp"

namespace reduplication {
    using ChunkIdType = typename DeltaEncodedChunkTraits::ParentIdType;
    using SlotIdType = size_t;
    using WorkerIdType = size_t;
    constexpr static SlotIdType nslot   = std::numeric_limits<SlotIdType>::max();
    constexpr static ChunkIdType nchunk = std::numeric_limits<ChunkIdType>::max();
    constexpr static WorkerIdType nworker = std::numeric_limits<WorkerIdType>::max();
    
    struct ChunkPositionDescriptor {
        enum class ReadIndicator : uint8_t {
            Local = 0,
            Shared = 1,
            Origin = 2
        };

        WorkerIdType worker_id;
        SlotIdType   slot_index;
        ReadIndicator read_indicator;

        bool read_from_local() const {
            return read_indicator == ReadIndicator::Local;
        }
        bool read_from_shared() const {
            return read_indicator == ReadIndicator::Shared;
        }
        bool read_from_origin() const {
            return read_indicator == ReadIndicator::Origin;
        }
    };
}

namespace reduplication::planner {
    class SlotDescriptor {
        public:
            constexpr SlotDescriptor() noexcept:
                _current_chunk_id (nchunk)
                ,_dependent_workitems_count (0)
            {}
            void update(
                ChunkIdType const chunk_id,
                size_t const dependent_workitems_count
            ) {
                _current_chunk_id = chunk_id;
                _dependent_workitems_count = dependent_workitems_count;
            }
            ChunkIdType get_current_chunk_id() const {
                return _current_chunk_id;
            }
            size_t get_dependent_workitems_count() const {
                return _dependent_workitems_count;
            }
            void decrement_dependent_workitems_count() {
                --_dependent_workitems_count;
            }
        private:
            ChunkIdType      _current_chunk_id;
            size_t           _dependent_workitems_count;
    };

    class CacheStateDescriptor {
        public:
            size_t updates_count() const noexcept {
                return _update_counter;
            }
            size_t slots_count() const noexcept {
                return _slots.size();
            }

            // size_t get_overwritable_slot_index(
            //     ChunkIdType const chunk_id,
            //     SlotIdType const avoid_slot_index
            // ) {
            //     ChunkIdType max_distance = std::numeric_limits<ChunkIdType>::min();
            //     size_t max_slot_index = nslot;
            //     for (auto const & [index, slot]: std::views::enumerate(_slots)) {
            //         if (index == avoid_slot_index) {
            //             continue;
            //         }
            //         if (slot.get_current_chunk_id() == nchunk) {
            //             return index;
            //         }
            //         if (slot.get_dependent_workitems_count() > 0) {
            //             continue;
            //         }
            //         ChunkIdType distance = chunk_id - slot.get_current_chunk_id();
            //         if (distance > max_distance) {
            //             max_distance = distance;
            //             max_slot_index = index;
            //         }
            //     }
            //     if (max_distance > _max_chunk_distance) {
            //         return max_slot_index;
            //     }
            //     if (_may_resize) {
            //         _slots.emplace_back();
            //         return _slots.size() - 1;
            //     } else {
            //         fprintf(stderr, "Error: No overwritable slot found in non-resizable cache!\n");
            //         exit(1);
            //     }
            // }
            virtual size_t get_overwritable_slot_index(
                ChunkIdType const chunk_id
            ) {
                ChunkIdType max_distance = std::numeric_limits<ChunkIdType>::min();
                size_t max_slot_index = nslot;
                for (auto const & [index, slot]: std::views::enumerate(_slots)) {
                    if (slot.get_current_chunk_id() == nchunk) {
                        return index;
                    }
                    if (slot.get_dependent_workitems_count() > 0) {
                        continue;
                    }
                    ChunkIdType distance = chunk_id - slot.get_current_chunk_id();
                    if (distance > max_distance) {
                        max_distance = distance;
                        max_slot_index = index;
                    }
                }
                if (max_distance != std::numeric_limits<ChunkIdType>::min()) {
                    return max_slot_index;
                }
                if (_may_resize) {
                // if (true) {
                    _slots.emplace_back();
                    return _slots.size() - 1;
                } else {
                    fprintf(stderr, "Error: No overwritable slot found in non-resizable cache!\n");
                    exit(1);
                }
            }
            std::optional<SlotIdType> search_for_chunk_id(
                ChunkIdType const chunk_id
            ) const {
                for (auto const & [index, slot]: std::views::enumerate(_slots)) {
                    if (slot.get_current_chunk_id() == chunk_id) {
                        return index;
                    }
                }
                return std::nullopt;
            }
            ChunkIdType update_slot(
                size_t const slot_index,
                ChunkIdType const chunk_id,
                size_t const dependent_workitems_count
            ) {
                const auto current_occupant_chunk_id = _slots[slot_index].get_current_chunk_id();
                _slots[slot_index].update(chunk_id, dependent_workitems_count);
                ++_update_counter;
                if(current_occupant_chunk_id == nchunk){
                    return nchunk;
                } else {
                    return current_occupant_chunk_id;
                }
            }
            void decrement_slot_dependent_workitems_count(
                size_t const slot_index
            ) {
                _slots[slot_index].decrement_dependent_workitems_count();
            }

            std::vector<SlotDescriptor> const & slots() const noexcept {
                return _slots;
            }


        public:
            constexpr explicit CacheStateDescriptor(
                size_t const max_chunk_distance,
                size_t const initial_slots = 0,
                bool const may_resize = true
            ): _slots(initial_slots)
              ,_max_chunk_distance (max_chunk_distance)
              ,_update_counter (0)
              ,_may_resize (may_resize)
            {}
        protected:
            std::vector<SlotDescriptor> _slots;
        private:
            size_t const                _max_chunk_distance;
            size_t                      _update_counter; // for tracking load of this cache
            bool const                 _may_resize;
    };

    class TenantCacheStateDescriptor : public CacheStateDescriptor {
        using CacheStateDescriptor::CacheStateDescriptor;
        public:
            size_t get_overwritable_slot_index (
                ChunkIdType const chunk_id
            ) override {
                return running_slot_idx++ % _slots.size();
            };

        private:
            size_t running_slot_idx = 0;
    };
    
    class WorkerLocalPoolCacheStateDescriptor {
        public:
            using LookupResultType = std::pair<WorkerIdType, SlotIdType>;
        public:
            constexpr explicit WorkerLocalPoolCacheStateDescriptor(
                size_t const nworkers,
                size_t const max_chunk_distance,
                size_t const initial_slots = 2
            ):
                _cache_per_worker (nworkers, CacheStateDescriptor(max_chunk_distance, initial_slots))
            {}
            constexpr explicit WorkerLocalPoolCacheStateDescriptor(
                size_t const max_chunk_distance,
                std::vector<size_t> cache_slots_per_worker
            ) {
                _cache_per_worker.reserve(cache_slots_per_worker.size());
                for (auto const slots_count: cache_slots_per_worker) {
                    _cache_per_worker.emplace_back(
                        CacheStateDescriptor(max_chunk_distance, slots_count, false)
                    );
                }
            }
            size_t slots_count_per_worker(WorkerIdType const worker_id) const {
                return _cache_per_worker[worker_id].slots_count();
            }
            std::optional<LookupResultType> search_for_chunk_id(
                ChunkIdType const chunk_id
            ) {
                for (auto const & [tid, worker_cache]: std::views::enumerate(_cache_per_worker)) {
                    auto const slot_index = worker_cache.search_for_chunk_id(chunk_id);
                    if (slot_index.has_value()) {
                        return LookupResultType{tid, *slot_index};
                    }
                }
                return std::nullopt;
            }
            CacheStateDescriptor & get_cache(WorkerIdType const worker_id) {
                return _cache_per_worker[worker_id];
            }
            WorkerIdType get_worker_with_least_updates() const {
                auto min_element_it = std::min_element(
                    _cache_per_worker.cbegin(),
                    _cache_per_worker.cend(),
                    [](auto const & a, auto const & b) {
                        return a.updates_count() < b.updates_count();
                    }
                );
                return std::distance(
                    _cache_per_worker.cbegin(),
                    min_element_it
                );
            }
            std::vector<size_t> cache_slots_per_worker() const {
                std::vector<size_t> result;
                result.reserve(_cache_per_worker.size());
                for (auto const & worker_cache: _cache_per_worker) {
                    result.push_back(worker_cache.slots_count());
                }
                return result;
            }
            size_t total_slots_count() const {
                size_t total = 0;
                for (auto const & worker_cache: _cache_per_worker) {
                    total += worker_cache.slots_count();
                }
                return total;
            }
        private:
            std::vector<CacheStateDescriptor> _cache_per_worker;
    };

    namespace detail {
        enum class ReadMode : std::uint8_t {
            Invalid = 0,   // default
            Local   = 1,
            Shared  = 2,
            Origin  = 3,
            Tenant  = 4,
            _max_value = Tenant
        };

        enum class WriteMode : std::uint8_t {
            Invalid = 0,   // default
            Local   = 1,
            Shared  = 2,
            Tenant  = 3,
            _max_value = Tenant
        };

        // Packed: bits [1:0] = ReadMode, bits [3:2] = WriteMode
        enum class ReadWriteMode : std::uint8_t {
            Invalid = 0 // Read=Invalid, Write=Invalid
        };

        constexpr std::uint8_t READ_SHIFT  = 0;
        constexpr std::uint8_t WRITE_SHIFT = bitmap_enum::bits_needed<ReadMode>();

        constexpr std::uint8_t READ_MASK  = (bitmap_enum::get_mask<ReadMode>() << READ_SHIFT);
        constexpr std::uint8_t WRITE_MASK = (bitmap_enum::get_mask<WriteMode>() << WRITE_SHIFT);

        constexpr ReadWriteMode make_read_write(ReadMode r, WriteMode w) noexcept {
            const std::uint8_t v =
                (static_cast<std::uint8_t>(bitmap_enum::to_under(r)) << READ_SHIFT) |
                (static_cast<std::uint8_t>(bitmap_enum::to_under(w)) << WRITE_SHIFT);
            return static_cast<ReadWriteMode>(v);
        }

        constexpr ReadMode get_read_mode(ReadWriteMode rw) noexcept {
            const std::uint8_t r = (static_cast<std::uint8_t>(bitmap_enum::to_under(rw)) & READ_MASK) >> READ_SHIFT;
            return static_cast<ReadMode>(r);
        }

        constexpr WriteMode get_write_mode(ReadWriteMode rw) noexcept {
            const std::uint8_t w = (static_cast<std::uint8_t>(bitmap_enum::to_under(rw)) & WRITE_MASK) >> WRITE_SHIFT;
            return static_cast<WriteMode>(w);
        }

        constexpr ReadWriteMode set_read_mode(ReadWriteMode rw, ReadMode r) noexcept {
            const std::uint8_t v =
                (static_cast<std::uint8_t>(bitmap_enum::to_under(rw)) & static_cast<std::uint8_t>(~READ_MASK)) |
                (static_cast<std::uint8_t>(bitmap_enum::to_under(r)) << READ_SHIFT);
            return static_cast<ReadWriteMode>(v);
        }

        constexpr ReadWriteMode set_write_mode(ReadWriteMode rw, WriteMode w) noexcept {
            const std::uint8_t v =
                (static_cast<std::uint8_t>(bitmap_enum::to_under(rw)) & static_cast<std::uint8_t>(~WRITE_MASK)) |
                (static_cast<std::uint8_t>(bitmap_enum::to_under(w)) << WRITE_SHIFT);
            return static_cast<ReadWriteMode>(v);
        }

        // Comparisons: rw == ReadMode::X means "read field equals X"
        constexpr bool operator==(ReadWriteMode rw, ReadMode r) noexcept {
            return get_read_mode(rw) == r;
        }
        constexpr bool operator==(ReadMode r, ReadWriteMode rw) noexcept { return rw == r; }
        constexpr bool operator!=(ReadWriteMode rw, ReadMode r) noexcept { return !(rw == r); }
        constexpr bool operator!=(ReadMode r, ReadWriteMode rw) noexcept { return !(rw == r); }

        // Comparisons: rw == WriteMode::X means "write field equals X"
        constexpr bool operator==(ReadWriteMode rw, WriteMode w) noexcept {
            return get_write_mode(rw) == w;
        }
        constexpr bool operator==(WriteMode w, ReadWriteMode rw) noexcept { return rw == w; }
        constexpr bool operator!=(ReadWriteMode rw, WriteMode w) noexcept { return !(rw == w); }
        constexpr bool operator!=(WriteMode w, ReadWriteMode rw) noexcept { return !(rw == w); }

        // --- Example usage ---
        static const char* to_string(ReadMode m) {
            switch (m) {
                case ReadMode::Invalid: return "Read.Invalid";
                case ReadMode::Local:   return "Read.Local";
                case ReadMode::Shared:  return "Read.Shared";
                case ReadMode::Origin:  return "Read.Origin";
                case ReadMode::Tenant:  return "Read.Tenant";
            }
            return "Read.(unknown)";
        }

        static const char* to_string(WriteMode m) {
            switch (m) {
                case WriteMode::Invalid: return "Write.Invalid";
                case WriteMode::Local:   return "Write.Local";
                case WriteMode::Shared:  return "Write.Shared";
                case WriteMode::Tenant:  return "Write.Tenant";
            }
            return "Write.(unknown)";
        }

    }
    
    class WorkPlanDescriptor;
    class ReduplicationPlanner;
    class WorkItemDescriptor {
        friend WorkPlanDescriptor;
        public:
            using ReadWriteMode = detail::ReadWriteMode;
        public:
            constexpr WorkItemDescriptor(
                ChunkIdType const chunk_id,
                ChunkIdType const parent_chunk_id,
                size_t const size_in_bytes,
                size_t const reduplicated_values_count,
                size_t const dependent_workitems_count,
                bool inplace_update = false
            ):
                _size_in_bytes (size_in_bytes)
                ,_reduplicated_values_count (reduplicated_values_count)
                ,_read_slot_index (nslot)
                ,_write_slot_index (nslot)
                ,_mode (ReadWriteMode::Invalid)
                ,_reference_count (dependent_workitems_count)
                ,_chunk_id (chunk_id)
                ,_parent_chunk_id (parent_chunk_id)
                ,_inplace_update(inplace_update)
                ,_tenant_id(0)
            {}
    
            bool is_local_read() const noexcept {
                return _mode == detail::ReadMode::Local;
            }
            bool is_shared_read() const noexcept {
                return _mode == detail::ReadMode::Shared;
            }
            bool is_origin_read() const noexcept {
                return _mode == detail::ReadMode::Origin;
            }
            bool is_tenant_read() const noexcept {
                return _mode == detail::ReadMode::Origin;
            }
            bool is_local_write() const noexcept {
                return _mode == detail::WriteMode::Local;
            }
            bool is_shared_write() const noexcept {
                return _mode == detail::WriteMode::Shared;
            }
            bool is_tenant_write() const noexcept {
                return _mode == detail::WriteMode::Tenant;
            }
            bool is_inplace_update() const noexcept {
                return _inplace_update;
            }
            size_t get_size_in_bytes() const noexcept {
                return _size_in_bytes;
            }
            size_t get_reduplicated_values_count() const noexcept {
                return _reduplicated_values_count;
            }
            SlotIdType get_read_slot_index() const noexcept {
                return _read_slot_index;
            }
            SlotIdType get_write_slot_index() const noexcept {
                return _write_slot_index;
            }
            size_t get_reference_count() const noexcept {
                return _reference_count;
            }
            size_t get_chunk_id() const noexcept{
                return _chunk_id;
            }
            size_t get_parent_chunk_id() const noexcept {
                return _parent_chunk_id;
            }
            template <size_t ChunkSizeBytes, typename ValueT>
            size_t original_size_in_bytes() const noexcept {
                if (_reduplicated_values_count == std::numeric_limits<size_t>::max()) {
                    return ChunkSizeBytes;
                }
                return _reduplicated_values_count * sizeof(ValueT);
            }
            size_t get_tenant_id() const noexcept {
                return _tenant_id;
            }
            ChunkIdType get_previous_occupant_chunk_id() const {
                // if(_previous_occupant_chunk_id.has_value()){
                return _previous_occupant_chunk_id;
                // } else {
                //     throw std::logic_error("previous occupant id must be set in each step\n");
                // }
            }
        private:
            void set_local_read() {
                _mode = detail::set_read_mode(_mode, detail::ReadMode::Local);
            }
            void set_shared_read() {
                _mode = detail::set_read_mode(_mode, detail::ReadMode::Shared);
            }
            void set_origin_read() {
                _mode = detail::set_read_mode(_mode, detail::ReadMode::Origin);
            }
            void set_tenant_read() {
                _mode = detail::set_read_mode(_mode, detail::ReadMode::Tenant);
            }
            void set_local_write() {
                _mode = detail::set_write_mode(_mode, detail::WriteMode::Local);
            }
            void set_shared_write() {
                _mode = detail::set_write_mode(_mode, detail::WriteMode::Shared);
            }
            void set_tenant_write() {
                _mode = detail::set_write_mode(_mode, detail::WriteMode::Tenant);
            }
            void set_read_slot_index(SlotIdType const slot_index) {
                _read_slot_index = slot_index;
            }
            void set_write_slot_index(SlotIdType const slot_index) {
                _write_slot_index = slot_index;
            }
            void set_inplace_update() {
                _inplace_update = true;
            }
            void set_tenant_id(size_t const id) {
                _tenant_id = id;
            }
            void set_previous_occupant_chunk_id(ChunkIdType const previous_occupant_chunk_id){
                _previous_occupant_chunk_id = previous_occupant_chunk_id;
            }
        private:
            size_t        _size_in_bytes;
            size_t        _reduplicated_values_count;
            SlotIdType    _read_slot_index;
            SlotIdType    _write_slot_index;
            ReadWriteMode _mode;
            size_t        _reference_count; 
            ChunkIdType   _chunk_id;
            ChunkIdType   _parent_chunk_id{nchunk};
            bool          _inplace_update;
            size_t        _tenant_id;
            ChunkIdType   _previous_occupant_chunk_id{nchunk};
    };
    class WorkPlanDescriptor {
        friend class ReduplicationPlanner;
        private:
            void handle_mirror_step(
                ChunkIdType const current_chunk_id,
                ChunkIdType const mirror_parent_chunk_id
            ) {
                auto const lookup_result = _worker_local_pool_cache.search_for_chunk_id(mirror_parent_chunk_id);
                if (lookup_result.has_value()) {
                    auto const [worker_id, parent_slot_index] = lookup_result.value();
                    auto & worker_cache = _worker_local_pool_cache.get_cache(worker_id);
                    worker_cache.decrement_slot_dependent_workitems_count(
                        parent_slot_index
                    );
                } else {
                    auto const shared_lookup_result = _shared_cache.search_for_chunk_id(mirror_parent_chunk_id);
                    if (shared_lookup_result.has_value()) {
                        auto const parent_slot_index = shared_lookup_result.value();
                        _shared_cache.decrement_slot_dependent_workitems_count(
                            parent_slot_index
                        );
                    } else {
                        fprintf(
                            stderr,
                            "Error: mirror parent chunk id %u not found in any cache (chunk %u)\n",
                            mirror_parent_chunk_id,
                            current_chunk_id
                        );
                        exit(100);
                    }
                }
            }

            void handle_tenant_mirror_step(
                ChunkIdType const current_chunk_id,
                ChunkIdType const parent_id,
                bool const has_mirror_parent,
                bool const read_from_origin
            ) {
                // std::cout << "Planning " << (has_mirror_parent ? "mirror" : "delta") << " chunk  " << current_chunk_id; 
                if (read_from_origin) {
                    // std::cout << " as origin read" << std::endl;
                    // This tenant chunk has no delta to a base chunk
                    _chunk_position_map[current_chunk_id] = ChunkPositionDescriptor{
                        0, // Does not matter
                        parent_id,
                        ChunkPositionDescriptor::ReadIndicator::Origin
                    };
                    return;
                }
                
                ChunkIdType const lookup_id = has_mirror_parent ? parent_id : current_chunk_id;
                auto const lookup_result = _worker_local_pool_cache.search_for_chunk_id(lookup_id);
                if (lookup_result.has_value()) {
                    auto const [worker_id, cache_index] = lookup_result.value();
                    auto & worker_cache = _worker_local_pool_cache.get_cache(worker_id);
                    worker_cache.decrement_slot_dependent_workitems_count(
                        cache_index
                    );
                    _chunk_position_map[current_chunk_id] = ChunkPositionDescriptor{
                        worker_id,
                        cache_index,
                        ChunkPositionDescriptor::ReadIndicator::Local
                    };
                    // std::cout << " as local read from index " << cache_index << " of worker " << worker_id << std::endl;
                } else {
                    auto const shared_lookup_result = _shared_cache.search_for_chunk_id(lookup_id);
                    if (shared_lookup_result.has_value()) {
                        auto const cache_index = shared_lookup_result.value();
                        _shared_cache.decrement_slot_dependent_workitems_count(cache_index);
                        _chunk_position_map[current_chunk_id] = ChunkPositionDescriptor{
                            0, /* Not needed */
                            cache_index,
                            ChunkPositionDescriptor::ReadIndicator::Shared
                        };
                        // std::cout << " as shared read from index " << cache_index << std::endl;
                    } else {
                        fprintf(
                            stderr,
                            "Error: chunk id %u not found in any cache during tenant mirror step handling\n",
                            lookup_id
                        );
                        exit(222);
                    }
                }
                    
            }

            void add_dependent_step(
                ChunkIdType const parent_chunk_id,
                ChunkIdType const current_chunk_id,
                size_t const dependent_workitems_count,
                size_t const size_in_bytes,
                size_t const reduplicated_values_count
            ) {
                WorkItemDescriptor work_item (
                    current_chunk_id,
                    parent_chunk_id,
                    size_in_bytes,
                    reduplicated_values_count,
                    dependent_workitems_count
                );
                if (_worker_count == 1) {
                    work_item.set_local_write();
                } else {
                    if (dependent_workitems_count > 2) {
                        work_item.set_shared_write();
                    } else {
                        work_item.set_local_write();
                    }
                }
                // first we check whether parent_chunk_id is in worker-local cache
                auto const lookup_result = _worker_local_pool_cache.search_for_chunk_id(parent_chunk_id);
                // std::cout << "Reading from local Chunk " << current_chunk_id << " with RC " << (dependent_workitems_count) << " for parent " << parent_chunk_id << std::endl;
                if (lookup_result.has_value()) {
                    work_item.set_local_read();
                    auto const [worker_id, parent_slot_index] = lookup_result.value();
                    auto & read_cache = _worker_local_pool_cache.get_cache(worker_id);
                    auto & write_cache = 
                        work_item.is_local_write() ?
                        read_cache :
                        _shared_cache;

                    // std::cout << "\tfound in slot " << parent_slot_index << " with RC " << read_cache.slots().at(parent_slot_index).get_dependent_workitems_count() <<  std::endl;

                    // bool const inplace_update_possible = work_item.is_local_read() && work_item.is_local_write() && (read_cache.slots().at(parent_slot_index).get_dependent_workitems_count() == 1); // Is always 1 for a chain
                    bool const inplace_update_possible = false;
                    // if (inplace_update_possible) {
                    //     std::cout << "[" << current_chunk_id << "] replaces [" << parent_chunk_id << " in slot [" << parent_slot_index << "] at RC " << read_cache.slots().at(parent_slot_index).get_dependent_workitems_count() << std::endl;
                    // }
                    // With tenant deltas, we can reconstruct a chain in-plance
                    
                    // std::cout << "[" << current_chunk_id << "] Add Dependent Step->getSlot -- inplace " << inplace_update_possible << std::endl;
                    auto const target_slot_index = inplace_update_possible ? 
                                                    parent_slot_index : 
                                                    write_cache.get_overwritable_slot_index(current_chunk_id);
                    auto const previous_occupant_chunk_id = write_cache.update_slot(
                        target_slot_index,
                        current_chunk_id,
                        dependent_workitems_count
                    );
                    work_item.set_previous_occupant_chunk_id(previous_occupant_chunk_id);
                    if (!inplace_update_possible) {
                        read_cache.decrement_slot_dependent_workitems_count(
                            parent_slot_index
                        );
                    } else {
                        work_item.set_inplace_update();
                    }
                    work_item.set_read_slot_index(parent_slot_index);
                    work_item.set_write_slot_index(target_slot_index);
                    _workflow_per_worker[worker_id].emplace_back(work_item);
                    // _chunk_position_map[current_chunk_id] = ChunkPositionDescriptor{
                    //     worker_id,
                    //     target_slot_index,
                    //     (work_item.is_local_write())? true : false
                    // };

                    // std::cout << "<MainCh> Dependent [" << current_chunk_id << "] Parent [" << parent_chunk_id << "] from local slot [" << parent_slot_index << "] into " 
                    // << std::format("{} slot [{}]{} Parent-RC {}", (work_item.is_local_write() ? "local" : "shared"), target_slot_index, (inplace_update_possible ? " (inplace)" : ""), read_cache.slots().at(parent_slot_index).get_dependent_workitems_count() ) << std::endl;
                } else {
                    if (_worker_count == 1) {
                        fprintf(
                            stderr,
                            "Error: parent chunk id %u not found in worker-local cache\n",
                            parent_chunk_id
                        );
                        exit(100);
                    }
                    // not found in worker-local cache, check shared cache
                    auto const shared_lookup_result = _shared_cache.search_for_chunk_id(parent_chunk_id);
                    if (shared_lookup_result.has_value()) {
                        work_item.set_shared_read();

                        auto const parent_slot_index = shared_lookup_result.value();
                        // found in shared cache
                        auto const worker_id = _worker_local_pool_cache.get_worker_with_least_updates();
                        auto & read_cache = _shared_cache;
                        auto & write_cache = 
                            work_item.is_local_write() ?
                            _worker_local_pool_cache.get_cache(worker_id) :
                            _shared_cache;
                        // std::cout << "[" << current_chunk_id << "] Add Dependent Step->getSlot (shared)" << std::endl;    
                        auto const target_slot_index = write_cache.get_overwritable_slot_index(current_chunk_id);
                        auto const previous_occupant_chunk_id = write_cache.update_slot(
                            target_slot_index,
                            current_chunk_id,
                            dependent_workitems_count
                        );
                        work_item.set_previous_occupant_chunk_id(previous_occupant_chunk_id);
                        read_cache.decrement_slot_dependent_workitems_count(
                            parent_slot_index
                        );
                        
                        work_item.set_read_slot_index(parent_slot_index);
                        work_item.set_write_slot_index(target_slot_index);
                        _workflow_per_worker[worker_id].emplace_back(work_item);
                        // _chunk_position_map[current_chunk_id] = ChunkPositionDescriptor{
                        //     worker_id,
                        //     target_slot_index,
                        //     (work_item.is_local_write())? true : false
                        // };

                        // std::cout << "<MainCh> Dependent [" << current_chunk_id << "] Parent [" << parent_chunk_id << "] from shared slot [" << parent_slot_index << "] into " 
                        // << std::format("{} slot [{}] Parent-RC {}", (work_item.is_local_write() ? "local" : "shared"), target_slot_index, read_cache.slots().at(parent_slot_index).get_dependent_workitems_count() ) << " My RC: " << dependent_workitems_count  << std::endl;
                    } else {
                        // not found in shared cache
                        fprintf(
                            stderr,
                            "Error: parent chunk id %u not found in any cache\n",
                            parent_chunk_id
                        );
                        exit(100);
                    }
                }
            }
            
            void add_dependent_tenant_step(
                ChunkIdType const current_chunk_id,
                size_t const size_in_bytes,
                size_t const reduplicated_values_count,
                size_t const tenant_id,
                bool const tenant_has_deltas,
                bool const is_mirror_step,
                ChunkIdType const mirror_parent_id = nchunk
            ) {
                /** 
                 * If a tenant has no deltas, we don't need to perform an extra copy
                 * Hence, only a chunk_to_slot_map entry is written
                 */
                if (!tenant_has_deltas) {
                    handle_tenant_mirror_step(current_chunk_id, mirror_parent_id, is_mirror_step, false /*read from origin*/);
                    return;
                }

                WorkItemDescriptor work_item (
                    current_chunk_id,
                    is_mirror_step ? mirror_parent_id : current_chunk_id,
                    size_in_bytes,
                    reduplicated_values_count,
                    1
                );
                work_item.set_tenant_write();
                work_item.set_tenant_id(tenant_id);

                auto & write_cache = _tenant_cache;

                // first we check whether parent_chunk_id is in worker-local cache
                auto const lookup_result = _worker_local_pool_cache.search_for_chunk_id( is_mirror_step ? mirror_parent_id : current_chunk_id);
                if (lookup_result.has_value()) {
                    work_item.set_local_read();

                    auto const [worker_id, parent_slot_index] = lookup_result.value();
                    auto & read_cache = _worker_local_pool_cache.get_cache(worker_id);
                    // std::cout << "[" << current_chunk_id << "] Tenant Dependent Step->getSlot (local)" << std::endl;
                    auto const target_slot_index = write_cache.get_overwritable_slot_index(current_chunk_id);
                    auto const previous_occupant_chunk_id = write_cache.update_slot(
                        target_slot_index,
                        current_chunk_id,
                        1
                    );
                    
                    work_item.set_previous_occupant_chunk_id(previous_occupant_chunk_id);
                    read_cache.decrement_slot_dependent_workitems_count(
                        parent_slot_index
                    );
                    work_item.set_read_slot_index(parent_slot_index);
                    work_item.set_write_slot_index(target_slot_index);
                    _workflow_per_worker[worker_id].emplace_back(work_item);

                    // std::cout << "<Tenant> Dependent [" << current_chunk_id << "] "
                    //  << (is_mirror_step ? std::format(" as mirror of {} ", mirror_parent_id) : std::format(" from chunk {}", current_chunk_id)) 
                    // << " from local slot [" << parent_slot_index << "] into tenant slot ["
                    // << target_slot_index << "] Parent-RC: " << read_cache.slots().at(parent_slot_index).get_dependent_workitems_count() << std::endl;

                    // _chunk_position_map[current_chunk_id] = ChunkPositionDescriptor{
                    //     worker_id,
                    //     target_slot_index,
                    //     (work_item.is_local_write())? true : false
                    // };
                } else {
                    if (_worker_count == 1) {
                        fprintf(
                            stderr,
                            "Error: parent chunk id %u not found in worker-local cache\n",
                            current_chunk_id
                        );
                        exit(100);
                    }
                    // not found in worker-local cache, check shared cache
                    auto const shared_lookup_result = _shared_cache.search_for_chunk_id(is_mirror_step ? mirror_parent_id : current_chunk_id);
                    if (shared_lookup_result.has_value()) {
                        work_item.set_shared_read();

                        auto const parent_slot_index = shared_lookup_result.value();
                        // found in shared cache
                        auto const worker_id = _worker_local_pool_cache.get_worker_with_least_updates();
                        auto & read_cache = _shared_cache;
                        // std::cout << "[" << current_chunk_id << "] Tenant Dependent Step->getSlot (shared)" << std::endl;
                        auto const target_slot_index = write_cache.get_overwritable_slot_index(current_chunk_id);
                        auto const previous_occupant_chunk_id = write_cache.update_slot(
                            target_slot_index,
                            current_chunk_id,
                            1
                        );
                        work_item.set_previous_occupant_chunk_id(previous_occupant_chunk_id);
                        
                        read_cache.decrement_slot_dependent_workitems_count(
                            parent_slot_index
                        );
                        
                        work_item.set_read_slot_index(parent_slot_index);
                        work_item.set_write_slot_index(target_slot_index);
                        _workflow_per_worker[worker_id].emplace_back(work_item);

                        // std::cout << "<Tenant> Dependent [" << current_chunk_id << "] " << (is_mirror_step ? std::format(" as mirror of {} ", mirror_parent_id) : std::format(" from chunk {}", current_chunk_id)) 
                        // << " from shared slot [" << parent_slot_index << "] into tenant slot ["
                        // << target_slot_index << "] Parent-RC: " << read_cache.slots().at(parent_slot_index).get_dependent_workitems_count() << std::endl;

                        // _chunk_position_map[current_chunk_id] = ChunkPositionDescriptor{
                        //     worker_id,
                        //     target_slot_index,
                        //     (work_item.is_local_write())? true : false
                        // };
                    } else {
                        // not found in shared cache
                        fprintf(
                            stderr,
                            "Error: parent chunk id %u not found in any cache\n",
                            current_chunk_id
                        );
                        exit(100);
                    }
                }
            }
            
            void add_independent_step(
                ChunkIdType const parent_chunk_id,
                ChunkIdType const current_chunk_id,
                size_t const dependent_workitems_count,
                size_t const size_in_bytes,
                size_t const reduplicated_values_count
            ) {
                WorkItemDescriptor work_item (
                    current_chunk_id,
                    parent_chunk_id,
                    size_in_bytes,
                    reduplicated_values_count,
                    dependent_workitems_count
                );
                work_item.set_origin_read();
                if (_worker_count == 1) {
                    work_item.set_local_write();
                } else {
                    if (dependent_workitems_count > 2) {
                        work_item.set_shared_write();
                    } else {
                        work_item.set_local_write();
                    }
                }
                auto const worker_id = _worker_local_pool_cache.get_worker_with_least_updates();
                auto & target_cache = 
                    work_item.is_local_write() ?
                    _worker_local_pool_cache.get_cache(worker_id) :
                    _shared_cache;
                
                // std::cout << "[" << current_chunk_id << "] Independent Step->getSlot" << std::endl;
                auto const target_slot_index = target_cache.get_overwritable_slot_index(
                    current_chunk_id
                );
                auto const previous_occupant_chunk_id = target_cache.update_slot(
                    target_slot_index,
                    current_chunk_id,
                    dependent_workitems_count
                );
                work_item.set_previous_occupant_chunk_id(previous_occupant_chunk_id);
                work_item.set_write_slot_index(target_slot_index);
                work_item.set_read_slot_index(parent_chunk_id);
                _workflow_per_worker[worker_id].emplace_back(work_item);
                // _chunk_position_map[current_chunk_id] = ChunkPositionDescriptor{
                //     worker_id,
                //     target_slot_index,
                //     (work_item.is_local_write())? true : false
                // };
                // std::cout << "<MainCh> Independent [" << current_chunk_id << "] into "
                // << std::format("{} slot [{}]", (work_item.is_local_write() ? "local" : "shared"), target_slot_index) << " of worker " << worker_id << " My RC: " << dependent_workitems_count <<  std::endl;
            }
        
            void add_independent_tenant_step(
                ChunkIdType const current_chunk_id,
                size_t const size_in_bytes,
                size_t const reduplicated_values_count,
                size_t const tenant_id,
                bool const tenant_has_deltas,
                bool const is_mirror_step = false,
                ChunkIdType const mirror_parent_id = nchunk
            ) {
                 /** 
                 * If a tenant has no deltas, we don't need to perform an extra copy
                 * Hence, only a chunk_to_slot_map entry is written
                 */
                if (!tenant_has_deltas) {
                    handle_tenant_mirror_step(current_chunk_id, mirror_parent_id, is_mirror_step, true /*read from origin*/);
                    return;
                }

                WorkItemDescriptor work_item (
                    current_chunk_id,
                    is_mirror_step ? mirror_parent_id : current_chunk_id,
                    size_in_bytes,
                    reduplicated_values_count,
                    1
                );

                work_item.set_origin_read();
                work_item.set_tenant_write();
                work_item.set_tenant_id(tenant_id);

                auto const worker_id = _worker_local_pool_cache.get_worker_with_least_updates();
                auto & target_cache = _tenant_cache;

                // std::cout << "[" << current_chunk_id << "] Tenant Independent Step->getSlot" << std::endl;
                auto const target_slot_index = target_cache.get_overwritable_slot_index(current_chunk_id);
                auto const previous_occupant_chunk_id = target_cache.update_slot(
                    target_slot_index,
                    current_chunk_id,
                    1
                );
                work_item.set_previous_occupant_chunk_id(previous_occupant_chunk_id);
                work_item.set_write_slot_index(target_slot_index);
                work_item.set_read_slot_index(is_mirror_step ? mirror_parent_id : current_chunk_id);
                // std::cout << "<Tenant> Independent [" << current_chunk_id << "] " << (is_mirror_step ? std::format(" as mirror of {} ", mirror_parent_id) : std::format(" from base chunk {}", current_chunk_id)) << " into slot " << target_slot_index << std::endl;

                _workflow_per_worker[worker_id].emplace_back(work_item);
                // _chunk_position_map[current_chunk_id] = ChunkPositionDescriptor{
                //     worker_id,
                //     target_slot_index,
                //     (work_item.is_local_write())? true : false
                // };
            }
        
            public:
            constexpr WorkPlanDescriptor(
                std::vector<std::vector<WorkItemDescriptor>> & workflow_per_worker,
                size_t const max_chunk_distance,
                size_t const worker_count,
                std::unordered_map<ChunkIdType, ChunkPositionDescriptor> & chunk_position_map
            ):
                _max_chunk_distance (max_chunk_distance)
                ,_worker_count (worker_count)
                ,_shared_cache (max_chunk_distance, (worker_count > 1) ? 2 : 0)
                ,_tenant_cache (max_chunk_distance, (worker_count > 1) ? 2 : 1)
                ,_worker_local_pool_cache (worker_count, max_chunk_distance, 2)
                ,_workflow_per_worker (workflow_per_worker),
                _chunk_position_map (chunk_position_map)
            {}

            constexpr WorkPlanDescriptor(
                std::vector<std::vector<WorkItemDescriptor>> & workflow_per_worker,
                size_t const max_chunk_distance,
                size_t const worker_count,
                std::unordered_map<ChunkIdType, ChunkPositionDescriptor> & chunk_position_map,
                std::vector<size_t> cache_slots_per_worker,
                size_t shared_cache_slots,
                size_t tenant_read_slots = 1
            ):
                _max_chunk_distance (max_chunk_distance)
                ,_worker_count (worker_count)
                ,_shared_cache (max_chunk_distance, shared_cache_slots, false /*may_resize*/)
                ,_tenant_cache (max_chunk_distance, tenant_read_slots, false /*may_resize*/)
                ,_worker_local_pool_cache (max_chunk_distance, cache_slots_per_worker)
                ,_workflow_per_worker (workflow_per_worker),
                _chunk_position_map (chunk_position_map)
            {
                // for (auto const & [worker_id, slots]: std::views::enumerate(cache_slots_per_worker)) {
                //     for (size_t i = 0; i < slots; ++i) {
                //         _worker_local_pool_cache.get_cache(worker_id); // initialize with given slots
                //     }
                // }
            }

            bool validate() const {
                bool valid = true;
                for (auto const & [idx, slot]: std::views::enumerate(_shared_cache.slots())) {
                    if (slot.get_dependent_workitems_count() != 0) {
                        fprintf(
                            stderr,
                            "Error: shared cache slot %zu has non-zero dependent workitems count %zu\n",
                            idx,
                            slot.get_dependent_workitems_count()
                        );
                        valid = false;
                    }
                }
                return valid;
            }
            

        private:
            size_t const _max_chunk_distance;
            size_t const _worker_count;
            CacheStateDescriptor _shared_cache;
            TenantCacheStateDescriptor _tenant_cache;
            WorkerLocalPoolCacheStateDescriptor _worker_local_pool_cache;
            std::vector<std::vector<WorkItemDescriptor>> & _workflow_per_worker;
            std::unordered_map<ChunkIdType, ChunkPositionDescriptor> & _chunk_position_map;

    };

    class ReduplicationPlanner {

        public:
            ReduplicationPlanner() = default;
            ReduplicationPlanner(ReduplicationPlanner const &) = default;
            ReduplicationPlanner(ReduplicationPlanner &&) = default;
            ReduplicationPlanner & operator=(ReduplicationPlanner const &) = default;
            ReduplicationPlanner & operator=(ReduplicationPlanner &&) = default;


            template <class DeltaEncodedColumnType>
            constexpr ReduplicationPlanner(
                DeltaEncodedColumnType const & delta_column,
                size_t const max_chunk_distance,
                size_t const worker_count,
                size_t const slots_per_worker,
                size_t const shared_slots
            ): _workflow_per_worker (worker_count)
            {
                std::vector<size_t> slots_per_worker_vec(worker_count, slots_per_worker);
                WorkPlanDescriptor work_plan(_workflow_per_worker, max_chunk_distance, worker_count, _chunk_position_map, slots_per_worker_vec, shared_slots);

                auto const last_chunk_id = delta_column.num_chunks() - 1;
                for (auto const & [chunk_id, chunk]: std::views::enumerate(delta_column.chunks())) {
                    if (!chunk.is_encoded()) {
                        continue;
                    }

                    size_t const reduplicated_result_effective_value_count = (chunk_id == last_chunk_id)
                        ? delta_column.last_chunk_value_count()
                        : std::numeric_limits<size_t>::max(); // unknown @todo: maybe store actual value count per chunk?
                    
                    // if (chunk.is_mirror()) {
                    //     if (delta_column.chunk(chunk.mirror_parent_id()).is_encoded()) {
                    //         work_plan.handle_mirror_step(
                    //             chunk_id,
                    //             chunk.mirror_parent_id()
                    //         );
                    //     }
                    //     continue;
                    // }

                    auto const parent_chunk_id = chunk.parent_id();
                    if (delta_column.chunk(parent_chunk_id).is_encoded()) {
                        work_plan.add_dependent_step(
                            parent_chunk_id,
                            chunk_id,
                            chunk.children_count(),
                            chunk.size_bytes(),
                            reduplicated_result_effective_value_count
                        );
                    } else {
                        work_plan.add_independent_step(
                            parent_chunk_id,
                            chunk_id,
                            chunk.children_count(),
                            chunk.size_bytes(),
                            reduplicated_result_effective_value_count
                        );
                    }
                }

                // #ifdef DEBUG
                if (!work_plan.validate()) {
                    fprintf(stderr, "Error: generated work plan is invalid!\n");
                    exit(1);
                }
                // #endif

                _cache_slots_per_worker = work_plan._worker_local_pool_cache.cache_slots_per_worker();
                _shared_cache_slots = work_plan._shared_cache.slots_count();
            }

            template <class DeltaEncodedColumnType, class TenantInfoSpan>
            constexpr ReduplicationPlanner(
                DeltaEncodedColumnType const & delta_column,
                TenantInfoSpan tenant_info,
                size_t tenant_id,
                size_t const max_chunk_distance,
                size_t const worker_count,
                size_t const slots_count_fixed = 0,
                double const slots_count_multiplier = 1.0
            ): _workflow_per_worker (worker_count)
            {
                std::vector<size_t> dry_run_cache_slots_per_worker;
                size_t dry_run_shared_cache_slots;
                { // dry-run to size caches
                    std::vector<std::vector<WorkItemDescriptor>> tmp_w(worker_count);
                    std::unordered_map<ChunkIdType, ChunkPositionDescriptor> tmp_m;
                    WorkPlanDescriptor work_plan(tmp_w, max_chunk_distance, worker_count, tmp_m);
                    auto const last_chunk_id = delta_column.num_chunks() - 1;
                    for (auto const & [chunk_id, chunk_team]: std::views::enumerate(std::views::zip(delta_column.chunks(), tenant_info))) {
                        auto& chunk = std::get<0>(chunk_team);
                        auto& tenant_chunk = std::get<1>(chunk_team);
                        bool const tenant_has_deltas = tenant_chunk.size_bytes() > 0;
                        if (!chunk.is_encoded()) {
                            continue;
                        }

                        size_t const reduplicated_result_effective_value_count = (chunk_id == last_chunk_id)
                            ? delta_column.last_chunk_value_count()
                            : std::numeric_limits<size_t>::max(); // unknown @todo: maybe store actual value count per chunk?
                        
                        if (chunk.is_mirror()) {
                            if (delta_column.chunk(chunk.mirror_parent_id()).is_encoded()) {
                                // work_plan.handle_mirror_step(
                                //     chunk_id,
                                //     chunk.mirror_parent_id()
                                // );
                                work_plan.add_dependent_tenant_step( chunk_id, chunk.size_bytes(), reduplicated_result_effective_value_count, tenant_id, tenant_has_deltas, true, chunk.mirror_parent_id() );
                            } else {
                                work_plan.add_independent_tenant_step( chunk_id, chunk.size_bytes(), reduplicated_result_effective_value_count, tenant_id, tenant_has_deltas, true, chunk.mirror_parent_id() );
                            }
                            continue;
                        }

                        auto const parent_chunk_id = chunk.parent_id();
                        if (delta_column.chunk(parent_chunk_id).is_encoded()) {
                            work_plan.add_dependent_step(
                                parent_chunk_id,
                                chunk_id,
                                chunk.children_count() + 1,
                                chunk.size_bytes(),
                                reduplicated_result_effective_value_count
                            );
                        } else {
                            work_plan.add_independent_step(
                                parent_chunk_id,
                                chunk_id,
                                chunk.children_count() + 1,
                                chunk.size_bytes(),
                                reduplicated_result_effective_value_count
                            );
                        }
                        work_plan.add_dependent_tenant_step( chunk_id, chunk.size_bytes(), reduplicated_result_effective_value_count, tenant_id, tenant_has_deltas, false );
                    }
                    dry_run_cache_slots_per_worker = work_plan._worker_local_pool_cache.cache_slots_per_worker();
                    dry_run_shared_cache_slots = work_plan._shared_cache.slots_count();
                }
                
                if ((worker_count == 1) && (dry_run_shared_cache_slots > 0)) {
                    fprintf(
                        stderr,
                        "Error: single-worker plan has shared cache slots (%zu)\n",
                        dry_run_shared_cache_slots
                    );
                    exit(1);
                }

                size_t const total_dry_run_slots = 
                    std::accumulate(
                        dry_run_cache_slots_per_worker.begin(),
                        dry_run_cache_slots_per_worker.end(),
                        size_t{0}
                    ) + dry_run_shared_cache_slots;
                if ((slots_count_fixed > 0) && (total_dry_run_slots >= slots_count_fixed)) {
                    throw std::runtime_error("Skipp this configuration: required cache slots exceed fixed slot count");
                } else if (slots_count_fixed > 0) {
                    size_t const target_total_slots_delta = slots_count_fixed - total_dry_run_slots;
                    size_t const slot_locations = (worker_count + ((worker_count > 1) ? 1 : 0));
                    size_t const increase = (target_total_slots_delta / slot_locations);
                    size_t const slot_remainder = (target_total_slots_delta % slot_locations);
                    fprintf(stdout, "Info: Adjusting cache slots by +%zu (total delta %zu)\n", increase, target_total_slots_delta);
                    if (worker_count > 1) {
                        dry_run_shared_cache_slots += increase + slot_remainder;
                    } else {
                        dry_run_cache_slots_per_worker[0] += slot_remainder;
                    }
                    for (auto & slots_per_worker: dry_run_cache_slots_per_worker) {
                        slots_per_worker += increase;
                    }                    
                }
                for (auto & slots_per_worker: dry_run_cache_slots_per_worker) {
                    slots_per_worker = static_cast<size_t>(slots_per_worker * slots_count_multiplier);
                }
                dry_run_shared_cache_slots = static_cast<size_t>(dry_run_shared_cache_slots * slots_count_multiplier);


                const size_t tenant_read_slots = static_cast<size_t>(slots_count_multiplier * total_dry_run_slots * worker_count);
                WorkPlanDescriptor work_plan(_workflow_per_worker, max_chunk_distance, worker_count, _chunk_position_map, dry_run_cache_slots_per_worker, dry_run_shared_cache_slots, tenant_read_slots);

                // std::cout << "Dry Run Cache Slots" << std::endl;
                // for ( auto ws : dry_run_cache_slots_per_worker ) {
                //     std::cout << ws << " ";
                // }
                // std::cout << " | " << dry_run_shared_cache_slots << " | " << tenant_read_slots << std::endl;

                auto const last_chunk_id = delta_column.num_chunks() - 1;
                // std::cout << "Planning for Tenant " << tenant_id << " with " << tenant_read_slots << std::endl;
                for (auto const & [chunk_id, chunk_team]: std::views::enumerate(std::views::zip(delta_column.chunks(), tenant_info))) {
                    auto& chunk = std::get<0>(chunk_team);
                    auto& tenant_chunk = std::get<1>(chunk_team);
                    bool const tenant_has_deltas = tenant_chunk.size_bytes() > 0;
                    size_t const reduplicated_result_effective_value_count = (chunk_id == last_chunk_id)
                        ? delta_column.last_chunk_value_count()
                        : std::numeric_limits<size_t>::max(); // unknown @todo: maybe store actual value count per chunk?

                    if (!chunk.is_encoded()) { // Tenant Chunk is the base chunk
                        if (tenant_chunk.size_bytes() > 0) {
                            // We need to copy-apply a MainChain base page for a tenant, if there are any deltas to it
                            work_plan.add_independent_tenant_step( chunk_id, chunk.size_bytes(), reduplicated_result_effective_value_count, tenant_id, tenant_has_deltas /* should always be true here*/ );
                            continue;
                        } else {
                            // Nothing to do if the MainChain-Chunk is a basepage and a tenant has no deltas
                            continue;
                        }
                    }

                    
                    if (chunk.is_mirror()) {
                        bool const is_mirror_step = true;
                        if (delta_column.chunk(chunk.mirror_parent_id()).is_encoded()) {
                            // work_plan.handle_mirror_step(
                            //     chunk_id,
                            //     chunk.mirror_parent_id()
                            // );
                            work_plan.add_dependent_tenant_step( chunk_id, chunk.size_bytes(), reduplicated_result_effective_value_count, tenant_id, tenant_has_deltas, is_mirror_step, chunk.mirror_parent_id() );
                        } else {
                            work_plan.add_independent_tenant_step( chunk_id, chunk.size_bytes(), reduplicated_result_effective_value_count, tenant_id, tenant_has_deltas, is_mirror_step, chunk.mirror_parent_id() );
                        }
                        continue;
                    }
                    auto const parent_chunk_id = chunk.parent_id();
                    
                    if (delta_column.chunk(parent_chunk_id).is_encoded()) {
                        work_plan.add_dependent_step(
                            parent_chunk_id,
                            chunk_id,
                            chunk.children_count() + 1,
                            chunk.size_bytes(),
                            reduplicated_result_effective_value_count
                        );
                    } else {
                        work_plan.add_independent_step(
                            parent_chunk_id,
                            chunk_id,
                            chunk.children_count() + 1,
                            chunk.size_bytes(),
                            reduplicated_result_effective_value_count
                        );
                    }

                    work_plan.add_dependent_tenant_step( chunk_id, chunk.size_bytes(), reduplicated_result_effective_value_count, tenant_id, tenant_has_deltas, false );
                }
                
                for ( size_t i = 0; i < worker_count; ++i ) {
                    auto& cache = work_plan._worker_local_pool_cache.get_cache(i);
                    for ( auto [idx, slot] : std::views::enumerate(cache.slots()) ) {
                        if( slot.get_dependent_workitems_count() != 0) {
                            throw std::logic_error(std::format("Invalid slot state after planning: Worker  {} slot {} {}", i, idx, slot.get_dependent_workitems_count()));
                        };
                    }
                }

                for ( auto [idx, slot] : std::views::enumerate(work_plan._shared_cache.slots()) ) {
                    if( slot.get_dependent_workitems_count() != 0) {
                        throw std::logic_error(std::format("Invalid slot state after planning Shared: slot {}: {}", idx, slot.get_dependent_workitems_count()));
                    };
                }

                _cache_slots_per_worker = work_plan._worker_local_pool_cache.cache_slots_per_worker();
                _shared_cache_slots = work_plan._shared_cache.slots_count();
                _tenant_cache_slots = tenant_read_slots;

                // if (work_plan._worker_local_pool_cache.total_slots_count() != 2*max_chunk_distance) {
                //     fprintf(
                //         stdout,
                //         "Info: Determined slot count != 2*max_distance (%zu != %zu)\n",
                //         work_plan._worker_local_pool_cache.total_slots_count(),
                //         2*max_chunk_distance
                //     );
                // }
                
                
                if (slots_count_fixed == 0 && slots_count_multiplier == 1) {
                    if (work_plan._worker_local_pool_cache.total_slots_count() > 2*max_chunk_distance) {
                        fprintf(
                            stderr,
                            "Error: Determined slot count > 2*max_distance (%zu != %zu)\n",
                            work_plan._worker_local_pool_cache.total_slots_count(),
                            2*max_chunk_distance
                        );
                        exit(1);
                    }
                }
            }
        
        public:
            std::vector<size_t> const & cache_slots_per_worker() const noexcept {
                return _cache_slots_per_worker;
            }
            size_t tenant_cache_slots() const noexcept {
                return _tenant_cache_slots;
            }
            size_t shared_cache_slots() const noexcept {
                return _shared_cache_slots;
            }
            std::vector<std::vector<WorkItemDescriptor>> const & workflow_per_worker() const noexcept {
                return _workflow_per_worker;
            }
            std::vector<WorkItemDescriptor> const & get_workflow_for_worker(size_t const worker_id) const noexcept {
                return _workflow_per_worker[worker_id];
            }
            size_t const worker_count() const noexcept {
                return _cache_slots_per_worker.size();
            }
            ChunkPositionDescriptor const & get_chunk_position(ChunkIdType const chunk_id) const {
                return _chunk_position_map.at(chunk_id);
            }
            bool const has_chunk_mapping(ChunkIdType const chunk_id) const {
                return _chunk_position_map.contains(chunk_id);
            }
            size_t const chunk_position_map_size() const noexcept {
                return _chunk_position_map.size() * (sizeof(typename decltype(_chunk_position_map)::key_type) + sizeof(typename decltype(_chunk_position_map)::value_type));
            }
            size_t min_steps_per_worker() const noexcept {
                size_t min_steps = std::numeric_limits<size_t>::max();
                for (auto const & workflow: _workflow_per_worker) {
                    if (workflow.size() < min_steps) {
                        min_steps = workflow.size();
                    }
                }
                return min_steps;
            }
            size_t max_steps_per_worker() const noexcept {
                size_t max_steps = 0;
                for (auto const & workflow: _workflow_per_worker) {
                    if (workflow.size() > max_steps) {
                        max_steps = workflow.size();
                    }
                }
                return max_steps;
            }
            size_t mean_steps_per_worker() const noexcept {
                size_t total_steps = 0;
                for (auto const & workflow: _workflow_per_worker) {
                    total_steps += workflow.size();
                }
                return total_steps / _workflow_per_worker.size();
            }
            size_t median_steps_per_worker() const noexcept {
                std::vector<size_t> steps_per_worker;
                for (auto const & workflow: _workflow_per_worker) {
                    steps_per_worker.emplace_back(workflow.size());
                }
                std::sort(steps_per_worker.begin(), steps_per_worker.end());
                size_t const mid = steps_per_worker.size() / 2;
                if (steps_per_worker.size() % 2 == 0) {
                    return (steps_per_worker[mid - 1] + steps_per_worker [mid]) / 2;
                } else {
                    return steps_per_worker[mid];
                }
            }

            size_t physical_size_bytes() const noexcept {
                size_t size = sizeof(*this);
                // add _chunk_position_map
                size += _chunk_position_map.size() * (sizeof(typename decltype(_chunk_position_map)::key_type) + sizeof(typename decltype(_chunk_position_map)::value_type));
                // add _workflow_per_worker
                for (auto const & workflow: _workflow_per_worker) {
                    size += workflow.size() * sizeof(WorkItemDescriptor);
                }
                return size;
            }
        private:
            std::vector<size_t>                          _cache_slots_per_worker;
            std::size_t                                  _shared_cache_slots;
            std::size_t                                  _tenant_cache_slots;
            std::vector<std::vector<WorkItemDescriptor>> _workflow_per_worker;
            std::unordered_map<ChunkIdType, ChunkPositionDescriptor> _chunk_position_map;
    };
}
