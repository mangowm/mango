#include "mango/input/seat.h"
#include "mango/overview/overview.h"
#include "mango/workspace_overview/workspace_overview_internal.h"

struct wsov_state *wsov_current;

struct wsov_state *wsov_enter_state(Monitor *m) {
	struct wsov_state *previous = wsov_current;
	wsov_current = m ? m->workspace_overview : NULL;
	return previous;
}

void wsov_leave_state(struct wsov_state *previous) {
	if (previous &&
		(!previous->mon || previous->mon->workspace_overview != previous))
		previous = NULL;
	wsov_current = previous;
}

bool wsov_is_active(void) {
	return wsov_current && workspace_overview_is_active_on(wsov_current->mon);
}

struct wsov_state *wsov_pressed_state(void) {
	Monitor *m;
	wl_list_for_each(m, &server.monitors, link) {
		struct wsov_state *state = m->workspace_overview;
		if (state && state->root && state->pressed)
			return state;
	}
	return NULL;
}

struct wsov_state *wsov_pointer_state(double x, double y) {
	struct wsov_state *pressed = wsov_pressed_state();
	if (pressed)
		return pressed;

	Monitor *m = monitor_at_point(x, y);
	return m ? m->workspace_overview : NULL;
}

static void wsov_destroy_state(void *data) {
	struct wsov_state *state = data;
	if (!state)
		return;
	state->destroy_idle = NULL;
	if (wsov_current == state)
		wsov_current = NULL;
	free(state);
}

#ifdef MANGO_WORKSPACE_OVERVIEW_SCENEFX

struct wsov_background_effects {
	struct wlr_scene_blur *blur;
};

struct wsov_background_effects *
wsov_background_effects_create(struct wlr_scene_tree *parent, int width,
							   int height) {
	if (!parent || !config.blur)
		return NULL;

	struct wsov_background_effects *effects = calloc(1, sizeof(*effects));
	if (!effects)
		return NULL;
	effects->blur = wlr_scene_blur_create(parent, width, height);
	if (!effects->blur) {
		free(effects);
		return NULL;
	}

	/*
	 * The wsov background is always directly above the wallpaper backdrop, so
	 * it can always use the optimized blur cache.
	 */
	wlr_scene_blur_set_should_only_blur_bottom_layer(effects->blur, true);
	wlr_scene_blur_set_strength(effects->blur, 1.0f);
	wlr_scene_blur_set_alpha(effects->blur, 1.0f);
	return effects;
}

void wsov_background_effects_update(struct wsov_background_effects *effects,
									int width, int height) {
	if (effects && effects->blur)
		wlr_scene_blur_set_size(effects->blur, width, height);
}

void wsov_background_effects_destroy(struct wsov_background_effects *effects) {
	if (!effects)
		return;
	if (effects->blur)
		wlr_scene_node_destroy(&effects->blur->node);
	free(effects);
}

#else

struct wsov_background_effects *
wsov_background_effects_create(struct wlr_scene_tree *parent, int width,
							   int height) {
	(void)parent;
	(void)width;
	(void)height;
	return NULL;
}

void wsov_background_effects_update(struct wsov_background_effects *effects,
									int width, int height) {
	(void)effects;
	(void)width;
	(void)height;
}

void wsov_background_effects_destroy(struct wsov_background_effects *effects) {
	(void)effects;
}

#endif

void wsov_flush_rebuild(void *data) {
	struct wsov_state *state = data;
	if (!state)
		return;
	struct wsov_state *previous = wsov_current;
	wsov_current = state;
	wsov.rebuild_idle = NULL;
	if (!workspace_overview_is_active_on(wsov.mon) || wsov.closing) {
		wsov_leave_state(previous);
		return;
	}
	wsov_rebuild();
	wsov_leave_state(previous);
}

void wsov_schedule_rebuild(void) {
	if (wsov.rebuild_idle)
		return;
	wsov.rebuild_idle = wl_event_loop_add_idle(
		server.event_loop, wsov_flush_rebuild, wsov_current);
	if (!wsov.rebuild_idle)
		wsov_rebuild();
}

void wsov_cancel_scheduled_rebuild(void) {
	if (!wsov.rebuild_idle)
		return;
	wl_event_source_remove(wsov.rebuild_idle);
	wsov.rebuild_idle = NULL;
}

void wsov_hide_clients(bool hidden) {
	Client *c;
	wl_list_for_each(c, &server.clients, link) {
		if (c->mon != wsov.mon || client_is_unmanaged(c))
			continue;
		c->wsov_hidden = hidden;
		client_update_visibility(c);
	}
}

