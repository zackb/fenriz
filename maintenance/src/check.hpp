#pragma once

#include <functional>
#include <string>
#include <vector>

#include "status.hpp"

namespace fenriz::maintenance {

    // Each lists what its backend would change. They block on disk and network, so call them off the main thread,
    // and throw std::runtime_error with a message fit to show.
    std::vector<Item> check_arch();
    std::vector<Item> check_aur();
    std::vector<Item> check_flatpak();

    // The backend is not on this system.
    struct Unavailable {};

    struct Firmware {
        std::vector<Item> items;
        bool restart_pending = false; // an update is staged and waits for a restart
    };
    Firmware check_firmware(); // also throws Unavailable

    // Arch announcements since the last full upgrade, newest first.
    std::vector<News> check_news();

    // Runs every check and folds the results into the saved status. One at a time across processes.
    Status check_all();

    struct Refresh {
        Status before, after;
    };
    // The same, unless another process has just done it.
    Refresh refresh_if_stale();

} // namespace fenriz::maintenance
