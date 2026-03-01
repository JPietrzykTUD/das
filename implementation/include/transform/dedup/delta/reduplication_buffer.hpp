#pragma once
#include <cstdint>
#include <type_traits>
#include <memory>
#include <span>
#include <variant>
#include <cstddef>


#include "misc/logging.hpp"
#include "transform/dedup/delta/reduplication_planner.hpp"
#include "transform/dedup/delta/reduplication_slotmeta.hpp"


namespace reduplication {
 
    template <class ValueT, class SlotMetaDataT>
    class DevourableSpan {
        public:
            using ValueType = ValueT;
            using SlotMetaDataType = std::remove_cvref_t<SlotMetaDataT>;
            static_assert(
                std::is_same_v<SlotMetaDataType, LocalSlotMetaData> ||
                std::is_same_v<SlotMetaDataType, SharedSlotMetaData> ||
                std::is_same_v<SlotMetaDataType, SlotMetaData>,
                "SlotMetaDataT must be a valid reduplication SlotMetaData implementation."
            );
        private:
            /**
             * @brief Disarm the lease so no further signaling occurs (idempotent).
             *
             * @details Sets the meta pointer to null. The span and chunk_id remain intact,
             * but no call to @c SlotMetaData::mark_consumed will be made afterwards.
             */
            void disable() noexcept {
                _meta = nullptr;
            }
            /**
             * @brief If armed, signal consumer completion and disarm (idempotent).
             *
             * @details Calls @c _meta->mark_consumed(_chunk_id) and then disarms the lease.
             * Safe to call multiple times; only the first call will signal.
             *
             * @pre If armed, the associated @c SlotMetaData instance must still be alive.
             */
            void finish() noexcept {
                if (_meta) {
                    LOG_INFO_FMT("DevourableSpan: Marking chunk_id={} as consumed. --> Decrementing reference count", _chunk_id);
                    _meta->decrement_reference_count();
                    disable();
                }
            }
        public:
            /**
             * @brief Construct a disarmed, empty lease.
             *
             * @post @c armed() == false and @c get_span() returns an empty span.
             */
            DevourableSpan() noexcept = default;
            /**
             * @brief Construct a disarmed lease around a plain span (no SlotMetaData signaling).
             *
             * @param span Read-only view of elements.
             * @post @c armed() == false. No transition will be signaled on destruction.
             *
             * @note Use this when you need a non-signaling view (e.g., for staging or probing).
             */
            explicit DevourableSpan(std::span<ValueT const> span) noexcept : _span(span), _meta(nullptr) {}
            /**
             * @brief Construct an armed lease that will mark @c Consumed(chunk_id) on scope exit.
             *
             * @param span     Read-only view of elements belonging to @p chunk_id.
             * @param meta     SlotMetaData to notify on completion.
             * @param chunk_id Epoch identifier this lease refers to.
             *
             * @pre The caller must already have reached @c Ready for @p chunk_id
             *      via @c meta.wait_until_ready(chunk_id) before creating the lease.
             * @pre @p meta must outlive this object (or be disarmed before @p meta is destroyed).
             *
             * @post @c armed() == true; on destruction, @c meta.mark_consumed(chunk_id) is called exactly once.
             */
            DevourableSpan(std::span<ValueT const> span, SlotMetaDataType & meta, ChunkIdType chunk_id) noexcept
            : _span(span), _meta(&meta), _chunk_id(chunk_id) {}
            /// @brief Non-copyable (exclusive ownership of the lease).
            DevourableSpan(DevourableSpan const&)            = delete;
            /// @brief Non-copyable (exclusive ownership of the lease).
            DevourableSpan& operator=(DevourableSpan const&) = delete;
            /**
             * @brief Move-construct; transfers the lease and disarms the source.
             *
             * @param o Source lease to take over from.
             * @post @c this becomes armed if @p o was armed; @p o is disarmed.
             */
            DevourableSpan(DevourableSpan&& o) noexcept
            : _span(o._span), _meta(o._meta), _chunk_id(o._chunk_id) { o.disable(); }
            /**
             * @brief Move-assign; finishes any current lease, then takes ownership and disarms the source.
             *
             * @param o Source lease to take over from.
             * @return *this
             *
             * @post If @c this was armed, it first signals @c mark_consumed(current_chunk_id).
             *       Afterwards, @c this is armed iff @p o was armed; @p o is disarmed.
             */
            DevourableSpan& operator=(DevourableSpan&& o) noexcept {
                if (this != &o) {
                    finish();
                    _span = o._span;
                    _meta = o._meta;
                    _chunk_id = o._chunk_id;
                    o.disable();
                }
                return *this;
            }
            /**
             * @brief Destructor: signals completion (if armed) and disarms.
             *
             * @details Equivalent to calling @ref release() when @c armed().
             * @note No-throw; guarantees signaling for correct FSM progression.
             */
            ~DevourableSpan() {
                finish();
            }
        public:
            /**
             * @brief Return the underlying read-only span.
             * @return The @c std::span<ValueT const> view (may be empty).
             *
             * @warning The caller is responsible for ensuring the referenced memory outlives this lease.
             */
            std::span<ValueT const> get_span() const noexcept {
                return _span;
            }

