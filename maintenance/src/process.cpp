#include "process.hpp"

#include <gio/gunixinputstream.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <string_view>

namespace fenriz::maintenance {

    bool Lines::fill() {
        char chunk[4096];
        const ssize_t n = read(fd_, chunk, sizeof chunk);
        if (n > 0)
            buffer_.append(chunk, static_cast<size_t>(n));
        return n > 0 || (n < 0 && errno == EINTR);
    }

    std::optional<std::string> Lines::next() {
        const size_t end = buffer_.find('\n');
        if (end == std::string::npos)
            return std::nullopt;
        std::string line = buffer_.substr(0, end);
        buffer_.erase(0, end + 1);
        return line;
    }

    int run_command(const Command& command,
                    const std::function<void(const std::string&)>& on_line,
                    GCancellable* token) {
        const auto flags = static_cast<GSubprocessFlags>(
            G_SUBPROCESS_FLAGS_STDOUT_PIPE |
            (command.errors ? G_SUBPROCESS_FLAGS_STDERR_MERGE : G_SUBPROCESS_FLAGS_STDERR_SILENCE));
        g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(flags);
        if (!command.dir.empty())
            g_subprocess_launcher_set_cwd(launcher, command.dir.c_str());
        for (const auto& [name, value] : command.env)
            g_subprocess_launcher_setenv(launcher, name.c_str(), value.c_str(), TRUE);
        // A process group of its own, so that all of it can be killed.
        g_subprocess_launcher_set_child_setup(launcher, [](gpointer) { setpgid(0, 0); }, nullptr, nullptr);

        std::vector<const char*> argv;
        for (const std::string& arg : command.argv)
            argv.push_back(arg.c_str());
        argv.push_back(nullptr);
        GError* err = nullptr;
        g_autoptr(GSubprocess) child = g_subprocess_launcher_spawnv(launcher, argv.data(), &err);
        if (!child) {
            on_line(err->message);
            g_error_free(err);
            return -1;
        }

        pid_t group = atoi(g_subprocess_get_identifier(child));
        const gulong handler =
            token
                ? g_cancellable_connect(
                      token, G_CALLBACK(+[](GCancellable*, pid_t* group) { kill(-*group, SIGKILL); }), &group, nullptr)
                : 0;
        Lines lines(g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(g_subprocess_get_stdout_pipe(child))));
        while (lines.fill())
            while (const auto line = lines.next())
                on_line(*line);
        if (!lines.rest().empty())
            on_line(lines.rest());
        // Until here the child is not reaped, so its group cannot be someone else's.
        if (token)
            g_cancellable_disconnect(token, handler);
        g_subprocess_wait(child, nullptr, nullptr);
        return g_subprocess_get_if_exited(child) ? g_subprocess_get_exit_status(child) : -1;
    }

    std::string own_path() {
        g_autofree char* link = g_file_read_link("/proc/self/exe", nullptr);
        std::string path = link ? link : "fenriz-maintenance";
        constexpr std::string_view GONE = " (deleted)"; // what the kernel adds once the file is replaced
        if (path.ends_with(GONE))
            path.resize(path.size() - GONE.size());
        return path;
    }

} // namespace fenriz::maintenance
