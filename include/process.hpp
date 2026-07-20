#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace rtlquery {
struct ProcLimits {
    int wall_sec = 600;
    int cpu_sec = 600;
    long max_output_bytes = 16L * 1024 * 1024;
    long max_address_space_mb = 8'192;
};

struct ProcResult {
    int exitcode;
    std::string output;
    std::string limit_reason;
};

ProcResult run_process(
    const std::vector<std::string>& args,
    const std::filesystem::path& cwd
);

ProcResult run_process(
    const std::vector<std::string>& args,
    const std::filesystem::path& cwd,
    const ProcLimits& limits
);
} // namespace rtlquery
