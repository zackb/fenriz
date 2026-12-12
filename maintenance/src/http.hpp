#pragma once

#include <string>

namespace fenriz::maintenance {

    // Blocking. GET, or a form POST when `form` is not empty. Throws std::runtime_error on anything but 200.
    std::string http_fetch(const char* url, const std::string& form = {});

} // namespace fenriz::maintenance
