#include "root.hpp"

#include <fcntl.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <json-glib/json-glib.h>
#include <poll.h>
#include <unistd.h>

#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>

#include "upgrade.hpp"

namespace fenriz::maintenance {

    namespace {

        // One message. Reading a member that is missing or of another type gives the default.
        class Message {
        public:
            Message() : object_(json_object_new()) {}
            explicit Message(const char* type) : Message() { set("type", type); }
            ~Message() { json_object_unref(object_); }
            Message(const Message&) = delete;
            Message& operator=(const Message&) = delete;

            static std::unique_ptr<Message> parse(const std::string& line) {
                JsonNode* node = json_from_string(line.c_str(), nullptr);
                if (!node)
                    return nullptr;
                std::unique_ptr<Message> m;
                if (JSON_NODE_HOLDS_OBJECT(node)) {
                    m = std::make_unique<Message>();
                    json_object_unref(m->object_);
                    m->object_ = json_node_dup_object(node);
                }
                json_node_unref(node);
                return m;
            }

            std::string line() const {
                JsonNode* node = json_node_new(JSON_NODE_OBJECT);
                json_node_set_object(node, object_);
                g_autofree char* text = json_to_string(node, FALSE);
                json_node_unref(node);
                return std::string(text) + "\n";
            }

            void set(const char* key, const std::string& value) {
                // A package may print anything, and JSON holds only UTF-8.
                g_autofree char* text = g_utf8_make_valid(value.c_str(), -1);
                json_object_set_string_member(object_, key, text);
            }
            void set(const char* key, double value) { json_object_set_double_member(object_, key, value); }
            void set_int(const char* key, int value) { json_object_set_int_member(object_, key, value); }
            void set_array(const char* key, JsonArray* value) { json_object_set_array_member(object_, key, value); }

            std::string text(const char* key) const {
                JsonNode* n = value(key, G_TYPE_STRING);
                return n ? json_node_get_string(n) : "";
            }
            double number(const char* key) const {
                JsonNode* n = json_object_get_member(object_, key);
                return n && JSON_NODE_HOLDS_VALUE(n) ? json_node_get_double(n) : 0;
            }
            int integer(const char* key, int otherwise) const {
                JsonNode* n = value(key, G_TYPE_INT64);
                return n ? static_cast<int>(json_node_get_int(n)) : otherwise;
            }
            JsonArray* array(const char* key) const {
                JsonNode* n = json_object_get_member(object_, key);
                return n && JSON_NODE_HOLDS_ARRAY(n) ? json_node_get_array(n) : nullptr;
            }

        private:
            JsonNode* value(const char* key, GType type) const {
                JsonNode* n = json_object_get_member(object_, key);
                return n && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == type ? n : nullptr;
            }

            JsonObject* object_;
        };

        bool write_all(int fd, const std::string& text) {
            for (size_t done = 0; done < text.size();) {
                const ssize_t n = write(fd, text.data() + done, text.size() - done);
                if (n < 0 && errno == EINTR)
                    continue;
                if (n <= 0)
                    return false;
                done += static_cast<size_t>(n);
            }
            return true;
        }

        // A handler instead of SIG_IGN, because programs we start would inherit being deaf to the signal.
        void handle(int signal, void (*handler)(int)) {
            struct sigaction action = {};
            action.sa_handler = handler;
            action.sa_flags = SA_RESTART;
            sigaction(signal, &action, nullptr);
        }

        int wake_fd = -1;
        void wake(int) {
            const int saved = errno;
            [[maybe_unused]] const ssize_t n = write(wake_fd, "x", 1);
            errno = saved;
        }

        // Splits what is read from `fd` into lines.
        class Lines {
        public:
            explicit Lines(int fd) : fd_(fd) {}
            // Reads once. False at the end of the file.
            bool fill() {
                char chunk[4096];
                const ssize_t n = read(fd_, chunk, sizeof chunk);
                if (n > 0)
                    buffer_.append(chunk, static_cast<size_t>(n));
                return n > 0 || (n < 0 && errno == EINTR);
            }
            std::optional<std::string> next() {
                const size_t end = buffer_.find('\n');
                if (end == std::string::npos)
                    return std::nullopt;
                std::string line = buffer_.substr(0, end);
                buffer_.erase(0, end + 1);
                return line;
            }

        private:
            int fd_;
            std::string buffer_;
        };

        // Root's view of the window.
        class Remote : public Observer {
        public:
            explicit Remote(int out) : out_(out) {}

            void send(const Message& m) {
                const std::lock_guard guard(write_);
                write_all(out_, m.line()); // a lost window shows as the end of stdin
            }