void wsov_start_animation(bool closing, double target) {
	if (!config.animations) {
		wsov.closing = closing;
		wsov.layout_animating = false;
		wsov.animating = false;
		wsov.animation_to = target;
		wsov.progress = target;
		wsov_apply_camera(target);
		if (closing)
			wsov_finalize_close(wsov.close_tag);
		else
			wsov_detach_frame_listener();
		return;
	}

	wsov.animation_from = fmax(0.0, fmin(1.0, wsov.progress));
	wsov.animation_to = fmax(0.0, fmin(1.0, target));
	wsov.closing = closing;
	wsov.animating = true;
	clock_gettime(CLOCK_MONOTONIC, &wsov.animation_start);
	wsov_attach_frame_listener();
	wlr_output_schedule_frame(wsov.mon->wlr_output);
}

void wsov_resume_open_animation(void) {
	if (!wsov_is_active() || !wsov.closing)
		return;

	wsov.target_tag = wsov.camera_tag;
	wsov.close_tag = 0;
	wsov.close_client = NULL;
	wsov.close_focus_explicit = false;
	wsov.layers_dirty = true;
	wsov_set_borders_enabled(true);
	wsov_update_styles();
	wsov_rebuild_live_projection();
	wsov_render_tags(wsov_tag_bit(wsov.target_tag));
	wsov_start_animation(false, 1.0);
}

void wsov_close(uint32_t focus_tag, Client *focus_client) {
	if (!wsov_is_active() || wsov.closing)
		return;
	bool pointer_close = wsov.pressed;
	uint32_t previous_target = wsov.target_tag;
	wsov_cancel_scheduled_render();
	wsov_cancel_drag();
	wsov.scroll_animating = false;
	wsov.close_client = focus_client;
	wsov.close_focus_explicit = pointer_close;
	if (!config.animations) {
		wsov_finalize_close(focus_tag);
		return;
	}

	wsov_set_dim_enabled(false);
	wsov_set_borders_enabled(false);
	wsov.closing = true;
	wsov.layers_dirty = false;
	/* Keep the live projection through the close animation so surface effects
	 * continue to scale with the workspace. wsov_destroy_cells() removes them
	 * only after the animation reaches its final frame. */
	wsov.close_tag = focus_tag;
	uint32_t camera_tag = focus_tag ? focus_tag : wsov_active_camera_tag();
	if (!camera_tag || !wsov_cell_for_tag(camera_tag))
		camera_tag = previous_target;
	wsov.camera_tag = camera_tag;
	wsov_apply_camera(wsov.progress);
	wsov_start_animation(true, 0.0);
}

void wsov_finish_client_geometry(Client *c) {
	if (!c || !c->scene)
		return;

	if (c->animation.running && c->animation.action == MOVE) {
		wlr_scene_node_set_position(&c->scene->node, c->animation.current.x,
									c->animation.current.y);
		c->need_output_flush = true;
		return;
	}
	client_set_finish_geometry(c);
}

static void wsov_detach_foreign_drag_trees(struct wsov_state *state) {
	if (!state || !state->root)
		return;

	Monitor *m;
	wl_list_for_each(m, &server.monitors, link) {
		struct wsov_state *owner = m->workspace_overview;
		if (!owner || owner == state || !owner->root || !owner->drag_tree ||
			owner->drag_tree->node.parent != state->root)
			continue;

		wlr_scene_node_reparent(&owner->drag_tree->node, owner->root);
		wlr_scene_node_set_position(&owner->drag_tree->node, 0, 0);
		wlr_scene_node_raise_to_top(&owner->drag_tree->node);
	}
}

