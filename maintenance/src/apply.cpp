#include "apply.hpp"

#include <algorithm>
#include <stdexcept>

#include "desktop.hpp"
#include "lock.hpp"

namespace fenriz::maintenance {

    namespace {

        // Maps one step's 0..1 onto its slice of the whole run.
        class Slice : public Observer {
        public:
            Slice(Observer& all, size_t index, size_t count) : all_(all), index_(index), count_(count) {}
            void progress(double fraction, const std::string& text) override {
                done_ = std::max(done_, std::clamp(fraction, 0.0, 1.0)); // never runs backwards
                all_.progress((static_cast<double>(index_) + done_) / static_cast<double>(count_), text);
            }
            void notice(const std::string& text) override { all_.notice(text); }
            void follow_up(const std::string& text) override { all_.follow_up(text); }
            void stoppable(GCancellable* token) override { all_.stoppable(token); }
            void log(const std::string& line) override { all_.log(line); }
            int ask(const Question& question) override { return all_.ask(question); }

        private:
            Observer& all_;
            size_t index_, count_;
            double done_ = 0;
        };

    } // namespace

    bool can_apply(const std::string& id) { return id == ARCH || id == FLATPAK || id == FIRMWARE; }

    void apply(const Step& step, Observer& observer) {
        if (step.id == ARCH)
            apply_arch(step.items, observer);
        else if (step.id == FLATPAK)
            apply_flatpak(step.items, observer);
        else if (step.id == FIRMWARE)
            apply_firmware(step.items, observer);
        else
            throw std::runtime_error("Installing these updates is not supported yet");
    }

    std::vector<Result> run_steps(const std::vector<Step>& steps, const Apply& apply, Observer& observer) {
        std::vector<Result> results;
        bool stopped = false;
        for (size_t i = 0; i < steps.size(); i++) {
            Slice slice(observer, i, steps.size());
            Result result{steps[i].id, Result::Done, {}};
            if (stopped) {
                result.outcome = Result::Cancelled;
                results.push_back(std::move(result));
                continue;
            }
            observer.log("== " + steps[i].id);
            try {
                apply(steps[i], slice);
            } catch (const Declined&) {
                result.outcome = Result::Cancelled;
                observer.log("cancelled");
            } catch (const Stopped&) {
                stopped = true;
                result.outcome = Result::Cancelled;
                observer.log("stopped");
            } catch (const std::exception& e) {
                result.outcome = Result::Failed;
                result.error = e.what();
                observer.log("failed: " + result.error);
            }
            observer.notice("");
            observer.stoppable(nullptr);
            results.push_back(std::move(result));
        }
        return results;
    }

    std::vector<Result> run_update(const std::vector<Step>& steps, Observer& observer) {
        observer.progress(0, "Getting ready");
        const Lock lock;
        const Inhibitor inhibitor("Installing updates");
        return run_steps(steps, apply, observer);
    }

} // namespace fenriz::maintenance
