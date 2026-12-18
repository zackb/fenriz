#include "flatpak.hpp"

#include <flatpak/flatpak.h>

#include <algorithm>
#include <functional>
#include <set>
#include <stdexcept>
#include <utility>

#include "apply.hpp"
#include "check.hpp"

namespace fenriz::maintenance {

    namespace {

        struct Catalogue {
            std::map<std::string, std::string>& versions;
            std::string ref;
            std::string version; // the first release listed is the newest
            bool in_bundle = false;
        };

        void start(GMarkupParseContext*,
                   const char* element,
                   const char** names,
                   const char** values,
                   gpointer data,
                   GError**) {
            auto* c = static_cast<Catalogue*>(data);
            if (g_str_equal(element, "component")) {
                c->ref.clear();
                c->version.clear();
            } else if (g_str_equal(element, "bundle")) {
                c->in_bundle = true;
            } else if (g_str_equal(element, "release") && c->version.empty()) {
                for (int i = 0; names[i]; i++)
                    if (g_str_equal(names[i], "version"))
                        c->version = values[i];
            }
        }

        void text(GMarkupParseContext*, const char* text, gsize size, gpointer data, GError**) {
            auto* c = static_cast<Catalogue*>(data);
            if (c->in_bundle)
                c->ref.append(text, size);
        }

        void end(GMarkupParseContext*, const char* element, gpointer data, GError**) {
            auto* c = static_cast<Catalogue*>(data);
            if (g_str_equal(element, "bundle")) {
                c->in_bundle = false;
            } else if (g_str_equal(element, "component")) {
                if (const auto it = c->versions.find(c->ref); it != c->versions.end())
                    it->second = c->version;
            }
        }

        std::string take(GError* err) {
            const std::string what = err ? err->message : "Unknown error";
            g_clear_error(&err);
            return what;
        }

        // Every system installation, then the user's own.
        struct Installations {
            GPtrArray* list = nullptr;
            Installations() {
                GError* err = nullptr;
                list = flatpak_get_system_installations(nullptr, &err);
                if (!list)
                    throw std::runtime_error(take(err));
                if (FlatpakInstallation* user = flatpak_installation_new_user(nullptr, &err))
                    g_ptr_array_add(list, user); // the array now owns it
                else
                    g_warning("flatpak: no user installation: %s", take(err).c_str());
            }
            ~Installations() { g_ptr_array_unref(list); }
            Installations(const Installations&) = delete;
            Installations& operator=(const Installations&) = delete;
        };

        // The versions `remote` offers. Best effort: a missing catalogue only costs the version text.
        void remote_versions(FlatpakInstallation* installation,
                             const std::string& remote,
                             std::map<std::string, std::string>& versions) {
            GError* err = nullptr;
            if (!flatpak_installation_update_appstream_sync(
                    installation, remote.c_str(), nullptr, nullptr, nullptr, &err))
                g_message("flatpak: %s catalogue: %s", remote.c_str(), take(std::exchange(err, nullptr)).c_str());

            FlatpakRemote* r = flatpak_installation_get_remote_by_name(installation, remote.c_str(), nullptr, nullptr);
            if (!r)
                return;
            GFile* dir = flatpak_remote_get_appstream_dir(r, nullptr);
            GFile* file = dir ? g_file_get_child(dir, "appstream.xml") : nullptr;
            GMappedFile* map = file ? g_mapped_file_new(g_file_peek_path(file), FALSE, nullptr) : nullptr;
            if (map) {
                parse_appstream(g_mapped_file_get_contents(map), g_mapped_file_get_length(map), versions);
                g_mapped_file_unref(map);
            }
            g_clear_object(&file);
            g_clear_object(&dir);
            g_object_unref(r);
        }

        // libflatpak reports no updates when it cannot reach a remote. Throws if none of the remotes answer; a single
        // dead one must not hide the rest.
        void require_network(FlatpakInstallation* installation, GCancellable* token = nullptr) {
            GPtrArray* remotes = flatpak_installation_list_remotes(installation, nullptr, nullptr);
            std::string failure;
            bool reached = false;
            for (guint i = 0; remotes && i < remotes->len && !reached; i++) {
                auto* remote = static_cast<FlatpakRemote*>(remotes->pdata[i]);
                // Bundles leave behind origins that cannot be listed.
                if (flatpak_remote_get_disabled(remote) || flatpak_remote_get_noenumerate(remote))
                    continue;
                GError* err = nullptr;
                GPtrArray* refs = flatpak_installation_list_remote_refs_sync(
                    installation, flatpak_remote_get_name(remote), token, &err);
                reached = refs;
                if (refs)
                    g_ptr_array_unref(refs);
                else
                    failure = take(err);
            }
            if (remotes)
                g_ptr_array_unref(remotes);
            if (!reached && !failure.empty())
                throw std::runtime_error(failure);
        }

