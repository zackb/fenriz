#pragma once

#include <gtk/gtk.h>

#include <optional>
#include <string>
#include <vector>

#include "config.hpp"
#include "frecency.hpp"
#include "search.hpp"

namespace fenriz::desktop {

    // Application launcher: desktop entries, ranked by match quality then frecency.
    // plus a calculator... because.
    class Launcher {
    public:
        explicit Launcher(const Config& cfg);
        ~Launcher();

        Launcher(const Launcher&) = delete;
        Launcher& operator=(const Launcher&) = delete;

        // Build the window and load the entries ahead of the first toggle.
        void prewarm(GtkApplication* app);
        void toggle(GtkApplication* app);
        void close();

    private:
        struct Entry {
            GAppInfo* info = nullptr; // owned
            std::string id;
            MatchFields fields;
        };

        void build(GtkApplication* app);
        void load_entries();
        void refilter();
        void activate_row(GtkListBoxRow* row);
        void move_selection(int delta);
        GtkWidget* make_pin(const Entry& entry);
        void toggle_pin(GtkListBoxRow* row);

        static void on_apps_changed(GAppInfoMonitor* monitor, gpointer data);
        static void on_search_changed(GtkEditable* editable, gpointer data);
        static void on_pin_clicked(GtkButton* button, gpointer data);
        static void on_row_activated(GtkListBox* box, GtkListBoxRow* row, gpointer data);
        static gboolean on_key(GtkEventControllerKey* c, guint keyval, guint code, GdkModifierType state, gpointer d);

        const Config& cfg_;
        UsageStore usage_;
        std::vector<Entry> entries_;
        bool entries_stale_ = true;
        std::vector<int> shown_;
        std::optional<std::string> calc_result_; // shown as the first row when set
        GAppInfoMonitor* app_monitor_ = nullptr; // owned
        GtkWindow* window_ = nullptr;
        GtkWidget* search_ = nullptr;
        GtkWidget* list_ = nullptr;
    };

} // namespace fenriz::desktop
