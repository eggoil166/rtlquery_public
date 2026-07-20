#include "arena_match.hpp"
#include "fnameval.hpp"
#include "qual.hpp"
#include "qualmatch.hpp"
#include "toolchecks.hpp"

#include <map>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct CliOptions {
    fs::path directory;
    bool queue_qualify = false;
    bool custom_profile = false;
    bool min_positive_set = false;
    bool seeds_set_explicitly = false;
    rtlquery::QualProfile profile = rtlquery::practice_profile();
    std::optional<fs::path> seeds_file;
};

// DEV HELPER -- DO NOT USE
struct MatchModeOptions {
    fs::path src_file;
    int ticks = 10'000;
    std::vector<std::uint64_t> seeds{1};
    int repeat = 1;
    bool show_log = false;
};

void print_usage(std::string_view prog) {
    std::cerr
        << "usage:\n"
        << "  " << prog << " <directory> [options]\n"
        << "  " << prog << " --match <file.sv> [options]\n"
        << "  " << prog << " --arena <qualified_dir> [options]\n\n"
        << "arena options (head-to-head service):\n"
        << "  the directory must hold exactly 2-8 qualified agents; they run as\n"
        << "  one match. A larger field is rejected, not split into brackets.\n"
        << "  --ticks <n>              simulation ticks per run\n"
        << "  --seed <n> | --seeds <l> seed or seed list/range\n"
        << "  --seeds-file <path>      file with a seed list\n"
        << "  every seed must complete; a partial run is not ranked\n\n"
        << "directory options:\n"
        << "  --queue-qualify          qualify static-passing files against the\n"
        << "                           qual-v1 profile (multi-seed, calibrated\n"
        << "                           thresholds). Official runs supply hidden\n"
        << "                           seeds via RTLQ_QUAL_SEEDS or --seeds-file;\n"
        << "                           otherwise the published practice seeds run.\n"
        << "  --seeds-file <path>      file with the official seed list\n"
        << "  --workers <n>            qualification worker count, default 1\n"
        << "  custom-profile overrides (switch the run away from qual-v1):\n"
        << "  --target-pnl <value>     required median PnL (strictly above)\n"
        << "  --ticks <n>              simulation ticks\n"
        << "  --seed <n> | --seeds <l> seed or seed list\n"
        << "  --min-fills <n>          minimum median fills\n"
        << "  --max-rejects <n>        maximum median rejects\n"
        << "  --min-positive <n>       minimum profitable seeds (0 = off)\n"
        << "  --help                   print this message\n\n"
        << "match options (single-file development mode):\n"
        << "  --ticks <n>              simulation ticks, default 10000\n"
        << "  --seed <n>               single seed to run\n"
        << "  --seeds <a,b,c|a..b>     seed list or inclusive range\n"
        << "  --repeat <n>             runs per seed (determinism check), default 1\n"
        << "  --show-log               print each child's full output\n";
}

std::vector<std::uint64_t> parse_seed_list(const std::string& text) {
    std::vector<std::uint64_t> seeds;
    const std::size_t range = text.find("..");
    if (range != std::string::npos) {
        const std::uint64_t first = std::stoull(text.substr(0, range));
        const std::uint64_t last = std::stoull(text.substr(range + 2));
        if (last < first || last - first > 10'000) {
            throw std::runtime_error{"bad seed range: " + text};
        }
        for (std::uint64_t s = first; s <= last; ++s) {
            seeds.push_back(s);
        }
        return seeds;
    }
    std::istringstream stream{text};
    std::string item;
    while (std::getline(stream, item, ',')) {
        if (!item.empty()) {
            seeds.push_back(std::stoull(item));
        }
    }
    if (seeds.empty()) {
        throw std::runtime_error{"empty seed list"};
    }
    return seeds;
}

// seed file schema:
// whitespace separated, with '#' denoting a comment line
std::vector<std::uint64_t> read_seeds_file(const fs::path& path) {
    std::ifstream in{path};
    if (!in) {
        throw std::runtime_error{"could not read seeds file: " + path.string()};
    }
    std::string collected;
    std::string line;
    while (std::getline(in, line)) {
        if (const std::size_t hash = line.find('#'); hash != std::string::npos) {
            line.erase(hash);
        }
        std::replace(line.begin(), line.end(), ' ', ',');
        std::replace(line.begin(), line.end(), '\t', ',');
        if (!collected.empty()) {
            collected += ',';
        }
        collected += line;
    }
    try {
        return parse_seed_list(collected);
    } catch (const std::exception&) {
        throw std::runtime_error{"seeds file contained no seeds: " + path.string()};
    }
}