        void check_installation(FlatpakInstallation* installation, std::vector<Item>& items) {
            require_network(installation);
            GError* err = nullptr;
            GPtrArray* refs = flatpak_installation_list_installed_refs_for_update(installation, nullptr, &err);
            if (!refs)
                throw std::runtime_error(take(err));

            const char* scope = flatpak_installation_get_is_user(installation) ? "user" : "system";
            std::map<std::string, std::map<std::string, std::string>> remotes; // remote -> ref -> version
            const size_t first = items.size();
            std::vector<std::string> origins;
            for (guint i = 0; i < refs->len; i++) {
                auto* ref = static_cast<FlatpakInstalledRef*>(refs->pdata[i]);
                const char* name = flatpak_installed_ref_get_appdata_name(ref);
                const char* version = flatpak_installed_ref_get_appdata_version(ref);
                const char* summary = flatpak_installed_ref_get_appdata_summary(ref);
                char* id = flatpak_ref_format_ref(FLATPAK_REF(ref));
                Item item;
                item.id = id;
                item.name = name ? name : flatpak_ref_get_name(FLATPAK_REF(ref));
                // Runtimes carry no version of their own; the branch is what tells them apart.
                item.old_version = version ? version : flatpak_ref_get_branch(FLATPAK_REF(ref));
                item.description = summary ? summary : "";
                item.scope = scope;
                g_free(id);
                origins.push_back(flatpak_installed_ref_get_origin(ref));
                remotes[origins.back()][item.id];
                items.push_back(std::move(item));
            }
            g_ptr_array_unref(refs);

            for (auto& [remote, versions] : remotes)
                remote_versions(installation, remote, versions);
            for (size_t i = first; i < items.size(); i++) {
                const std::string& version = remotes[origins[i - first]][items[i].id];
                items[i].new_version = version.empty() ? items[i].old_version : version;
            }
        }

    } // namespace

    void parse_appstream(const char* xml, size_t size, std::map<std::string, std::string>& versions) {
        static constexpr GMarkupParser parser = {start, end, text, nullptr, nullptr};
        Catalogue catalogue{versions, {}, {}};
        GMarkupParseContext* context =
            g_markup_parse_context_new(&parser, static_cast<GMarkupParseFlags>(0), &catalogue, nullptr);
        GError* err = nullptr;
        if (!g_markup_parse_context_parse(context, xml, static_cast<gssize>(size), &err))
            g_message("flatpak: catalogue: %s", take(err).c_str());
        g_markup_parse_context_free(context);
    }

    std::vector<Item> check_flatpak() {
        std::vector<Item> items;
        const Installations installations;
        for (guint i = 0; i < installations.list->len; i++)
            check_installation(static_cast<FlatpakInstallation*>(installations.list->pdata[i]), items);
        return items;
    }

    namespace {

        // One transaction, as its signal handlers see it.
        struct Run {
            Observer& observer;
            GCancellable* token;
            std::map<std::string, std::string> names; // ref -> what the user knows it by
            double base, share;                       // this installation's part of the step
            const char* verb;                         // "Updating"
            guint total = 0, started = 0;
            std::string current = {};
            std::vector<std::string> failures = {};
            bool denied = false;
            size_t done = 0;

            std::string name(FlatpakTransactionOperation* op) const {
                const std::string ref = flatpak_transaction_operation_get_ref(op);
                if (const auto it = names.find(ref); it != names.end())
                    return it->second;
                const size_t from = ref.find('/') + 1; // kind/name/arch/branch
                return ref.substr(from, ref.find('/', from) - from);
            }

            void report(double fraction) const {
                const double done = total ? (started - 1 + fraction) / total : 0;
                observer.progress(base + share * done,
                                  std::string(verb) + " " + std::to_string(started) + " of " + std::to_string(total) +
                                      ": " + current);
            }
        };

        void on_progress(FlatpakTransactionProgress* progress, Run* run) {
            run->report(flatpak_transaction_progress_get_progress(progress) / 100.0);
        }

