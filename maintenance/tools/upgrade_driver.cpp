// dev tool, driven by src/test_upgrade.py: the upgrade on a pacman.conf of the test's choosing.
//   maintenance_upgrade_driver serve CONF          root's end, as `fenriz-maintenance --system-upgrade` is
//   maintenance_upgrade_driver window CONF ANSWER  the window's end, printing what it would show
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "root.hpp"

using namespace fenriz::maintenance;

namespace {

    struct Printer : Observer {
        int answer = 0;
        void progress(double fraction, const std::string& text) override {
            printf("%d%% %s\n", static_cast<int>(fraction * 100), text.c_str());
        }
        void notice(const std::string& text) override { printf("notice %s\n", text.c_str()); }
        void follow_up(const std::string& text) override { printf("follow_up %s\n", text.c_str()); }
        void stoppable(GCancellable* token) override { printf("stoppable %d\n", token != nullptr); }
        void log(const std::string& line) override { printf("log %s\n", line.c_str()); }
        int ask(const Question& question) override {
            printf("ask %s\n", question.text.c_str());
            return answer;
        }
    };

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "serve"))
        return serve_upgrade(PacmanConfig::load(argv[2]));
    if (argc != 4 || strcmp(argv[1], "window") != 0)
        return 2;
    Printer printer;
    printer.answer = atoi(argv[3]);
    for (const Result& r : run_steps(
             {{ARCH, {}}},
             [&](const Step& step, Observer& o) { run_as_root({argv[0], "serve", argv[2]}, step.items, o); },
             printer))
        printf("result %d %s\n", r.outcome, r.error.c_str());
}
