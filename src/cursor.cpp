#include "cursor.hpp"

#include <algorithm>
#include <cstdlib>
#include <linux/input-event-codes.h>
#include <set>
#include <string>

#include "keyboard.hpp"
#include "layer.hpp"
#include "server.hpp"
#include "tiling.hpp"
#include "toplevel_drag.hpp"
#include "view.hpp"
#include "wlr.hpp"

namespace fenriz::cursor {

    namespace {

        // Interactive drag mode. Move/resize of a floating window is free; a tiled window is
        // swapped with the tile it's dropped on, or has its split ratio dragged.
        enum class Grab { None, MoveFloat, ResizeFloat, Swap, ResizeTile };

        // Singleton cursor state, allocated once in init() and kept for the session.
        struct Cursor {
            Server* server;
            wlr_cursor* cursor;
            wlr_xcursor_manager* mgr;
            wl_listener motion;
            wl_listener motion_absolute;
            wl_listener button;
            wl_listener axis;
            wl_listener frame;
            wl_listener request_set_cursor;
            wl_listener request_set_shape;

            // Touchpad swipe/pinch/hold, forwarded verbatim to the focused client.
            wlr_pointer_gestures_v1* gestures;
            wl_listener swipe_begin, swipe_update, swipe_end;
            wl_listener pinch_begin, pinch_update, pinch_end;
            wl_listener hold_begin, hold_end;
            bool swipe_scroll = false;
            double column_acc = 0;

            wlr_virtual_pointer_manager_v1* virtual_pointers;
            wl_listener new_virtual_pointer;

            // pointer-constraints: a client (a game) pins or fences the pointer to its surface.
            wlr_pointer_constraints_v1* constraints;
            wlr_relative_pointer_manager_v1* relative_pointers;
            wl_listener new_constraint;
            wlr_pointer_constraint_v1* active = nullptr;
            wl_listener constraint_destroy; // linked only while `active` is set

            std::string theme;
            int size = 0;

            std::set<uint32_t> buttons; // held down now, whoever they went to
            // where the press went
            wlr_surface* held = nullptr;
            double focus_x = 0, focus_y = 0; // layout position of the pointer focus's origin

            Grab grab = Grab::None;
            View* grabbed = nullptr;
            View* preview_partner = nullptr;     // tiled view swapped into grabbed's home slot (live drag rearrange)
            View::Box grab_home{};               // grabbed's tile rect at drag start; cursor back inside = revert
            double grab_fx = 0.5, grab_fy = 0.5; // where in the tile the cursor grabbed (0..1), to pin on resize
            uint32_t resize_edges = 0;           // WLR_EDGE_* corner chosen at resize-grab start
        };

        // The singleton, so forget_view() can reach the grab state (init() sets it).
        Cursor* g_cursor = nullptr;

        // (Re)build the xcursor manager. Theme and size come from `cursor =` / `cursor_size =`,
        // falling back to XCURSOR_THEME/XCURSOR_SIZE in the environment, then to the system
        // "default" theme at 24px. Exported as XCURSOR_THEME/XCURSOR_SIZE for clients.
        void load_theme(Cursor* c) {
            const Config& cfg = c->server->config;
            std::string theme = cfg.cursor_theme;
            if (theme.empty())
                if (const char* e = getenv("XCURSOR_THEME"))
                    theme = e;
            int size = cfg.cursor_size;
            if (size <= 0) {
                const char* e = getenv("XCURSOR_SIZE");
                size = e ? (int)strtol(e, nullptr, 10) : 0;
                if (size <= 0)
                    size = 24;
            }
            if (c->mgr && theme == c->theme && size == c->size)
                return;

            wlr_xcursor_manager* old = c->mgr;
            c->mgr = wlr_xcursor_manager_create(theme.empty() ? nullptr : theme.c_str(), size);
            c->theme = theme;
            c->size = size;
            wlr_cursor_set_xcursor(c->cursor, c->mgr, "default");
            if (old)
                wlr_xcursor_manager_destroy(old);

            if (!theme.empty())
                setenv("XCURSOR_THEME", theme.c_str(), 1);
            setenv("XCURSOR_SIZE", std::to_string(size).c_str(), 1);
            wlr_log(WLR_INFO, "fenriz: cursor theme '%s' at %dpx", theme.empty() ? "default" : theme.c_str(), size);

            // X11 clients that set no cursor of their own inherit this one.
            if (c->server->xwayland && wlr_xcursor_manager_load(c->mgr, 1)) {
                if (wlr_xcursor* x = wlr_xcursor_manager_get_xcursor(c->mgr, "default", 1)) {
                    wlr_xcursor_image* img = x->images[0];
                    wlr_xwayland_set_cursor(
                        c->server->xwayland, wlr_xcursor_image_get_buffer(img), img->hotspot_x, img->hotspot_y);
                }
            }
        }

