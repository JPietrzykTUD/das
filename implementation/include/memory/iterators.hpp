/**
 * @file windowed_chunks.hpp
 * @brief Range adaptor for creating a windowed view over a range of chunks (random-access + sized range).
 * @details
 * For each center index i in [0, N):
 *   - `center_index` is the 0-based index i,
 *   - `center_element` is chunks[i] (copied as the view's value type),
 *   - `neighbors_of_center` is a lazy range that yields pairs
 *       (neighbor_index, neighbor_element),
 *     where neighbor_index walks the *left* window [i-left .. i) and then the
 *     *right* window (i .. i+right], with optional "edge compensation" that
 *     shifts missing neighbors from one side to the other.
 * The neighbors range does not materialize anything; it computes indices and
 * fetches elements on demand.
 */
#include <ranges>
#include <cstddef>
#include <algorithm>
#include <type_traits>
#include <utility>

// ---------------------------------------------------------------------------
// Tag type that means "take all available neighbors on that side".
// Example: pass `unbounded` as the left extent to include all left neighbors.
// ---------------------------------------------------------------------------
struct unbounded_t { };                            // Empty marker type used in templates.
inline constexpr unbounded_t unbounded{};          // Single global instance for ergonomic calls.

/**
 * @brief Adaptor for creating a windowed view over a range of chunks.
 * @details 
 * This adaptor produces a lazy view over triples (center_index, center_element, neighbors_of_center)
 * for each center index i in [0, N). The neighbors range does not materialize anything; it computes
 * indices and fetches elements on demand.
 * Call like:
 *   auto view = windowed_chunks(chunks, left_extent, right_extent, do_compensate);
 * - `chunks`        : any random-access + sized range (kept by value inside the adaptor)
 * - `left_extent`   : std::size_t count OR `unbounded`
 * - `right_extent`  : std::size_t count OR `unbounded`
 * - `do_compensate` : if true and *both* sides are bounded, shift deficits to the other side
 *
 * The returned view is a `zip_view` over:
 *   - indices [0..N)
 *   - the centers (a by-value copy of `chunks`)
 *   - a transform of indices -> neighbor range for that index
 *
 * @remark This adaptor is designed for use with ranges of chunks, where each chunk is a fixed-size block of memory.
 */
class windowed_chunks_t {
private:
    /**
     * @brief A view over the neighbors of a center element.
     * @details 
     * A tiny view that flattens two half-open index intervals
     * [left_begin, left_end)  followed by  [right_begin, right_end)
     * into a single lazy sequence of (neighbor_index, neighbor_element) pairs.
     *
     * @remark NOTHING is materialized: we carry four indices and a copy of the base
     * chunks view, and fetch elements by (begin + offset) as we iterate.
     * The element is returned as the range *value* type (copied), which is
     * fine for typical "span" or small proxy-like types.
     */
    template <class BaseView>
    struct NeighborWindowView {
        BaseView    _centers_view{};                   // A copy of the base range of centers (cheap view object).
        std::size_t _left_begin_index{};               // Inclusive begin of left segment:   [_left_begin_index, _left_end_index)
        std::size_t _left_end_index{};                 // Exclusive end   of left segment.
        std::size_t _right_begin_index{};              // Inclusive begin of right segment:  [_right_begin_index, _right_end_index)
        std::size_t _right_end_index{};                // Exclusive end   of right segment.

        /**
         * @brief Iterator for the NeighborWindowView.
         * @details 
         * Minimal input iterator that walks the two segments back-to-back.
         * It tracks which half we're in, and the current neighbor index.
         */
        struct Iterator {
            const NeighborWindowView* _owner{};        // Pointer to the owning view for bounds and access.
            std::size_t               _current_index{};// Index we are about to dereference.
            bool                      _in_left_half{true}; // true -> iterating left segment; false -> right.

            // Value type: pair of (index, element_value_type).
            using value_type = std::pair<
                std::size_t,
                std::ranges::range_value_t<BaseView>  // Copy of the element (view value type).
            >;

            // Dereference: fetch element at _current_index and package it with the index.
            value_type operator*() const {
                // Compute pointer to the element at _current_index using random access.
                auto&& element_ref =
                    *(std::ranges::begin(_owner->_centers_view)
                        + static_cast<std::ptrdiff_t>(_current_index));
                // Return a *copy* as value_type; pairs well with typical view semantics.
                return { _current_index, element_ref };
            }

            // Pre-increment: advance within the current half; when left is exhausted, jump to right.
            Iterator& operator++() {
                if (_in_left_half) {                                   // Currently in the left segment?
                    if (_current_index == _owner->_left_begin_index) {
                        _in_left_half = false;
                        _current_index = _owner->_right_begin_index;  // Jump to start of right segment.
                    } else {
                        --_current_index;                             // Move left within left segment.
                    }
                } else {                                               // Currently in the right segment
                    ++_current_index;                                  //   -> advance within right
                }
                return *this;                                         // Return reference for chaining.
            }

            // Equality with default sentinel: we end only after the right half is finished.
            friend bool operator==(const Iterator& it, std::default_sentinel_t) {
                // While iterating the left half we can't be at end yet.
                // Once in the right half, end when we reach right_end_index.
                return !it._in_left_half && it._current_index == it._owner->_right_end_index;
            }
        };

        // Begin: choose the first half that is non-empty to decide start state.
        Iterator begin() const {
            // If left segment has elements, start there; otherwise start on right.
            return (_left_begin_index != _left_end_index)
                 ? Iterator{ this, _left_end_index - 1, /*_in_left_half=*/true  }
                 : Iterator{ this, _right_begin_index,/*_in_left_half=*/false };
        }

        // End: default sentinel (pairs with Iterator's operator== above).
        std::default_sentinel_t end() const { return {}; }
    };

