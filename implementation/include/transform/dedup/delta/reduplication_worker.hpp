#pragma once

#include <cstdint>
#include <type_traits>
#include <atomic>
#include <memory>
#include <span>
#include <vector>
#include <stop_token>
#include <thread>


#include "threading/thread_utils.hpp"
#include "transform/dedup/delta/reduplication_planner.hpp"
#include "transform/dedup/delta/reduplication_slotmeta.hpp"
#include "transform/dedup/delta/reduplication_buffer.hpp"
#include <perfcpp/event_counter.h>
#include <latch>
#include <set>

namespace reduplication::worker {

    template <class BufferCacheType, class DeltaEncodedColumnType>
    class ReduplicationWorker {
        public:
            ReduplicationWorker(BufferCacheType & buffer_cache, size_t worker_id) noexcept
            : _buffer_cache(buffer_cache)
            , _worker_id(worker_id)
            {}
            ReduplicationWorker(ReduplicationWorker const&)            = delete;
            ReduplicationWorker& operator=(ReduplicationWorker const&) = delete;
            ReduplicationWorker(ReduplicationWorker&&)                 noexcept = default;
            ReduplicationWorker& operator=(ReduplicationWorker&&)      noexcept = delete;

            void operator()(
                DeltaEncodedColumnType const & delta_column,
                std::vector<reduplication::planner::WorkItemDescriptor> const & work_items,
                size_t const worker_id,
                std::stop_token stop_token
            ) 
            requires std::is_same_v<
                BufferCacheType,
                reduplication::SoloReduplicationBuffer<
                    typename BufferCacheType::ValueType,
                    BufferCacheType::ChunkSizeBytes()
                >
            > {
                // Single thread execution with solo buffer cache
                using ValueType = typename BufferCacheType::ValueType;
                using DeltaType = typename DeltaEncodedColumnType::template delta_t<ValueType>;
                auto thread_local_buffer_cache_span = _buffer_cache.get_thread_local_slots_span();
                auto tenant_buffer_cache = _buffer_cache.get_tenant_slots_span();
                for (auto const & [step_number, step]: std::views::enumerate(work_items)) {
                    LOG_INFO_FMT("Worker {}: Processing step {} (chunk_id={}, read_slot={}:{}, write_slot={} in_place={})", worker_id, step_number, step.get_chunk_id(), (step.is_origin_read() ? "origin":"cache"), step.get_read_slot_index(), step.get_write_slot_index(), step.is_inplace_update());
                    if (stop_token.stop_requested()) {
                        break;
                    }

                    auto const write_slot_index = step.get_write_slot_index();

                    auto & write_slot = step.is_tenant_write() ? 
                            tenant_buffer_cache[write_slot_index] : 
                            thread_local_buffer_cache_span[write_slot_index];

                    std::span<ValueType> write_span = write_slot.get_mutable_span();
                    auto & write_slot_meta = write_slot.get_mutable_slot_meta();

                    LOG_INFO_FMT("Worker {}: Step {} - Transitioning to UnderConstruction for chunk_id={} (reference_count: {})", worker_id, step_number, step.get_chunk_id(), step.get_reference_count());
                    if (step.is_inplace_update()) {
                        // For an in-place update, this is the read slot. We know it has to be 1 as of now
                        write_slot_meta.decrement_reference_count();
                    } 

                    write_slot_meta.transition_to_under_construction(step.get_chunk_id(), step.get_reference_count(), step.get_previous_occupant_chunk_id());

                    // std::cout << std::format("Worker {}: Step {} - Fetching delta span for chunk_id={}", worker_id, step_number, step.get_chunk_id()) << std::endl;
                    LOG_INFO_FMT("Worker {}: Step {} - Fetching delta span for chunk_id={}", worker_id, step_number, step.get_chunk_id());
                    
                    std::span<DeltaType const> delta_span = step.is_tenant_write() ? 
                        delta_column.template tenant_chunk_as_span<DeltaType const>(step.get_tenant_id(), step.get_chunk_id()) :
                        delta_column.template chunk_as_span<DeltaType const>(step.get_chunk_id());

                    if(!step.is_inplace_update()){
                        if (step.is_origin_read()) {
                            std::span<ValueType const> read_span = delta_column.template chunk_as_span<ValueType const>(step.get_read_slot_index());

                            LOG_INFO_FMT("Worker {}: Step {} - Copying from ORIGIN (chunk_id={}, read_slot=column:{}, write_slot={}:{}, size_bytes={})", 
                                worker_id, step_number, step.get_chunk_id(), step.get_read_slot_index(), 
                                (step.is_local_write() ? "local" : (step.is_shared_write() ? "shared" : "tenant")),
                                step.get_write_slot_index(), step.template original_size_in_bytes<BufferCacheType::ChunkSizeBytes(), ValueType>());
                            std::memcpy(
                                write_span.data(),
                                read_span.data(),
                                step.template original_size_in_bytes<BufferCacheType::ChunkSizeBytes(), ValueType>()
                            );
                        } else {
                            auto const read_slot_index = step.get_read_slot_index();
                            auto & read_slot = thread_local_buffer_cache_span[read_slot_index];
                            LOG_INFO_FMT("Worker {}: Step {} - Copying from {} read slot (chunk_id={}, read_slot={}:{}, write_slot={}:{}, size_bytes={})", 
                                worker_id, step_number, read_slot_index, step.get_chunk_id(), 
                                (step.is_local_read() ? "local" : "shared"),
                                step.get_read_slot_index(), 
                                (step.is_local_write() ? "local" : (step.is_shared_write() ? "shared" : "tenant")),
                                step.get_write_slot_index(), step.template original_size_in_bytes<BufferCacheType::ChunkSizeBytes(), ValueType>());
                            std::span<ValueType const> read_span = read_slot.get_span();
                            auto & read_slot_meta = read_slot.get_mutable_slot_meta();
                            read_slot_meta.wait_until_ready(step.get_parent_chunk_id());  /////// <<<<<<<<<<<<<<<<<<<<<<<--------------------------
                            // Copy base data to target
                            std::memcpy(
                                write_span.data(),
                                read_span.data(),
                                step.template original_size_in_bytes<BufferCacheType::ChunkSizeBytes(), ValueType>()
                            );
                            LOG_INFO_FMT("Worker {}: Step {} - Decrementing reference count for {} read slot (chunk_id={})", worker_id, step_number, (step.is_local_read() ? "local" : "shared"), step.get_chunk_id());
                            read_slot_meta.decrement_reference_count();
                        }
                    }
                    LOG_INFO_FMT("Worker {}: Step {} - Performing reduplication for chunk_id={}", worker_id, step_number, step.get_chunk_id());
                    // Perform reduplication
                    for (auto const & delta: delta_span) {
                        write_span[delta.offset()] = delta.value();
                    }
                    LOG_INFO_FMT("Worker {}: Step {} - Setting effective size and transitioning to Ready for chunk_id={}", worker_id, step_number, step.get_chunk_id());
                    write_slot_meta.set_effective_size(step.template original_size_in_bytes<BufferCacheType::ChunkSizeBytes(), ValueType>());
                    write_slot_meta.transition_to_ready(step.get_chunk_id());
                    LOG_INFO_FMT("Worker {}: Completed step {} (chunk_id={})", worker_id, step_number, step.get_chunk_id());
                }
            }
            void operator()(
                DeltaEncodedColumnType const & delta_column,
                std::vector<reduplication::planner::WorkItemDescriptor> const & work_items,
                size_t const worker_id,
                std::stop_token stop_token
            ) 
            requires std::is_same_v<
                BufferCacheType,
                reduplication::TeamReduplicationBuffer<
                    typename BufferCacheType::ValueType,
                    BufferCacheType::ChunkSizeBytes()
                >
            > {
                // Single thread execution with TeamReduplicationBuffer --> potential shared slots involvement
                using ValueType = typename BufferCacheType::ValueType;
                using DeltaType = typename DeltaEncodedColumnType::template delta_t<ValueType>;
                std::span<typename BufferCacheType::SlotType> thread_local_buffer_cache_span = _buffer_cache.get_thread_local_slots_span(worker_id);
                std::span<typename BufferCacheType::SlotType> shared_buffer_cache_span = _buffer_cache.get_shared_slots_span();
                auto tenant_buffer_cache = _buffer_cache.get_tenant_slots_span();

                for (auto const & [step_number, step]: std::views::enumerate(work_items)) {
                    LOG_INFO_FMT("Worker {}: Processing step {} (chunk_id={}, read_slot={}:{}, write_slot={}:{} in_place={})", 
                        worker_id, step_number, step.get_chunk_id(), 
                        (step.is_origin_read() ? "column": (step.is_local_read() ? "local" : "shared")), step.get_read_slot_index(), 
                        (step.is_local_write() ? "local" : (step.is_shared_write() ? "shared" : "tenant")),
                        step.get_write_slot_index(), step.is_inplace_update());
                    if (stop_token.stop_requested()) {
                        break;
                    }

                    auto const write_slot_index = step.get_write_slot_index();
                    
                    auto & write_slot = step.is_tenant_write() ? 
                        tenant_buffer_cache[step.get_write_slot_index()] : 
                        (step.is_local_write() ?
                            thread_local_buffer_cache_span[write_slot_index] :
                            shared_buffer_cache_span[write_slot_index]);
                    
                    std::span<ValueType> write_span = write_slot.get_mutable_span();
                    auto  & write_slot_meta = write_slot.get_mutable_slot_meta();
                    
                    LOG_INFO_FMT("Worker {}: Step {} - Transitioning to UnderConstruction for chunk_id={} (reference_count: {})", worker_id, step_number, step.get_chunk_id(), step.get_reference_count());
                    if (step.is_inplace_update()) {
                        // For an in-place update, this is the read slot. We know it has to be 1 as of now
                        write_slot_meta.decrement_reference_count();
                    } 
                    // transition_to_under_construction is blocking until expected state is observed (step.get_chunk_id(), UnderConstruction, step.get_reference_count())
                    write_slot_meta.transition_to_under_construction(step.get_chunk_id(), step.get_reference_count(), step.get_previous_occupant_chunk_id());

                    LOG_INFO_FMT("Worker {}: Step {} - Fetching delta span for chunk_id={}", worker_id, step_number, step.get_chunk_id());
                    std::span<DeltaType const> delta_span = step.is_tenant_write() ? 
                        delta_column.template tenant_chunk_as_span<DeltaType const>(step.get_tenant_id(), step.get_chunk_id()) :
                        delta_column.template chunk_as_span<DeltaType const>(step.get_chunk_id());

                    if(!step.is_inplace_update()){
                        if (step.is_origin_read()) {
                            std::span<ValueType const> read_span = delta_column.template chunk_as_span<ValueType const>(step.get_read_slot_index());
                            // Copy base data to target

                            LOG_INFO_FMT("Worker {}: Step {} - Copying from ORIGIN (chunk_id={}, read_slot=column:{}, write_slot={}:{}, size_bytes={})", 
                                worker_id, step_number, step.get_chunk_id(), step.get_read_slot_index(), 
                                (step.is_local_write() ? "local" : (step.is_shared_write() ? "shared" : "tenant")),
                                step.get_write_slot_index(), step.template original_size_in_bytes<BufferCacheType::ChunkSizeBytes(), ValueType>());
                            std::memcpy(
                                write_span.data(),
                                read_span.data(),
                                step.template original_size_in_bytes<BufferCacheType::ChunkSizeBytes(), ValueType>()
                            );
                        } else {
                            auto const read_slot_index = step.get_read_slot_index();
                            auto & read_slot = step.is_local_read() ?
                                thread_local_buffer_cache_span[read_slot_index] :
                                shared_buffer_cache_span[read_slot_index];
                            
                            LOG_INFO_FMT("Worker {}: Step {} - Copying from {} read slot (chunk_id={}, read_slot={}:{}, write_slot={}:{}, size_bytes={})", 
                                worker_id, step_number, read_slot_index, step.get_chunk_id(), 
                                (step.is_local_read() ? "local" : "shared"),
                                step.get_read_slot_index(), 
                                (step.is_local_write() ? "local" : (step.is_shared_write() ? "shared" : "tenant")),
                                step.get_write_slot_index(), step.template original_size_in_bytes<BufferCacheType::ChunkSizeBytes(), ValueType>());
                            std::span<ValueType const> read_span = read_slot.get_span();
                            auto & read_slot_meta = read_slot.get_mutable_slot_meta();
                            read_slot_meta.wait_until_ready(step.get_parent_chunk_id());  /////// <<<<<<<<<<<<<<<<<<<<<<<--------------------------
                            // Copy base data to target
                            std::memcpy(
                                write_span.data(),
                                read_span.data(),
                                step.template original_size_in_bytes<BufferCacheType::ChunkSizeBytes(), ValueType>()
                            );
                            LOG_INFO_FMT("Worker {}: Step {} - Decrementing reference count for {} read slot (chunk_id={})", worker_id, step_number, (step.is_local_read() ? "local" : "shared"), step.get_chunk_id());
                            read_slot_meta.decrement_reference_count();
                        }
                    }
                    LOG_INFO_FMT("Worker {}: Step {} - Performing reduplication for chunk_id={}", worker_id, step_number, step.get_chunk_id());
                    // Perform reduplication
                    for (auto const & delta: delta_span) {
                        write_span[delta.offset()] = delta.value();
                    }
                    LOG_INFO_FMT("Worker {}: Step {} - Setting effective size and transitioning to Ready for chunk_id={}", worker_id, step_number, step.get_chunk_id());
                    write_slot_meta.set_effective_size(step.template original_size_in_bytes<BufferCacheType::ChunkSizeBytes(), ValueType>());
                    write_slot_meta.transition_to_ready(step.get_chunk_id());
                    LOG_INFO_FMT("Worker {}: Completed step {} (chunk_id={})", worker_id, step_number, step.get_chunk_id());
                }
            }

