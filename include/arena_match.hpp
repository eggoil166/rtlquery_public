#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace rtlquery {

struct ArenaAgentResult {
    long long pnl = 0;
    int fills = 0;
    int rejects = 0;
    int cancels = 0;
    int inventory = 0;
    int max_abs_inventory = 0;
    long long cash = 0;
};

struct ArenaSeedResult {
    std::uint64_t seed = 0;
    bool completed = false;
    std::string reason;
    std::vector<ArenaAgentResult> agents;
    std::uint64_t hash = 0;
    std::string log;
};

struct ArenaSeries {
    bool build_ok = false;
    std::string build_log;
    int n_agents = 0;
    std::vector<ArenaSeedResult> seeds;
};

ArenaSeries run_arena_match(
    const std::vector<std::filesystem::path>& agents,
    int ticks,
    const std::vector<std::uint64_t>& seeds
);

} // namespace rtlquery