        // Surface under (lx,ly) via the scene graph, honoring z-order. While locked, only
        // the lock tree is considered so input can't reach the desktop. *sx,*sy return
        // surface-local coords on hit.
        // hit_out (optional) receives the raw node under the point, even when it isn't a
        // buffer surface — lets a caller derive the owning View without a second scene walk.
        wlr_surface* scene_surface_at(
            Server& server, double lx, double ly, double* sx, double* sy, wlr_scene_node** hit_out = nullptr) {
            wlr_scene_node* root = server.locked ? &server.scene_lock->node : &server.scene->tree.node;
            wlr_scene_node* node = wlr_scene_node_at(root, lx, ly, sx, sy);
            if (hit_out)
                *hit_out = node;
            if (!node || node->type != WLR_SCENE_NODE_BUFFER)
                return nullptr;
            wlr_scene_surface* ss = wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
            return ss ? ss->surface : nullptr;
        }

        // Recover the View that owns a scene node by walking up to the container tree we
        // tagged with the View* (view_handle_map). Null for layer surfaces / empty desktop.
        View* view_from_node(wlr_scene_node* node) {
            for (; node; node = node->parent ? &node->parent->node : nullptr)
                if (node->data)
                    return static_cast<View*>(node->data);
            return nullptr;
        }

        // Topmost visible view whose tile box contains the point. Unlike the surface hit test
        // in cursor_button this
        // hits borders/gaps too, so a drag started on a window's frame still grabs it.
        // Scene layer order wins (fullscreen > floating > tiled); list order breaks ties within
        // a layer, since a newly mapped tile sits at the list tail yet draws below floats.
        View* view_box_at(Server& server, double lx, double ly) {
            auto layer = [](const View* v) { return v->fullscreen ? 2 : v->floating ? 1 : 0; };
            View* best = nullptr;
            for (auto it = server.views.rbegin(); it != server.views.rend(); ++it) {
                View* v = *it;
                if (!view_on_screen(server, v) || (best && layer(v) <= layer(best)))
                    continue;
                const View::Box b = view_shown(server, v);
                if (lx >= b.x && lx < b.x + b.width && ly >= b.y && ly < b.y + b.height)
                    best = v;
            }
            return best;
        }

        // Apply an interactive drag for a cursor that just moved from (ox,oy). Returns true if
        // a grab consumed the motion (so passthrough pointer handling is skipped).
        bool process_grab(Cursor* c, double ox, double oy) {
            Server& server = *c->server;
            View* v = c->grabbed;
            const double dx = c->cursor->x - ox, dy = c->cursor->y - oy;
            // Whole px between rounded positions, so fractional motion adds up instead of being lost
            const int idx = (int)(std::lround(c->cursor->x) - std::lround(ox));
            const int idy = (int)(std::lround(c->cursor->y) - std::lround(oy));
            switch (c->grab) {
            case Grab::None:
                return false;
            case Grab::Swap: {
                // Live preview: as the cursor crosses into a new tile, apply the swap it would
                // make on drop, so the displaced tile slides/resizes into v's home slot now.
                View* t = view_box_at(server, c->cursor->x, c->cursor->y);
                const View::Box& h = c->grab_home;
                const bool over_home = c->cursor->x >= h.x && c->cursor->x < h.x + h.width && c->cursor->y >= h.y &&
                                       c->cursor->y < h.y + h.height;
                bool retarget = true;
                if (over_home)
                    t = nullptr; // back over the original slot → revert to the original layout
                else if (t == v)
                    t = c->preview_partner; // over v's own (previewed) slot → keep it
                else if (!t || t->floating)
                    retarget = false; // gap / off-tiles / float: hold current preview
                if (retarget && t != c->preview_partner) {
                    // Undo the previous preview (slides it home), then apply the new one (t may
                    // be null when reverting home — undo alone restores the original layout).
                    if (c->preview_partner)
                        tiling::swap(server, v, c->preview_partner);
                    if (t)
                        tiling::swap(server, v, t);
                    c->preview_partner = t;
                }
                // Pin the grab point to the cursor against the current box (the swap
                // may have just resized) so a window that shrank to fit a smaller slot still
                // sits under the cursor
                v->anim_ox = c->cursor->x - v->box.x - c->grab_fx * v->box.width;
                v->anim_oy = c->cursor->y - v->box.y - c->grab_fy * v->box.height;
                return true;
            }
            case Grab::MoveFloat:
                v->box.x += idx;
                v->box.y += idy;
                return true;
            case Grab::ResizeFloat: {
                // Grab the corner nearest where the drag started (resize_edges)
                const uint32_t e = c->resize_edges;
                const int right = v->box.x + v->box.width;
                const int bottom = v->box.y + v->box.height;
                // Stop at the client's minimum size
                int min_w = 0, min_h = 0;
                view_min_size(v, min_w, min_h);
                const int bw = v->server->config.border_width;
                min_w = std::max(1, min_w + 2 * bw);
                min_h = std::max(1, min_h + 2 * bw);
                if (e & WLR_EDGE_LEFT) {
                    v->box.width = std::max(min_w, v->box.width - idx);
                    v->box.x = right - v->box.width;
                } else {
                    v->box.width = std::max(min_w, v->box.width + idx);
                }
                if (e & WLR_EDGE_TOP) {
                    v->box.height = std::max(min_h, v->box.height - idy);
                    v->box.y = bottom - v->box.height;
                } else {
                    v->box.height = std::max(min_h, v->box.height + idy);
                }
                // Don't configure here: this runs once per motion event. Flag it and let the
                // frame handler send one configure per frame.
                v->configure_pending = true;
                server.layout_dirty = true;
                return true;
            }
            case Grab::ResizeTile:
                tiling::resize_split(server, v, dx, dy);
                return true;
            }
            return false;
        }

