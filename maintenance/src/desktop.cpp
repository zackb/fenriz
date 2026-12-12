#include "desktop.hpp"

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <unistd.h>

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

    void notify(const char* summary, const char* body) {
        GVariant* reply = call(G_BUS_TYPE_SESSION,
                               "org.freedesktop.Notifications",
                               "/org/freedesktop/Notifications",
                               "org.freedesktop.Notifications",
                               "Notify",
                               g_variant_new("(susssasa{sv}i)",
                                             "Maintenance",
                                             0u,
                                             "software-update-available-symbolic",
                                             summary,
                                             body,
                                             nullptr,
                                             nullptr,
                                             -1));
        g_clear_pointer(&reply, g_variant_unref);
    }

} // namespace fenriz::maintenance
