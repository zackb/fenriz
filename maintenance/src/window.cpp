#include "window.hpp"

#include <algorithm>
#include <future>
#include <memory>
#include <span>
#include <sstream>
#include <thread>
#include <utility>

#include "desktop.hpp"

namespace fenriz::maintenance {

    namespace {

        struct Label {
            const char* id;
            const char* name;
        };
        constexpr Label PACKAGE_SOURCES[] = {{ARCH, "Arch repositories"}, {AUR, "AUR"}, {FLATPAK, "Flatpak"}};
        // Every source, in the order updates are installed.
        constexpr Label SOURCES[] = {
            {ARCH, "Arch repositories"}, {AUR, "AUR"}, {FLATPAK, "Flatpak"}, {FIRMWARE, "Firmware"}};
        // Every kind of cleanup, in the order they run. The first one that needs the password comes first.
        constexpr Label CLEANUPS[] = {{DOWNLOADS, "Old downloads"},
                                      {BUILD_FILES, "AUR build files"},
                                      {RUNTIMES, "Unused Flatpak runtimes"},
                                      {ORPHANS, "Unused packages"}};

        bool is_cleanup(const std::string& id) {
            return std::ranges::any_of(CLEANUPS, [&id](const Label& l) { return id == l.id; });
        }

        std::string bytes(int64_t size) {
            g_autofree char* text = g_format_size(static_cast<guint64>(size));
            return text;
        }

        // What removing this would free, in bytes.
        int64_t reclaimable(const Cleanup& c, const std::string& id) {
            return id == DOWNLOADS     ? c.old_packages.size
                   : id == BUILD_FILES ? c.build_files.size
                   : id == RUNTIMES    ? c.runtimes_size
                                       : c.orphans_size;
        }

        bool can_clean(const Cleanup& c, const std::string& id) {
            return id == DOWNLOADS     ? !c.old_packages.files.empty() || !c.old_packages.abandoned.empty()
                   : id == BUILD_FILES ? !c.build_files.dirs.empty()
                   : id == RUNTIMES    ? !c.runtimes.empty()
                                       : !c.orphans.empty();
        }

        std::string changes_key(const Item& item) { return item.base + " " + item.new_version; }

        GtkWidget* small_button(const char* text) {
            GtkWidget* button = gtk_button_new_with_label(text);
            gtk_widget_add_css_class(button, "maintenance-button");
            return button;
        }

        GtkWidget* monospace_view() {
            GtkWidget* view = gtk_text_view_new();
            gtk_text_view_set_editable(GTK_TEXT_VIEW(view), FALSE);
            gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(view), FALSE);
            gtk_text_view_set_monospace(GTK_TEXT_VIEW(view), TRUE);
            gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
            return view;
        }

        void on_main(std::function<void()> fn) {
            g_idle_add_once(
                [](gpointer data) {
                    auto* f = static_cast<std::function<void()>*>(data);
                    (*f)();
                    delete f;
                },
                new std::function<void()>(std::move(fn)));
        }

        GtkWidget* label(const std::string& text, const char* css_class = nullptr) {
            GtkWidget* w = gtk_label_new(text.c_str());
            gtk_label_set_xalign(GTK_LABEL(w), 0);
            if (css_class)
                gtk_widget_add_css_class(w, css_class);
            return w;
        }

        GtkWidget* wrapped(const std::string& text, const char* css_class) {
            GtkWidget* w = label(text, css_class);
            gtk_label_set_wrap(GTK_LABEL(w), TRUE);
            gtk_label_set_wrap_mode(GTK_LABEL(w), PANGO_WRAP_WORD_CHAR);
            return w;
        }

        // One line, cut short; the rest is in the tooltip.
        GtkWidget* ellipsized(const std::string& text, const char* css_class) {
            GtkWidget* w = label(text, css_class);
            gtk_label_set_ellipsize(GTK_LABEL(w), PANGO_ELLIPSIZE_END);
            gtk_widget_set_tooltip_text(w, text.c_str());
            return w;
        }

        void clear(GtkWidget* box) {
            while (GtkWidget* child = gtk_widget_get_first_child(box))
                gtk_box_remove(GTK_BOX(box), child);
        }