            void progress(double fraction, const std::string& text) override {
                Message m("progress");
                m.set("fraction", fraction);
                m.set("text", text);
                send(m);
            }
            void notice(const std::string& text) override { send_text("notice", text); }
            void follow_up(const std::string& text) override { send_text("follow_up", text); }
            void log(const std::string& line) override { send_text("log", line); }

            int ask(const Question& question) override {
                Message m("question");
                m.set("text", question.text);
                m.set_int("safe", question.safe);
                JsonArray* choices = json_array_new();
                for (const std::string& c : question.choices)
                    json_array_add_string_element(choices, c.c_str());
                m.set_array("choices", choices);

                std::unique_lock lock(state_);
                answer_.reset();
                send(m);
                answered_.wait(lock, [this] { return answer_.has_value() || stop_; });
                return answer_.value_or(question.safe);
            }

            void answer(int choice) {
                const std::lock_guard guard(state_);
                answer_ = choice;
                answered_.notify_all();
            }

            void stoppable(GCancellable* token) override {
                {
                    const std::lock_guard guard(state_);
                    token_ = token;
                    if (stop_ && token_)
                        quit();
                }
                Message m("stoppable");
                m.set_int("yes", token != nullptr);
                send(m);
            }

            // Ends the process, unless files are changing.
            void stop() {
                const std::lock_guard guard(state_);
                stop_ = true;
                if (token_)
                    quit();
                answered_.notify_all();
            }

        private:
            void send_text(const char* type, const std::string& text) {
                Message m(type);
                m.set("text", text);
                send(m);
            }

            // With state_ held, so files cannot start to change meanwhile.
            [[noreturn]] void quit() {
                g_cancellable_cancel(token_); // lets go of pacman's lock
                Message m("result");
                m.set("outcome", "stopped");
                send(m);
                if (getpgrp() == getpid())
                    kill(0, SIGKILL); // a download runs in a child of its own
                _exit(1);
            }

            const int out_;
            std::mutex write_;
            std::mutex state_; // the rest
            std::condition_variable answered_;
            std::optional<int> answer_;
            GCancellable* token_ = nullptr;
            bool stop_ = false;
        };

        std::vector<Item> read_approved(const Message& m) {
            std::vector<Item> items;
            JsonArray* list = m.array("approved");
            for (guint i = 0; list && i < json_array_get_length(list); i++) {
                JsonNode* node = json_array_get_element(list, i);
                if (!JSON_NODE_HOLDS_OBJECT(node))
                    continue;
                Item item;
                item.name = json_object_get_string_member_with_default(json_node_get_object(node), "name", "");
                item.new_version = json_object_get_string_member_with_default(json_node_get_object(node), "new", "");
                items.push_back(std::move(item));
            }
            return items;
        }

        std::string approved_line(const std::vector<Item>& approved) {
            Message m("start");
            JsonArray* list = json_array_new();
            for (const Item& item : approved) {
                JsonObject* o = json_object_new();
                json_object_set_string_member(o, "name", item.name.c_str());
                json_object_set_string_member(o, "new", item.new_version.c_str());
                json_array_add_object_element(list, o);
            }
            m.set_array("approved", list);
            return m.line();
        }

    } // namespace

    int serve_upgrade(const PacmanConfig& config) {
        // A group of our own: what the terminal or the window's group is sent does not reach us or our children.
        setsid();

        // Hooks and install scripts must not find the window on their stdin or stdout.
        const int in = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3), out = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
        const int null = open("/dev/null", O_RDWR | O_CLOEXEC);
        int wakeup[2];
        if (in < 0 || out < 0 || null < 0 || pipe2(wakeup, O_CLOEXEC | O_NONBLOCK) < 0)
            return 1;
        dup2(null, STDIN_FILENO);
        dup2(null, STDOUT_FILENO);

        wake_fd = wakeup[1];
        handle(SIGPIPE, [](int) {});
        for (const int s : {SIGHUP, SIGINT, SIGTERM})
            handle(s, wake);

        Lines lines(in);
        std::optional<std::string> first;
        while (!(first = lines.next()))
            if (!lines.fill())
                return 1;
        const auto start = Message::parse(*first);
        if (!start || start->text("type") != "start")
            return 1;

        Remote remote(out);
        std::thread([&remote, &lines, in, signals = wakeup[0]] {
            for (;;) {
                while (const auto line = lines.next()) {
                    const auto m = Message::parse(*line);
                    if (m && m->text("type") == "answer")
                        remote.answer(m->integer("choice", -1));
                    else if (m && m->text("type") == "stop")
                        remote.stop();
                }
                pollfd fds[] = {{in, POLLIN, 0}, {signals, POLLIN, 0}};
                if (poll(fds, 2, -1) < 0)
                    continue;
                if (fds[1].revents) {
                    char sink[16];
                    [[maybe_unused]] const ssize_t n = read(signals, sink, sizeof sink);
                    remote.stop();
                }
                if (fds[0].revents && !lines.fill()) {
                    remote.stop(); // the window is gone
                    return;
                }
            }
        }).detach();

