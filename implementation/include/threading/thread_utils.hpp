#pragma once

#include <atomic>      // std::atomic
#include <cstddef>     // std::size_t
#include <new>         // std::hardware_destructive_interference_size
#include <utility>     // std::forward
#include <type_traits> // std::is_trivially_destructible
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386) || defined(_M_IX86)
  #include <immintrin.h> // _mm_pause on x86
#else
  #include <thread>      // std::this_thread::yield fallback
#endif

#ifdef __cpp_lib_hardware_interference_size
    using std::hardware_destructive_interference_size;
#else
    constexpr std::size_t hardware_destructive_interference_size = 64;
#endif

inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386) || defined(_M_IX86)
    _mm_pause();                 // friendly pause hint on x86 to reduce power/bus pressure
#else
    std::this_thread::yield();   // portable, less ideal than pause but avoids burning the core
#endif
}

/**
 * @brief Cache-line padded field to avoid false sharing around a single value.
 *
 * @tparam Cls Stored type.
 *
 * This wrapper ensures the contained value occupies its own cache line (or at
 * least is padded so that unrelated fields are unlikely to share the same line),
 * which reduces contention due to false sharing in multi-threaded access patterns.
 *
 * @note The layout uses both alignas(...) *and* an explicit trailing pad array.
 *       This defends against adjacent-object co-location within the same line.
 */
template <class Cls>
struct alignas(hardware_destructive_interference_size) PaddedField {
    /// Construct the underlying value in-place with forwarded arguments.
    template <class... Args>
    explicit PaddedField(Args&&... args)
        : _value(std::forward<Args>(args)...)
    {}

    Cls _value; // the actual stored value

    // Compute how many bytes we "used" within this line and how much to pad.
    static constexpr std::size_t used =
        sizeof(Cls) % hardware_destructive_interference_size; // remainder within a line
    static constexpr std::size_t pad  =
        (hardware_destructive_interference_size - used) % hardware_destructive_interference_size; // extra pad

    char __pad[pad]{}; // padding to avoid neighbors sharing this line

    constexpr Cls&       get()       noexcept { return _value; }
    constexpr Cls const& get() const noexcept { return _value; }
    constexpr Cls*       operator->()       noexcept { return &_value; }
    constexpr Cls const* operator->() const noexcept { return &_value; }
    constexpr Cls&       operator*()        noexcept { return _value; }
    constexpr Cls const& operator*()  const noexcept { return _value; }
};

/**
 * @brief A fair, scalable MCS (Mellor-Crummey & Scott) spin lock.
 *
 * MCS is a queueing lock: each thread enqueues a per-thread QNode at the tail
 * and spins on a private flag. This provides fairness and avoids the "thundering
 * herd" on the lock variable under contention.
 *
 * ## Usage
 * ```cpp
 * thread_local MCSLock::QNode my_node;   // Each thread MUST use its own node!
 * MCSLock lock;
 *
 * lock.lock(my_node);
 * // critical section
 * lock.unlock(my_node);
 * ```
 *
 * @warning Each thread must supply its own `QNode` and must not reuse it while
 *          it might still be visible to other threads (e.g., until after unlock
 *          completes). A single `QNode` must not be concurrently used by multiple
 *          lock acquisitions in the same thread (no nested use with same node).
 */
class MCSLock {
public:
    /**
     * @brief Per-thread queue node.
     *
     * Each waiter links its node to the predecessor and spins only on `locked`.
     * The node is aligned to a cache line to reduce false sharing between
     * adjacent nodes in an array or TLS storage.
     */
    struct alignas(hardware_destructive_interference_size) QNode {
        std::atomic<QNode*> next{nullptr}; // next pointer set by predecessor
        std::atomic<bool>   locked{false}; // true while waiting; cleared by predecessor to hand off
    };

private:
    // Padded tail pointer to avoid false sharing with unrelated state.
    PaddedField<std::atomic<QNode*>> tail{nullptr}; // shared atomic tail of the queue

