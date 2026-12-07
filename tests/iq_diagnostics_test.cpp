#include "iq_diagnostics.hpp"
#include "iq_file_reader.hpp"
#include "offline_iq_runner.hpp"
#include "iq_output.hpp"

#define NOMINMAX
#include <Windows.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/matchers/catch_matchers.hpp>

#include <algorithm>
#include <array>
#include <complex>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <streambuf>
#include <system_error>
#include <chrono>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

// Assemble the public API without reproducing CLI validation or DSP calculations.
void export_diagnostics(const std::filesystem::path& input, std::uint64_t sample_rate,
                        std::ostream& summary,
                        const std::optional<std::filesystem::path>& power_path = {},
                        const std::optional<std::filesystem::path>& spectrum_path = {},
                        std::size_t capacity = dab::iq::IqFileReader::default_block_capacity) {
    dab::iq::IqFileReader reader(input, capacity);
    std::unique_ptr<dab::csv::PendingCsv> power, spectrum;
    if (power_path) {
        power = std::make_unique<dab::csv::PendingCsv>(*power_path);
    }
    if (spectrum_path) {
        spectrum = std::make_unique<dab::csv::PendingCsv>(*spectrum_path);
    }
    dab::diagnostics::IqDiagnostics diagnostics(sample_rate, power ? &power->stream() : nullptr,
                                                spectrum ? &spectrum->stream() : nullptr);
    const auto result = dab::offline::run_offline_iq(reader, sample_rate, &diagnostics);
    dab::csv::publish_iq_diagnostics(power.get(), spectrum.get());
    dab::cli::print_iq_summary(summary, result);
}

