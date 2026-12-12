#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "status.hpp"

namespace fenriz::maintenance {

    // Fills in the newest version of each ref that is a key of `versions`, from an AppStream catalogue.
    void parse_appstream(const char* xml, size_t size, std::map<std::string, std::string>& versions);

    // Runtimes and extensions that no installed app needs, except those the user pinned.
    struct Runtimes {
        std::vector<Item> items;
        int64_t size = 0; // bytes; files they share with others stay
    };
    Runtimes find_unused_runtimes(); // throws std::runtime_error

} // namespace fenriz::maintenance
