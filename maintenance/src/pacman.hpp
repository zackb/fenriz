#pragma once

#include <alpm.h>

#include <string>
#include <vector>

#include "status.hpp"

namespace fenriz::maintenance {

    struct Repo {
        std::string name;
        std::vector<std::string> servers;
        std::vector<std::string> cache_servers;
        int siglevel = ALPM_SIG_USE_DEFAULT;
        int usage = ALPM_DB_USAGE_ALL;
    };

    // pacman.conf as `pacman-conf` prints it: includes expanded, defaults filled in, one value per line.
    struct PacmanConfig {
        std::string root = "/";
        std::string db_path = "/var/lib/pacman/";
        std::string gpg_dir = "/etc/pacman.d/gnupg/";
        std::string log_file = "/var/log/pacman.log";
        std::vector<std::string> cache_dirs;
        std::vector<std::string> ignore_pkgs;
        std::vector<std::string> ignore_groups;
        std::vector<std::string> architectures;
        unsigned parallel_downloads = 1;
        int siglevel = 0;
        // Only installing needs these.
        std::vector<std::string> hook_dirs;
        std::vector<std::string> no_upgrade;
        std::vector<std::string> no_extract;
        std::vector<std::string> hold_pkgs;
        std::string download_user;
        int file_siglevel = ALPM_SIG_USE_DEFAULT; // for package files given by path
        bool check_space = false;
        bool use_syslog = false;
        bool no_download_timeout = false;
        bool no_sandbox_filesystem = false;
        bool no_sandbox_syscalls = false;
        std::vector<std::string>
            unsupported; // options that change how packages are installed, and are not handled here
        std::vector<Repo> repos;

        static PacmanConfig parse(const std::string& text);
        // Runs pacman-conf, on the system's pacman.conf unless told otherwise. Throws std::runtime_error.
        static PacmanConfig load(const char* path = "/etc/pacman.conf");
    };

    // An open libalpm handle with the repositories registered. Throws std::runtime_error.
    class Alpm {
    public:
        Alpm(const PacmanConfig& config, const std::string& db_path);
        ~Alpm();

        Alpm(const Alpm&) = delete;
        Alpm& operator=(const Alpm&) = delete;

        alpm_handle_t* get() const { return handle_; }
        alpm_db_t* local() const { return alpm_get_localdb(handle_); }
        alpm_list_t* repos() const { return alpm_get_syncdbs(handle_); }
        std::string error() const { return alpm_strerror(alpm_errno(handle_)); }

    private:
        alpm_handle_t* handle_ = nullptr;
    };

    // What the prepared transaction adds and removes.
    std::vector<Item> planned_changes(const Alpm& alpm);

    // $XDG_CACHE_HOME/fenriz/maintenance, created if missing.
    std::string cache_dir();

} // namespace fenriz::maintenance