        // For filling a page again: that scrolls it to the top, and this takes it back once the new rows have their
        // size.
        void keep_scroll(GtkWidget* content) {
            GtkWidget* scrolled = gtk_widget_get_ancestor(content, GTK_TYPE_SCROLLED_WINDOW);
            struct Place {
                double value;
                int frames = 0;
            };
            gtk_widget_add_tick_callback(
                scrolled,
                [](GtkWidget* w, GdkFrameClock*, gpointer data) -> gboolean {
                    auto* place = static_cast<Place*>(data);
                    if (++place->frames < 2) // rows are measured after the first
                        return G_SOURCE_CONTINUE;
                    gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(w)), place->value);
                    return G_SOURCE_REMOVE;
                },
                new Place{gtk_adjustment_get_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scrolled)))},
                [](gpointer data) { delete static_cast<Place*>(data); });
        }

        std::string count(size_t n, const char* one, const char* many) {
            return std::to_string(n) + " " + (n == 1 ? one : many);
        }

        std::string joined(const std::vector<std::string>& parts, const char* separator) {
            std::string out;
            for (const std::string& p : parts)
                out += (out.empty() ? "" : separator) + p;
            return out;
        }

        // Title and detail on the left, a value on the right.
        GtkWidget* row(GtkWidget* title, GtkWidget* detail, GtkWidget* value) {
            GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
            gtk_widget_add_css_class(box, "maintenance-row");
            GtkWidget* text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_set_hexpand(text, TRUE);
            gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
            gtk_box_append(GTK_BOX(text), title);
            if (detail)
                gtk_box_append(GTK_BOX(text), detail);
            gtk_box_append(GTK_BOX(box), text);
            if (value) {
                gtk_widget_set_valign(value, GTK_ALIGN_CENTER);
                gtk_box_append(GTK_BOX(box), value);
            }
            return box;
        }

        GtkWidget* card(GtkWidget* parent) {
            GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_add_css_class(box, "maintenance-section");
            gtk_widget_add_css_class(box, "maintenance-group");
            gtk_box_append(GTK_BOX(parent), box);
            return box;
        }

        // The top line of a card that can be chosen: a check button, which is returned, and a value.
        GtkWidget* check_header(GtkWidget* box, const char* name, const std::string& value) {
            GtkWidget* check = gtk_check_button_new_with_label(name);
            gtk_widget_add_css_class(check, "maintenance-title");
            gtk_widget_set_hexpand(check, TRUE);
            GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
            gtk_box_append(GTK_BOX(header), check);
            gtk_box_append(GTK_BOX(header), label(value, "maintenance-count"));
            gtk_box_append(GTK_BOX(box), header);
            return check;
        }

        // Centres `child` and stops it growing past a readable width, for windows a tiling compositor made wide.
        GtkWidget* clamped(GtkWidget* child) {
            GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_set_layout_manager(
                box,
                gtk_custom_layout_new(
                    nullptr,
                    [](GtkWidget* w, GtkOrientation o, int size, int* min, int* nat, int* min_base, int* nat_base) {
                        gtk_widget_measure(gtk_widget_get_first_child(w), o, size, min, nat, min_base, nat_base);
                    },
                    [](GtkWidget* w, int width, int height, int baseline) {
                        constexpr int MAX_WIDTH = 680;
                        const int used = std::min(width, MAX_WIDTH);
                        const GtkAllocation area = {(width - used) / 2, 0, used, height};
                        gtk_widget_size_allocate(gtk_widget_get_first_child(w), &area, baseline);
                    }));
            gtk_box_append(GTK_BOX(box), child);
            return box;
        }

        // Unsaved work is at stake, so it takes a second click within a few seconds.
        GtkWidget* restart_button() {
            GtkWidget* button = gtk_button_new_with_label("Restart");
            gtk_widget_add_css_class(button, "maintenance-button");
            g_signal_connect(button,
                             "clicked",
                             G_CALLBACK(+[](GtkButton* b, gpointer) {
                                 if (gtk_widget_has_css_class(GTK_WIDGET(b), "confirm")) {
                                     std::thread(restart_computer).detach(); // may wait for a password
                                     return;
                                 }
                                 gtk_button_set_label(b, "Click again to restart");
                                 gtk_widget_add_css_class(GTK_WIDGET(b), "confirm");
                                 g_timeout_add_seconds_full(
                                     G_PRIORITY_DEFAULT,
                                     4,
                                     [](gpointer data) {
                                         gtk_button_set_label(GTK_BUTTON(data), "Restart");
                                         gtk_widget_remove_css_class(GTK_WIDGET(data), "confirm");
                                         return G_SOURCE_REMOVE;
                                     },
                                     g_object_ref(b),
                                     g_object_unref);
                             }),
                             nullptr);
            return button;
        }

        GtkWidget* item_row(const Item& item) {
            std::string detail = item.description;
            if (!item.scope.empty())
                detail = (item.scope == "user" ? "Only for you" : "All users") + (detail.empty() ? "" : " · " + detail);
            GtkWidget* description = detail.empty() ? nullptr : ellipsized(detail, "maintenance-dim");

            GtkWidget* version;
            if (item.new_version.empty())
                version = label("Will be removed", "maintenance-alert");
            else if (item.old_version.empty())
                version = label("New", "maintenance-dim");
            else if (item.old_version == item.new_version)
                version = label("New build", "maintenance-dim");
            else {
                version = label(item.old_version + " → " + item.new_version, "maintenance-version");
                gtk_label_set_ellipsize(GTK_LABEL(version), PANGO_ELLIPSIZE_MIDDLE);
                gtk_label_set_max_width_chars(GTK_LABEL(version), 32);
                gtk_widget_set_tooltip_text(version, (item.old_version + " → " + item.new_version).c_str());
            }
            return row(ellipsized(item.name, "maintenance-name"), description, version);
        }

    } // namespace

    // Carries what the worker reports over to the main thread. Callbacks hold the window and not the observer, which
    // may be gone by the time they run. The window lasts as long as the process does.
    class Window::RunObserver : public Observer {
    public:
        explicit RunObserver(Window& window) : w_(window) {}

        void progress(double fraction, const std::string& text) override {
            on_main([&w = w_, fraction, text] {
                gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(w.run_bar_), fraction);
                gtk_label_set_text(GTK_LABEL(w.run_text_), text.c_str());
            });
        }
        void notice(const std::string& text) override {
            on_main([&w = w_, text] {
                gtk_label_set_text(GTK_LABEL(w.run_notice_), text.c_str());
                gtk_widget_set_visible(w.run_notice_, !text.empty());
            });
        }
        void follow_up(const std::string& text) override {
            on_main([&w = w_, text] { w.follow_ups_.push_back(text); });
        }
        void stoppable(GCancellable* token) override {
            if (token)
                g_object_ref(token); // the window's, from here on
            on_main([&w = w_, token] { w.stoppable(token); });
        }
        void log(const std::string& line) override {
            g_message("update: %s", line.c_str());
            on_main([&w = w_, line] { w.append_log(line); });
        }
        int ask(const Question& question) override {
            auto answer = std::make_shared<std::promise<int>>();
            on_main(
                [&w = w_, question, answer] { w.ask(question, [answer](int choice) { answer->set_value(choice); }); });
            return answer->get_future().get();
        }

    private:
        Window& w_;
    };

    Window::Window(GtkApplication* app, Backend backend) : app_(app), backend_(std::move(backend)) {
        window_ = gtk_application_window_new(app);
        gtk_window_set_title(GTK_WINDOW(window_), "Maintenance");
        gtk_window_set_default_size(GTK_WINDOW(window_), 520, 600);
        gtk_widget_add_css_class(window_, "fenriz-maintenance");
        g_signal_connect(window_, "close-request", G_CALLBACK(on_close), this);

        GtkEventController* keys = gtk_event_controller_key_new();
        g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), this);
        gtk_widget_add_controller(window_, keys);

        GtkWidget* bar = gtk_header_bar_new();
        back_ = gtk_button_new_from_icon_name("go-previous-symbolic");
        gtk_widget_set_tooltip_text(back_, "Back");
        g_signal_connect_swapped(back_, "clicked", G_CALLBACK(+[](Window* w) { w->go_back(); }), this);
        gtk_header_bar_pack_start(GTK_HEADER_BAR(bar), back_);
        reload_ = gtk_button_new_from_icon_name("view-refresh-symbolic");
        gtk_widget_set_tooltip_text(reload_, "Check again");
        g_signal_connect_swapped(reload_, "clicked", G_CALLBACK(+[](Window* w) { w->refresh(true); }), this);
        gtk_header_bar_pack_end(GTK_HEADER_BAR(bar), reload_);
        gtk_window_set_titlebar(GTK_WINDOW(window_), bar);

        stack_ = gtk_stack_new();
        gtk_stack_add_named(GTK_STACK(stack_), clamped(build_main()), "main");
        gtk_stack_add_named(GTK_STACK(stack_), clamped(build_review()), "review");
        gtk_stack_add_named(GTK_STACK(stack_), clamped(build_run()), "run");
        gtk_stack_add_named(GTK_STACK(stack_), clamped(build_changes()), "changes");
        gtk_stack_add_named(GTK_STACK(stack_), clamped(build_disk()), "disk");
        gtk_window_set_child(GTK_WINDOW(window_), stack_);
        show_main();

        status_ = backend_.load();
        update();

        minute_id_ = g_timeout_add_seconds(60, on_minute, this);
        // The background check writes the same file.
        GFile* file = g_file_new_for_path(Status::path().c_str());
        monitor_ = g_file_monitor_file(file, G_FILE_MONITOR_NONE, nullptr, nullptr);
        g_object_unref(file);
        if (monitor_)
            g_signal_connect_swapped(monitor_,
                                     "changed",
                                     G_CALLBACK(+[](Window* w) {
                                         if (w->busy_)
                                             return;
                                         w->status_ = w->backend_.load();
                                         w->update();
                                     }),
                                     this);
    }

    Window::~Window() {
        g_source_remove(minute_id_);
        if (monitor_) {
            g_signal_handlers_disconnect_by_data(monitor_, this);
            g_object_unref(monitor_);
        }
    }

    void Window::present() {
        closing_ = false;
        gtk_window_present(GTK_WINDOW(window_));
        gtk_window_set_focus_visible(GTK_WINDOW(window_), FALSE); // until a key is used
        refresh(backend_.stale(status_));
    }

    // The window only hides while a worker runs, and the process ends when it is done.
    gboolean Window::on_close(GtkWindow*, gpointer data) {
        auto* self = static_cast<Window*>(data);
        gtk_widget_set_visible(self->window_, FALSE);
        if (self->answer_)
            self->answer(self->safe_answer_);
        if (self->busy_)
            self->closing_ = true;
        else
            g_application_quit(G_APPLICATION(self->app_));
        return TRUE;
    }

    gboolean Window::on_key(GtkEventControllerKey*, guint key, guint, GdkModifierType, gpointer data) {
        auto* self = static_cast<Window*>(data);
        if (key != GDK_KEY_Escape || !gtk_widget_get_visible(self->back_))
            return FALSE;
        self->go_back();
        return TRUE;
    }

    gboolean Window::on_minute(gpointer data) {
        static_cast<Window*>(data)->update_checked();
        return G_SOURCE_CONTINUE;
    }

    // Local facts first, they are quick. One worker at a time.
    void Window::refresh(bool network) {
        if (busy_)
            return;
        busy_ = true;
        checking_ = network;
        update();
        std::thread([this, network, backend = backend_] {
            on_main([this, background = backend.background()] { background_ = background; });
            try {
                on_main([this, cleanup = backend.cleanup()] {
                    cleanup_ = cleanup;
                    update_disk();
                    update_system();
                });
            } catch (const std::exception& e) {
                g_warning("cleanup: %s", e.what());
            }
            if (network)
                on_main([this, status = backend.check()] { status_ = status; });
            on_main([this] { finished(); });
        }).detach();
    }

    void Window::finished() {
        busy_ = checking_ = false;
        if (closing_) {
            g_application_quit(G_APPLICATION(app_));
            return;
        }
        update();
    }

    Window::Section Window::section(const char* icon, const char* title) {
        Section s;
        s.box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(s.box, "maintenance-section");

        GtkWidget* content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_box_append(GTK_BOX(content), gtk_image_new_from_icon_name(icon));
        GtkWidget* name = label(title, "maintenance-title");
        gtk_widget_set_hexpand(name, TRUE);
        gtk_box_append(GTK_BOX(content), name);
        s.status = label("");
        gtk_box_append(GTK_BOX(content), s.status);
        s.arrow = gtk_image_new_from_icon_name("pan-down-symbolic");
        gtk_box_append(GTK_BOX(content), s.arrow);

        s.header = gtk_toggle_button_new();
        gtk_widget_add_css_class(s.header, "maintenance-header");
        gtk_button_set_child(GTK_BUTTON(s.header), content);
        gtk_accessible_update_relation(
            GTK_ACCESSIBLE(s.header), GTK_ACCESSIBLE_RELATION_LABELLED_BY, name, s.status, nullptr, -1);
        gtk_box_append(GTK_BOX(s.box), s.header);

        s.rows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(s.rows, "maintenance-rows");
        g_object_bind_property(s.header, "active", s.rows, "visible", G_BINDING_SYNC_CREATE);
        gtk_box_append(GTK_BOX(s.box), s.rows);
        return s;
    }

    // Call after filling the rows: a section with none cannot be opened.
    void Window::set_section(const Section& s, const std::string& status, const char* css_class) {
        const bool rows = gtk_widget_get_first_child(s.rows);
        if (!rows)
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(s.header), FALSE);
        gtk_widget_set_can_target(s.header, rows);
        gtk_widget_set_focusable(s.header, rows);
        gtk_widget_set_opacity(s.arrow, rows ? 1 : 0);
        gtk_label_set_text(GTK_LABEL(s.status), status.c_str());
        const char* classes[] = {css_class, nullptr};
        gtk_widget_set_css_classes(s.status, classes);
    }

    GtkWidget* Window::build_main() {
        GtkWidget* page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(page, "maintenance-page");

        headline_ = wrapped("", "maintenance-headline");
        gtk_box_append(GTK_BOX(page), headline_);
        GtkWidget* checked = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_add_css_class(checked, "maintenance-checked");
        spinner_ = gtk_spinner_new();
        gtk_box_append(GTK_BOX(checked), spinner_);
        checked_ = label("", "maintenance-dim");
        gtk_box_append(GTK_BOX(checked), checked_);
        gtk_box_append(GTK_BOX(page), checked);

        packages_ = section("package-x-generic-symbolic", "Packages");
        firmware_ = section("fenriz-chip-symbolic", "Firmware");
        disk_ = section("drive-harddisk-symbolic", "Disk");
        system_ = section("fenriz-restart-symbolic", "System");
        GtkWidget* sections = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
        for (const Section* s : {&packages_, &firmware_, &disk_, &system_})
            gtk_box_append(GTK_BOX(sections), s->box);
        GtkWidget* scroll = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), sections);
        gtk_widget_set_vexpand(scroll, TRUE);
        gtk_box_append(GTK_BOX(page), scroll);

        review_button_ = gtk_button_new_with_label("Review and update");
        gtk_widget_add_css_class(review_button_, "maintenance-primary");
        g_signal_connect_swapped(review_button_, "clicked", G_CALLBACK(+[](Window* w) { w->show_review(); }), this);
        gtk_box_append(GTK_BOX(page), review_button_);
        return page;
    }

    void Window::update() {
        const bool first = checking_ && !status_.checked_at();
        gtk_label_set_text(GTK_LABEL(headline_),
                           first ? "Checking for updates…"
                                 : headline(status_, backend_.restart_required(status_)).c_str());
        update_checked();
        update_packages();
        update_firmware();
        update_disk();
        update_system();
        gtk_widget_set_visible(review_button_, status_.updates() + status_.firmware() > 0);
        gtk_widget_set_visible(run_restart_, !updating_ && backend_.restart_required(status_));
        if (review_outdated())
            fill_review(true);
        else if (!checks_.empty())
            update_selection();
    }

    void Window::update_checked() {
        gtk_widget_set_visible(spinner_, checking_);
        gtk_spinner_set_spinning(GTK_SPINNER(spinner_), checking_);
        gtk_widget_set_sensitive(reload_, !busy_);
        const int64_t checked = status_.checked_at();
        gtk_label_set_text(GTK_LABEL(checked_),
                           checking_ && !checked ? "This takes a few seconds"
                           : checking_           ? "Checking again…"
                           : checked ? ("Last checked " + ago(checked, g_get_real_time() / G_USEC_PER_SEC)).c_str()
                                     : "");
    }

    void Window::update_packages() {
        clear(packages_.rows);
        size_t updates = 0;
        bool failed = false, checked = false;
        for (const auto& [id, name] : PACKAGE_SOURCES) {
            const Source& source = status_.sources[id];
            updates += source.items.size();
            failed |= source.state == State::Error;
            checked |= source.state == State::Ok;
            if (source.state == State::Unknown || source.state == State::Unavailable)
                continue;
            const bool error = source.state == State::Error;
            GtkWidget* detail = error ? ellipsized("Unable to check. " + source.error, "maintenance-alert") : nullptr;
            GtkWidget* value = error && source.items.empty() ? nullptr : label(std::to_string(source.items.size()));
            if (value)
                gtk_widget_add_css_class(value, source.items.empty() ? "maintenance-dim" : "maintenance-count");
            gtk_box_append(GTK_BOX(packages_.rows), row(label(name), detail, value));
        }
        if (updates > 0)
            set_section(packages_, std::to_string(updates) + " available", "maintenance-pending");
        else if (failed)
            set_section(packages_, "Unable to check", "maintenance-alert");
        else
            set_section(packages_, checked ? "Up to date" : "", "maintenance-dim");
        if ((updates > 0 || failed) && !std::exchange(opened_, true))
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(packages_.header), TRUE);
    }

    void Window::update_firmware() {
        clear(firmware_.rows);
        const Source& source = status_.sources[FIRMWARE];
        gtk_widget_set_visible(firmware_.box, source.state != State::Unavailable);
        for (const Item& item : source.items)
            gtk_box_append(GTK_BOX(firmware_.rows), item_row(item));
        if (source.state == State::Error)
            gtk_box_append(GTK_BOX(firmware_.rows), wrapped(source.error, "maintenance-alert"));

        if (!source.items.empty())
            set_section(firmware_, std::to_string(source.items.size()) + " available", "maintenance-pending");
        else if (source.state == State::Error)
            set_section(firmware_, "Unable to check", "maintenance-alert");
        else
            set_section(firmware_, source.state == State::Ok ? "Up to date" : "", "maintenance-dim");
    }

    void Window::update_disk() {
        clear(disk_.rows);
        int64_t total = 0;
        for (const auto& [id, name] : CLEANUPS)
            if (can_clean(cleanup_, id)) {
                total += reclaimable(cleanup_, id);
                gtk_box_append(GTK_BOX(disk_.rows),
                               row(label(name), nullptr, label(bytes(reclaimable(cleanup_, id)), "maintenance-count")));
            }
        const bool any = gtk_widget_get_first_child(disk_.rows);
        if (any) {
            GtkWidget* button = small_button("Free up space");
            gtk_widget_set_margin_top(button, 8);
            gtk_widget_set_margin_bottom(button, 6);
            gtk_widget_set_sensitive(button, !busy_);
            g_signal_connect_swapped(button, "clicked", G_CALLBACK(+[](Window* w) { w->show_disk(); }), this);
            gtk_box_append(GTK_BOX(disk_.rows), button);
        }
        gtk_widget_set_visible(disk_.box, any);
        set_section(disk_, bytes(total) + " can be freed", "maintenance-dim");
        if (page() == "disk" && offered_ != cleanup_)
            show_disk(true);
        else if (!disk_checks_.empty())
            update_disk_selection();
    }

    GtkWidget* Window::build_disk() {
        GtkWidget* page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(page, "maintenance-page");
        cleanups_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
        GtkWidget* scroll = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), cleanups_);
        gtk_widget_set_vexpand(scroll, TRUE);
        gtk_box_append(GTK_BOX(page), scroll);

        reclaim_ = gtk_button_new_with_label("");
        gtk_widget_add_css_class(reclaim_, "maintenance-primary");
        g_signal_connect_swapped(reclaim_, "clicked", G_CALLBACK(+[](Window* w) { w->start_cleanup(); }), this);
        gtk_box_append(GTK_BOX(page), reclaim_);
        return page;
    }

    void Window::show_disk(bool keep_ticks) {
        std::map<std::string, bool> ticked;
        for (const auto& [id, check] : disk_checks_)
            if (keep_ticks && (id != ORPHANS || offered_.orphans == cleanup_.orphans)) // those are chosen by name
                ticked[id] = gtk_check_button_get_active(GTK_CHECK_BUTTON(check));
        offered_ = cleanup_;
        if (keep_ticks)
            keep_scroll(cleanups_);
        clear(cleanups_);
        disk_checks_.clear();
        const auto group = [&](const char* id, const char* note, const std::vector<std::string>& names) {
            if (!can_clean(offered_, id))
                return;
            GtkWidget* box = card(cleanups_);
            const char* name = std::ranges::find_if(CLEANUPS, [id](const Label& l) { return l.id == id; })->name;
            GtkWidget* check = check_header(box, name, bytes(reclaimable(offered_, id)));
            // Unused packages can include tools that are in daily use, so those are for the user to pick.
            const auto was = ticked.find(id);
            gtk_check_button_set_active(GTK_CHECK_BUTTON(check),
                                        was != ticked.end() ? was->second : id != std::string(ORPHANS));
            g_signal_connect_swapped(
                check, "toggled", G_CALLBACK(+[](Window* w) { w->update_disk_selection(); }), this);
            disk_checks_[id] = check;
            gtk_box_append(GTK_BOX(box), wrapped(note, "maintenance-note"));
            if (!names.empty())
                gtk_box_append(GTK_BOX(box), wrapped(joined(names, ", "), "maintenance-notes"));
        };
        std::vector<std::string> runtimes;
        for (const Item& item : offered_.runtimes)
            runtimes.push_back(item.name);
        group(
            DOWNLOADS,
            "Package files pacman kept. For each installed package the newest two stay, so a bad update can be undone.",
            {});
        group(BUILD_FILES,
              "Left by yay or paru, which download what they need again. A PKGBUILD you edited there is lost.",
              {});
        group(RUNTIMES, "No installed app needs these.", runtimes);
        group(ORPHANS,
              "Installed for other packages that no longer need them. Leave this off if you use any of them yourself.",
              offered_.orphans);
        update_disk_selection();
        show_page(disk_checks_.empty() ? "main" : "disk");
    }

    void Window::update_disk_selection() {
        int64_t total = 0;
        bool any = false;
        for (const auto& [id, check] : disk_checks_)
            if (gtk_check_button_get_active(GTK_CHECK_BUTTON(check))) {
                total += reclaimable(offered_, id);
                any = true;
            }
        gtk_button_set_label(GTK_BUTTON(reclaim_), any ? ("Free up " + bytes(total)).c_str() : "Free up space");
        gtk_widget_set_sensitive(reclaim_, any && !busy_);
    }

    void Window::start_cleanup() {
        std::vector<Step> steps;
        for (const auto& [id, name] : CLEANUPS) {
            const auto it = disk_checks_.find(id);
            if (it == disk_checks_.end() || !gtk_check_button_get_active(GTK_CHECK_BUTTON(it->second)))
                continue;
            Step step{id, {}};
            if (step.id == RUNTIMES)
                step.items = offered_.runtimes;
            if (step.id == ORPHANS)
                for (const std::string& package : offered_.orphans)
                    step.items.push_back({.id = package, .name = package});
            steps.push_back(std::move(step));
        }
        run(steps, "Freeing up space…");
    }

    void Window::update_system() {
        clear(system_.rows);
        auto add =
            [this](const std::string& title, const std::string& detail, const std::string& tooltip, GtkWidget* button) {
                GtkWidget* text = ellipsized(detail, "maintenance-dim");
                gtk_widget_set_tooltip_text(text, tooltip.c_str());
                if (button)
                    gtk_widget_set_sensitive(button, !busy_);
                gtk_box_append(GTK_BOX(system_.rows), row(label(title), text, button));
            };
        auto button = [this](const char* text, void (*clicked)(Window*)) {
            GtkWidget* b = small_button(text);
            g_signal_connect_swapped(b, "clicked", G_CALLBACK(clicked), this);
            return b;
        };

        const bool restart = backend_.restart_required(status_);
        if (restart)
            gtk_box_append(GTK_BOX(system_.rows),
                           row(wrapped("An update takes effect after you restart.", "maintenance-dim"),
                               nullptr,
                               restart_button()));
        if (const auto& files = cleanup_.config_files; !files.empty())
            add(count(files.size(), "config file to merge", "config files to merge"),
                joined(files, ", "),
                joined(files, "\n"),
                backend_.merge_command.empty() ? nullptr : button("Merge", [](Window* w) { w->merge_config_files(); }));
        if (background_ != Background::NotInstalled) {
            const bool on = background_ == Background::On;
            add(on ? "Background checks are on" : "Background checks are off",
                "Every four hours, with a notification",
                "",
                button(on ? "Turn off" : "Turn on", [](Window* w) { w->toggle_background(); }));
        }
        set_section(system_,
                    restart ? "Restart required" : "No restart needed",
                    restart ? "maintenance-pending" : "maintenance-dim");
    }

    void Window::show_page(const char* name) {
        gtk_window_set_focus_visible(GTK_WINDOW(window_), FALSE); // until a key is used
        const std::string page = name;
        gtk_stack_set_visible_child_name(GTK_STACK(stack_), name);
        gtk_widget_set_visible(back_, page == "review" || page == "changes" || page == "disk");
        gtk_widget_set_visible(reload_, page == "main");
    }

    std::string Window::page() const { return gtk_stack_get_visible_child_name(GTK_STACK(stack_)); }

    void Window::show_main() { show_page("main"); }

    void Window::go_back() { show_page(page() == "changes" ? "review" : "main"); }

    bool Window::review_outdated() const {
        if (page() != "review" && page() != "changes")
            return false;
        const auto items = [](const Status& s, const char* id) {
            const auto it = s.sources.find(id);
            return it == s.sources.end() ? std::vector<Item>{} : it->second.items;
        };
        return reviewed_.news != status_.news || std::ranges::any_of(SOURCES, [&](const Label& l) {
                   return items(reviewed_, l.id) != items(status_, l.id);
               });
    }

    bool Window::unattended() const { return closing_ || !gtk_window_is_active(GTK_WINDOW(window_)); }

    void Window::show_review() {
        fill_review(false);
        show_page("review");
        gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(review_scroll_)), 0);
    }

    GtkWidget* Window::build_review() {
        GtkWidget* page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(page, "maintenance-page");

        review_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
        review_scroll_ = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(review_scroll_), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(review_scroll_), review_);
        gtk_widget_set_vexpand(review_scroll_, TRUE);
        gtk_box_append(GTK_BOX(page), review_scroll_);

        selection_ = label("", "maintenance-selection");
        gtk_box_append(GTK_BOX(page), selection_);
        apply_ = gtk_button_new_with_label("Update");
        gtk_widget_add_css_class(apply_, "maintenance-primary");
        g_signal_connect_swapped(apply_, "clicked", G_CALLBACK(+[](Window* w) { w->start_update(); }), this);
        gtk_box_append(GTK_BOX(page), apply_);
        return page;
    }

    void Window::fill_review(bool keep_ticks) {
        std::map<std::string, bool> ticked;
        if (!keep_ticks) // another try for what could not be fetched
            std::erase_if(changes_, [](const auto& c) { return c.second.commit.empty(); });
        for (const auto& [id, check] : checks_)
            if (keep_ticks && gtk_widget_get_sensitive(check)) // else there was nothing to tick
                ticked[id] = gtk_check_button_get_active(GTK_CHECK_BUTTON(check));
        const std::vector<Item> seen = std::exchange(aur_seen_, {});
        reviewed_ = status_;
        aur_seen_ = installable(AUR);
        if (keep_ticks)
            keep_scroll(review_);
        clear(review_);
        checks_.clear();

        if (!reviewed_.news.empty()) {
            GtkWidget* box = card(review_);
            gtk_box_append(GTK_BOX(box), label("Read before updating", "maintenance-title"));
            for (const News& n : reviewed_.news) {
                GtkWidget* link = gtk_link_button_new_with_label(n.link.c_str(), n.title.c_str());
                gtk_widget_add_css_class(link, "maintenance-link");
                GtkWidget* text = gtk_button_get_child(GTK_BUTTON(link));
                gtk_label_set_wrap(GTK_LABEL(text), TRUE);
                gtk_label_set_xalign(GTK_LABEL(text), 0);
                gtk_box_append(GTK_BOX(box), link);
            }
        }

        auto group = [&](const char* id, const char* name, const char* note, bool selected) {
            std::vector<Item> items = reviewed_.sources[id].items;
            if (items.empty())
                return;
            // Removals first: they are what a reader must not miss.
            std::ranges::stable_partition(items, [](const Item& i) { return i.new_version.empty(); });
            GtkWidget* box = card(review_);
            GtkWidget* check = check_header(box, name, std::to_string(items.size()));
            const bool can = !installable(id).empty();
            // A tick does not carry over to build scripts that came up since and are worth reading.
            if (const auto was = ticked.find(id); was != ticked.end())
                selected = was->second && (std::string(id) != AUR || selected || seen == aur_seen_);
            gtk_check_button_set_active(GTK_CHECK_BUTTON(check), selected && can);
            gtk_widget_set_sensitive(check, can);
            g_signal_connect_swapped(check, "toggled", G_CALLBACK(+[](Window* w) { w->update_selection(); }), this);
            checks_[id] = check;
            if (note)
                gtk_box_append(GTK_BOX(box), wrapped(note, "maintenance-note"));
            for (const Item& item : items) {
                gtk_box_append(GTK_BOX(box), item_row(item));
                if (std::string(id) == AUR)
                    gtk_box_append(GTK_BOX(box), changes_row(item));
                if (!item.notes.empty())
                    gtk_box_append(GTK_BOX(box), wrapped(item.notes, "maintenance-notes"));
                if (item.restart)
                    gtk_box_append(GTK_BOX(box), wrapped("Needs a restart to finish.", "maintenance-notes"));
            }
        };
        // Nothing is ticked for the user that is worth reading first.
        const std::vector<Item>& aur = reviewed_.sources[AUR].items;
        const bool routine = std::ranges::all_of(aur, [this](const Item& item) {
            const Changes* c = changes_of(item);
            return c && c->routine;
        });
        group(ARCH, "Arch repositories", nullptr, true);
        group(AUR,
              "AUR",
              "Maintained by the community, not by Arch. Updating runs their build scripts on this computer.",
              routine);
        group(FLATPAK, "Flatpak", nullptr, true);
        group(FIRMWARE,
              "Firmware",
              "Keep the computer plugged in, and do not turn it off while firmware is updating.",
              false);
        update_selection();
        load_changes();
        if (checks_.empty() && page() == "review")
            show_main();
    }

    GtkWidget* Window::changes_row(const Item& item) {
        const Changes* c = changes_of(item);
        GtkWidget* button = nullptr;
        if (c && !c->commit.empty()) {
            button = small_button("View changes");
            g_object_set_data_full(
                G_OBJECT(button), "item", new Item(item), [](gpointer p) { delete static_cast<Item*>(p); });
            g_signal_connect(button,
                             "clicked",
                             G_CALLBACK(+[](GtkButton* b, Window* w) {
                                 w->show_changes(*static_cast<Item*>(g_object_get_data(G_OBJECT(b), "item")));
                             }),
                             this);
        }
        const char* style = c && !c->routine ? "maintenance-alert" : "maintenance-dim";
        return row(wrapped(c ? c->summary : "Getting the changes…", style), nullptr, button);
    }

    const Changes* Window::changes_of(const Item& item) const {
        const auto it = changes_.find(changes_key(item));
        return it == changes_.end() ? nullptr : &it->second;
    }

    void Window::load_changes() {
        std::vector<Item> wanted;
        std::ranges::copy_if(reviewed_.sources[AUR].items, std::back_inserter(wanted), [this](const Item& item) {
            return !changes_of(item);
        });
        // A run may be using the same files.
        if (wanted.empty() || loading_changes_ || updating_)
            return;
        loading_changes_ = true;
        std::thread([this, wanted, get = backend_.aur_changes] {
            on_main([this, wanted, changes = get(wanted)] {
                loading_changes_ = false;
                for (const Item& item : wanted)
                    if (const auto it = changes.find(item.base); it != changes.end())
                        changes_[changes_key(item)] = it->second;
                if (page() == "review" || page() == "changes")
                    fill_review(true);
            });
        }).detach();
    }

    std::vector<Item> Window::installable(const std::string& id) {
        std::vector<Item> items = reviewed_.sources[id].items;
        if (id != AUR)
            return items;
        for (Item& item : items)
            if (const Changes* c = changes_of(item))
                item.commit = c->commit;
        std::erase_if(items, [](const Item& item) { return item.commit.empty(); });
        return items;
    }

    GtkWidget* Window::build_changes() {
        GtkWidget* page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(page, "maintenance-page");
        changes_title_ = wrapped("", "maintenance-headline");
        gtk_box_append(GTK_BOX(page), changes_title_);
        changes_summary_ = wrapped("", "maintenance-dim");
        gtk_box_append(GTK_BOX(page), changes_summary_);

        changes_text_ = monospace_view();
        gtk_widget_add_css_class(changes_text_, "maintenance-diff");
        GtkTextBuffer* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(changes_text_));
        gtk_text_buffer_create_tag(buffer, "added", "paragraph-background", "rgba(80, 200, 120, 0.22)", nullptr);
        gtk_text_buffer_create_tag(buffer, "removed", "paragraph-background", "rgba(230, 80, 100, 0.22)", nullptr);
        gtk_text_buffer_create_tag(buffer, "file", "weight", PANGO_WEIGHT_BOLD, nullptr);

        GtkWidget* scroll = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), changes_text_);
        gtk_widget_set_vexpand(scroll, TRUE);
        gtk_widget_set_margin_top(scroll, 16);
        gtk_box_append(GTK_BOX(page), scroll);
        return page;
    }

    void Window::show_changes(const Item& item) {
        const Changes* c = changes_of(item);
        if (!c)
            return;
        gtk_label_set_text(GTK_LABEL(changes_title_), item.base.c_str());
        gtk_label_set_text(GTK_LABEL(changes_summary_), c->summary.c_str());
        GtkTextBuffer* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(changes_text_));
        gtk_text_buffer_set_text(buffer, "", 0);
        std::istringstream lines(c->diff);
        bool header = false;
        for (std::string line; std::getline(lines, line);) {
            const char* tag = nullptr;
            if (line.starts_with("diff --git ")) { // of its header, only the name says something
                header = true;
                tag = "file";
                line = line.substr(line.rfind(" b/") + 3);
            } else if (line.starts_with("@@")) {
                header = false;
                line = "⋯";
            } else if (header && !line.starts_with("Binary") && !line.starts_with("new") &&
                       !line.starts_with("deleted") && !line.starts_with("old") && !line.starts_with("rename"))
                continue;
            else if (!header && line.starts_with("+"))
                tag = "added";
            else if (!header && line.starts_with("-"))
                tag = "removed";
            g_autofree char* text = g_utf8_make_valid((line + "\n").c_str(), -1);
            GtkTextIter end;
            gtk_text_buffer_get_end_iter(buffer, &end);
            gtk_text_buffer_insert_with_tags_by_name(buffer, &end, text, -1, tag, nullptr);
        }
        show_page("changes");
    }

    void Window::update_selection() {
        size_t selected = 0, total = 0;
        for (const auto& [id, check] : checks_) {
            const size_t n = installable(id).size();
            total += n;
            if (gtk_check_button_get_active(GTK_CHECK_BUTTON(check)))
                selected += n;
        }
        gtk_label_set_text(
            GTK_LABEL(selection_),
            (std::to_string(selected) + " of " + count(total, "update", "updates") + " selected").c_str());
        gtk_widget_set_sensitive(apply_, selected > 0 && !busy_);
    }

    void Window::toggle_background() {
        if (busy_)
            return;
        busy_ = true;
        update();
        std::thread([this, on = background_ != Background::On, backend = backend_] {
            backend.set_background(on);
            on_main([this, background = backend.background()] {
                background_ = background;
                finished();
            });
        }).detach();
    }

    void Window::merge_config_files() {
        GError* err = nullptr;
        GSubprocess* terminal =
            g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, &err, "sh", "-c", backend_.merge_command.c_str(), nullptr);
        if (!terminal) {
            g_warning("merge: %s", err->message);
            g_error_free(err);
            return;
        }
        g_subprocess_wait_async(
            terminal,
            nullptr,
            [](GObject* child, GAsyncResult*, gpointer w) {
                static_cast<Window*>(w)->refresh(false); // counts what is left
                g_object_unref(child);
            },
            this);
    }

    GtkWidget* Window::build_run() {
        GtkWidget* page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(page, "maintenance-page");

        run_headline_ = wrapped("", "maintenance-headline");
        gtk_box_append(GTK_BOX(page), run_headline_);
        run_bar_ = gtk_progress_bar_new();
        gtk_box_append(GTK_BOX(page), run_bar_);
        run_text_ = ellipsized("", "maintenance-dim");
        gtk_box_append(GTK_BOX(page), run_text_);

        run_notice_ = wrapped("", "maintenance-notice");
        gtk_box_append(GTK_BOX(page), run_notice_);
        run_question_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
        gtk_widget_add_css_class(run_question_, "maintenance-notice");
        gtk_box_append(GTK_BOX(page), run_question_);

        GtkWidget* scrolled = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
        run_results_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
        gtk_box_append(GTK_BOX(scrolled), run_results_);

        GtkWidget* details = gtk_expander_new("Details");
        gtk_widget_add_css_class(details, "maintenance-details");
        run_log_ = monospace_view();
        gtk_expander_set_child(GTK_EXPANDER(details), run_log_);
        gtk_box_append(GTK_BOX(scrolled), details);

        GtkWidget* scroll = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), scrolled);
        gtk_widget_set_vexpand(scroll, TRUE);
        gtk_widget_set_margin_top(scroll, 16);
        gtk_box_append(GTK_BOX(page), scroll);

        run_hint_ =
            wrapped("You can close this window. The work carries on, and a notification tells you when it is done.",
                    "maintenance-selection");
        gtk_box_append(GTK_BOX(page), run_hint_);
        run_cancel_ = gtk_button_new_with_label("Cancel");
        gtk_widget_add_css_class(run_cancel_, "maintenance-button");
        g_signal_connect_swapped(run_cancel_,
                                 "clicked",
                                 G_CALLBACK(+[](Window* w) {
                                     gtk_widget_set_sensitive(w->run_cancel_, FALSE);
                                     gtk_button_set_label(GTK_BUTTON(w->run_cancel_), "Cancelling…");
                                     if (w->answer_)
                                         w->answer(w->safe_answer_);
                                     if (w->token_)
                                         g_cancellable_cancel(w->token_);
                                 }),
                                 this);
        gtk_box_append(GTK_BOX(page), run_cancel_);
        run_restart_ = restart_button();
        gtk_box_append(GTK_BOX(page), run_restart_);
        run_done_ = gtk_button_new_with_label("Done");
        gtk_widget_add_css_class(run_done_, "maintenance-primary");
        g_signal_connect_swapped(run_done_, "clicked", G_CALLBACK(+[](Window* w) { w->show_main(); }), this);
        gtk_box_append(GTK_BOX(page), run_done_);
        return page;
    }

    void Window::start_update() {
        std::vector<Step> steps;
        for (const auto& [id, name] : SOURCES)
            if (const auto it = checks_.find(id);
                it != checks_.end() && gtk_check_button_get_active(GTK_CHECK_BUTTON(it->second)))
                steps.push_back({id, installable(id)});
        run(steps, "Updating…");
    }

    void Window::run(const std::vector<Step>& steps, const char* title) {
        if (busy_ || steps.empty())
            return;

        busy_ = updating_ = true;
        follow_ups_.clear();
        clear(run_results_);
        clear(run_question_);
        gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(run_log_)), "", 0);
        gtk_label_set_text(GTK_LABEL(run_headline_), title);
        gtk_label_set_text(GTK_LABEL(run_text_), "");
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(run_bar_), 0);
        for (GtkWidget* w : {run_bar_, run_text_, run_hint_})
            gtk_widget_set_visible(w, TRUE);
        for (GtkWidget* w : {run_notice_, run_question_, run_done_, run_restart_, run_cancel_})
            gtk_widget_set_visible(w, FALSE);
        update_checked();
        show_page("run");

        std::thread([this, steps, backend = backend_] {
            RunObserver observer(*this);
            const std::vector<Result> results = backend.update(steps, observer);
            on_main([this, results] { finish_update(results); });
            // What is left, and whether to restart. Quitting waits for this, so the next start shows the truth.
            try {
                on_main([this, cleanup = backend.cleanup()] { cleanup_ = cleanup; });
            } catch (const std::exception& e) {
                g_warning("cleanup: %s", e.what());
            }
            if (std::ranges::any_of(steps, [](const Step& s) { return !is_cleanup(s.id); }))
                on_main([this, status = backend.check()] { status_ = status; });
            on_main([this] { finished(); });
        }).detach();
    }

    void Window::finish_update(const std::vector<Result>& results) {
        updating_ = false;
        const auto outcome = [&results](Result::Outcome o) {
            return std::ranges::count_if(results, [o](const Result& r) { return r.outcome == o; });
        };
        const bool done = outcome(Result::Done) > 0 || std::ranges::any_of(results, &Result::partly);
        const bool cleanup = std::ranges::any_of(results, [](const Result& r) { return is_cleanup(r.id); });
        int64_t freed = 0;
        for (const Result& r : results)
            if (cleanup && r.outcome == Result::Done)
                freed += reclaimable(offered_, r.id); // as it was before the run
        std::string title = "Updates installed";
        if (cleanup)
            title = freed || done             ? "Freed up " + bytes(freed)
                    : outcome(Result::Failed) ? "Cleaning up failed"
                                              : "Nothing was removed";
        else if (outcome(Result::Failed))
            title = done ? "Some updates failed" : "Updating failed";
        else if (outcome(Result::Cancelled))
            title = done ? "Some updates were skipped" : "Update cancelled";
        gtk_label_set_text(GTK_LABEL(run_headline_), title.c_str());
        for (GtkWidget* w : {run_bar_, run_text_, run_hint_, run_notice_, run_cancel_})
            gtk_widget_set_visible(w, FALSE);
        gtk_widget_set_visible(run_done_, TRUE);

        for (const Result& r : results) {
            const char* name = "";
            for (const std::span<const Label> labels :
                 {std::span<const Label>(SOURCES), std::span<const Label>(CLEANUPS)})
                for (const Label& l : labels)
                    if (r.id == l.id)
                        name = l.name;
            GtkWidget* card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_add_css_class(card, "maintenance-section");
            gtk_widget_add_css_class(card, "maintenance-group");
            GtkWidget* value =
                r.outcome == Result::Done
                    ? label(cleanup ? bytes(reclaimable(offered_, r.id)) : "Installed", "maintenance-dim")
                : r.outcome == Result::Failed ? label(r.partly ? "Some failed" : "Failed", "maintenance-alert")
                                              : label("Skipped", "maintenance-dim");
            GtkWidget* error = r.error.empty() ? nullptr : wrapped(r.error, "maintenance-dim");
            if (error)
                gtk_label_set_selectable(GTK_LABEL(error), TRUE);
            gtk_box_append(GTK_BOX(card), row(label(name, "maintenance-name"), error, value));
            gtk_box_append(GTK_BOX(run_results_), card);
        }
        for (const std::string& text : follow_ups_)
            gtk_box_append(GTK_BOX(run_results_), wrapped(text, "maintenance-notice"));

        if (unattended())
            notify(title.c_str(), joined(follow_ups_, "\n").c_str());
    }

    void Window::ask(const Question& question, std::function<void(int)> answer) {
        answer_ = std::move(answer);
        safe_answer_ = question.safe;
        clear(run_question_);
        gtk_widget_set_visible(run_question_, TRUE);
        gtk_box_append(GTK_BOX(run_question_), wrapped(question.text, "maintenance-question"));
        GtkWidget* buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_set_halign(buttons, GTK_ALIGN_END);
        for (size_t i = 0; i < question.choices.size(); i++) {
            GtkWidget* button = gtk_button_new_with_label(question.choices[i].c_str());
            gtk_widget_add_css_class(button, "maintenance-button");
            g_object_set_data(G_OBJECT(button), "choice", GINT_TO_POINTER(static_cast<int>(i)));
            g_signal_connect(button,
                             "clicked",
                             G_CALLBACK(+[](GtkButton* b, Window* w) {
                                 w->answer(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "choice")));
                             }),
                             this);
            gtk_box_append(GTK_BOX(buttons), button);
        }
        gtk_box_append(GTK_BOX(run_question_), buttons);
        if (unattended())
            notify("Maintenance has a question", question.text.c_str());
        // It waits for an answer, so a closed window has to come back.
        closing_ = false;
        gtk_window_present(GTK_WINDOW(window_));
    }

    void Window::answer(int choice) {
        gtk_widget_set_visible(run_question_, FALSE);
        if (auto reply = std::exchange(answer_, nullptr))
            reply(choice);
    }

    void Window::stoppable(GCancellable* token) {
        g_clear_object(&token_);
        token_ = token;
        gtk_widget_set_visible(run_cancel_, token != nullptr);
        gtk_widget_set_sensitive(run_cancel_, TRUE);
        gtk_button_set_label(GTK_BUTTON(run_cancel_), "Cancel");
    }

    void Window::append_log(const std::string& line) {
        GtkTextBuffer* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(run_log_));
        GtkTextIter end;
        gtk_text_buffer_get_end_iter(buffer, &end);
        gtk_text_buffer_insert(buffer, &end, (line + "\n").c_str(), -1);
    }

} // namespace fenriz::maintenance