            size_t nworkers() const noexcept {
                return 1;
            }

        private:
            BufferCacheType & _buffer_cache;
            size_t      const _worker_id;
    };

}

namespace reduplication {
    template <class BufferCacheType, class DeltaEncodedColumnType>
    class ReduplicationThreadPool {
        private:
            struct Job {
                DeltaEncodedColumnType                       const & delta_column; // the objects outlive the threadpool so we do not need shared_ptr
                reduplication::planner::ReduplicationPlanner const & plan;
                #ifdef INCLUDE_PERF
                std::optional<perf::MultiThreadEventCounter*> perf_counter;
                #endif
            };


            void wait_for_new_submission(uint64_t last_seen_submission_counter, std::stop_token stop_token) noexcept {
                std::stop_callback cb{stop_token, [this]() noexcept {
                    _submission_counter.get().fetch_add(1, std::memory_order_release);
                    _submission_counter.get().notify_all();
                }};
                auto & submission_counter = _submission_counter.get();
                while (true) {
                    if (stop_token.stop_requested()) {
                        return;
                    }
                    auto observed_submission = submission_counter.load(std::memory_order_acquire);
                    if (observed_submission != last_seen_submission_counter) {
                        return;
                    }
                    submission_counter.wait(observed_submission,  std::memory_order_acquire);
                }
            }