void wsov_finalize_close(uint32_t focus_tag) {
	if (!wsov_is_active())
		return;

	struct wsov_state *state = wsov_current;
	Monitor *m = wsov.mon;
	Client *focus_client = wsov.close_client;
	bool focus_explicit = wsov.close_focus_explicit;
	wsov_cancel_scheduled_rebuild();
	wsov_cancel_drag();
	wsov_detach_foreign_drag_trees(state);
	wsov.closing = true;

	wsov_detach_frame_listener();
	mango_overview_input_barrier_begin(m);
	if (!server.exclusive_focus)
		mango_seat_keyboard_notify_clear_focus(server.seat);
	wsov_destroy_cells();
	wsov_restore_direct_layers();
	wsov_destroy_layer_fadeouts();
	if (wsov.direct_layer_tree)
		wlr_scene_node_destroy(&wsov.direct_layer_tree->node);
	wsov_background_effects_destroy(wsov.background_effects);
	if (wsov.root)
		wlr_scene_node_destroy(&wsov.root->node);
	wsov.root = NULL;
	wsov.background = NULL;
	wsov.background_effects = NULL;
	wsov.direct_layer_tree = NULL;
	wsov.direct_top_tree = NULL;
	wsov.direct_overlay_tree = NULL;
	wsov.direct_fadeout_tree = NULL;

	if (focus_tag) {
		client_view_on_monitor(&(Arg){.ui = wsov_tag_bit(focus_tag)}, false, m,
							   false);
	} else {
		arrange(m, false, false);
	}

	/* Arrange the destination view while windows are still hidden. Only then
	 * reveal the scene, avoiding a one-frame flash of every workspace. */
	Client *c;
	wl_list_for_each(c, &server.clients, link) {
		if (c->mon == m && !client_is_unmanaged(c))
			wsov_finish_client_geometry(c);
	}
	wsov_hide_clients(false);
	Client *fadeout;
	wl_list_for_each(fadeout, &server.fadeout_clients, fadeout_link) {
		if (fadeout->mon == m && fadeout->scene) {
			wlr_scene_node_set_enabled(&fadeout->scene->node, true);
		}
	}
	if (m->workspace_overview == state)
		m->workspace_overview = NULL;
	if (wsov_current == state)
		wsov_current = NULL;
	state->destroy_idle =
		wl_event_loop_add_idle(server.event_loop, wsov_destroy_state, state);
	pointer_cursor_activity();

	if (!focus_explicit && !focus_client)
		focus_client = client_focus_top(m);
	/* Release the input barrier immediately before focusing the destination. */
	m->is_ws_overview = false;
	mango_overview_input_barrier_end(m);
	client_focus(focus_client, (FocusOpts){.lift = true});
	/* Opening the overview cleared the keyboard focus, so client_focus() can no
	 * longer see that an exclusive layer owned it. Restore the layer after the
	 * client focus state has been updated to keep exclusive focus
	 * authoritative.
	 */
	reset_exclusive_layers_focus(m);
	pointer_process_motion(0, NULL, 0, 0, 0, 0);
	wlr_output_schedule_frame(m->wlr_output);
}

bool workspace_overview_is_active(void) {
	Monitor *m;
	wl_list_for_each(m, &server.monitors, link) {
		if (m->is_ws_overview && m->workspace_overview &&
			m->workspace_overview->root)
			return true;
	}
	return false;
}

bool workspace_overview_is_active_on(const Monitor *m) {
	return m && m->is_ws_overview && m->workspace_overview &&
		   m->workspace_overview->root;
}

bool workspace_overview_is_closing_on(const Monitor *m) {
	return m && m->workspace_overview && m->workspace_overview->closing;
}

bool workspace_overview_is_capturing_layout_on(const Monitor *m) {
	return m && m->workspace_overview &&
		   m->workspace_overview->capturing_layout;
}

bool workspace_overview_pointer_is_pressed(void) {
	return wsov_pressed_state() != NULL;
}

void wsov_update_root_geometry(Monitor *m) {
	if (!wsov.root || !m)
		return;
	wlr_scene_node_set_position(&wsov.root->node, m->m.x, m->m.y);
	wsov_background_effects_update(wsov.background_effects, m->m.width,
								   m->m.height);
	if (wsov.background) {
		wlr_scene_rect_set_size(wsov.background, m->m.width, m->m.height);
		const float *color = wsov.background_effects ||
									 config.workspace_overview_place_within_backdrop
								 ? (float[4]){0.0f, 0.0f, 0.0f, 0.0f}
								 : config.rootcolor;
		wlr_scene_rect_set_color(wsov.background, color);
	}
}

