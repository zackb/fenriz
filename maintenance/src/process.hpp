#pragma once

#include <gio/gio.h>

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace fenriz::maintenance {

    // Splits what is read from `fd` into lines.
    class Lines {
    public:
        explicit Lines(int fd) : fd_(fd) {}
        // Reads once. False at the end of the file.
        bool fill();
        std::optional<std::string> next();
        // What follows the last newline.
        const std::string& rest() const { return buffer_; }

    private:
        int fd_;
        std::string buffer_;
    };

    struct Command {
        std::vector<std::string> argv;
        std::string dir = {};                                      // empty for ours
        std::vector<std::pair<std::string, std::string>> env = {}; // on top of ours
        bool errors = true;                                        // stderr is wanted too
    };

    // Runs `command` to its end with nothing on stdin and returns its exit status, or -1 if it was killed or could not
    // be started. Every line it prints goes to `on_line`. Cancelling `token` kills it and whatever it started; what it
    // leaves running is killed too if it keeps the output open.
    int run_command(const Command& command,
                    const std::function<void(const std::string&)>& on_line,
                    GCancellable* token = nullptr);

    // The path of this program, to start it again. Still right after an update has replaced the file.
    std::string own_path();

} // namespace fenriz::maintenance
