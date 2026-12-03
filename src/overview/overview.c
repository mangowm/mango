#include "mango/overview/overview.h"
#include "mango/animation/client.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/draw/text-node.h"
#include "mango/input/pointer.h"
#include "mango/input/seat.h"
#include "mango/layout/layout.h"
#include "mango/manage/client.h"
#include "mango/manage/monitor.h"
#include "mango/manage/tab.h"
#include <scenefx/types/wlr_scene.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/edges.h>

bool mango_overview_blocks_client_input_on(const Monitor *m) {
	return m && (m->overview_input_blocked || m->isoverview ||
				 m->is_ws_overview);
}

void mango_overview_input_barrier_begin(Monitor *m) {
	if (!m)
		return;

	m->overview_input_blocked = true;
	pointer_deactivate_constraints_for_monitor(m);
	mango_seat_pointer_clear_focus(server.seat);
}

void mango_overview_input_barrier_end(Monitor *m) {
	if (m)
		m->overview_input_blocked = false;
}

/* Overview card surface node: each surface (including subsurfaces) maps to a
 * scene_surface node in the card tree; sx/sy are its coordinates relative to
 * the root surface. */
struct ov_card_surface {
	Client *c;
	struct wlr_surface *surface;
	struct wlr_scene_surface *scene_surface;
	struct wlr_scene_buffer *buffer;
	int sx, sy; /* Coordinates relative to the root surface */
	struct wl_list link;
	struct wl_listener commit; /* Recomputes scaling after commit (commit resets
								  dest/source). */
	struct wl_listener
		destroy; /* Removes the node when the surface is destroyed. */
};

// Returns 0 when the target window shares its tag with other windows.
uint32_t want_restore_fullscreen(Client *target_client) {
	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {
		if (c && c != target_client && c->tags == target_client->tags &&
			c == server.selected_monitor->sel && c->mon &&
			c->mon->pertag->ltidxs[get_tags_first_tag_num(c->tags)]->id !=
				SCROLLER &&
			c->mon->pertag->ltidxs[get_tags_first_tag_num(c->tags)]->id !=
				VERTICAL_SCROLLER) {
			return 0;
		}
	}

	return 1;
}

// Recomputes layout after surface commit (scene_surface commit resets
// dest/source and needs to be reapplied).
void handle_overview_card_surface_commit(struct wl_listener *listener,
										 void *data) {
	struct ov_card_surface *entry = wl_container_of(listener, entry, commit);
	if (entry->c && entry->c->ov_card_tree)
		overview_layout_card(entry->c);
}

// Removes and frees the node when the surface is destroyed.
void handle_overview_card_surface_destroy(struct wl_listener *listener,
										  void *data) {
	struct ov_card_surface *entry = wl_container_of(listener, entry, destroy);
	wl_list_remove(&entry->link);
	wl_list_remove(&entry->commit.link);
	wl_list_remove(&entry->destroy.link);
	free(entry);
}

