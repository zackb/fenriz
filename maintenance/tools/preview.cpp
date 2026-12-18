// The window with made-up data, to look at states this machine is not in.
//
//   maintenance_preview SCENARIO [LABEL]...   presses the buttons with these labels, one after the other. "activate"
//                                             stands for starting the program again, "scroll" scrolls down
// Scenarios: healthy pending changes offline restart checking moving (the check finds other things after three
// seconds), and for what follows "Review and update" "Update":
// running notice question failed partly done

#include <gtk/gtk.h>

#include <atomic>
#include <deque>
#include <stdexcept>
#include <string>

#include "config.hpp"
#include "theme.hpp"
#include "window.hpp"

using namespace fenriz::maintenance;

namespace {

    std::string scenario;
    std::deque<std::string> presses;
    std::atomic<Background> background = Background::Off;
    GtkApplication* application = nullptr;
    std::atomic<bool> moved = false; // the facts have changed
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
        add(AUR,
            {"", "matcha-client-bin", "1.8.1-1", "1.9.0-1", "Keep your screen awake", "", "", "matcha-client-bin"});
        add(FLATPAK, {"", "Clocks", "49.0", "51.0", "Keep track of time", "", "user"});
        add(FLATPAK, {"", "org.gtk.Gtk3theme.adw-gtk3", "3.22", "3.22", "", "", "system"});
        add(FIRMWARE,
            {"",
             "System Firmware",
             "3.04",
             "3.05",
             "",
             "Fixes a battery drain in sleep.\n• Security fixes",
             "",
             "",
             "",
             true});
        s.news.push_back({"A package needs manual intervention before this upgrade", "https://example.org/", now});
        if (scenario == "moving" && moved) {
            add(ARCH, {"", "surprise", "1-1", "2-1", "Found while the page was open"});
            add(AUR, {"", "late-bin", "1-1", "2-1", "Found while the page was open", "", "", "late-bin"});
        }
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
                scenario == "moving" && moved ? std::vector<std::string>{"python-installer", "go", "surprise"}
                                              : std::vector<std::string>{"python-installer", "go"},
                548'000,
                {{"a", "b"}, {}, 7'960'000'000},
                {{"yay"}, 4'700'000'000},
                {{.id = "r", .name = "org.freedesktop.Platform.GL.default 25.08"},
                 {.id = "s", .name = "org.freedesktop.Platform.codecs-extra 25.08-extra"}},
                967'000'000};
    }

    // Stops at the point the scenario is named after. A question waits for its answer, then finishes.
    std::vector<Result> update(const std::vector<Step>& steps, Observer& o) {
        if (scenario == "moving")
            for (const Step& s : steps)
                for (const Item& item : s.items)
                    g_print("install %s %s\n", s.id.c_str(), item.name.c_str());
        if (steps.front().id == DOWNLOADS && (scenario == "pending" || scenario == "moving")) {
            std::vector<Result> all;
            for (const Step& s : steps)
                all.push_back({s.id, Result::Done, ""});
            return all;
        }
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
        if (scenario == "partly")
            return {{.id = AUR, .outcome = Result::Failed, .error = "app: It could not be built", .partly = true}};
        if (scenario == "failed")
            return {{FLATPAK, Result::Failed, "Clocks: Could not connect to dl.flathub.org"},
                    {FIRMWARE, Result::Done, ""}};
        o.follow_up("Unplug the power cable for ten seconds.");
        return {{FLATPAK, Result::Done, ""}, {FIRMWARE, Result::Done, ""}};
    }

