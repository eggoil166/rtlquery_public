#include "qual.hpp"
#include "qualmatch.hpp"
#include <algorithm>
#include <atomic>
#include <sstream>
#include <thread>

namespace rtlquery {
namespace {
std::string log_tail(const std::string& log, std::size_t max_lines = 30,
                     std::size_t max_bytes = 4'096) {
    if (log.empty()) {
        return {};
    }
    std::size_t start = log.size();
    std::size_t lines = 0;
    while (start > 0 && lines < max_lines && log.size() - start < max_bytes) {
        --start;
        if (log[start] == '\n') {
            ++lines;
        }
    }
    if (start > 0) {
        return "[...truncated...]\n" + log.substr(start + 1);
    }
    return log;
}

long long median_of(std::vector<long long> values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}
} // namespace

QualProfile practice_profile() {
    QualProfile profile;
    profile.version = "qual-v1";
    // after testing, this is a small set representative of the random market states
    // i.e. median pnl is close to expected from the many-seed average
    profile.seeds = {8'004, 8'006, 8'008, 8'018, 8'026,
                     8'029, 8'032, 8'034, 8'041, 8'045,
                     8'055, 8'066, 8'085, 8'086, 8'097};
    return profile;
}

QualQueue::QualQueue(QualProfile profile) : profile_{std::move(profile)} {}

void QualQueue::enqueue(std::filesystem::path src_file) {
    jobs_.push_back(std::move(src_file));
}

std::vector<QualResult> QualQueue::run_all() {
    std::vector<QualResult> results(jobs_.size());
    if (jobs_.empty()) {
        return results;
    }
    const std::size_t worker_count =
        std::max<std::size_t>(
            1,
            std::min<std::size_t>(profile_.workers, jobs_.size())
        );

    std::atomic<std::size_t> next_job{0};

    {
        std::vector<std::jthread> workers;
        workers.reserve(worker_count);

        for (std::size_t worker = 0; worker < worker_count; ++worker) {
            workers.emplace_back([&] {
                while (true) {
                    const std::size_t idx = next_job.fetch_add(1);
                    if (idx >= jobs_.size()) {
                        break;
                    }
                    results[idx] = run_one(jobs_[idx]);
                }
            });
        }
    }
    return results;
}

QualResult QualQueue::run_one(
    const std::filesystem::path& src_file
) const {
    QualResult result;
    result.src_file = src_file;
    result.profile_version = profile_.version;

    if (profile_.ticks <= 0 || profile_.seeds.empty()) {
        result.infrastructure_failure = true;
        result.reason = "invalid qualification profile (no seeds or ticks)";
        return result;
    }

    const MatchSeries series = run_qual_match_series(
        src_file, profile_.ticks, profile_.seeds, 1
    );

    if (!series.build_ok) {
        result.infrastructure_failure = true;
        result.reason = "simulator build failed";
        result.detail = log_tail(series.build_log);
        return result;
    }

    std::vector<long long> pnls;
    std::vector<long long> fills;
    std::vector<long long> rejects;
    for (const MatchResult& run : series.runs) {
        if (!run.completed) {
            result.infrastructure_failure = true;
            result.reason = "simulation failed on seed " +
                std::to_string(run.seed) + ": " + run.reason;
            result.detail = log_tail(run.log);
            return result;
        }
        SeedOutcome outcome;
        outcome.seed = run.seed;
        outcome.pnl = static_cast<long long>(run.pnl);
        outcome.fills = run.fills;
        outcome.rejects = run.rejects;
        outcome.inventory = run.inventory;
        outcome.max_abs_inventory = run.max_abs_inventory;
        result.seeds.push_back(outcome);

        pnls.push_back(outcome.pnl);
        fills.push_back(outcome.fills);
        rejects.push_back(outcome.rejects);
        if (outcome.pnl > 0) {
            ++result.positive_seeds;
        }
        result.peak_abs_inventory =
            std::max(result.peak_abs_inventory, outcome.max_abs_inventory);
    }

    result.median_pnl = static_cast<double>(median_of(pnls));
    result.median_fills = static_cast<int>(median_of(fills));
    result.median_rejects = static_cast<int>(median_of(rejects));

    // warned in order of badness
    std::ostringstream why;
    if (result.median_fills < profile_.min_median_fills) {
        why << "not enough activity: median fills " << result.median_fills
            << " < required " << profile_.min_median_fills;
    } else if (result.median_rejects > profile_.max_median_rejects) {
        why << "too many rejected orders: median rejects "
            << result.median_rejects << " > allowed "
            << profile_.max_median_rejects
            << " (handle Reject events instead of resubmitting every cycle)";
    } else if (!(result.median_pnl > profile_.min_median_pnl)) {
        why << "pnl below the bar: median pnl " << result.median_pnl
            << " <= required " << profile_.min_median_pnl;
    } else if (profile_.min_positive_seeds > 0 &&
               result.positive_seeds < profile_.min_positive_seeds) {
        why << "not consistent enough: profitable on " << result.positive_seeds
            << "/" << result.seeds.size() << " seeds, required "
            << profile_.min_positive_seeds;
    }

    result.reason = why.str();
    result.ok = result.reason.empty();
    return result;
}
} // namespace rtlquery
