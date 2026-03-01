#pragma once

#include <chrono>
#include <iostream>
#include <format>
#include <numeric>
#include <array>
#include <concepts>
#include <exception>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>


#include <nlohmann/json.hpp>

#include "misc/logging.hpp"
#include "misc/type_system.hpp"

template <class Period = std::milli>
class Measurement {
    using Rep = double;
    using duration_t = std::chrono::duration<Rep, Period>;
    private:
        // --- Percentile on an already-sorted _measurements (linear interpolation) ---
        template <int Percentile>
        Rep percentile() const {
            if (_measurements.empty()) return 0.0;
            if (_measurements.size() == 1) return _measurements[0].count();

            const double n_minus_1 = static_cast<double>(_measurements.size() - 1);
            const double idx_d = static_cast<double>(Percentile) * n_minus_1 / 100.0;

            std::size_t low  = static_cast<std::size_t>(std::floor(idx_d));
            std::size_t high = static_cast<std::size_t>(std::ceil(idx_d));

            if (low == high) {
                return _measurements[low].count();
            } else {
                const Rep lo = _measurements[low].count();
                const Rep hi = _measurements[high].count();
                return lo + (hi - lo) * (idx_d - static_cast<double>(low));
            }
        }

        // --- Recompute all stats (assumes _measurements is sorted) ---
        void update_stats() {
            const std::size_t n = _measurements.size();
            if (n == 0) {
                _min = _max = _median = _avg = _p10 = _p90 = _p99 = _stddev = _var = _cv = _p90_spread_med = 0.0;
                return;
            }

            _min    = _measurements.front().count();
            _max    = _measurements.back().count();
            _median = percentile<50>();
            _p10    = percentile<10>();
            _p90    = percentile<90>();
            _p99    = percentile<99>();

            // Mean
            _avg = std::accumulate(_measurements.begin(), _measurements.end(), 0.0,
                                [](Rep acc, const duration_t& d){ return acc + d.count(); })
                / static_cast<double>(n);

            // Welford variance (guard n<2)
            double mean = 0.0, M2 = 0.0;
            std::size_t k = 0;
            for (const auto& d : _measurements) {
                ++k;
                const double x = d.count();
                const double delta  = x - mean;
                mean += delta / static_cast<double>(k);
                const double delta2 = x - mean;
                M2 += delta * delta2;
            }
            _var    = (n > 1) ? (M2 / static_cast<double>(n - 1)) : 0.0;
            _stddev = std::sqrt(_var);

            _cv = (_avg != 0.0) ? (_stddev / _avg) : 0.0;

            const double denom = (_median != 0.0) ? _median : (_avg != 0.0 ? _avg : 1.0);
            _p90_spread_med = (_p90 - _p10) / denom;

            update_stability();
        }

        bool test_stability() const {
            // Both must pass; also apply optional absolute spread guard if set
            const bool norm_ok = (_p90_spread_med <= _p90med_threshold) && (_cv <= _cv_threshold);
            const bool abs_ok  = (_abs_spread_cap_ms <= 0.0) ? true : ((_p90 - _p10) <= _abs_spread_cap_ms);
            return norm_ok && abs_ok;
        }

        void update_adjust_threshold() {
            duration_t avg_d{_avg};
            _adjust_threshold = (avg_d >= std::chrono::seconds{1}) ? 10u : 30u;
        }

        // Conservative threshold recalibration so the *current* sample set
        // still fails (no "magical" instant stability).
        void recalc_thresholds_conservative() {
            // Observed metrics now
            const double obs_cv     = _cv;
            const double obs_spread = _p90_spread_med;

            // Only allow thresholds to loosen gradually (<= +25% step).
            // Also set them to a *bit below* what would make the current data pass.
            // This guarantees current measurements won't instantly flip to "stable".
            constexpr double step_cap      = 1.25; // max 25% increase per adjustment
            constexpr double safety_margin = 0.95; // keep thresholds < observed

            // CV: cannot go down; at most +25%; and below observed*0.95 to keep failing
            double proposed_cv = std::min(_cv_threshold * step_cap, obs_cv * safety_margin);
            if (proposed_cv < _cv_threshold) proposed_cv = _cv_threshold;    // never tighten here
            proposed_cv = std::min(proposed_cv, _cv_hard_cap);               // absolute hard cap

            // Couple spread to CV (Gaussian rule): spread ≈ 2.563 * CV
            double coupled_spread = 2.563 * proposed_cv;

            // Spread: cannot go down; at most +25%; and stay below observed to keep failing
            double proposed_spread = std::min(_p90med_threshold * step_cap,
                                            std::max(coupled_spread, obs_spread * safety_margin));
            if (proposed_spread < _p90med_threshold) proposed_spread = _p90med_threshold;
            proposed_spread = std::min(proposed_spread, _p90med_hard_cap);

            _cv_threshold      = proposed_cv;
            _p90med_threshold  = proposed_spread;
            _auto_tuned_thresholds = true;
        }
    
