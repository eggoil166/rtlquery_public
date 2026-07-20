#pragma once
#include <filesystem>

namespace rtlquery {
// find simulator source (.sv files, exchange.cpp)
std::filesystem::path resolve_sim_dir();
} // namespace rtlquery
