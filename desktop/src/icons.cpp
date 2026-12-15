#include "icons.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <optional>

#include "blur.hpp"
#include "config.hpp"
#include "spawn.hpp"

namespace fenriz::desktop {

    namespace {
        constexpr int ICON_SIZE = 48;
        constexpr int ITEM_WIDTH = 96;
        constexpr int ITEM_HEIGHT = 104;
        constexpr int CELL_WIDTH = ITEM_WIDTH + 8;
        constexpr int CELL_HEIGHT = ITEM_HEIGHT + 8;
        constexpr icons::Pos ORIGIN = {16, 48};
        constexpr guint REBUILD_DELAY_MS = 200;

        namespace fs = std::filesystem;

        bool is_free(icons::Pos cell, const std::vector<icons::Pos>& taken) {
            return std::none_of(taken.begin(), taken.end(), [&](const icons::Pos& t) {
                return std::abs(t.x - cell.x) < ITEM_WIDTH && std::abs(t.y - cell.y) < ITEM_HEIGHT;
            });
        }

        // What a symlink itself names, made absolute but not resolved further. Empty if `path` is not a link.
        fs::path link_target(const fs::path& path) {
            std::error_code ec;
            const fs::path target = fs::read_symlink(path, ec);
            return ec ? fs::path() : (path.parent_path() / target).lexically_normal();
        }

        // Checks the immediate target, because Flatpak's entries are links that lead out of the directory.
        bool links_to_application(const fs::path& path) {
            const fs::path target = link_target(path);
            if (target.empty())
                return false;
            auto inside = [&](const char* data_dir) {
                const fs::path rel = target.lexically_relative(fs::path(data_dir).lexically_normal() / "applications");
                return !rel.empty() && *rel.begin() != ".." && *rel.begin() != ".";
            };
            if (inside(g_get_user_data_dir()))
                return true;
            for (const char* const* dir = g_get_system_data_dirs(); *dir; dir++)
                if (inside(*dir))
                    return true;
            return false;
        }

        fs::path pin_path(const std::string& entry) {
            const std::string dir = icons::desktop_dir();
            return dir.empty() || entry.empty() ? fs::path() : fs::path(dir) / fs::path(entry).filename();
        }
    } // namespace

    namespace icons {

        std::string positions_path() {
            const std::string state = wallpaper_state_path();
            return state.empty() ? "" : std::filesystem::path(state).parent_path() / "desktop-icons";
        }

        Positions load_positions() {
            Positions out;
            GKeyFile* kf = g_key_file_new();
            if (g_key_file_load_from_file(kf, positions_path().c_str(), G_KEY_FILE_NONE, nullptr)) {
                char** groups = g_key_file_get_groups(kf, nullptr);
                for (char** g = groups; *g; g++) {
                    char* name = g_uri_unescape_string(*g, nullptr);
                    if (name && g_key_file_has_key(kf, *g, "x", nullptr) && g_key_file_has_key(kf, *g, "y", nullptr))
                        out[name] = {g_key_file_get_integer(kf, *g, "x", nullptr),
                                     g_key_file_get_integer(kf, *g, "y", nullptr)};
                    g_free(name);
                }
                g_strfreev(groups);
            }
            g_key_file_free(kf);
            return out;
        }

        void save_positions(const Positions& positions) {
            const std::string file = positions_path();
            if (file.empty())
                return;
            char* dir = g_path_get_dirname(file.c_str());
            g_mkdir_with_parents(dir, 0700);
            g_free(dir);

            GKeyFile* kf = g_key_file_new();
            for (const auto& [name, pos] : positions) {
                // filenames may have brackets and newlines, group name may not.
                char* group = g_uri_escape_string(name.c_str(), nullptr, FALSE);
                g_key_file_set_integer(kf, group, "x", pos.x);
                g_key_file_set_integer(kf, group, "y", pos.y);
                g_free(group);
            }
            GError* err = nullptr;
            if (!g_key_file_save_to_file(kf, file.c_str(), &err)) {
                g_warning("icons: cannot save positions: %s", err->message);
                g_error_free(err);
            }
            g_key_file_free(kf);
        }

        Pos clamp(Pos pos, int width, int height) {
            return {std::clamp(pos.x, 0, std::max(0, width - ITEM_WIDTH)),
                    std::clamp(pos.y, 0, std::max(0, height - ITEM_HEIGHT))};
        }

