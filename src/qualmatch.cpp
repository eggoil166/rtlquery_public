#include "qualmatch.hpp"
#include "process.hpp"
#include "simdir.hpp"

#include <atomic>
#include <filesystem>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace rtlquery {
namespace {
std::atomic<int> tmp_dir_counter{0};

fs::path make_tmp_dir(std::string_view prefix) {
    const fs::path base = fs::temp_directory_path();
    for (int i=0; i<1'000; ++i) {
        const fs::path candidate = base / (
            std::string{prefix} + "-" + std::to_string(getpid()) + "-" +
            std::to_string(tmp_dir_counter.fetch_add(1))
        );

        std::error_code ec;
        if (fs::create_directory(candidate, ec)) {
            return candidate;
        }
    }

    throw std::runtime_error{"failed to create qual tmp dir"};
}

// raii construct (reference tempdirguard rather than the directory itself)
class TempDirGuard {
public:
    explicit TempDirGuard(fs::path path) : path_{std::move(path)} {}
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;

    const fs::path& path() const {
        return path_;
    }

private:
    fs::path path_;
};

std::optional<MatchResult> parse_match_result(
    std::string_view output
) {
    std::istringstream lines{std::string{output}};
    std::string line;
    std::optional<MatchResult> found;

    while (std::getline(lines, line)) {
        if (!line.starts_with("@result ")) {
            continue;
        }

        MatchResult result;
        result.completed = true;
        std::istringstream fields {line.substr(8)};
        std::string field;

        while (fields >> field) {
            const std::size_t equals = field.find('=');
            if (equals == std::string::npos) {
                continue;
            }

            const std::string key = field.substr(0, equals);
            const std::string value = field.substr(equals + 1);
            if (key == "pnl") {
                result.pnl = std::stod(value);
            } else if (key == "fills") {
                result.fills = std::stoi(value);
            } else if (key == "rejects") {
                result.rejects = std::stoi(value);
            } else if (key == "cancels") {
                result.cancels = std::stoi(value);
            } else if (key == "inventory") {
                result.inventory = std::stoi(value);
            } else if (key == "max_abs_inventory") {
                result.max_abs_inventory = std::stoi(value);
            } else if (key == "final_fair") {
                result.final_fair = static_cast<unsigned>(std::stoul(value));
            } else if (key == "cash") {
                result.cash = std::stoll(value);
            } else if (key == "hash") {
                result.trade_hash = std::stoull(value, nullptr, 16);
            }
        }

        if (found.has_value()) {
            MatchResult bad;
            bad.completed = false;
            bad.reason = "sim emitted more than one @result record";
            return bad;
        }
        found = result;
    }

    return found;
}

// anything near the limits should be impossible !! so we guard against them
const ProcLimits sim_build_limits{300, 300, 8L * 1024 * 1024, 6'144};
const ProcLimits sim_run_limits{120, 120, 8L * 1024 * 1024, 2'048};

MatchResult run_built_sim(
    const fs::path& executable,
    const fs::path& workdir,
    int ticks,
    std::uint64_t seed
) {
    MatchResult result;
    result.seed = seed;

    const ProcResult run = run_process(
        {
            executable.string(),
            "--ticks",
            std::to_string(ticks),
            "--seed",
            std::to_string(seed),
        },
        workdir,
        sim_run_limits
    );
    if (!run.limit_reason.empty()) {
        result.completed = false;
        result.reason = "sim resource limit: " + run.limit_reason;
        result.log = run.output;
        return result;
    }
    if (run.exitcode != 0) {
        result.completed = false;
        result.reason = "sim exited with code " + std::to_string(run.exitcode);
        result.log = run.output;
        return result;
    }

    const std::optional<MatchResult> parsed = parse_match_result(run.output);

    if (!parsed.has_value()) {
        result.reason = "sim produced no @result record";
        result.log = run.output;
        return result;
    }
    if (!parsed->completed) {
        result.reason = parsed->reason;
        result.log = run.output;
        return result;
    }

    result = *parsed;
    result.seed = seed;
    result.log = run.output;
    return result;
}
} // namespace

MatchSeries run_qual_match_series(
    const fs::path& src_file,
    int ticks,
    const std::vector<std::uint64_t>& seeds,
    int repeat
) {
    MatchSeries series;
    try {
        TempDirGuard workdir{
            make_tmp_dir("rtlq-qual-match")
        };
        std::error_code size_ec;
        const std::uintmax_t src_size = fs::file_size(src_file, size_ec);
        if (size_ec || src_size > 512 * 1024) {
            series.build_ok = false;
            series.build_log = "submission exceeds the size limit";
            return series;
        }

        const fs::path input = workdir.path() / "input.sv";
        fs::copy_file(
            src_file,
            input,
            fs::copy_options::overwrite_existing
        );
        const fs::path sim_dir = resolve_sim_dir();
        const std::vector<std::string> build_args{
            "verilator",
            "--cc",
            "--exe",
            "--build",
            "-j",
            "2",
            "--top-module",
            "qualification_dut",
            "--prefix",
            "Vqualification_dut",
            "--Mdir",
            "obj_dir",
            "-Wall",
            "-Wno-DECLFILENAME",
            "-Wno-UNUSEDSIGNAL",
            "-Werror-WIDTH",
            (sim_dir / "qualification_dut.sv").string(),
            "input.sv",
            (sim_dir / "qual_sim_main.cpp").string(),
            (sim_dir / "exchange.cpp").string(),
            "-CFLAGS",
            "-std=c++20 -O2 -I" + sim_dir.string(),
            "-o",
            "qual_match",
        };

        const ProcResult build = run_process(build_args, workdir.path(),
                                             sim_build_limits);
        series.build_log = build.output;
        if (!build.limit_reason.empty()) {
            series.build_ok = false;
            series.build_log =
                "build resource limit: " + build.limit_reason + "\n" + build.output;
            return series;
        }
        if (build.exitcode != 0) {
            series.build_ok = false;
            return series;
        }
        series.build_ok = true;

        const fs::path executable = workdir.path() / "obj_dir" / "qual_match";
        for (const std::uint64_t seed : seeds) {
            for (int r = 0; r < repeat; ++r) {
                series.runs.push_back(
                    run_built_sim(executable, workdir.path(), ticks, seed)
                );
            }
        }
        return series;
    } catch (const std::exception& e) {
        series.build_ok = false;
        series.build_log += std::string{"exception: "} + e.what();
        return series;
    }
}

MatchResult run_qual_match(
    const fs::path& src_file,
    const MatchCfg& cfg
) {
    const MatchSeries series =
        run_qual_match_series(src_file, cfg.ticks, {cfg.seed}, 1);

    if (!series.build_ok) {
        MatchResult result;
        result.reason = "Verilator simulation build failed";
        result.log = series.build_log;
        return result;
    }
    if (series.runs.empty()) {
        MatchResult result;
        result.reason = "internal error: no run produced";
        return result;
    }
    return series.runs.front();
}
} // namespace rtlquery