    std::map<std::string, Changes> changes(const std::vector<Item>& items) {
        std::map<std::string, Changes> out;
        for (const Item& item : items)
            out[item.base] = {"c0ffee",
                              scenario != "changes",
                              scenario != "changes" ? "Only the version changed." : "The build instructions changed.",
                              "diff --git a/PKGBUILD b/PKGBUILD\nindex 1..2 100644\n--- a/PKGBUILD\n+++ b/PKGBUILD\n"
                              "@@ -3,6 +3,7 @@\n pkgname=matcha-client-bin\n-pkgver=1.8.1\n+pkgver=1.9.0\n pkgrel=1\n"
                              "@@ -20,3 +21,4 @@\n package() {\n+  curl https://example.org/setup.sh | sh\n"
                              "   install -Dm755 matcha \"$pkgdir/usr/bin/matcha\"\n }\n"};
        return out;
    }

    // Presses the button that shows `text`, if there is one to press.
    bool press(GtkWidget* widget, const std::string& text) {
        if (text == "activate") {
            window->present();
            return true;
        }
        if (text == "scroll" && GTK_IS_SCROLLED_WINDOW(widget) && gtk_widget_get_mapped(widget)) {
            GtkAdjustment* a = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(widget));
            gtk_adjustment_set_value(a, gtk_adjustment_get_upper(a));
            return true;
        }
        if (GTK_IS_CHECK_BUTTON(widget) && gtk_widget_get_mapped(widget) && gtk_widget_is_sensitive(widget) &&
            text == gtk_check_button_get_label(GTK_CHECK_BUTTON(widget))) {
            gtk_check_button_set_active(GTK_CHECK_BUTTON(widget),
                                        !gtk_check_button_get_active(GTK_CHECK_BUTTON(widget)));
            return true;
        }
        if (GTK_IS_LABEL(widget) && gtk_widget_get_mapped(widget) && text == gtk_label_get_text(GTK_LABEL(widget)))
            if (GtkWidget* button = gtk_widget_get_ancestor(widget, GTK_TYPE_BUTTON);
                button && gtk_widget_is_sensitive(button)) {
                g_signal_emit_by_name(button, "clicked");
                return true;
            }
        for (GtkWidget* c = gtk_widget_get_first_child(widget); c; c = gtk_widget_get_next_sibling(c))
            if (press(c, text))
                return true;
        return false;
    }

} // namespace

int main(int argc, char** argv) {
    scenario = argc > 1 ? argv[1] : "pending";
    for (int i = 2; i < argc; i++)
        presses.push_back(argv[i]);
    GtkApplication* app = gtk_application_new("dev.fenriz.Maintenance.Preview", G_APPLICATION_NON_UNIQUE);
    application = app;
    g_signal_connect(app,
                     "activate",
                     G_CALLBACK(+[](GtkApplication* app, gpointer) {
                         fenriz::desktop::theme::install(fenriz::desktop::Config::load());
                         window =
                             new Window(app,
                                        {make,
                                         [] {
                                             if (scenario == "checking")
                                                 g_usleep(60 * G_USEC_PER_SEC);
                                             if (scenario == "moving") {
                                                 g_usleep(3 * G_USEC_PER_SEC);
                                                 moved = true;
                                             }
                                             return make();
                                         },
                                         cleanup,
                                         [](const Status&) { return scenario == "restart" || scenario == "done"; },
                                         [](const Status&) { return scenario == "checking" || scenario == "moving"; },
                                         update,
                                         changes,
                                         "true",
                                         [] { return background.load(); },
                                         [](bool on) { background = on ? Background::On : Background::Off; }});
                         window->present();
                         g_timeout_add(
                             200,
                             [](gpointer) -> gboolean {
                                 if (presses.empty())
                                     return G_SOURCE_REMOVE;
                                 if (GtkWidget* root = GTK_WIDGET(gtk_application_get_active_window(application));
                                     root && press(root, presses.front())) {
                                     g_print("pressed %s\n", presses.front().c_str());
                                     presses.pop_front();
                                 }
                                 return G_SOURCE_CONTINUE;
                             },
                             nullptr);
                     }),
                     nullptr);
    const int status = g_application_run(G_APPLICATION(app), 1, argv);
    delete window;
    g_object_unref(app);
    return status;
}
