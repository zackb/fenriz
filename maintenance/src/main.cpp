#include <gtk/gtk.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <memory>

#include "background.hpp"
#include "check.hpp"
#include "config.hpp"
#include "desktop.hpp"
#include "log.hpp"
#include "root.hpp"
#include "spawn.hpp"
#include "system.hpp"
#include "theme.hpp"
#include "version.hpp"
#include "window.hpp"

using namespace fenriz::maintenance;

namespace {

    void print_source(const char* label, const Source& source) {
        switch (source.state) {
        case State::Unavailable:
            printf("%s: not available\n", label);
            return;
        case State::Error:
            printf("%s: unable to check (%s)\n", label, source.error.c_str());
            break;
        default:
            printf("%s: %zu\n", label, source.items.size());
        }
        for (const Item& i : source.items)
            printf("  %s  %s -> %s\n",
                   i.name.c_str(),
                   i.old_version.empty() ? "new" : i.old_version.c_str(),
                   i.new_version.empty()            ? "removed"
                   : i.new_version == i.old_version ? "new build"
                                                    : i.new_version.c_str());
    }

    int check() {
        Status status = check_all();
        printf("%s\n\n", headline(status, restart_required(status)).c_str());
        print_source("Arch repositories", status.sources[ARCH]);
        print_source("AUR", status.sources[AUR]);
        print_source("Flatpak", status.sources[FLATPAK]);
        print_source("Firmware", status.sources[FIRMWARE]);
        for (const News& n : status.news)
            printf("News: %s  %s\n", n.title.c_str(), n.link.c_str());

        const Cleanup c = find_cleanup();
        const auto line = [](const char* what, size_t count, int64_t size) {
            g_autofree char* text = g_format_size(static_cast<guint64>(size));
            printf("%s: %zu (%s)\n", what, count, text);
        };
        printf("Config files to merge: %zu\n", c.config_files.size());
        line("Old package downloads", c.old_packages.files.size(), c.old_packages.size);
        line("AUR build folders", c.build_files.dirs.size(), c.build_files.size);
        line("Unused Flatpak runtimes", c.runtimes.size(), c.runtimes_size);
        line("Unused packages", c.orphans.size(), c.orphans_size);
        return status.failed() ? 1 : 0;
    }

    // What the window runs through pkexec.
    int root() {
        if (geteuid() != 0) {
            fprintf(stderr, "--root is for the window to use\n");
            return 2;
        }
        return serve_root([] { return PacmanConfig::load(); });
    }

    // pacdiff goes through the .pacnew files one by one, in the user's own diff program.
    std::string merge_command() {
        const auto found = [](const char* name) {
            g_autofree char* path = g_find_program_in_path(name);
            return path != nullptr;
        };
        const std::string terminal = fenriz::desktop::spawn::resolve_terminal(fenriz::desktop::Config::load());
        if (terminal.empty() || !found("pacdiff") || !found("sudo"))
            return {};
        const bool choose = !g_getenv("DIFFPROG") && !found("vim") && found("nvim"); // pacdiff only tries vim
        // Set past the terminal, which may hand the command to one that is already running.
        return terminal + " -e " + (choose ? "env DIFFPROG='nvim -d' " : "") + "pacdiff --sudo";
    }

    // One process per session: a second launch only raises the window of the first.
    int window(char* name) {
        std::unique_ptr<Window> window;
        GtkApplication* app = gtk_application_new("dev.fenriz.Maintenance", G_APPLICATION_DEFAULT_FLAGS);
        g_signal_connect(app,
                         "startup",
                         G_CALLBACK(+[](GtkApplication*, gpointer) {
                             fenriz::desktop::log::init("fenriz-maintenance");
                             fenriz::desktop::theme::install(fenriz::desktop::Config::load());
                         }),
                         nullptr);
        g_signal_connect(app,
                         "activate",
                         G_CALLBACK(+[](GtkApplication* app, std::unique_ptr<Window>* window) {
                             if (!*window)
                                 *window = std::make_unique<Window>(
                                     app,
                                     Backend{Status::load,
                                             check_all,
                                             find_cleanup,
                                             restart_required,
                                             [](const Status& s) {
                                                 return stale(
                                                     s, g_get_real_time() / G_USEC_PER_SEC, packages_changed());
                                             },
                                             run_update,
                                             [](const std::vector<Item>& items) { return aur_changes(items); },
                                             merge_command(),
                                             background_checks,
                                             set_background_checks});
                             (*window)->present();
                         }),
                         &window);
        const int status = g_application_run(G_APPLICATION(app), 1, &name);
        window.reset();
        g_object_unref(app);
        return status;
    }

    constexpr const char* USAGE =
        "Usage: fenriz-maintenance [OPTION]\n"
        "\n"
        "Reviews and installs updates from the Arch repositories, the AUR, Flatpak and firmware.\n"
        "Without an option, opens the window.\n"
        "\n"
        "  --check       check for updates now and print them; installs nothing\n"
        "  --bar         run as a fenriz-bar plugin; in fenriz-desktop.conf:\n"
        "                  plugin = maintenance, fenriz-maintenance --bar\n"
        "  -v, --version print the version\n"
        "  -h, --help    show this help\n"
        "\n"
        "Run by the system, not by hand:\n"
        "  --background  check if the last one is old, and notify about anything new; started by\n"
        "                fenriz-maintenance.timer and .path, which the window turns on under System\n"
        "  --root        change packages as root for the window, which starts it through pkexec\n";

} // namespace

int main(int argc, char** argv) {
    if (fenriz::print_version(argc, argv, "fenriz-maintenance"))
        return 0;
    if (argc == 2 && !strcmp(argv[1], "--check"))
        return check();
    if (argc == 2 && !strcmp(argv[1], "--background"))
        return run_background();
    if (argc == 2 && !strcmp(argv[1], "--bar"))
        return run_bar();
    if (argc == 2 && !strcmp(argv[1], "--root"))
        return root();
    if (argc == 1)
        return window(argv[0]);
    const bool help = argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"));
    fputs(USAGE, help ? stdout : stderr);
    return help ? 0 : 2;
}
