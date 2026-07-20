#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace rtlquery {
struct QualProfile {
    std::string version = "qual-v1";
    int ticks = 10'000;
    std::vector<std::uint64_t> seeds{};

    // calibrated against many tests, intentionally difficult but achievable with some work
    // signal usage is pretty much necessary, it's very difficult to achieve without 
        // some knowledge of future price even if incomplete
    // signal is also intentionally de-oracled (low correlation with future price move)
    double min_median_pnl = 1'000.0; // strictly above
    int min_median_fills = 50; // at least
    int max_median_rejects = 2'000; // at most
    int min_positive_seeds = 8; // at least

    std::size_t workers = 1;
};

// published seeds for practice runs, actual evaluation runs on more, different seeds
QualProfile practice_profile();

struct SeedOutcome {
    std::uint64_t seed = 0;
    long long pnl = 0;
    int fills = 0;
    int rejects = 0;
    int inventory = 0;
    int max_abs_inventory = 0;
};

struct QualResult {
    std::filesystem::path src_file;
    bool ok = false;
    bool infrastructure_failure = false;

    std::string profile_version;
    std::vector<SeedOutcome> seeds;

    double median_pnl = 0.0;
    int median_fills = 0;
    int median_rejects = 0;
    int positive_seeds = 0;
    int peak_abs_inventory = 0;

    std::string reason;
    // failure journal
    std::string detail;
};

class QualQueue {
public:
    explicit QualQueue(QualProfile profile);
    void enqueue(std::filesystem::path src_file);
    [[nodiscard]]
    std::vector<QualResult> run_all();

    [[nodiscard]]
    const QualProfile& profile() const { return profile_; }

private:
    QualProfile profile_;
    std::vector<std::filesystem::path> jobs_;

    [[nodiscard]]
    QualResult run_one(const std::filesystem::path& src_file) const;
};
}
