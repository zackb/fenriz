#include "apply.hpp"

#include <algorithm>
#include <filesystem>
#include <stdexcept>

#include "aur_build.hpp"
#include "desktop.hpp"
#include "lock.hpp"
#include "root.hpp"
#include "system.hpp"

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
            else if (step.id == ORPHANS)
                root.remove_orphans(names(step.items), observer, token);
            else if (step.id == RUNTIMES)
                remove_runtimes(step.items, observer);
            else if (step.id == BUILD_FILES)
                remove_build_files(observer);
            else if (step.id == DOWNLOADS)
                root.clean_cache(observer, token);
            else
                throw std::runtime_error("Unknown step");
        }

    } // namespace

    void remove_build_files(Observer& observer) {
        namespace fs = std::filesystem;
        g_autoptr(GCancellable) token = g_cancellable_new();
        observer.stoppable(token);
        const std::vector<std::string> dirs = find_build_files().dirs;
        size_t failed = 0;
        for (size_t i = 0; i < dirs.size(); i++) {
            if (g_cancellable_is_cancelled(token))
                throw Stopped{};
            observer.progress(static_cast<double>(i) / static_cast<double>(dirs.size()), "Deleting AUR build files");
            observer.log("deleting " + dirs[i]);
            std::error_code err;
            // Go and others write-protect the folders they download into. Each is opened up before it is entered.
            const auto open_up = [](const fs::path& dir) {
                std::error_code ignored;
                fs::permissions(dir, fs::perms::owner_all, fs::perm_options::add | fs::perm_options::nofollow, ignored);
            };
            open_up(dirs[i]);
            for (auto f = fs::recursive_directory_iterator(dirs[i], err); !err && f != fs::end(f); f.increment(err))
                if (std::error_code ignored; fs::is_directory(f->symlink_status(ignored)))
                    open_up(f->path());
            fs::remove_all(dirs[i], err);
            failed += static_cast<bool>(err);
        }
        if (failed)
            throw std::runtime_error("Could not delete " + std::to_string(failed) + " folders");
    }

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
