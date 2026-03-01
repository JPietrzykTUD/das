 /**
 * @file column.hpp
 * @brief Column representation for in-memory data storage.
 * 
 * @copyright 
 * MIT License
 * 
 * For the full copyright and license information, please view the LICENSE file that was distributed with this project.
 * 
 * @author Johannes Pietrzyk
 */
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <ranges>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>
#include <new>
#include <bitset>
#include <cstring>

#include "memory/allocate.hpp"

class MemoryChunk {
    public:
        using storage_ptr = ChunkAllocation<std::byte>;

        struct raw_parts {
            storage_ptr data;
            std::uint32_t size;
        };

        [[nodiscard]] raw_parts release_raw() && noexcept {
            return { std::move(_data), std::exchange(_size, 0u) };
        }

        // replace current backing buffer with a new one, keeping the rest of the chunk intact.
        // used for defragmenting allocations.
        void swap_raw(storage_ptr&& data, std::uint32_t size) noexcept {
            _size = size;
            _data = std::move(data);
        }

        /**
         * @brief Construct a MemoryChunk with an internal byte buffer of the requested size.
         *
         * @param size_in_bytes Number of bytes to allocate for this chunk.
         *
         * @pre size_in_bytes <= SizeInBytes
         * @throws std::runtime_error If size_in_bytes exceeds the predefined SizeInBytes limit.
         *
         * @note Allocates contiguous storage for the chunk and records its size.
         */
        explicit MemoryChunk(uint32_t size_in_bytes, std::align_val_t alignment = std::align_val_t{64})
        : _data{size_in_bytes, alignment}, _size(size_in_bytes) {
        }
        
        explicit MemoryChunk(uint32_t size_in_bytes, Arena& arena, std::align_val_t alignment = std::align_val_t{64})
        : _data{size_in_bytes, arena, alignment}, _size(size_in_bytes) {
        }

        MemoryChunk(MemoryChunk const&)            = delete;
        MemoryChunk& operator=(MemoryChunk const&) = delete;
        MemoryChunk(MemoryChunk&&)                 noexcept = default;
        MemoryChunk& operator=(MemoryChunk&&)      noexcept = default;
        virtual ~MemoryChunk()                      = default;

        /**
         * @brief Resize the underlying storage to the specified size in bytes.
         *
         * Updates the current size to new_size if it does not exceed the predefined capacity (SizeInBytes).
         * If the requested size is larger than the capacity, an exception is thrown and the size remains unchanged.
         *
         * @param new_size The desired size in bytes.
         * @pre new_size <= SizeInBytes.
         * @throws std::runtime_error If new_size exceeds the predefined capacity (SizeInBytes).
         * @par Exception Safety
         * Strong guarantee: on failure, no state changes are made.
         * @par Complexity
         * Constant time, O(1).
         */
        void resize(std::size_t new_size) {
            if (new_size > _size) {
                throw std::runtime_error("New size exceeds predefined size");
            }
            _size = new_size;
        }

        std::byte*       data()                noexcept { return _data.get(); }
        std::byte const* data() const          noexcept { return _data.get(); }
        std::size_t      size_bytes() const    noexcept { return _size; }
        std::size_t      physical_size() const noexcept { return _size + sizeof(storage_ptr) + sizeof(uint32_t); }

        auto operator==(MemoryChunk const& other) const noexcept -> bool {
            if (_size != other._size) {
                std::cerr << "Size mismatch: " << _size << " vs " << other._size << std::endl;
                return false;
            }
            for (std::size_t i = 0; i < _size; ++i) {
                if (_data.get()[i] != other._data.get()[i]) {
                    std::cerr << "Mismatch at byte " << i << ": " << std::bitset<8>(static_cast<uint8_t>(_data.get()[i])) << ":" << std::bitset<8>(static_cast<uint8_t>(other._data.get()[i])) << std::endl;
                    return false;
                }
            }
            return true;
        }
        
        template <typename T>
        std::size_t      element_count() const noexcept { return _size / sizeof(T); }