    private:
        void update_stability() {
            if (_measurements.size() < _min_samples_for_stability) return; // warmup
            if (test_stability()) {
                ++_stability_count;
            } else {
                _stability_count = 0;
            }
        }
    private:
        auto report_stability() const {
            if (_stability_count >= _stability_threshold) {
                const bool norm_ok = (_p90_spread_med <= _p90med_threshold_orig) && (_cv <= _cv_threshold_orig);
                const bool abs_ok  = (_abs_spread_cap_ms <= 0.0) ? true : ((_p90 - _p10) <= _abs_spread_cap_ms);
                if (norm_ok && abs_ok) {
                    return std::string("stable");
                } else {
                    const bool norm_ok = (_p90_spread_med <= _p90med_threshold) && (_cv <= _cv_threshold);
                    if (norm_ok && abs_ok) {
                        return std::string("semi stable (auto-tuned)");
                    } else {
                        return std::string("unstable");
                    }
                }
            } else {
                return std::string("unstable");
            }
        }
    public:
        bool is_stable() const {
            if (_measurements.size() < _min_samples_for_stability) return false; // warmup
            return _stability_count >= _stability_threshold;
        }
    public:
        Measurement() = default;

        // Insert while keeping vector sorted; update stats; return "stable?" (after warmup)
        template <class _Rep, class _Period>
        bool add_measurement(const std::chrono::duration<_Rep, _Period>& d) {
            const auto it = std::lower_bound(_measurements.begin(), _measurements.end(), d,
                                            [](const duration_t& a, const auto& b){ return a < b; });
            _measurements.insert(it, duration_t{d});
            update_stats();
            update_adjust_threshold(); // set 10 or 30 based on current mean
            // 1) Check stability on every insert
            if (is_stable()) {
                return true;
            }
            if (_measurements.size() >= _max_measurement_count) {
                return true; // too many samples, just stop here
            }
            // 2) If not stable and count is a multiple of _adjust_threshold, recalibrate conservatively
            if (_adjust_threshold > 0 && (_measurements.size() % _adjust_threshold == 0)) {
                recalc_thresholds_conservative();
            }
            return false;
        }

        Rep min_ms()     const { return _min; }
        Rep max_ms()     const { return _max; }
        Rep median_ms()  const { return _median; }
        Rep mean_ms()    const { return _avg; }
        Rep p10_ms()     const { return _p10; }
        Rep p90_ms()     const { return _p90; }
        Rep p99_ms()     const { return _p99; }
        Rep stddev_ms()  const { return _stddev; }
        Rep var_ms2()    const { return _var; }
        Rep cv()         const { return _cv; }
        Rep p90spread_med() const { return _p90_spread_med; }
        std::size_t count() const { return _measurements.size(); }

    private:
        auto measurements_json() const {
            auto measurements = nlohmann::json::array();
            for (const auto& d : _measurements) {
                measurements.push_back(d.count());
            }
            return measurements;
        }
    public:
        nlohmann::json to_json(bool include_measurements = false) const {
            nlohmann::json result{
                {"min_ms", _min},
                {"max_ms", _max},
                {"median_ms", _median},
                {"mean_ms", _avg},
                {"p10_ms", _p10},
                {"p90_ms", _p90},
                {"p99_ms", _p99},
                {"stddev_ms", _stddev},
                {"variance_ms", _var},
                {"coefficient_of_variation", _cv},
                {"p90_spread_med", _p90_spread_med},
                {"count", _measurements.size()},
                {"stable", report_stability()},
                {"cv_threshold", _cv_threshold},
                {"p90med_threshold", _p90med_threshold},
                {"tuned_thresholds", _auto_tuned_thresholds}
            };
            if (include_measurements) {
                result["measurements"] = measurements_json();
            }
            return result;
        }
    private:
        std::vector<duration_t> _measurements;

