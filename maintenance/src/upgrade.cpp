#include "upgrade.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <stdexcept>

#include "system.hpp"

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

        // One transaction from start to finish, on a handle of its own.
        class Installer {
        public:
            Installer(const PacmanConfig& config, Observer& observer)
                : config_(config), session_{observer}, alpm_(config, config.db_path) {
                if (!config.unsupported.empty())
                    throw std::runtime_error("pacman.conf uses " + listed(config.unsupported) +
                                             ", which is not supported here. Use pacman instead");
                configure(alpm_, config);
                alpm_option_set_logcb(get(), on_log, &session_);
                alpm_option_set_dlcb(get(), on_download, &session_);
                alpm_option_set_eventcb(get(), on_event, &session_);
                alpm_option_set_progresscb(get(), on_progress, &session_);
                alpm_option_set_questioncb(get(), on_question, &session_);

                // libalpm cannot be interrupted while it downloads. Whoever cancels ends the process, and this keeps
                // the lock from outliving it.
                token_ = g_cancellable_new();
                g_signal_connect(
                    token_, "cancelled", G_CALLBACK(+[](GCancellable*, alpm_handle_t* h) { alpm_unlock(h); }), get());
                observer.stoppable(token_);
            }
            ~Installer() {
                session_.observer.stoppable(nullptr); // before the handle goes
                if (open_)
                    alpm_trans_release(get());
                g_object_unref(token_);
            }
            Installer(const Installer&) = delete;
            Installer& operator=(const Installer&) = delete;

            alpm_handle_t* get() const { return alpm_.get(); }
            const Alpm& alpm() const { return alpm_; }

            [[noreturn]] void fail(alpm_list_t* data = nullptr) const {
                throw std::runtime_error(explain(alpm_, data));
            }

            // Takes pacman's lock.
            void begin(int flags = 0) {
                if (alpm_trans_init(get(), flags) < 0)
                    fail();
                open_ = true;
            }

            // Works out what follows from what was added. False when that is nothing.
            bool prepare() {
                if (!alpm_trans_get_add(get()) && !alpm_trans_get_remove(get()))
                    return false;
                alpm_list_t* data = nullptr;
                if (alpm_trans_prepare(get(), &data) < 0)
                    fail(data);
                for (const Item& item : planned_changes(alpm_))
                    if (item.new_version.empty() &&
                        std::ranges::find(config_.hold_pkgs, item.name) != config_.hold_pkgs.end())
                        throw std::runtime_error("This would remove " + item.name +
                                                 ", which the system needs. Nothing was changed");
                return true;
            }

            void ask(const std::string& text) const {
                if (!text.empty() && session_.observer.ask({text + " Continue?", {"Cancel", "Continue"}, 0}) != 1)
                    throw Declined{};
            }

            void commit() {
                alpm_list_t* data = nullptr;
                if (alpm_trans_commit(get(), &data) < 0) {
                    const bool refused = alpm_errno(get()) == ALPM_ERR_TRANS_HOOK_FAILED;
                    const std::string what = explain(alpm_, data);
                    if (refused) // by a hook that runs before anything is installed
                        throw std::runtime_error("A check before installing failed. No packages were changed: " +
                                                 listed(session_.errors));
                    throw std::runtime_error(session_.committing ? "Installing failed: " + what +
                                                                       ". Some packages may already be updated. Try "
                                                                       "again before you restart"
                                                                 : what);
                }
                if (!session_.errors.empty())
                    session_.observer.follow_up("The changes are made, but something went wrong along the way. Look "
                                                "into it before you restart: " +
                                                listed(session_.errors));
                session_.observer.progress(1, "Finishing up");
            }

        private:
            const PacmanConfig& config_;
            Session session_;
            const Alpm alpm_;
            GCancellable* token_ = nullptr;
            bool open_ = false;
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
            text = "This removes " + listed(removed) + ".";
        if (!changed.empty())
            text += (text.empty() ? "" : " ") + std::string("New since you reviewed it: ") + listed(changed) + ".";
        return text;
    }

    void upgrade_system(const PacmanConfig& config, const std::vector<Item>& approved, Observer& observer) {
        Installer installer(config, observer);
        const Alpm& alpm = installer.alpm();
        observer.progress(0, "Getting the package lists");
        if (alpm_db_update(alpm.get(), alpm.repos(), 0) < 0) {
            if (alpm_errno(alpm.get()) == ALPM_ERR_HANDLE_LOCK)
                installer.fail();
            throw std::runtime_error("Could not get the package lists: " + alpm.error());
        }
        for (auto* db : items<alpm_db_t>(alpm.repos()))
            if (alpm_db_get_valid(db) < 0)
                throw std::runtime_error(std::string("The package list of ") + alpm_db_get_name(db) +
                                         " is damaged: " + alpm.error());

        observer.progress(SYNCED, "Working out what to update");
        installer.begin();
        if (alpm_sync_sysupgrade(alpm.get(), 0) < 0)
            installer.fail();
        if (!installer.prepare())
            return; // already up to date
        installer.ask(unreviewed(planned_changes(alpm), approved));

        // The wording matches pacman's, for whoever reads the log. Arch news is compared with the time of this line.
        alpm_logaction(alpm.get(), "FENRIZ-MAINTENANCE", "starting full system upgrade\n");
        installer.commit();
    }

    void install_dependencies(const PacmanConfig& config,
                              const std::vector<std::string>& dependencies,
                              Observer& observer) {
        Installer installer(config, observer);
        const Alpm& alpm = installer.alpm();
        observer.progress(0, "Getting what the build needs");
        installer.begin(ALPM_TRANS_FLAG_ALLDEPS);
        for (const std::string& dependency : dependencies) {
            if (alpm_find_satisfier(alpm_db_get_pkgcache(alpm.local()), dependency.c_str()))
                continue;
            alpm_pkg_t* pkg = alpm_find_dbs_satisfier(alpm.get(), alpm.repos(), dependency.c_str());
            if (!pkg)
                throw std::runtime_error(dependency + " is not in the Arch repositories");
            // Two dependencies may want the same package.
            if (alpm_add_pkg(alpm.get(), pkg) < 0 && alpm_errno(alpm.get()) != ALPM_ERR_TRANS_DUP_TARGET)
                installer.fail();
        }
        if (!installer.prepare())
            return;
        const std::vector<Item> planned = planned_changes(alpm);
        installer.ask(unreviewed(planned, planned));
        installer.commit();
    }

    void install_files(const PacmanConfig& config, const std::vector<std::string>& files, Observer& observer) {
        Installer installer(config, observer);
        const Alpm& alpm = installer.alpm();
        installer.begin();
        for (const std::string& file : files) {
            alpm_pkg_t* pkg = nullptr;
            if (alpm_pkg_load(alpm.get(), file.c_str(), TRUE, config.file_siglevel, &pkg) < 0)
                throw std::runtime_error(file + ": " + alpm.error());
            if (alpm_add_pkg(alpm.get(), pkg) < 0) {
                const std::string what = alpm.error();
                alpm_pkg_free(pkg);
                throw std::runtime_error(file + ": " + what);
            }
        }
        if (!installer.prepare())
            return;
        const std::vector<Item> planned = planned_changes(alpm);
        installer.ask(unreviewed(planned, planned));
        installer.commit();
    }

    void remove_orphans(const PacmanConfig& config, const std::vector<std::string>& names, Observer& observer) {
        Installer installer(config, observer);
        const Alpm& alpm = installer.alpm();
        installer.begin();
        for (const std::string& name : find_orphans(alpm))
            if (std::ranges::find(names, name) != names.end() &&
                alpm_remove_pkg(alpm.get(), alpm_db_get_pkg(alpm.local(), name.c_str())) < 0)
                installer.fail();
        if (installer.prepare())
            installer.commit();
    }

    void clean_cache(const PacmanConfig& config, Observer& observer) {
        observer.progress(0, "Deleting old downloads");
        const Alpm alpm(config, config.db_path);
        // Holds pacman's lock, so that nothing is taken from under a running one.
        struct Hold {
            alpm_handle_t* handle;
            ~Hold() { alpm_trans_release(handle); }
        };
        if (alpm_trans_init(alpm.get(), 0) < 0)
            throw std::runtime_error(explain(alpm, nullptr));
        const Hold hold{alpm.get()};

        const OldPackages old = find_old_packages(config, alpm);
        size_t failed = 0;
        const auto remove = [&](const std::string& path) {
            std::error_code err;
            observer.log("deleting " + path);
            std::filesystem::remove_all(path, err);
            failed += static_cast<bool>(err);
        };
        for (const std::string& path : old.files) {
            remove(path);
            std::error_code err;
            std::filesystem::remove(path + ".sig", err); // most have none
        }
        for (const std::string& path : old.abandoned)
            remove(path);
        if (failed)
            throw std::runtime_error("Could not delete " + std::to_string(failed) + " files");
    }

} // namespace fenriz::maintenance