        /**
         * @brief Returns a non-owning view of the underlying storage as a contiguous span of elements of type T.
         *
         * Interprets the internal byte buffer as a sequence of T without copying and exposes it as std::span<T>.
         *
         * @tparam T Element type to view the storage as. Must be trivially copyable.
         * @return std::span<T> over the underlying storage, with length equal to the total byte size divided by sizeof(T).
         *
         * @pre T is trivially copyable.
         * @pre The underlying buffer is suitably aligned for T; otherwise, behavior is undefined.
         *
         * @throws std::runtime_error If the total byte size of the buffer is not a multiple of sizeof(T).
         *
         * @warning The returned span is invalidated if the underlying storage is released, resized, or reallocated.
         * @remark Modifications made through the span write directly into the underlying storage.
         * @note This operation does not perform any copying and executes in constant time.
         */
        template <typename T>
        auto as_span(this auto&& self) {
            // static_assert(!std::is_const_v<T> && !std::is_volatile_v<T>,
            //             "Provide T without cv-qualifiers; const comes from self.");
            static_assert(std::is_trivially_copyable_v<T>,
                        "T must be trivially copyable");

            if ((self.size_bytes() % (sizeof(T))) != 0) {
                // std::cout << "Chunk::as_span. Size_bytes: " << self.size_bytes() << ". T is of type: " << tuddbs::type_name<T>() << ". sizeof(T): " << sizeof(T) << std::endl;
                throw std::runtime_error("Chunk size is not a multiple of sizeof(T)");
            }
            using Self = std::remove_reference_t<decltype(self)>;
            using Elem = std::conditional_t<std::is_const_v<Self>, const T, T>;

            return std::span<Elem>(reinterpret_cast<Elem*>(self.data()), self.size_bytes() / sizeof(T));
        }

    protected:
        MemoryChunk() = default; // Default constructor for derived classes
        storage_ptr _data;
        uint32_t    _size;
};

class Chunk : public MemoryChunk{
    public:
        using MemoryChunk::MemoryChunk; // inherit constructors
        using MemoryChunk::release_raw;  // keep move-release API
        using MemoryChunk::as_span;
        using MemoryChunk::data;
        using MemoryChunk::element_count;
        using MemoryChunk::physical_size;
        using MemoryChunk::resize;
        using MemoryChunk::size_bytes;
        using MemoryChunk::operator==;
};

template <uint32_t ChunkSizeInBytes = 4096, class ChunkT = Chunk>
class Column {
public:
    using chunk_t = ChunkT;
    constexpr static uint32_t ChunkSize = ChunkSizeInBytes;