// Creates a card scene_surface node for every surface (including subsurfaces).
void overview_card_surface_add(struct wlr_surface *surface, int sx, int sy,
							   void *data) {
	Client *c = data;
	if (!c->ov_card_tree)
		return;

	struct ov_card_surface *entry = ecalloc(1, sizeof(*entry));
	entry->c = c;
	entry->surface = surface;
	entry->sx = sx;
	entry->sy = sy;

	entry->scene_surface = wlr_scene_surface_create(c->ov_card_tree, surface);
	if (!entry->scene_surface) {
		free(entry);
		return;
	}
	entry->buffer = entry->scene_surface->buffer;
	wlr_scene_buffer_set_filter_mode(entry->buffer, WLR_SCALE_FILTER_BILINEAR);

	entry->commit.notify = handle_overview_card_surface_commit;
	wl_signal_add(&surface->events.commit, &entry->commit);
	entry->destroy.notify = handle_overview_card_surface_destroy;
	wl_signal_add(&surface->events.destroy, &entry->destroy);

	wl_list_insert(&c->ov_card_surfaces, &entry->link);
}
// Updates card position and scale from the current geometry; content origin
// uses client_get_clip geometry offset.
void overview_layout_card(Client *c) {
	if (!c->ov_card_tree)
		return;

	struct wlr_box geo = c->animation.current;
	if (geo.width <= 0 || geo.height <= 0)
		client_get_geometry(c, &geo);
	int32_t bw = (int32_t)c->bw;
	int32_t w = geo.width - 2 * bw;
	int32_t h = geo.height - 2 * bw;
	if (w <= 0 || h <= 0) {
		if (c->overview_card_shield) {
			wlr_scene_node_set_enabled(&c->overview_card_shield->node, false);
		}
		return;
	}

	wlr_scene_node_set_position(&c->ov_card_tree->node, bw, bw);

	// Content origin (geometry offset) and card content size.
	struct wlr_box clip;
	client_get_clip(c, &clip);

	float content_w, content_h;
#ifdef XWAYLAND
	struct wlr_surface *s = client_surface(c);
	if (client_is_x11(c)) {
		content_w = s->current.width;
		content_h = s->current.height;
	} else
#endif
	{
		content_w = c->surface.xdg->geometry.width;
		content_h = c->surface.xdg->geometry.height;
	}
	if (content_w <= 0 || content_h <= 0)
		return;

	double scale_x = (double)w / content_w;
	double scale_y = (double)h / content_h;

	int32_t vx = 0, vy = 0, vw = w, vh = h;
	if (c->mon) {
		struct wlr_box content_box = {
			.x = geo.x + bw,
			.y = geo.y + bw,
			.width = w,
			.height = h,
		};
		struct wlr_box vis;
		if (wlr_box_intersection(&vis, &content_box, &c->mon->m)) {
			vx = vis.x - content_box.x;
			vy = vis.y - content_box.y;
			vw = vis.width;
			vh = vis.height;
		} else {
			vw = 0;
			vh = 0;
		}
	}

	struct ov_card_surface *entry;
	wl_list_for_each(entry, &c->ov_card_surfaces, link) {
		struct wlr_surface *es = entry->surface;
		/* current.width/height are logical coordinates; buffer_width/height are
		 * pixel coordinates. */
		int32_t lw = es->current.width;
		int32_t lh = es->current.height;
		if (lw <= 0 || lh <= 0) {
			wlr_scene_node_set_enabled(&entry->buffer->node, false);
			continue;
		}

		/*
		 * Map each surface's own (0,0) into the card, then clip the result to
		 * the card and monitor. The source offset is derived from that
		 * intersection, so an xdg geometry origin outside the root buffer never
		 * becomes a negative buffer coordinate.
		 */
		int px = (int)((entry->sx - clip.x) * scale_x);
		int py = (int)((entry->sy - clip.y) * scale_y);
		int dw = (int)(lw * scale_x);
		int dh = (int)(lh * scale_y);

		int cx0 = MANGO_MAX(px, vx);
		int cy0 = MANGO_MAX(py, vy);
		int cx1 = MANGO_MIN(px + dw, vx + vw);
		int cy1 = MANGO_MIN(py + dh, vy + vh);
		int cw = cx1 - cx0;
		int ch = cy1 - cy0;
		if (cw <= 0 || ch <= 0) {
			wlr_scene_node_set_enabled(&entry->buffer->node, false);
			continue;
		}

		double ox = (double)(cx0 - px) / scale_x;
		double oy = (double)(cy0 - py) / scale_y;
		struct wlr_fbox surface_box = {
			.x = ox,
			.y = oy,
			.width = (double)cw / scale_x,
			.height = (double)ch / scale_y,
		};
		struct wlr_fbox src;
		client_surface_get_source_box(es, &surface_box, &src);
		wlr_scene_node_set_enabled(&entry->buffer->node, true);
		wlr_scene_node_set_position(&entry->buffer->node, cx0, cy0);
		wlr_scene_buffer_set_dest_size(entry->buffer, cw, ch);
		wlr_scene_buffer_set_source_box(entry->buffer, &src);
	}

	if (server.active_capture_count > 0 && c->shield_when_capture &&
		c->overview_card_shield) {
		wlr_scene_node_set_position(&c->overview_card_shield->node, 0, 0);
		wlr_scene_rect_set_size(c->overview_card_shield, w, h);
		wlr_scene_node_raise_to_top(&c->overview_card_shield->node);
		wlr_scene_node_set_enabled(&c->overview_card_shield->node, true);
	} else if (c->overview_card_shield &&
			   c->overview_card_shield->node.enabled) {
		wlr_scene_node_lower_to_bottom(&c->overview_card_shield->node);
		wlr_scene_node_set_enabled(&c->overview_card_shield->node, false);
	}

	overview_update_jump_label(c);
}