        // Drive frames on the output the pointer is over: a drag is driven by cursor motion,
        // not client damage, so nothing else wakes that output up. Only the output under the
        // cursor needs it — scheduling all of them would spin idle screens (see the frame
        // handler's needs_frame guard).
        void schedule_frame_at_cursor(Cursor* c) {
            if (wlr_output* o = wlr_output_layout_output_at(c->server->output_layout, c->cursor->x, c->cursor->y))
                wlr_output_schedule_frame(o);
        }

        output::Output* output_at_cursor(Cursor* c) {
            return output::by_handle(*c->server,
                                     wlr_output_layout_output_at(c->server->output_layout, c->cursor->x, c->cursor->y));
        }

        void on_constraint_destroy(wl_listener* listener, void* data);

        // Put the cursor where the client asked it to reappear (the locked_pointer
        void warp_to_hint(Cursor* c) {
            wlr_pointer_constraint_v1* con = c->active;
            if (con->type != WLR_POINTER_CONSTRAINT_V1_LOCKED || !con->current.cursor_hint.enabled)
                return;
            for (View* v : c->server->views) {
                if (view_surface(v) != con->surface || !v->surface_tree)
                    continue;
                int lx, ly;
                if (!wlr_scene_node_coords(&v->surface_tree->node, &lx, &ly))
                    return; // not currently drawn (other workspace) — nowhere to warp to
                wlr_cursor_warp(c->cursor, nullptr, lx + con->current.cursor_hint.x, ly + con->current.cursor_hint.y);
                wlr_seat_pointer_warp(c->server->seat, con->current.cursor_hint.x, con->current.cursor_hint.y);
                return;
            }
        }

        // Take or drop the pointer constraint. Null drops whatever is held.
        void set_constraint(Cursor* c, wlr_pointer_constraint_v1* con) {
            if (c->active == con)
                return;
            if (c->active) {
                warp_to_hint(c);
                // Unsubscribe before send_deactivated, which may destroy a oneshot constraint outright
                wl_list_remove(&c->constraint_destroy.link);
                wl_list_init(&c->constraint_destroy.link);
                wlr_pointer_constraint_v1* old = c->active;
                c->active = nullptr;
                wlr_pointer_constraint_v1_send_deactivated(old);
            }
            c->active = con;
            if (con) {
                wl_signal_add(&con->events.destroy, &c->constraint_destroy);
                wlr_pointer_constraint_v1_send_activated(con);
            }
        }

        void on_constraint_destroy(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, constraint_destroy);
            (void)data;
            // Drop it without the deactivate/warp dance — it's already going away.
            wl_list_remove(&c->constraint_destroy.link);
            wl_list_init(&c->constraint_destroy.link);
            c->active = nullptr;
        }