        Pos first_free(const std::vector<Pos>& taken, int width, int height) {
            for (int x = ORIGIN.x; x + ITEM_WIDTH <= width; x += CELL_WIDTH)
                for (int y = ORIGIN.y; y + ITEM_HEIGHT <= height; y += CELL_HEIGHT)
                    if (is_free({x, y}, taken))
                        return {x, y};
            return ORIGIN; // the screen is full, so stack them where they can be dragged apart
        }

        Pos snap(Pos pos, const std::vector<Pos>& taken, int width, int height) {
            auto distance = [&](Pos p) { return std::hypot(p.x - pos.x, p.y - pos.y); };
            std::optional<Pos> best;
            for (int x = ORIGIN.x; x + ITEM_WIDTH <= width; x += CELL_WIDTH)
                for (int y = ORIGIN.y; y + ITEM_HEIGHT <= height; y += CELL_HEIGHT)
                    if (const Pos cell = {x, y}; (!best || distance(cell) < distance(*best)) && is_free(cell, taken))
                        best = cell;
            return best.value_or(clamp(pos, width, height));
        }

        std::vector<Pos> move_group(
            const std::vector<Pos>& from, std::vector<Pos> others, int dx, int dy, bool snap, int width, int height) {
            if (from.empty())
                return {};
            const auto [left, right] = std::ranges::minmax(from, {}, &Pos::x);
            const auto [top, bottom] = std::ranges::minmax(from, {}, &Pos::y);
            dx = std::clamp(dx, -left.x, std::max(-left.x, width - ITEM_WIDTH - right.x));
            dy = std::clamp(dy, -top.y, std::max(-top.y, height - ITEM_HEIGHT - bottom.y));

            std::vector<Pos> out;
            for (const Pos& p : from) {
                Pos to = {p.x + dx, p.y + dy};
                if (snap) {
                    to = icons::snap(to, others, width, height);
                    others.push_back(to);
                }
                out.push_back(to);
            }
            return out;
        }

        std::string desktop_dir() {
            const char* path = g_get_user_special_dir(G_USER_DIRECTORY_DESKTOP);
            if (!path)
                return "";
            // xdg-user-dirs points a disabled directory at $HOME.
            GFile* dir = g_file_new_for_path(path);
            GFile* home = g_file_new_for_path(g_get_home_dir());
            const bool disabled = g_file_equal(dir, home);
            g_object_unref(home);
            g_object_unref(dir);
            return disabled ? "" : path;
        }

        bool trusted(const std::string& path) {
            struct stat st;
            return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
                   (st.st_uid == 0 || access(path.c_str(), X_OK) == 0 || links_to_application(path));
        }

        Pin pin_state(const std::string& entry) {
            const fs::path link = pin_path(entry);
            std::error_code ec;
            if (link.empty() || !fs::exists(fs::symlink_status(link, ec)))
                return Pin::None;
            return link_target(link) == fs::path(entry).lexically_normal() ? Pin::Pinned : Pin::Taken;
        }

        Pin toggle_pin(const std::string& entry) {
            const fs::path link = pin_path(entry);
            if (link.empty())
                return Pin::None;
            std::error_code ec;
            switch (pin_state(entry)) {
            case Pin::None:
                fs::create_directories(link.parent_path(), ec);
                if (!ec)
                    fs::create_symlink(entry, link, ec);
                break;
            case Pin::Pinned:
                fs::remove(link, ec);
                break;
            case Pin::Taken:
                break;
            }
            if (ec)
                g_warning("icons: %s: %s", link.c_str(), ec.message().c_str());
            return pin_state(entry);
        }

        bool remove(const std::string& path) {
            if (links_to_application(path)) {
                std::error_code ec;
                fs::remove(path, ec);
                if (ec)
                    g_warning("icons: %s: %s", path.c_str(), ec.message().c_str());
                return !ec;
            }
            GFile* file = g_file_new_for_path(path.c_str());
            GError* err = nullptr;
            const bool ok = g_file_trash(file, nullptr, &err);
            if (!ok) {
                g_warning("icons: %s", err->message);
                g_error_free(err);
            }
            g_object_unref(file);
            return ok;
        }

    } // namespace icons

