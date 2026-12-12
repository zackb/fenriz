#include <glib/gstdio.h>
#include <unistd.h>

#include <stdexcept>

#include "check.hpp"
#include "pacman.hpp"

namespace fenriz::maintenance {

    namespace {

        // A preview says yes to whatever an upgrade would ask, so the list shows the full effect.
        void accept(void*, alpm_question_t* question) {
            switch (question->type) {
            case ALPM_QUESTION_REPLACE_PKG:
            case ALPM_QUESTION_CONFLICT_PKG:
            case ALPM_QUESTION_REMOVE_PKGS:
                question->any.answer = 1;
                break;
            default: // keep ignored packages, take the first provider, import no keys
                question->any.answer = 0;
            }
        }

        // A database directory of our own, so syncing needs no root and never leaves pacman's half-updated.
        std::string private_db(const std::string& db_path) {
            const std::string dir = cache_dir() + "/pacman/", link = dir + "local", target = db_path + "local";
            g_mkdir_with_parents(dir.c_str(), 0700);
            g_unlink(link.c_str());
            if (symlink(target.c_str(), link.c_str()) < 0)
                throw std::runtime_error("Could not write to " + dir);
            // check_all() holds our lock, so one found here was left by a run that died.
            g_unlink((dir + "db.lck").c_str());
            return dir;
        }

    } // namespace

    std::vector<Item> check_arch() {
        const PacmanConfig config = PacmanConfig::load();
        const Alpm alpm(config, private_db(config.db_path));
        if (alpm_db_update(alpm.get(), alpm.repos(), 0) < 0)
            throw std::runtime_error("Could not reach the package servers: " + alpm.error());

        alpm_option_set_questioncb(alpm.get(), accept, nullptr);
        if (alpm_trans_init(alpm.get(), ALPM_TRANS_FLAG_NOLOCK) < 0)
            throw std::runtime_error(alpm.error());
        if (alpm_sync_sysupgrade(alpm.get(), 0) < 0) {
            const std::string what = alpm.error();
            alpm_trans_release(alpm.get());
            throw std::runtime_error(what);
        }

        std::vector<Item> items = planned_changes(alpm);
        // Resolving adds new dependencies and removals. If it fails the plain upgrades are still worth showing.
        alpm_list_t* problems = nullptr;
        if (!items.empty()) {
            if (alpm_trans_prepare(alpm.get(), &problems) == 0)
                items = planned_changes(alpm);
            else
                g_warning("arch: cannot resolve the upgrade: %s", alpm.error().c_str());
        }
        // ponytail: `problems` leaks on failure; its element type depends on the error and the process is short-lived
        alpm_trans_release(alpm.get());
        return items;
    }

} // namespace fenriz::maintenance
