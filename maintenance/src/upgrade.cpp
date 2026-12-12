#include "upgrade.hpp"

#include <algorithm>
#include <map>
#include <stdexcept>

namespace fenriz::maintenance {

    namespace {

        // How much of the bar each part gets.
        constexpr double SYNCED = 0.05, DOWNLOADED = 0.5, CHECKED = 0.6, INSTALLED = 0.95;

        std::string listed(const std::vector<std::string>& names) {
            constexpr size_t MOST = 8;
            std::string out;
            for (size_t i = 0; i < std::min(names.size(), MOST); i++)
                out += (i ? ", " : "") + names[i];
            if (names.size() > MOST)
                out += " and " + std::to_string(names.size() - MOST) + " more";
            return out;
        }

        std::string size_text(off_t bytes) {
            g_autofree char* text = g_format_size(static_cast<guint64>(std::max<off_t>(bytes, 0)));
            return text;
        }

        // What libalpm's callbacks share. They are called from C, so nothing here may throw.
        struct Session {
            Observer& observer;
            bool committing = false;                     // files are changing
            bool installed = false;                      // the packages are in, only hooks remain
            std::map<std::string, off_t> downloads = {}; // file -> bytes so far
            off_t download_size = 0;
            gint64 reported = 0; // when the download was last reported
            std::vector<std::string> errors = {};
        };

        void on_log(void* data, alpm_loglevel_t level, const char* format, va_list args) {
            if (!(level & (ALPM_LOG_ERROR | ALPM_LOG_WARNING)))
                return;
            auto* s = static_cast<Session*>(data);
            g_autofree char* text = g_strdup_vprintf(format, args);
            g_strchomp(text);
            s->observer.log(std::string(level & ALPM_LOG_ERROR ? "error: " : "warning: ") + text);
            if (s->committing && (level & ALPM_LOG_ERROR))
                s->errors.emplace_back(text);
        }

        void on_download(void* data, const char* file, alpm_download_event_type_t event, void* info) {
            auto* s = static_cast<Session*>(data);
            if (!s->download_size) // the package lists, which are small
                return;
            if (event == ALPM_DOWNLOAD_PROGRESS)
                s->downloads[file] = static_cast<alpm_download_event_progress_t*>(info)->downloaded;
            else if (event == ALPM_DOWNLOAD_COMPLETED)
                s->downloads[file] = static_cast<alpm_download_event_completed_t*>(info)->total;
            else
                return;
            const gint64 now = g_get_monotonic_time();
            if (event == ALPM_DOWNLOAD_PROGRESS && now - s->reported < G_USEC_PER_SEC / 5)
                return;
            s->reported = now;
            off_t done = 0;
            for (const auto& [name, bytes] : s->downloads)
                done += bytes;
            done = std::min(done, s->download_size);
            s->observer.progress(SYNCED + (DOWNLOADED - SYNCED) * static_cast<double>(done) /
                                              static_cast<double>(s->download_size),
                                 "Downloading " + size_text(done) + " of " + size_text(s->download_size));
        }

        void on_event(void* data, alpm_event_t* event) {
            auto* s = static_cast<Session*>(data);
            const auto commit = [s] {
                if (!s->committing) {
                    s->observer.stoppable(nullptr);
                    s->committing = true;
                }
            };
            switch (event->type) {
            case ALPM_EVENT_PKG_RETRIEVE_START:
                s->download_size = event->pkg_retrieve.total_size;
                break;
            case ALPM_EVENT_HOOK_START: // hooks may change files too, and the first of them run before any package does
            case ALPM_EVENT_TRANSACTION_START:
                commit();
                break;
            case ALPM_EVENT_TRANSACTION_DONE:
                s->installed = true;
                break;
            case ALPM_EVENT_SCRIPTLET_INFO: {
                g_autofree char* line = g_strchomp(g_strdup(event->scriptlet_info.line));
                s->observer.log(line);
                break;
            }
            case ALPM_EVENT_HOOK_RUN_START: {
                const auto& hook = event->hook_run;
                s->observer.log(hook.desc ? hook.desc : hook.name);
                const double done = static_cast<double>(hook.position) / static_cast<double>(hook.total);
                s->observer.progress(s->installed ? INSTALLED + (1 - INSTALLED) * done : CHECKED,
                                     (s->installed ? "Finishing up, step " : "Preparing, step ") +
                                         std::to_string(hook.position) + " of " + std::to_string(hook.total));
                break;
            }
            case ALPM_EVENT_PACNEW_CREATED:
                s->observer.log(std::string("new config file: ") + event->pacnew_created.file + ".pacnew");
                break;
            case ALPM_EVENT_PACSAVE_CREATED:
                s->observer.log(std::string("config file kept: ") + event->pacsave_created.file + ".pacsave");
                break;
            default:
                break;
            }
        }

