#pragma once

#include <map>
#include <string>

namespace fenriz::maintenance {

    // Fills in the newest version of each ref that is a key of `versions`, from an AppStream catalogue.
    void parse_appstream(const char* xml, size_t size, std::map<std::string, std::string>& versions);

} // namespace fenriz::maintenance
