#pragma once

#include <string>
#include <vector>

#include "apply.hpp"
#include "pacman.hpp"

namespace fenriz::maintenance {

    // Installs every pending update from the Arch repositories, as `pacman -Syu` does. Needs root.
    // `approved` is what the user reviewed. It chooses nothing: anything the upgrade would do beyond it is asked about.
    // Throws Declined, or std::runtime_error with a message fit to show.
    void upgrade_system(const PacmanConfig& config, const std::vector<Item>& approved, Observer& observer);

    // What to ask before going ahead. Empty when `planned` removes nothing and holds nothing new.
    std::string unreviewed(const std::vector<Item>& planned, const std::vector<Item>& approved);

} // namespace fenriz::maintenance