        void on_progress(
            void* data, alpm_progress_t type, const char* package, int percent, size_t count, size_t current) {
            auto* s = static_cast<Session*>(data);
            const char* verb = "Installing ";
            switch (type) {
            case ALPM_PROGRESS_CONFLICTS_START:
            case ALPM_PROGRESS_DISKSPACE_START:
            case ALPM_PROGRESS_INTEGRITY_START:
            case ALPM_PROGRESS_LOAD_START:
            case ALPM_PROGRESS_KEYRING_START:
                // Conflicts are also looked for before downloading, when there is nothing to check yet.
                if (s->download_size || type != ALPM_PROGRESS_CONFLICTS_START)
                    s->observer.progress(DOWNLOADED, "Checking the packages");
                return;
            case ALPM_PROGRESS_REMOVE_START:
                verb = "Removing ";
                break;
            default:
                break;
            }
            const double done = (static_cast<double>(current) - 1 + percent / 100.0) / static_cast<double>(count);
            s->observer.progress(CHECKED + (INSTALLED - CHECKED) * done,
                                 verb + std::to_string(current) + " of " + std::to_string(count) + ": " + package);
        }

        void on_question(void* data, alpm_question_t* question) {
            auto* s = static_cast<Session*>(data);
            switch (question->type) {
            case ALPM_QUESTION_REPLACE_PKG: // what these remove is asked about once the whole plan is known
            case ALPM_QUESTION_CONFLICT_PKG:
            case ALPM_QUESTION_CORRUPTED_PKG: // deletes the damaged download
                question->any.answer = 1;
                break;
            case ALPM_QUESTION_IMPORT_KEY:
                question->any.answer =
                    s->observer.ask(
                        {std::string("Some packages are signed with a key this computer does not know yet: ") +
                             question->import_key.uid + " (" + question->import_key.fingerprint + "). Trust it?",
                         {"Cancel", "Trust"},
                         0}) == 1;
                break;
            default: // keep ignored packages, take the first provider, never leave packages out of the upgrade
                question->any.answer = 0;
            }
        }

        template <typename T> std::vector<T*> items(alpm_list_t* list) {
            std::vector<T*> out;
            for (; list; list = list->next)
                out.push_back(static_cast<T*>(list->data));
            return out;
        }

