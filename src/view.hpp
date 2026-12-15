#pragma once

#include "background_blur.hpp"

#include <chrono>
#include <wayland-server-core.h>

struct wlr_xdg_toplevel;
struct wlr_xwayland_surface;
struct wlr_surface;
struct wlr_foreign_toplevel_handle_v1;
struct wlr_ext_foreign_toplevel_handle_v1;
struct wlr_scene_tree;
struct wlr_scene_rect;
struct wlr_scene_shadow;
struct wlr_scene_blur;
struct wlr_scene_buffer;
struct wlr_buffer;
struct wlr_scene;
struct wlr_ext_image_capture_source_v1;

namespace fenriz {

    class Server;
    namespace output {
        struct Output;
    }

    // A managed window: wraps an xdg_toplevel and its tiled geometry.
    class View {
    public:
        // Which shell this window came from. Xdg is a Wayland-native toplevel; Xwl is an XWayland (X11) surface.
        enum class Kind { Xdg, Xwl };

        View(Server& server, wlr_xdg_toplevel* toplevel);
        View(Server& server, wlr_xwayland_surface* xwl);

        struct Box {
            int x = 0, y = 0, width = 0, height = 0;
        };

        Server* server = nullptr;
        Kind kind = Kind::Xdg;
        wlr_xdg_toplevel* toplevel = nullptr; // set when kind == Xdg
        wlr_xwayland_surface* xwl = nullptr;  // set when kind == Xwl
        Box box;
        Box frame;
        Box saved_box; // geometry to restore on un-fullscreen
        Box float_box; // last floating geometry, restored on re-float; width 0 = never floated
        int workspace = 0;
        bool mapped = false;
        bool focused = false;
        bool fullscreen = false;
        bool floating = false;    // escaped the BSP tree; free move/resize, drawn above tiles
        bool pinned = false;      // floating window shown on every workspace of its output
        bool want_center = false; // window-rule center: applied once the float has real size
        bool want_pos = false;    // window-rule position (rule_x/y), same timing; beats center
        int rule_x = 0, rule_y = 0;
        int rule_w = 0, rule_h = 0; // window-rule size; 0 = client picks
        bool float_self_sized = true;
        uint32_t pick_serial = 0; // xdg configure that told a float to pick its own size; 0 = none
        bool urgent = false;      // asked to be activated while unfocused; cleared on focus

        int req_w = 0, req_h = 0;
        bool acked = false;

        // Frame and content change together: while the client has yet to draw a newly requested
        // size, the window stays at `drawn`. Bounded by SIZE_WAIT_MS.
        Box drawn;                // tile rect on screen, slide offset included; width 0 = not shown
        Box sent;                 // box the last requested size was computed from
        uint32_t size_serial = 0; // xdg configure that carried it
        bool waiting = false;     // holding at `drawn`
        std::chrono::steady_clock::time_point wait_since;

        bool configure_pending = false; // box has a size the client has not been sent yet
        bool adopt_pending = false;     // adopt the client's size once it answers (float resize ended)

        // Render offset from box, in logical coords
        double anim_ox = 0, anim_oy = 0;
        double anim_sx = 0, anim_sy = 0;
        double anim_t = 1.0;
        bool dragging = false;

        // Flip pair: two windows sharing one tile.
        View* flip_peer = nullptr;
        bool flip_back = false;
        double flip_t = 1.0;
        int flip_w = 0, flip_h = 0;

        // wlr-foreign-toplevel handle (taskbar/window-list protocol); live while mapped.
        wlr_foreign_toplevel_handle_v1* foreign_handle = nullptr;
        // The output this view has most recently been announced on (surface enter +
        // foreign-toplevel output_enter). Tracked so view_update_output can send the
        // matching leave when the window migrates.
        output::Output* announced_output = nullptr;
        // ext-foreign-toplevel-list handle: the standardized successor, list-only (it can't
        // activate or close), so it runs alongside foreign_handle rather than replacing it.
        wlr_ext_foreign_toplevel_handle_v1* ext_foreign_handle = nullptr;

        // Scene nodes, created on map. scene_tree is the container
        // positioned at the tile origin; surface_tree holds the xdg surface
        wlr_scene_tree* scene_tree = nullptr;
        wlr_scene_tree* surface_tree = nullptr;
        wlr_scene_tree* popup_tree = nullptr;
        wlr_scene_rect* border = nullptr;
        wlr_scene_shadow* shadow = nullptr; // soft glow, bottom-most; enabled only when focused

