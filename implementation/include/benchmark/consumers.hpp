#pragma once

#include <span>
#include <cmath>
#include <unordered_map>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <concepts>

#include "transform/dedup/delta/reduplication_buffer.hpp"
#include "transform/dedup/delta/reduplication_slotmeta.hpp"
// #include "transform/dedup/delta/utils3.hpp" // provides DevourableSpan<T>


template <class ValueT>
class SinkCompare {
    public:
        using ref_t   = std::span<ValueT>;
        using ret_t = uint64_t;

        SinkCompare() noexcept = delete;
        explicit SinkCompare(ref_t reference) noexcept : _reference(reference) {}

        void consume_span(DevourableSpan<const ValueT, reduplication::SlotMetaData> s) noexcept {
            LOG_INFO_FMT("CONSUMER CONSUMING CHUNK NR {} (offset={}, {}, size={})", s.chunk_id(), _current_offset, _current_offset/512, s.get_span().size());
            auto data = s.get_span();
            auto const size = std::min(data.size(), _reference.size() - _current_offset);
            auto reference_sink_subspan = _reference.subspan(_current_offset, size);
            for (auto i = 0; i < size; ++i) {
                if (reference_sink_subspan[i] != data[i]) {
                    LOG_ERROR_FMT("SinkCompare mismatch at index {}: expected {}, got {}", _current_offset + i, reference_sink_subspan[i], data[i]);
                    // exit(105);
                    _failed = true;
                    if (--_error_count == 0) {

                        for(const auto [page_id, ref_page]: _reference | std::views::chunk(512) | std::views::enumerate){
                            if(std::ranges::equal(ref_page, data)){
                                LOG_ERROR_FMT("broken page (id={}) is equal to page {}", _current_offset/512, page_id);
                            }
                        }

                        exit(105);
                    }
                } else {
                    // fprintf(stderr, "SinkCompare match at index %zu: expected %zu, got %zu\n", _current_offset + i, reference_sink_subspan[i], data[i]);
                }
            }
            _current_offset += size;
        }

        [[nodiscard]] ret_t get_result() const noexcept { return 0; }

        void reset() noexcept { _current_offset = 0; _failed = false; }

        [[nodiscard]] bool failed() const noexcept { return _failed; }

        auto fn_name() const noexcept {
            return "SinkCompare";
        }
    private:
        ref_t _reference;
        size_t _current_offset{0};
        bool _failed{false};
        size_t _error_count{1};
};

template <class ValueT>
class AggregationXOR {
    public:
        using value_t = std::remove_cvref_t<ValueT>;
        using ret_t   = std::remove_cvref_t<ValueT>;

        AggregationXOR() noexcept : _aggregated{}, _initial{} {}
        explicit AggregationXOR(ret_t initial) noexcept : _aggregated(initial), _initial(initial) {}

        void consume_span(DevourableSpan<const ValueT, reduplication::SlotMetaData> s) noexcept {
            auto data = s.get_span();
            ret_t local{};
            for (auto v : data) {
                local ^= v;
            }
            _aggregated ^= local;
        }

        [[nodiscard]] ret_t get_result() const noexcept { return _aggregated; }

        void reset() noexcept { _aggregated = _initial; }

        auto fn_name() const noexcept {
            return "XOR";
        }
    private:
        ret_t _aggregated;
        ret_t const _initial;
};

template <class ResultT>
class ConvertLog1P {
    public:
        using ret_t   = std::span<std::remove_cvref_t<ResultT>>;

        ConvertLog1P() noexcept = delete;
        explicit ConvertLog1P(ret_t sink) noexcept : _sink(sink) {}

        template <typename ValueT>
        requires std::is_arithmetic_v<ValueT>
        void consume_span(DevourableSpan<const ValueT, reduplication::SlotMetaData> s) noexcept {
            auto data = s.get_span();
            auto const size = std::min(data.size(), _sink.size() - _current_offset);
            auto sink = _sink.subspan(_current_offset, size);
            for (auto i = 0; i < size; ++i) {
                if constexpr (std::is_integral_v<ValueT>) {
                    sink[i] = std::log1p(static_cast<ResultT>(data[i]));
                } else {
                    sink[i] = std::log1p(data[i]);
                }
            }
            _current_offset += size;
        }