        // Why preparing or committing failed. Takes `data`, whose element type depends on the error.
        std::string explain(const Alpm& alpm, alpm_list_t* data) {
            const alpm_errno_t code = alpm_errno(alpm.get());
            std::string what;
            switch (code) {
            case ALPM_ERR_HANDLE_LOCK:
                return "Another package manager is running. Try again when it is done";
            case ALPM_ERR_UNSATISFIED_DEPS:
                for (auto* miss : items<alpm_depmissing_t>(data)) {
                    g_autofree char* needs = alpm_dep_compute_string(miss->depend);
                    what += std::string("\n") + miss->target + " needs " + needs;
                    if (miss->causingpkg)
                        what += std::string(", which updating ") + miss->causingpkg + " would break";
                    alpm_depmissing_free(miss);
                }
                what = "Some packages do not fit together. Nothing was changed." + what;
                break;
            case ALPM_ERR_CONFLICTING_DEPS:
                for (auto* conflict : items<alpm_conflict_t>(data)) {
                    what += std::string("\n") + alpm_pkg_get_name(conflict->package1) + " and " +
                            alpm_pkg_get_name(conflict->package2);
                    alpm_conflict_free(conflict);
                }
                what = "Some packages cannot be installed together. Nothing was changed." + what;
                break;
            case ALPM_ERR_FILE_CONFLICTS:
                for (auto* conflict : items<alpm_fileconflict_t>(data)) {
                    what += std::string("\n") + conflict->file + " (" + conflict->target + ")";
                    alpm_fileconflict_free(conflict);
                }
                what = "Some files are in the way of the update. Nothing was changed." + what;
                break;
            case ALPM_ERR_PKG_INVALID:
            case ALPM_ERR_PKG_INVALID_CHECKSUM:
            case ALPM_ERR_PKG_INVALID_SIG:
            case ALPM_ERR_PKG_INVALID_ARCH:
            case ALPM_ERR_PKG_MISSING_SIG:
                for (auto* file : items<char>(data)) {
                    what += std::string("\n") + file;
                    free(file);
                }
                what = "Some packages are damaged or not signed correctly. Nothing was changed. Try again." + what;
                break;
            case ALPM_ERR_RETRIEVE:
            case ALPM_ERR_RETRIEVE_PREPARE:
            case ALPM_ERR_LIBCURL:
            case ALPM_ERR_EXTERNAL_DOWNLOAD:
                what = "Could not download the packages. Nothing was changed. Check the connection and try again";
                break;
            case ALPM_ERR_DISK_SPACE:
                what = "There is not enough free disk space. Nothing was changed";
                break;
            default:
                return alpm.error();
            }
            alpm_list_free(data);
            return what;
        }

        // pacman.conf options that only matter when installing.
        void configure(const Alpm& alpm, const PacmanConfig& config) {
            alpm_handle_t* h = alpm.get();
            alpm_option_set_logfile(h, config.log_file.c_str());
            alpm_option_set_usesyslog(h, config.use_syslog);
            alpm_option_set_checkspace(h, config.check_space);
            alpm_option_set_disable_dl_timeout(h, config.no_download_timeout);
            alpm_option_set_disable_sandbox_filesystem(h, config.no_sandbox_filesystem);
            alpm_option_set_disable_sandbox_syscalls(h, config.no_sandbox_syscalls);
            if (!config.download_user.empty())
                alpm_option_set_sandboxuser(h, config.download_user.c_str());
            for (const std::string& dir : config.cache_dirs)
                alpm_option_add_cachedir(h, dir.c_str());
            for (const std::string& dir : config.hook_dirs)
                alpm_option_add_hookdir(h, dir.c_str());
            for (const std::string& path : config.no_upgrade)
                alpm_option_add_noupgrade(h, path.c_str());
            for (const std::string& path : config.no_extract)
                alpm_option_add_noextract(h, path.c_str());
        }

        // Holds pacman's lock.
        class Transaction {
        public:
            explicit Transaction(const Alpm& alpm) : alpm_(alpm) {
                if (alpm_trans_init(alpm.get(), 0) < 0)
                    throw std::runtime_error(explain(alpm, nullptr));
            }
            ~Transaction() { alpm_trans_release(alpm_.get()); }
            Transaction(const Transaction&) = delete;
            Transaction& operator=(const Transaction&) = delete;

        private:
            const Alpm& alpm_;
        };

    } // namespace

    std::string unreviewed(const std::vector<Item>& planned, const std::vector<Item>& approved) {
        std::vector<std::string> removed, changed;
        for (const Item& p : planned) {
            if (p.new_version.empty())
                removed.push_back(p.name); // always worth a second look
            else if (std::ranges::none_of(
                         approved, [&p](const Item& a) { return a.name == p.name && a.new_version == p.new_version; }))
                changed.push_back(p.name + " " + p.new_version);
        }
        std::string text;
        if (!removed.empty())
            text = "This update removes " + listed(removed) + ".";
        if (!changed.empty())
            text += (text.empty() ? "" : " ") + std::string("New since you reviewed it: ") + listed(changed) + ".";
        return text;
    }

