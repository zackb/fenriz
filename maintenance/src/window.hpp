#pragma once

#include <gtk/gtk.h>

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "apply.hpp"
#include "aur_build.hpp"
#include "desktop.hpp"
#include "status.hpp"
#include "system.hpp"

namespace fenriz::maintenance {

    // Where the window gets its facts. All but `load` and `restart_required` run on a worker thread.
    struct Backend {
        std::function<Status()> load;
        std::function<Status()> check;
        std::function<Cleanup()> cleanup;
        std::function<bool(const Status&)> restart_required;
        std::function<bool(const Status&)> stale;
        std::function<std::vector<Result>(const std::vector<Step>&, Observer&)> update;      // worker thread
        std::function<std::map<std::string, Changes>(const std::vector<Item>&)> aur_changes; // worker thread
        std::string merge_command; // opens the config files to merge in a terminal. Empty when that is not possible
        std::function<Background()> background;
        std::function<void(bool)> set_background;
    };

    class Window {
    public:
        Window(GtkApplication* app, Backend backend);
        ~Window();

        Window(const Window&) = delete;
        Window& operator=(const Window&) = delete;

        // Shows what is cached and refreshes it if it is stale.
        void present();
        void show_review();
        void show_disk(bool keep_ticks = false);
        // Installs what is ticked on the review page.
        void start_update();

    private:
        class RunObserver;

        // A row that opens to show more below it.
        struct Section {
            GtkWidget* box = nullptr;
            GtkWidget* header = nullptr; // toggle button
            GtkWidget* status = nullptr;
            GtkWidget* arrow = nullptr;
            GtkWidget* rows = nullptr;
        };

        Section section(const char* icon, const char* title);
        void set_section(const Section& s, const std::string& status, const char* css_class);
        GtkWidget* build_main();
        GtkWidget* build_review();
        GtkWidget* build_run();

        void refresh(bool network);
        void finished();
        void update();
        void update_packages();
        void update_firmware();
        void update_disk();
        void update_system();
        GtkWidget* build_disk();
        void update_disk_selection();
        void start_cleanup();
        void update_checked();
        GtkWidget* build_changes();
        void fill_review(bool keep_ticks);
        GtkWidget* changes_row(const Item& item);
        void update_selection();
        void show_main();
        void go_back();
        // What updating `item` changes in its build scripts.
        void show_changes(const Item& item);
        void load_changes();
        // Null until they are loaded.
        const Changes* changes_of(const Item& item) const;
        void merge_config_files();
        void toggle_background();
        // What ticking a source on the review page would install.
        std::vector<Item> installable(const std::string& id);
        void run(const std::vector<Step>& steps, const char* title);
        void show_page(const char* name);
        std::string page() const;
        // The page that is showing offers something other than what is known now.
        bool review_outdated() const;
        // The user is looking at something else.
        bool unattended() const;
        void ask(const Question& question, std::function<void(int)> answer);
        void answer(int choice);
        void stoppable(GCancellable* token);
        void append_log(const std::string& line);
        void finish_update(const std::vector<Result>& results);

        static gboolean on_close(GtkWindow*, gpointer data);
        static gboolean on_key(GtkEventControllerKey*, guint key, guint, GdkModifierType, gpointer data);
        static gboolean on_minute(gpointer data);

        GtkApplication* app_;
        Backend backend_;
        Status status_;
        Cleanup cleanup_;
        // What the review and disk pages list. Only this is installed or removed, whatever a check finds meanwhile.
        Status reviewed_;
        Cleanup offered_;
        std::vector<Item> aur_seen_; // the AUR updates whose changes the review page could show
        Background background_ = Background::NotInstalled;
        bool busy_ = false;     // a worker is running
        bool checking_ = false; // and it is asking the network
        bool updating_ = false; // or installing
        bool closing_ = false;  // quit once the worker is done
        bool opened_ = false;   // Packages was opened for the user once

        GtkWidget* window_ = nullptr;
        GtkWidget* stack_ = nullptr;
        GtkWidget* back_ = nullptr;
        GtkWidget* reload_ = nullptr;
        GtkWidget* spinner_ = nullptr;
        GtkWidget* headline_ = nullptr;
        GtkWidget* checked_ = nullptr;
        Section packages_, firmware_, disk_, system_;
        GtkWidget* review_button_ = nullptr;
        GtkWidget* review_ = nullptr; // the groups
        GtkWidget* review_scroll_ = nullptr;
        GtkWidget* selection_ = nullptr;
        GtkWidget* apply_ = nullptr;
        std::map<std::string, GtkWidget*> checks_; // source id -> check button, while the review is showing

        GtkWidget* cleanups_ = nullptr; // the groups on the disk page
        GtkWidget* reclaim_ = nullptr;
        std::map<std::string, GtkWidget*> disk_checks_; // cleanup id -> check button

        std::map<std::string, Changes> changes_; // package base and new version -> changes
        bool loading_changes_ = false;
        GtkWidget* changes_title_ = nullptr;
        GtkWidget* changes_summary_ = nullptr;
        GtkWidget* changes_text_ = nullptr;

        GtkWidget* run_headline_ = nullptr;
        GtkWidget* run_text_ = nullptr;
        GtkWidget* run_bar_ = nullptr;
        GtkWidget* run_notice_ = nullptr;
        GtkWidget* run_question_ = nullptr;
        GtkWidget* run_results_ = nullptr;
        GtkWidget* run_log_ = nullptr;
        GtkWidget* run_hint_ = nullptr;
        GtkWidget* run_restart_ = nullptr;
        GtkWidget* run_cancel_ = nullptr;
        GCancellable* token_ = nullptr; // stops the run, while that is possible
        GtkWidget* run_done_ = nullptr;
        std::function<void(int)> answer_; // set while a question is open
        int safe_answer_ = 0;
        std::vector<std::string> follow_ups_;

        guint minute_id_ = 0;
        GFileMonitor* monitor_ = nullptr;
    };

} // namespace fenriz::maintenance
