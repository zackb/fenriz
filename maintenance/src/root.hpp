#pragma once

#include <string>
#include <vector>

#include "apply.hpp"
#include "pacman.hpp"

namespace fenriz::maintenance {

    // Installing Arch packages needs root and a graphical program must not have it, so the window starts this same
    // program again through pkexec. The two talk in JSON, one object per line, over the child's stdin and stdout.

    // The window's end: starts `command` and passes what it reports to `observer`. Throws like the apply functions.
    void run_as_root(const std::vector<std::string>& command, const std::vector<Item>& approved, Observer& observer);

    // Root's end: upgrades the system as told by stdin. Losing the window or a signal to quit stops it, until files
    // start to change; from then on it finishes whatever happens. Returns the exit status.
    int serve_upgrade(const PacmanConfig& config);

} // namespace fenriz::maintenance