            /**
             * @brief Whether this lease is armed (will signal on destruction).
             * @return @c true if a @c SlotMetaData is associated; @c false if disarmed.
             */
            bool armed() const noexcept {
                return _meta != nullptr;
            }

            /**
             * @brief The epoch identifier this lease will signal on completion.
             * @return @c chunk_id captured at construction (0 for disarmed default-constructed object).
             */
            ChunkIdType chunk_id() const noexcept {
                return _chunk_id;
            }

        private:
            /**
             * @brief Read-only view to the slot’s bytes for this consumer.
             *
             * @details
             * Set at construction or assignment. This class does not manage the storage;
             * the memory must remain valid until the consumer finishes (lease release).
             */
            std::span<ValueT const> _span{};
            /**
             * @brief Associated SlotMetaData to notify on consumer completion (or null when disarmed).
             *
             * @details
             * When non-null, the destructor (or move-assignment) will call
             * @c _meta->mark_consumed(_chunk_id) exactly once.
             */
            SlotMetaDataType * _meta{nullptr};
            /**
             * @brief Epoch identifier that will be passed to @c SlotMetaData::mark_consumed.
             *
             * @details
             * Initialized to 0 for disarmed default-constructed objects; meaningful when @c _meta != nullptr.
             */
            ChunkIdType _chunk_id{0};
    };


    namespace detail {
        template <class ValueT, uint32_t ChunkSizeInBytes>
        class alignas(hardware_destructive_interference_size) Slot {
            private:
                static constexpr std::align_val_t ptr_align{std::max<std::size_t>(alignof(ValueT), hardware_destructive_interference_size)};

            public:
                using StoragePtr = std::unique_ptr<ValueT[], AlignedDelete>;

                Slot()
                : _storage(new (ptr_align)
                        ValueT[ChunkSizeInBytes / sizeof(ValueT)],
                        AlignedDelete{ptr_align})
                , _meta(nullptr) {}

                template <typename ConcreteSlotMetaDataT>
                void initialize_meta() {
                    _meta = std::make_unique<ConcreteSlotMetaDataT>();
                }

                Slot(Slot const&)            = delete;
                Slot& operator=(Slot const&) = delete;
                Slot(Slot&&)                 noexcept = default;
                Slot& operator=(Slot&&)      noexcept = default;

                // --- Interface expected by workers ---
                SlotMetaData&       get_mutable_slot_meta() noexcept { return *_meta; }
                SlotMetaData const& slot_meta() const noexcept { return *_meta; }

                std::span<ValueT> get_mutable_span() noexcept {
                    return { _storage.get(), ChunkSizeInBytes / sizeof(ValueT) };
                }
                std::span<ValueT const> get_span() const noexcept {
                    return { _storage.get(), _meta->effective_size() / sizeof(ValueT) };
                }

                StoragePtr& storage() noexcept { return _storage; }

                void reset() noexcept {
                    _meta->reset();
                }

