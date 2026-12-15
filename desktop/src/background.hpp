#pragma once

#include <gtk/gtk.h>

#include <map>
#include <memory>

#include "config.hpp"
#include "icons.hpp"

namespace fenriz::desktop {

    // One layer-shell surface per monitor, rebuilt as monitors come and go.
    class Background {
    public:
        explicit Background(const Config& cfg);
        ~Background();

        Background(const Background&) = delete;
        Background& operator=(const Background&) = delete;

        void start(GtkApplication* app);

        // Re-reads the config's wallpaper for every monitor and swaps it in place.
        void reload();

    private:
        struct Surface {
            GtkWindow* window;
            GtkWidget* content;
            GtkWidget* popover;
            GtkWidget* picture;
            GtkWidget* overlay;
        };

        void sync_monitors();
        void add_monitor(GdkMonitor* monitor);
        void drop_monitor(GdkMonitor* monitor);
        void apply_wallpaper(GdkMonitor* monitor, const Surface& surface);

        static void on_monitors_changed(GListModel* model, guint position, guint removed, guint added, gpointer data);
        static void on_right_click(GtkGestureClick* gesture, int n_press, double x, double y, gpointer data);

        const Config& cfg_;
        GtkApplication* app_ = nullptr;
        GMenuModel* menu_model_ = nullptr;
        std::map<GdkMonitor*, Surface> surfaces_;
        std::unique_ptr<Icons> icons_; // null when disabled
        gulong monitors_handler_ = 0;
    };

} // namespace fenriz::desktop