        Message result("result");
        int status = 1;
        try {
            upgrade_system(config, read_approved(*start), remote);
            result.set("outcome", "done");
            status = 0;
        } catch (const Declined&) {
            result.set("outcome", "declined");
        } catch (const std::exception& e) {
            result.set("outcome", "failed");
            result.set("error", e.what());
        }
        remote.send(result);
        _exit(status); // the reader thread still uses what returning would destroy
    }

    void run_as_root(const std::vector<std::string>& command, const std::vector<Item>& approved, Observer& observer) {
        std::vector<const char*> argv;
        for (const std::string& arg : command)
            argv.push_back(arg.c_str());
        argv.push_back(nullptr);

        handle(SIGPIPE, [](int) {}); // writing to a child that has quit
        GError* err = nullptr;
        g_autoptr(GSubprocess) child = g_subprocess_newv(
            argv.data(),
            static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE),
            &err);
        if (!child) {
            const std::string what = err->message;
            g_error_free(err);
            throw std::runtime_error(what);
        }

        // Cancelling writes from the main thread, answering from this one. Each is one short write, which a pipe keeps
        // whole.
        const int in = g_unix_output_stream_get_fd(G_UNIX_OUTPUT_STREAM(g_subprocess_get_stdin_pipe(child)));
        Lines lines(g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(g_subprocess_get_stdout_pipe(child))));
        write_all(in, approved_line(approved));

        g_autoptr(GCancellable) token = g_cancellable_new();
        g_signal_connect(
            token,
            "cancelled",
            G_CALLBACK(+[](GCancellable*, gpointer fd) { write_all(GPOINTER_TO_INT(fd), Message("stop").line()); }),
            GINT_TO_POINTER(in));

        std::unique_ptr<Message> result;
        bool changing = false;
        for (bool open = true; open && !result;) {
            open = lines.fill();
            while (const auto line = lines.next()) {
                auto m = Message::parse(*line);
                if (!m)
                    continue;
                const std::string type = m->text("type");
                if (type == "progress")
                    observer.progress(m->number("fraction"), m->text("text"));
                else if (type == "notice")
                    observer.notice(m->text("text"));
                else if (type == "follow_up")
                    observer.follow_up(m->text("text"));
                else if (type == "log")
                    observer.log(m->text("text"));
                else if (type == "stoppable") {
                    changing = !m->integer("yes", 0);
                    observer.stoppable(changing ? nullptr : token);
                } else if (type == "question") {
                    Question q{m->text("text"), {}, m->integer("safe", 0)};
                    JsonArray* choices = m->array("choices");
                    for (guint i = 0; choices && i < json_array_get_length(choices); i++)
                        q.choices.emplace_back(json_array_get_string_element(choices, i));
                    Message reply("answer");
                    reply.set_int("choice", observer.ask(q));
                    write_all(in, reply.line());
                } else if (type == "result")
                    result = std::move(m);
            }
        }
        // The button may still hold the token, but must not write to a closed file.
        g_signal_handlers_disconnect_matched(token, G_SIGNAL_MATCH_DATA, 0, 0, nullptr, nullptr, GINT_TO_POINTER(in));
        g_subprocess_wait(child, nullptr, nullptr);

        if (!result) {
            const int status = g_subprocess_get_if_exited(child) ? g_subprocess_get_exit_status(child) : -1;
            if (status == 126) // pkexec: the password prompt was closed
                throw Declined{};
            if (status == 127)
                throw std::runtime_error("Could not get permission to install packages");
            throw std::runtime_error(changing ? "Installing stopped halfway. Check again and update before you restart"
                                              : "The update stopped unexpectedly. Nothing was changed");
        }
        const std::string outcome = result->text("outcome");
        if (outcome == "declined")
            throw Declined{};
        if (outcome == "stopped")
            throw Stopped{};
        if (outcome != "done")
            throw std::runtime_error(result->text("error"));
    }

    void apply_arch(const std::vector<Item>& items, Observer& observer) {
        g_autofree char* self = g_file_read_link("/proc/self/exe", nullptr);
        if (!self)
            throw std::runtime_error("Could not find this program");
        // What the kernel appends once an update has replaced the program. Its successor is at the same path.
        if (g_str_has_suffix(self, " (deleted)"))
            self[strlen(self) - strlen(" (deleted)")] = '\0';
        observer.progress(0, "Waiting for your password");
        run_as_root({"pkexec", self, "--system-upgrade"}, items, observer);
    }

} // namespace fenriz::maintenance