        void on_new_constraint(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, new_constraint);
            auto* con = static_cast<wlr_pointer_constraint_v1*>(data);
            // A game typically maps, takes focus, and only then asks for the lock — by which
            // point no motion is coming to notice it in process_motion. Activate on the spot
            // if its surface already holds the pointer.
            if (con->surface == c->server->seat->pointer_state.focused_surface)
                set_constraint(c, con);
        }

        // Clip a motion delta to the active constraint. True means swallow the motion
        // entirely; dx/dy are adjusted in place otherwise.
        bool constrain(Cursor* c, double* dx, double* dy) {
            // A session lock or an interactive grab outranks a client's pointer lock
            if (c->active && (c->server->locked || c->grab != Grab::None))
                set_constraint(c, nullptr);
            if (!c->active)
                return false;

            double sx, sy;
            if (scene_surface_at(*c->server, c->cursor->x, c->cursor->y, &sx, &sy) != c->active->surface)
                return false;
            if (c->active->type == WLR_POINTER_CONSTRAINT_V1_LOCKED)
                return true; // pinned: the cursor does not move at all

            // clip to the region
            double cx, cy;
            if (!wlr_region_confine(&c->active->region, sx, sy, sx + *dx, sy + *dy, &cx, &cy))
                return true;
            *dx = cx - sx;
            *dy = cy - sy;
            return false;
        }

        // Update pointer focus + cursor image for the surface under the cursor.
        void process_motion(Cursor* c, uint32_t time) {
            Server& server = *c->server;
            wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);

            // A DnD icon tracks the cursor. Update before any early-out so it follows over empty
            // desktop too; the scene helper adds the icon surface's own offset to this position.
            if (server.drag_icon)
                wlr_scene_node_set_position(&server.drag_icon->node, (int)c->cursor->x, (int)c->cursor->y);

            // xdg-toplevel-drag: a window attached to that drag follows the cursor too.
            toplevel_drag::track(server);

            // While zoomed, the viewport re-centers on the cursor each frame
            if (server.zoom > 1.0f)
                schedule_frame_at_cursor(c);

            const double lx = c->cursor->x, ly = c->cursor->y;
            double sx, sy;
            wlr_scene_node* hit = nullptr;
            View* dragged = toplevel_drag::attached(server);
            wlr_scene_tree* hidden =
                dragged && dragged->scene_tree && dragged->scene_tree->node.enabled ? dragged->scene_tree : nullptr;
            if (hidden)
                wlr_scene_node_set_enabled(&hidden->node, false);
            wlr_surface* surface = scene_surface_at(server, lx, ly, &sx, &sy, &hit);
            if (hidden)
                wlr_scene_node_set_enabled(&hidden->node, true);

            // held button keeps the pointer on the surface it was pressed on
            const bool holding = c->held && c->held == server.seat->pointer_state.focused_surface && c->held->mapped &&
                                 !server.locked && !wlr_seat_pointer_has_grab(server.seat);
            if (holding && surface != c->held) {
                surface = c->held;
                sx = lx - c->focus_x;
                sy = ly - c->focus_y;
                hit = nullptr; // nor does the window passed over take the keyboard
            } else if (surface) {
                c->focus_x = lx - sx;
                c->focus_y = ly - sy;
            }

            // Pointer focus is changing right here, and a constraint only ever applies to
            // the surface that holds it
            set_constraint(c,
                           surface
                               ? wlr_pointer_constraints_v1_constraint_for_surface(c->constraints, surface, server.seat)
                               : nullptr);

            // dont reset the cursor on dnd
            if (!server.seat->drag && surface != server.seat->pointer_state.focused_surface)
                wlr_cursor_set_xcursor(c->cursor, c->mgr, "default");

            if (!surface) {
                // Over empty desktop: nothing holds pointer focus.
                wlr_seat_pointer_notify_clear_focus(server.seat);
                return;
            }
            wlr_seat_pointer_notify_enter(server.seat, surface, sx, sy);
            wlr_seat_pointer_notify_motion(server.seat, time, sx, sy);

            // Focus follows pointer: the view under the moving cursor gains focus, but does not rise above the other
            // floats. An exclusive layer surface keeps the keyboard until it lets go or the user clicks elsewhere.
            wlr_surface* kb = server.seat->keyboard_state.focused_surface;
            wlr_layer_surface_v1* layer = kb ? wlr_layer_surface_v1_try_from_wlr_surface(kb) : nullptr;
            const bool held =
                layer && layer->current.keyboard_interactive == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE;
            if (server.config.focus_follows_pointer && !held)
                if (View* v = hit ? view_from_node(hit) : nullptr)
                    focus_view(server, v, /*raise=*/false);
        }

        // Cleaning mode drops pointer input in each handler rather than in process_motion
        void cursor_motion(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, motion);
            auto* event = static_cast<wlr_pointer_motion_event*>(data);

            if (c->server->cleaning)
                return;

            // relative motion is what a pointer-locked client
            wlr_relative_pointer_manager_v1_send_relative_motion(c->relative_pointers,
                                                                 c->server->seat,
                                                                 (uint64_t)event->time_msec * 1000,
                                                                 event->delta_x,
                                                                 event->delta_y,
                                                                 event->unaccel_dx,
                                                                 event->unaccel_dy);

            double dx = event->delta_x, dy = event->delta_y;
            if (constrain(c, &dx, &dy)) {
                // The cursor stays put; process_motion would only re-send enter/motion.
                wlr_idle_notifier_v1_notify_activity(c->server->idle_notifier, c->server->seat);
                return;
            }

            const double ox = c->cursor->x, oy = c->cursor->y;
            wlr_cursor_move(c->cursor, &event->pointer->base, dx, dy);
            if (process_grab(c, ox, oy)) {
                if (c->grabbed)
                    place_view_nodes(c->grabbed); // reflect the move now; no client damage drives the drag
                schedule_frame_at_cursor(c);
                return;
            }
            process_motion(c, event->time_msec);
        }

        void cursor_motion_absolute(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, motion_absolute);
            auto* event = static_cast<wlr_pointer_motion_absolute_event*>(data);

            if (c->server->cleaning)
                return;

            double lx, ly;
            wlr_cursor_absolute_to_layout_coords(c->cursor, &event->pointer->base, event->x, event->y, &lx, &ly);
            const double ox = c->cursor->x, oy = c->cursor->y;
            double dx = lx - ox, dy = ly - oy;

            // An absolute event carries no unaccelerated delta, and needs none
            wlr_relative_pointer_manager_v1_send_relative_motion(
                c->relative_pointers, c->server->seat, (uint64_t)event->time_msec * 1000, dx, dy, dx, dy);

            if (constrain(c, &dx, &dy)) {
                wlr_idle_notifier_v1_notify_activity(c->server->idle_notifier, c->server->seat);
                return;
            }

            // warp_closest(ox+dx, oy+dy) is what wlr_cursor_warp_absolute does internally,
            // so this is identical when unconstrained
            wlr_cursor_warp_closest(c->cursor, &event->pointer->base, ox + dx, oy + dy);
            if (process_grab(c, ox, oy)) {
                if (c->grabbed)
                    place_view_nodes(c->grabbed);
                schedule_frame_at_cursor(c);
                return;
            }
            process_motion(c, event->time_msec);
        }

        void cursor_button(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, button);
            auto* event = static_cast<wlr_pointer_button_event*>(data);
            Server& server = *c->server;

            if (event->state == WL_POINTER_BUTTON_STATE_PRESSED)
                c->buttons.insert(event->button);
            else
                c->buttons.erase(event->button);

            if (c->server->cleaning) {
                if (c->buttons.empty())
                    c->held = nullptr;
                return;
            }

            // Pointer focus is otherwise only refreshed on motion, so a click after the scene
            // changed under a stationary cursor (popup closed, window mapped, workspace switched)
            // would forward to a stale/blank pointer focus and be dropped. Rebase first.
            if (c->grab == Grab::None)
                process_motion(c, event->time_msec);

            wlr_surface* const held = c->held;
            if (c->buttons.empty())
                c->held = nullptr;

            // Locked: forward to the seat and stop.
            if (server.locked) {
                wlr_seat_pointer_notify_button(server.seat, event->time_msec, event->button, event->state);
                return;
            }

            if (event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
                // End an interactive drag. A tiled move resolves into a swap with the tile the
                // window is dropped on.
                if (c->grab != Grab::None) {
                    if (c->grab == Grab::Swap) {
                        c->grabbed->dragging = false;
                        c->preview_partner = nullptr;
                        tiling::arrange(server);
                    }
                    // A float resize drove box straight from the cursor; the client may have
                    // refused (min/step size) and committed a different size that the commit
                    // handler skipped while grabbed. Reconcile now so box snaps to the real
                    // size on button-up instead of waiting for the next focus-change commit.
                    View* ended = c->grabbed;
                    const bool was_resize_float = c->grab == Grab::ResizeFloat;
                    const bool was_resize = resizing();
                    c->grab = Grab::None;
                    c->grabbed = nullptr;
                    if (was_resize) // send every size held back during the drag
                        tiling::arrange(server, false);
                    if (was_resize_float && ended) {
                        if (view_settled(ended))
                            view_adopt_float_size(ended);
                        else
                            ended->adopt_pending = true;
                    }
                    process_motion(c, event->time_msec); // restore the passthrough cursor image
                    return;                              // swallow the release that ended the drag
                }
            } else {
                // SUPER + left button starts an interactive move; + SHIFT resizes. Floating
                // windows move/resize freely; tiled windows swap / drag their split ratio.
                // ponytail: SUPER is hardcoded to match the reference config; make it a
                // configurable `bindm` (button field on Bind) if per-user mouse binds are wanted.
                wlr_keyboard* kb = wlr_seat_get_keyboard(server.seat);
                const uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;
                if (event->button == BTN_LEFT && (mods & WLR_MODIFIER_LOGO)) {
                    View* v = view_box_at(server, c->cursor->x, c->cursor->y);
                    if (v && !v->fullscreen) {
                        focus_view(server, v); // may scroll a strip: v's slot moves away from the cursor
                        raise_view(server, v);
                        const bool resize = mods & WLR_MODIFIER_SHIFT;
                        // Where v is drawn right now: its slot plus the slide still under way.
                        const double vx = v->box.x + v->anim_ox, vy = v->box.y + v->anim_oy;
                        c->grabbed = v;
                        c->grab = v->floating ? (resize ? Grab::ResizeFloat : Grab::MoveFloat)
                                              : (resize ? Grab::ResizeTile : Grab::Swap);
                        v->dragging = (c->grab == Grab::Swap); // float above tiles, hold offset
                        if (c->grab == Grab::Swap) {
                            // dragged tile leaves the layout and follows the cursor above its siblings
                            v->anim_t = 1.0; // the drag owns the offset now
                            if (v->scene_tree)
                                wlr_scene_node_raise_to_top(&v->scene_tree->node);
                            c->grab_home = v->box; // dragging back over here reverts the preview
                            c->grab_fx =
                                v->box.width > 0 ? std::clamp((c->cursor->x - vx) / v->box.width, 0.0, 1.0) : 0.5;
                            c->grab_fy =
                                v->box.height > 0 ? std::clamp((c->cursor->y - vy) / v->box.height, 0.0, 1.0) : 0.5;
                        }
                        // Resize the corner nearest the grab point
                        const char* rc = "grabbing";
                        if (resize) {
                            const bool left = c->cursor->x < vx + v->box.width / 2.0;
                            const bool top = c->cursor->y < vy + v->box.height / 2.0;
                            c->resize_edges =
                                (left ? WLR_EDGE_LEFT : WLR_EDGE_RIGHT) | (top ? WLR_EDGE_TOP : WLR_EDGE_BOTTOM);
                            rc = top ? (left ? "nw-resize" : "ne-resize") : (left ? "sw-resize" : "se-resize");
                        }
                        wlr_cursor_set_xcursor(c->cursor, c->mgr, rc);
                        wlr_seat_pointer_notify_clear_focus(server.seat);
                        return; // consume the press; don't forward to the client
                    }
                }
                // Click-to-focus. A keyboard-interactive layer surface (launcher) is only
                // handed the keyboard when it maps, so without this branch a click in its
                // box can never take input back from the last focused toplevel.
                double sx, sy;
                wlr_scene_node* node =
                    wlr_scene_node_at(&server.scene->tree.node, c->cursor->x, c->cursor->y, &sx, &sy);
                if (LayerSurface* ls = layer::interactive_from_node(server, node))
                    focus_surface(server, ls->handle->surface);
                else if (View* view = node ? view_from_node(node) : nullptr) {
                    focus_view(server, view);
                    raise_view(server, view);
                }
            }
            wlr_seat_pointer_notify_button(server.seat, event->time_msec, event->button, event->state);

            wlr_surface* focused = server.seat->pointer_state.focused_surface;
            if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
                c->held = focused;
            } else if (held && !c->held && held == focused) {
                // Released away from where it was pressed: hand the pointer to what is under it.
                double sx, sy;
                if (scene_surface_at(server, c->cursor->x, c->cursor->y, &sx, &sy) != focused)
                    process_motion(c, event->time_msec);
            }
        }

        // True if libinput is inverting this device's scroll deltas
        bool device_natural_scroll(wlr_input_device* device) {
            if (!wlr_input_device_is_libinput(device))
                return false;
            libinput_device* dev = wlr_libinput_get_device_handle(device);
            return dev && libinput_device_config_scroll_get_natural_scroll_enabled(dev);
        }

        void cursor_axis(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, axis);
            Server& server = *c->server;
            auto* event = static_cast<wlr_pointer_axis_event*>(data);

            if (c->server->cleaning)
                return;

            process_motion(c, event->time_msec); // rebase pointer focus; see cursor_button

            // zoom_mod + scroll = screen zoom.
            const uint32_t zmod = server.config.zoom_mod;
            wlr_keyboard* kb = wlr_seat_get_keyboard(server.seat);
            const uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;
            if (zmod != 0 && mods == zmod && event->delta != 0 && !shortcuts_inhibited(server)) {
                const float step = server.config.zoom_step;
                // zoom scrolling up/away always zooms in regardless of natural_scroll
                float delta = event->delta;
                if (device_natural_scroll(&event->pointer->base))
                    delta = -delta;
                float f = delta < 0 ? (1.0f + step) : (1.0f / (1.0f + step));
                const float want = std::clamp(server.zoom_target * f, 1.0f, server.config.zoom_max);
                if (want != server.zoom_target) {
                    server.zoom_target = want;
                    schedule_frame_at_cursor(c);
                }
                // the gesture belongs to the compositor even when the zoom is clamped
                return;
            }

            // SUPER + scroll on a scrolling strip steps focus one column per wheel notch (15
            // units; a touchpad accumulates the same distance). Down/right = next column.
            View* f = server.focused_view;
            if (mods == WLR_MODIFIER_LOGO && f && event->delta != 0 && !shortcuts_inhibited(server) &&
                (tiling::neighbor(server, f, 1, 0) || tiling::neighbor(server, f, -1, 0))) {
                double delta = event->delta;
                if (device_natural_scroll(&event->pointer->base))
                    delta = -delta;
                c->column_acc += delta;
                while (std::abs(c->column_acc) >= 15) {
                    const int dir = c->column_acc > 0 ? 1 : -1;
                    c->column_acc -= 15 * dir;
                    if (View* n = tiling::neighbor(server, server.focused_view, dir, 0))
                        focus_view(server, n);
                }
                return;
            }

            wlr_seat_pointer_notify_axis(c->server->seat,
                                         event->time_msec,
                                         event->orientation,
                                         event->delta,
                                         event->delta_discrete,
                                         event->source,
                                         event->relative_direction);
        }

        void cursor_frame(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, frame);
            (void)data;

            if (c->server->cleaning)
                return;
            wlr_seat_pointer_notify_frame(c->server->seat);
        }

        // Touchpad gestures
        void gesture_swipe_begin(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, swipe_begin);
            auto* e = static_cast<wlr_pointer_swipe_begin_event*>(data);
            if (c->server->cleaning)
                return;

            const int fingers = c->server->config.scroll_swipe_fingers;
            c->swipe_scroll = fingers > 0 && (int)e->fingers == fingers && !c->server->locked &&
                              tiling::shows_strip(*c->server, output_at_cursor(c));
            if (c->swipe_scroll)
                return;
            wlr_pointer_gestures_v1_send_swipe_begin(c->gestures, c->server->seat, e->time_msec, e->fingers);
        }

        void gesture_swipe_update(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, swipe_update);
            auto* e = static_cast<wlr_pointer_swipe_update_event*>(data);
            if (c->server->cleaning)
                return;
            if (c->swipe_scroll) {
                tiling::scroll_by(*c->server, output_at_cursor(c), e->dx);
                return;
            }
            wlr_pointer_gestures_v1_send_swipe_update(c->gestures, c->server->seat, e->time_msec, e->dx, e->dy);
        }

        void gesture_swipe_end(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, swipe_end);
            auto* e = static_cast<wlr_pointer_swipe_end_event*>(data);
            if (c->server->cleaning)
                return;
            if (c->swipe_scroll) {
                c->swipe_scroll = false;
                if (View* v = tiling::snap(*c->server, output_at_cursor(c)))
                    focus_view(*c->server, v);
                return;
            }
            wlr_pointer_gestures_v1_send_swipe_end(c->gestures, c->server->seat, e->time_msec, e->cancelled);
        }

        void gesture_pinch_begin(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, pinch_begin);
            auto* e = static_cast<wlr_pointer_pinch_begin_event*>(data);
            if (c->server->cleaning)
                return;
            wlr_pointer_gestures_v1_send_pinch_begin(c->gestures, c->server->seat, e->time_msec, e->fingers);
        }

        void gesture_pinch_update(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, pinch_update);
            auto* e = static_cast<wlr_pointer_pinch_update_event*>(data);
            if (c->server->cleaning)
                return;
            wlr_pointer_gestures_v1_send_pinch_update(
                c->gestures, c->server->seat, e->time_msec, e->dx, e->dy, e->scale, e->rotation);
        }

        void gesture_pinch_end(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, pinch_end);
            auto* e = static_cast<wlr_pointer_pinch_end_event*>(data);
            if (c->server->cleaning)
                return;
            wlr_pointer_gestures_v1_send_pinch_end(c->gestures, c->server->seat, e->time_msec, e->cancelled);
        }

        void gesture_hold_begin(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, hold_begin);
            auto* e = static_cast<wlr_pointer_hold_begin_event*>(data);
            if (c->server->cleaning)
                return;
            wlr_pointer_gestures_v1_send_hold_begin(c->gestures, c->server->seat, e->time_msec, e->fingers);
        }

        void gesture_hold_end(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, hold_end);
            auto* e = static_cast<wlr_pointer_hold_end_event*>(data);
            if (c->server->cleaning)
                return;
            wlr_pointer_gestures_v1_send_hold_end(c->gestures, c->server->seat, e->time_msec, e->cancelled);
        }

        void on_new_virtual_pointer(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, new_virtual_pointer);
            auto* event = static_cast<wlr_virtual_pointer_v1_new_pointer_event*>(data);
            attach_pointer(*c->server, &event->new_pointer->pointer.base);
        }

        void request_set_cursor(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, request_set_cursor);
            auto* event = static_cast<wlr_seat_pointer_request_set_cursor_event*>(data);
            // Only honor requests from the client that currently has pointer focus.
            if (c->server->seat->pointer_state.focused_client == event->seat_client)
                wlr_cursor_set_surface(c->cursor, event->surface, event->hotspot_x, event->hotspot_y);
        }

        // cursor-shape-v1: client requests a named shape instead of shipping its own
        // buffer, so we draw it from our xcursor theme at the output scale.
        void request_set_shape(wl_listener* listener, void* data) {
            Cursor* c = wl_container_of(listener, c, request_set_shape);
            auto* event = static_cast<wlr_cursor_shape_manager_v1_request_set_shape_event*>(data);
            if (c->server->seat->pointer_state.focused_client == event->seat_client)
                wlr_cursor_set_xcursor(c->cursor, c->mgr, wlr_cursor_shape_v1_name(event->shape));
        }

    } // namespace

    void forget_view(View* view) {
        view->dragging = false; // never leave a stuck drag flag on an unmapping view
        // Order matters: the preview undo below needs `grabbed` still set, and a view can't
        // be both the grabbed window and its own preview partner.
        if (g_cursor && g_cursor->preview_partner == view) {
            if (g_cursor->grabbed && g_cursor->grabbed != view)
                tiling::swap(*view->server, g_cursor->grabbed, view);
            g_cursor->preview_partner = nullptr; // never swap against a freed view
        }
        if (g_cursor && g_cursor->grabbed == view) {
            g_cursor->grab = Grab::None;
            g_cursor->grabbed = nullptr;
            g_cursor->preview_partner = nullptr;
        }
    }

    View* grabbed_view() { return g_cursor ? g_cursor->grabbed : nullptr; }

    bool resizing() { return g_cursor && (g_cursor->grab == Grab::ResizeFloat || g_cursor->grab == Grab::ResizeTile); }

    void warp_to_output(Server& server, output::Output* o) {
        if (!server.cursor || !o)
            return;
        wlr_box box;
        wlr_output_layout_get_box(server.output_layout, o->handle, &box);
        if (wlr_box_empty(&box))
            return;
        // Already on this output: leave the pointer where the user put it.
        if (wlr_box_contains_point(&box, server.cursor->x, server.cursor->y))
            return;
        wlr_cursor_warp(server.cursor, nullptr, box.x + box.width / 2.0, box.y + box.height / 2.0);
        if (g_cursor)
            process_motion(g_cursor, 0); // refresh pointer focus at the new spot
    }

    void clamp_to_layout(Server& server) {
        if (!server.cursor)
            return;
        // Still over a live output? Nothing to do.
        if (wlr_output_layout_output_at(server.output_layout, server.cursor->x, server.cursor->y))
            return;
        // Its output is gone (lid closed / cable pulled): move it to the nearest live point,
        // so the pointer doesn't sit at dead coordinates where clicks hit nothing.
        double cx = server.cursor->x, cy = server.cursor->y;
        wlr_output_layout_closest_point(server.output_layout, nullptr, cx, cy, &cx, &cy);
        wlr_cursor_warp_closest(server.cursor, nullptr, cx, cy);
        if (g_cursor)
            process_motion(g_cursor, 0);
    }

    void init(Server& server) {
        Cursor* c = new Cursor{};
        g_cursor = c;
        c->server = &server;
        c->cursor = wlr_cursor_create();
        server.cursor = c->cursor;
        wlr_cursor_attach_output_layout(c->cursor, server.output_layout);
        load_theme(c);

        add_listener(c->motion, c->cursor->events.motion, cursor_motion);
        add_listener(c->motion_absolute, c->cursor->events.motion_absolute, cursor_motion_absolute);
        add_listener(c->button, c->cursor->events.button, cursor_button);
        add_listener(c->axis, c->cursor->events.axis, cursor_axis);
        add_listener(c->frame, c->cursor->events.frame, cursor_frame);

        add_listener(c->request_set_cursor, server.seat->events.request_set_cursor, request_set_cursor);

        wlr_cursor_shape_manager_v1* shape_mgr = wlr_cursor_shape_manager_v1_create(server.display, 1);
        add_listener(c->request_set_shape, shape_mgr->events.request_set_shape, request_set_shape);

        // pointer-gestures: touchpad swipe/pinch/hold straight through to the client.
        c->gestures = wlr_pointer_gestures_v1_create(server.display);
        add_listener(c->swipe_begin, c->cursor->events.swipe_begin, gesture_swipe_begin);
        add_listener(c->swipe_update, c->cursor->events.swipe_update, gesture_swipe_update);
        add_listener(c->swipe_end, c->cursor->events.swipe_end, gesture_swipe_end);
        add_listener(c->pinch_begin, c->cursor->events.pinch_begin, gesture_pinch_begin);
        add_listener(c->pinch_update, c->cursor->events.pinch_update, gesture_pinch_update);
        add_listener(c->pinch_end, c->cursor->events.pinch_end, gesture_pinch_end);
        add_listener(c->hold_begin, c->cursor->events.hold_begin, gesture_hold_begin);
        add_listener(c->hold_end, c->cursor->events.hold_end, gesture_hold_end);

        // virtual-pointer: wlr-randr's sibling for input
        c->virtual_pointers = wlr_virtual_pointer_manager_v1_create(server.display);
        add_listener(c->new_virtual_pointer, c->virtual_pointers->events.new_virtual_pointer, on_new_virtual_pointer);

        // pointer-constraints + relative-pointer: mouse lock for games.
        c->relative_pointers = wlr_relative_pointer_manager_v1_create(server.display);
        c->constraints = wlr_pointer_constraints_v1_create(server.display);
        add_listener(c->new_constraint, c->constraints->events.new_constraint, on_new_constraint);
        c->constraint_destroy.notify = on_constraint_destroy;
        // Cursor is value-initialized, so this link is {null,null}, not a valid empty list. Init it
        // so set_constraint's unconditional wl_list_remove is safe before the first constraint.
        wl_list_init(&c->constraint_destroy.link);
    }

    void reload(Server&) {
        if (g_cursor)
            load_theme(g_cursor);
    }

    // wlroots exposes no device->output getter
    static void map_to_own_output(Server& server, wlr_input_device* device) {
        if (!wlr_input_device_is_wl(device) || server.outputs.empty())
            return;
        output::Output* out = server.outputs.back();
        if (!out->handle)
            return;
        wlr_cursor_map_input_to_output(server.cursor, device, out->handle);
        wlr_log(WLR_DEBUG, "cursor: mapped %s to output %s", device->name, out->handle->name);
    }

    void attach_pointer(Server& server, wlr_input_device* device) {
        wlr_cursor_attach_input_device(server.cursor, device);
        map_to_own_output(server, device);
        if (wlr_input_device_is_libinput(device)) {
            libinput_device* dev = wlr_libinput_get_device_handle(device);

            if (dev) {
                // natural scroll
                if (libinput_device_config_scroll_has_natural_scroll(dev))
                    libinput_device_config_scroll_set_natural_scroll_enabled(dev, server.config.natural_scroll);

                // Pointer/trackpad speed. Skipped on devices with no accel profile
                if (libinput_device_config_accel_is_available(dev))
                    libinput_device_config_accel_set_speed(dev, server.config.sensitivity);

                // Tap-to-click, and two-finger press as right-click
                if (libinput_device_config_tap_get_finger_count(dev) > 0)
                    libinput_device_config_tap_set_enabled(
                        dev, server.config.tap_to_click ? LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);

                // clickfinger
                if (server.config.clickfinger &&
                    (libinput_device_config_click_get_methods(dev) & LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER))
                    libinput_device_config_click_set_method(dev, LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER);

                // disable while typing (DWT) for touchpads
                if (libinput_device_config_dwt_is_available(dev))
                    libinput_device_config_dwt_set_enabled(dev,
                                                           server.config.disable_while_typing
                                                               ? LIBINPUT_CONFIG_DWT_ENABLED
                                                               : LIBINPUT_CONFIG_DWT_DISABLED);
            }
        }
    }

} // namespace fenriz::cursor
