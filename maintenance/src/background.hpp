#pragma once

#include <string>

#include "status.hpp"

namespace fenriz::maintenance {

    // The check that runs without a window. Skips what is fresh, waits for pacman to finish, and tells the user when
    // something new needs attention. Returns the exit status: RETRY_LATER without a usable network.
    int run_background();
    inline constexpr int RETRY_LATER = 75; // known to the service file

    // Something needs attention in `after` that did not in `before`.
    bool newly_pending(const Status& before, const Status& after);

    // The line that shows `status` on the bar.
    std::string bar_line(const Status& status, bool restart_required);

    // A fenriz-bar plugin: prints bar_line() as the saved status changes, and opens the window on a click. Returns when
    // stdin closes. Checks nothing itself.
    int run_bar();

} // namespace fenriz::maintenance