        // ext-background-effect-v1: blur nodes under this window's surface, one per region rect.
        wlr_scene_blur* blur[background_blur::RECTS_MAX] = {};

        // Gradient border, drawn instead of `border` when border_gradient is set and the view is focused.
        wlr_scene_buffer* grad_edge[4] = {};
        wlr_scene_rect* grad_corner[4] = {};
        uint32_t grad_gen = 0; // texture generation currently uploaded to grad_edge; 0 = none

        // Per-window screen capture (ext-image-copy-capture): a private scene mirroring just
        // this window's surface, so a portal can capture it isolated from workspace visibility.
        // Built lazily on first capture request; torn down on unmap. See on_new_ext_capture_request.
        wlr_scene* capture_scene = nullptr;
        wlr_ext_image_capture_source_v1* capture_source = nullptr; // freed via capture_scene teardown

        wl_listener map;
        wl_listener unmap;
        wl_listener commit;
        wl_listener destroy;
        wl_listener set_title;
        wl_listener set_app_id; // xwl: reused for the set_class signal
        wl_listener request_fullscreen;

        // XWayland-only. An X surface gets its wlr_surface late, so map/unmap/commit are wired
        // on the surface at `associate` and torn down at `dissociate` (see xwayland.cpp).
        wl_listener associate;
        wl_listener dissociate;
        wl_listener request_configure; // X client asks to move/resize itself
        wl_listener request_activate;  // X client asks for focus
    };

    // Shell-agnostic accessors. Each branches on View::kind so the tiling/focus/render code
    // never touches wlr_xdg_toplevel / wlr_xwayland_surface directly.
    wlr_surface* view_surface(View* view);
    const char* view_app_id(View* view); // xdg app_id, or X11 WM_CLASS
    const char* view_title(View* view);
    // xdg-toplevel-tag-v1: the client's stable name for this window, "" if it set none (XWayland).
    const char* view_tag(View* view);
    // xdg-toplevel-icon-v1: the XDG icon-theme name the client asked for, same rules.
    const char* view_icon(View* view);
    // Client's minimum content size (geometry units, CSD excluded); 0 = no minimum.
    void view_min_size(const View* view, int& w, int& h);
    // Client's maximum content size, 0 = no maximum
    void view_max_size(const View* view, int& w, int& h);
    void view_set_activated(View* view, bool activated);
    void view_set_fullscreen(View* view, bool on);
    void view_close(View* view); // ask the client to close (kill-active keybind)
    // Tell the client its on-screen geometry: xdg gets a size, X gets an absolute-coords
    // configure (position + size). Computed from view->box minus the border. A tiled
    // xdg view already asked for that size is skipped. During an interactive resize a view still
    // waiting on its last size is only flagged configure_pending.
    void view_configure(View* view);

    // Whether the client has drawn the last size it was asked for.
    bool view_settled(const View* view);

    // Give up on a client that has not answered its size within SIZE_WAIT_MS.
    void view_check_wait(View* view);

    // Route seat keyboard input to a surface (notify_enter with the current keyboard
    // state). Used by focus_view and by layer surfaces that grab the keyboard.
    void focus_surface(Server& server, wlr_surface* surface);

    // Give a view keyboard focus: activate it, deactivate the previous focus, and route
    // keyboard input to its surface. No-op if view is null or already focused.
    // `raise` also brings a float to the front.
    void focus_view(Server& server, View* view, bool raise = true);

    // The View `view` is transient for (xdg set_parent / X11 WM_TRANSIENT_FOR), or null.
    View* view_parent(Server& server, View* view);

    // Bring a float to the front of the other floats, its transient children along with it.
    // No-op for a tiled view.
    void raise_view(Server& server, View* view);

    // Drop keyboard focus entirely (e.g. switching to an empty workspace).
    void clear_focus(Server& server);

    // Flag the window owning `surface` as wanting attention. Focusing the window clears it again.
    bool mark_urgent(Server& server, wlr_surface* surface, bool hidden_only);

    // Make a view cover the whole output (no border/gap, above the bar) or restore it
    // to tiling. Driven by client set_fullscreen requests and the fullscreen keybind.
    void set_fullscreen(Server& server, View* view, bool on);

    // Toggle fullscreen on the currently focused view.
    void toggle_fullscreen(Server& server);