        gboolean on_ready(FlatpakTransaction* transaction, Run* run) {
            GList* operations = flatpak_transaction_get_operations(transaction);
            run->total = g_list_length(operations);
            g_list_free_full(operations, g_object_unref);
            return TRUE;
        }

        void on_operation(FlatpakTransaction*,
                          FlatpakTransactionOperation* op,
                          FlatpakTransactionProgress* progress,
                          Run* run) {
            run->started++;
            run->total = std::max(run->total, run->started);
            run->current = run->name(op);
            run->observer.log(std::string(flatpak_transaction_operation_type_to_string(
                                  flatpak_transaction_operation_get_operation_type(op))) +
                              " " + flatpak_transaction_operation_get_ref(op));
            run->report(0);
            g_signal_connect(progress, "changed", G_CALLBACK(on_progress), run);
        }

        void on_done(FlatpakTransaction*, FlatpakTransactionOperation*, const char*, int, Run* run) { run->done++; }

        // TRUE carries on with the rest.
        gboolean on_error(FlatpakTransaction*,
                          FlatpakTransactionOperation* op,
                          const GError* error,
                          FlatpakTransactionErrorDetails,
                          Run* run) {
            if (g_error_matches(error, FLATPAK_ERROR, FLATPAK_ERROR_SKIPPED))
                return TRUE;
            run->observer.log(run->name(op) + ": " + error->message);
            if (g_cancellable_is_cancelled(run->token))
                return FALSE;
            if (g_error_matches(error, FLATPAK_ERROR, FLATPAK_ERROR_PERMISSION_DENIED)) {
                run->denied = true; // every further one would ask for the password again
                return FALSE;
            }
            run->failures.push_back(run->name(op) + ": " + error->message);
            return TRUE;
        }

        using Add = std::function<gboolean(FlatpakTransaction*, const char* ref, GError**)>;

        // `add` says what to do with each item.
        void run_transaction(FlatpakInstallation* installation,
                             const std::vector<Item>& items,
                             const Add& add,
                             Run& run) {
            GError* err = nullptr;
            FlatpakTransaction* transaction = flatpak_transaction_new_for_installation(installation, nullptr, &err);
            if (!transaction)
                throw std::runtime_error(take(err));
            flatpak_transaction_add_default_dependency_sources(transaction);
            for (const Item& item : items) {
                if (!add(transaction, item.id.c_str(), &err))
                    run.failures.push_back(item.name + ": " + take(std::exchange(err, nullptr)));
                run.names[item.id] = item.name;
            }
            g_signal_connect(transaction, "ready", G_CALLBACK(on_ready), &run);
            g_signal_connect(transaction, "new-operation", G_CALLBACK(on_operation), &run);
            g_signal_connect(transaction, "operation-done", G_CALLBACK(on_done), &run);
            g_signal_connect(transaction, "operation-error", G_CALLBACK(on_error), &run);
            const bool ok =
                flatpak_transaction_is_empty(transaction) || flatpak_transaction_run(transaction, run.token, &err);
            g_object_unref(transaction);
            if (!ok && g_cancellable_is_cancelled(run.token)) {
                g_clear_error(&err);
                throw Stopped{};
            }
            if (run.denied) {
                g_clear_error(&err);
                throw Declined{};
            }
            // The operations that failed already said why.
            if (!ok && run.failures.empty())
                throw std::runtime_error(take(err));
            g_clear_error(&err);
        }

        bool holds(FlatpakInstallation* installation, const Item& item) {
            if ((item.scope == "user") != (flatpak_installation_get_is_user(installation) != FALSE))
                return false;
            FlatpakRef* ref = flatpak_ref_parse(item.id.c_str(), nullptr);
            if (!ref)
                return false;
            FlatpakInstalledRef* installed = flatpak_installation_get_installed_ref(installation,
                                                                                    flatpak_ref_get_kind(ref),
                                                                                    flatpak_ref_get_name(ref),
                                                                                    flatpak_ref_get_arch(ref),
                                                                                    flatpak_ref_get_branch(ref),
                                                                                    nullptr,
                                                                                    nullptr);
            g_object_unref(ref);
            const bool found = installed;
            g_clear_object(&installed);
            return found;
        }

        // The unused refs of one installation. The caller owns the array.
        GPtrArray* list_unused(FlatpakInstallation* installation) {
            GError* err = nullptr;
            GPtrArray* refs = flatpak_installation_list_unused_refs(installation, nullptr, nullptr, &err);
            if (!refs)
                throw std::runtime_error(take(err));
            return refs;
        }

