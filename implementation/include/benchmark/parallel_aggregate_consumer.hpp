#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <concepts>
#include <immintrin.h>
#include <limits>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include <new>

#include "transform/dedup/delta/utils3.hpp" // provides DevourableSpan<T>
#include "threading/thread_utils.hpp"    // provides PaddedField

// --------------------- Span helpers ---------------------
template <class S>
concept HasGetSpan = requires(const S& s) { { s.get_span() }; };

template <HasGetSpan S>
auto to_span(const S& s) -> decltype(s.get_span()) { return s.get_span(); }

template <class T>
std::span<const T> to_span(std::span<const T> s) { return s; }

// Wrap-or-move into DevourableSpan<ValueT>
template <class ValueT, class U>
static inline DevourableSpan<ValueT> to_consumable(U&& u) noexcept{
    using span_t = DevourableSpan<ValueT>;
    using UU = std::remove_cvref_t<U>;
    if constexpr (std::is_same_v<UU, span_t>) {
        static_assert(!std::is_const_v<std::remove_reference_t<U>>,
                      "Iterator must yield a movable (non-const) DevourableSpan<T>.");
        return std::move(u);                   // move from iterator element
    } else {
        return span_t(to_span(std::forward<U>(u))); // wrap raw span-like
    }
}


class ActiveFetchLimiter {
    public:
        enum class AcquireResult {
            Acquired,
            Closed,
            Failed
        };
    private:
        int const        _max_concurrent_fetches;
        PaddedField<std::atomic<int>> _current_active_fetches;
        std::atomic<bool> _closed{false};
    public:
        explicit ActiveFetchLimiter(int max_concurrent_fetches) noexcept
        : _max_concurrent_fetches(max_concurrent_fetches)
        , _current_active_fetches(0)
        {}
    public:
        void close() noexcept {
            _closed.store(true, std::memory_order_release);
            // Force the wait-value to change so late waiters don't slleep
            _current_active_fetches.get().store(0, std::memory_order_release);
            _current_active_fetches.get().notify_all();
        }
        void reopen() noexcept {
            _current_active_fetches.get().store(0, std::memory_order_relaxed);
            _closed.store(false, std::memory_order_release);
            _current_active_fetches.get().notify_all();
        }
        template <int Repeat = 1>
        AcquireResult try_acquire() noexcept {
            if (_closed.load(std::memory_order_acquire)) return AcquireResult::Closed;
            int expected = _current_active_fetches.get().load(std::memory_order_relaxed);
            while (expected < _max_concurrent_fetches) {
                for (int i = 0; i < Repeat; ++i) {
                    if (_current_active_fetches.get().compare_exchange_weak(
                            expected, expected + 1,
                            std::memory_order_acquire,   // Success: acquire
                            std::memory_order_relaxed)) {
                        return AcquireResult::Acquired;
                    }
                    _mm_pause();
                    if (_closed.load(std::memory_order_acquire)) return AcquireResult::Closed;
                }
            }
            return AcquireResult::Failed; // too many active fetches
        }
        AcquireResult acquire() noexcept {
            if (_closed.load(std::memory_order_acquire)) return AcquireResult::Closed;

            if (try_acquire<64>() != AcquireResult::Failed) {
                if (_closed.load(std::memory_order_acquire)) {
                    release_one();                // release the optimistic slot
                    return AcquireResult::Closed;
                }
                return AcquireResult::Acquired;
            }

            int expected;
            while (true) {
                while (true) {
                    expected = _current_active_fetches.get().load(std::memory_order_relaxed);
                    if (expected < _max_concurrent_fetches) break;
                    if (_closed.load(std::memory_order_acquire)) return AcquireResult::Closed;
                    _current_active_fetches.get().wait(expected, std::memory_order_acquire);
                }

                if (_current_active_fetches.get().compare_exchange_weak(
                        expected, expected + 1,
                        std::memory_order_acquire, std::memory_order_relaxed))
                {
                    if (_closed.load(std::memory_order_acquire)) {
                        release_one();            // ALWAYS give it back if closed
                        return AcquireResult::Closed;
                    }
                    return AcquireResult::Acquired;
                }
                _mm_pause();
            }
        }