    /**
     * @brief Functor to generate neighbor views for a given center index.
     * @details
     * Maps a center index to its neighboring elements within the specified extents.
     */
    template <class BaseView, class LeftExtent, class RightExtent>
    struct NeighborFactory {
        BaseView    _centers_view{};               // Copy of the base centers view (non-owning wrt underlying storage).
        std::size_t _total_centers{};              // N (number of centers).
        LeftExtent  _left_extent{};                // Desired left extent or `unbounded`.
        RightExtent _right_extent{};               // Desired right extent or `unbounded`.
        bool        _do_edge_compensation{true};   // Whether to move deficits across the center (if both sides bounded).

        // Build the neighbor range for a given center index.
        auto operator()(std::size_t center_index) const {
            // How many neighbors are *available* on each side at this index?
            const std::size_t max_available_left  = center_index;                         // i items on the left
            const std::size_t max_available_right = (_total_centers ? (_total_centers - 1 - center_index) : 0); // N-1-i on right

            // Decide how many to *take* on the left (bounded vs unbounded).
            std::size_t left_take_count;
            if constexpr (std::same_as<std::remove_cvref_t<LeftExtent>, unbounded_t>) {
                left_take_count = max_available_left;                                     // Take all left neighbors.
            } else {
                left_take_count = std::min<std::size_t>(_left_extent, max_available_left); // Clamp to availability.
            }

            // Decide how many to *take* on the right (bounded vs unbounded).
            std::size_t right_take_count;
            if constexpr (std::same_as<std::remove_cvref_t<RightExtent>, unbounded_t>) {
                right_take_count = max_available_right;                                   // Take all right neighbors.
            } else {
                right_take_count = std::min<std::size_t>(_right_extent, max_available_right); // Clamp to availability.
            }

            // Optionally compensate at edges *only* when both sides are bounded.
            if (_do_edge_compensation) {
                if constexpr (!std::same_as<std::remove_cvref_t<LeftExtent>,  unbounded_t> &&
                                !std::same_as<std::remove_cvref_t<RightExtent>, unbounded_t>) {
                    if (left_take_count < _left_extent) {                                  // Missing on the left?
                        const auto deficit = _left_extent - left_take_count;               //   -> how many missing
                        right_take_count = std::min(max_available_right, right_take_count + deficit); // move to right
                    }
                    if (right_take_count < _right_extent) {                                // Missing on the right?
                        const auto deficit = _right_extent - right_take_count;             //   -> how many missing
                        left_take_count  = std::min(max_available_left,  left_take_count  + deficit); // move to left
                    }
                }
            }

            // Compute the two half-open index intervals (left then right).
            const std::size_t left_begin  = center_index - left_take_count;               // Inclusive begin  of left
            const std::size_t left_end    = center_index;                                 // Exclusive end    of left
            const std::size_t right_begin = center_index + 1;                             // Inclusive begin  of right
            const std::size_t right_end   = center_index + 1 + right_take_count;          // Exclusive end    of right

            // Return the small neighbor view that iterates left half then right half,
            // yielding (neighbor_index, neighbor_element) pairs lazily.
            return NeighborWindowView<BaseView>{
                _centers_view,                                                             // Base centers view (by value)
                left_begin, left_end,                                                     // Left interval
                right_begin, right_end                                                    // Right interval
            };
        }
    };
public:
    /**
     * @brief Callable adaptor for creating neighbor windows around center points.
     * @details
     * This adaptor takes a view of center points and creates neighbor windows
     * around each center, allowing for flexible left and right extents.
     * @param centers_view_input A random-access + sized range of center points.
     * @param left_extent The desired left extent for the neighbor windows.
     * @param right_extent The desired right extent for the neighbor windows.
     * @param do_edge_compensation Whether to apply edge compensation when creating windows.
     * @return A zip_view over indices, center elements, and their neighbors (view of <index + neighbor>).
     */
    template <std::ranges::random_access_range RView, class LeftExtent, class RightExtent>
        requires std::ranges::sized_range<RView>
    auto operator()(RView&& centers_view_input,
                    LeftExtent left_extent,
                    RightExtent right_extent,
                    bool do_edge_compensation = true) const
    {
        using BaseView = std::remove_cvref_t<RView>;                  // Strip cv/ref to store the view by value.
        BaseView centers_view_copy = std::forward<RView>(centers_view_input); // Own the incoming view (cheap copy).
        const std::size_t total_centers =
            static_cast<std::size_t>(std::ranges::size(centers_view_copy));   // Compute N once; reused below.

        // neighbors_by_index : transform each i in [0..N) to its NeighborWindowView.
        // The functor is default-constructible and stored by value by transform_view.
        auto neighbors_by_index =
            std::views::iota(std::size_t{0}, total_centers)                // Indices 0..N
          | std::views::transform(NeighborFactory<BaseView, LeftExtent, RightExtent>{
                centers_view_copy,                                         // Own the centers view inside the functor
                total_centers,                                             // N
                left_extent,                                               // L (possibly `unbounded`)
                right_extent,                                              // R (possibly `unbounded`)
                do_edge_compensation                                       // Edge compensation policy
            });

        // Final result: a zip of (index, center_element, neighbors_range_for_index).
        // - The second component ("centers") is the by-value copy `centers_view_copy`.
        // - The third component lazily constructs per-index neighbor ranges on demand.
        return std::ranges::zip_view(
            std::views::iota(std::size_t{0}, total_centers),               // 1) center indices i
            centers_view_copy,                                             // 2) center elements chunks[i]
            neighbors_by_index                                             // 3) per-i neighbors range (k, element)
        );
    }
};

// Single global instance so callers can write: windowed_chunks(chunks, L, R, comp)
inline constexpr windowed_chunks_t windowed_chunks{};
