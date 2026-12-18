#include "background.hpp"

#include <glib-unix.h>
#include <json-glib/json-glib.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>

#include "check.hpp"
#include "desktop.hpp"
#include "pacman.hpp"
#include "process.hpp"
#include "system.hpp"

namespace fenriz::maintenance {

    namespace {

        int64_t now() { return g_get_real_time() / G_USEC_PER_SEC; }

        // An upgrade touches the package database many times. A lock left behind by a crash must not hold this up for
        // good, and the checks do not need it.
        void wait_for_pacman() {
            std::filesystem::path lock = PacmanConfig{}.db_path;
            try {
                lock = PacmanConfig::load().db_path;
            } catch (const std::exception& e) {
                g_warning("%s", e.what());
            }
            lock /= "db.lck";
            for (int i = 0; i < 300 && std::filesystem::exists(lock); i++)
                g_usleep(2 * G_USEC_PER_SEC);
        }

        // Some of GLib's monitors start out offline and learn the truth a moment later.
        bool online(GNetworkMonitor* network) {
            for (int i = 0; i < 50 && !g_network_monitor_get_network_available(network); i++) {
                while (g_main_context_iteration(nullptr, FALSE))
                    ;
                g_usleep(G_USEC_PER_SEC / 10);
            }
            return g_network_monitor_get_network_available(network);
        }

        struct Bar {
            GMainLoop* loop = g_main_loop_new(nullptr, FALSE);
            Lines events{STDIN_FILENO};
            std::string shown;

            void show() {
                const Status status = Status::load();
                std::string line = bar_line(status, restart_required(status));
                if (line == shown)
                    return;
                shown = std::move(line);
                puts(shown.c_str());
                fflush(stdout);
            }
        };

        // In a session of its own, so that it outlives the bar.
        void open_window() {
            std::string self = own_path();
            char* argv[] = {self.data(), nullptr};
            GError* err = nullptr;
            if (!g_spawn_async(
                    nullptr,
                    argv,
                    nullptr,
                    static_cast<GSpawnFlags>(G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL),
                    [](gpointer) { setsid(); },
                    nullptr,
                    nullptr,
                    &err)) {
                g_warning("could not open the window: %s", err->message);
                g_error_free(err);
            }
        }

        bool is_click(const std::string& event) {
            g_autoptr(JsonNode) node = json_from_string(event.c_str(), nullptr);
            return node && JSON_NODE_HOLDS_OBJECT(node) &&
                   g_str_equal(json_object_get_string_member_with_default(json_node_get_object(node), "event", ""),
                               "action");
        }

    } // namespace

    bool newly_pending(const Status& before, const Status& after) {
        return (after.updates() && !before.updates()) || (after.firmware() && !before.firmware()) ||
               (!after.restart_boot.empty() && after.restart_boot != before.restart_boot);
    }

    int run_background() {
        // Again if packages changed meanwhile, but not forever: a clock set back leaves them changed in the future.
        for (int round = 0; round < 3; round++) {
            wait_for_pacman();
            const Status known = Status::load();
            const int64_t started = now();
            if (!stale(known, started, packages_changed()))
                return 0;
            GNetworkMonitor* network = g_network_monitor_get_default();
            // Right after an update the count is wrong, and the packages have cost far more than asking again.
            const bool worth_it = packages_changed() > known.checked_at();
            if (!online(network) || (g_network_monitor_get_network_metered(network) && !worth_it))
                return RETRY_LATER;

            const Refresh r = refresh_if_stale();
            if (newly_pending(r.before, r.after) &&
                notify(headline(r.after, !r.after.restart_boot.empty()).c_str(), summary(r.after).c_str(), 60))
                activate_window();
            if (packages_changed() <= started)
                break;
        }
        return 0;
    }

    std::string bar_line(const Status& status, bool restart_required) {
        const size_t count = status.updates() + status.firmware();
        g_autoptr(JsonBuilder) b = json_builder_new();
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "status");
        if (!count && !restart_required)
            json_builder_add_null_value(b);
        else {
            const std::string details = summary(status);
            const auto put = [&b](const char* key, const std::string& value) {
                json_builder_set_member_name(b, key);
                json_builder_add_string_value(b, value.c_str());
            };
            json_builder_begin_object(b);
            put("text", restart_required ? "" : std::to_string(count));
            put("icon",
                restart_required    ? "fenriz-restart-symbolic"
                : status.firmware() ? "software-update-urgent-symbolic"
                                    : "software-update-available-symbolic");
            put("tooltip", headline(status, restart_required) + (details.empty() ? "" : "\n" + details));
            put("action", "open");
            json_builder_end_object(b);
        }
        json_builder_end_object(b);
        g_autoptr(JsonNode) root = json_builder_get_root(b);
        g_autofree char* line = json_to_string(root, FALSE);
        return line;
    }

    int run_bar() {
        Bar bar;
        g_autoptr(GFile) file = g_file_new_for_path(Status::path().c_str());
        g_autoptr(GFileMonitor) monitor = g_file_monitor_file(file, G_FILE_MONITOR_NONE, nullptr, nullptr);
        if (monitor)
            g_signal_connect_swapped(monitor, "changed", G_CALLBACK(+[](Bar* b) { b->show(); }), &bar);
        // Whether a restart is needed is not in the file.
        g_timeout_add_seconds(
            60,
            [](gpointer b) -> gboolean {
                static_cast<Bar*>(b)->show();
                return G_SOURCE_CONTINUE;
            },
            &bar);
        g_unix_fd_add(
            STDIN_FILENO,
            static_cast<GIOCondition>(G_IO_IN | G_IO_HUP),
            [](gint, GIOCondition, gpointer data) -> gboolean {
                Bar& b = *static_cast<Bar*>(data);
                if (!b.events.fill()) {
                    g_main_loop_quit(b.loop);
                    return G_SOURCE_REMOVE;
                }
                while (const auto event = b.events.next())
                    if (is_click(*event))
                        open_window();
                return G_SOURCE_CONTINUE;
            },
            &bar);
        bar.show();
        g_main_loop_run(bar.loop);
        return 0;
    }

} // namespace fenriz::maintenance
