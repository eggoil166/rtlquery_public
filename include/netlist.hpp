#pragma once
#include <string>

namespace rtlquery {
struct NetlistVerdict {
    bool ok;
    std::string reason;
};

// check for hardware budget and all outputs registered
NetlistVerdict check_netlist(const std::string& json_text);
}
