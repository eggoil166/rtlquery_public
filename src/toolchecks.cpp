#include "toolchecks.hpp"
#include "netlist.hpp"
#include "process.hpp"
#include "simdir.hpp"
#include <atomic>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace rtlquery {
namespace {
constexpr std::uintmax_t max_source_bytes = 512 * 1024;
constexpr int max_source_lines = 20'000;
// Reference agents synthesize to 0-300 coarse cells; the most elaborate
// hand-written strategies stay in the low thousands. This cap stops
// generate-loop bombs before Verilator's C++ codegen ever sees them.
constexpr long max_design_cells = 10'000;

// Backstop budgets for the gate tools. The static checks in gate 0 are meant
// to reject anything that would come near these.
const ProcLimits lint_limits{60, 60, 2L * 1024 * 1024, 2'048};
const ProcLimits yosys_limits{120, 120, 4L * 1024 * 1024, 4'096};

// Monotonic across the process, so a stale dir left by an earlier crash (or a
// reused PID) is skipped rather than exhausting a fixed slot range.
std::atomic<int> tmp_dir_counter{0};

fs::path make_tmp_dir(std::string_view prefix) {
    const fs::path base = fs::temp_directory_path();
    for (int attempt = 0; attempt < 1'000; ++attempt) {
        const fs::path candidate = base / (
            std::string{prefix} + "-" + std::to_string(getpid()) + "-" +
            std::to_string(tmp_dir_counter.fetch_add(1)));
        std::error_code ec;
        if (fs::create_directory(candidate, ec)) {
            return candidate;
        }
    }
    throw std::runtime_error{"failed to create temp directory"};
}

ToolCheck tool_failure(const ProcResult& result, std::string_view tool) {
    if (!result.limit_reason.empty()) {
        return {
            false,
            std::string{tool} + " resource limit: " + result.limit_reason,
            result.output
        };
    }
    return {
        false,
        std::string{tool} + " failed with exit code " + std::to_string(result.exitcode),
        result.output
    };
}

// Which lexed view of the source a pattern is matched against. Matching raw
// bytes rejects `// this design does not use $display`, but a blanket strip is
// worse than the disease: two of the rules below live *in* exactly what you
// would strip, so a global strip silently deletes them. Nothing else catches
// them either -- lint and synthesis enforce a disjoint set (resource caps, pin
// interface, registered outputs) and never reject a system task -- so these
// patterns are the only gate for their class and must be aimed precisely.
enum class View {
    Code,      // comments removed, string literals intact
    CodeNoStr, // Code, with string contents blanked too
    Comments,  // comment bodies only
};

struct SourceViews {
    std::string code;
    std::string code_no_str;
    std::string comments;
};

// Separator placed between comments in the `comments` view. It must be a byte
// that \s cannot match, so a pattern's \s+ cannot run from one comment into the
// next -- `// verilator` followed by `// lint_off WIDTH` is two comments, not a
// pragma. A newline would not do: \s matches it. Whitespace *inside* one
// comment stays real, so a metacomment split across lines of the same block
// comment still matches.
constexpr char comment_sep = '\x01';

// One-pass SystemVerilog lexer. Newlines are preserved in every view so byte
// offsets stay usable. Only '"' opens a string: a bare "'" is a based literal
// (4'b1010), never a character literal.
//
// Fails closed. An unterminated comment or string means we no longer know what
// is code, and guessing there would be guessing about the only gate protecting
// $system -- so the file is rejected rather than scanned on a bad parse.
std::optional<SourceViews> lex_source(const std::string& text, std::string& error) {
    SourceViews v;
    v.code.reserve(text.size());
    v.code_no_str.reserve(text.size());

    enum class St { Normal, LineComment, BlockComment, String };
    St st = St::Normal;
    std::size_t string_start_line = 0;
    std::size_t block_start_line = 0;
    std::size_t line = 1;

    auto keep = [&](char c) { v.code.push_back(c); v.code_no_str.push_back(c); };

    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const char next = (i + 1 < text.size()) ? text[i + 1] : '\0';
        if (c == '\n') ++line;

        switch (st) {
            case St::Normal:
                if (c == '/' && next == '/') {
                    st = St::LineComment;
                    ++i;
                } else if (c == '/' && next == '*') {
                    st = St::BlockComment;
                    block_start_line = line;
                    ++i;
                } else if (c == '"') {
                    st = St::String;
                    string_start_line = line;
                    // The quotes stay in both views; only the contents differ,
                    // so `import "DPI-C"` is still visible in Code.
                    keep(c);
                } else {
                    keep(c);
                }
                break;

            case St::LineComment:
                if (c == '\n') {
                    st = St::Normal;
                    v.comments.push_back(comment_sep);
                    keep(c);
                } else {
                    v.comments.push_back(c);
                }
                break;

            case St::BlockComment:
                if (c == '*' && next == '/') {
                    st = St::Normal;
                    v.comments.push_back(comment_sep);
                    ++i;
                } else {
                    v.comments.push_back(c);
                    if (c == '\n') { v.code.push_back(c); v.code_no_str.push_back(c); }
                }
                break;

            case St::String:
                if (c == '\\' && next != '\0') {
                    // Escape: consume both bytes so \" does not end the string.
                    v.code.push_back(c);
                    v.code.push_back(next);
                    if (next == '\n') { v.code_no_str.push_back('\n'); ++line; }
                    ++i;
                } else if (c == '"') {
                    st = St::Normal;
                    keep(c);
                } else if (c == '\n') {
                    error = "unterminated string literal starting on line " +
                            std::to_string(string_start_line);
                    return std::nullopt;
                } else {
                    v.code.push_back(c);
                }
                break;
        }
    }

    if (st == St::BlockComment) {
        error = "unterminated block comment starting on line " +
                std::to_string(block_start_line);
        return std::nullopt;
    }
    if (st == St::String) {
        error = "unterminated string literal starting on line " +
                std::to_string(string_start_line);
        return std::nullopt;
    }
    return v;
}

struct DeniedConstruct {
    const char* pattern;
    View view;
    const char* message;
};

// Word-boundary patterns for constructs a qualification submission may not
// contain. Each carries a specific, student-readable message.
const std::vector<std::tuple<std::regex, View, const char*>>& denylist() {
    static const std::vector<DeniedConstruct> raw{
        {R"(\$system\b)", View::CodeNoStr,
         "$system (OS command execution) is not allowed"},
        {R"(\$f(open|close|write|display|scanf|read|gets|seek|tell)[a-z]*\b)",
         View::CodeNoStr,
         "file I/O system tasks ($fopen/$fwrite/...) are not allowed"},
        {R"(\$readmem[bh]\b)", View::CodeNoStr,
         "$readmemb/$readmemh (filesystem reads) are not allowed"},
        {R"(\$dump[a-z]*\b)", View::CodeNoStr,
         "$dumpfile/$dumpvars/$dumpports (waveform dumping) are not allowed"},
        {R"(\$(u)?random\b|\$urandom_range\b)", View::CodeNoStr,
         "$random/$urandom are not allowed: submissions must be deterministic "
         "(use an LFSR if you need pseudo-randomness)"},
        // Prefix + trailing-radix match: catches $display, $writeh, $fdisplayb,
        // $swrite, $monitoro, $strobeb — every variant that reaches stdout.
        {R"(\$(f|s)?(display|write|monitor|strobe)[a-z]*\b)", View::CodeNoStr,
         "$display/$write/$monitor are not allowed: they corrupt the "
         "simulator's stdout protocol"},
        {R"(\$(error|warning|info)\b)", View::CodeNoStr,
         "severity tasks ($error/$warning/$info) are not allowed: they write "
         "to the simulator's output stream"},
        {R"(\$(finish|stop|fatal|exit)\b)", View::CodeNoStr,
         "$finish/$stop/$fatal are not allowed: the harness controls the "
         "simulation lifetime"},
        {R"(\$c[0-9]*\s*\()", View::CodeNoStr,
         "$c (Verilator inline C++) is not allowed"},
        // Code, NOT CodeNoStr: the "DPI-C" marker is itself a string literal,
        // so blanking string contents would delete this gate entirely.
        {R"(import\s+\"DPI)", View::Code, "DPI imports are not allowed"},
        {R"(`include\b)", View::Code,
         "`include is not allowed: submit one self-contained file"},
        // A `verilator_config block is real source, not a comment, and can
        // waive lint rules just like a metacomment can.
        {R"(`verilator_config\b)", View::Code,
         "`verilator_config is not allowed: submissions must pass lint "
         "unmodified"},
        // Comments, NOT Code: Verilator metacomments live inside comments by
        // definition, so stripping comments would delete this gate. Matched on
        // the pragma keywords rather than the bare word, so prose like
        // "// tested against verilator 5.020" is fine.
        {R"([vV]erilator\s+(lint_off|lint_on|lint_save|lint_restore|public|)"
         R"(public_flat|public_flat_rd|public_flat_rw|isolate_assignments|)"
         R"(coverage_off|coverage_on|tracing_off|tracing_on|no_inline|)"
         R"(inline_module|clock_enable|clocker|no_clocker|split_var|)"
         R"(hier_block|forceable|sc_bv|sformat|timing_on|timing_off)\b)",
         View::Comments,
         "verilator meta-comments/pragmas (e.g. lint_off) are not allowed: "
         "submissions must pass lint unmodified"},
    };
    static const auto compiled = [] {
        std::vector<std::tuple<std::regex, View, const char*>> out;
        out.reserve(raw.size());
        for (const DeniedConstruct& d : raw) {
            out.emplace_back(std::regex{d.pattern}, d.view, d.message);
        }
        return out;
    }();
    return compiled;
}
} // namespace

ToolCheck run_static_checks(const fs::path& source_file) {
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(source_file, ec);
    if (ec) {
        return {false, "could not stat submission: " + ec.message(), ""};
    }
    if (size > max_source_bytes) {
        return {false,
                "submission exceeds the size limit (" + std::to_string(size) +
                " > " + std::to_string(max_source_bytes) + " bytes)", ""};
    }

    std::ifstream in{source_file, std::ios::binary};
    if (!in) {
        return {false, "could not read submission", ""};
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    const std::string text = buf.str();

    int lines = 1;
    for (unsigned char c : text) {
        if (c == '\n') {
            ++lines;
        } else if (c < 0x20 && c != '\t' && c != '\r') {
            return {false, "submission contains control characters", ""};
        } else if (c == 0x7f) {
            return {false, "submission contains control characters", ""};
        }
    }
    if (lines > max_source_lines) {
        return {false,
                "submission exceeds the line limit (" + std::to_string(lines) +
                " > " + std::to_string(max_source_lines) + " lines)", ""};
    }

    std::string lex_error;
    const std::optional<SourceViews> views = lex_source(text, lex_error);
    if (!views.has_value()) {
        return {false, "malformed source: " + lex_error, ""};
    }

    for (const auto& [pattern, view, message] : denylist()) {
        const std::string& haystack = (view == View::Code)     ? views->code
                                    : (view == View::Comments) ? views->comments
                                                               : views->code_no_str;
        std::smatch m;
        if (std::regex_search(haystack, m, pattern)) {
            return {false, std::string{"disallowed construct: "} + message,
                    "matched: " + m.str()};
        }
    }

    // On the lexed code, so a commented-out module declaration no longer
    // satisfies the requirement.
    static const std::regex module_re{R"(\bmodule\s+trading_agent\b)"};
    if (!std::regex_search(views->code_no_str, module_re)) {
        return {false,
                "submission must declare `module trading_agent` with the "
                "required interface", ""};
    }

    return {true, "", ""};
}

ToolCheck run_verilator(const fs::path& source_file) {
    fs::path workdir;
    try {
        workdir = make_tmp_dir("rtlq-verilator");
        const fs::path input = workdir / "input.sv";
        fs::copy_file(source_file, input, fs::copy_options::overwrite_existing);
        const ProcResult result = run_process(
            {
                "verilator",
                "--lint-only",
                "-Wall",
                "-Wno-DECLFILENAME",
                "-Wno-UNUSEDSIGNAL",
                "input.sv",
            },
            workdir,
            lint_limits
        );

        std::error_code cleanup_ec;
        fs::remove_all(workdir, cleanup_ec);
        if (result.exitcode == 0) {
            return {true, "", result.output};
        }
        return tool_failure(result, "verilator lint");
    } catch (const std::exception& e) {
        if (!workdir.empty()) {
            std::error_code cleanup_ec;
            fs::remove_all(workdir, cleanup_ec);
        }
        return {false, e.what(), ""};
    }
}

ToolCheck run_interface_lint(const fs::path& source_file) {
    fs::path workdir;
    try {
        const fs::path sim_dir = resolve_sim_dir();
        workdir = make_tmp_dir("rtlq-iface");
        const fs::path input = workdir / "input.sv";
        fs::copy_file(source_file, input, fs::copy_options::overwrite_existing);
        const ProcResult result = run_process(
            {
                "verilator",
                "--lint-only",
                "-Wall",
                "-Wno-DECLFILENAME",
                "-Wno-UNUSEDSIGNAL",
                "-Werror-WIDTH",
                "--top-module",
                "qualification_dut",
                (sim_dir / "qualification_dut.sv").string(),
                "input.sv",
            },
            workdir,
            lint_limits
        );

        std::error_code cleanup_ec;
        fs::remove_all(workdir, cleanup_ec);
        if (result.exitcode == 0) {
            return {true, "", result.output};
        }
        ToolCheck check = tool_failure(result, "interface lint");
        if (result.limit_reason.empty()) {
            check.reason =
                "submission does not match the required trading_agent "
                "interface (see pin diagnostics)";
        }
        return check;
    } catch (const std::exception& e) {
        if (!workdir.empty()) {
            std::error_code cleanup_ec;
            fs::remove_all(workdir, cleanup_ec);
        }
        return {false, e.what(), ""};
    }
}

ToolCheck run_yosys(const fs::path& src_file) {
    fs::path workdir;
    try {
        workdir = make_tmp_dir("rtlq-yosys");
        const fs::path input = workdir / "input.sv";
        const fs::path script = workdir / "run.ys";
        fs::copy_file(src_file, input, fs::copy_options::overwrite_existing);
        {
            std::ofstream ys{script};
            if (!ys) {
                return {false, "failed to create yosys script", ""};
            }
            ys << "read_verilog -sv input.sv\n";
            ys << "hierarchy -check -top trading_agent\n";
            ys << "proc\n";
            ys << "memory -nomap\n";
            ys << "flatten\n";
            ys << "opt\n";
            ys << "check\n";
            ys << "stat\n";
            ys << "write_json design.json\n";
        }
        const ProcResult result = run_process({"yosys", "-s", "run.ys"}, workdir, yosys_limits);

        // larger netlist implies over hardware budget
        constexpr std::uintmax_t max_netlist_bytes = 32 * 1024 * 1024;
        std::string netlist_json;
        bool netlist_oversized = false;
        {
            const fs::path json_path = workdir / "design.json";
            std::error_code size_ec;
            const std::uintmax_t json_size = fs::file_size(json_path, size_ec);
            if (!size_ec && json_size > max_netlist_bytes) {
                netlist_oversized = true;
            } else {
                std::ifstream json_in{json_path, std::ios::binary};
                std::ostringstream json_buf;
                json_buf << json_in.rdbuf();
                netlist_json = json_buf.str();
            }
        }

        std::error_code cleanup_ec;
        fs::remove_all(workdir, cleanup_ec);
        if (result.exitcode != 0) {
            return tool_failure(result, "yosys");
        }
        if (netlist_oversized) {
            return {false,
                    "design far exceeds the hardware budget (synthesized "
                    "netlist too large to analyze)",
                    result.output};
        }

        // ensures capped cell count (no generate-loop)
        long max_cells = 0;
        std::istringstream lines{result.output};
        std::string line;
        static const std::regex cells_re{R"(Number of cells:\s+(\d+))"};
        while (std::getline(lines, line)) {
            std::smatch m;
            if (std::regex_search(line, m, cells_re)) {
                max_cells = std::max(max_cells, std::stol(m[1]));
            }
        }
        if (max_cells > max_design_cells) {
            return {false,
                    "design exceeds the complexity limit (" +
                    std::to_string(max_cells) + " > " +
                    std::to_string(max_design_cells) + " cells)",
                    result.output};
        }

        if (netlist_json.empty()) {
            return {false, "yosys produced no netlist to analyze",
                    result.output};
        }
        const NetlistVerdict verdict = check_netlist(netlist_json);
        if (!verdict.ok) {
            return {false, verdict.reason, result.output};
        }

        return {true, "", result.output};
    } catch (const std::exception& e) {
        if (!workdir.empty()) {
            std::error_code cleanup_ec;
            fs::remove_all(workdir, cleanup_ec);
        }

        return {false, e.what(), ""};
    }
}
}