    Icons::Icons() : positions_(icons::load_positions()) {
        fixed_ = gtk_fixed_new();
        g_object_ref_sink(fixed_);

        // Both gestures sit on the container, an icon that moves under its own gesture shifts the coordinates the
        // gesture reports.
        GtkGesture* click = gtk_gesture_click_new();
        g_signal_connect(click, "released", G_CALLBACK(on_released), this);
        gtk_widget_add_controller(fixed_, GTK_EVENT_CONTROLLER(click));

        GtkGesture* drag = gtk_gesture_drag_new();
        g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), this);
        g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_update), this);
        g_signal_connect(drag, "drag-end", G_CALLBACK(on_drag_end), this);
        gtk_widget_add_controller(fixed_, GTK_EVENT_CONTROLLER(drag));

        GtkGesture* right_click = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(right_click), GDK_BUTTON_SECONDARY);
        g_signal_connect(right_click, "pressed", G_CALLBACK(on_right_click), this);
        gtk_widget_add_controller(fixed_, GTK_EVENT_CONTROLLER(right_click));

        GSimpleAction* remove = g_simple_action_new("remove", nullptr);
        g_signal_connect(remove, "activate", G_CALLBACK(on_remove), this);
        GSimpleActionGroup* actions = g_simple_action_group_new();
        g_action_map_add_action(G_ACTION_MAP(actions), G_ACTION(remove));
        gtk_widget_insert_action_group(fixed_, "icon", G_ACTION_GROUP(actions));
        g_object_unref(remove);
        g_object_unref(actions);

        band_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(band_, "desktop-selection");
        gtk_widget_set_can_target(band_, FALSE);
        gtk_widget_set_visible(band_, FALSE);
        gtk_fixed_put(GTK_FIXED(fixed_), band_, 0, 0);

        menu_ = gtk_popover_menu_new_from_model(nullptr);
        gtk_widget_set_parent(menu_, fixed_);
        gtk_popover_set_has_arrow(GTK_POPOVER(menu_), FALSE);
        gtk_popover_set_position(GTK_POPOVER(menu_), GTK_POS_RIGHT);
        gtk_widget_set_valign(menu_, GTK_ALIGN_START);
        blur::attach(GTK_NATIVE(menu_));

        const std::string path = icons::desktop_dir();
        if (path.empty())
            return;
        dir_ = g_file_new_for_path(path.c_str());

        GError* err = nullptr;
        dir_monitor_ = g_file_monitor_directory(dir_, G_FILE_MONITOR_WATCH_MOVES, nullptr, &err);
        if (dir_monitor_) {
            g_signal_connect(dir_monitor_, "changed", G_CALLBACK(on_dir_changed), this);
        } else {
            g_warning("icons: cannot watch %s: %s", path.c_str(), err->message);
            g_error_free(err);
        }
    }

    Icons::~Icons() {
        attach(nullptr, nullptr);
        if (rebuild_timer_)
            g_source_remove(rebuild_timer_);
        if (dir_monitor_) {
            g_signal_handlers_disconnect_by_data(dir_monitor_, this);
            g_object_unref(dir_monitor_);
        }
        clear();
        gtk_widget_unparent(menu_);
        g_clear_object(&dir_);
        g_object_unref(fixed_);
    }

    void Icons::attach(GtkOverlay* overlay, GdkMonitor* monitor) {
        if (overlay == overlay_ && monitor == monitor_)
            return;
        if (monitor_) {
            gtk_overlay_remove_overlay(overlay_, fixed_);
            g_signal_handler_disconnect(monitor_, geometry_handler_);
            g_clear_object(&monitor_);
        }
        pressed_ = nullptr;
        dragging_ = false;
        gtk_widget_set_visible(band_, FALSE);
        gtk_popover_popdown(GTK_POPOVER(menu_));
        overlay_ = overlay;
        if (!monitor)
            return;

        monitor_ = GDK_MONITOR(g_object_ref(monitor));
        geometry_handler_ = g_signal_connect(monitor_, "notify::geometry", G_CALLBACK(on_geometry), this);
        gtk_overlay_add_overlay(overlay_, fixed_);
        rebuild();
    }

    void Icons::clear() {
        for (Item& item : items_) {
            gtk_fixed_remove(GTK_FIXED(fixed_), item.widget);
            g_clear_object(&item.app);
        }
        items_.clear();
    }

    void Icons::rebuild() {
        clear();
        if (!dir_)
            return;

        GError* err = nullptr;
        GFileEnumerator* files = g_file_enumerate_children(
            dir_,
            G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME "," G_FILE_ATTRIBUTE_STANDARD_ICON
                                           "," G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN,
            G_FILE_QUERY_INFO_NONE,
            nullptr,
            &err);
        if (!files) {
            if (!g_error_matches(err, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
                g_warning("icons: %s", err->message);
            g_error_free(err);
            return;
        }
        while (GFileInfo* info = g_file_enumerator_next_file(files, nullptr, nullptr)) {
            if (!g_file_info_get_attribute_boolean(info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN))
                add_item(info);
            g_object_unref(info);
        }
        g_object_unref(files);

        std::sort(items_.begin(), items_.end(), [](const Item& a, const Item& b) { return a.name < b.name; });
        layout();
    }

    void Icons::add_item(GFileInfo* info) {
        const std::string name = g_file_info_get_name(info);
        const char* label_text = g_file_info_get_display_name(info);
        GIcon* icon = g_file_info_get_icon(info);

        GDesktopAppInfo* app = nullptr;
        if (g_str_has_suffix(name.c_str(), ".desktop")) {
            GFile* file = g_file_get_child(dir_, name.c_str());
            char* path = g_file_get_path(file);
            if (path && icons::trusted(path))
                app = g_desktop_app_info_new_from_filename(path);
            const bool uninstalled = path && !fs::exists(path) && links_to_application(path);
            g_free(path);
            g_object_unref(file);
            if (uninstalled)
                return;
        }
        GtkWidget* image = gtk_image_new();
        if (app) {
            label_text = g_app_info_get_display_name(G_APP_INFO(app));
            icon = g_app_info_get_icon(G_APP_INFO(app));
            GtkIconTheme* theme = gtk_icon_theme_get_for_display(gdk_display_get_default());
            if (icon && G_IS_THEMED_ICON(icon) && !gtk_icon_theme_has_gicon(theme, icon))
                icon = nullptr;
        }
        if (icon)
            gtk_image_set_from_gicon(GTK_IMAGE(image), icon);
        else
            gtk_image_set_from_icon_name(GTK_IMAGE(image), app ? "application-x-executable" : "text-x-generic");
        gtk_image_set_pixel_size(GTK_IMAGE(image), ICON_SIZE);

        GtkWidget* label = gtk_label_new(label_text);
        gtk_label_set_wrap(GTK_LABEL(label), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_lines(GTK_LABEL(label), 2);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 11);
        PangoAttrList* attrs = pango_attr_list_new();
        pango_attr_list_insert(attrs, pango_attr_insert_hyphens_new(FALSE)); // a hyphen would read as part of the name
        gtk_label_set_attributes(GTK_LABEL(label), attrs);
        pango_attr_list_unref(attrs);

        GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        gtk_widget_add_css_class(box, "desktop-icon");
        gtk_widget_set_size_request(box, ITEM_WIDTH, -1);
        gtk_box_append(GTK_BOX(box), image);
        gtk_box_append(GTK_BOX(box), label);

        gtk_fixed_put(GTK_FIXED(fixed_), box, 0, 0);
        items_.push_back(Item{name, box, app, {}, {}});
    }

    void Icons::layout() {
        GdkRectangle screen;
        gdk_monitor_get_geometry(monitor_, &screen);
        if (screen.width <= 0 || screen.height <= 0)
            return; // notify::geometry follows once the size is known

        // Remembered icons claim their places first.
        std::vector<icons::Pos> taken;
        std::vector<Item*> unplaced;
        for (Item& item : items_) {
            auto it = positions_.find(item.name);
            if (it == positions_.end()) {
                unplaced.push_back(&item);
                continue;
            }
            item.pos = icons::clamp(it->second, screen.width, screen.height);
            taken.push_back(item.pos);
        }
        for (Item* item : unplaced) {
            item->pos = icons::first_free(taken, screen.width, screen.height);
            taken.push_back(item->pos);
            positions_[item->name] = item->pos;
        }
        for (const Item& item : items_)
            gtk_fixed_move(GTK_FIXED(fixed_), item.widget, item.pos.x, item.pos.y);
        // editors save by rename, so a file can vanish for a moment
        if (!unplaced.empty())
            icons::save_positions(positions_);
    }

    void Icons::open(const Item& item) {
        if (item.app) {
            spawn::app(G_APP_INFO(item.app));
            return;
        }
        GFile* file = g_file_get_child(dir_, item.name.c_str());
        GError* err = nullptr;
        GFileInfo* info =
            g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE, G_FILE_QUERY_INFO_NONE, nullptr, &err);
        if (info) {
            const char* type = g_file_info_get_content_type(info);
            if (GAppInfo* handler = type ? g_app_info_get_default_for_type(type, FALSE) : nullptr) {
                char* uri = g_file_get_uri(file);
                spawn::app(handler, uri);
                g_free(uri);
                g_object_unref(handler);
            } else {
                g_warning("icons: no application opens %s (%s)", item.name.c_str(), type ? type : "unknown type");
            }
            g_object_unref(info);
        } else {
            g_warning("icons: %s", err->message);
            g_error_free(err);
        }
        g_object_unref(file);
    }

    Icons::Item* Icons::item_at(double x, double y) {
        GtkWidget* hit = gtk_widget_pick(fixed_, x, y, GTK_PICK_DEFAULT);
        while (hit && hit != fixed_ && gtk_widget_get_parent(hit) != fixed_)
            hit = gtk_widget_get_parent(hit);
        for (Item& item : items_)
            if (item.widget == hit)
                return &item;
        return nullptr;
    }

    void Icons::select(Item& item, bool selected) {
        item.selected = selected;
        if (selected)
            gtk_widget_add_css_class(item.widget, "selected");
        else
            gtk_widget_remove_css_class(item.widget, "selected");
    }

    void Icons::select_only(const Item* only) {
        for (Item& item : items_)
            select(item, &item == only);
    }

    // Move the selection with the pointer, on the grid while Ctrl is down.
    void Icons::drag_to(GtkGestureDrag* gesture, double dx, double dy) {
        GdkRectangle screen;
        gdk_monitor_get_geometry(monitor_, &screen);
        std::vector<Item*> group;
        std::vector<icons::Pos> from, others;
        for (Item& item : items_) {
            if (item.selected) {
                group.push_back(&item);
                from.push_back(item.drag_from);
            } else {
                others.push_back(item.pos);
            }
        }
        const bool snap =
            gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(gesture)) & GDK_CONTROL_MASK;
        const std::vector<icons::Pos> to = icons::move_group(
            from, others, static_cast<int>(dx), static_cast<int>(dy), snap, screen.width, screen.height);
        for (size_t i = 0; i < group.size(); i++) {
            group[i]->pos = to[i];
            gtk_fixed_move(GTK_FIXED(fixed_), group[i]->widget, to[i].x, to[i].y);
        }
    }

    // Stretch the rectangle to the pointer and select what it touches.
    void Icons::band_to(GtkGestureDrag* gesture, double dx, double dy) {
        GdkRectangle screen;
        gdk_monitor_get_geometry(monitor_, &screen);
        double x, y;
        gtk_gesture_drag_get_start_point(gesture, &x, &y);
        const int x0 = static_cast<int>(x), y0 = static_cast<int>(y);
        const int x1 = std::clamp(static_cast<int>(x + dx), 0, std::max(0, screen.width));
        const int y1 = std::clamp(static_cast<int>(y + dy), 0, std::max(0, screen.height));
        const GdkRectangle band = {
            std::min(x0, x1), std::min(y0, y1), std::max(1, std::abs(x1 - x0)), std::max(1, std::abs(y1 - y0))};

        gtk_fixed_move(GTK_FIXED(fixed_), band_, band.x, band.y);
        gtk_widget_set_size_request(band_, band.width, band.height);
        gtk_widget_set_visible(band_, TRUE);
        for (Item& item : items_) {
            const GdkRectangle box = {
                item.pos.x, item.pos.y, gtk_widget_get_width(item.widget), gtk_widget_get_height(item.widget)};
            select(item, gdk_rectangle_intersect(&band, &box, nullptr));
        }
    }

    void Icons::on_dir_changed(GFileMonitor*, GFile*, GFile*, GFileMonitorEvent event, gpointer data) {
        // A file being written sends these continuously; CHANGES_DONE_HINT follows.
        if (event == G_FILE_MONITOR_EVENT_CHANGED)
            return;
        auto* self = static_cast<Icons*>(data);
        if (self->rebuild_timer_)
            g_source_remove(self->rebuild_timer_);
        self->rebuild_timer_ = g_timeout_add(REBUILD_DELAY_MS, on_rebuild, self);
    }

    gboolean Icons::on_rebuild(gpointer data) {
        auto* self = static_cast<Icons*>(data);
        if (self->pressed_)
            return G_SOURCE_CONTINUE; // a rebuild would destroy the icon being held
        self->rebuild_timer_ = 0;
        if (self->monitor_)
            self->rebuild();
        return G_SOURCE_REMOVE;
    }

    void Icons::on_geometry(GObject*, GParamSpec*, gpointer data) { static_cast<Icons*>(data)->layout(); }

    void Icons::on_right_click(GtkGestureClick* gesture, int, double x, double y, gpointer data) {
        auto* self = static_cast<Icons*>(data);
        const Item* item = self->item_at(x, y);
        if (!item)
            return;              // the desktop menu's
        self->select_only(item); // the menu acts on this one alone
        gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
        self->menu_target_ = fs::path(icons::desktop_dir()) / item->name;

        GMenu* model = g_menu_new();
        g_menu_append(
            model, links_to_application(self->menu_target_) ? "Remove from Desktop" : "Move to Trash", "icon.remove");
        gtk_popover_menu_set_menu_model(GTK_POPOVER_MENU(self->menu_), G_MENU_MODEL(model));
        g_object_unref(model);

        const GdkRectangle at = {static_cast<int>(x), static_cast<int>(y), 1, 1};
        gtk_popover_set_pointing_to(GTK_POPOVER(self->menu_), &at);
        gtk_popover_popup(GTK_POPOVER(self->menu_));
    }

    void Icons::on_remove(GSimpleAction*, GVariant*, gpointer data) {
        icons::remove(static_cast<Icons*>(data)->menu_target_);
    }

    void Icons::on_released(GtkGestureClick*, int n_press, double x, double y, gpointer data) {
        auto* self = static_cast<Icons*>(data);
        if (n_press != 2 || self->dragging_)
            return;
        if (const Item* item = self->item_at(x, y))
            self->open(*item);
    }

    void Icons::on_drag_begin(GtkGestureDrag*, double x, double y, gpointer data) {
        auto* self = static_cast<Icons*>(data);
        self->dragging_ = false;
        self->pressed_ = self->item_at(x, y);
        if (!self->pressed_ || !self->pressed_->selected)
            self->select_only(self->pressed_);
        for (Item& item : self->items_)
            item.drag_from = item.pos;
    }

    void Icons::on_drag_update(GtkGestureDrag* gesture, double dx, double dy, gpointer data) {
        auto* self = static_cast<Icons*>(data);
        if (!self->dragging_) {
            if (!gtk_drag_check_threshold(self->fixed_, 0, 0, static_cast<int>(dx), static_cast<int>(dy)))
                return;
            self->dragging_ = true;
            gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED); // cancels the click
            if (!self->pressed_)
                gtk_widget_insert_before(self->band_, self->fixed_, nullptr); // raise
            for (Item& item : self->items_)
                if (item.selected)
                    gtk_widget_insert_before(item.widget, self->fixed_, nullptr);
        }
        if (self->pressed_)
            self->drag_to(gesture, dx, dy);
        else
            self->band_to(gesture, dx, dy);
    }

    void Icons::on_drag_end(GtkGestureDrag* gesture, double dx, double dy, gpointer data) {
        auto* self = static_cast<Icons*>(data);
        if (self->pressed_ && self->dragging_) {
            self->drag_to(gesture, dx, dy); // Ctrl may have changed since the last motion
            for (const Item& item : self->items_)
                if (item.selected)
                    self->positions_[item.name] = item.pos;
            icons::save_positions(self->positions_);
        } else if (self->pressed_) {
            self->select_only(self->pressed_);
        }
        gtk_widget_set_visible(self->band_, FALSE);
        self->pressed_ = nullptr;
        self->dragging_ = false;
    }

} // namespace fenriz::desktop