bool wsov_open(Monitor *m, WorkspaceOverviewLayout layout) {
	if (!m || m->workspace_overview || m->isoverview)
		return false;

	struct wsov_state *state = calloc(1, sizeof(*state));
	if (!state)
		return false;
	m->workspace_overview = state;
	struct wsov_state *previous = wsov_enter_state(m);
	wsov.mon = m;
	wsov.layout = layout;
	if (m->workspace_overview_scope == OCCUPIED_WORKSPACE &&
		config.workspace_overview_occupied_keep_seen_tags) {
		for (int tag = 1; tag <= config.tag_num; tag++) {
			if (wsov_tag_has_normal_client((uint32_t)tag))
				wsov.retained_tags |= wsov_tag_bit((uint32_t)tag);
		}
		wsov.retained_tags |= wsov_tag_bit(get_mon_curtag(m));
	}
	int count = 0;
	wsov_collect_workspace_tags(m, &count);
	if (count <= 0) {
		m->workspace_overview = NULL;
		free(state);
		wsov_leave_state(previous);
		return false;
	}

	wsov.root = wlr_scene_tree_create(server.layers[LyrSpecialOverlay]);
	if (!wsov.root) {
		m->workspace_overview = NULL;
		free(state);
		wsov_leave_state(previous);
		return false;
	}
	m->is_ws_overview = true;
	/*
	 * Establish the input barrier before the overview scene can expose any
	 * client surface. Active pointer locks are released as well: a cleared
	 * pointer focus alone is not enough for games which retain a locked cursor.
	 */
	mango_overview_input_barrier_begin(m);
	if (!server.exclusive_focus)
		mango_seat_keyboard_notify_clear_focus(server.seat);
	wsov.direct_layer_tree =
		wlr_scene_tree_create(server.layers[LyrSpecialOverlay]);
	if (wsov.direct_layer_tree) {
		wsov.direct_top_tree = wlr_scene_tree_create(wsov.direct_layer_tree);
		wsov.direct_overlay_tree =
			wlr_scene_tree_create(wsov.direct_layer_tree);
		wsov.direct_fadeout_tree =
			wlr_scene_tree_create(wsov.direct_layer_tree);
	}
	if (!wsov.direct_layer_tree || !wsov.direct_top_tree ||
		!wsov.direct_overlay_tree || !wsov.direct_fadeout_tree) {
		wsov_finalize_close(0);
		wsov_leave_state(previous);
		return false;
	}
	wsov_sync_direct_layers();
	wsov.background_effects =
		wsov_background_effects_create(wsov.root, m->m.width, m->m.height);
	wsov.background = wlr_scene_rect_create(wsov.root, m->m.width, m->m.height,
											config.rootcolor);
	wsov_update_root_geometry(m);
	if (!wsov_create_drop_indicator()) {
		wsov_finalize_close(0);
		wsov_leave_state(previous);
		return false;
	}
	wsov.animating = config.animations;
	wsov.progress = config.animations ? 0.0 : 1.0;
	wsov.animation_from = 0.0;
	wsov.animation_to = 1.0;
	clock_gettime(CLOCK_MONOTONIC, &wsov.animation_start);

	wsov_hide_clients(true);
	pointer_cursor_activity();
	if (!server.cursor_hidden)
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager, "default");

	if (!wsov_create_cells()) {
		wsov_finalize_close(0);
		wsov_leave_state(previous);
		return false;
	}
	if (wsov.animating || wsov.layout_animating)
		wsov_attach_frame_listener();
	wlr_output_schedule_frame(m->wlr_output);
	wsov_leave_state(previous);
	return true;
}

bool workspace_overview_gesture_begin(Monitor *m, bool closing) {
	if (!m || !m->workspace_overview || !workspace_overview_is_active_on(m))
		return false;

	struct wsov_state *previous = wsov_enter_state(m);
	if (wsov.closing != closing) {
		wsov_leave_state(previous);
		return false;
	}

	/* Take ownership of the transition from the timed animation. The swipe
	 * update path below supplies progress until the gesture is released. */
	wsov.animating = false;
	wsov.animation_from = wsov.progress;
	wsov.animation_to = closing ? 0.0 : 1.0;
	wsov_cancel_scheduled_render();
	wsov_detach_frame_listener();
	wsov_apply_camera(wsov.progress);
	wsov_leave_state(previous);
	return true;
}

void workspace_overview_gesture_set_progress(Monitor *m, double progress) {
	if (!m || !m->workspace_overview || !workspace_overview_is_active_on(m))
		return;

	struct wsov_state *previous = wsov_enter_state(m);
	wsov.animating = false;
	wsov.progress = fmax(0.0, fmin(1.0, progress));
	wsov.animation_from = wsov.progress;
	wsov_cancel_scheduled_render();
	wsov_apply_camera(wsov.progress);
	wlr_output_schedule_frame(m->wlr_output);
	wsov_leave_state(previous);
}

void workspace_overview_gesture_finish(Monitor *m, bool closing) {
	if (!m || !m->workspace_overview || !workspace_overview_is_active_on(m))
		return;

	struct wsov_state *previous = wsov_enter_state(m);
	if (wsov.closing == closing)
		wsov_start_animation(closing, closing ? 0.0 : 1.0);
	wsov_leave_state(previous);
}

void workspace_overview_gesture_cancel(Monitor *m, bool closing) {
	if (!m || !m->workspace_overview || !workspace_overview_is_active_on(m))
		return;

	struct wsov_state *previous = wsov_enter_state(m);
	if (closing) {
		wsov_resume_open_animation();
	} else {
		wsov_close(wsov.target_tag, NULL);
	}
	wsov_leave_state(previous);
}