    // Pull a view out of the tiling tree (or return it to it), so it can be freely moved and resized.
    void set_floating(Server& server, View* view, bool on);

    // Toggle floating on the currently focused view.
    void toggle_floating(Server& server);

    // Toggle "pin" on the focused view (floating-only): a pinned float follows the active
    // workspace on its output, so it stays visible across workspace switches.
    void toggle_pin(Server& server);

    // Apply matching `windowrule` config to a just-mapped view (before it's tiled/focused):
    // sets view->floating / want_center / want_pos / rule size from every rule whose regexes
    // matches. Returns true if a rule asked for no_focus (caller skips focusing it).
    bool apply_window_rules(Server& server, View* view);

    // Configure a rule-floated view to its window-rule `size` and place it.
    // No-op without a size rule. Workspace must be set.
    void apply_rule_size(Server& server, View* view);

    // Center a floating view on its output's usable area (from its current box size).
    void center_view(Server& server, View* view);

    // Focus the nearest visible view whose center lies in direction (dx,dy), each in
    // {-1,0,1}: left (-1,0), right (1,0), up (0,-1), down (0,1). No-op if none.
    void focus_direction(Server& server, int dx, int dy);

    // The on-screen view a geometric move from `cur` in direction (dx,dy) lands on, or null.
    // Prefers reversing the last directional jump (Server::nav_return).
    View* direction_target(Server& server, View* cur, int dx, int dy);

    // (re)start the slide-into-place ease. No movement leaves a running slide alone.
    inline void anim_slide(View* v, int dx, int dy) {
        if (!dx && !dy && (v->anim_t < 1.0 || (v->anim_ox == 0 && v->anim_oy == 0)))
            return;
        v->anim_ox += dx;
        v->anim_oy += dy;
        v->anim_sx = v->anim_ox;
        v->anim_sy = v->anim_oy;
        v->anim_t = 0.0;
    }

    // A view is shown only when mapped and its workspace is the one currently shown on the
    // output that workspace lives on. A workspace on no output (all screens gone) shows
    // nothing — its windows and tree are still there, just not rendered.
    bool view_visible(const Server& server, const View* view);

    // The part of view->box on its own output. Equal to box except on a scrolling workspace,
    // where a column can run off its monitor and over the next; width 0 = scrolled off.
    // Hit tests and geometric navigation use this, not box.
    View::Box view_shown(const Server& server, const View* view);

    // view_visible, and not scrolled entirely off its output.
    bool view_on_screen(const Server& server, const View* view);

    // The output the view's workspace currently lives on, or null if homeless.
    output::Output* view_output(const Server& server, const View* view);

    // Re-announce a view's output and scale to the client (wl_surface.enter + fractional
    // scale + foreign-toplevel). Call after a view's workspace migrates to another output, so
    // it re-renders at the new screen's scale instead of staying blurry.
    void view_update_output(Server& server, View* view);

    // Focus the topmost visible view anywhere, or clear focus if there is none.
    void focus_topmost_visible(Server& server);

    // Position/size a view's scene nodes from its box + animation offset, set the border
    // color from focus state, and toggle visibility for the active workspace. Called from
    // everywhere that mutates box/anim (tiling::arrange, cursor grabs, the animation tick,
    // focus/workspace changes). No-op before the view's nodes exist (pre-map).
    void place_view_nodes(View* view);

    // For a floating (non-fullscreen, non-grabbed) view, adopt the client's committed
    // window geometry into `box` and re-place the scene nodes so border/shadow/clip tighten
    // onto the real content. No-op for tiled/fullscreen/grabbed views. Only for views the
    // client sizes itself (see View::float_self_sized) and once more when a float resize grab
    // ends (the client may have refused our size on a step/cell boundary).
    void view_adopt_float_size(View* view);

    void view_flip_capture(View* view);
    void view_flip_release(View* view);

    // (Re)apply SceneFX content effects (opacity + corner radius) to a view's surface buffers.
    // Call from the output frame handler before rendering — see the definition for why it can't
    // live in the commit path.
    void apply_view_effects(View* view);

    // Show workspace `n` (0-indexed). If it lives on another output, focus follows it there
    // (sway semantics); if it's homeless, it's pulled onto the focused output.
    void set_workspace(Server& server, int n);
    // Send the focused window to workspace `n`, leaving focus where it is.
    void move_focused_to_workspace(Server& server, int n);

} // namespace fenriz