std::optional<MatchModeOptions> parse_match_cli(int argc, char** argv) {
    if (argc < 3) {
        return std::nullopt;
    }
    MatchModeOptions opts;
    opts.src_file = fs::path{argv[2]};

    for (int i = 3; i < argc; ++i) {
        const std::string arg = argv[i];
        auto require_value = [&](std::string_view flag) -> std::string {
            if (i + 1 >= argc) {
                throw std::runtime_error{
                    "missing value for " + std::string{flag}
                };
            }
            return argv[++i];
        };

        if (arg == "--ticks") {
            opts.ticks = std::stoi(require_value(arg));
        } else if (arg == "--seed") {
            opts.seeds = {std::stoull(require_value(arg))};
        } else if (arg == "--seeds") {
            opts.seeds = parse_seed_list(require_value(arg));
        } else if (arg == "--repeat") {
            opts.repeat = std::stoi(require_value(arg));
        } else if (arg == "--show-log") {
            opts.show_log = true;
        } else {
            throw std::runtime_error{"unknown match option: " + arg};
        }
    }
    if (opts.ticks <= 0 || opts.repeat <= 0) {
        throw std::runtime_error{"ticks and repeat must be positive"};
    }
    return opts;
}

int run_match_mode(const MatchModeOptions& opts) {
    if (!fs::is_regular_file(opts.src_file)) {
        std::cerr << "error: not a regular file: " << opts.src_file << "\n";
        return 2;
    }

    const rtlquery::MatchSeries series = rtlquery::run_qual_match_series(
        opts.src_file, opts.ticks, opts.seeds, opts.repeat
    );

    if (!series.build_ok) {
        std::cerr << "error: simulator build failed\n" << series.build_log;
        return 1;
    }

    bool any_failed = false;
    bool determinism_ok = true;
    std::vector<double> pnls;
    std::vector<int> fills;
    int positive = 0;

    for (std::size_t s = 0; s < opts.seeds.size(); ++s) {
        std::optional<std::uint64_t> first_hash;
        for (int r = 0; r < opts.repeat; ++r) {
            const rtlquery::MatchResult& run =
                series.runs[s * static_cast<std::size_t>(opts.repeat) +
                            static_cast<std::size_t>(r)];

            if (!run.completed) {
                any_failed = true;
                std::cout << "seed " << opts.seeds[s]
                          << " run " << r
                          << " FAILED: " << run.reason << "\n";
                if (!run.log.empty()) {
                    std::cout << run.log << "\n";
                }
                continue;
            }

            std::cout << "seed=" << opts.seeds[s]
                      << " run=" << r
                      << " pnl=" << run.pnl
                      << " fills=" << run.fills
                      << " rejects=" << run.rejects
                      << " cancels=" << run.cancels
                      << " inv=" << run.inventory
                      << " cash=" << run.cash
                      << " hash=" << std::hex << run.trade_hash
                      << std::dec << "\n";

            if (opts.show_log) {
                std::cout << run.log << "\n";
            }

            if (r == 0) {
                first_hash = run.trade_hash;
                pnls.push_back(run.pnl);
                fills.push_back(run.fills);
                if (run.pnl > 0) {
                    ++positive;
                }
            } else if (first_hash.has_value() &&
                       run.trade_hash != *first_hash) {
                determinism_ok = false;
                std::cout << "  DETERMINISM MISMATCH on seed "
                          << opts.seeds[s] << "\n";
            }
        }
    }

    if (!pnls.empty()) {
        std::vector<double> sorted = pnls;
        std::sort(sorted.begin(), sorted.end());
        const double median = sorted[sorted.size() / 2];
        double mean = 0.0;
        for (double v : pnls) {
            mean += v;
        }
        mean /= static_cast<double>(pnls.size());

        std::vector<int> sorted_fills = fills;
        std::sort(sorted_fills.begin(), sorted_fills.end());

        std::cout << "\nsummary over " << pnls.size() << " seed(s):"
                  << " median_pnl=" << median
                  << " mean_pnl=" << mean
                  << " positive=" << positive << "/" << pnls.size()
                  << " median_fills=" << sorted_fills[sorted_fills.size() / 2]
                  << "\n";
    }

    if (opts.repeat > 1) {
        std::cout << "determinism: "
                  << (determinism_ok ? "OK" : "MISMATCH") << "\n";
    }

    return (any_failed || !determinism_ok) ? 1 : 0;
}



