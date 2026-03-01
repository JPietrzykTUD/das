#pragma once

#include <cstdint>
#include <type_traits>
#include <ostream>
#include <bit>
#include <cstdint>
#include <type_traits>
#include <atomic>
#include <limits>
#include <cassert>


#include "threading/thread_utils.hpp"
#include "transform/dedup/memory/delta_column_traits.hpp"
#include "transform/dedup/delta/reduplication_planner.hpp"
#include "misc/utils.hpp"

namespace reduplication {

    namespace detail {
        /**
         * @brief Per-epoch reduplication state stored in the low 3 bits.
         *
         * @details
         * - @c UnderConstruction: producer is writing/reduplicating the slot.
         * - @c Ready: the slot's bytes are fully constructed and visible to readers.
         * - @c Consumed: the consumer finished; slot is evictable/reusable.
         * 
         * Will be MSB in State to allow for sane fetch_sub while decrementing RefCount if the State is Ready
         */
        enum class ReduplicationProgress : uint8_t {
            Ready             = 0b0,
            UnderConstruction = 0b1,
            _max_value        = Ready
        };
        static const char* reduplication_progress_to_str(ReduplicationProgress const & m) {
            switch (m) {
                case ReduplicationProgress::UnderConstruction:  return "ReduplicationProgress.UnderConstruction";
                case ReduplicationProgress::Ready:              return "ReduplicationProgress.Ready";
            }
            return "ReduplicationProgress.(unknown)";
        }

        inline std::ostream&
        operator<<(std::ostream& os,
                ReduplicationProgress const & s) {
            return os << reduplication_progress_to_str(s);
        }

        struct ReduplicationState {
            using underlying_type = uint64_t;
            static_assert(sizeof(ChunkIdType) == 4, "ChunkID has to be 32 bit, or we die.");
            static consteval ChunkIdType nchunk() noexcept {
                return std::numeric_limits<ChunkIdType>::max();
            }
            /**
             * State Layout
             * State[ 0:30] => RefCount
             * State[31:62] => ChunkId
             * State[63]    => ProgressState
             */
            static consteval underlying_type progress_shift() noexcept {
                return sizeof(underlying_type) * CHAR_BIT - 1 /* MSB for ProgressState */;
            }
            static consteval underlying_type chunk_id_shift() noexcept {
                return 31; /* Next 32 bits for ChunkId */
            }
            static consteval underlying_type only_chunk_id() noexcept {
                return (static_cast<underlying_type>(1) << chunk_id_shift()) - 1;
            }
            static consteval underlying_type ref_count_shift() noexcept {
                return 0; /* Last 31 bits for RefCount */
            }
            static consteval uint32_t max_ref_count() noexcept {
                return (1ul << 31) - 1;
            }
            static consteval underlying_type msb() noexcept {
                return static_cast<underlying_type>(1) << progress_shift();
            }
            static consteval underlying_type clear_msb() noexcept {
                return ~msb();
            }
            static consteval underlying_type ref_mask() noexcept {
                return (static_cast<underlying_type>(1) << 31) - 1;
            }
            static consteval underlying_type dummy_reduplication_state_value() noexcept {
                return 
                        (static_cast<underlying_type>(ReduplicationProgress::Ready) << progress_shift()) /* MSB Progress State */
                    | (static_cast<underlying_type>(nchunk()) << chunk_id_shift()) /* ChunkId */
                    | (static_cast<underlying_type>(0) << ref_count_shift());
            }
            static underlying_type make_reduplication_state_value(
                ChunkIdType const chunk_id,
                ReduplicationProgress const progress,
                uint32_t ref_count
            ) noexcept {
                return 
                        (static_cast<underlying_type>(progress) << progress_shift()) /* MSB Progress State */
                    | (static_cast<underlying_type>(chunk_id) << chunk_id_shift()) /* ChunkId */
                    | (static_cast<underlying_type>(ref_count) << ref_count_shift());
            }
            static underlying_type make_reduplication_state_value(
                ChunkIdType const chunk_id,
                ReduplicationProgress const progress
            ) noexcept {
                return 
                        (static_cast<underlying_type>(progress) << progress_shift()) /* MSB Progress State */
                    | (static_cast<underlying_type>(chunk_id) << chunk_id_shift()); /* ChunkId */
            }
            static ChunkIdType get_chunk_id(underlying_type const value) noexcept {
                return static_cast<ChunkIdType>(
                    (value & clear_msb()) >> chunk_id_shift()
                );
            }
            static ReduplicationProgress get_progress(underlying_type const value) noexcept {
                return static_cast<ReduplicationProgress>(
                    (value & msb()) >> progress_shift()
                );
            }
            static bool compare_chunk_id_and_progress(underlying_type const lhs, underlying_type const rhs) noexcept {
                return 
                    (get_chunk_id(lhs) == get_chunk_id(rhs)) &&
                    (get_progress(lhs) == get_progress(rhs));
            }
            static underlying_type set_progress(underlying_type const value, ReduplicationProgress const progress) noexcept {
                return 
                    (value & clear_msb()) |
                    (static_cast<underlying_type>(progress) << progress_shift());
            }
            static uint32_t get_ref_count(underlying_type const value) noexcept {
                return static_cast<uint32_t>(
                    (value & ref_mask()) >> ref_count_shift()
                );
            }
        };


    }


