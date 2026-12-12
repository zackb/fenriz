// dev tool, driven by src/test_upgrade.py: the upgrade on a pacman.conf of the test's choosing.
//   maintenance_upgrade_driver serve CONF          root's end, as `fenriz-maintenance --root` is
//   maintenance_upgrade_driver window CONF ANSWER  the window's end, printing what it would show
//   maintenance_upgrade_driver aur CONF ANSWER URL ROOT_COMMAND [NAME INSTALLED_VERSION]...
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "aur_build.hpp"
#include "root.hpp"

using namespace fenriz::maintenance;

namespace {

    struct Printer : Observer {
        int answer = 0;
        GCancellable* token_ = nullptr;
        void progress(double fraction, const std::string& text) override {
            printf("%d%% %s\n", static_cast<int>(fraction * 100), text.c_str());
        }
        void notice(const std::string& text) override { printf("notice %s\n", text.c_str()); }
        void follow_up(const std::string& text) override { printf("follow_up %s\n", text.c_str()); }
        void stoppable(GCancellable* token) override {
            printf("stoppable %d\n", token != nullptr);
            token_ = token;
        }
        void log(const std::string& line) override {
            printf("log %s\n", line.c_str());
            if (line == "cancel now" && token_) // a build script of the test's says so
                g_cancellable_cancel(token_);
        }
        int ask(const Question& question) override {
            printf("ask %s\n", question.text.c_str());
            return answer;
        }
    };

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "serve"))
        return serve_root([argv] { return PacmanConfig::load(argv[2]); });
    if (argc < 4)
        return 2;
    const std::string mode = argv[1], conf = argv[2];
    Printer printer;
    printer.answer = atoi(argv[3]);

    if (mode == "window") {
        RootSession root({argv[0], "serve", conf});
        for (const Result& r : run_steps(
                 {{ARCH, {}}},
                 [&](const Step& step, Observer& o) {
                     g_autoptr(GCancellable) token = g_cancellable_new();
                     root.upgrade(step.items, o, token);
                 },
                 printer))
            printf("result %d %s\n", r.outcome, r.error.c_str());
        return 0;
    }
    if (mode == "aur" && argc > 6) {
        std::vector<Item> items;
        for (int i = 6; i + 1 < argc; i += 2) {
            Item item;
            item.id = item.name = item.base = argv[i];
            item.old_version = argv[i + 1];
            items.push_back(item);
        }
        const auto changes = aur_changes(items, argv[4]);
        for (const auto& [base, c] : changes)
            printf("changes %s %d %s\n%s\n", base.c_str(), c.routine, c.summary.c_str(), c.diff.c_str());
        fflush(stdout);
        getchar(); // the test may change the AUR now
        for (Item& item : items)
            item.commit = changes.at(item.base).commit;
        RootSession root({argv[5]});
        for (const Result& r : run_steps(
                 {{AUR, items}},
                 [&](const Step& step, Observer& o) {
                     apply_aur(step.items, PacmanConfig::load(conf.c_str()), root, o);
                 },
                 printer))
            printf("result %d %s\n", r.outcome, r.error.c_str());
        return 0;
    }
    return 2;
}
