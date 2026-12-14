#include "spawn.hpp"

#include <fcntl.h>
#include <gio/gdesktopappinfo.h>
#include <unistd.h>

#include <cstdlib>

namespace fenriz::desktop::spawn {

    namespace {

        // Runs in the forked child between fork and exec
        void detach_child(gpointer) {
            setsid();
            const int null = open("/dev/null", O_RDWR);
            if (null < 0)
                return;
            dup2(null, STDIN_FILENO);
            dup2(null, STDOUT_FILENO);
            dup2(null, STDERR_FILENO);
            if (null > STDERR_FILENO)
                close(null);
        }

    } // namespace

    bool app(GAppInfo* info, const char* uri) {
        GList* uris = uri ? g_list_prepend(nullptr, const_cast<char*>(uri)) : nullptr;
        GError* err = nullptr;
        gboolean ok;
        if (G_IS_DESKTOP_APP_INFO(info)) {
            // launch_uris_as_manager is the only entry point that accepts a child setup.
            ok = g_desktop_app_info_launch_uris_as_manager(G_DESKTOP_APP_INFO(info),
                                                           uris,
                                                           nullptr,
                                                           G_SPAWN_SEARCH_PATH,
                                                           detach_child,
                                                           nullptr,
                                                           nullptr,
                                                           nullptr,
                                                           &err);
        } else {
            ok = g_app_info_launch_uris(info, uris, nullptr, &err);
        }
        g_list_free(uris);
        if (!ok) {
            g_warning("spawn: %s: %s", g_app_info_get_display_name(info), err->message);
            g_error_free(err);
        }
        return ok;
    }

    bool command(const std::string& cmd) {
        if (cmd.empty())
            return false;
        char* argv[] = {const_cast<char*>("/bin/sh"), const_cast<char*>("-c"), const_cast<char*>(cmd.c_str()), nullptr};
        GError* err = nullptr;
        if (!g_spawn_async(nullptr, argv, nullptr, G_SPAWN_SEARCH_PATH, detach_child, nullptr, nullptr, &err)) {
            g_warning("spawn: %s: %s", cmd.c_str(), err->message);
            g_error_free(err);
            return false;
        }
        return true;
    }

    bool hook(const std::string& cmd, const std::string& arg) {
        if (cmd.empty())
            return false;
        char* argv[] = {const_cast<char*>("/bin/sh"),
                        const_cast<char*>("-c"),
                        const_cast<char*>(cmd.c_str()),
                        const_cast<char*>("fenriz-desktop"),
                        const_cast<char*>(arg.c_str()),
                        nullptr};
        char** env = g_environ_setenv(g_get_environ(), "FENRIZ_WALLPAPER", arg.c_str(), TRUE);
        GError* err = nullptr;
        const gboolean ok =
            g_spawn_async(nullptr, argv, env, G_SPAWN_SEARCH_PATH, detach_child, nullptr, nullptr, &err);
        g_strfreev(env);
        if (!ok) {
            g_warning("spawn: %s: %s", cmd.c_str(), err->message);
            g_error_free(err);
        }
        return ok;
    }

    std::string resolve_terminal(const Config& cfg) {
        auto in_path = [](const char* name) {
            char* found = g_find_program_in_path(name);
            bool ok = found != nullptr;
            g_free(found);
            return ok;
        };

        if (!cfg.terminal.empty())
            return cfg.terminal; // trusted verbatim: it may be a full command line
        if (const char* env = std::getenv("TERMINAL"); env && *env && in_path(env))
            return env;
        for (const char* candidate : {"foot", "ghostty", "kitty", "alacritty", "wezterm", "xterm"})
            if (in_path(candidate))
                return candidate;
        return "";
    }

} // namespace fenriz::desktop::spawn
