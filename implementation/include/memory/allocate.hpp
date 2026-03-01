#pragma once
#include <cstdint>
#include <cstddef>
#include <memory>
#include <utility>

struct AlignedDelete {
    std::align_val_t align{ std::align_val_t{alignof(std::max_align_t)} };
    template <typename T>
    void operator()(T* p) const noexcept {
        if (p) ::operator delete[](p, align);
    }
};

size_t round_up_to(size_t number, std::align_val_t alignment = std::align_val_t{64}){
    const auto overflow = number % static_cast<size_t>(alignment);
    return number + ((overflow == 0) ? 0 : static_cast<size_t>(alignment) - overflow);
}

class Arena {
    std::vector<std::byte> data;
    size_t offset{0};
    public:
    Arena(size_t size_in_bytes) {
        data.resize(size_in_bytes, std::byte{0});
    }
    Arena(){}
    std::span<std::byte> take(size_t size_in_bytes, std::align_val_t alignment = std::align_val_t{64}){
        const auto start_offset = round_up_to(offset, alignment);
        offset = start_offset + size_in_bytes;
        if(offset > data.size()) [[unlikely]] {
            throw std::runtime_error("Arena was underprovisioned");
        }
        return std::span<std::byte>(data).subspan(start_offset, size_in_bytes);
    }
    void resize(size_t size_in_bytes) {
        data.resize(size_in_bytes, std::byte{0});
    }
};

// either backed by a smart pointer or an arena allocator
template <typename T>
class ChunkAllocation {

    public:
    std::variant<std::unique_ptr<T[], AlignedDelete>, T*> data;

    T* get() {
        // branch predicition will be perfect since a column will only consist of one type
        if(std::holds_alternative<std::unique_ptr<T[], AlignedDelete>>(data)) return std::get<std::unique_ptr<T[], AlignedDelete>>(data).get();
        else return std::get<T*>(data);
    }
    const T* get() const {
        if(std::holds_alternative<std::unique_ptr<T[], AlignedDelete>>(data)) return std::get<std::unique_ptr<T[], AlignedDelete>>(data).get();
        else return std::get<T*>(data);
    }

    ChunkAllocation(size_t size_in_bytes, std::align_val_t alignment = std::align_val_t{64})
    {
        std::unique_ptr<T[], AlignedDelete> _ptr{(size_in_bytes == 0) ? nullptr : new (alignment) std::byte[size_in_bytes], AlignedDelete{alignment}};
        data = std::move(_ptr);
    }

    ChunkAllocation(size_t size_in_bytes, Arena& arena, std::align_val_t alignment = std::align_val_t{64}){
        data = arena.take(size_in_bytes, alignment).data();
    }

    ChunkAllocation(){
        data = std::unique_ptr<T[], AlignedDelete>{nullptr};
    }

    ChunkAllocation(ChunkAllocation const&)            = delete;
    ChunkAllocation& operator=(ChunkAllocation const&) = delete;
    ChunkAllocation(ChunkAllocation&&)                 noexcept = default;
    ChunkAllocation& operator=(ChunkAllocation&&)      noexcept = default;

};


// template <typename T>
// struct AlignedTypeDelete {
//     std::align_val_t align{ std::align_val_t{alignof(T)} };
//     void operator()(T* p) const noexcept {
//         if (p) ::operator delete(p, align);
//     }
// };