    /**
     * @brief Single-attempt non-blocking try to acquire the lock.
     *
     * - Prepares @p node for enqueuing.
     * - Succeeds only if the lock is currently free (tail == nullptr).
     *
     * @param node The caller's per-thread QNode (must be unique per thread).
     * @return true if the lock was acquired; false otherwise.
     *
     * @note Memory ordering:
     *  - CAS uses acq_rel on success to publish this node and to synchronize with prior unlockers.
     *  - Relaxed initialization of node fields is safe because we "own" @p node locally before publishing.
     */
    bool try_lock_once(QNode& node) noexcept {
        node.next.store(nullptr, std::memory_order_relaxed); // start with no successor
        node.locked.store(true,   std::memory_order_relaxed); // assume we'll have to wait

        QNode* expected = nullptr; // we only win if tail is currently null (uncontended)
        return tail.get().compare_exchange_strong(
            expected, &node,
            std::memory_order_acq_rel,   // acquire on success to see prior releases; release to publish our node
            std::memory_order_relaxed     // on failure, no synchronization needed (we didn't acquire)
        );
    }

public:
    /**
     * @brief Acquire the lock (blocking).
     *
     * Enqueue @p node at the tail and either take the lock immediately (if the
     * queue was empty) or link behind the predecessor and spin until handed off.
     *
     * @param node The caller's per-thread QNode (must be unique per thread).
     *
     * @note Memory ordering:
     *  - `exchange` with acq_rel publishes @p node and synchronizes with prior unlocks.
     *  - Store to predecessor->next with release ensures our node is visible before we wait.
     *  - Spin loads on `node.locked` with acquire pair with predecessor's release store.
     */
    void lock(QNode& node) noexcept {
        node.next.store(nullptr, std::memory_order_relaxed); // no successor yet
        node.locked.store(true,   std::memory_order_relaxed); // assume waiting until proven otherwise

        QNode* prev = tail.get().exchange(&node, std::memory_order_acq_rel); // enqueue; get previous tail

        if (!prev) {
            // No predecessor => we own the lock now.
            node.locked.store(false, std::memory_order_relaxed); // mark as not waiting
            return; // critical section entry
        }

        // Link ourselves as predecessor's successor.
        prev->next.store(&node, std::memory_order_release); // publish our node to prev (happens-before our spin)

        // Spin on our private flag until predecessor hands over the lock.
        while (node.locked.load(std::memory_order_acquire)) // acquire pairs with predecessor's release in unlock()
            cpu_relax();
    }

    /**
     * @brief Try to acquire the lock without blocking, optionally with a small retry loop.
     *
     * @tparam Repeat Number of pause-yield retries (default: 1). If > 1, we do
     *         a short "polite" backoff between attempts.
     * @param node The caller's per-thread QNode (must be unique per thread).
     * @return true if lock acquired; false otherwise.
     *
     * @note Only succeeds if the lock is free at the moment of attempt.
     */
    template <int Repeat = 1>
    [[nodiscard]] bool try_lock(QNode& node) noexcept {
        static_assert(Repeat >= 1, "Repeat must be >= 1");
        for (int i = 0; i < Repeat; ++i) {
            if (try_lock_once(node)) // single non-blocking attempt
                return true;
            cpu_relax();             // brief backoff to reduce contention
        }
        return false;                // unsuccessful after retries
    }

    /**
     * @brief Release the lock held with @p node.
     *
     * If a successor is already known, hand off by clearing its `locked` flag.
     * Otherwise, try to reset the tail to null (meaning queue empty). If that
     * fails, wait until a successor appears (who was racing to link in), then hand off.
     *
     * @param node The QNode used to acquire the lock.
     *
     * @note Memory ordering:
     *  - Load of `node.next` with acquire ensures we see a successor if one
     *    stored itself with release.
     *  - CAS tail to nullptr with acq_rel to both check ownership and publish empty queue.
     *  - Store `succ->locked = false` with release to hand off the lock; successor
     *    spins with acquire load and thus observes the hand-off.
     */
    void unlock(QNode& node) noexcept {
        QNode* succ = node.next.load(std::memory_order_acquire); // observe linked successor, if any

        if (!succ) {
            // No known successor: try to swing tail back to null.
            QNode* expected = &node; // we still appear as tail
            if (tail.get().compare_exchange_strong(
                    expected, nullptr,
                    std::memory_order_acq_rel, // publish empty queue; sync with future lockers
                    std::memory_order_relaxed)) {
                // Successfully reset queue to empty; no one to hand off to.
                return;
            }

            // A successor is enqueuing concurrently: wait until it sets node.next.
            do {
                cpu_relax(); // polite spin while successor links in
                succ = node.next.load(std::memory_order_acquire); // re-check for successor
            } while (!succ);
        }

        // Hand off to known successor by clearing its waiting flag.
        succ->locked.store(false, std::memory_order_release); // grants the lock to successor

        // Clear our next pointer defensively (helps debugging/tools; not required for correctness).
        node.next.store(nullptr, std::memory_order_relaxed);
    }
};

struct MCSLockGuard {
    MCSLock& _lock;
    MCSLock::QNode& _node;
    explicit MCSLockGuard(MCSLock& l, MCSLock::QNode& n) 
    : _lock(l), _node(n) { _lock.lock(_node); }
    ~MCSLockGuard() { _lock.unlock(_node); }
    MCSLockGuard(MCSLockGuard const&) = delete;
    MCSLockGuard& operator=(MCSLockGuard const&) = delete;
    MCSLockGuard(MCSLockGuard&&) = delete;
    MCSLockGuard& operator=(MCSLockGuard&&) = delete;
};