        std::set<std::string> unused_ids(FlatpakInstallation* installation) {
            std::set<std::string> ids;
            g_autoptr(GPtrArray) refs = list_unused(installation);
            for (guint i = 0; i < refs->len; i++) {
                g_autofree char* id = flatpak_ref_format_ref(static_cast<FlatpakRef*>(refs->pdata[i]));
                ids.insert(id);
            }
            return ids;
        }

        void transact(const std::vector<Item>& items, Observer& observer, bool remove) {
            const Installations installations;
            std::vector<std::pair<FlatpakInstallation*, std::vector<Item>>> work;
            size_t found = 0;
            for (guint i = 0; i < installations.list->len; i++) {
                auto* installation = static_cast<FlatpakInstallation*>(installations.list->pdata[i]);
                const std::set<std::string> unused = remove ? unused_ids(installation) : std::set<std::string>{};
                std::vector<Item> here;
                std::ranges::copy_if(items, std::back_inserter(here), [&](const Item& item) {
                    return holds(installation, item) && (!remove || unused.contains(item.id));
                });
                found += here.size();
                if (!here.empty())
                    work.emplace_back(installation, std::move(here));
            }
            if (!found)
                throw std::runtime_error(remove ? "These runtimes are gone already, or in use again"
                                                : "These apps are no longer installed");
            const Add add = [remove](FlatpakTransaction* transaction, const char* ref, GError** err) {
                return remove ? flatpak_transaction_add_uninstall(transaction, ref, err)
                              : flatpak_transaction_add_update(transaction, ref, nullptr, nullptr, err);
            };

            g_autoptr(GCancellable) token = g_cancellable_new();
            observer.stoppable(token);
            std::vector<std::string> failures;
            size_t done = 0;
            bool denied = false;
            double base = 0;
            for (const auto& [installation, here] : work) {
                const double share = static_cast<double>(here.size()) / static_cast<double>(found);
                Run run{observer, token, {}, base, share, remove ? "Removing" : "Updating"};
                // One installation that fails or is refused does not keep the others from their updates.
                try {
                    if (!remove)
                        require_network(installation, token); // without one, libflatpak blames a missing runtime
                    run_transaction(installation, here, add, run);
                } catch (const Declined&) {
                    denied = true;
                } catch (const std::runtime_error& e) {
                    if (g_cancellable_is_cancelled(token))
                        throw Stopped{};
                    failures.emplace_back(e.what());
                }
                done += run.done;
                failures.insert(failures.end(), run.failures.begin(), run.failures.end());
                base += share;
            }
            if (denied && !done && failures.empty())
                throw Declined{};
            if (denied)
                observer.follow_up(remove ? "Some runtimes were not removed, because permission was refused."
                                          : "Some apps were not updated, because permission was refused.");
            if (failures.empty())
                return;
            std::string what;
            for (const std::string& f : failures)
                what += (what.empty() ? "" : "\n") + f;
            if (done)
                throw PartlyDone(what);
            throw std::runtime_error(what);
        }

    } // namespace

    void apply_flatpak(const std::vector<Item>& items, Observer& observer) {
        observer.progress(0, "Preparing Flatpak updates");
        transact(items, observer, false);
    }

    void remove_runtimes(const std::vector<Item>& items, Observer& observer) {
        observer.progress(0, "Removing unused Flatpak runtimes");
        transact(items, observer, true);
    }

    Runtimes find_unused_runtimes() {
        Runtimes unused;
        const Installations installations;
        for (guint i = 0; i < installations.list->len; i++) {
            auto* installation = static_cast<FlatpakInstallation*>(installations.list->pdata[i]);
            g_autoptr(GPtrArray) refs = list_unused(installation);
            for (guint j = 0; j < refs->len; j++) {
                auto* ref = static_cast<FlatpakRef*>(refs->pdata[j]);
                g_autofree char* id = flatpak_ref_format_ref(ref);
                const std::string name = flatpak_ref_get_name(ref);
                unused.items.push_back({.id = id,
                                        .name = name + " " + flatpak_ref_get_branch(ref),
                                        .scope = flatpak_installation_get_is_user(installation) ? "user" : "system"});
                unused.size +=
                    static_cast<int64_t>(flatpak_installed_ref_get_installed_size(FLATPAK_INSTALLED_REF(ref)));
            }
        }
        return unused;
    }

} // namespace fenriz::maintenance
