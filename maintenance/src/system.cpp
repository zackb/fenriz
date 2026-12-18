#include "system.hpp"

#include <glib/gstdio.h>
#include <sys/stat.h>
#include <sys/utsname.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>

#include "flatpak.hpp"
#include "pacman.hpp"

namespace fenriz::maintenance {

    namespace fs = std::filesystem;

    std::string boot_id() {
        char* id = nullptr;
        if (!g_file_get_contents("/proc/sys/kernel/random/boot_id", &id, nullptr, nullptr))
            return {};
        std::string out = g_strstrip(id);
        g_free(id);
        return out;
    }

    bool restart_required(const Status& status) {
        utsname name{};
        uname(&name);
        // Not just the directory: DKMS can leave an empty tree behind. Kernels built by hand have no pkgbase.
        const std::string modules = std::string("/usr/lib/modules/") + name.release;
        if (!g_file_test((modules + "/pkgbase").c_str(), G_FILE_TEST_EXISTS) &&
            !g_file_test((modules + "/modules.order").c_str(), G_FILE_TEST_EXISTS))
            return true;
        return !status.firmware_restart_boot.empty() && status.firmware_restart_boot == boot_id();
    }

    int64_t packages_changed() {
        GStatBuf info{};
        // ponytail: the default DBPath; a custom one only costs the early refresh
        return g_stat("/var/lib/pacman/local", &info) == 0 ? info.st_mtime : 0;
    }

    std::vector<std::string> superseded(const std::vector<std::string>& files,
                                        const std::map<std::string, std::string>& installed) {
        constexpr size_t KEEP = 2; // enough to undo the last update
        struct Cached {
            std::string version, file;
        };
        std::map<std::pair<std::string, std::string>, std::vector<Cached>> packages; // by name and architecture
        for (const std::string& file : files) {
            // name-version-release-arch.pkg.tar.zst, where only the name may hold further dashes
            const size_t suffix = file.find(".pkg.tar");
            if (suffix == std::string::npos || file.ends_with(".sig") || file.ends_with(".part"))
                continue;
            const std::string stem = file.substr(0, suffix);
            const size_t arch = stem.rfind('-');
            const size_t release = arch && arch != std::string::npos ? stem.rfind('-', arch - 1) : std::string::npos;
            const size_t version = release && release != std::string::npos ? stem.rfind('-', release - 1) : release;
            if (!version || version == std::string::npos)
                continue;
            packages[{stem.substr(0, version), stem.substr(arch)}].push_back(
                {stem.substr(version + 1, arch - version - 1), file});
        }

        std::vector<std::string> out;
        for (auto& [package, cached] : packages) {
            const auto current = installed.find(package.first);
            std::ranges::sort(cached, [](const Cached& a, const Cached& b) {
                return alpm_pkg_vercmp(a.version.c_str(), b.version.c_str()) > 0;
            });
            for (size_t i = 0; i < cached.size(); i++)
                if (current == installed.end() || (i >= KEEP && cached[i].version != current->second))
                    out.push_back(cached[i].file);
        }
        return out;
    }

    std::vector<std::string> find_orphans(const Alpm& alpm) {
        std::map<std::string, std::vector<std::string>> users; // of each dependency
        for (alpm_list_t* i = alpm_db_get_pkgcache(alpm.local()); i; i = i->next) {
            auto* pkg = static_cast<alpm_pkg_t*>(i->data);
            if (alpm_pkg_get_reason(pkg) != ALPM_PKG_REASON_DEPEND)
                continue;
            std::vector<std::string>& names = users[alpm_pkg_get_name(pkg)];
            alpm_list_t* list = alpm_list_join(alpm_pkg_compute_requiredby(pkg), alpm_pkg_compute_optionalfor(pkg));
            for (alpm_list_t* u = list; u; u = u->next)
                names.emplace_back(static_cast<const char*>(u->data));
            FREELIST(list);
        }

        std::set<std::string> orphans;
        for (bool grew = true; grew;) {
            grew = false;
            for (const auto& [name, names] : users)
                if (std::ranges::all_of(names, [&orphans](const std::string& n) { return orphans.contains(n); }))
                    grew |= orphans.insert(name).second;
        }
        return {orphans.begin(), orphans.end()};
    }

