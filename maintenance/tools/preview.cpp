// The window with made-up data, to look at states this machine is not in.
//
//   maintenance_preview healthy|pending|offline|restart|checking [review]
//   maintenance_preview running|notice|question|failed|done
//
// Run it on a throwaway compositor and D-Bus session, not your own: it uses the real application window.

#include <gtk/gtk.h>

#include <stdexcept>
#include <string>

#include "config.hpp"
#include "theme.hpp"
#include "window.hpp"

using namespace fenriz::maintenance;

namespace {

    std::string scenario;
    bool review;
    Window* window;

    Status make() {
        const int64_t now = g_get_real_time() / G_USEC_PER_SEC - 12 * 60;
        Status s;
        for (const char* id : {ARCH, AUR, FLATPAK, FIRMWARE})
            s.sources[id] = {State::Ok, now, {}, {}};
        if (scenario == "checking")
            return {};
        if (scenario == "healthy")
            return s;
        auto add = [&s](const char* id, Item item) { s.sources[id].items.push_back(std::move(item)); };
        add(ARCH, {"", "firefox", "146.0-1", "146.0.1-1", "Fast, Private & Safe Web Browser"});
        add(ARCH, {"", "linux", "7.3.8.arch1-1", "7.3.9.arch1-1", "The Linux kernel and modules"});
        add(ARCH,
            {"",
             "wine-gecko-with-a-very-long-package-name-indeed",
             "1:2.47.4.r1204.gabcdef12-3",
             "1:2.47.5.r1310.gfedcba98-1",
             "A description that goes on for far longer than any window is ever going to have the room to show"});
        add(ARCH, {"", "libnew", "", "1.0-1", "Pulled in as a dependency"});
        add(ARCH, {"", "oldthing", "0.9-2", "", "Replaced by something else"});
        add(AUR, {"", "matcha-client-bin", "1.8.1-1", "1.9.0-1", "Keep your screen awake"});
        add(FLATPAK, {"", "Clocks", "49.0", "51.0", "Keep track of time", "", "user"});
        add(FLATPAK, {"", "org.gtk.Gtk3theme.adw-gtk3", "3.22", "3.22", "", "", "system"});
        add(FIRMWARE,
            {"", "System Firmware", "3.04", "3.05", "", "Fixes a battery drain in sleep.\n• Security fixes", "", true});
        s.news.push_back({"A package needs manual intervention before this upgrade", "https://example.org/", now});
        if (scenario == "offline") {
            s.sources[ARCH].state = State::Error;
            s.sources[ARCH].error = "Could not reach the package servers";
            s.sources[AUR] = {State::Error, now, "Error resolving the AUR", {}};
            s.sources[FIRMWARE] = {State::Error, now, "The firmware service did not answer", {}};
        }
        return s;
    }

    Cleanup cleanup() {
        if (scenario == "healthy")
            return {};
        if (scenario == "offline")
            throw std::runtime_error("made-up failure");
        return {{"/etc/pam.d/sudo.pacnew", "/etc/locale.gen.pacnew", "/etc/mkinitcpio.conf.pacnew"},
                {"python-installer", "go"},
                {"a", "b"},
                2'700'000'000};
    }

    // Stops at the point the scenario is named after. A question waits for its answer, then finishes.
    std::vector<Result> update(const std::vector<Step>&, Observer& o) {
        o.log("update app/org.gnome.clocks/x86_64/stable");
        o.progress(0.4, "Updating 2 of 5: Clocks");
        g_autoptr(GCancellable) token = g_cancellable_new();
        if (scenario == "running")
            o.stoppable(token);
        if (scenario == "notice")
            o.notice("Unplug the device and plug it in again.");
        if (scenario == "running" || scenario == "notice")
            g_usleep(60 * G_USEC_PER_SEC);
        if (scenario == "question" &&
            o.ask({"After this update, an encrypted disk may ask for its recovery key when the computer starts. Have "
                   "the key at hand before you continue.",
                   {"Skip this update", "Continue"}}) == 0)
            return {{FIRMWARE, Result::Cancelled, ""}};
        if (scenario == "failed")
            return {{FLATPAK, Result::Failed, "Clocks: Could not connect to dl.flathub.org"},
                    {FIRMWARE, Result::Done, ""}};
        o.follow_up("Unplug the power cable for ten seconds.");
        return {{FLATPAK, Result::Done, ""}, {FIRMWARE, Result::Done, ""}};
    }

} // namespace

int main(int argc, char** argv) {
    scenario = argc > 1 ? argv[1] : "pending";
    review = argc > 2;
    GtkApplication* app = gtk_application_new("dev.fenriz.Maintenance.Preview", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app,
                     "activate",
                     G_CALLBACK(+[](GtkApplication* app, gpointer) {
                         fenriz::desktop::theme::install(fenriz::desktop::Config::load());
                         window = new Window(app,
                                             {make,
                                              [] {
                                                  if (scenario == "checking")
                                                      g_usleep(60 * G_USEC_PER_SEC);
                                                  return make();
                                              },
                                              cleanup,
                                              [](const Status&) { return scenario == "restart" || scenario == "done"; },
                                              [](const Status&) { return scenario == "checking"; },
                                              update});
                         window->present();
                         if (review)
                             window->show_review();
                         for (const char* s : {"running", "notice", "question", "failed", "done"})
                             if (scenario == s) // once the first look at the system is over
                                 g_timeout_add_once(
                                     300,
                                     [](gpointer) {
                                         window->show_review();
                                         window->start_update();
                                     },
                                     nullptr);
                     }),
                     nullptr);
    const int status = g_application_run(G_APPLICATION(app), 1, argv);
    delete window;
    g_object_unref(app);
    return status;
}
