#pragma once

#include <string>
#include <vector>

#include "apply.hpp"
#include "pacman.hpp"

namespace fenriz::maintenance {

    // What only root can do. All of it throws Declined, or std::runtime_error with a message fit to show.

    // Installs every pending update from the Arch repositories, as `pacman -Syu` does.
    // `approved` is what the user reviewed. It chooses nothing: anything the upgrade would do beyond it is asked about.
    void upgrade_system(const PacmanConfig& config, const std::vector<Item>& approved, Observer& observer);

    // Installs what satisfies `dependencies` from the repositories, marked as dependencies.
    void install_dependencies(const PacmanConfig& config,
                              const std::vector<std::string>& dependencies,
                              Observer& observer);

    // Installs package files. Asks before removing anything for them.
    void install_files(const PacmanConfig& config, const std::vector<std::string>& files, Observer& observer);

    // Removes those of `names` that nothing needs any more.
    void remove_orphans(const PacmanConfig& config, const std::vector<std::string>& names, Observer& observer);

    // Deletes the package downloads that find_cleanup() lists.
    void clean_cache(const PacmanConfig& config, Observer& observer);

    // What to ask before going ahead. Empty when `planned` removes nothing and holds nothing new.
    std::string unreviewed(const std::vector<Item>& planned, const std::vector<Item>& approved);

} // namespace fenriz::maintenance
