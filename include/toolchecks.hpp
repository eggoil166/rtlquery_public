#pragma once
#include <filesystem>
#include <string>

namespace rtlquery {
struct ToolCheck {
    bool ok;
    std::string reason;
    std::string log;
};

// static checker over keywords in source file
ToolCheck run_static_checks(const std::filesystem::path& source_file);

// verilator lint of the submission alone
ToolCheck run_verilator(const std::filesystem::path& source_file);

// verilator lint of submission with runnable interface, ensuring size homogeneous
ToolCheck run_interface_lint(const std::filesystem::path& source_file);

// yosys synthesis check
ToolCheck run_yosys(const std::filesystem::path& src_file);
}
