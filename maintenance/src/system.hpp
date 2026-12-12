#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "status.hpp"

namespace fenriz::maintenance {

    std::string boot_id();

    // The running kernel's modules are gone, or fwupd staged an update during this boot. Cheap enough to ask each time.
    bool restart_required(const Status& status);

    // When pacman last touched the installed packages, in seconds since the epoch.
    int64_t packages_changed();

    struct Cleanup {
        std::vector<std::string> config_files; // .pacnew files waiting to be merged
        std::vector<std::string> orphans;      // dependencies nothing needs any more
        std::vector<std::string> old_packages; // cached package files beyond the newest few
        int64_t old_packages_size = 0;         // bytes
    };
    // Reads the package database and cache; call it off the main thread. Throws std::runtime_error.
    Cleanup find_cleanup();

    // Of `files` (names, not paths), the ones beyond the newest `keep` versions of each package.
    std::vector<std::string> superseded(const std::vector<std::string>& files, size_t keep);

} // namespace fenriz::maintenance