/*

ARENA SECTION: SEPARATE MODE FROM FIRST SECTION

*/

bool is_regular_nonsymlink_file(const fs::directory_entry& entry, std::string& reason);

/* 
after testing, it was discovered that a minimum of 4.5k ticks were needed to create
a distinction between strategies that was not purely luck based. however, since it is 
useful to test with small ticks for process success, it remains a WARNING and not ERROR
*/
constexpr int arena_min_ticks = 4'500;

// CLI enforces this rule as well so bad directory is stopped before verilator
// however this rule is also enforced in run_arena_match
constexpr std::size_t arena_min_agents = 2;
constexpr std::size_t arena_max_agents = 8;

struct ArenaOptions {
    fs::path directory;
    int ticks = 10'000;
    // non-representative for a good test set, PLEASE supply seeds in the call
    std::vector<std::uint64_t> seeds{1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
};

std::optional<ArenaOptions> parse_arena_cli(int argc, char** argv) {
    if (argc < 3) {
        return std::nullopt;
    }
    ArenaOptions opts;
    opts.directory = fs::path{argv[2]};
    for (int i = 3; i < argc; ++i) {
        const std::string arg = argv[i];
        auto require_value = [&](std::string_view flag) -> std::string {
            if (i + 1 >= argc) {
                throw std::runtime_error{"missing value for " + std::string{flag}};
            }
            return argv[++i];
        };
        if (arg == "--ticks") {
            opts.ticks = std::stoi(require_value(arg));
        } else if (arg == "--seed") {
            opts.seeds = {std::stoull(require_value(arg))};
        } else if (arg == "--seeds") {
            opts.seeds = parse_seed_list(require_value(arg));
        } else if (arg == "--seeds-file") {
            opts.seeds = read_seeds_file(fs::path{require_value(arg)});
        } else if (arg == "--help" || arg == "-h") {
            return std::nullopt;
        } else {
            throw std::runtime_error{"unknown arena option: " + arg};
        }
    }
    if (opts.ticks <= 0) {
        throw std::runtime_error{"ticks must be positive"};
    }
    if (opts.seeds.empty()) {
        throw std::runtime_error{"arena needs at least one seed"};
    }
    return opts;
}

int run_arena_mode(const ArenaOptions& opts) {
    if (!fs::is_directory(opts.directory)) {
        std::cerr << "error: not a directory: " << opts.directory << "\n";
        return 2;
    }
    std::vector<fs::path> agents;
    for (const fs::directory_entry& entry : fs::directory_iterator(opts.directory)) {
        std::string reason;
        if (!is_regular_nonsymlink_file(entry, reason)) continue;
        if (entry.path().extension() != ".sv") continue;
        agents.push_back(entry.path());
    }
    std::sort(agents.begin(), agents.end());

    if (agents.size() < arena_min_agents || agents.size() > arena_max_agents) {
        std::cerr << "error: arena needs " << arena_min_agents << "-"
                  << arena_max_agents << " qualified agents in "
                  << opts.directory << ", found " << agents.size() << "\n";
        return 2;
    }
    const std::size_t M = agents.size();

    std::cout << "Arena: " << M << " agents, " << opts.ticks << " ticks, "
              << opts.seeds.size() << " seeds, 1 match\n";
    if (opts.ticks < arena_min_ticks) {
        std::cout << "warning: --ticks " << opts.ticks << " is below "
                  << arena_min_ticks
                  << "; a match this short samples only part of the regime "
                     "deck, so many seeds never see the regimes that reward "
                     "reading the signal. Rankings are largely regime luck. "
                     "Use --ticks " << arena_min_ticks << " or more to score.\n";
    }

    const rtlquery::ArenaSeries series =
        rtlquery::run_arena_match(agents, opts.ticks, opts.seeds);
    if (!series.build_ok) {
        std::cerr << "error: arena build failed\n" << series.build_log << "\n";
        return 1;
    }

    std::size_t failed = 0;
    for (const rtlquery::ArenaSeedResult& sr : series.seeds) {
        if (!sr.completed) {
            std::cerr << "  seed " << sr.seed << " FAILED: " << sr.reason << "\n";
            ++failed;
        }
    }
    if (series.seeds.size() != opts.seeds.size()) {
        std::cerr << "error: arena produced " << series.seeds.size()
                  << " seed results for " << opts.seeds.size()
                  << " requested seeds\n";
        return 1;
    }
    if (failed != 0) {
        std::cerr << "error: " << failed << " of " << opts.seeds.size()
                  << " seeds did not complete; refusing to rank on partial "
                     "results\n";
        return 1;
    }

    // computing a ranking for those taking part in the arena
    const std::size_t scored = series.seeds.size();
    std::vector<double> frac_sum(M, 0.0);
    std::vector<int> wins(M, 0);
    std::vector<std::vector<long long>> pnls(M);

    for (const rtlquery::ArenaSeedResult& sr : series.seeds) {
        // ranking is only by pnl but debug exposes more data to explain
        if (std::getenv("RTLQ_ARENA_DEBUG") != nullptr) {
            for (std::size_t i = 0; i < M; ++i) {
                const rtlquery::ArenaAgentResult& a = sr.agents[i];
                std::cout << "  [debug] seed " << sr.seed << " seat " << i
                          << " " << agents[i].filename().string()
                          << ": pnl=" << a.pnl
                          << " fills=" << a.fills << " cash=" << a.cash
                          << " inv=" << a.inventory
                          << " max_abs_inv=" << a.max_abs_inventory
                          << " rejects=" << a.rejects
                          << " cancels=" << a.cancels << "\n";
            }
            if (!sr.log.empty()) std::cout << sr.log;
        }
        
        // ties are treated with average-rank algorithm
        std::vector<std::size_t> order(M);
        for (std::size_t i = 0; i < M; ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return sr.agents[a].pnl > sr.agents[b].pnl;
        });
        std::size_t i = 0;
        while (i < M) {
            std::size_t j = i + 1;
            while (j < M && sr.agents[order[j]].pnl == sr.agents[order[i]].pnl) ++j;
            const double avg_rank = (static_cast<double>(i + 1) + static_cast<double>(j)) / 2.0;
            const double frac = (avg_rank - 1.0) / (static_cast<double>(M) - 1.0);
            // accumulating normalized ranks
            for (std::size_t k = i; k < j; ++k) {
                frac_sum[order[k]] += frac;
                pnls[order[k]].push_back(sr.agents[order[k]].pnl);
            }
            i = j;
        }
        const long long top = sr.agents[order[0]].pnl;
        // accumulate wins (all in top same-pnl bracket win)
        for (std::size_t k = 0; k < M && sr.agents[order[k]].pnl == top; ++k) {
            wins[order[k]] += 1;
        }
    }

