#include "simdir.hpp"

#include <cstdlib>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace rtlquery {
namespace {
bool looks_like_sim_dir(const fs::path& dir) {
    std::error_code ec;
    return fs::is_regular_file(dir / "qualification_dut.sv", ec) &&
           fs::is_regular_file(dir / "qual_sim_main.cpp", ec) &&
           fs::is_regular_file(dir / "exchange.cpp", ec);
}

fs::path exe_relative_share() {
    std::error_code ec;
    const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (ec) {
        return {};
    }
    return exe.parent_path().parent_path() / "share" / "rtlquery" / "sim";
}
} // namespace

fs::path resolve_sim_dir() {
    if (const char* env = std::getenv("RTLQUERY_SIM_DIR")) {
        const fs::path dir{env};
        if (looks_like_sim_dir(dir)) {
            return dir;
        }
        throw std::runtime_error{
            "RTLQUERY_SIM_DIR is set but does not contain the simulator "
            "sources: " + dir.string()};
    }

    if (const fs::path installed = exe_relative_share();
        !installed.empty() && looks_like_sim_dir(installed)) {
        return installed;
    }

#ifdef RTLQUERY_SIM_DIR
    if (const fs::path dev{RTLQUERY_SIM_DIR}; looks_like_sim_dir(dev)) {
        return dev;
    }
#endif

    throw std::runtime_error{
        "could not locate simulator sources; set RTLQUERY_SIM_DIR or install "
        "share/rtlquery/sim next to the binary"};
}
} // namespace rtlquery