        void release_one() noexcept {
            // decrement; notify only when transitioning from full -> not-full
            int old = _current_active_fetches.get().fetch_sub(1, std::memory_order_release);
            if (old <= 0) {
                // If we're closed, keep it at 0 (don’t “heal”).
                if (!_closed.load(std::memory_order_acquire)) {
                    _current_active_fetches.get().fetch_add(1, std::memory_order_relaxed);
                }
                _current_active_fetches.get().notify_all();
                return;
                // // defensive: undo underflow or double-releas
                // _current_active_fetches.get().fetch_add(1, std::memory_order_relaxed);
                // _current_active_fetches.get().notify_all();
                // return;
            }
            if ((old == _max_concurrent_fetches) || (old == 1)) {
                _current_active_fetches.get().notify_one();
            }
        }
};


// --------------------- Example consumer ---------------------
template <class ValueT>
class AggregateConsumerBase {
    public:
        using param_t = DevourableSpan<ValueT>;

        void reset() noexcept { _accumulated = 0; }
        void merge(const AggregateConsumerBase& o) noexcept {
            _accumulated += o._accumulated;
        }

        // Take by value so RAII (~DevourableSpan) runs at end of consume().
        void consume(param_t s) noexcept {
            auto data = s.get_span();
            ValueT local{};
            for (auto v : data) local += v;
            _accumulated += local;
        }

        [[nodiscard]] ValueT       get_result() const noexcept { return _accumulated; }

    private:
        ValueT _accumulated{};
};

template <class ValueT>
class AggregateConsumer : public AggregateConsumerBase<ValueT> {
    public:
        using Base = AggregateConsumerBase<ValueT>;
        void consume(typename Base::param_t s) noexcept {
            Base::consume(std::move(s));
        }        
        [[nodiscard]] decltype(auto) info() const noexcept {
            return std::string{};
        }
};

template <class ValueT>
class MonitoredAggregateConsumer : public AggregateConsumer<ValueT> {
    public:
        using Base = AggregateConsumer<ValueT>;
        void consume(typename Base::param_t s) noexcept {
            auto start = std::chrono::high_resolution_clock::now();
            Base::consume(std::move(s));
            auto end = std::chrono::high_resolution_clock::now();
            _active_time += end - start;
            ++_chunks_processed;
            _bytes_processed += s.get_span().size_bytes();
        }
        void reset() noexcept {
            Base::reset();
            _active_time = std::chrono::duration<uint64_t, std::nano>::zero();
            _chunks_processed = 0;
            _chunks_per_worker.clear();
            _bytes_processed = 0;
        }
        void merge(const MonitoredAggregateConsumer& o) noexcept {
            Base::merge(o);
            _active_time += o._active_time;
            _chunks_processed += o._chunks_processed;
            _chunks_per_worker.push_back(o._chunks_processed);
            _bytes_processed += o._bytes_processed;
        }

        [[nodiscard]] decltype(auto) info() const noexcept {
            std::stringstream ss;
            std::chrono::duration<double, std::ratio<1>> active_time_sec = _active_time;
            ss  << "Chunks processed: " << _chunks_processed 
                << ". Active time: " << _active_time.count() << " ns"
                << ". Avg ns/chunk: " << (ns_per_chunk()) << " ns"
                << ". Avg throughput per chunk: " << (static_cast<double>(_bytes_processed) / 1000000000.0)  / (active_time_sec.count()) << " GB/s"
                << ". (Avg) Chunks per worker: ";
            for (int worker = 0; worker < _chunks_per_worker.size(); ++worker) {
                ss << worker << " -> " << _chunks_per_worker[worker];
                if (worker + 1 < _chunks_per_worker.size()) ss << ", ";
            }
            return ss.str();

        }
        
        [[nodiscard]] size_t get_chunks_processed() const noexcept { return _chunks_processed; }
    private:
        [[nodiscard]] double ns_per_chunk() const noexcept {
            if (_chunks_processed == 0) return 0.0;
            return static_cast<double>(_active_time.count()) / static_cast<double>(_chunks_processed);
        }
    private:
        std::size_t _chunks_processed{};
        std::size_t _bytes_processed{};
        std::chrono::duration<uint64_t, std::nano> _active_time{};
        std::vector<std::size_t> _chunks_per_worker{};
        
};


template <class ValueT, int Dummy = 0>
class AggregateRunner {
    private:
        using span_t    = DevourableSpan<ValueT>;
        using ConsumerT = AggregateConsumer<ValueT>;
        // using ConsumerT = MonitoredAggregateConsumer<ValueT>;