    // finally, sort by average normalized rank
    const double denom = static_cast<double>(scored);
    std::vector<std::size_t> final_order(M);
    for (std::size_t i = 0; i < M; ++i) final_order[i] = i;
    std::sort(final_order.begin(), final_order.end(), [&](std::size_t a, std::size_t b) {
        return frac_sum[a] / denom < frac_sum[b] / denom;
    });

    std::cout << "\nHead-to-head ranking:\n";
    std::cout << "  #  agent                             rank_frac  win%  "
                 "median_pnl  mean_pnl\n";
    int place = 1;
    for (std::size_t idx : final_order) {
        std::vector<long long> sorted = pnls[idx];
        std::sort(sorted.begin(), sorted.end());
        const long long med = sorted[sorted.size() / 2];
        double mean = 0.0;
        for (long long v : sorted) mean += static_cast<double>(v);
        mean /= static_cast<double>(sorted.size());
        std::cout << "  " << std::setw(2) << place++ << " "
                  << std::left << std::setw(32)
                  << agents[idx].filename().string() << std::right
                  << "  " << std::setw(8) << std::fixed << std::setprecision(3)
                  << frac_sum[idx] / denom
                  << "  " << std::setw(4) << std::fixed << std::setprecision(0)
                  << 100.0 * wins[idx] / denom
                  << "  " << std::setw(10) << med
                  << "  " << std::setw(8) << std::fixed << std::setprecision(0) << mean
                  << "\n";
    }
    return 0;
}