                size_t physical_size_bytes() const noexcept {
                    return sizeof(*this) + (ChunkSizeInBytes);
                }
            private:
                StoragePtr         _storage;
                std::unique_ptr<SlotMetaData> _meta;
        };
    }

    template <class ValueT, uint32_t ChunkSizeInBytes>
    class TeamReduplicationBuffer {
        public:
            using ValueType = ValueT;
            consteval static size_t ChunkSizeBytes() { return ChunkSizeInBytes; };
    
        public:
            using SlotType            = detail::Slot<ValueType, ChunkSizeInBytes>;
            
        public:
            SlotType& get_thread_local_slot(size_t const worker_id, size_t const slot_index) noexcept {
                auto const global_index = _accumulated_thread_local_slot_counts[worker_id] + slot_index;
                return _thread_local_slots[global_index];
            }
            SlotType& get_shared_slot(size_t const slot_index) noexcept {
                return _shared_slots[slot_index];
            }
            std::span<SlotType> get_thread_local_slots_span(size_t const worker_id) noexcept {
                auto const count_slots = (worker_id ==  (_accumulated_thread_local_slot_counts.size() - 1)) ? 
                    (_total_thread_local_slots_count - _accumulated_thread_local_slot_counts[worker_id]) :
                    (_accumulated_thread_local_slot_counts[worker_id + 1] - _accumulated_thread_local_slot_counts[worker_id]);
                return {
                    _thread_local_slots.get() + _accumulated_thread_local_slot_counts[worker_id],
                    count_slots
                };
            }
            std::span<SlotType> get_shared_slots_span() noexcept {
                return {
                    _shared_slots.get(),
                    (_total_slots - _total_thread_local_slots_count)
                };
            }

            std::span<SlotType> get_tenant_slots_span() noexcept {
                return {
                    _tenant_slots.get(),
                    _tenant_slots_count
                };
            }

            DevourableSpan<ValueT, SlotMetaData> get_tenant_devourable_span(
                ChunkIdType const chunk_id,
                size_t slot_index
            ) noexcept {
                size_t const normalized_index = slot_index % _tenant_slots_count;
                auto & slot = _tenant_slots[normalized_index];
                slot.slot_meta().wait_until_ready(chunk_id);
                return DevourableSpan<ValueT, SlotMetaData>(
                    slot.get_span(),
                    slot.get_mutable_slot_meta(),
                    chunk_id
                );
            }

            DevourableSpan<ValueT, SlotMetaData> get_shared_devourable_span(
                ChunkIdType const chunk_id,
                ChunkPositionDescriptor const & position
            ) noexcept {
                auto & slot = _shared_slots[position.slot_index];
                slot.slot_meta().wait_until_ready(chunk_id);
                return DevourableSpan<ValueT, SlotMetaData>(
                    slot.get_span(),
                    slot.get_mutable_slot_meta(),
                    chunk_id
                );
            }

            DevourableSpan<ValueT, SlotMetaData> get_thread_local_devourable_span(
                ChunkIdType const chunk_id,
                ChunkPositionDescriptor const & position
            ) noexcept {
                auto & slot = get_thread_local_slot(
                    position.worker_id,
                    position.slot_index
                );
                slot.slot_meta().wait_until_ready(chunk_id);
                return DevourableSpan<ValueT, SlotMetaData>(
                    slot.get_span(),
                    slot.get_mutable_slot_meta(),
                    chunk_id
                );
            }
        public:
            void reset() noexcept {
                for (size_t i = 0; i < _total_thread_local_slots_count; ++i) {
                    _thread_local_slots[i].reset();
                }
                for (size_t i = 0; i < (_total_slots - _total_thread_local_slots_count); ++i) {
                    _shared_slots[i].reset();
                }
                for (size_t i = 0; i < _tenant_slots_count; ++i) {
                    _tenant_slots[i].reset();
                }
            }
            size_t worker_count() const noexcept {
                return _accumulated_thread_local_slot_counts.size();
            }