        // Stats (milliseconds as Rep)
        Rep _min{0.0}, _max{0.0}, _median{0.0}, _avg{0.0}, _p10{0.0}, _p90{0.0}, _p99{0.0};
        Rep _stddev{0.0}, _var{0.0}, _cv{0.0}, _p90_spread_med{0.0};

        // Stability tracking
        int _stability_count{0};
        int _stability_threshold{5};
        std::size_t _min_samples_for_stability{30};

        // Thresholds (defaults ~“typical tight-ish”)
        double _cv_threshold{0.10};
        double const _cv_threshold_orig{0.10};
        double _p90med_threshold{0.26}; // ~2.563*0.10
        double const _p90med_threshold_orig{0.26};
        double _abs_spread_cap_ms{0.0}; // 0 => disabled
        size_t _max_measurement_count{1000};
        // size_t _max_measurement_count{3}; // for testing

        // Adaptive tuning
        std::size_t _adjust_threshold{30};     // 10 if mean >= 1s, else 30
        double _cv_hard_cap{0.60};             // absolute cap to avoid runaway loosening
        double _p90med_hard_cap{1.60};         // ditto for spread
        bool _auto_tuned_thresholds{false};
};



template <class T>
inline constexpr bool is_tuple_like_v =
    requires {
        typename std::tuple_size<std::remove_reference_t<T>>::value_type;
        { std::tuple_size<std::remove_reference_t<T>>::value } -> std::convertible_to<std::size_t>;
    };


template <class ResetFun, class MeasurementFun>
decltype(auto) invoke_with_reset(ResetFun&& reset, MeasurementFun&& fun) {
    using reset_result_t = std::invoke_result_t<ResetFun&>;

    if constexpr (std::is_void_v<reset_result_t>) {
        std::invoke(reset);
        if constexpr (std::is_invocable_v<MeasurementFun&>) {
            return std::invoke(std::forward<MeasurementFun>(fun));
        } else {
            static_assert(std::is_invocable_v<MeasurementFun&>,
                          "fun() not invocable with no arguments when reset() returns void");
        }
    } else {
        decltype(auto) r = std::invoke(reset);
        using RR = decltype(r);                  // exact category
        using T0 = std::remove_reference_t<RR>;  // decayed

        // if constexpr (is_tuple_like_v<T0>) {
        //     if constexpr ((std::is_rvalue_reference_v<RR> || !std::is_reference_v<RR>) &&
        //                 !std::is_const_v<T0>) {
        //         return std::apply(
        //             [&](auto&&... xs) -> decltype(auto) {
        //                 return std::invoke(std::forward<MeasurementFun>(fun),
        //                                 std::forward<decltype(xs)>(xs)...);
        //             },
        //             std::move(r)
        //         );
        //     } else {
        //         return std::apply(
        //             [&](auto&&... xs) -> decltype(auto) {
        //                 return std::invoke(std::forward<MeasurementFun>(fun),
        //                                 std::forward<decltype(xs)>(xs)...);
        //             },
        //             std::forward<RR>(r)
        //         );
        //     }
        // } else {
        if constexpr (is_tuple_like_v<T0>) {
            // Prefer calling with the WHOLE object (e.g. std::ranges::subrange) if possible.
            if constexpr (std::is_invocable_v<MeasurementFun&, RR>) {
                return std::invoke(std::forward<MeasurementFun>(fun), std::forward<RR>(r));
            } else if constexpr (std::is_invocable_v<MeasurementFun&, T0&>) {
                return std::invoke(std::forward<MeasurementFun>(fun), r);
            } else if constexpr (std::is_invocable_v<MeasurementFun&, T0&&>) {
                return std::invoke(std::forward<MeasurementFun>(fun), std::move(r));
            } else {
                // Fall back to expanding elements.
                if constexpr ((std::is_rvalue_reference_v<RR> || !std::is_reference_v<RR>) &&
                              !std::is_const_v<T0>) {
                    return std::apply(
                        [&](auto&&... xs) -> decltype(auto) {
                            return std::invoke(std::forward<MeasurementFun>(fun),
                                               std::forward<decltype(xs)>(xs)...);
                        },
                        std::move(r)
                    );
                } else {
                    return std::apply(
                        [&](auto&&... xs) -> decltype(auto) {
                            return std::invoke(std::forward<MeasurementFun>(fun),
                                               std::forward<decltype(xs)>(xs)...);
                        },
                        std::forward<RR>(r)
                    );
                }
            }
        } else {
            // Prefer move if we own a non-const object (by value or rvalue-ref)
            if constexpr ((std::is_rvalue_reference_v<RR> || !std::is_reference_v<RR>) &&
                        !std::is_const_v<T0> &&
                        std::is_move_constructible_v<T0> &&
                        std::is_invocable_v<MeasurementFun&, T0&&>) {
                return std::invoke(std::forward<MeasurementFun>(fun), std::move(r));
            }
            // Otherwise, try preserving category
            else if constexpr (std::is_invocable_v<MeasurementFun&, RR>) {
                return std::invoke(std::forward<MeasurementFun>(fun), std::forward<RR>(r));
            }
            // Finally, try const lvalue
            else if constexpr (std::is_invocable_v<MeasurementFun&, T0 const&>) {
                using std::as_const;
                return std::invoke(std::forward<MeasurementFun>(fun), as_const(r));
            } else {
                static_assert(std::is_invocable_v<MeasurementFun&, T0&&> ||
                            std::is_invocable_v<MeasurementFun&, RR> ||
                            std::is_invocable_v<MeasurementFun&, T0 const&>,
                            "fun is not invocable with reset()'s result (rvalue/lvalue/const&).");
            }
        }
    }
}


