#include "desktop.hpp"

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <unistd.h>

#include <initializer_list>

namespace fenriz::maintenance {

    namespace {

        // Blocking. Null on failure, which is logged. Takes a floating `args`.
        GVariant* call(GBusType type,
                       const char* name,
                       const char* path,
                       const char* interface,
                       const char* method,
                       GVariant* args,
                       GUnixFDList** fds = nullptr) {
            g_variant_ref_sink(args);
            GError* err = nullptr;
            GVariant* reply = nullptr;
            if (GDBusConnection* bus = g_bus_get_sync(type, nullptr, &err)) {
                reply = g_dbus_connection_call_with_unix_fd_list_sync(bus,
                                                                      name,
                                                                      path,
                                                                      interface,
                                                                      method,
                                                                      args,
                                                                      nullptr,
                                                                      G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION,
                                                                      -1,
                                                                      nullptr,
                                                                      fds,
                                                                      nullptr,
                                                                      &err);
                g_object_unref(bus);
            }
            if (err) {
                g_warning("%s: %s", method, err->message);
                g_error_free(err);
            }
            g_variant_unref(args);
            return reply;
        }

        constexpr const char* LOGIND = "org.freedesktop.login1";
        constexpr const char* LOGIND_PATH = "/org/freedesktop/login1";
        constexpr const char* LOGIND_MANAGER = "org.freedesktop.login1.Manager";

    } // namespace

    Inhibitor::Inhibitor(const char* why) {
        GUnixFDList* fds = nullptr;
        GVariant* reply =
            call(G_BUS_TYPE_SYSTEM,
                 LOGIND,
                 LOGIND_PATH,
                 LOGIND_MANAGER,
                 "Inhibit",
                 g_variant_new("(ssss)", "shutdown:sleep:handle-lid-switch", "Fenriz Maintenance", why, "block"),
                 &fds);
        if (reply && fds)
            fd_ = g_unix_fd_list_get(fds, 0, nullptr);
        g_clear_object(&fds);
        g_clear_pointer(&reply, g_variant_unref);
    }

    Inhibitor::~Inhibitor() {
        if (fd_ >= 0)
            close(fd_);
    }

    void restart_computer() {
        GVariant* reply =
            call(G_BUS_TYPE_SYSTEM, LOGIND, LOGIND_PATH, LOGIND_MANAGER, "Reboot", g_variant_new("(b)", TRUE));
        g_clear_pointer(&reply, g_variant_unref);
    }

    bool notify(const char* summary, const char* body, int wait_seconds) {
        constexpr const char* NAME = "org.freedesktop.Notifications";
        struct Click {
            GMainLoop* loop = g_main_loop_new(nullptr, FALSE);
            guint32 id = 0;
            bool clicked = false;
            ~Click() { g_main_loop_unref(loop); }
        } click;

        g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
        guint signals = 0;
        if (bus && wait_seconds)
            signals = g_dbus_connection_signal_subscribe(
                bus,
                NAME,
                NAME,
                nullptr, // ActionInvoked and NotificationClosed, both with the id first
                "/org/freedesktop/Notifications",
                nullptr,
                G_DBUS_SIGNAL_FLAGS_NONE,
                [](GDBusConnection*,
                   const char*,
                   const char*,
                   const char*,
                   const char* signal,
                   GVariant* args,
                   gpointer data) {
                    auto* c = static_cast<Click*>(data);
                    g_autoptr(GVariant) id = g_variant_get_child_value(args, 0);
                    if (!g_variant_is_of_type(id, G_VARIANT_TYPE_UINT32) || g_variant_get_uint32(id) != c->id)
                        return;
                    c->clicked |= g_str_equal(signal, "ActionInvoked") != FALSE;
                    g_main_loop_quit(c->loop);
                },
                &click,
                nullptr);

        GVariantBuilder actions;
        g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
        if (wait_seconds)
            for (const char* s : {"default", "Open"})
                g_variant_builder_add(&actions, "s", s);
        g_autoptr(GVariant) reply = call(G_BUS_TYPE_SESSION,
                                         NAME,
                                         "/org/freedesktop/Notifications",
                                         NAME,
                                         "Notify",
                                         g_variant_new("(susssasa{sv}i)",
                                                       "Maintenance",
                                                       0u,
                                                       "software-update-available-symbolic",
                                                       summary,
                                                       body,
                                                       &actions,
                                                       nullptr,
                                                       -1));
        if (reply && signals) {
            g_variant_get(reply, "(u)", &click.id);
            g_timeout_add_seconds_full(
                G_PRIORITY_DEFAULT,
                static_cast<guint>(wait_seconds),
                [](gpointer loop) -> gboolean {
                    g_main_loop_quit(static_cast<GMainLoop*>(loop));
                    return G_SOURCE_REMOVE;
                },
                g_main_loop_ref(click.loop), // a click ends the wait before this does
                [](gpointer loop) { g_main_loop_unref(static_cast<GMainLoop*>(loop)); });
            g_main_loop_run(click.loop);
        }
        if (signals)
            g_dbus_connection_signal_unsubscribe(bus, signals);
        return click.clicked;
    }

    void activate_window() {
        g_autoptr(GVariant) reply = call(G_BUS_TYPE_SESSION,
                                         "dev.fenriz.Maintenance",
                                         "/dev/fenriz/Maintenance",
                                         "org.freedesktop.Application",
                                         "Activate",
                                         g_variant_new("(a{sv})", nullptr));
    }

    namespace {

        constexpr const char* UNITS[] = {"fenriz-maintenance.timer", "fenriz-maintenance.path"};

        GVariant* systemd(const char* method, GVariant* args) {
            return call(G_BUS_TYPE_SESSION,
                        "org.freedesktop.systemd1",
                        "/org/freedesktop/systemd1",
                        "org.freedesktop.systemd1.Manager",
                        method,
                        args);
        }

    } // namespace

    Background background_checks() {
        g_autoptr(GVariant) reply = systemd("GetUnitFileState", g_variant_new("(s)", UNITS[0]));
        if (!reply)
            return Background::NotInstalled;
        const char* state = nullptr;
        g_variant_get(reply, "(&s)", &state);
        return g_str_equal(state, "enabled") ? Background::On : Background::Off;
    }

    void set_background_checks(bool on) {
        GVariantBuilder units;
        g_variant_builder_init(&units, G_VARIANT_TYPE("as"));
        for (const char* unit : UNITS)
            g_variant_builder_add(&units, "s", unit);
        g_autoptr(GVariant) changed = on ? systemd("EnableUnitFiles", g_variant_new("(asbb)", &units, FALSE, FALSE))
                                         : systemd("DisableUnitFiles", g_variant_new("(asb)", &units, FALSE));
        if (!changed)
            return;
        g_autoptr(GVariant) reloaded = systemd("Reload", g_variant_new("()"));
        for (const char* unit : UNITS)
            g_autoptr(GVariant) job = systemd(on ? "StartUnit" : "StopUnit", g_variant_new("(ss)", unit, "replace"));
    }

} // namespace fenriz::maintenance
