#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "status.hpp"

namespace fenriz::maintenance {

    std::vector<News> parse_news(const std::string& rss);

    // When pacman.log last recorded a full upgrade that was carried out, in seconds since the epoch; 0 if never.
    int64_t last_upgrade(const std::string& log);

} // namespace fenriz::maintenance
