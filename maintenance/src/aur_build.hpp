#pragma once

#include <map>
#include <string>
#include <vector>

#include "apply.hpp"
#include "pacman.hpp"
#include "root.hpp"

namespace fenriz::maintenance {

    // What an update changes in the scripts that build a package.
    struct Changes {
        std::string commit;   // the state these changes lead to. Empty when it could not be fetched
        bool routine = false; // nothing but the version and the checksums
        std::string summary;  // one sentence, or why it could not be fetched
        std::string diff;
    };

    // By package base. Downloads the build scripts and runs none of them. Takes a while; call it off the main thread.
    std::map<std::string, Changes> aur_changes(const std::vector<Item>& items,
                                               const std::string& url = "https://aur.archlinux.org/");

    // Whether a diff of build scripts touches only version numbers and checksums.
    bool is_routine(const std::string& diff);

    // Builds each item from the commit that was reviewed, as the user, and installs it as root.
    void apply_aur(const std::vector<Item>& items, const PacmanConfig& config, RootSession& root, Observer& observer);

} // namespace fenriz::maintenance
