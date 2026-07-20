#include "fnameval.hpp"
#include <cctype>
#include <string>
#include <string_view>

namespace fs = std::filesystem;

namespace rtlquery {
namespace {
constexpr std::string_view reqExt = ".sv";
constexpr std::size_t stemLen = 64;
bool is_alnum(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0;
}
bool good_char(char c) {
    return is_alnum(c) || c == '_' || c == '-';
}
} // namespace

FNameCheck validate_fname(const fs::path& path) {
    const std::string filename = path.filename().string();
    if (filename.empty()) {
        return {false, "empty fname"};
    }
    if (filename.starts_with('.')) {
        return {false, "hidden file"};
    }
    if (path.extension().string() != reqExt) {
        return {false, "should be .sv"};
    }
    const std::string stem = path.stem().string();
    if (stem.empty()) {
        return {false, "missing fname"};
    }
    if (stem.size() > stemLen) {
        return {false, "fname too long"};
    }
    if (!is_alnum(stem.front())) {
        return {false, "bad first character"};
    }
    for (char c : stem) {
        if (!good_char(c)) {
            return {
                false, 
                "fname has bad char (not alnum / hyphen / underscore)"
            };
        }
    }
    return {true, ""};
}
} // namespace rtlquery