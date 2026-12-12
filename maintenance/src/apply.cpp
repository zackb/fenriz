#include "apply.hpp"

#include <algorithm>
#include <stdexcept>

#include "aur_build.hpp"
#include "desktop.hpp"
#include "lock.hpp"
#include "root.hpp"

namespace fenriz::maintenance {

    void Slice::progress(double fraction, const std::string& text) {
        done_ = std::max(done_, std::clamp(fraction, 0.0, 1.0));
        all_.progress(base_ + share_ * done_, text);
    }

    namespace {

        std::vector<std::string> names(const std::vector<Item>& items) {
            std::vector<std::string> out;
            for (const Item& item : items)
                out.push_back(item.name);
            return out;
        }

        void apply(const Step& step, RootSession& root, Observer& observer) {
            g_autoptr(GCancellable) token = g_cancellable_new();
            if (step.id == ARCH)
                root.upgrade(step.items, observer, token);
            else if (step.id == AUR)
                apply_aur(step.items, PacmanConfig::load(), root, observer);
            else if (step.id == FLATPAK)
                apply_flatpak(step.items, observer);
            else if (step.id == FIRMWARE)
                apply_firmware(step.items, observer);
            else if (step.id == ORPHANS) {
                std::string text = "These packages were installed for others, and nothing needs them any more: ";
                for (size_t i = 0; i < step.items.size(); i++)
                    text += (i ? ", " : "") + step.items[i].name;
                if (observer.ask({text + ".", {"Cancel", "Remove"}, 0}) != 1)
                    throw Declined{};
                root.remove_orphans(names(step.items), observer, token);
            } else if (step.id == DOWNLOADS)
                root.clean_cache(observer, token);
            else
                throw std::runtime_error("Unknown step");
        }

    } // namespace

    std::vector<Result> run_steps(const std::vector<Step>& steps, const Apply& apply, Observer& observer) {
        std::vector<Result> results;
        bool stopped = false;
        for (size_t i = 0; i < steps.size(); i++) {
            const double share = 1.0 / static_cast<double>(steps.size());
            Slice slice(observer, static_cast<double>(i) * share, share);
            Result result{steps[i].id, Result::Done, {}};
            if (stopped) {
                result.outcome = Result::Cancelled;
                results.push_back(std::move(result));
                continue;
            }
            if (steps[i].id == AUR && std::ranges::any_of(results, [](const Result& r) {
                    return r.id == ARCH && r.outcome != Result::Done;
                })) {
                result.outcome = Result::Cancelled;
                result.error = "Waits until the Arch packages are updated";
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
        RootSession root(RootSession::pkexec());
        return run_steps(steps, [&root](const Step& step, Observer& o) { apply(step, root, o); }, observer);
    }

} // namespace fenriz::maintenance