        struct DataIteratorWrapperBase {
            virtual ~DataIteratorWrapperBase() = default;
            virtual bool next(span_t& out) noexcept = 0; // move/wrap next element; false at end
        };
        template <class ItT, class SentinelT>
        class DataIteratorWrapper : public DataIteratorWrapperBase {
                ItT       _it;
                SentinelT _end;
                size_t    _index{0};
                // uint64_t debug_call_count = 0;
            public:
                DataIteratorWrapper(ItT it, SentinelT end) : _it(it), _end(end) {}
                bool next(span_t& out) noexcept override {
                    // std::cerr << "Iterator call " << ++debug_call_count << "\n";
                    if (_it == _end) {
                        return false;
                    } 
                    auto&& elem = *_it;
                    out = to_consumable<ValueT>(std::forward<decltype(elem)>(elem));
                    ++_it;
                    return true;
                }
        };

    public:
        // --- New: threads are NOT started in the ctor ---
        AggregateRunner(std::size_t threads, std::size_t max_concurrent_fetches)
        : _available_fetch_slots(static_cast<int>(max_concurrent_fetches))
        , _workers(threads)
        , _thread_count(threads) {}

        ~AggregateRunner() {
            teardown();
        }

    private:
        void spawn_threads() {
            for (std::size_t tid = 0; tid < _thread_count; ++tid) {
                _threads.emplace_back([this, tid]() {
                    auto& consumer = _workers[tid].get();
                    thread_local MCSLock::QNode node;

                    // initial wait until run() publishes data
                    _data_avail.wait(false, std::memory_order_acquire);
                    while (true) {
                        // global stop?
                        if (_stop.load(std::memory_order_acquire)) {
                            return;
                        }

                        // Park thread until we can fetch, no lock held
                        auto acquire_result = _available_fetch_slots.get().acquire();
                        if (acquire_result == ActiveFetchLimiter::AcquireResult::Closed) {
                            return;
                        }

                        bool got_data = false;
                        span_t data_span;
                        {
                            MCSLockGuard guard(_fetch_lock.get(), node);

                            // _current_span is set once per run, then immutable
                            got_data = _current_span && _current_span->next(data_span);
                        }

                        if (!got_data) {
                            // Tell peers no more work; ensure any waiter can finish
                            _available_fetch_slots.get().close();
                            // _available_fetch_slots.get().release_one();
                            return;
                        }

                        consumer.consume(std::move(data_span));
                        _available_fetch_slots.get().release_one();
                    }
                });
            }
        }
    public: //control
        void start() {
            if (!_threads.empty()) {
                return; // already started (or not fully cleaned)
            }
            _stop.store(false, std::memory_order_release);
            _data_avail.clear(std::memory_order_release);   // workers will block on initial wait
            _available_fetch_slots.get().reopen();          // (re)open limiter for a run

            _threads.reserve(_thread_count);
            spawn_threads();
        }

        void teardown() noexcept {
            // signal global shutdown
            _stop.store(true, std::memory_order_release);

            // prevent further acquires and wake any waiters on the limiter
            _available_fetch_slots.get().close();

            // ensure workers blocked on _data_avail wake up and see _stop
            _data_avail.test_and_set(std::memory_order_release);
            _data_avail.notify_all();

            // stop/join threads
            for (auto& t : _threads) {
                if (t.joinable()) t.join();
            }
            _threads.clear();

            // clear remaining shared state
            _current_span.reset();
            _data_avail.clear(std::memory_order_release);
            // Reset workers for this run
            for (auto& w : _workers) w.get().reset();
        }
        

    public: //API
        template <std::ranges::input_range R>
        ConsumerT run(R&& range) {

            // publish iterator to workers, then wake them
            using It = std::ranges::iterator_t<R>;
            using Sent = std::ranges::sentinel_t<R>;
            _current_span = std::make_shared<DataIteratorWrapper<It, Sent>>(
                std::ranges::begin(range), std::ranges::end(range));

            _data_avail.test_and_set(std::memory_order_release);
            _data_avail.notify_all();

            // workers return when data is exhausted (or stop signaled); we join them here
            for (auto& t : _threads) {
                if (t.joinable()) t.join();
            }

            // Merge worker results
            ConsumerT total;
            for (auto& w : _workers) total.merge(w.get());

            return total;
        }

        
    private:
        PaddedField<ActiveFetchLimiter> _available_fetch_slots;
        std::vector<std::jthread> _threads;
        std::vector<PaddedField<ConsumerT>> _workers;
        PaddedField<MCSLock> _fetch_lock;
        std::atomic_flag   _data_avail = ATOMIC_FLAG_INIT;
        std::shared_ptr<DataIteratorWrapperBase> _current_span = nullptr;
        std::size_t _thread_count = 0;
        std::atomic<bool> _stop{false};
};