    void upgrade_system(const PacmanConfig& config, const std::vector<Item>& approved, Observer& observer) {
        if (!config.unsupported.empty())
            throw std::runtime_error("pacman.conf uses " + listed(config.unsupported) +
                                     ", which is not supported here. Update with pacman instead");

        Session session{observer};
        const Alpm alpm(config, config.db_path);
        configure(alpm, config);
        alpm_option_set_logcb(alpm.get(), on_log, &session);
        alpm_option_set_dlcb(alpm.get(), on_download, &session);
        alpm_option_set_eventcb(alpm.get(), on_event, &session);
        alpm_option_set_progresscb(alpm.get(), on_progress, &session);
        alpm_option_set_questioncb(alpm.get(), on_question, &session);

        // libalpm cannot be interrupted while it downloads. Whoever cancels ends the process, and this keeps the lock
        // from outliving it.
        g_autoptr(GCancellable) token = g_cancellable_new();
        g_signal_connect(
            token, "cancelled", G_CALLBACK(+[](GCancellable*, alpm_handle_t* h) { alpm_unlock(h); }), alpm.get());
        observer.stoppable(token);

        observer.progress(0, "Getting the package lists");
        if (alpm_db_update(alpm.get(), alpm.repos(), 0) < 0)
            throw std::runtime_error(alpm_errno(alpm.get()) == ALPM_ERR_HANDLE_LOCK
                                         ? explain(alpm, nullptr)
                                         : "Could not get the package lists: " + alpm.error());
        for (auto* db : items<alpm_db_t>(alpm.repos()))
            if (alpm_db_get_valid(db) < 0)
                throw std::runtime_error(std::string("The package list of ") + alpm_db_get_name(db) +
                                         " is damaged: " + alpm.error());

        observer.progress(SYNCED, "Working out what to update");
        const Transaction transaction(alpm);
        if (alpm_sync_sysupgrade(alpm.get(), 0) < 0)
            throw std::runtime_error(explain(alpm, nullptr));
        if (!alpm_trans_get_add(alpm.get()) && !alpm_trans_get_remove(alpm.get()))
            return; // already up to date
        alpm_list_t* data = nullptr;
        if (alpm_trans_prepare(alpm.get(), &data) < 0)
            throw std::runtime_error(explain(alpm, data));

        const std::vector<Item> planned = planned_changes(alpm);
        for (const Item& item : planned)
            if (item.new_version.empty() && std::ranges::find(config.hold_pkgs, item.name) != config.hold_pkgs.end())
                throw std::runtime_error("This update would remove " + item.name +
                                         ", which the system needs. Nothing was changed");
        if (const std::string text = unreviewed(planned, approved); !text.empty())
            if (observer.ask({text + " Continue?", {"Cancel", "Continue"}, 0}) != 1)
                throw Declined{};

        // The wording matches pacman's, for whoever reads the log. Arch news is compared with the time of this line.
        alpm_logaction(alpm.get(), "FENRIZ-MAINTENANCE", "starting full system upgrade\n");
        data = nullptr;
        if (alpm_trans_commit(alpm.get(), &data) < 0) {
            const bool refused = alpm_errno(alpm.get()) == ALPM_ERR_TRANS_HOOK_FAILED;
            const std::string what = explain(alpm, data);
            if (refused) // by a hook that runs before anything is installed
                throw std::runtime_error("A check before installing failed. No packages were changed: " +
                                         listed(session.errors));
            throw std::runtime_error(session.committing ? "Installing failed: " + what +
                                                              ". Some packages may already be updated. Try again "
                                                              "before you restart"
                                                        : what);
        }
        if (!session.errors.empty())
            observer.follow_up("The updates are installed, but something went wrong along the way. Look into it before "
                               "you restart: " +
                               listed(session.errors));
        observer.progress(1, "Packages installed");
    }

} // namespace fenriz::maintenance
