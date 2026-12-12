#pragma once

#include <map>
#include <string>

#include "status.hpp"

namespace fenriz::maintenance {

    // Package name to AUR version and description, from an RPC v5 info reply. Throws std::runtime_error.
    std::map<std::string, Item> parse_aur_info(const std::string& json);

} // namespace fenriz::maintenance