    using ReduplicationState = detail::ReduplicationState;

    class SlotMetaData {        
        protected:
            using ReduplicationStateValue = typename ReduplicationState::underlying_type;
            virtual void _notify_waiters_after_transition_to_ready_impl() noexcept = 0;
            virtual void _notify_waiters_refcount_changed_impl() noexcept = 0;
            // virtual void _transition_to_under_construction_impl(ChunkIdType const, size_t const, ChunkIdType ) noexcept = 0;
            virtual void _transition_to_ready_impl(ChunkIdType const) noexcept = 0;

        public: // Accessors for consumers / producers
            void wait_until_ready(ChunkIdType const target_chunk_id) const noexcept {
                auto const & state = _state.get();

                ReduplicationStateValue const target_state= ReduplicationState::make_reduplication_state_value(
                    target_chunk_id,
                    detail::ReduplicationProgress::Ready
                );

                for (unsigned attempt = 0; attempt < 64; ++attempt) {
                    ReduplicationStateValue current_state = state.load(std::memory_order_acquire);
                    if (ReduplicationState::compare_chunk_id_and_progress(current_state, target_state)) {
                        return;
                    }
                    cpu_relax();
                }

                while (true) {
                    ReduplicationStateValue current_state = state.load(std::memory_order_acquire);
                    if (ReduplicationState::compare_chunk_id_and_progress(current_state, target_state)) {
                        return;
                    }
                    // state.wait(current_state,  std::memory_order_acquire);
                }
            }
            void reset() noexcept {
                _state.get().store(ReduplicationState::dummy_reduplication_state_value(), std::memory_order_release);
            }
            size_t set_effective_size(size_t s) noexcept {
                return _effective_size = s;
            }
            size_t effective_size() const noexcept {
                return _effective_size;
            }

        virtual ~SlotMetaData() = default;
        
        public: // Accessors for producers
            void transition_to_under_construction(this auto&& self, ChunkIdType const next_chunk_id, size_t const next_reference_count, ChunkIdType expected_chunk_id = ReduplicationState::nchunk()) noexcept 
            {
                // LOG_INFO_FMT("Transitioning to UnderConstruction for chunk_id={}, next_reference_count={}. Waiting for references ({}) to be released", next_chunk_id, next_reference_count, self._reference_count.get().load(std::memory_order_acquire));
                assert(next_reference_count > 0);
                ReduplicationStateValue const next_state = ReduplicationState::make_reduplication_state_value(
                    next_chunk_id,
                    detail::ReduplicationProgress::UnderConstruction,
                    next_reference_count
                );              
                ReduplicationStateValue expected_state = ReduplicationState::make_reduplication_state_value(
                    expected_chunk_id,
                    detail::ReduplicationProgress::Ready,
                    0
                );

                auto & state_atomic = self._state.get();
                while(true) {
                    for (size_t i = 0; i < 64; ++i) {
                        if (state_atomic.compare_exchange_weak(
                            expected_state,
                            next_state,
                            std::memory_order_acq_rel,
                            std::memory_order_acquire
                        )) {
                            return;
                        }
                        cpu_relax();
                        expected_state = ReduplicationState::make_reduplication_state_value(
                            expected_chunk_id,
                            detail::ReduplicationProgress::Ready,
                            0
                        );
                    }
                    // state_atomic.wait(expected_state, std::memory_order_acquire);
                    expected_state = ReduplicationState::make_reduplication_state_value(
                        expected_chunk_id,
                        detail::ReduplicationProgress::Ready,
                        0
                    );
                }
            }
            void transition_to_ready(this auto&& self, ChunkIdType const current_chunk_id) noexcept {
                self._transition_to_ready_impl(current_chunk_id);
                self._notify_waiters_after_transition_to_ready_impl();
            }
            void decrement_reference_count(this auto&& self) noexcept {
                assert(ReduplicationState::get_ref_count(self._state.get().load(std::memory_order_acquire)) > 0);
                
                --(self._state.get());
                self._notify_waiters_refcount_changed_impl();
            }
        protected:
            PaddedField<std::atomic<ReduplicationStateValue>> _state{ReduplicationState::dummy_reduplication_state_value()};
            size_t _effective_size{0};
    };


    /**
     * Contract for local slot metadata: 
     * - only one producer per slot
     * - access happens strictly in order
     * - existing workplan lays out when evictions happen
     * - no need for chunk_id comparisons (!)
     */
    class LocalSlotMetaData: public SlotMetaData {
        using super = SlotMetaData;
        friend super;
        using super::ReduplicationStateValue;

