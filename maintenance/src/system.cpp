#include "system.hpp"

#include <glib/gstdio.h>
#include <sys/utsname.h>

#include <algorithm>
#include <filesystem>
#include <map>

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
        // pkgbase, not the directory: DKMS can leave an empty tree behind.
        const std::string modules = std::string("/usr/lib/modules/") + name.release;
        if (!g_file_test((modules + "/pkgbase").c_str(), G_FILE_TEST_EXISTS))
            return true;
        return !status.firmware_restart_boot.empty() && status.firmware_restart_boot == boot_id();
    }

    int64_t packages_changed() {
        GStatBuf info{};
        // ponytail: the default DBPath; a custom one only costs the early refresh
        return g_stat("/var/lib/pacman/local", &info) == 0 ? info.st_mtime : 0;
    }

    std::vector<std::string> superseded(const std::vector<std::string>& files, size_t keep) {
        struct Cached {
            std::string version, file;
        };
        std::map<std::string, std::vector<Cached>> packages; // name and architecture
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
            packages[stem.substr(0, version) + stem.substr(arch)].push_back(
                {stem.substr(version + 1, arch - version - 1), file});
        }

        std::vector<std::string> out;
        for (auto& [name, cached] : packages) {
            std::ranges::sort(cached, [](const Cached& a, const Cached& b) {
                return alpm_pkg_vercmp(a.version.c_str(), b.version.c_str()) > 0;
            });
            for (size_t i = keep; i < cached.size(); i++)
                out.push_back(cached[i].file);
        }
        return out;
    }

    Cleanup find_cleanup() {
        constexpr size_t KEEP = 3; // what paccache keeps, enough to downgrade from a bad update

        Cleanup cleanup;
        const PacmanConfig config = PacmanConfig::load();
        const Alpm alpm(config, config.db_path);
        for (alpm_list_t* i = alpm_db_get_pkgcache(alpm.local()); i; i = i->next) {
            auto* pkg = static_cast<alpm_pkg_t*>(i->data);
            for (alpm_list_t* b = alpm_pkg_get_backup(pkg); b; b = b->next) {
                const std::string file = config.root + static_cast<alpm_backup_t*>(b->data)->name + ".pacnew";
                if (g_file_test(file.c_str(), G_FILE_TEST_EXISTS))
                    cleanup.config_files.push_back(file);
            }
            if (alpm_pkg_get_reason(pkg) != ALPM_PKG_REASON_DEPEND)
                continue;
            alpm_list_t* users = alpm_list_join(alpm_pkg_compute_requiredby(pkg), alpm_pkg_compute_optionalfor(pkg));
            if (!users)
                cleanup.orphans.push_back(alpm_pkg_get_name(pkg));
            FREELIST(users);
        }

        for (const std::string& dir : config.cache_dirs) {
            std::vector<std::string> files;
            std::error_code err;
            for (const auto& entry : fs::directory_iterator(dir, err))
                files.push_back(entry.path().filename());
            for (const std::string& file : superseded(files, KEEP)) {
                const fs::path path = fs::path(dir) / file;
                for (const fs::path& p : {path, fs::path(path.string() + ".sig")}) {
                    const auto size = fs::file_size(p, err);
                    if (!err)
                        cleanup.old_packages_size += static_cast<int64_t>(size);
                }
                cleanup.old_packages.push_back(path);
            }
        }
        return cleanup;
    }

} // namespace fenriz::maintenance
