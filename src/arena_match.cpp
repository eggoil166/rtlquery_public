#include "arena_match.hpp"
#include "process.hpp"
#include "simdir.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
std::atomic<int> arena_tmp_counter{0};

fs::path make_tmp_dir(std::string_view prefix) {
    const fs::path base = fs::temp_directory_path();
    for (int attempt = 0; attempt < 1'000; ++attempt) {
        const fs::path candidate = base / (
            std::string{prefix} + "-" + std::to_string(getpid()) + "-" +
            std::to_string(arena_tmp_counter.fetch_add(1)));
        std::error_code ec;
        if (fs::create_directory(candidate, ec)) {
            return candidate;
        }
    }
    throw std::runtime_error{"failed to create arena tmp dir"};
}

class TempDirGuard {
public:
    explicit TempDirGuard(fs::path path) : path_{std::move(path)} {}
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;
    [[nodiscard]] const fs::path& path() const { return path_; }
private:
    fs::path path_;
};

std::string trim(std::string s) {
    const auto not_space = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

std::optional<fs::path> verilator_root(const fs::path& workdir) {
    if (const char* env = std::getenv("VERILATOR_ROOT")) {
        if (fs::is_directory(fs::path{env} / "include")) {
            return fs::path{env};
        }
    }
    const ProcResult r = run_process({"verilator", "--getenv", "VERILATOR_ROOT"},
                                     workdir, ProcLimits{30, 30, 1L << 20, 512});
    if (r.exitcode == 0) {
        const fs::path root = trim(r.output);
        if (!root.empty() && fs::is_directory(root / "include")) {
            return root;
        }
    }
    return std::nullopt;
}

const ProcLimits verilate_limits{300, 300, 8L * 1024 * 1024, 6'144};
const ProcLimits compile_limits{420, 420, 16L * 1024 * 1024, 8'192};
const ProcLimits run_limits{180, 180, 8L * 1024 * 1024, 2'048};

std::optional<ArenaSeedResult> parse_seed_output(std::string_view output, int n_agents) {
    std::istringstream lines{std::string{output}};
    std::string line;
    ArenaSeedResult result;
    result.agents.assign(static_cast<std::size_t>(n_agents), ArenaAgentResult{});
    bool saw_match = false;
    int agent_lines = 0;

    while (std::getline(lines, line)) {
        std::istringstream fields;
        if (line.starts_with("@agent ")) {
            fields.str(line.substr(7));
        } else if (line.starts_with("@match ")) {
            fields.str(line.substr(7));
            saw_match = true;
        } else {
            continue;
        }
        const bool is_agent = line.starts_with("@agent ");
        int seat = -1;
        ArenaAgentResult ar;
        std::string field;
        while (fields >> field) {
            const std::size_t eq = field.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = field.substr(0, eq);
            const std::string val = field.substr(eq + 1);
            if (is_agent) {
                if (key == "seat") seat = std::stoi(val);
                else if (key == "pnl") ar.pnl = std::stoll(val);
                else if (key == "fills") ar.fills = std::stoi(val);
                else if (key == "rejects") ar.rejects = std::stoi(val);
                else if (key == "cancels") ar.cancels = std::stoi(val);
                else if (key == "inventory") ar.inventory = std::stoi(val);
                else if (key == "cash") ar.cash = std::stoll(val);
                else if (key == "max_abs_inventory") ar.max_abs_inventory = std::stoi(val);
            } else if (key == "hash") {
                result.hash = std::stoull(val, nullptr, 16);
            }
        }
        if (is_agent && seat >= 0 && seat < n_agents) {
            result.agents[static_cast<std::size_t>(seat)] = ar;
            ++agent_lines;
        }
    }
    if (!saw_match || agent_lines != n_agents) {
        return std::nullopt;
    }
    result.completed = true;
    return result;
}
} // namespace

ArenaSeries run_arena_match(
    const std::vector<fs::path>& agents,
    int ticks,
    const std::vector<std::uint64_t>& seeds
) {
    ArenaSeries series;
    series.n_agents = static_cast<int>(agents.size());
    try {
        if (series.n_agents < 2 || series.n_agents > 8) {
            series.build_log = "arena needs between 2 and 8 agents";
            return series;
        }

        TempDirGuard workdir{make_tmp_dir("rtlq-arena")};
        const fs::path root_hint = workdir.path();
        const std::optional<fs::path> vroot = verilator_root(root_hint);
        if (!vroot.has_value()) {
            series.build_log = "could not locate the Verilator runtime (set VERILATOR_ROOT)";
            return series;
        }
        const fs::path inc = *vroot / "include";
        const fs::path sim_dir = resolve_sim_dir();
        const fs::path mdir = workdir.path() / "mdir";

        // verilate the agents independently into a shared directory
        for (int k = 0; k < series.n_agents; ++k) {
            std::error_code size_ec;
            const std::uintmax_t src_size = fs::file_size(agents[static_cast<std::size_t>(k)], size_ec);
            if (size_ec || src_size > 512 * 1024) {
                series.build_log = "an agent file exceeds the size limit";
                return series;
            }
            const fs::path input = workdir.path() / ("input_" + std::to_string(k) + ".sv");
            fs::copy_file(agents[static_cast<std::size_t>(k)], input, fs::copy_options::overwrite_existing);
            const std::string prefix = "Vagent_" + std::to_string(k);
            const ProcResult v = run_process(
                {
                    "verilator", "--cc",
                    (sim_dir / "qualification_dut.sv").string(),
                    input.filename().string(),
                    "--top-module", "qualification_dut",
                    "--prefix", prefix,
                    "--Mdir", mdir.string(),
                    "-Wall", "-Wno-DECLFILENAME", "-Wno-UNUSEDSIGNAL", "-Werror-WIDTH",
                },
                workdir.path(), verilate_limits);
            if (v.exitcode != 0) {
                series.build_log = "verilation of agent " + std::to_string(k) + " failed:\n" + v.output;
                return series;
            }
        }

        // Generate the factory that news up one AgentAdapter per prefix.
        {
            std::ofstream f{workdir.path() / "factory.cpp"};
            if (!f) { 
                series.build_log = "could not write factory.cpp"; 
                return series; 
            }
            f << "#include \"arena_agent.hpp\"\n";
            for (int k = 0; k < series.n_agents; ++k) {
                f << "#include \"Vagent_" << k << ".h\"\n";
            }
            f << "namespace rtlquery::arena {\n"
              << "std::vector<std::unique_ptr<IAgent>> make_agents() {\n"
              << "    std::vector<std::unique_ptr<IAgent>> v;\n"
              << "    v.reserve(" << series.n_agents << ");\n";
            for (int k = 0; k < series.n_agents; ++k) {
                f << "    v.push_back(std::make_unique<AgentAdapter<Vagent_" << k
                  << ">>());\n";
            }
            f << "    return v;\n}\n} // namespace rtlquery::arena\n";
        }

        std::vector<std::string> model_srcs;
        for (const fs::directory_entry& e : fs::directory_iterator(mdir)) {
            const std::string name = e.path().filename().string();
            if (name.starts_with("Vagent_") && e.path().extension() == ".cpp") {
                model_srcs.push_back(e.path().string());
            }
        }
        if (model_srcs.empty()) {
            series.build_log = "no generated model sources found";
            return series;
        }

        // main compilation into a unified arena driver via arena_main
        std::vector<std::string> compile{
            "g++", "-std=c++20", "-O2", "-pthread",
            "-I", mdir.string(),
            "-I", inc.string(),
            "-I", (inc / "vltstd").string(),
            "-I", sim_dir.string(),
            (sim_dir / "arena_main.cpp").string(),
            (sim_dir / "arena_exchange.cpp").string(),
            (sim_dir / "exchange.cpp").string(),
            (workdir.path() / "factory.cpp").string(),
            (inc / "verilated.cpp").string(),
            (inc / "verilated_threads.cpp").string(),
        };
        for (const std::string& s : model_srcs) compile.push_back(s);
        compile.push_back("-o");
        compile.push_back("arena_match");

        const ProcResult build = run_process(compile, workdir.path(), compile_limits);
        if (build.exitcode != 0) {
            series.build_log = "arena link failed:\n" + build.output;
            return series;
        }
        series.build_ok = true;

        const fs::path exe = workdir.path() / "arena_match";
        for (const std::uint64_t seed : seeds) {
            const ProcResult r = run_process(
                {exe.string(), "--ticks", std::to_string(ticks),
                 "--seed", std::to_string(seed)},
                workdir.path(), run_limits);
            ArenaSeedResult sr;
            sr.seed = seed;
            if (!r.limit_reason.empty()) {
                sr.reason = "arena resource limit: " + r.limit_reason;
                sr.log = r.output;
                series.seeds.push_back(std::move(sr));
                continue;
            }
            if (r.exitcode != 0) {
                sr.reason = "arena exited with code " + std::to_string(r.exitcode);
                sr.log = r.output;
                series.seeds.push_back(std::move(sr));
                continue;
            }
            std::optional<ArenaSeedResult> parsed =
                parse_seed_output(r.output, series.n_agents);
            if (!parsed.has_value()) {
                sr.reason = "arena produced no complete @agent/@match record";
                sr.log = r.output;
                series.seeds.push_back(std::move(sr));
                continue;
            }
            parsed->seed = seed;
            parsed->log = r.output;
            series.seeds.push_back(std::move(*parsed));
        }
        return series;
    } catch (const std::exception& e) {
        series.build_ok = false;
        series.build_log += std::string{"exception: "} + e.what();
        return series;
    }
}

} // namespace rtlquery
