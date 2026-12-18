#include <cassert>
#include <chrono>
#include <stdexcept>
#include <thread>

#include "apply.hpp"
#include "root.hpp"

using namespace fenriz::maintenance;

namespace {

    struct Recorder : Observer {
        std::vector<double> fractions;
        std::string last_notice = "unset";
        int answer = 0;
        void progress(double fraction, const std::string&) override { fractions.push_back(fraction); }
        void notice(const std::string& text) override { last_notice = text; }
        void follow_up(const std::string&) override {}
        void stoppable(GCancellable*) override {}
        void log(const std::string&) override {}
        int ask(const Question&) override { return answer; }
    };

    // Cancels a moment after it is offered the chance.
    struct Impatient : Recorder {
        std::jthread thread;
        void stoppable(GCancellable* token) override {
            thread = std::jthread([token] {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                g_cancellable_cancel(token);
            });
        }
    };

} // namespace

int main() {
    Recorder r;
    const std::vector<Step> steps = {{"a", {}}, {"b", {}}, {"c", {}}, {"d", {}}};
    std::vector<std::string> ran;
    const auto results = run_steps(
        steps,
        [&ran](const Step& step, Observer& o) {
            ran.push_back(step.id);
            o.progress(0.5, "");
            o.notice("replug it");
            o.progress(0.25, ""); // a backend that restarts its count
            if (step.id == "b")
                throw std::runtime_error("broke");
            if (step.id == "c")
                throw Declined{};
            o.progress(7, "");
        },
        r);

    // A failure and a refusal both leave the rest running.
    assert((ran == std::vector<std::string>{"a", "b", "c", "d"}));
    assert((results == std::vector<Result>{{"a", Result::Done, ""},
                                           {"b", Result::Failed, "broke"},
                                           {"c", Result::Cancelled, ""},
                                           {"d", Result::Done, ""}}));
    // Progress stays inside each step's quarter and never goes back.
    assert((r.fractions == std::vector<double>{0.125, 0.125, 0.25, 0.375, 0.375, 0.625, 0.625, 0.875, 0.875, 1.0}));
    // An instruction does not outlive its step.
    assert(r.last_notice.empty());

    // Cancelling one step keeps the next from starting.
    ran.clear();
    const auto stopped = run_steps(
        steps,
        [&ran](const Step& step, Observer&) {
            ran.push_back(step.id);
            if (step.id == "b")
                throw Stopped{};
        },
        r);
    assert((ran == std::vector<std::string>{"a", "b"}));
    assert((stopped == std::vector<Result>{{"a", Result::Done, ""},
                                           {"b", Result::Cancelled, ""},
                                           {"c", Result::Cancelled, ""},
                                           {"d", Result::Cancelled, ""}}));

    // Cancelled too late for the step that was running, but not for the rest.
    {
        g_autoptr(GCancellable) token = g_cancellable_new();
        const auto late = run_steps(
            steps,
            [&token](const Step&, Observer& o) {
                o.stoppable(token);
                g_cancellable_cancel(token);
                o.stoppable(nullptr);
            },
            r);
        assert(late[0].outcome == Result::Done && late[1].outcome == Result::Cancelled &&
               late[3].outcome == Result::Cancelled);
    }

    assert(run_steps({}, {}, r).empty());

    // The AUR waits for Arch, when both are wanted.
    for (const bool works : {true, false}) {
        const auto waited = run_steps(
            {{ARCH, {}}, {AUR, {}}, {FLATPAK, {}}},
            [works](const Step& step, Observer&) {
                if (step.id == ARCH && !works)
                    throw std::runtime_error("broke");
            },
            r);
        assert(waited[1].outcome == (works ? Result::Done : Result::Cancelled) && waited[1].error.empty() == works);
        assert(waited[2].outcome == Result::Done);
    }

    // A password prompt that nobody answers can be cancelled.
    {
        const auto start = std::chrono::steady_clock::now();
        g_autoptr(GCancellable) token = g_cancellable_new();
        RootSession root({"sleep", "10"});
        Impatient observer;
        bool was_stopped = false;
        try {
            root.open(observer, token);
        } catch (const Stopped&) {
            was_stopped = true;
        }
        assert(was_stopped && std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
    }
}