struct Fixture {
    std::filesystem::path directory =
        std::filesystem::temp_directory_path() /
        ("dab_diagnostics_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::path input = directory / "input.iq";
    std::filesystem::path power = directory / "power.csv";
    std::filesystem::path spectrum = directory / "spectrum.csv";

    explicit Fixture(const std::vector<unsigned char>& bytes = {}) {
        REQUIRE(std::filesystem::create_directory(directory));
        std::ofstream file(input, std::ios::binary);
        for (const auto byte : bytes) {
            file.put(static_cast<char>(byte));
        }
        REQUIRE(file.good());
    }
    ~Fixture() {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    void check_clean() const {
        CHECK_FALSE(std::filesystem::exists(power));
        CHECK_FALSE(std::filesystem::exists(spectrum));
        CHECK(std::distance(std::filesystem::directory_iterator(directory),
                            std::filesystem::directory_iterator{}) == 1);
    }
};

// Synthetic 256 kS/s IQ: constant I = 0.5, Q = 0, interrupted by 332-sample nulls.
std::vector<unsigned char> periodicity_iq(std::span<const std::size_t> null_starts) {
    const auto samples = null_starts.empty() ? 4096 : null_starts.back() + 332 + 1024;
    std::vector<unsigned char> bytes(2 * samples, 128);
    for (std::size_t sample = 0; sample < samples; ++sample) {
        bytes[2 * sample] = 192;
    }
    for (const auto start : null_starts) {
        for (std::size_t sample = start; sample < start + 332; ++sample) {
            bytes[2 * sample] = 128;
        }
    }
    return bytes;
}

std::string read_text(const std::filesystem::path& path) {
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::vector<std::vector<double>> rows(const std::string& csv) {
    std::istringstream input(csv);
    std::string line;
    std::getline(input, line);
    std::vector<std::vector<double>> result;
    while (std::getline(input, line)) {
        std::replace(line.begin(), line.end(), ',', ' ');
        std::istringstream values(line);
        std::vector<double> row;
        double value;
        while (values >> value) {
            row.push_back(value);
        }
        result.push_back(row);
    }
    return result;
}

// Deterministically simulate a device/disk stream that stops accepting bytes.
class LimitedBuffer : public std::streambuf {
  public:
    explicit LimitedBuffer(std::size_t limit) : remaining_(limit) {}

  private:
    int_type overflow(int_type value) override {
        if (remaining_ == 0) {
            return traits_type::eof();
        }
        --remaining_;
        return value;
    }
    std::size_t remaining_;
};

} // namespace

TEST_CASE("power windows and sample-index time are independent of reader capacity",
          "[diagnostics]") {
    std::vector<unsigned char> bytes;
    // First window: 256 powers of 1 and 256 powers of 0.25 => 0.625.
    // Final window: three powers of 2 => 2.
    for (int n = 0; n < 515; ++n) {
        bytes.push_back(n < 256 || n >= 512 ? 0 : 192);
        bytes.push_back(n >= 512 ? 0 : 128);
    }
    const Fixture fixture(bytes);
    for (const std::size_t capacity : {1, 7, 511, 512, 513, 4096}) {
        std::ostringstream power, summary;
        dab::diagnostics::IqDiagnostics diagnostics(1000, &power, nullptr);
        dab::iq::IqFileReader reader(fixture.input, capacity);
        const auto result = dab::offline::run_offline_iq(reader, 1000, &diagnostics);
        CHECK(result.num_complex_samples == 515);
        CHECK(result.duration_seconds == Catch::Approx(0.515));
        dab::cli::print_iq_summary(summary, result);
        CHECK(summary.str() == "Complex samples: 515\nDuration: 0.515 s\n");
        CHECK(reader.read_next().empty());
        const auto data = rows(power.str());
        REQUIRE(data.size() == 2);
        CHECK(data[0] == std::vector<double>{0, 0.625, 512});
        CHECK(data[1] == std::vector<double>{0.512, 2, 3});
    }
}

TEST_CASE("empty recording exports only a power header and a zero summary", "[diagnostics]") {
    const Fixture fixture;
    std::ostringstream summary;
    export_diagnostics(fixture.input, 123, summary, fixture.power);
    CHECK(summary.str() == "Complex samples: 0\nDuration: 0.000 s\n");
    CHECK(read_text(fixture.power) == "window_start_seconds,mean_linear_power,sample_count\n");
}

TEST_CASE("export creates missing parent directories", "[diagnostics]") {
    const Fixture fixture(std::vector<unsigned char>(4096, 128));
    const auto power = fixture.directory / "new" / "nested" / "power.csv";
    const auto spectrum = fixture.directory / "new" / "nested" / "spectrum.csv";
    std::ostringstream summary;
    export_diagnostics(fixture.input, 2048, summary, power, spectrum);
    CHECK(summary.str() == "Complex samples: 2048\nDuration: 1.000 s\n");
    CHECK(rows(read_text(power)).size() == 4);
    CHECK(rows(read_text(spectrum)).size() == 2048);
}

TEST_CASE("a failed second publication restores both CSVs", "[diagnostics][error]") {
    const Fixture fixture(std::vector<unsigned char>(4096, 128));
    std::ostringstream summary;
    export_diagnostics(fixture.input, 2048, summary, fixture.power, fixture.spectrum);
    const auto old_power = read_text(fixture.power);
    const auto old_spectrum = read_text(fixture.spectrum);
    // Deny delete sharing so Windows cannot move the second destination aside.
    {
        std::ofstream changed(fixture.input, std::ios::binary | std::ios::trunc);
        const std::vector<char> bytes(4096, 0);
        changed.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        REQUIRE(changed.good());
    }
    const HANDLE locked = CreateFileW(fixture.spectrum.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(locked != INVALID_HANDLE_VALUE);
    CHECK_THROWS(export_diagnostics(fixture.input, 2048, summary, fixture.power, fixture.spectrum));
    CloseHandle(locked);
    CHECK(read_text(fixture.power) == old_power);
    CHECK(read_text(fixture.spectrum) == old_spectrum);
    CHECK(std::distance(std::filesystem::directory_iterator(fixture.directory),
                        std::filesystem::directory_iterator{}) == 3);
}

TEST_CASE("rectangular DFT has the correct sign shift and normalized tone power", "[diagnostics]") {
    for (const int sign : {1, -1, 0}) {
        // Exact four-sample complex sinusoid: +/- Fs/4, amplitude 0.5.
        const std::array<std::complex<float>, 4> cycle = {
            std::complex<float>{0.5F, 0}, {0, 0.5F}, {-0.5F, 0}, {0, -0.5F}};
        std::vector<std::complex<float>> samples(2048);
        for (std::size_t n = 0; n < samples.size(); ++n) {
            samples[n] = sign == 0 ? cycle[0] : cycle[n % 4];
            if (sign < 0) {
                samples[n] = std::conj(samples[n]);
            }
        }
        std::ostringstream spectrum;
        dab::diagnostics::IqDiagnostics diagnostics(2'048'000, nullptr, &spectrum);
        diagnostics.consume(std::span(samples).first(13));
        diagnostics.consume(std::span(samples).subspan(13));
        // Later samples must not alter the initial spectrum.
        diagnostics.consume(std::vector<std::complex<float>>(17, {1, 1}));
        diagnostics.finish();
        const auto data = rows(spectrum.str());
        REQUIRE(data.size() == 2048);
        const auto peak = static_cast<std::size_t>(1024 + sign * 512);
        for (std::size_t bin = 0; bin < data.size(); ++bin) {
            REQUIRE(data[bin].size() == 2);
            CHECK(data[bin][0] == (static_cast<double>(bin) - 1024) * 1000);
            if (bin == peak) {
                CHECK(data[bin][1] == Catch::Approx(0.25).margin(1e-12));
            } else {
                CHECK(data[bin][1] < 1e-20);
            }
        }
    }
}

TEST_CASE("file exports share one complete summary and have bounded initial spectrum",
          "[diagnostics]") {
    std::vector<unsigned char> bytes(4098, 128);
    for (std::size_t n = 0; n < 4096; n += 2) {
        bytes[n] = 192;
    }
    const Fixture fixture(bytes);
    std::ostringstream summary;
    export_diagnostics(fixture.input, 2048, summary, fixture.power, fixture.spectrum, 13);
    CHECK(summary.str() == "Complex samples: 2049\nDuration: 1.000 s\n");
    const auto power = rows(read_text(fixture.power));
    REQUIRE(power.size() == 5);
    CHECK(power.back() == std::vector<double>{1, 0, 1});
    const auto spectrum = rows(read_text(fixture.spectrum));
    REQUIRE(spectrum.size() == 2048);
    CHECK(spectrum[1024][1] == Catch::Approx(0.25));
}

TEST_CASE("failed processing publishes no CSV and cleans staging", "[diagnostics][error]") {
    const Fixture fixture(std::vector<unsigned char>(1024, 128));
    std::ostringstream summary;
    SECTION("short spectrum") {
        CHECK_THROWS_WITH(
            export_diagnostics(fixture.input, 1000, summary, fixture.power, fixture.spectrum),
            "Spectrum requires at least 2048 complex samples; received 512");
    }
    SECTION("missing input") {
        const auto missing = fixture.directory / "missing.iq";
        CHECK_THROWS_WITH(export_diagnostics(missing, 1000, summary, fixture.power),
                          "Cannot open IQ input file: " + missing.string());
    }
    SECTION("lone final I byte") {
        std::filesystem::resize_file(fixture.input, 1);
        CHECK_THROWS_WITH(export_diagnostics(fixture.input, 1000, summary),
                          "Unmatched I byte at end of IQ input file");
    }
    SECTION("malformed input after complete power windows") {
        std::filesystem::resize_file(fixture.input, 8193);
        CHECK_THROWS_WITH(
            export_diagnostics(fixture.input, 1000, summary, fixture.power, fixture.spectrum),
            "Unmatched I byte at end of IQ input file");
    }
    SECTION("invalid sample rate") {
        CHECK_THROWS(export_diagnostics(fixture.input, 0, summary, fixture.power, {}));
    }
    SECTION("second output path is a directory") {
        CHECK_THROWS(
            export_diagnostics(fixture.input, 1000, summary, fixture.power, fixture.directory));
    }
    fixture.check_clean();
}

TEST_CASE("CSV stream write failures are reported", "[diagnostics][error]") {
    LimitedBuffer buffer(100);
    std::ostream failing(&buffer);
    SECTION("power data write") {
        dab::diagnostics::IqDiagnostics diagnostics(1000, &failing, nullptr);
        CHECK_THROWS_AS(diagnostics.consume(std::vector<std::complex<float>>(4096, {1, 0})),
                        std::runtime_error);
    }
    SECTION("spectrum data write") {
        dab::diagnostics::IqDiagnostics diagnostics(1000, nullptr, &failing);
        diagnostics.consume(std::vector<std::complex<float>>(2048, {0, 0}));
        CHECK_THROWS_AS(diagnostics.finish(), std::runtime_error);
    }
    SECTION("header write") {
        failing.setstate(std::ios::badbit);
        CHECK_THROWS_AS(dab::diagnostics::IqDiagnostics(1000, &failing, nullptr),
                        std::runtime_error);
    }
}

TEST_CASE("IQ summary counts a short recording and formats fractional duration", "[iq][exercise]") {
    const Fixture input({0, 128, 255, 0, 128, 255});
    std::ostringstream output;
    export_diagnostics(input.input, 2, output);
    CHECK(output.str() == "Complex samples: 3\nDuration: 1.500 s\n");
}

TEST_CASE("offline runner rejects zero sample rate", "[iq][error]") {
    const Fixture input({0, 128});
    dab::iq::IqFileReader reader(input.input);
    dab::diagnostics::IqDiagnostics diagnostics(1000, nullptr, nullptr);
    CHECK_THROWS_AS(dab::offline::run_offline_iq(reader, 0, &diagnostics), std::invalid_argument);
    CHECK(reader.read_next().size() == 1);
}

TEST_CASE("summary output failures are reported", "[iq][error]") {
    std::ostringstream output;
    output.setstate(std::ios::badbit);
    CHECK_THROWS_AS(dab::cli::print_iq_summary(output, {3, 0.003}), std::runtime_error);
}

TEST_CASE("IQ summary prints candidate indices durations and start spacing", "[iq]") {
    const dab::offline::IqSummary summary{
        4295167000, 2097.249, {{4294967296, 4294969952}, {4295163904, 4295166554}}};
    std::ostringstream output;
    dab::cli::print_iq_summary(output, summary);
    CHECK(output.str() == "Complex samples: 4295167000\nDuration: 2097.249 s\n"
                          "Null symbol candidates: 2\n"
                          "start_sample,end_sample,duration_samples,spacing_samples,spacing_status,"
                          "state,consecutive_matches\n"
                          "4294967296,4294969952,2656,,,,\n"
                          "4295163904,4295166554,2650,196608,,,\n");
}

TEST_CASE("offline summary does not require diagnostics", "[iq]") {
    const Fixture input({0, 128, 255, 0, 128, 255});
    dab::iq::IqFileReader reader(input.input, 1);
    const auto summary = dab::offline::run_offline_iq(reader, 2);
    CHECK(summary.num_complex_samples == 3);
    CHECK(summary.duration_seconds == 1.5);
    CHECK(reader.read_next().empty());
    CHECK(summary.period_results.empty());
}

TEST_CASE("offline runner validates null spacing across blocks at the input sample rate",
          "[iq][frame-periodicity-validator]") {
    // Hand-defined Mode I timing at two rates: 96 ms frames, 1.296875 ms nulls.
    // Six nulls provide the five spacings required for acquisition.
    for (const std::uint64_t sample_rate : {2'048'000ULL, 256'000ULL}) {
        const std::size_t period = sample_rate == 2'048'000 ? 196608 : 24576;
        const std::size_t null_length = sample_rate == 2'048'000 ? 2656 : 332;
        const std::size_t first_null = 1024;
        std::vector<unsigned char> bytes(2 * (first_null + 5 * period + null_length + 1024), 128);
        for (std::size_t sample = 0; sample < bytes.size() / 2; ++sample) {
            bytes[2 * sample] = 192;
        }
        for (std::size_t frame = 0; frame < 6; ++frame) {
            const auto start = first_null + frame * period;
            for (std::size_t sample = start; sample < start + null_length; ++sample) {
                bytes[2 * sample] = 128;
            }
        }
        const Fixture fixture(bytes);
        // One sample per read and larger blocks must produce identical results.
        std::vector<dab::sync::FramePeriodicityResult> baseline;
        for (const std::size_t capacity : {std::size_t{1}, std::size_t{4096}}) {
            dab::iq::IqFileReader reader(fixture.input, capacity);
            const auto summary = dab::offline::run_offline_iq(reader, sample_rate);
            REQUIRE(summary.null_symbols.size() == 6);
            REQUIRE(summary.period_results.size() == 6);
            for (std::size_t i = 0; i < summary.period_results.size(); ++i) {
                const auto& result = summary.period_results[i];
                CHECK(result.candidate.start == summary.null_symbols[i].start);
                CHECK(result.candidate.end == summary.null_symbols[i].end);
                CHECK(result.consecutive_matches == i);
                if (i == 0) {
                    CHECK_FALSE(result.spacing_samples);
                    CHECK(result.spacing_status == dab::sync::FrameSpacingStatus::FIRST_CANDIDATE);
                } else {
                    CHECK(result.spacing_samples == period);
                    CHECK(result.spacing_status == dab::sync::FrameSpacingStatus::MATCH);
                }
                CHECK(result.state == (i == 5 ? dab::sync::ValidatorState::TRACKING
                                              : dab::sync::ValidatorState::CONFIRMING));
                if (!baseline.empty()) {
                    CHECK(result.candidate.start == baseline[i].candidate.start);
                    CHECK(result.candidate.end == baseline[i].candidate.end);
                    CHECK(result.spacing_samples == baseline[i].spacing_samples);
                    CHECK(result.state == baseline[i].state);
                }
            }
            baseline = summary.period_results;
        }
    }
}

TEST_CASE("offline acquisition stays confirming with fewer than six nulls",
          "[iq][frame-periodicity-validator]") {
    const std::array<std::size_t, 5> starts{1024, 25600, 50176, 74752, 99328};
    for (std::size_t count = 1; count <= starts.size(); ++count) {
        CAPTURE(count);
        const Fixture fixture(periodicity_iq(std::span(starts).first(count)));
        dab::iq::IqFileReader reader(fixture.input, 127);
        const auto summary = dab::offline::run_offline_iq(reader, 256000);
        REQUIRE(summary.null_symbols.size() == count);
        REQUIRE(summary.period_results.size() == count);
        for (std::size_t i = 0; i < count; ++i) {
            const auto& result = summary.period_results[i];
            CHECK(result.state == dab::sync::ValidatorState::CONFIRMING);
            CHECK(result.consecutive_matches == i);
            CHECK(result.spacing_status == (i == 0 ? dab::sync::FrameSpacingStatus::FIRST_CANDIDATE
                                                   : dab::sync::FrameSpacingStatus::MATCH));
        }
    }
}

TEST_CASE("offline acquisition loses tracking on wrong spacing and reacquires",
          "[iq][frame-periodicity-validator]") {
    // Six regular nulls acquire; a 25076-sample gap exceeds the scaled tolerance.
    // Five regular spacings after that observation must acquire again.
    const std::array<std::size_t, 12> starts{1024,   25600,  50176,  74752,  99328,  123904,
                                             148980, 173556, 198132, 222708, 247284, 271860};
    const Fixture fixture(periodicity_iq(starts));
    dab::iq::IqFileReader reader(fixture.input, 127);
    const auto summary = dab::offline::run_offline_iq(reader, 256000);
    REQUIRE(summary.null_symbols.size() == starts.size());
    REQUIRE(summary.period_results.size() == starts.size());
    CHECK(summary.period_results[5].state == dab::sync::ValidatorState::TRACKING);
    const auto& mismatch = summary.period_results[6];
    CHECK(mismatch.spacing_samples == 25076);
    CHECK(mismatch.spacing_status == dab::sync::FrameSpacingStatus::MISMATCH);
    CHECK(mismatch.consecutive_matches == 0);
    CHECK(mismatch.state == dab::sync::ValidatorState::CONFIRMING);
    for (std::size_t i = 7; i < starts.size(); ++i) {
        const auto& result = summary.period_results[i];
        CHECK(result.spacing_samples == 24576);
        CHECK(result.spacing_status == dab::sync::FrameSpacingStatus::MATCH);
        CHECK(result.consecutive_matches == i - 6);
        CHECK(result.state == (i == 11 ? dab::sync::ValidatorState::TRACKING
                                       : dab::sync::ValidatorState::CONFIRMING));
    }
}

TEST_CASE("offline constant power and zero input produce no periodicity results",
          "[iq][frame-periodicity-validator]") {
    auto bytes = periodicity_iq({});
    SECTION("constant nonzero power") {}
    SECTION("zero input") {
        std::fill(bytes.begin(), bytes.end(), static_cast<unsigned char>(128));
    }
    const Fixture fixture(bytes);
    dab::iq::IqFileReader reader(fixture.input, 127);
    const auto summary = dab::offline::run_offline_iq(reader, 256000);
    CHECK(summary.num_complex_samples == bytes.size() / 2);
    CHECK(summary.null_symbols.empty());
    CHECK(summary.period_results.empty());
    std::ostringstream output;
    dab::cli::print_iq_summary(output, summary);
    CHECK(output.str() == "Complex samples: 4096\nDuration: 0.016 s\n");
}

TEST_CASE("offline null spacing output agrees with the detected summary",
          "[iq][frame-periodicity-validator]") {
    const std::array<std::size_t, 6> starts{1024, 25600, 50176, 74752, 99328, 123904};
    const Fixture fixture(periodicity_iq(starts));
    dab::iq::IqFileReader reader(fixture.input, 127);
    const auto summary = dab::offline::run_offline_iq(reader, 256000);
    REQUIRE(summary.null_symbols.size() == starts.size());
    REQUIRE(summary.period_results.size() == starts.size());
    std::ostringstream output;
    dab::cli::print_iq_summary(output, summary);
    std::istringstream lines(output.str());
    std::string line;
    REQUIRE(static_cast<bool>(std::getline(lines, line)));
    CHECK(line == "Complex samples: 125260");
    REQUIRE(static_cast<bool>(std::getline(lines, line)));
    CHECK(line == "Duration: 0.489 s");
    REQUIRE(static_cast<bool>(std::getline(lines, line)));
    CHECK(line == "Null symbol candidates: 6");
    REQUIRE(static_cast<bool>(std::getline(lines, line)));
    CHECK(line == "start_sample,end_sample,duration_samples,spacing_samples,spacing_status,state,"
                  "consecutive_matches");
    for (std::size_t i = 0; i < starts.size(); ++i) {
        REQUIRE(static_cast<bool>(std::getline(lines, line)));
        const auto& interval = summary.null_symbols[i];
        const auto& result = summary.period_results[i];
        CHECK(result.candidate.start == interval.start);
        CHECK(result.candidate.end == interval.end);
        const auto expected = std::to_string(interval.start) + "," + std::to_string(interval.end) +
                              "," + std::to_string(interval.end - interval.start) + "," +
                              (i == 0 ? "" : "24576") + "," +
                              (i == 0 ? "FIRST_CANDIDATE" : "MATCH") + "," +
                              (i == 5 ? "TRACKING" : "CONFIRMING") + "," + std::to_string(i);
        CHECK(line == expected);
        if (i > 0) {
            CHECK(result.spacing_samples == 24576);
        }
    }
    CHECK_FALSE(std::getline(lines, line));
}

TEST_CASE("periodicity output shows mismatch and acquisition states", "[iq]") {
    dab::offline::IqSummary summary{};
    summary.null_symbols = {{0, 10}, {100, 110}, {250, 260}, {350, 360}};
    summary.period_results = {{{0, 10},
                               {},
                               dab::sync::FrameSpacingStatus::FIRST_CANDIDATE,
                               dab::sync::ValidatorState::SEARCHING,
                               0},
                              {{100, 110},
                               100,
                               dab::sync::FrameSpacingStatus::MATCH,
                               dab::sync::ValidatorState::TRACKING,
                               5},
                              {{250, 260},
                               150,
                               dab::sync::FrameSpacingStatus::MISMATCH,
                               dab::sync::ValidatorState::CONFIRMING,
                               0},
                              {{350, 360},
                               100,
                               dab::sync::FrameSpacingStatus::MATCH,
                               dab::sync::ValidatorState::CONFIRMING,
                               1}};
    std::ostringstream output;
    dab::cli::print_iq_summary(output, summary);
    CHECK(output.str() ==
          "Complex samples: 0\nDuration: 0.000 s\nNull symbol candidates: 4\n"
          "start_sample,end_sample,duration_samples,spacing_samples,spacing_status,state,"
          "consecutive_matches\n"
          "0,10,10,,FIRST_CANDIDATE,SEARCHING,0\n"
          "100,110,10,100,MATCH,TRACKING,5\n"
          "250,260,10,150,MISMATCH,CONFIRMING,0\n"
          "350,360,10,100,MATCH,CONFIRMING,1\n");
}
