#include "firmware.hpp"

#include <fwupd.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <span>
#include <stdexcept>
#include <utility>

#include "apply.hpp"
#include "check.hpp"

namespace fenriz::maintenance {

    namespace {

        std::string text(const char* s) { return s ? s : ""; }

        // A client whose signals arrive on this thread, rather than in the window's main loop.
        class Client {
        public:
            Client() : context_(g_main_context_new()), client_(fwupd_client_new()) {
                g_main_context_push_thread_default(context_);
                fwupd_client_set_main_context(client_, context_);
                bus_ = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr); // the connection libfwupd uses too
                if (bus_)
                    filter_ = g_dbus_connection_add_filter(bus_, on_message, &errors_, nullptr);
            }
            ~Client() {
                if (bus_)
                    g_dbus_connection_remove_filter(bus_, filter_);
                g_clear_object(&bus_);
                g_object_unref(client_);
                g_main_context_pop_thread_default(context_);
                g_main_context_unref(context_);
            }
            Client(const Client&) = delete;
            Client& operator=(const Client&) = delete;

            FwupdClient* get() const { return client_; }

            // What the daemon said went wrong. libfwupd 2.1 turns every error reply into NOT_SUPPORTED, so this comes
            // from the reply itself. Takes `err`.
            std::pair<FwupdError, std::string> take(GError* err) {
                std::string name;
                {
                    const std::lock_guard guard(errors_.mutex);
                    name = std::exchange(errors_.last, {});
                }
                const std::string what = err ? err->message : "Unknown error";
                const FwupdError own =
                    err && err->domain == FWUPD_ERROR ? static_cast<FwupdError>(err->code) : FWUPD_ERROR_INTERNAL;
                g_clear_error(&err);
                return {name.empty() ? own : fwupd_error_from_string(name.c_str()), what};
            }

        private:
            struct Errors {
                std::mutex mutex;
                std::string last;
            };

            // Runs on GDBus's own thread, before the reply is handed on.
            static GDBusMessage* on_message(GDBusConnection*, GDBusMessage* message, gboolean incoming, gpointer data) {
                const char* name = incoming ? g_dbus_message_get_error_name(message) : nullptr;
                if (name && g_str_has_prefix(name, "org.freedesktop.fwupd.")) {
                    auto* errors = static_cast<Errors*>(data);
                    const std::lock_guard guard(errors->mutex);
                    errors->last = name;
                }
                return message;
            }

            GMainContext* context_;
            FwupdClient* client_;
            GDBusConnection* bus_ = nullptr;
            guint filter_ = 0;
            Errors errors_;
        };

