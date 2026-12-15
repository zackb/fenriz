#pragma once

#include <gio/gdesktopappinfo.h>
#include <gtk/gtk.h>

#include <map>
#include <string>
#include <vector>

namespace fenriz::desktop {

    namespace icons {

        struct Pos {
            int x = 0;
            int y = 0;
            bool operator==(const Pos&) const = default;
        };

        // Filename -> top-left corner, in logical pixels.
        using Positions = std::map<std::string, Pos>;

        std::string positions_path();
        Positions load_positions();
        void save_positions(const Positions& positions);

        // `pos` moved as little as needed for a whole icon to fit a `width` x `height` screen.
        Pos clamp(Pos pos, int width, int height);

        // The first grid cell, top to bottom then left to right, that overlaps nothing in `taken`.
        Pos first_free(const std::vector<Pos>& taken, int width, int height);

        // The grid cell nearest `pos` that overlaps nothing in `taken`, or `pos` clamped when there is none.
        Pos snap(Pos pos, const std::vector<Pos>& taken, int width, int height);

        // `from` moved by an offset shortened to keep the whole group on screen. With `snap`, each then takes its
        // nearest grid cell clear of `others` and of the rest of the group.
        std::vector<Pos> move_group(
            const std::vector<Pos>& from, std::vector<Pos> others, int dx, int dy, bool snap, int width, int height);

        // The XDG desktop directory, or "" when xdg-user-dirs has it disabled.
        std::string desktop_dir();

        // Whether a desktop entry may launch: executable, owned by root, or a link straight into an XDG
        // applications directory.
        bool trusted(const std::string& path);

        // Whether the desktop holds a link to an application's entry. Taken: another file has its name.
        enum class Pin { None, Pinned, Taken };
        Pin pin_state(const std::string& entry);

        // Add or remove that link, leaving anything that is not ours alone. Returns the resulting state.
        Pin toggle_pin(const std::string& entry);

        // Take a file off the desktop: a link to an application is deleted, anything else goes to the trash.
        bool remove(const std::string& path);

    } // namespace icons

    // The contents of the XDG desktop directory, drawn over one monitor's wallpaper.
    class Icons {
    public:
        Icons();
        ~Icons();

        Icons(const Icons&) = delete;
        Icons& operator=(const Icons&) = delete;

        // Move the icons onto `monitor`, whose surface holds `overlay`. Null for both takes them off screen.
        void attach(GtkOverlay* overlay, GdkMonitor* monitor);

    private:
        struct Item {
            std::string name;
            GtkWidget* widget;
            GDesktopAppInfo* app; // owned; null unless this is a trusted desktop entry
            icons::Pos pos;
            icons::Pos drag_from; // pos when the drag began
            bool selected = false;
        };

        void rebuild();
        void clear();
        void add_item(GFileInfo* info);
        void layout();
        void open(const Item& item);
        Item* item_at(double x, double y);
        void select(Item& item, bool selected);
        void select_only(const Item* only); // null selects nothing
        void drag_to(GtkGestureDrag* gesture, double dx, double dy);
        void band_to(GtkGestureDrag* gesture, double dx, double dy);

        static void on_dir_changed(GFileMonitor* m, GFile* file, GFile* other, GFileMonitorEvent event, gpointer data);
        static gboolean on_rebuild(gpointer data);
        static void on_geometry(GObject* monitor, GParamSpec* pspec, gpointer data);
        static void on_right_click(GtkGestureClick* gesture, int n_press, double x, double y, gpointer data);
        static void on_remove(GSimpleAction* action, GVariant* parameter, gpointer data);
        static void on_released(GtkGestureClick* gesture, int n_press, double x, double y, gpointer data);
        static void on_drag_begin(GtkGestureDrag* gesture, double x, double y, gpointer data);
        static void on_drag_update(GtkGestureDrag* gesture, double dx, double dy, gpointer data);
        static void on_drag_end(GtkGestureDrag* gesture, double dx, double dy, gpointer data);

        GFile* dir_ = nullptr; // owned; null when there is no desktop directory to show
        GFileMonitor* dir_monitor_ = nullptr;
        GtkWidget* fixed_ = nullptr; // owned, so it outlives the surface it sits on
        GtkWidget* menu_ = nullptr;  // child of fixed_
        GtkWidget* band_ = nullptr;  // child of fixed_; the selection rectangle, visible while it is drawn
        std::string menu_target_;    // the file menu_ was opened on; a name, since a rebuild replaces items_
        GtkOverlay* overlay_ = nullptr;
        GdkMonitor* monitor_ = nullptr; // owned
        gulong geometry_handler_ = 0;
        guint rebuild_timer_ = 0;

        std::vector<Item> items_;
        icons::Positions positions_;

        // Set from press to release. items_ must not change while it is.
        Item* pressed_ = nullptr;
        bool dragging_ = false; // moving the selection, or drawing the rectangle when nothing is pressed_
    };

} // namespace fenriz::desktop