            void worker_loop(size_t worker_id, std::stop_token stop_token) noexcept {
                auto current_submission = _submission_counter.get().load(std::memory_order_acquire);
                auto & worker = _workers[worker_id].get();
                _start_latch.arrive_and_wait();
                while (!stop_token.stop_requested()) {
                    wait_for_new_submission(current_submission, stop_token);
                    if (stop_token.stop_requested()) {
                        break;
                    }
                    current_submission = _submission_counter.get().load(std::memory_order_acquire);
                    
                    auto job = _current_job.get().load(std::memory_order_acquire);
                    if (job) {
                        #ifdef INCLUDE_PERF
                        bool _skip_perf = false;
                        if(job->perf_counter){
                            try {
                                job->perf_counter.value()->start(worker_id);
                            } catch (...) {
                                _skip_perf = true;
                            }
                        }
                        #endif
                        auto const & delta_column = job->delta_column;
                        auto const & plan = job->plan;
                        worker(
                            delta_column,
                            plan.get_workflow_for_worker(worker_id),
                            worker_id,
                            stop_token
                        );
                        #ifdef INCLUDE_PERF
                        if(job->perf_counter){
                            try {
                                if(!_skip_perf) job->perf_counter.value()->stop(worker_id);
                            } catch (...) {
                                _skip_perf = true;
                            }
                        }
                        #endif
                    }
                }
            }
        