    OldPackages find_old_packages(const PacmanConfig& config, const Alpm& alpm) {
        std::map<std::string, std::string> installed;
        for (alpm_list_t* i = alpm_db_get_pkgcache(alpm.local()); i; i = i->next) {
            auto* pkg = static_cast<alpm_pkg_t*>(i->data);
            installed[alpm_pkg_get_name(pkg)] = alpm_pkg_get_version(pkg);
        }
        OldPackages old;
        for (const std::string& dir : config.cache_dirs) {
            std::vector<std::string> files, abandoned;
            std::error_code err;
            bool repository = false;
            for (const auto& entry : fs::directory_iterator(dir, err)) {
                const std::string name = entry.path().filename();
                repository |= name.ends_with(".db");
                if (name.starts_with("download-") && fs::is_directory(entry.symlink_status(err)))
                    abandoned.push_back(entry.path());
                else
                    files.push_back(name);
            }
            // A local repository can double as a cache, and what it holds may exist nowhere else.
            if (repository)
                continue;
            old.abandoned.insert(old.abandoned.end(), abandoned.begin(), abandoned.end());
            for (const std::string& file : superseded(files, installed)) {
                const fs::path path = fs::path(dir) / file;
                for (const fs::path& p : {path, fs::path(path.string() + ".sig")}) {
                    const auto size = fs::file_size(p, err);
                    if (!err)
                        old.size += static_cast<int64_t>(size);
                }
                old.files.push_back(path);
            }
        }
        return old;
    }

    BuildFiles find_build_files() {
        BuildFiles found;
        std::set<std::pair<dev_t, ino_t>> seen; // build tools link the same file into several places
        const auto measure = [&](const fs::path& path) {
            struct stat info{};
            if (lstat(path.c_str(), &info) == 0 &&
                (info.st_nlink == 1 || seen.insert({info.st_dev, info.st_ino}).second))
                found.size += static_cast<int64_t>(info.st_blocks) * 512;
        };
        for (const char* helper : {"yay", "paru"}) {
            std::error_code err;
            // Only folders: the files beside them are the helper's own records, such as the state of -git packages.
            for (const auto& entry : fs::directory_iterator(fs::path(g_get_user_cache_dir()) / helper, err)) {
                if (!fs::is_directory(entry.symlink_status(err)))
                    continue;
                found.dirs.push_back(entry.path());
                measure(entry.path());
                const auto options = fs::directory_options::skip_permission_denied;
                for (auto i = fs::recursive_directory_iterator(entry.path(), options, err); !err && i != fs::end(i);
                     i.increment(err))
                    measure(i->path());
            }
        }
        return found;
    }

    void make_writable(const std::string& dir) {
        const auto open_up = [](const fs::path& d) {
            std::error_code ignored;
            fs::permissions(d, fs::perms::owner_all, fs::perm_options::add | fs::perm_options::nofollow, ignored);
        };
        std::error_code err;
        // Each is opened up before it is entered.
        open_up(dir);
        for (auto f = fs::recursive_directory_iterator(dir, err); !err && f != fs::end(f); f.increment(err))
            if (std::error_code ignored; fs::is_directory(f->symlink_status(ignored)))
                open_up(f->path());
    }

    Cleanup find_cleanup() {
        Cleanup cleanup;
        const auto attempt = [](const char* what, const auto& find) {
            try {
                find();
            } catch (const std::exception& e) {
                g_warning("%s: %s", what, e.what());
            }
        };
        attempt("packages", [&cleanup] {
            const PacmanConfig config = PacmanConfig::load();
            const Alpm alpm(config, config.db_path);
            for (alpm_list_t* i = alpm_db_get_pkgcache(alpm.local()); i; i = i->next)
                for (alpm_list_t* b = alpm_pkg_get_backup(static_cast<alpm_pkg_t*>(i->data)); b; b = b->next) {
                    const std::string file = config.root + static_cast<alpm_backup_t*>(b->data)->name + ".pacnew";
                    if (g_file_test(file.c_str(), G_FILE_TEST_EXISTS))
                        cleanup.config_files.push_back(file);
                }
            cleanup.orphans = find_orphans(alpm);
            std::erase_if(cleanup.orphans, [&config](const std::string& name) {
                return std::ranges::find(config.hold_pkgs, name) != config.hold_pkgs.end();
            });
            for (const std::string& name : cleanup.orphans)
                cleanup.orphans_size += alpm_pkg_get_isize(alpm_db_get_pkg(alpm.local(), name.c_str()));
            cleanup.old_packages = find_old_packages(config, alpm);
        });
        attempt("flatpak", [&cleanup] {
            Runtimes unused = find_unused_runtimes();
            cleanup.runtimes = std::move(unused.items);
            cleanup.runtimes_size = unused.size;
        });
        attempt("build files", [&cleanup] { cleanup.build_files = find_build_files(); });
        return cleanup;
    }

} // namespace fenriz::maintenance
