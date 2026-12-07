#include "offline_iq_runner.hpp"

#include "iq_file_reader.hpp"
#include "iq_diagnostics.hpp"
#include "null_symbol_detector.hpp"
#include "frame_periodicity_validator.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace dab::offline {

IqSummary run_offline_iq(iq::IqFileReader& reader, std::uint64_t sample_rate,
                         diagnostics::IqDiagnostics* diagnostics) {
    if (sample_rate == 0) {
        throw std::invalid_argument("Sample rate must be positive");
    }
    sync::NullSymbolDetectorParams params{};
    sync::FramePeriodicityValidatorParams period_params{};
    if (sample_rate != 2'048'000) {
        double const sample_rate_scale = static_cast<double>(sample_rate) / 2'048'000.0;
        params.window_length =
            std::max<size_t>(static_cast<size_t>(std::round(128.0 * sample_rate_scale)), 1);
        params.min_candidate_duration =
            std::max<uint64_t>(static_cast<uint64_t>(std::round(2390 * sample_rate_scale)), 1);
        params.max_candidate_duration =
            std::max<uint64_t>(static_cast<uint64_t>(std::round(2922 * sample_rate_scale)),
                               params.min_candidate_duration);
        params.reference_power_update_rate = 1.0 - std::pow(1.0 - 0.0001, 1.0 / sample_rate_scale);
        // Round scaled sample counts; keep valid bounds even at very low rates.
        period_params.expected_frame_period = std::max<std::uint64_t>(
            static_cast<std::uint64_t>(std::round(
                static_cast<double>(period_params.expected_frame_period) * sample_rate_scale)),
            1);
        period_params.spacing_tolerance = std::min<std::uint64_t>(
            static_cast<std::uint64_t>(std::round(
                static_cast<double>(period_params.spacing_tolerance) * sample_rate_scale)),
            period_params.expected_frame_period - 1);
    }
    sync::NullSymbolDetector null_detector(params);
    sync::FramePeriodicityValidator period_validator(period_params);
    IqSummary summary{};

    for (;;) {
        const auto complex_samples = reader.read_next();
        if (complex_samples.empty()) {
            break;
        }
        summary.num_complex_samples += complex_samples.size();
        if (diagnostics) {
            diagnostics->consume(complex_samples);
        }
        for (auto const input_sample : complex_samples) {
            null_detector.add_power(input_sample);
            std::optional<sync::NullSymbolInterval> interval =
                null_detector.update_candidate_state();
            if (interval) {
                summary.null_symbols.push_back(interval.value());
                const sync::FramePeriodicityResult period_result =
                    period_validator.consume(interval.value());
                summary.period_results.push_back(period_result);
            }
            null_detector.update_reference_power();
        }
    }

    summary.duration_seconds =
        static_cast<double>(summary.num_complex_samples) / static_cast<double>(sample_rate);
    if (diagnostics) {
        diagnostics->finish();
    }
    return summary;
}

} // namespace dab::offline