        private: // Implementations for producers
            // void _transition_to_under_construction_impl(ChunkIdType const next_chunk_id, size_t const next_reference_count, ChunkIdType expected_chunk_id = ReduplicationState::nchunk()) noexcept override {
            //     ReduplicationStateValue const next_state = ReduplicationState::make_reduplication_state_value(
            //         next_chunk_id,
            //         detail::ReduplicationProgress::UnderConstruction,
            //         next_reference_count
            //     );
            //     _state.get().store(next_state, std::memory_order_release);                
            // }
            void _transition_to_ready_impl(ChunkIdType const current_chunk_id) noexcept override {
                auto & state_atomic = _state.get();
                auto current_state = state_atomic.load(std::memory_order_acquire);
                auto const next_state = ReduplicationState::set_progress(current_state, detail::ReduplicationProgress::Ready);
                state_atomic.store(next_state, std::memory_order_release);
            }
            void _notify_waiters_after_transition_to_ready_impl() noexcept override {
                _state.get().notify_one();
            }
            void _notify_waiters_refcount_changed_impl() noexcept override {
                _state.get().notify_one();
            }

    };

    /** 
     * Contract for Shared slot metadata:
     * - multiple reader (producers) one writer per slot
     * - access may happen out-of-order
     * - existing workplan lays out when evictions happen
     * - need for chunk_id comparisons
     */
    class SharedSlotMetaData: public SlotMetaData {
        using super = SlotMetaData;
        friend super;
        using super::ReduplicationStateValue;
            
        private: // Implementations for producers
            // void _transition_to_under_construction_impl(ChunkIdType const next_chunk_id, size_t const next_reference_count, ChunkIdType expected_chunk_id = ReduplicationState::nchunk()) noexcept override {
            //     ReduplicationStateValue const next_state = ReduplicationState::make_reduplication_state_value(
            //         next_chunk_id,
            //         detail::ReduplicationProgress::UnderConstruction,
            //         next_reference_count
            //     );              
            //     ReduplicationStateValue expected_state = ReduplicationState::make_reduplication_state_value(
            //         expected_chunk_id,
            //         detail::ReduplicationProgress::Ready,
            //         0
            //     );

            //     auto & state_atomic = _state.get();

            //     for (size_t i = 0; i < 64; ++i) {
            //         if (state_atomic.compare_exchange_weak(
            //             expected_state,
            //             next_state,
            //             std::memory_order_acq_rel,
            //             std::memory_order_acquire
            //         )) {
            //             return;
            //         }
            //         cpu_relax();
            //         expected_state = ReduplicationState::make_reduplication_state_value(
            //             expected_chunk_id,
            //             detail::ReduplicationProgress::Ready,
            //             0
            //         );
            //     }

            //     while (!
            //         (state_atomic.compare_exchange_strong(
            //             expected_state,
            //             next_state,
            //             std::memory_order_acq_rel,
            //             std::memory_order_acquire
            //         ))
            //     ) {
            //         state_atomic.wait(expected_state, std::memory_order_acquire);
            //         expected_state = ReduplicationState::make_reduplication_state_value(
            //             expected_chunk_id,
            //             detail::ReduplicationProgress::Ready,
            //             0
            //         );
            //     }           
            // }
            void _transition_to_ready_impl(
                ChunkIdType const current_chunk_id
            ) noexcept override {
                auto & state_atomic = _state.get();
                auto const observed_state_value = state_atomic.load(std::memory_order_acquire);

                auto const observed_ref_count = ReduplicationState::get_ref_count(observed_state_value);
                auto const observed_chunk_id = ReduplicationState::get_chunk_id(observed_state_value);
                assert(observed_ref_count > 0);
                assert(observed_chunk_id == current_chunk_id);

                ReduplicationStateValue const next_state = ReduplicationState::make_reduplication_state_value(
                    observed_chunk_id,
                    detail::ReduplicationProgress::Ready,
                    observed_ref_count
                );
                                
                ReduplicationStateValue expected_state = ReduplicationState::make_reduplication_state_value(
                    observed_chunk_id,
                    detail::ReduplicationProgress::UnderConstruction,
                    observed_ref_count
                );

                for (size_t i = 0; i < 64; ++i) {
                    if (state_atomic.compare_exchange_weak(
                        expected_state,
                        next_state,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire
                    )) {
                        return;
                    }
                    cpu_relax();
                    expected_state = ReduplicationState::make_reduplication_state_value(
                        observed_chunk_id,
                        detail::ReduplicationProgress::UnderConstruction,
                        observed_ref_count
                    );
                }

                while (!
                    (state_atomic.compare_exchange_strong(
                        expected_state,
                        next_state,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire
                    ))
                ) {
                    state_atomic.wait(expected_state, std::memory_order_acquire);
                    expected_state = ReduplicationState::make_reduplication_state_value(
                        observed_chunk_id,
                        detail::ReduplicationProgress::UnderConstruction,
                        observed_ref_count
                    );
                }
            }
            void _notify_waiters_after_transition_to_ready_impl() noexcept override {
                _state.get().notify_all();
            }
            void _notify_waiters_refcount_changed_impl() noexcept override {
                _state.get().notify_all();
            }
            
    };



}