std::optional<CliOptions> parse_cli(int argc, char** argv) {
    if (argc < 2) {
        return std::nullopt;
    }

    const std::string first = argv[1];

    if (first == "--help" || first == "-h") {
        return std::nullopt;
    }

    CliOptions opts;
    opts.directory = fs::path{argv[1]};

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];

        auto require_value = [&](std::string_view flag) -> std::string {
            if (i + 1 >= argc) {
                throw std::runtime_error{
                    "missing value for " + std::string{flag}
                };
            }

            return argv[++i];
        };

        if (arg == "--queue-qualify") {
            opts.queue_qualify = true;
        } else if (arg == "--seeds-file") {
            opts.seeds_file = fs::path{require_value(arg)};
        } else if (arg == "--workers") {
            opts.profile.workers =
                static_cast<std::size_t>(std::stoull(require_value(arg)));
        } else if (arg == "--target-pnl") {
            opts.profile.min_median_pnl = std::stod(require_value(arg));
            opts.custom_profile = true;
        } else if (arg == "--ticks") {
            opts.profile.ticks = std::stoi(require_value(arg));
            opts.custom_profile = true;
        } else if (arg == "--seed") {
            opts.profile.seeds = {std::stoull(require_value(arg))};
            opts.custom_profile = true;
            opts.seeds_set_explicitly = true;
        } else if (arg == "--seeds") {
            opts.profile.seeds = parse_seed_list(require_value(arg));
            opts.custom_profile = true;
            opts.seeds_set_explicitly = true;
        } else if (arg == "--min-fills") {
            opts.profile.min_median_fills = std::stoi(require_value(arg));
            opts.custom_profile = true;
        } else if (arg == "--max-rejects") {
            opts.profile.max_median_rejects = std::stoi(require_value(arg));
            opts.custom_profile = true;
        } else if (arg == "--min-positive") {
            opts.profile.min_positive_seeds = std::stoi(require_value(arg));
            opts.custom_profile = true;
            opts.min_positive_set = true;
        } else if (arg == "--help" || arg == "-h") {
            return std::nullopt;
        } else {
            throw std::runtime_error{"unknown option: " + arg};
        }
    }

    if (opts.custom_profile) {
        opts.profile.version = "custom (not qual-v1)";
        if (!opts.min_positive_set) {
            opts.profile.min_positive_seeds = 0;
        }
    }

    if (opts.seeds_set_explicitly && opts.seeds_file.has_value()) {
        throw std::runtime_error{
            "conflicting seed sources: pass --seeds/--seed or --seeds-file, "
            "not both"};
    }
    if (!opts.seeds_set_explicitly) {
        if (opts.seeds_file.has_value()) {
            opts.profile.seeds = read_seeds_file(*opts.seeds_file);
            opts.profile.version += " (official seeds)";
        } else if (const char* env = std::getenv("RTLQ_QUAL_SEEDS")) {
            opts.profile.seeds = parse_seed_list(env);
            opts.profile.version += " (official seeds)";
        } else {
            opts.profile.version += " (practice seeds)";
        }
    }

    return opts;
}

void print_tool_log(std::string_view tool_name, const std::string& log) {
    if (log.empty()) {
        return;
    }

    std::cout << "----- " << tool_name << " log -----\n";
    std::cout << log;
    std::cout << "---------------------\n";
}

bool is_regular_nonsymlink_file(const fs::directory_entry& entry, std::string& reason) {
    std::error_code ec;
    const fs::file_status status = entry.symlink_status(ec);

    if (ec) {
        reason = "could not read file status: " + ec.message();
        return false;
    }

    if (fs::is_symlink(status)) {
        reason = "symlink not allowed";
        return false;
    }

    if (!fs::is_regular_file(status)) {
        reason = "not a regular file";
        return false;
    }

    return true;
}