        // fwupd is running or can be started.
        bool installed() {
            GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
            if (!bus)
                return false;
            GError* err = nullptr;
            GVariant* reply = g_dbus_connection_call_sync(bus,
                                                          "org.freedesktop.fwupd",
                                                          "/",
                                                          "org.freedesktop.DBus.Peer",
                                                          "Ping",
                                                          nullptr,
                                                          nullptr,
                                                          G_DBUS_CALL_FLAGS_NONE,
                                                          -1,
                                                          nullptr,
                                                          &err);
            const bool missing = g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN);
            g_clear_pointer(&reply, g_variant_unref);
            g_clear_error(&err);
            g_object_unref(bus);
            return !missing;
        }

    } // namespace

    std::string plain_text(const std::string& markup) {
        std::string stripped;
        for (size_t i = 0; i < markup.size();) {
            if (markup[i] != '<') {
                stripped += markup[i++];
                continue;
            }
            const size_t close = markup.find('>', i);
            if (close == std::string::npos)
                break;
            const std::string tag = markup.substr(i + 1, close - i - 1);
            if (tag == "li")
                stripped += "• ";
            else if (tag == "/p" || tag == "/li")
                stripped += '\n';
            i = close + 1;
        }
        for (const auto& [entity, c] :
             {std::pair{"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}, {"&amp;", '&'}})
            for (size_t at = 0; (at = stripped.find(entity, at)) != std::string::npos; at++)
                stripped.replace(at, strlen(entity), 1, c);
        while (!stripped.empty() && g_ascii_isspace(stripped.back()))
            stripped.pop_back();
        return stripped;
    }

    namespace {

        // Gets a new list of releases where ours is old. fwupd does this by itself only if a timer is enabled that Arch
        // leaves off, and answers from the old list without a word.
        void refresh_remotes(Client& client) {
            GError* err = nullptr;
            g_autoptr(GPtrArray) remotes = fwupd_client_get_remotes(client.get(), nullptr, &err);
            if (!remotes)
                throw std::runtime_error(client.take(err).second);
            for (guint i = 0; i < remotes->len; i++) {
                auto* remote = static_cast<FwupdRemote*>(remotes->pdata[i]);
                if (fwupd_remote_get_kind(remote) != FWUPD_REMOTE_KIND_DOWNLOAD ||
                    !fwupd_remote_has_flag(remote, FWUPD_REMOTE_FLAG_ENABLED) || !fwupd_remote_needs_refresh(remote))
                    continue;
                if (!fwupd_client_refresh_remote(client.get(), remote, FWUPD_CLIENT_DOWNLOAD_FLAG_NONE, nullptr, &err))
                    throw std::runtime_error("Could not get the list of firmware updates: " + client.take(err).second);
            }
        }

    } // namespace

    Firmware check_firmware() {
        if (!installed())
            throw Unavailable{};
        Firmware firmware;
        Client client;
        GError* err = nullptr;
        g_autoptr(GPtrArray) devices = fwupd_client_get_devices(client.get(), nullptr, &err);
        if (!devices) {
            const auto [code, what] = client.take(err);
            if (code == FWUPD_ERROR_NOTHING_TO_DO)
                return firmware;
            throw std::runtime_error(what);
        }

        const std::span all(reinterpret_cast<FwupdDevice**>(devices->pdata), devices->len);
        if (std::ranges::any_of(
                all, [](FwupdDevice* d) { return fwupd_device_has_flag(d, FWUPD_DEVICE_FLAG_UPDATABLE) != FALSE; }))
            refresh_remotes(client);

        for (guint i = 0; i < devices->len; i++) {
            auto* device = static_cast<FwupdDevice*>(devices->pdata[i]);
            if (fwupd_device_get_update_state(device) == FWUPD_UPDATE_STATE_NEEDS_REBOOT)
                firmware.restart_pending = true;
            if (!fwupd_device_has_flag(device, FWUPD_DEVICE_FLAG_UPDATABLE))
                continue;
            GPtrArray* releases = fwupd_client_get_upgrades(client.get(), fwupd_device_get_id(device), nullptr, &err);
            if (!releases) {
                const auto [code, what] = client.take(std::exchange(err, nullptr));
                if (code != FWUPD_ERROR_NOTHING_TO_DO && code != FWUPD_ERROR_NOT_SUPPORTED)
                    g_warning("firmware: %s: %s", fwupd_device_get_name(device), what.c_str());
                continue;
            }
            if (releases->len > 0) {
                auto* release = static_cast<FwupdRelease*>(releases->pdata[0]); // newest first
                Item item;
                item.id = fwupd_device_get_id(device);
                item.name = text(fwupd_device_get_name(device));
                item.old_version = text(fwupd_device_get_version(device));
                item.new_version = text(fwupd_release_get_version(release));
                item.description = text(fwupd_release_get_summary(release));
                item.notes = plain_text(text(fwupd_release_get_description(release)));
                item.restart = fwupd_device_has_flag(device, FWUPD_DEVICE_FLAG_NEEDS_REBOOT);
                firmware.items.push_back(std::move(item));
            }
            g_ptr_array_unref(releases);
        }
        return firmware;
    }

    namespace {

        struct Flash {
            Observer& observer;
            FwupdClient* client;
            double base, share;
            std::string name;
            FlashProgress phases = {};

            void report() {
                const char* verb = "Updating ";
                switch (fwupd_client_get_status(client)) {
                case FWUPD_STATUS_DOWNLOADING:
                    verb = "Downloading the update for ";
                    break;
                case FWUPD_STATUS_WAITING_FOR_AUTH:
                    verb = "Waiting for your password to update ";
                    break;
                case FWUPD_STATUS_DEVICE_VERIFY:
                    verb = "Checking ";
                    break;
                case FWUPD_STATUS_DEVICE_RESTART:
                    verb = "Restarting ";
                    break;
                default:
                    break;
                }
                const bool downloading = fwupd_client_get_status(client) == FWUPD_STATUS_DOWNLOADING;
                observer.progress(base + share * phases.at(downloading, fwupd_client_get_percentage(client)),
                                  verb + name);
            }
        };

        void on_request(FwupdClient*, FwupdRequest* request, Flash* flash) {
            const std::string message = text(fwupd_request_get_message(request));
            flash->observer.log("request: " + message);
            if (fwupd_request_get_kind(request) == FWUPD_REQUEST_KIND_IMMEDIATE)
                flash->observer.notice(message);
            else
                flash->observer.follow_up(message);
        }

        [[noreturn]] void fail(Client& client, GError* err) {
            const auto [code, what] = client.take(err);
            switch (code) {
            case FWUPD_ERROR_AUTH_FAILED:
            case FWUPD_ERROR_AUTH_EXPIRED:
            case FWUPD_ERROR_PERMISSION_DENIED:
                throw Declined{};
            case FWUPD_ERROR_AC_POWER_REQUIRED:
                throw std::runtime_error("Plug the computer in and try again");
            case FWUPD_ERROR_BATTERY_LEVEL_TOO_LOW:
                throw std::runtime_error("The battery is too low. Charge it and try again");
            default:
                throw std::runtime_error(what);
            }
        }

        void confirm(Observer& observer, const std::string& text) {
            if (observer.ask({text, {"Skip this update", "Continue"}, 0}) != 1)
                throw Declined{};
        }

        // The release the user reviewed, or null when fwupd no longer offers it.
        FwupdRelease* find_release(GPtrArray* releases, const std::string& version) {
            for (guint i = 0; releases && i < releases->len; i++) {
                auto* release = static_cast<FwupdRelease*>(releases->pdata[i]);
                if (text(fwupd_release_get_version(release)) == version)
                    return release;
            }
            return nullptr;
        }

        void flash_device(Client& client, const Item& item, Flash& flash) {
            GError* err = nullptr;
            g_autoptr(FwupdDevice) device = fwupd_client_get_device_by_id(client.get(), item.id.c_str(), nullptr, &err);
            if (!device)
                fail(client, err);
            g_autoptr(GPtrArray) releases = fwupd_client_get_upgrades(client.get(), item.id.c_str(), nullptr, &err);
            if (!releases)
                fail(client, err);
            FwupdRelease* release = find_release(releases, item.new_version);
            if (!release)
                throw std::runtime_error("Version " + item.new_version + " is no longer offered. Check again");

            if (fwupd_device_has_flag(device, FWUPD_DEVICE_FLAG_AFFECTS_FDE))
                confirm(flash.observer,
                        "After this update, an encrypted disk may ask for its recovery key when the computer starts. "
                        "Have the key at hand before you continue.");
            if (const std::string steps = plain_text(text(fwupd_release_get_detach_caption(release))); !steps.empty())
                confirm(flash.observer, steps);

            if (!fwupd_client_install_release(client.get(),
                                              device,
                                              release,
                                              FWUPD_INSTALL_FLAG_NONE,
                                              FWUPD_CLIENT_DOWNLOAD_FLAG_NONE,
                                              nullptr,
                                              &err))
                fail(client, err);
        }

    } // namespace

    void apply_firmware(const std::vector<Item>& items, Observer& observer) {
        observer.progress(0, "Preparing firmware updates");
        Client client;
        GError* err = nullptr;
        // fwupd refuses devices that need something the client cannot show.
        const auto features =
            static_cast<FwupdFeatureFlags>(FWUPD_FEATURE_FLAG_DETACH_ACTION | FWUPD_FEATURE_FLAG_UPDATE_ACTION |
                                           FWUPD_FEATURE_FLAG_REQUESTS | FWUPD_FEATURE_FLAG_REQUESTS_NON_GENERIC |
                                           FWUPD_FEATURE_FLAG_FDE_WARNING | FWUPD_FEATURE_FLAG_ALLOW_AUTHENTICATION);
        if (!fwupd_client_set_feature_flags(client.get(), features, nullptr, &err))
            fail(client, err);

        std::string failures;
        size_t declined = 0, installed = 0;
        for (size_t i = 0; i < items.size(); i++) {
            const double share = 1.0 / static_cast<double>(items.size());
            Flash flash{observer, client.get(), static_cast<double>(i) * share, share, items[i].name};
            observer.log(items[i].name + " " + items[i].old_version + " -> " + items[i].new_version);
            g_signal_connect(client.get(), "device-request", G_CALLBACK(on_request), &flash);
            for (const char* property : {"notify::status", "notify::percentage"})
                g_signal_connect(client.get(),
                                 property,
                                 G_CALLBACK(+[](FwupdClient*, GParamSpec*, Flash* f) { f->report(); }),
                                 &flash);
            try {
                flash_device(client, items[i], flash);
                installed++;
            } catch (const Declined&) {
                declined++;
                observer.log("skipped");
            } catch (const std::runtime_error& e) {
                failures += (failures.empty() ? "" : "\n") + items[i].name + ": " + e.what();
            }
            g_signal_handlers_disconnect_by_data(client.get(), &flash);
            observer.notice("");
        }
        if (!failures.empty() && installed)
            throw PartlyDone(failures);
        if (!failures.empty())
            throw std::runtime_error(failures);
        if (declined == items.size())
            throw Declined{};
    }

} // namespace fenriz::maintenance