template <typename T, class GetResultFun, class GetAdditionalResultInfoFun, class ResetFun, class MeasurementFun, typename... Args>
nlohmann::json measure(const char* log_pre,
                       T expected_result,
                       size_t processed_data_in_bytes,
                       GetResultFun&& get_result,
                       GetAdditionalResultInfoFun&& get_infos,
                       ResetFun&& reset,
                       MeasurementFun&& fun,
                       Args&&... args)
{
    std::array<char, 4> spinner = {'|', '/', '-', '\\'};

    double const processed_data_in_gb = static_cast<double>(processed_data_in_bytes) / (1024.0 * 1024.0 * 1024.0);

    // std::cerr << "initial..." << std::flush;
    {
        auto priming_result = std::invoke(std::forward<MeasurementFun>(fun),
                                          std::forward<Args>(args)...);
        if (std::invoke(get_result, priming_result) != expected_result) {
            std::cerr << "\nError. Info: " << std::invoke(get_infos, priming_result) << std::endl;
            throw std::runtime_error(
                "Validation failed (priming run): Expected " + std::to_string(expected_result) +
                ", got " + std::to_string(std::invoke(get_result, priming_result)));
        } else {
            ScopedCoutSilencer silence;
            std::cout << std::invoke(get_result, priming_result);
        }
    }
    // std::cerr << "Done" << std::endl;

    // measurement
    Measurement<> mr;

    
    while (true) {
        auto const iteration = mr.count();
        std::cout << "\r" << log_pre << "[" << spinner[iteration % spinner.size()]
                  << "] Measuring... (samples: " << iteration << ") " << std::flush;

        auto start = std::chrono::high_resolution_clock::now();
        decltype(auto) op_result = invoke_with_reset(reset, fun);
        auto end = std::chrono::high_resolution_clock::now();
        bool stable = mr.add_measurement(end - start);

        if (std::invoke(get_result, op_result) != expected_result) {
            std::cerr << "\nError. Info: " << std::invoke(get_infos, op_result) << std::endl;
            throw std::runtime_error(
                "Validation failed (iteration " + std::to_string(iteration) +
                "): Results do not match. Expected " + std::to_string(expected_result) +
                ", got " + std::to_string(std::invoke(get_result, op_result)));
        } else {
            ScopedCoutSilencer silence;
            std::cout << std::invoke(get_result, op_result);
        }

        if (stable) {
            break;
        }
    }

    // Final non-timed run to produce the returned result.
    decltype(auto) final_result = invoke_with_reset(reset, fun);

    std::cout << "\r" << log_pre << "Measurement complete. Samples: " << mr.count()
              << ". Avg tput: " << (processed_data_in_gb / (mr.mean_ms() / 1000.0)) << " GB/s"
              << ". Median tput: " << (processed_data_in_gb / (mr.median_ms() / 1000.0)) << " GB/s"
              << "          " << std::endl;

    return {
        {"result", std::invoke(get_result, final_result)},
        {"measurements", mr.to_json(true)}
    };
}