int run(const CliOptions& opts) {
    const fs::path& dir = opts.directory;

    if (!fs::exists(dir)) {
        std::cerr << "error: dir not exist: " << dir << "\n";
        return 2;
    }

    if (!fs::is_directory(dir)) {
        std::cerr << "error: path is not dir: " << dir << "\n";
        return 2;
    }

    int okct = 0;
    int badct = 0;
    int queuedct = 0;

    rtlquery::QualQueue qualification_queue{opts.profile};

    for (const fs::directory_entry& entry : fs::directory_iterator(dir)) {
        const fs::path path = entry.path();
        const std::string filename = path.filename().string();

        std::string file_reason;

        if (!is_regular_nonsymlink_file(entry, file_reason)) {
            ++badct;
            std::cout << "[BAD] " << filename << " -- " << file_reason << "\n";
            continue;
        }

        const rtlquery::FNameCheck fname_check = rtlquery::validate_fname(path);

        if (!fname_check.ok) {
            ++badct;
            std::cout << "[BAD] " << filename << " -- " << fname_check.reason << "\n";
            continue;
        }

        const rtlquery::ToolCheck static_check = rtlquery::run_static_checks(path);

        if (!static_check.ok) {
            ++badct;
            std::cout << "[BAD] " << filename << " -- " << static_check.reason << "\n";
            print_tool_log("static checks", static_check.log);
            continue;
        }

        const rtlquery::ToolCheck verilator_check = rtlquery::run_verilator(path);

        if (!verilator_check.ok) {
            ++badct;
            std::cout << "[BAD] " << filename << " -- " << verilator_check.reason << "\n";
            print_tool_log("verilator", verilator_check.log);
            continue;
        }

        const rtlquery::ToolCheck iface_check = rtlquery::run_interface_lint(path);

        if (!iface_check.ok) {
            ++badct;
            std::cout << "[BAD] " << filename << " -- " << iface_check.reason << "\n";
            print_tool_log("interface lint", iface_check.log);
            continue;
        }

        const rtlquery::ToolCheck yosys_check = rtlquery::run_yosys(path);

        if (!yosys_check.ok) {
            ++badct;
            std::cout << "[BAD] " << filename << " -- " << yosys_check.reason << "\n";
            print_tool_log("yosys", yosys_check.log);
            continue;
        }

        if (opts.queue_qualify) {
            ++queuedct;
            qualification_queue.enqueue(path);
            std::cout << "[QUEUED] " << filename << " -- static gates passed\n";
        } else {
            ++okct;
            std::cout << "[OK] " << filename << "\n";
        }
    }

    if (opts.queue_qualify) {
        const rtlquery::QualProfile& profile = qualification_queue.profile();
        std::cout << "\nQualification profile: " << profile.version << "\n"
                  << "  seeds=" << profile.seeds.size()
                  << " ticks=" << profile.ticks
                  << " workers=" << profile.workers << "\n"
                  << "  thresholds: median_pnl>" << profile.min_median_pnl
                  << " median_fills>=" << profile.min_median_fills
                  << " median_rejects<=" << profile.max_median_rejects
                  << " positive_seeds>=" << profile.min_positive_seeds
                  << "\n\n";

        const std::vector<rtlquery::QualResult> results = qualification_queue.run_all();

        for (const rtlquery::QualResult& result : results) {
            const std::string filename = result.src_file.filename().string();
            std::ostringstream metrics;
            metrics << " median_pnl=" << std::fixed << std::setprecision(0)
                    << result.median_pnl
                    << " positive=" << result.positive_seeds
                    << "/" << result.seeds.size()
                    << " median_fills=" << result.median_fills
                    << " median_rejects=" << result.median_rejects
                    << " peak_inv=" << result.peak_abs_inventory;

            if (result.ok) {
                ++okct;
                std::cout << "[OK] " << filename
                          << " -- qualification passed" << metrics.str() << "\n";
            } else if (result.infrastructure_failure) {
                ++badct;
                std::cout << "[BAD] " << filename
                          << " -- infrastructure failure: " << result.reason << "\n";
                print_tool_log("diagnostics", result.detail);
            } else {
                ++badct;
                std::cout << "[BAD] " << filename
                          << " -- qualification failed: " << result.reason
                          << metrics.str() << "\n";
                for (const rtlquery::SeedOutcome& seed : result.seeds) {
                    std::cout << "      seed " << seed.seed
                              << ": pnl=" << seed.pnl
                              << " fills=" << seed.fills
                              << " rejects=" << seed.rejects
                              << " peak_inv=" << seed.max_abs_inventory
                              << "\n";
                }
            }
        }
    }

    std::cout << "\nSummary\n";
    std::cout << "\tOK:\t" << okct << "\n";
    std::cout << "\tBAD:\t" << badct << "\n";

    if (opts.queue_qualify) {
        std::cout << "\tQUEUED:\t" << queuedct << "\n";
    }

    return badct == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc >= 2 && std::string_view{argv[1]} == "--match") {
            const std::optional<MatchModeOptions> match_opts =
                parse_match_cli(argc, argv);
            if (!match_opts.has_value()) {
                print_usage(argv[0]);
                return 2;
            }
            return run_match_mode(*match_opts);
        }

        if (argc >= 2 && std::string_view{argv[1]} == "--arena") {
            const std::optional<ArenaOptions> arena_opts =
                parse_arena_cli(argc, argv);
            if (!arena_opts.has_value()) {
                print_usage(argv[0]);
                return 2;
            }
            return run_arena_mode(*arena_opts);
        }

        const std::optional<CliOptions> opts = parse_cli(argc, argv);

        if (!opts.has_value()) {
            print_usage(argv[0]);
            return 2;
        }

        return run(*opts);
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        print_usage(argv[0]);
        return 2;
    }
}