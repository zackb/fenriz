#pragma once

#include <gio/gio.h>

#include <functional>
#include <string>
#include <vector>

#include "apply.hpp"
#include "pacman.hpp"

namespace fenriz::maintenance {

    class Message;

    // Changing packages needs root and a graphical program must not have it, so the window starts this same program
    // again through pkexec. The two talk in JSON, one object per line, over the child's stdin and stdout.
    // One of these lasts a whole run, so that the password is asked for once.
    class RootSession {
    public:
        explicit RootSession(std::vector<std::string> command);
        ~RootSession();
        RootSession(const RootSession&) = delete;
        RootSession& operator=(const RootSession&) = delete;

        // This program, through pkexec.
        static std::vector<std::string> pkexec();

        // Each starts the process if it is not running, waits for the request to finish and throws like the apply
        // functions. See upgrade.hpp for what they do. `token` is offered to the observer while stopping is possible.
        void open(Observer& observer, GCancellable* token); // only asks for the password
        void upgrade(const std::vector<Item>& approved, Observer& observer, GCancellable* token);
        void install_dependencies(const std::vector<std::string>& dependencies, Observer&, GCancellable* token);
        void install_files(const std::vector<std::string>& files, Observer& observer, GCancellable* token);
        void remove_orphans(const std::vector<std::string>& names, Observer& observer, GCancellable* token);
        void clean_cache(Observer& observer, GCancellable* token);

    private:
        void start();
        void request(const Message& message, Observer& observer, GCancellable* token);

        std::vector<std::string> command_;
        GSubprocess* child_ = nullptr;
    };

    // Root's end: does what stdin asks until it closes. Losing the window or a signal to quit stops it, unless files
    // are changing; then it finishes first. `config` is read again for every request. Returns the exit status.
    int serve_root(const std::function<PacmanConfig()>& config);

} // namespace fenriz::maintenance