void wsov_rebuild(void) {
	if (!wsov_is_active())
		return;
	if (wsov.closing)
		return;
	wsov_cancel_scheduled_rebuild();

	wsov_cancel_drag();
	wsov.scroll_animating = false;
	if (!wsov_create_cells()) {
		wsov_finalize_close(0);
		return;
	}
	wlr_output_schedule_frame(wsov.mon->wlr_output);
}

bool wsov_refresh_workspace_tags(uint32_t tags) {
	if (!wsov_is_active() || wsov.closing || !wsov.mon || wsov.cell_count <= 0)
		return false;

	uint32_t current = 0;
	for (int i = 0; i < wsov.cell_count; i++)
		current |= wsov_tag_bit(wsov.cells[i].tag);

	/* Empty workspaces keep their cells in ALL_WORKSPACE mode. Only occupied
	 * mode can remove a cell and thereby change every preview's grid position.
	 */
	if (wsov.mon->workspace_overview_scope == OCCUPIED_WORKSPACE) {
		int expected_count = 0;
		uint32_t expected =
			wsov_collect_workspace_tags(wsov.mon, &expected_count);
		if (expected_count != wsov.cell_count || expected != current)
			return false;
	}

	tags &= current;
	if (!tags)
		return true;

	wsov_sync_monitor_selection();
	for (int i = 0; i < wsov.cell_count; i++) {
		struct wsov_cell *cell = &wsov.cells[i];
		if (!(tags & wsov_tag_bit(cell->tag)))
			continue;
		wsov_capture_cell_items(cell);
		/*
		 * Keep cached strip snapshots for inactive workspaces. They were
		 * captured under their own tag by the layout-change path; replacing
		 * them here would apply the active tag's projection to every cell.
		 */
		if (cell->tag == get_mon_curtag(wsov.mon))
			wsov_capture_cell_bars(cell);
		wsov_position_cell_items(cell);
	}

	wsov_layout_live_projection();
	wsov_render_tags(tags);
	wsov_update_styles_tags(tags);
	if (wsov_refresh_animated_cells()) {
		wsov.client_animating = true;
		wsov_attach_frame_listener();
	}
	wlr_output_schedule_frame(wsov.mon->wlr_output);
	return true;
}

void wsov_refresh_workspace_or_rebuild(uint32_t tags) {
	if (!wsov_refresh_workspace_tags(tags))
		wsov_rebuild();
}

int32_t toggle_workspace_overview(const Arg *arg) {
	Monitor *m = server.selected_monitor;
	if (!m || server.grab_client || m->isoverview)
		return 0;
	if (m->workspace_overview) {
		struct wsov_state *previous = wsov_enter_state(m);
		if (wsov.closing)
			wsov_resume_open_animation();
		else
			wsov_close(wsov.target_tag, NULL);
		wsov_leave_state(previous);
	} else {
		m->workspace_overview_scope =
			arg->i == OCCUPIED_WORKSPACE ? OCCUPIED_WORKSPACE : ALL_WORKSPACE;
		WorkspaceOverviewLayout layout = arg->i2 == WORKSPACE_OVERVIEW_SCROLL
											 ? WORKSPACE_OVERVIEW_SCROLL
											 : WORKSPACE_OVERVIEW_GRID;
		wsov_open(m, layout);
	}
	return 0;
}

int32_t enter_workspace_overview(const Arg *arg) {
	Monitor *m = server.selected_monitor;
	if (!m || server.grab_client || m->isoverview)
		return 0;
	if (m->workspace_overview) {
		struct wsov_state *previous = wsov_enter_state(m);
		wsov_resume_open_animation();
		wsov_leave_state(previous);
	} else {
		m->workspace_overview_scope =
			arg->i == OCCUPIED_WORKSPACE ? OCCUPIED_WORKSPACE : ALL_WORKSPACE;
		WorkspaceOverviewLayout layout = arg->i2 == WORKSPACE_OVERVIEW_SCROLL
											 ? WORKSPACE_OVERVIEW_SCROLL
											 : WORKSPACE_OVERVIEW_GRID;
		wsov_open(m, layout);
	}
	return 0;
}

int32_t leave_workspace_overview(const Arg *arg) {
	Monitor *m = server.selected_monitor;
	if (m && m->workspace_overview) {
		struct wsov_state *previous = wsov_enter_state(m);
		wsov_close(0, NULL);
		wsov_leave_state(previous);
	}
	return 0;
}