void overview_update_jump_label(Client *c) {
	if (!c || !c->mon || !c->ov_card_tree || !c->mon->isoverview ||
		!c->mon->is_jump_mode || !c->jump_char)
		return;

	struct wlr_scene_node *label = &c->jump_label_node->scene->node;
	int32_t lw = c->jump_label_node->logical_width;
	int32_t lh = c->jump_label_node->logical_height;
	if (lw <= 0 || lh <= 0) {
		if (label->enabled)
			wlr_scene_node_set_enabled(label, false);
		return;
	}

	struct wlr_box cur = c->animation.current;
	int32_t lx = cur.x + (cur.width - lw) / 2;
	int32_t ly = cur.y + (cur.height - lh) / 2;
	if (lx < c->mon->m.x || ly < c->mon->m.y ||
		lx + lw > c->mon->m.x + c->mon->m.width ||
		ly + lh > c->mon->m.y + c->mon->m.height) {
		if (label->enabled)
			wlr_scene_node_set_enabled(label, false);
		return;
	}

	wlr_scene_node_set_position(label, (cur.width - lw) / 2,
								(cur.height - lh) / 2);
	if (!label->enabled) {
		wlr_scene_node_set_enabled(label, true);
		wlr_scene_node_raise_to_top(label);
	}
}

// Destroys the card tree and frees all surface nodes.
void overview_destroy_card(Client *c) {
	if (!c->ov_card_tree)
		return;

	struct ov_card_surface *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &c->ov_card_surfaces, link) {
		wl_list_remove(&entry->commit.link);
		wl_list_remove(&entry->destroy.link);
		wl_list_remove(&entry->link);
		free(entry);
	}

	wlr_scene_node_destroy(&c->ov_card_tree->node);
	c->ov_card_tree = NULL;
	c->overview_card_shield = NULL;
}
// Applies rounded corners to all buffer nodes of the card.
void overview_card_set_corner_radii(Client *c, struct fx_corner_radii corners) {
	struct ov_card_surface *entry;
	wl_list_for_each(entry, &c->ov_card_surfaces, link)
		wlr_scene_buffer_set_corner_radii(entry->buffer, corners);
}