        public:
            void submit(DeltaEncodedColumnType const& delta_column, reduplication::planner::ReduplicationPlanner const & plan, std::optional<perf::MultiThreadEventCounter*> perf_counter = std::nullopt) {
                auto job = std::make_shared<Job>(Job{delta_column, plan
                    #ifdef INCLUDE_PERF
                    , perf_counter
                    #endif
                });
                _current_job.get().store(job, std::memory_order_release);
                _submission_counter.get().fetch_add(1, std::memory_order_release);
                _submission_counter.get().notify_all();
            }
            void request_stop() noexcept {
                _stop_source.request_stop();
                _submission_counter.get().fetch_add(1, std::memory_order_release);
                _submission_counter.get().notify_all();
            }

            void teardown() {
                request_stop();
                for (auto & thread : _worker_threads) {
                    if (thread.joinable()) {
                        thread.join();
                    }
                }
                _worker_threads.clear();
                _workers.clear();
                _current_job.get().store({}, std::memory_order_release);
            }

            bool skip_perf(){return _skip_perf;}

        public:
            explicit ReduplicationThreadPool(BufferCacheType & buffer_cache)
                : _buffer_cache(buffer_cache)
                , _nworkers(buffer_cache.worker_count())
                , _stop_source()
                , _start_latch(buffer_cache.worker_count() + 1) 
            {
                _workers.reserve(buffer_cache.worker_count());
                for (size_t i = 0; i < buffer_cache.worker_count(); ++i) {
                    _workers.emplace_back(buffer_cache, i);
                }
                _worker_threads.reserve(buffer_cache.worker_count());
                for (size_t i = 0; i < buffer_cache.worker_count(); ++i) {
                    _worker_threads.emplace_back(
                        &ReduplicationThreadPool::worker_loop,
                        this,
                        i,
                        _stop_source.get_token()
                    );
                    // worker threads (producers) pin on cpu 1..n
                    #ifdef PIN_THREADS_TO_CORES
                    cpu_set_t cpuset;
                    CPU_ZERO(&cpuset);
                    CPU_SET(i+3, &cpuset);
                    int rc = pthread_setaffinity_np(_worker_threads[i].native_handle(), sizeof(cpu_set_t), &cpuset);
                    #endif
                }
                _start_latch.arrive_and_wait();
            }

            size_t nworkers() const noexcept {
                return _nworkers;
            }

        private:
            PaddedField<std::atomic<std::shared_ptr<Job>>> _current_job{nullptr};
            PaddedField<std::atomic<uint64_t>>             _submission_counter{0};
            BufferCacheType                              & _buffer_cache;
            size_t                                 const   _nworkers;
            std::vector<std::jthread>                      _worker_threads;
            std::stop_source                               _stop_source;
            std::latch                                     _start_latch;
            using WorkerType = reduplication::worker::ReduplicationWorker<BufferCacheType, DeltaEncodedColumnType>;
            std::vector<PaddedField<WorkerType>> _workers;
            bool _skip_perf{false};

    };
}
