#pragma once

#include <gio/gio.h>

#include <string>

#include "config.hpp"

namespace fenriz::desktop::spawn {

    // Launch a desktop entry, opening `uri` with it if given.
    bool app(GAppInfo* info, const char* uri = nullptr);

    // Run a shell command.
    bool command(const std::string& cmd);

    // Run a shell command with `arg` available as $1.
    bool hook(const std::string& cmd, const std::string& arg);

    // The terminal command to offer
    std::string resolve_terminal(const Config& cfg);

} // namespace fenriz::desktop::spawn
