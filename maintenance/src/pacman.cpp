#include "pacman.hpp"

#include <gio/gio.h>

#include <cstdlib>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace fenriz::maintenance {

    namespace {

        // Folds one SigLevel word into `level`, as pacman.conf(5) describes them.
        void fold_siglevel(int& level, const std::string& word) {
            const auto apply = [&](int check, int optional, int trust_all, const std::string& rest) {
                if (rest == "Never")
                    level &= ~check;
                else if (rest == "Optional")
                    level |= check | optional;
                else if (rest == "Required")
                    level = (level | check) & ~optional;
                else if (rest == "TrustedOnly")
                    level &= ~trust_all;
                else if (rest == "TrustAll")
                    level |= trust_all;
            };
            if (word.starts_with("Package"))
                apply(ALPM_SIG_PACKAGE,
                      ALPM_SIG_PACKAGE_OPTIONAL,
                      ALPM_SIG_PACKAGE_MARGINAL_OK | ALPM_SIG_PACKAGE_UNKNOWN_OK,
                      word.substr(7));
            else if (word.starts_with("Database"))
                apply(ALPM_SIG_DATABASE,
                      ALPM_SIG_DATABASE_OPTIONAL,
                      ALPM_SIG_DATABASE_MARGINAL_OK | ALPM_SIG_DATABASE_UNKNOWN_OK,
                      word.substr(8));
        }

        int usage_bit(const std::string& word) {
            static const std::map<std::string, int> bits = {{"Sync", ALPM_DB_USAGE_SYNC},
                                                            {"Search", ALPM_DB_USAGE_SEARCH},
                                                            {"Install", ALPM_DB_USAGE_INSTALL},
                                                            {"Upgrade", ALPM_DB_USAGE_UPGRADE},
                                                            {"All", ALPM_DB_USAGE_ALL}};
            const auto it = bits.find(word);
            return it == bits.end() ? 0 : it->second;
        }

        // Looks, `pacman -Sc`, and package files given by URL.
        bool is_irrelevant(const std::string& key) {
            static const std::set<std::string> keys = {
                "Color", "ILoveCandy", "NoProgressBar", "VerbosePkgLists", "CleanMethod", "RemoteFileSigLevel"};
            return keys.contains(key);
        }

    } // namespace

    PacmanConfig PacmanConfig::parse(const std::string& text) {
        PacmanConfig config;
        Repo* repo = nullptr;
        bool file_siglevel = false;
        bool repo_siglevel = false, repo_usage = false; // the section set its own, so the default no longer applies
        std::istringstream lines(text);
        for (std::string line; std::getline(lines, line);) {
            if (line.size() > 2 && line.front() == '[' && line.back() == ']') {
                const std::string section = line.substr(1, line.size() - 2);
                repo = nullptr;
                repo_siglevel = repo_usage = false;
                if (section != "options")
                    repo = &config.repos.emplace_back(Repo{section, {}, {}});
                continue;
            }
            const size_t eq = line.find(" = ");
            if (line.empty())
                continue;
            const std::string key = line.substr(0, eq), value = eq == std::string::npos ? "" : line.substr(eq + 3);

            if (repo) {
                if (key == "Server")
                    repo->servers.push_back(value);
                else if (key == "CacheServer")
                    repo->cache_servers.push_back(value);
                else if (key == "SigLevel") {
                    if (!std::exchange(repo_siglevel, true))
                        repo->siglevel = 0;
                    fold_siglevel(repo->siglevel, value);
                } else if (key == "Usage") {
                    if (!std::exchange(repo_usage, true))
                        repo->usage = 0;
                    repo->usage |= usage_bit(value);
                }
            } else if (key == "RootDir")
                config.root = value;
            else if (key == "DBPath")
                config.db_path = value;
            else if (key == "GPGDir")
                config.gpg_dir = value;
            else if (key == "LogFile")
                config.log_file = value;
            else if (key == "CacheDir")
                config.cache_dirs.push_back(value);
            else if (key == "IgnorePkg")
                config.ignore_pkgs.push_back(value);
            else if (key == "IgnoreGroup")
                config.ignore_groups.push_back(value);
            else if (key == "Architecture")
                config.architectures.push_back(value);
            else if (key == "ParallelDownloads")
                config.parallel_downloads = std::max(1, std::atoi(value.c_str()));
            else if (key == "SigLevel")
                fold_siglevel(config.siglevel, value);
            else if (key == "LocalFileSigLevel") {
                if (!std::exchange(file_siglevel, true))
                    config.file_siglevel = 0;
                fold_siglevel(config.file_siglevel, value);
            } else if (key == "HookDir")
                config.hook_dirs.push_back(value);
            else if (key == "NoUpgrade")
                config.no_upgrade.push_back(value);
            else if (key == "NoExtract")
                config.no_extract.push_back(value);
            else if (key == "HoldPkg")
                config.hold_pkgs.push_back(value);
            else if (key == "DownloadUser")
                config.download_user = value;
            else if (key == "CheckSpace")
                config.check_space = true;
            else if (key == "UseSyslog")
                config.use_syslog = true;
            else if (key == "DisableDownloadTimeout")
                config.no_download_timeout = true;
            else if (key == "DisableSandbox")
                config.no_sandbox_filesystem = config.no_sandbox_syscalls = true;
            else if (key == "DisableSandboxFilesystem")
                config.no_sandbox_filesystem = true;
            else if (key == "DisableSandboxSyscalls")
                config.no_sandbox_syscalls = true;
            else if (!is_irrelevant(key))
                config.unsupported.push_back(key);
        }
        for (std::string* dir : {&config.root, &config.db_path})
            if (!dir->ends_with('/'))
                *dir += '/';
        return config;
    }

    PacmanConfig PacmanConfig::load(const char* path) {
        GError* err = nullptr;
        GSubprocess* process =
            g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, &err, "/usr/bin/pacman-conf", "--config", path, nullptr);
        char* out = nullptr;
        const bool ok = process && g_subprocess_communicate_utf8(process, nullptr, nullptr, &out, nullptr, &err) &&
                        g_subprocess_get_successful(process);
        const std::string text = out ? out : "";
        g_free(out);
        g_clear_object(&process);
        g_clear_error(&err);
        if (!ok)
            throw std::runtime_error("Could not read pacman.conf");
        return parse(text);
    }

    Alpm::Alpm(const PacmanConfig& config, const std::string& db_path) {
        alpm_errno_t err = ALPM_ERR_OK;
        handle_ = alpm_initialize(config.root.c_str(), db_path.c_str(), &err);
        if (!handle_)
            throw std::runtime_error(alpm_strerror(err));

        alpm_option_set_logcb(
            handle_,
            [](void*, alpm_loglevel_t level, const char* format, va_list args) {
                if (level & (ALPM_LOG_ERROR | ALPM_LOG_WARNING))
                    g_logv("alpm", G_LOG_LEVEL_MESSAGE, format, args);
            },
            nullptr);
        alpm_option_set_gpgdir(handle_, config.gpg_dir.c_str());
        alpm_option_set_default_siglevel(handle_, config.siglevel);
        alpm_option_set_parallel_downloads(handle_, config.parallel_downloads);
        for (const std::string& arch : config.architectures)
            alpm_option_add_architecture(handle_, arch.c_str());
        for (const std::string& pkg : config.ignore_pkgs)
            alpm_option_add_ignorepkg(handle_, pkg.c_str());
        for (const std::string& group : config.ignore_groups)
            alpm_option_add_ignoregroup(handle_, group.c_str());

        for (const Repo& repo : config.repos) {
            alpm_db_t* db = alpm_register_syncdb(handle_, repo.name.c_str(), repo.siglevel);
            if (!db) {
                const std::string what = repo.name + ": " + error();
                alpm_release(handle_);
                throw std::runtime_error(what);
            }
            alpm_db_set_usage(db, repo.usage);
            for (const std::string& url : repo.cache_servers)
                alpm_db_add_cache_server(db, url.c_str());
            for (const std::string& url : repo.servers)
                alpm_db_add_server(db, url.c_str());
        }
    }

    Alpm::~Alpm() { alpm_release(handle_); }

    std::vector<Item> planned_changes(const Alpm& alpm) {
        std::vector<Item> items;
        for (alpm_list_t* i = alpm_trans_get_add(alpm.get()); i; i = i->next) {
            auto* pkg = static_cast<alpm_pkg_t*>(i->data);
            const char* name = alpm_pkg_get_name(pkg);
            const char* desc = alpm_pkg_get_desc(pkg);
            alpm_pkg_t* old = alpm_db_get_pkg(alpm.local(), name);
            Item item;
            item.id = item.name = name;
            item.old_version = old ? alpm_pkg_get_version(old) : "";
            item.new_version = alpm_pkg_get_version(pkg);
            item.description = desc ? desc : "";
            items.push_back(std::move(item));
        }
        for (alpm_list_t* i = alpm_trans_get_remove(alpm.get()); i; i = i->next) {
            auto* pkg = static_cast<alpm_pkg_t*>(i->data);
            const char* desc = alpm_pkg_get_desc(pkg);
            Item item;
            item.id = item.name = alpm_pkg_get_name(pkg);
            item.old_version = alpm_pkg_get_version(pkg);
            item.description = desc ? desc : "";
            items.push_back(std::move(item));
        }
        return items;
    }

    std::string cache_dir() {
        const std::string dir = std::string(g_get_user_cache_dir()) + "/fenriz/maintenance";
        g_mkdir_with_parents(dir.c_str(), 0700);
        return dir;
    }

} // namespace fenriz::maintenance
