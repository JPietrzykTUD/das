#pragma once

#include "transform/dedup/delta/delta_types.hpp"

template <uint32_t ChunkSizeInBytes = 4096>
struct DeltaEncodedColumnTraits {
    template <typename T>
    using delta_t = Delta<T, smallest_uint_t<ChunkSizeInBytes/sizeof(T)>>;
};

struct DeltaEncodedChunkTraits {
    using ParentIdType = uint32_t;
    static constexpr ParentIdType NposVal = std::numeric_limits<ParentIdType>::max();
};