#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace rtlquery {
struct MatchCfg {
    int ticks = 10'000;
    std::uint64_t seed = 1;
};

struct MatchResult {
    bool completed = false;
    double pnl = 0.0;
    int fills = 0;
    int rejects = 0;
    int cancels = 0;
    int inventory = 0;
    int max_abs_inventory = 0;
    unsigned final_fair = 0;
    std::int64_t cash = 0;
    std::uint64_t trade_hash = 0;
    std::uint64_t seed = 0;
    std::string reason;
    std::string log;
};

struct MatchSeries {
    bool build_ok = false;
    std::string build_log;
    std::vector<MatchResult> runs;
};

MatchResult run_qual_match(
    const std::filesystem::path& src_file,
    const MatchCfg& cfg
);

MatchSeries run_qual_match_series(
    const std::filesystem::path& src_file,
    int ticks,
    const std::vector<std::uint64_t>& seeds,
    int repeat
);
}
