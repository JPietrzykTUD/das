#pragma once

#include <ranges>
#include <immintrin.h>
#include <limits>
#include <cstdint>

struct PageDeltaCount {
    auto operator()(std::ranges::range auto base, std::ranges::range auto delta) const {
        uint32_t delta_count = 0;
        // get minimum size of both ranges to avoid out-of-bounds access
        auto min_size = std::min(std::ranges::size(base), std::ranges::size(delta));
        auto base_subspan = std::span{base}.subspan(0, min_size);
        auto delta_subspan = std::span{delta}.subspan(0, min_size);

        for (auto const [l,r]:  std::views::zip(base_subspan, delta_subspan)) {
            if (l != r) { ++delta_count; }
        }
        return delta_count;
    }
};


struct CostEstimateFun {
    auto operator()(uint32_t delta_count, size_t distance) const {
        return static_cast<double>(delta_count);
    }
};