    /**
     * @brief Construct a Column prepared to hold at least the specified number of bytes.
     *
     * Computes how many fixed-size chunks (ChunkSizeInBytes) are required to cover
     * data_size_in_bytes, reserves capacity for that many chunks, and default-constructs
     * each chunk.
     *
     * @param data_size_in_bytes Minimum number of bytes the Column should be able to store.
     *
     * @note If data_size_in_bytes is not a multiple of ChunkSizeInBytes, one additional
     *       chunk is created to cover the remainder. If data_size_in_bytes is 0, no chunks
     *       are created.
     * @note The constructor is explicit to prevent unintended implicit conversions.
     *
     * @throws std::bad_alloc If memory allocation for the chunk container or any chunk fails.
     *
     * @par Complexity
     * Linear in the number of chunks created.
     *
     * @par Postconditions
     * The internal chunk container holds ceil(data_size_in_bytes / ChunkSizeInBytes) chunks.
     */
    explicit Column(std::size_t data_size_in_bytes, std::align_val_t alignment = std::align_val_t{64})
    : _alignment(alignment) {
        const std::size_t n = data_size_in_bytes / ChunkSizeInBytes
                            + ((data_size_in_bytes % ChunkSizeInBytes) ? 1 : 0);
        _chunks.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            _chunks.emplace_back(ChunkSizeInBytes, alignment);
        }
        if (!_chunks.empty()) {
            // Fix up last chunk's logical size to the remainder if any:
            const std::size_t rem = data_size_in_bytes % ChunkSizeInBytes;
            if (rem != 0) _chunks.back().resize(rem);
        }
    }

    explicit Column(std::size_t data_size_in_bytes, Arena& arena, std::align_val_t alignment = std::align_val_t{64})
    : _alignment(alignment) {
        arena.resize(data_size_in_bytes + 4096);
        const std::size_t n = data_size_in_bytes / ChunkSizeInBytes
                            + ((data_size_in_bytes % ChunkSizeInBytes) ? 1 : 0);
        _chunks.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            _chunks.emplace_back(ChunkSizeInBytes, arena, alignment);
        }
        if (!_chunks.empty()) {
            // Fix up last chunk's logical size to the remainder if any:
            const std::size_t rem = data_size_in_bytes % ChunkSizeInBytes;
            if (rem != 0) _chunks.back().resize(rem);
        }
    }

    template <class OtherChunkT>
    explicit Column(Column<ChunkSizeInBytes, OtherChunkT>&& other)
        // requires (!std::is_same_v<OtherChunkT, ChunkT>)
    : _alignment(other.alignment())
    {
        _chunks.reserve(other.num_chunks());
        for (auto&& oc : other) {
            _chunks.emplace_back(std::move(oc)); // relies on ChunkT having a ctor(OtherChunkT&&)
        }
    }

    Column(Column const&)            = delete;
    Column& operator=(Column const&) = delete;
    Column(Column&&)                 noexcept = default;
    Column& operator=(Column&&)      noexcept = default;

    std::size_t num_chunks() const noexcept { return _chunks.size(); }
    static consteval std::size_t chunk_size_bytes() { return ChunkSizeInBytes; }

    std::size_t size_bytes() const noexcept {
        if (_chunks.empty()) return 0;
        const std::size_t full = (_chunks.size() > 1 ? (_chunks.size() - 1) * ChunkSizeInBytes : 0);
        return full + _chunks.back().size_bytes();
    }
    std::size_t physical_size_bytes() const noexcept {
        std::size_t total = 0;
        for (auto const & c : _chunks) {
            total += c.physical_size();
        }
        return total + sizeof(_chunks) + sizeof(_alignment);
    }
    auto alignment() const {
        return _alignment;
    }



    decltype(auto) begin(this auto && self)       noexcept { return self._chunks.data(); }
    decltype(auto) end(this auto && self)         noexcept { return self._chunks.data() + self._chunks.size(); }
    chunk_t const* cbegin()                 const noexcept { return _chunks.data(); }
    chunk_t const* cend()                   const noexcept { return _chunks.data() + _chunks.size(); }
    chunk_t const& back()                   const noexcept { return _chunks.back(); }
    chunk_t const& front()                  const noexcept { return _chunks.front(); }


    bool operator==(Column const& other) const noexcept {
        return _alignment == other._alignment && _chunks == other._chunks;
    }

    /**
     * Returns a lazy range of read-only spans over the underlying chunks, typed as T.
     *
     * For each chunk contained in this column, this function produces a std::span<const T>
     * that views the chunk's storage as a contiguous sequence of T. The returned range
     * preserves the order of chunks, performs no allocations, and materializes each span
     * on demand during iteration.
     *
     * @tparam T Element type to interpret each chunk as. T must be compatible with the
     *           chunk's storage layout (size, alignment, and const-qualification). Behavior
     *           is undefined if T is not suitable for the underlying data representation.
     *
     * @return A lazy range (transform view) whose elements are std::span<const T>, one per chunk.
     *
     * @pre Each chunk must be validly reinterpret-able as a span of T via chunk_t::as_span<T>().
     *
     * @note The returned range and its spans are non-owning. They remain valid only while the
     *       parent object and its chunks remain alive and are not structurally modified.
     *
     * @exception None. This function is noexcept.
     *
     * @par Complexity
     * - O(1) to create the range.
     * - O(1) per chunk to produce each span during iteration.
     *
     * @par Thread-safety
     * Read-only iteration is safe provided the underlying chunks are not concurrently modified.
     *
     * @code
     * // Example usage:
     * for (std::span<const T> s : obj.spans<T>()) {
     *     // consume s
     * }
     * @endcode
     */
    template <typename T>
    auto spans(size_t start_idx = 0, size_t end_idx = std::numeric_limits<size_t>::max()) const noexcept {
        if (end_idx > _chunks.size()) {
            end_idx = _chunks.size();
        }
        return std::span<const chunk_t>(_chunks.data() + start_idx, end_idx - start_idx)
         | std::views::transform([](const chunk_t& chunk) -> std::span<const T> {
               return chunk.template as_span<T>();
           });
    }

    auto chunks(this auto && self) noexcept {
        return std::span<const chunk_t>(self._chunks.data(), self._chunks.size());
    }

    template <typename T>
    auto chunk_as_span(this auto && self, std::size_t index) noexcept {
        return self._chunks[index].template as_span<T>();
    }

    /**
     * @brief Construct a Column by reading the entire contents of a file.
     *
     * Opens the file at the given path in binary mode, determines its size, and reads
     * the data into the Column's internal chunked storage up to ChunkSizeInBytes per chunk.
     *
     * @param path Filesystem path to the file to read.
     * @return Column containing the raw bytes of the file.
     *
     * @throws std::runtime_error If the file is empty, cannot be opened, or a non-EOF read error occurs.
     * @throws std::filesystem::filesystem_error If querying the file size fails (e.g., path does not exist).
     *
     * @pre path refers to a readable regular file.
     * @post The returned Column's total byte count equals std::filesystem::file_size(path).
     *
     * @note The file is read in binary mode; no character decoding or newline translation is performed.
     * @note Data is ingested in fixed-size chunks up to ChunkSizeInBytes for each chunk.
     * @par Complexity: Linear in the size of the file (O(N)).
     */
    static Column create_from_file(
        const std::filesystem::path& path,
        std::align_val_t alignment = std::align_val_t{64}
    ) {
        const auto fs = std::filesystem::file_size(path);
        if (fs == 0) throw std::runtime_error("File is empty");
        Column col(static_cast<std::size_t>(fs), alignment);

        std::ifstream f(path, std::ios::binary);
        if (!f) throw std::runtime_error("Failed to open file");

        std::size_t remaining = static_cast<std::size_t>(fs);
        for (auto& chunk : col._chunks) {
            const auto to_read = static_cast<std::streamsize>(std::min<std::size_t>(remaining, ChunkSizeInBytes));
            f.read(reinterpret_cast<char*>(chunk.data()), to_read);
            chunk.resize(static_cast<std::size_t>(to_read));
            if (!f && !f.eof()) throw std::runtime_error("Read failure");
            remaining -= static_cast<std::size_t>(to_read);
            if (remaining == 0) break;
        }
        return col;
    }

    // for debug / testing
    static Column deep_copy(
        Column const & other_column
    ) {
        Column col(other_column.size_bytes(), other_column.alignment());
        for (auto [src_chunk, dst_chunk] : std::views::zip(other_column, col)) {
            std::memcpy(dst_chunk.data(), src_chunk.data(), src_chunk.size_bytes());
        }
        return col;
    }
    
    static Column deep_copy_with_arena(
        Column const & other_column,
        Arena& arena
    ) {
        arena.resize(other_column.size_bytes());
        Column col(other_column.size_bytes(), arena, other_column.alignment());
        for (auto [src_chunk, dst_chunk] : std::views::zip(other_column, col)) {
            std::memcpy(dst_chunk.data(), src_chunk.data(), src_chunk.size_bytes());
        }
        return col;
    }

    void replace_chunk(std::size_t index, chunk_t&& new_chunk) {
        if (index < _chunks.size()) {
            _chunks[index] = std::move(new_chunk);
        }
    }

    auto chunk(this auto&& self, std::size_t index) -> decltype(auto) {
        if (index >= self._chunks.size()) throw std::out_of_range("Chunk index out of range");
        return (self._chunks[index]); // parentheses: ensures reference is returned
    }

    auto operator[]( size_t idx ) {
        const size_t cidx = idx / 512;
        const size_t cpos = idx & 511;
        auto& ch = chunk(cidx);
        return ch.template as_span<uint64_t>()[cpos];
    }

    auto operator[]( size_t idx ) const {
        const size_t cidx = idx / 512;
        const size_t cpos = idx & 511;
        auto& ch = chunk(cidx);
        return ch.template as_span<uint64_t>()[cpos];
    }


    std::vector<chunk_t> _chunks;
private:
    std::align_val_t _alignment;
};