        public:
            constexpr TeamReduplicationBuffer(
                reduplication::planner::ReduplicationPlanner const & planner
            )
            : _accumulated_thread_local_slot_counts(planner.worker_count(), 0)
            {
                size_t total_thread_local_slots = 0;
                auto const & cache_slots_per_worker = planner.cache_slots_per_worker();
                for (size_t worker_id = 0; worker_id < planner.worker_count(); ++worker_id) {
                    _accumulated_thread_local_slot_counts[worker_id] = total_thread_local_slots;
                    auto const slots_count = cache_slots_per_worker[worker_id];
                    total_thread_local_slots += slots_count;
                }
                _thread_local_slots = std::make_unique<SlotType[]>(total_thread_local_slots);
                for (size_t i = 0; i < total_thread_local_slots; ++i) {
                    _thread_local_slots[i].template initialize_meta<LocalSlotMetaData>();
                }
                _shared_slots = std::make_unique<SlotType[]>(planner.shared_cache_slots());
                for (size_t i = 0; i < planner.shared_cache_slots(); ++i) {
                    _shared_slots[i].template initialize_meta<SharedSlotMetaData>();
                }
                _tenant_slots = std::make_unique<SlotType[]>(planner.tenant_cache_slots());
                for (size_t i = 0; i < planner.tenant_cache_slots(); ++i) {
                    _tenant_slots[i].template initialize_meta<SharedSlotMetaData>();
                }
                _tenant_slots_count = planner.tenant_cache_slots();

                _total_slots = total_thread_local_slots + planner.shared_cache_slots();
                _total_thread_local_slots_count = total_thread_local_slots;
                _worker_count = planner.worker_count();
                if (_worker_count == 1) {
                    fprintf(
                        stderr,
                        "Warning: TeamReduplicationBuffer instantiated with worker_count == 1. Consider using SoloReduplicationBuffer instead.\n"
                    );
                    exit(999);
                }
            }

            size_t physical_size_bytes() const noexcept {
                size_t total_size = sizeof(*this);
                total_size += (_total_slots+_tenant_slots_count) * (sizeof(ValueT) * (ChunkSizeInBytes / sizeof(ValueT)) + sizeof(SlotType));
                return total_size;
            }
            size_t slots_count() const noexcept {
                return _total_slots;
            }
            size_t tenant_slots_count() const noexcept {
                return _tenant_slots_count;
            }

        private:
            std::vector<size_t>         _accumulated_thread_local_slot_counts;
            std::unique_ptr<SlotType[]> _thread_local_slots;
            std::unique_ptr<SlotType[]> _shared_slots;
            std::unique_ptr<SlotType[]> _tenant_slots;
            size_t                      _total_slots{0};
            size_t                      _tenant_slots_count{0};
            size_t                      _total_thread_local_slots_count{0};
            size_t                      _worker_count{0};
    };


    template <class ValueT, uint32_t ChunkSizeInBytes>
    class SoloReduplicationBuffer {
        public:
            using ValueType = ValueT;
            consteval static size_t ChunkSizeBytes() { return ChunkSizeInBytes; };
    
        private:
            using SlotType            = detail::Slot<ValueType, ChunkSizeInBytes>;
        public:
            SlotType& get_thread_local_slot(size_t const slot_index) noexcept {
                return _thread_local_slots[slot_index];
            }
            std::span<SlotType> get_thread_local_slots_span() noexcept {
                return {
                    _thread_local_slots.get(),
                    _total_slots
                };
            }
            
            std::span<SlotType> get_tenant_slots_span() noexcept {
                return {
                    _tenant_slots.get(),
                    _tenant_slots_count
                };
            }

            DevourableSpan<ValueT, SlotMetaData> get_thread_local_devourable_span(
                ChunkIdType const chunk_id,
                ChunkPositionDescriptor const & position
            ) noexcept {
                auto & slot = get_thread_local_slot(
                    position.slot_index
                );
                slot.slot_meta().wait_until_ready(chunk_id);
                return DevourableSpan<ValueT, SlotMetaData>(
                    slot.get_span(),
                    slot.get_mutable_slot_meta(),
                    chunk_id
                );
            }
            
