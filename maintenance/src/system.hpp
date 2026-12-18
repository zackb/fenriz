#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "pacman.hpp"
#include "status.hpp"

namespace fenriz::maintenance {

    std::string boot_id();

    // The running kernel's modules are gone, or fwupd staged an update during this boot. Cheap enough to ask each time.
    bool restart_required(const Status& status);

    // When pacman last touched the installed packages, in seconds since the epoch.
    int64_t packages_changed();

    // Cached package files, except the newest two and the installed version of each installed package.
    struct OldPackages {
        std::vector<std::string> files;     // paths, without their signatures
        std::vector<std::string> abandoned; // folders of interrupted downloads, which only root can look into
        int64_t size = 0;                   // bytes, of the files with their signatures
        bool operator==(const OldPackages&) const = default;
    };

    // What AUR helpers leave behind after building.
    struct BuildFiles {
        std::vector<std::string> dirs;
        int64_t size = 0; // bytes on disk
        bool operator==(const BuildFiles&) const = default;
    };

    struct Cleanup {
        std::vector<std::string> config_files; // .pacnew files waiting to be merged
        // What can be removed, with sizes in bytes.
        std::vector<std::string> orphans; // dependencies nothing needs any more
        int64_t orphans_size = 0;
        OldPackages old_packages;
        BuildFiles build_files;
        std::vector<Item> runtimes; // Flatpak runtimes no app needs
        int64_t runtimes_size = 0;
        bool operator==(const Cleanup&) const = default;
    };
    // Reads the package database and walks the caches; call it off the main thread. What cannot be read is logged and
    // left out.
    Cleanup find_cleanup();

    // Dependencies that nothing needs any more, with those that only such packages need.
    std::vector<std::string> find_orphans(const Alpm& alpm);

    OldPackages find_old_packages(const PacmanConfig& config, const Alpm& alpm);

    // Of `files` (names, not paths), the ones find_old_packages() lists. `installed` has the version of each package.
    std::vector<std::string> superseded(const std::vector<std::string>& files,
                                        const std::map<std::string, std::string>& installed);

    BuildFiles find_build_files();

    // Lets the owner change every folder in `dir`. Go and others write-protect the ones they download into.
    void make_writable(const std::string& dir);

} // namespace fenriz::maintenance