        [[nodiscard]] ret_t get_result() const noexcept { return _sink.subspan(0, _current_offset); }

        void reset() noexcept { _current_offset = 0; }

        auto fn_name() const noexcept {
            return "Log1P";
        }
    private:
        ret_t _sink;
        size_t _current_offset{0};
};


template <class ResultT>
class ConvertSqrtN {
    public:
        using ret_t   = std::span<std::remove_cvref_t<ResultT>>;

        ConvertSqrtN() noexcept = delete;
        explicit ConvertSqrtN(size_t rep_count, ret_t sink) noexcept : _rep_count(rep_count), _sink(sink) {}

        template <typename ValueT>
        requires std::is_arithmetic_v<ValueT>
        void consume_span(DevourableSpan<const ValueT, reduplication::SlotMetaData> s) noexcept {
            auto data = s.get_span();
            auto const size = std::min(data.size(), _sink.size() - _current_offset);
            auto sink = _sink.subspan(_current_offset, size);
            for (auto i = 0; i < size; ++i) {
                if constexpr (std::is_integral_v<ValueT>) {
                    auto result = std::sqrt(static_cast<ResultT>(data[i]));
                    for (size_t r = 1; r < _rep_count; ++r) {
                        result = std::sqrt(result);
                    }
                    sink[i] = result;
                } else {
                    auto result = std::sqrt(data[i]);
                    for (size_t r = 1; r < _rep_count; ++r) {
                        result = std::sqrt(result);
                    }
                    sink[i] = result;
                }
            }
            _current_offset += size;
        }

        [[nodiscard]] ret_t get_result() const noexcept { return _sink.subspan(0, _current_offset); }

        void reset() noexcept { _current_offset = 0; }

        auto fn_name() const noexcept {
            return "SqrtX"+ std::to_string(_rep_count);
        }
    private:
        size_t _rep_count;
        ret_t  _sink;
        size_t _current_offset{0};
};


template <class IndexT>
struct JoinResultEntry {
    using index_t = std::remove_cvref_t<IndexT>;
    index_t build_idx;
    index_t probe_idx;

    bool operator==(JoinResultEntry const& rhs) const { return (build_idx == rhs.build_idx) && (probe_idx == rhs.probe_idx); }
};


template <class MapT>
class HashProber {
    public:
        using map_t   = std::remove_cvref_t<MapT>;    
        using value_t = typename map_t::key_type;
        using index_t = typename map_t::mapped_type;
        using ret_t   = std::span<JoinResultEntry<index_t>>;

        HashProber() noexcept = delete;
        explicit HashProber(MapT & hash_map, ret_t sink) noexcept
        : _hash_map(hash_map), _sink(sink) {}

        HashProber(const HashProber&) = delete;
        HashProber& operator=(const HashProber&) = delete;
        HashProber(HashProber&&) = default;
        HashProber& operator=(HashProber&&) = default;

        void set_sink(ret_t sink) noexcept {
            _sink = sink;
            _current_offset = 0;
        }

        void consume_span(DevourableSpan<const value_t, reduplication::SlotMetaData> s) noexcept {
            auto data = s.get_span();
            auto const size = std::min(data.size(), _sink.size() - _current_offset);
            for (auto i = 0; i < size; ++i) {
                auto it = _hash_map.find(data[i]);
                if (it != _hash_map.end()) {
                    auto & entry_sink = _sink[_current_offset];
                    entry_sink.build_idx = it->second;
                    entry_sink.probe_idx = _current_offset;
                    ++_current_offset;
                }
            }
        }

        [[nodiscard]] auto get_result() const noexcept { return _sink.subspan(0, _current_offset) | std::views::transform([](auto pair){return pair.build_idx;}); }

        [[nodiscard]] size_t get_result_size() const noexcept { return _current_offset; }
        
        void reset() noexcept { _current_offset = 0; }

        auto fn_name() const noexcept {
            return "HashProbe";
        }

    private:
        map_t& _hash_map;
        ret_t _sink;
        size_t _current_offset{0};
};