            DevourableSpan<ValueT, SlotMetaData> get_tenant_devourable_span(
                ChunkIdType const chunk_id,
                size_t slot_index
            ) noexcept {
                size_t const normalized_index = slot_index % _tenant_slots_count;
                auto & slot = _tenant_slots[normalized_index];
                slot.slot_meta().wait_until_ready(chunk_id);
                return DevourableSpan<ValueT, SlotMetaData>(
                    slot.get_span(),
                    slot.get_mutable_slot_meta(),
                    chunk_id
                );
            }

        public:
            void reset() noexcept {
                for (size_t i = 0; i < _total_slots; ++i) {
                    _thread_local_slots[i].reset();
                }
                for (size_t i = 0; i < _tenant_slots_count; ++i) {
                    _tenant_slots[i].reset();
                }
            }
            size_t worker_count() const noexcept {
                return _worker_count;
            }

        public:
            constexpr SoloReduplicationBuffer(
                reduplication::planner::ReduplicationPlanner const & planner
            ): _worker_count(planner.worker_count())
            {
                size_t total_slots_count = 0;
                for (auto const & slots_count: planner.cache_slots_per_worker()) {
                    total_slots_count += slots_count;
                }
                _thread_local_slots = std::make_unique<SlotType[]>(total_slots_count);
                for (size_t i = 0; i < total_slots_count; ++i) {
                    _thread_local_slots[i].template initialize_meta<LocalSlotMetaData>();
                }
                _tenant_slots = std::make_unique<SlotType[]>(planner.tenant_cache_slots());
                for (size_t i = 0; i < planner.tenant_cache_slots(); ++i) {
                    _tenant_slots[i].template initialize_meta<SharedSlotMetaData>();
                }
                _total_slots = total_slots_count;
                _tenant_slots_count = planner.tenant_cache_slots();
                if (_worker_count != 1) {
                    fprintf(
                        stderr,
                        "Warning: SoloReduplicationBuffer instantiated with worker_count != 1 (%zu). This may lead to unexpected behavior.\n",
                        _worker_count
                    );
                    exit(999);
                }
            }

            size_t physical_size_bytes() const noexcept {
                size_t total_size = sizeof(*this);
                total_size += (_total_slots+_tenant_slots_count) * (sizeof(ValueT) * (ChunkSizeInBytes / sizeof(ValueT)) + sizeof(SlotType));
                return total_size;
            }
            size_t slots_count() const noexcept {
                return _total_slots;
            }
            size_t tenant_slots_count() const noexcept {
                return _tenant_slots_count;
            }

        private:
            size_t const                _worker_count;    
            size_t                      _total_slots{0}; 
            size_t                      _tenant_slots_count{0}; 
            std::unique_ptr<SlotType[]> _thread_local_slots;
            std::unique_ptr<SlotType[]> _tenant_slots;
            
    };



}

template <class ValueT, class SlotMetaDataT>
using DevourableSpan = reduplication::DevourableSpan<ValueT, SlotMetaDataT>;

template <typename T, uint32_t ChunkSizeInBytes>
using solo_buffer_t = reduplication::SoloReduplicationBuffer<T, ChunkSizeInBytes>;
template <typename T, uint32_t ChunkSizeInBytes>
using team_buffer_t = reduplication::TeamReduplicationBuffer<T, ChunkSizeInBytes>;

template <typename T, uint32_t ChunkSizeInBytes>
using buffer_type = std::variant<solo_buffer_t<T, ChunkSizeInBytes>, team_buffer_t<T, ChunkSizeInBytes>>;

template <typename T, uint32_t ChunkSizeInBytes>
buffer_type<T, ChunkSizeInBytes> make_buffer(reduplication::planner::ReduplicationPlanner const& planner) {
    if (planner.worker_count() > 1) {
        return buffer_type<T, ChunkSizeInBytes>{std::in_place_type<team_buffer_t<T, ChunkSizeInBytes>>, planner};
    } else {
        return buffer_type<T, ChunkSizeInBytes>{std::in_place_type<solo_buffer_t<T, ChunkSizeInBytes>>, planner};
    }
}