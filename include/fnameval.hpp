#pragma once
#include <filesystem>
#include <string>

namespace rtlquery {
    struct FNameCheck {
        bool ok;
        std::string reason;
    };

    FNameCheck validate_fname(const std::filesystem::path& path);
}
