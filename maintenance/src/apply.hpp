#pragma once

#include <gio/gio.h>

#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include "status.hpp"

namespace fenriz::maintenance {

    struct Question {
        std::string text;
        std::vector<std::string> choices;
        int safe = 0; // the choice that changes nothing; what closing the window answers
    };

    // Hears how a run is going. Called on the worker thread.
    class Observer {
    public:
        virtual ~Observer() = default;
        // `fraction` of the work done, 0..1, and one plain sentence about the current part.
        virtual void progress(double fraction, const std::string& text) = 0;
        // Something the user must do or know right now, such as replugging a device. Empty takes it back.
        virtual void notice(const std::string& text) = 0;
        // Something to do once the run is over.
        virtual void follow_up(const std::string& text) = 0;
        // Cancelling `token` stops the run. Null once it is too late for that.
        virtual void stoppable(GCancellable* token) = 0;
        // For the log, not for reading along.
        virtual void log(const std::string& line) = 0;
        // Blocks until answered. Returns an index into the choices.
        virtual int ask(const Question& question) = 0;
    };

    // Maps a part's own 0..1 onto its share of the whole, and never runs backwards.
    class Slice : public Observer {
    public:
        Slice(Observer& all, double base, double share) : all_(all), base_(base), share_(share) {}
        ~Slice() override { g_clear_object(&token_); }
        Slice(const Slice&) = delete;
        Slice& operator=(const Slice&) = delete;
        void progress(double fraction, const std::string& text) override;
        void notice(const std::string& text) override { all_.notice(text); }
        void follow_up(const std::string& text) override { all_.follow_up(text); }
        void stoppable(GCancellable* token) override {
            if (token)
                g_set_object(&token_, token);
            all_.stoppable(token);
        }
        void log(const std::string& line) override { all_.log(line); }
        int ask(const Question& question) override { return all_.ask(question); }

        // The user cancelled this part, if maybe too late to stop it.
        bool cancelled() const { return token_ && g_cancellable_is_cancelled(token_); }

    private:
        Observer& all_;
        double base_, share_;
        double done_ = 0;
        GCancellable* token_ = nullptr; // the last one offered
    };

    // The user said no, at a question or at the password prompt.
    struct Declined {};

    // The user cancelled the run. Nothing after this step starts.
    struct Stopped {};

    // Some items failed, but not all of them.
    struct PartlyDone : std::runtime_error {
        using std::runtime_error::runtime_error;
    };

    // Both install exactly the listed items. They block, and throw Declined, Stopped, or std::runtime_error with a
    // message fit to show. What was installed before a failure stays installed.
    void apply_flatpak(const std::vector<Item>& items, Observer& observer);
    void apply_firmware(const std::vector<Item>& items, Observer& observer);
    // Removes those that are still unused.
    void remove_runtimes(const std::vector<Item>& items, Observer& observer);
    // Deletes what find_build_files() lists.
    void remove_build_files(Observer& observer);

    // Steps that are no source of updates.
    inline constexpr const char* ORPHANS = "orphans"; // items are packages to remove
    inline constexpr const char* DOWNLOADS = "downloads";
    inline constexpr const char* RUNTIMES = "runtimes"; // items are Flatpak refs to remove
    inline constexpr const char* BUILD_FILES = "build files";

    struct Step {
        std::string id; // a source, or one of the above
        std::vector<Item> items;
    };

    struct Result {
        enum Outcome { Done, Failed, Cancelled };
        std::string id;
        Outcome outcome = Done;
        std::string error;
        bool partly = false; // failed, with some of it installed
        bool operator==(const Result&) const = default;
    };

    using Apply = std::function<void(const Step&, Observer&)>;

    // Runs the steps in order, each its own share of the progress. One that fails does not stop the rest; cancelling
    // does. AUR packages are built against what the Arch step installs, so they wait for that to succeed.
    std::vector<Result> run_steps(const std::vector<Step>& steps, const Apply& apply, Observer& observer);

    // The real thing: run_steps() with sleep and shutdown held off, and no check running meanwhile.
    std::vector<Result> run_update(const std::vector<Step>& steps, Observer& observer);

} // namespace fenriz::maintenance