// Entering overview: saves and disables the real scene_surface tree and builds
// an independent card tree to display content.
void overview_backup_surface(Client *c) {
	if (c->ov_card_tree)
		return;
	if (!client_surface(c) || !client_surface(c)->mapped)
		return;

	// Disables the real surface tree.
	c->overview_scene_surface = c->scene_surface;

	// In overview every tag window must show its card and must not be disabled
	// by the subtree hiding logic.
	c->is_clip_to_hide = false;
	client_update_visibility(c);

	c->ov_card_tree = wlr_scene_tree_create(c->scene);
	if (!c->ov_card_tree)
		return;

	// Walks the surface tree and creates a card node per surface.
	wlr_surface_for_each_surface(client_surface(c), overview_card_surface_add,
								 c);
	c->overview_card_shield =
		wlr_scene_rect_create(c->ov_card_tree, 0, 0,
							  (float[4]){0, 0, 0, 0xff});
	if (!c->overview_card_shield) {
		overview_destroy_card(c);
		return;
	}
	wlr_scene_node_set_enabled(&c->overview_card_shield->node, false);

	// The card tree is created at the scene top; enabled jump labels are raised
	// above the cards.
	if (c->jump_label_node->scene->node.enabled)
		wlr_scene_node_raise_to_top(&c->jump_label_node->scene->node);

	overview_layout_card(c);

	// Feeds one frame to start the render loop (later driven by scene_surface
	// frame-done).
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	client_send_frame_done(c, &now);
}
// Saves the window old state when switching from the normal view to overview.
void overview_backup(Client *c) {
	c->overview_isfloatingbak = c->isfloating;
	c->overview_isfullscreenbak = c->isfullscreen;
	c->overview_ismaximizescreenbak = c->ismaximizescreen;
	c->overview_isfullscreenbak = c->isfullscreen;
	c->animation.tagining = false;
	c->animation.tagouted = false;
	c->animation.tagouting = false;
	c->overview_backup_geom = c->geom;
	c->overview_backup_bw = c->bw;
	if (c->isfloating) {
		c->isfloating = 0;
	}

	overview_backup_surface(c);

	if (c->isfullscreen || c->ismaximizescreen) {
		client_pending_fullscreen_state(
			c, 0); // Clears the window fullscreen flag.
		client_pending_maximized_state(c, 0);
	}
	c->bw = c->no_border ? 0 : config.borderpx;

	client_set_tiled(c, WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT |
							WLR_EDGE_RIGHT);
	client_sync_layer(c);
}
// Restores window state when switching back from overview to the normal view.
void overview_restore(Client *c, const Arg *arg) {
	if (!c->ov_card_tree && !c->overview_scene_surface)
		return;
	bool hide_after_restore = (arg->ui & c->tags & TAGMASK) == 0;

	c->isfloating = c->overview_isfloatingbak;
	c->isfullscreen = c->overview_isfullscreenbak;
	c->ismaximizescreen = c->overview_ismaximizescreenbak;
	c->overview_isfloatingbak = 0;
	c->overview_isfullscreenbak = 0;
	c->overview_ismaximizescreenbak = 0;
	c->geom = c->overview_backup_geom;
	c->bw = c->overview_backup_bw;
	c->animation.tagining = false;
	c->is_restoring_from_ov = hide_after_restore;

	// Destroys the card tree and restores the real scene_surface tree.
	overview_destroy_card(c);
	if (c->overview_scene_surface) {
		c->scene_surface = c->overview_scene_surface;
		c->overview_scene_surface = NULL;
		client_update_visibility(c);
	}

	if (c->isfloating) {
		// XRaiseWindow(display, c->win); // Raise the floating window to the
		// top
		resize(c, c->overview_backup_geom, (ResizeOpts){.interact = 0});
	} else if (c->isfullscreen || c->ismaximizescreen) {
		if (want_restore_fullscreen(c) && c->ismaximizescreen) {
			client_set_maximize_screen(c, 1, false);
		} else if (want_restore_fullscreen(c) && c->isfullscreen) {
			client_set_fullscreen(c, 1, false);
		} else {
			client_pending_fullscreen_state(c, 0);
			client_pending_maximized_state(c, 0);
			client_set_fullscreen(c, false, false);
		}
	} else {
		if (c->is_restoring_from_ov) {
			c->is_restoring_from_ov = false;
			resize(c, c->overview_backup_geom, (ResizeOpts){.interact = 0});
		}
	}

	if (c->bw == 0 && !c->isfullscreen) { // Windows created while in overview
										  // mode have no bw record.
		c->bw = c->no_border ? 0 : config.borderpx;
	}

	if (c->isfloating && !c->force_tiled_state) {
		client_set_tiled(c, WLR_EDGE_NONE);
	}

	if (hide_after_restore) {
		c->is_restoring_from_ov = false;
		c->tag_visible = false;
		c->animation.overining = false;
		c->animation.overview_enter_anim_set = false;
		c->animation.running = false;
		c->animation.should_animate = false;
		c->animation.tagining = false;
		c->animation.tagouting = false;
		c->animation.tagouted = false;
		c->animation.action = MOVE;
		c->animainit_geom = c->current = c->pending = c->animation.current =
			c->geom;
		client_update_visibility(c);
	}

	client_sync_layer(c);
}
