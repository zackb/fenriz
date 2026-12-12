#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace fenriz::maintenance {

    // One pending change. An empty old_version is a new dependency, an empty new_version a removal.
    struct Item {
        std::string id; // what the backend calls it: package name, flatpak ref, fwupd device id
        std::string name;
        std::string old_version;
        std::string new_version;
        std::string description;
        std::string notes;  // release notes, plain text
        std::string scope;  // flatpak: user or system
        std::string base;   // aur: the package it is built from, when that has another name
        std::string commit; // aur: what was reviewed; never saved
        bool restart = false;
        bool operator==(const Item&) const = default;
    };

    enum class State {
        Unknown,     // never checked
        Ok,          // items are current
        Unavailable, // the backend is not on this system
        Error,       // the last check failed; items are from the last good one
    };

    struct Source {
        State state = State::Unknown;
        int64_t checked_at = 0; // seconds since the epoch, of the last good check
        std::string error;
        std::vector<Item> items;
        bool operator==(const Source&) const = default;
    };

    struct News {
        std::string title;
        std::string link;
        int64_t date = 0;
        bool operator==(const News&) const = default;
    };

    inline constexpr const char* ARCH = "arch";
    inline constexpr const char* AUR = "aur";
    inline constexpr const char* FLATPAK = "flatpak";
    inline constexpr const char* FIRMWARE = "firmware";

    // What the last check found. Shared by the window, the background check and the bar through one file.
    struct Status {
        std::map<std::string, Source> sources;
        std::vector<News> news;
        std::string firmware_restart_boot; // boot id under which fwupd asked for a restart; stale after one

        std::string restart_boot; // boot id under which a check last found that a restart is needed

        // Takes a fresh result. A failure keeps the items already known.
        void update(const std::string& id, Source fresh);

        size_t updates() const; // everything but firmware
        size_t firmware() const;
        bool failed() const;        // some source could not be checked
        int64_t checked_at() const; // the oldest of the good checks, 0 when there is none

        std::string to_json() const;
        // Empty when `text` is not a status file.
        static Status from_json(const std::string& text);

        static std::string path();
        static Status load();
        bool save() const;
    };

    // The one line that says whether anything needs attention.
    std::string headline(const Status& status, bool restart_required);

    // How many updates each source has, as in "Arch 5 · AUR 1". Empty when there are none, or only
    // firmware, for which the headline says it all.
    std::string summary(const Status& status);

    // "just now", "5 minutes ago", "2 days ago".
    std::string ago(int64_t then, int64_t now);

    // The cache needs a refresh: it is old, a source failed, or the installed packages changed since.
    bool stale(const Status& status, int64_t now, int64_t packages_changed);

} // namespace fenriz::maintenance
