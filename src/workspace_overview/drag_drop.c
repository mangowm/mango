#include "mango/manage/drag_drop.h"
#include "mango/workspace_overview/workspace_overview_internal.h"

bool wsov_create_drop_indicator(void) {
	if (!wsov.root)
		return false;

	wsov.drop_fill = mango_scene_rect_create(wsov.root, 1, 1, (float[4]){0});
	if (!wsov.drop_fill)
		return false;
	wsov_set_rect_color(wsov.drop_fill, config.dropcolor);
	wsov_hide_drop_indicator();
	return true;
}

bool wsov_drag_hides_item(struct wsov_cell *cell, Client *c) {
	return wsov.moved && wsov.has_drag_client && c == wsov.drag_client &&
		   cell->tag == wsov.source_tag;
}

bool wsov_drag_hides_group(struct wsov_cell *cell, Client *group_head) {
	if (!wsov.moved || !wsov.has_drag_client || !group_head ||
		cell->tag != wsov.source_tag)
		return false;
	for (Client *cur = group_head; cur; cur = cur->group_next)
		if (cur == wsov.drag_client)
			return true;
	return false;
}

static struct wsov_live_client *wsov_drag_live_client(void) {
	if (!wsov.drag_client)
		return NULL;
	for (int i = 0; i < wsov.cell_count; i++) {
		struct wsov_live_client *live =
			wsov_cell_live_client_for(&wsov.cells[i], wsov.drag_client);
		if (live && live->tree)
			return live;
	}
	return NULL;
}

static struct wsov_state *wsov_state_for_root(struct wlr_scene_tree *root) {
	if (!root)
		return NULL;
	Monitor *m;
	wl_list_for_each(m, &server.monitors, link) {
		struct wsov_state *state = m->workspace_overview;
		if (state && state->root == root)
			return state;
	}
	return NULL;
}

static void wsov_release_bar_item(struct wsov_bar_item *item) {
	if (!item)
		return;
	for (int i = 0; i < item->buffer_count; i++) {
		if (item->buffers[i].buffer)
			wlr_buffer_unlock(item->buffers[i].buffer);
	}
	item->buffer_count = 0;
}

static struct wlr_buffer *
wsov_render_drag_group_bar(Client *c, const struct wlr_box *source_box,
						   int width, int height, int *bar_height) {
	if (!c || !source_box || !bar_height || source_box->width <= 0 ||
		source_box->height <= 0 || width <= 0 || height <= 0 ||
		config.group_bar_height <= 0 || !c->group_bar ||
		!client_wants_group_bar(c))
		return NULL;

	double scale_x = (double)width / source_box->width;
	double scale_y = (double)height / source_box->height;
	double scale = fmin(scale_x, scale_y);
	*bar_height = MANGO_MAX(1, (int)lround(config.group_bar_height * scale));

	struct wlr_box saved = c->animation.current;
	c->animation.current = *source_box;
	client_draw_group_bar(c, (struct ivec2){0});
	c->animation.current = saved;

	struct wlr_buffer *buffer = wsov_create_buffer(width, *bar_height);
	if (!buffer)
		return NULL;
	struct wlr_render_pass *pass =
		wlr_renderer_begin_buffer_pass(server.renderer, buffer, NULL);
	if (!pass) {
		wlr_buffer_drop(buffer);
		return NULL;
	}

	struct wsov_render_resources resources = {0};
	resources.target = buffer;
	wsov_add_rect(pass, (struct wlr_box){0, 0, width, *bar_height},
				  (float[4]){0, 0, 0, 0}, WLR_RENDER_BLEND_MODE_NONE);

	pixman_region32_t clip;
	pixman_region32_init_rect(&clip, 0, 0, width, *bar_height);
	int origin_y = source_box->y - (int32_t)config.group_bar_height;
	for (Client *cur = client_group_head(c); cur; cur = cur->group_next) {
		if (!cur->group_bar || !cur->group_bar->scene->node.enabled)
			continue;
		struct wsov_bar_item item = {0};
		wsov_capture_bar_item(cur->group_bar, &item);
		wsov_render_bar_item_at(pass, &item, &resources, source_box->x,
								origin_y, scale_x, scale_y, &clip);
		wsov_release_bar_item(&item);
	}
	pixman_region32_fini(&clip);

	if (!wlr_render_pass_submit(pass)) {
		wsov_release_textures(&resources);
		wlr_buffer_drop(buffer);
		return NULL;
	}
	wsov_release_textures(&resources);
	return buffer;
}

static void wsov_destroy_drag_group_bar(void) {
	if (wsov.drag_group_bar) {
		wlr_scene_buffer_set_buffer(wsov.drag_group_bar, NULL);
		wlr_scene_node_destroy(&wsov.drag_group_bar->node);
		wsov.drag_group_bar = NULL;
	}
	if (wsov.drag_group_bar_buffer) {
		wlr_buffer_drop(wsov.drag_group_bar_buffer);
		wsov.drag_group_bar_buffer = NULL;
	}
	wsov.drag_group_bar_height = 0;
}

static void wsov_restore_drag_live_tree(void) {
	if (!wsov.drag_tree)
		return;

	struct wsov_live_client *live = wsov_drag_live_client();
	if (live && live->tree && live->tree->node.parent == wsov.drag_tree) {
		struct wsov_cell *cell = wsov_cell_for_tag(wsov.source_tag);
		struct wsov_item *item =
			cell ? wsov_cell_item_for_client(cell, wsov.drag_client) : NULL;
		struct wlr_scene_tree *target = NULL;
		if (cell && item && item->layer < NUM_LAYERS)
			target = cell->live_layer_trees[item->layer];
		if (!target && cell)
			target = cell->live_lower_tree;
		if (target) {
			wlr_scene_node_reparent(&live->tree->node, target);
			wlr_scene_node_set_enabled(&live->tree->node, true);
			for (int i = 0; cell && i < cell->live_surface_count; i++) {
				if (cell->live_surfaces[i]->client == wsov.drag_client)
					cell->live_surfaces[i]->effect_frame_serial = 0;
			}
		}
	}
	wlr_scene_node_destroy(&wsov.drag_tree->node);
	wsov.drag_tree = NULL;
}

void wsov_destroy_drag_live(void) {
	wsov_destroy_drag_group_bar();
	wsov_restore_drag_live_tree();
	wsov.drag_width = 0;
	wsov.drag_height = 0;
	wsov.drag_preview_x = 0;
	wsov.drag_preview_y = 0;
}

static bool wsov_item_accepts_drop(const struct wsov_item *item) {
	if (!item || item->is_snapshot || !item->client ||
		item->client == wsov.drag_client)
		return false;
	Client *c = item->client;
	return ISTILED(c) || c->isfullscreen || c->ismaximizescreen;
}

void wsov_begin_drag_floating(Client *c) {
	if (!c || wsov.drag_floating_changed)
		return;

	wsov.drag_was_floating = c->isfloating;
	wsov.drag_was_drag_to_tile = c->drag_to_tile;
	if (c->isfloating)
		return;

	wsov.drag_was_fullscreen = c->isfullscreen;
	wsov.drag_was_maximizescreen = c->ismaximizescreen;
	if (c->isfullscreen)
		client_set_fullscreen(c, 0, false);
	if (c->ismaximizescreen)
		client_set_maximize_screen(c, 0, false);

	c->drag_to_tile = true;
	exit_scroller_stack(c);
	/*
	 * Do not use client_set_floating() here. It resizes the client to
	 * float_geom, which feeds an unrelated configure to the client while the
	 * overview is dragging a scaled preview.
	 */
	c->isfloating = 1;
	/* Preserve the arrange side effect of client_set_floating(). */
	arrange(c->mon, false, false);
	c->old_stack_inner_per = 0.0f;
	c->old_master_inner_per = 0.0f;
	set_size_per(c->mon, c, false);
	wsov.drag_floating_changed = true;
}

void wsov_restore_drag_floating(void) {
	Client *c = wsov.drag_client;
	if (wsov.drag_floating_changed && c) {
		c->drag_to_tile = wsov.drag_was_drag_to_tile;
		c->isfloating = 0;
	}
	if (c && c->mon) {
		if (wsov.drag_was_maximizescreen)
			client_set_maximize_screen(c, 1, false);
		if (wsov.drag_was_fullscreen)
			client_set_fullscreen(c, 1, false);
	}
	wsov.drag_floating_changed = false;
	wsov.drag_was_floating = false;
	wsov.drag_was_drag_to_tile = false;
	wsov.drag_was_fullscreen = false;
	wsov.drag_was_maximizescreen = false;
}

bool wsov_begin_drag_live(struct wsov_item *item, double cursor_x,
						  double cursor_y) {
	if (!item || !item->client || !wsov.root || !wsov.mon)
		return false;

	wsov_destroy_drag_live();

	struct wsov_camera_view view;
	if (!wsov_get_camera_view(wsov.progress, &view))
		return false;
	wsov_sync_live_projection(&view);

	struct wsov_live_client *live = wsov_drag_live_client();
	if (!live || !live->tree)
		return false;

	struct wsov_cell *source = wsov_cell_for_tag(wsov.source_tag);
	if (!source)
		return false;
	struct wsov_item *source_item =
		wsov_cell_item_for_client(source, item->client);
	if (!source_item)
		return false;

	int cursor_x_local = (int)lround(cursor_x - wsov.mon->m.x);
	int cursor_y_local = (int)lround(cursor_y - wsov.mon->m.y);
	int width;
	int height;
	int x;
	int y;
	/*
	 * The drag path temporarily marks tiled clients as floating before this
	 * function runs. Use the state captured before that conversion so tiled
	 * cards still get the limited preview geometry.
	 */
	bool drag_was_floating = wsov.drag_floating_changed
								 ? wsov.drag_was_floating
								 : source_item->client->isfloating;
	if (drag_was_floating) {
		struct wlr_box source_box = wsov_item_display_box(source, source_item);
		width = MANGO_MAX(1, source_box.width);
		height = MANGO_MAX(1, source_box.height);
		wsov.drag_grab_x = MANGO_MAX(0, MANGO_MIN(width - 1, wsov.drag_grab_x));
		wsov.drag_grab_y =
			MANGO_MAX(0, MANGO_MIN(height - 1, wsov.drag_grab_y));
		x = cursor_x_local - wsov.drag_grab_x;
		y = cursor_y_local - wsov.drag_grab_y;
	} else {
		struct wlr_box source_cell_box = wsov_cell_layout_box(source);
		struct wlr_box source_display_box =
			wsov_item_display_box(source, source_item);
		int preview_max_width = MANGO_MAX(1, source_cell_box.width / 2);
		int preview_max_height = MANGO_MAX(1, source_cell_box.height / 2);
		height = MANGO_MIN(MANGO_MAX(1, source_display_box.height),
						   preview_max_height);
		int source_width = source_item->workspace_geom.width > 0
							   ? source_item->workspace_geom.width
							   : source_item->box.width;
		int source_height = source_item->workspace_geom.height > 0
								? source_item->workspace_geom.height
								: source_item->box.height;
		if (source_width <= 0 || source_height <= 0)
			return false;
		width = MANGO_MAX(
			1, (int)lround((double)height * source_width / source_height));
		if (width > preview_max_width) {
			double preview_scale = (double)preview_max_width / width;
			width = preview_max_width;
			height = MANGO_MAX(1, (int)lround((double)height * preview_scale));
		}
		wsov.drag_grab_x = width / 2;
		wsov.drag_grab_y = height / 2;
		x = cursor_x_local - wsov.drag_grab_x;
		y = cursor_y_local - wsov.drag_grab_y;
	}

	struct wlr_scene_tree *tree = wlr_scene_tree_create(wsov.root);
	if (!tree)
		return false;
	wsov.drag_tree = tree;
	wlr_scene_node_reparent(&live->tree->node, tree);
	wlr_scene_node_set_position(&live->tree->node, 0, 0);
	wlr_scene_node_set_enabled(&live->tree->node, true);
	wlr_scene_node_raise_to_top(&tree->node);

	wsov.drag_group_bar_buffer = wsov_render_drag_group_bar(
		wsov.drag_client, &source_item->workspace_geom, width, height,
		&wsov.drag_group_bar_height);
	if (wsov.drag_group_bar_buffer) {
		wsov.drag_group_bar =
			wlr_scene_buffer_create(tree, wsov.drag_group_bar_buffer);
		if (wsov.drag_group_bar) {
			wlr_scene_buffer_set_filter_mode(wsov.drag_group_bar,
											 WLR_SCALE_FILTER_BILINEAR);
			wlr_scene_buffer_set_dest_size(wsov.drag_group_bar, width,
										   wsov.drag_group_bar_height);
			wlr_scene_node_set_position(&wsov.drag_group_bar->node, x,
										y - wsov.drag_group_bar_height);
			wlr_scene_node_raise_to_top(&wsov.drag_group_bar->node);
		}
	}

	wsov.drag_preview_x = x;
	wsov.drag_preview_y = y;
	wsov.drag_width = width;
	wsov.drag_height = height;
	wsov.moved = true;
	wsov_layout_live_projection();
	return true;
}

bool wsov_position_drag(double x, double y) {
	if (!wsov.drag_tree || !wsov.mon)
		return false;

	Monitor *drop_monitor = monitor_at_point(x, y);
	struct wsov_state *target =
		drop_monitor ? drop_monitor->workspace_overview : NULL;
	if (!target || target == wsov_current ||
		!workspace_overview_is_active_on(drop_monitor))
		target = NULL;

	Monitor *position_monitor = target ? target->mon : wsov.mon;
	struct wlr_scene_tree *root = target ? target->root : wsov.root;
	struct wsov_state *previous_target =
		wsov_state_for_root(wsov.drag_tree->node.parent);
	if (wsov.drag_tree->node.parent != root)
		wlr_scene_node_reparent(&wsov.drag_tree->node, root);
	wlr_scene_node_set_position(&wsov.drag_tree->node, 0, 0);

	wsov.drag_preview_x =
		(int)lround(x - position_monitor->m.x) - wsov.drag_grab_x;
	wsov.drag_preview_y =
		(int)lround(y - position_monitor->m.y) - wsov.drag_grab_y;
	wlr_scene_node_raise_to_top(&wsov.drag_tree->node);
	wsov_layout_live_projection();
	if (target) {
		struct wsov_state *source = wsov_current;
		Client *drag_client = source->drag_client;
		bool drag_was_floating = source->drag_was_floating;
		Client *saved_drag_client = target->drag_client;
		bool saved_drag_was_floating = target->drag_was_floating;
		wsov_hide_drop_indicator();
		target->drag_client = drag_client;
		target->drag_was_floating = drag_was_floating;
		wsov_current = target;
		wsov_update_drop_indicator(x, y);
		target->drag_client = saved_drag_client;
		target->drag_was_floating = saved_drag_was_floating;
		wsov_current = source;
		wlr_scene_node_raise_to_top(&source->drag_tree->node);
		wlr_output_schedule_frame(target->mon->wlr_output);
		return true;
	} else if (previous_target && previous_target != wsov_current) {
		struct wsov_state *source = wsov_current;
		wsov_current = previous_target;
		wsov_hide_drop_indicator();
		wsov_current = source;
	}
	return false;
}

bool wsov_position_drag_on_scene(double x, double y) {
	struct wlr_scene_tree *root = server.layers[LyrSpecialOverlay];
	if (!wsov.drag_tree || !root)
		return false;

	Monitor *m;
	wl_list_for_each(m, &server.monitors, link) {
		struct wsov_state *state = m->workspace_overview;
		if (state == wsov_current || !workspace_overview_is_active_on(m))
			continue;
		struct wsov_state *current = wsov_current;
		wsov_current = state;
		wsov_hide_drop_indicator();
		wsov_current = current;
	}

	if (wsov.drag_tree->node.parent != root)
		wlr_scene_node_reparent(&wsov.drag_tree->node, root);
	wlr_scene_node_set_position(&wsov.drag_tree->node, 0, 0);
	wsov.drag_preview_x = (int)lround(x) - wsov.drag_grab_x;
	wsov.drag_preview_y = (int)lround(y) - wsov.drag_grab_y;
	wlr_scene_node_raise_to_top(&wsov.drag_tree->node);
	wsov_hide_drop_indicator();
	wsov_layout_live_projection();

	if (wsov.mon && wsov.mon->wlr_output)
		wlr_output_schedule_frame(wsov.mon->wlr_output);
	Monitor *drop_monitor = monitor_at_point(x, y);
	if (drop_monitor && drop_monitor->wlr_output)
		wlr_output_schedule_frame(drop_monitor->wlr_output);
	return true;
}

void wsov_cancel_drag(void) {
	bool had_drag =
		wsov.pressed || wsov.moved || wsov.has_drag_client || wsov.drag_tree;
	bool restore_layout = wsov.drag_floating_changed;
	uint32_t return_tag = wsov.drag_return_tag;
	wsov_hide_drop_indicator();
	wsov_restore_drag_floating();
	wsov_destroy_drag_live();
	if (restore_layout && wsov.mon)
		arrange(wsov.mon, false, false);
	wsov.pressed = false;
	wsov.moved = false;
	wsov.has_drag_client = false;
	wsov.drag_scroll_direction = 0;
	wsov.drag_scroll_frame_valid = false;
	wsov.drag_client = NULL;
	wsov.source_tag = 0;
	wsov.drag_return_tag = 0;
	if (had_drag && return_tag) {
		wsov.target_tag = return_tag;
		wsov.camera_tag = return_tag;
	}
	if (wsov.mon && !server.cursor_hidden)
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager, "default");
}

bool wsov_item_is_drop_target(const struct wsov_item *item) {
	return wsov_item_accepts_drop(item);
}

int32_t wsov_cell_tiling_count(const struct wsov_cell *cell) {
	int32_t count = 0;
	if (!cell)
		return 0;
	for (int i = 0; i < cell->item_count; i++) {
		const struct wsov_item *item = &cell->items[i];
		if (wsov_item_accepts_drop(item))
			count++;
	}
	return count;
}

struct wsov_item *wsov_drop_item_at(struct wsov_cell *cell, double x,
									double y) {
	struct wsov_item *hit = wsov_item_at(cell, x, y);
	if (wsov_item_is_drop_target(hit))
		return hit;
	if (!cell || !wsov.mon)
		return NULL;

	struct wsov_item *nearest = NULL;
	double best = 1e30;
	double lx = x - wsov.mon->m.x;
	double ly = y - wsov.mon->m.y;
	for (int i = 0; i < cell->item_count; i++) {
		struct wsov_item *item = &cell->items[i];
		if (!wsov_item_is_drop_target(item))
			continue;
		struct wlr_box box = wsov_item_display_box(cell, item);
		double cx = box.x + box.width / 2.0;
		double cy = box.y + box.height / 2.0;
		double distance = (cx - lx) * (cx - lx) + (cy - ly) * (cy - ly);
		if (distance < best) {
			best = distance;
			nearest = item;
		}
	}
	return nearest;
}

bool wsov_get_drop_target(double x, double y, struct wsov_cell **cell_out,
						  struct wsov_item **item_out, struct wlr_box *zone_out,
						  int32_t *direction_out) {
	struct wsov_cell *cell = wsov_drop_cell_at(x, y);
	if (!cell || !wsov.mon || !wsov.drag_client || wsov.drag_was_floating) {
		return false;
	}

	struct wsov_item *item = wsov_drop_item_at(cell, x, y);
	if (!item)
		return false;

	const Layout *layout = wsov.mon->pertag->ltidxs[cell->tag];
	struct wlr_box item_box = wsov_item_final_display_box(cell, item);
	if (item_box.width <= 0 || item_box.height <= 0)
		return false;
	double rel_x = x - wsov.mon->m.x - item_box.x;
	double rel_y = y - wsov.mon->m.y - item_box.y;
	struct wlr_box zone = {0, 0, item_box.width, item_box.height};
	int32_t direction = UNDIR;
	if (!item->client->isfullscreen && !item->client->ismaximizescreen) {
		direction = client_drop_zone(layout, item->client->ismaster,
									 wsov_cell_tiling_count(cell), rel_x, rel_y,
									 item_box.width, item_box.height, &zone);
	}
	zone.x += item_box.x;
	zone.y += item_box.y;
	item->client->drop_direction = direction;

	if (cell_out)
		*cell_out = cell;
	if (item_out)
		*item_out = item;
	if (zone_out)
		*zone_out = zone;
	if (direction_out)
		*direction_out = direction;
	return true;
}

void wsov_hide_drop_indicator(void) {
	wsov.drop_indicator_visible = false;
	if (wsov.drop_fill)
		wlr_scene_node_set_enabled(&wsov.drop_fill->node, false);
}

void wsov_update_drop_indicator(double x, double y) {
	struct wsov_cell *cell = NULL;
	struct wlr_box zone;
	if (!wsov_get_drop_target(x, y, &cell, NULL, &zone, NULL) ||
		zone.width <= 0 || zone.height <= 0) {
		wsov_hide_drop_indicator();
		return;
	}

	if (cell->tag != wsov.target_tag) {
		wsov.target_tag = cell->tag;
		wsov.camera_tag = cell->tag;
		wsov_refresh_target_selection();
	}

	int32_t width = MANGO_MAX(1, zone.width);
	int32_t height = MANGO_MAX(1, zone.height);
	wsov_place_rect_clipped(wsov.drop_fill, zone.x, zone.y, width, height,
							true);
	if (!wsov.drop_fill)
		return;

	wsov.drop_indicator_visible = true;

	wlr_scene_node_raise_to_top(&wsov.drop_fill->node);
	if (wsov.drag_tree)
		wlr_scene_node_raise_to_top(&wsov.drag_tree->node);
}

void wsov_place_floating(Client *c, struct wsov_cell *cell) {
	if (!c || !cell || !wsov.mon)
		return;
	int width = MANGO_MAX(64, c->float_geom.width > 0 ? c->float_geom.width
													  : c->geom.width);
	int height = MANGO_MAX(64, c->float_geom.height > 0 ? c->float_geom.height
														: c->geom.height);
	struct wlr_box cell_box = wsov_cell_layout_box(cell);
	double scale_x = (double)wsov.mon->m.width /
					 MANGO_MAX(1, cell_box.width - 2 * wsov_border_width());
	double scale_y = (double)wsov.mon->m.height /
					 MANGO_MAX(1, cell_box.height - 2 * wsov_border_width());
	struct wsov_cell *camera_cell = wsov_cell_for_tag(wsov.camera_tag);
	if (!camera_cell)
		camera_cell = cell;
	struct wlr_box camera_box = wsov_cell_layout_box(camera_cell);
	double progress = fmax(0.0, fmin(1.0, wsov.progress));
	double final_viewport_x =
		wsov_scrolls_horizontally() ? wsov.scroll_offset : 0.0;
	double final_viewport_y =
		wsov_scrolls_vertically() ? wsov.scroll_offset : 0.0;
	double viewport_x =
		camera_box.x + wsov_border_width() +
		(final_viewport_x - camera_box.x - wsov_border_width()) * progress;
	double viewport_y =
		camera_box.y + wsov_border_width() +
		(final_viewport_y - camera_box.y - wsov_border_width()) * progress;
	double viewport_w =
		MANGO_MAX(1, camera_box.width - 2 * wsov_border_width());
	double viewport_h =
		MANGO_MAX(1, camera_box.height - 2 * wsov_border_width());
	viewport_w += (wsov.mon->m.width - viewport_w) * progress;
	viewport_h += (wsov.mon->m.height - viewport_h) * progress;
	double camera_scale_x =
		(double)wsov.mon->m.width / MANGO_MAX(1.0, viewport_w);
	double camera_scale_y =
		(double)wsov.mon->m.height / MANGO_MAX(1.0, viewport_h);
	double preview_strip_x =
		viewport_x + (double)wsov.drag_preview_x / camera_scale_x;
	double preview_strip_y =
		viewport_y + (double)wsov.drag_preview_y / camera_scale_y;
	double content_x = preview_strip_x - cell_box.x - wsov_border_width();
	double content_y = preview_strip_y - cell_box.y - wsov_border_width();
	int nx = wsov.mon->m.x + (int)lround(content_x * scale_x);
	int ny = wsov.mon->m.y + (int)lround(content_y * scale_y);
	c->float_geom = (struct wlr_box){nx, ny, width, height};
	resize(c, c->float_geom,
		   (ResizeOpts){.interact = 0, .skip_animation = true});
}

static struct wlr_box wsov_drop_animation_origin(const struct wsov_cell *cell) {
	struct wlr_box origin = {
		.x = wsov.mon->m.x + wsov.drag_preview_x,
		.y = wsov.mon->m.y + wsov.drag_preview_y,
		.width = MANGO_MAX(1, wsov.drag_width),
		.height = MANGO_MAX(1, wsov.drag_height),
	};
	if (!cell || !wsov.mon)
		return origin;

	struct wsov_camera_view view;
	if (!wsov_get_camera_view(wsov.progress, &view) || view.scale_x <= 0.0 ||
		view.scale_y <= 0.0)
		return origin;

	int border = wsov_border_width();
	struct wlr_box cell_box = wsov_cell_layout_box(cell);
	double content_w = MANGO_MAX(1, cell_box.width - 2 * border);
	double content_h = MANGO_MAX(1, cell_box.height - 2 * border);
	double scale_x = (double)wsov.mon->m.width / content_w;
	double scale_y = (double)wsov.mon->m.height / content_h;
	double preview_strip_x = view.x + wsov.drag_preview_x / view.scale_x;
	double preview_strip_y = view.y + wsov.drag_preview_y / view.scale_y;
	double content_x = preview_strip_x - cell_box.x - border;
	double content_y = preview_strip_y - cell_box.y - border;
	origin.x = wsov.mon->m.x + (int)lround(content_x * scale_x);
	origin.y = wsov.mon->m.y + (int)lround(content_y * scale_y);
	origin.width = MANGO_MAX(1, (int)lround(wsov.drag_width * scale_x));
	origin.height = MANGO_MAX(1, (int)lround(wsov.drag_height * scale_y));
	return origin;
}

static void wsov_set_drop_animation_geometry(Client *c, struct wsov_cell *cell,
											 bool use_origin) {
	if (!c || !wsov.mon)
		return;
	struct wlr_box origin = wsov_drop_animation_origin(cell);
	struct wlr_box target = use_origin ? origin : c->geom;
	c->animation.running = false;
	c->animation.should_animate = false;
	c->animation.tagining = false;
	c->animation.tagouting = false;
	c->animation.overining = false;
	c->animation.action = MOVE;
	c->is_pending_open_animation = false;
	c->animation.current = c->current = c->pending = c->animainit_geom =
		c->animation.initial = target;
	wlr_scene_node_set_position(&c->scene->node, target.x, target.y);
}

static void wsov_clear_drag_tracking(struct wsov_state *state) {
	if (!state)
		return;
	state->pressed = false;
	state->moved = false;
	state->has_drag_client = false;
	state->drag_scroll_direction = 0;
	state->drag_scroll_frame_valid = false;
	state->drag_client = NULL;
	state->source_tag = 0;
	state->drag_return_tag = 0;
	state->drag_tree = NULL;
	state->drag_floating_changed = false;
	state->drag_was_floating = false;
	state->drag_was_drag_to_tile = false;
	state->drag_was_fullscreen = false;
	state->drag_was_maximizescreen = false;
}

static bool wsov_finish_drop_on_normal(double x, double y) {
	struct wsov_state *source = wsov_current;
	Client *c = source ? source->drag_client : NULL;
	Monitor *target = monitor_at_point(x, y);
	if (!c || !target || !source || target == source->mon ||
		workspace_overview_is_active_on(target))
		return false;

	bool was_floating = source->drag_was_floating;
	bool was_drag_to_tile = source->drag_was_drag_to_tile;
	bool was_fullscreen = source->drag_was_fullscreen;
	bool was_maximizescreen = source->drag_was_maximizescreen;
	uint32_t affected_tags =
		wsov_client_tags(c) | wsov_tag_bit(source->source_tag);
	wsov_hide_drop_indicator();
	wsov_destroy_drag_live();

	/*
	 * The overview converted the real window into its temporary floating drag
	 * state. Recreate the equivalent normal-mode drag state and let the normal
	 * release path decide tag, geometry, tiling order, focus and monitor
	 * bookkeeping.
	 */
	c->drag_to_tile = was_floating ? was_drag_to_tile : true;
	c->drag_tile_float_backup_geom = c->float_geom;
	wsov_clear_drag_tracking(source);
	c->drag_state_saved = was_fullscreen || was_maximizescreen;
	c->drag_was_fullscreen = was_fullscreen;
	c->drag_was_maximizescreen = was_maximizescreen;
	if (!pointer_begin_move_resize(c, CurMove, x, y, 0)) {
		c->drag_state_saved = false;
		c->drag_was_fullscreen = false;
		c->drag_was_maximizescreen = false;
		c->drag_to_tile = was_drag_to_tile;
		c->isfloating = was_floating;
		arrange(source->mon, false, false);
		return false;
	}

	if (client_drag_card_active(c)) {
		struct wlr_box card = c->drag_card_geom;
		server.grab_offset_x = card.width / 2;
		server.grab_offset_y = card.height / 2;
		card.x = (int32_t)lround(x) - server.grab_offset_x;
		card.y = (int32_t)lround(y) - server.grab_offset_y;
		client_drag_card_update(c, &card);
	}
	/* The pointer already travelled inside wsov, even when the handoff happens
	 * on release without another motion event. */
	uint32_t target_tags = target->tagset[target->seltags];
	if (target_tags)
		c->tags = target_tags;
	server.grab_pointer_x = x - 1.0;
	pointer_end_grab_client(true);
	if (c->wsov_hidden && c->mon && !workspace_overview_is_active_on(c->mon))
		client_update_visibility(c);

	wsov_current = source;
	if (workspace_overview_is_active_on(source->mon) && !source->closing) {
		affected_tags |= wsov_client_tags(c);
		wsov_refresh_workspace_or_rebuild(affected_tags);
	}
	set_selected_monitor(c->mon);
	client_focus(c, (FocusOpts){.lift = true});
	return true;
}

static bool wsov_take_normal_drag_to_monitor(Client *c, double x, double y) {
	if (!c || server.grab_client != c || server.cursor_mode != CurMove ||
		!wsov.mon || !workspace_overview_is_active_on(wsov.mon))
		return false;

	struct wsov_cell *drop_cell = wsov_drop_cell_at(x, y);
	if (!drop_cell)
		return false;

	struct wlr_box card =
		client_drag_card_active(c) ? c->drag_card_geom : c->geom;
	bool was_floating = !c->drag_to_tile;
	struct wlr_box float_backup = c->drag_tile_float_backup_geom;
	Monitor *oldmon = c->mon;
	uint32_t target_tag = drop_cell->tag;
	uint32_t target_bit = wsov_tag_bit(target_tag);
	bool was_fullscreen = c->drag_was_fullscreen;
	bool was_maximizescreen = c->drag_was_maximizescreen;
	if (!oldmon || oldmon == wsov.mon || !target_bit)
		return false;

	client_drag_cancel_wsov_handoff(c);
	if (oldmon->sel == c)
		oldmon->sel = NULL;
	if (oldmon->prevsel == c)
		oldmon->prevsel = NULL;

	c->mon = wsov.mon;
	c->tags = target_bit;
	client_update_oldmonname_record(c, wsov.mon);
	tag_ratio_state_seed_client(c);
	client_reparent_group(c);
	c->wsov_hidden = true;
	client_update_visibility(c);
	c->animation.current = c->animainit_geom = c->current = c->pending =
		c->geom;
	arrange(oldmon, false, false);

	wsov.pressed = true;
	wsov.moved = true;
	wsov.has_drag_client = true;
	wsov.drag_client = c;
	wsov.source_tag = target_tag;
	wsov.target_tag = target_tag;
	wsov.scroll_center_tag = target_tag;
	wsov.camera_tag = target_tag;
	wsov.drag_return_tag = target_tag;
	wsov.drag_start_x = card.x;
	wsov.drag_start_y = card.y;
	wsov.drag_grab_x = card.width / 2;
	wsov.drag_grab_y = card.height / 2;
	wsov.drag_preview_x = card.x - wsov.mon->m.x;
	wsov.drag_preview_y = card.y - wsov.mon->m.y;
	wsov.drag_width = card.width;
	wsov.drag_height = card.height;
	wsov.drag_floating_changed = !was_floating;
	wsov.drag_was_floating = was_floating;
	wsov.drag_was_drag_to_tile = false;
	wsov.drag_was_fullscreen = was_fullscreen;
	wsov.drag_was_maximizescreen = was_maximizescreen;

	wsov_capture_cell_items(drop_cell);
	wsov_position_cell_items(drop_cell);
	set_selected_monitor(wsov.mon);
	wsov_finish_drop(x, y);
	/* Match the normal tiled drop, which restores the pre-drag floating size.
	 */
	if (!was_floating) {
		c->float_geom = float_backup;
		c->float_geom = client_center_geometry(c, c->mon, c->float_geom, 0, 0);
	}
	return true;
}

void workspace_overview_handle_normal_drag_motion(double x, double y) {
	Client *c = server.grab_client;
	if (!c || server.cursor_mode != CurMove)
		return;

	Monitor *drop_monitor = monitor_at_point(x, y);
	bool over_wsov = workspace_overview_is_active_on(drop_monitor);
	if (c->drag_card_tree) {
		struct wlr_scene_tree *root = server.layers[LyrSpecialOverlay];
		if (root && c->drag_card_tree->node.parent != root)
			wlr_scene_node_reparent(&c->drag_card_tree->node, root);
		if (root)
			wlr_scene_node_raise_to_top(&c->drag_card_tree->node);
	}
	Monitor *m;
	wl_list_for_each(m, &server.monitors, link) {
		struct wsov_state *state = m->workspace_overview;
		if (!state || m == drop_monitor || !workspace_overview_is_active_on(m))
			continue;
		struct wsov_state *previous = wsov_current;
		wsov_current = state;
		wsov_hide_drop_indicator();
		wsov_current = previous;
	}
	if (!over_wsov) {
		wsov_clear_drag_scroll_except(NULL);
		return;
	}
	struct wsov_state *scroll_target = drop_monitor->workspace_overview;
	wsov_update_drag_scroll_on(scroll_target, c, x, y);
	wsov_clear_drag_scroll_except(scroll_target);

	struct wsov_state *previous = wsov_enter_state(drop_monitor);
	bool target_changed = wsov_set_target_from_point(x, y);
	Client *saved_drag_client = wsov.drag_client;
	bool saved_drag_was_floating = wsov.drag_was_floating;
	wsov.drag_client = c;
	wsov.drag_was_floating = !c->drag_to_tile;
	if (target_changed)
		wsov_refresh_target_selection();
	wsov_update_drop_indicator(x, y);
	wsov.drag_client = saved_drag_client;
	wsov.drag_was_floating = saved_drag_was_floating;
	wsov_leave_state(previous);
}

bool workspace_overview_handle_normal_drag_release(Client *c, double x,
												   double y) {
	Monitor *m = monitor_at_point(x, y);
	if (!c || !workspace_overview_is_active_on(m))
		return false;

	struct wsov_state *previous = wsov_enter_state(m);
	bool handled = wsov_take_normal_drag_to_monitor(c, x, y);
	wsov_leave_state(previous);
	return handled;
}

static bool wsov_move_drag_live_to_cell(struct wsov_cell *source,
										struct wsov_cell *target, Client *c) {
	if (!source || !target || !c || source == target)
		return false;

	int move_client_count = 0;
	for (int i = 0; i < source->live_client_count; i++) {
		if (source->live_clients[i].client == c)
			move_client_count++;
	}
	int move_surface_count = 0;
	for (int i = 0; i < source->live_surface_count; i++) {
		if (source->live_surfaces[i]->client == c)
			move_surface_count++;
	}
	if (move_client_count <= 0)
		return false;

	int client_capacity = target->live_client_capacity;
	if (target->live_client_count + move_client_count > client_capacity) {
		client_capacity =
			MANGO_MAX(8, client_capacity ? client_capacity * 2 : 8);
		while (target->live_client_count + move_client_count > client_capacity)
			client_capacity *= 2;
		struct wsov_live_client *clients =
			realloc(target->live_clients, client_capacity * sizeof(*clients));
		if (!clients)
			return false;
		target->live_clients = clients;
		target->live_client_capacity = client_capacity;
	}

	int surface_capacity = target->live_surface_capacity;
	if (target->live_surface_count + move_surface_count > surface_capacity) {
		surface_capacity =
			MANGO_MAX(8, surface_capacity ? surface_capacity * 2 : 8);
		while (target->live_surface_count + move_surface_count >
			   surface_capacity)
			surface_capacity *= 2;
		struct wsov_live_surface **surfaces = realloc(
			target->live_surfaces, surface_capacity * sizeof(*surfaces));
		if (!surfaces)
			return false;
		target->live_surfaces = surfaces;
		target->live_surface_capacity = surface_capacity;
	}

	int client_write = 0;
	for (int i = 0; i < source->live_client_count; i++) {
		if (source->live_clients[i].client == c) {
			target->live_clients[target->live_client_count++] =
				source->live_clients[i];
			continue;
		}
		source->live_clients[client_write++] = source->live_clients[i];
	}
	source->live_client_count = client_write;

	int surface_write = 0;
	for (int i = 0; i < source->live_surface_count; i++) {
		struct wsov_live_surface *entry = source->live_surfaces[i];
		if (entry->client != c) {
			source->live_surfaces[surface_write++] = entry;
			continue;
		}
		target->live_surfaces[target->live_surface_count++] = entry;
		entry->cell = target;
	}
	source->live_surface_count = surface_write;
	return true;
}

static bool wsov_transfer_drag_to_monitor(struct wsov_state *source,
										  struct wsov_state *target, double x,
										  double y) {
	if (!source || !target || source == target || !source->drag_client ||
		!target->mon || !target->root ||
		!workspace_overview_is_active_on(target->mon))
		return false;

	wsov_current = target;
	struct wsov_cell *drop_cell = wsov_drop_cell_at(x, y);
	wsov_current = source;
	if (!drop_cell)
		return false;

	Client *c = source->drag_client;
	uint32_t target_tag = drop_cell->tag;
	uint32_t target_bit = wsov_tag_bit(target_tag);
	struct wsov_cell *source_cell = wsov_cell_for_tag(source->source_tag);
	if (!target_bit)
		return false;
	if (!source_cell)
		return false;

	bool live_trees_ready =
		drop_cell->live_lower_tree && drop_cell->live_upper_tree;
	if (!live_trees_ready) {
		wsov_current = target;
		live_trees_ready = wsov_create_cell_live_trees(drop_cell);
		wsov_current = source;
	}
	if (!live_trees_ready ||
		!wsov_move_drag_live_to_cell(source_cell, drop_cell, c))
		return false;

	Monitor *oldmon = c->mon;
	int old_width = c->float_geom.width;
	int old_height = c->float_geom.height;
	bool was_floating = source->drag_was_floating;
	bool drag_floating_changed = source->drag_floating_changed;
	bool was_drag_to_tile = source->drag_was_drag_to_tile;
	bool was_fullscreen = source->drag_was_fullscreen;
	bool was_maximizescreen = source->drag_was_maximizescreen;
	int drag_start_x = source->drag_start_x;
	int drag_start_y = source->drag_start_y;
	int drag_grab_x = source->drag_grab_x;
	int drag_grab_y = source->drag_grab_y;
	int drag_width = source->drag_width;
	int drag_height = source->drag_height;
	struct wlr_scene_tree *drag_tree = source->drag_tree;
	struct wlr_scene_buffer *drag_group_bar = source->drag_group_bar;
	struct wlr_buffer *drag_group_bar_buffer = source->drag_group_bar_buffer;
	int drag_group_bar_height = source->drag_group_bar_height;

	wsov_hide_drop_indicator();
	if (oldmon) {
		if (oldmon->sel == c)
			oldmon->sel = NULL;
		if (oldmon->prevsel == c)
			oldmon->prevsel = NULL;
	}
	int32_t old_x = oldmon ? oldmon->m.x : target->mon->m.x;
	int32_t old_y = oldmon ? oldmon->m.y : target->mon->m.y;
	double scale_x = oldmon && oldmon->m.width > 0
						 ? (double)target->mon->m.width / oldmon->m.width
						 : 1.0;
	double scale_y = oldmon && oldmon->m.height > 0
						 ? (double)target->mon->m.height / oldmon->m.height
						 : 1.0;

	c->mon = target->mon;
	c->tags = target_bit;
	client_update_oldmonname_record(c, target->mon);
	tag_ratio_state_seed_client(c);
	client_reparent_group(c);
	c->geom.x =
		target->mon->m.x + (int32_t)lround((c->geom.x - old_x) * scale_x);
	c->geom.y =
		target->mon->m.y + (int32_t)lround((c->geom.y - old_y) * scale_y);
	c->geom.width = MANGO_MAX(1, (int32_t)lround(c->geom.width * scale_x));
	c->geom.height = MANGO_MAX(1, (int32_t)lround(c->geom.height * scale_y));
	if (was_floating && old_width > 0 && old_height > 0 && oldmon &&
		oldmon->m.width > 0 && oldmon->m.height > 0) {
		c->float_geom.width = (int32_t)lround((double)old_width * scale_x);
		c->float_geom.height = (int32_t)lround((double)old_height * scale_y);
		c->float_geom =
			client_center_geometry(c, target->mon, c->float_geom, 0, 0);
		c->geom = c->float_geom;
		resize(c, c->geom, (ResizeOpts){.interact = 0, .skip_animation = true});
	}
	c->wsov_hidden = true;
	client_update_visibility(c);
	c->animation.current = c->animainit_geom = c->current = c->pending =
		c->geom;

	wsov_current = target;
	wsov_capture_cell_items(drop_cell);
	wsov_position_cell_items(drop_cell);
	wsov_current = source;

	source->pressed = false;
	source->moved = false;
	source->has_drag_client = false;
	source->drag_scroll_direction = 0;
	source->drag_scroll_frame_valid = false;
	source->drag_client = NULL;
	source->source_tag = 0;
	source->drag_return_tag = 0;
	source->drag_tree = NULL;
	source->drag_group_bar = NULL;
	source->drag_group_bar_buffer = NULL;
	source->drag_group_bar_height = 0;
	source->drag_floating_changed = false;
	source->drag_was_floating = false;
	source->drag_was_drag_to_tile = false;
	source->drag_was_fullscreen = false;
	source->drag_was_maximizescreen = false;
	if (oldmon)
		arrange(oldmon, false, false);

	target->pressed = true;
	target->moved = true;
	target->has_drag_client = true;
	target->drag_client = c;
	target->source_tag = target_tag;
	target->target_tag = target_tag;
	target->scroll_center_tag = target_tag;
	target->camera_tag = target_tag;
	target->drag_return_tag = target_tag;
	target->drag_start_x = drag_start_x;
	target->drag_start_y = drag_start_y;
	target->drag_grab_x = drag_grab_x;
	target->drag_grab_y = drag_grab_y;
	target->drag_preview_x = (int)lround(x) - target->mon->m.x - drag_grab_x;
	target->drag_preview_y = (int)lround(y) - target->mon->m.y - drag_grab_y;
	target->drag_width = drag_width;
	target->drag_height = drag_height;
	target->drag_tree = drag_tree;
	target->drag_group_bar = drag_group_bar;
	target->drag_group_bar_buffer = drag_group_bar_buffer;
	target->drag_group_bar_height = drag_group_bar_height;
	target->drag_floating_changed = drag_floating_changed;
	target->drag_was_floating = was_floating;
	target->drag_was_drag_to_tile = was_drag_to_tile;
	target->drag_was_fullscreen = was_fullscreen;
	target->drag_was_maximizescreen = was_maximizescreen;
	if (target->drag_tree) {
		wlr_scene_node_reparent(&target->drag_tree->node, target->root);
		wlr_scene_node_set_position(&target->drag_tree->node, 0, 0);
		wlr_scene_node_raise_to_top(&target->drag_tree->node);
	}

	set_selected_monitor(target->mon);
	Monitor *m = target->mon;
	if ((m->tagset[m->seltags] & target_bit) == 0) {
		m->seltags ^= 1;
		m->tagset[m->seltags] = target_bit;
	} else {
		m->tagset[m->seltags] = target_bit;
	}
	if (m->pertag->curtag != target_tag) {
		m->pertag->prevtag = m->pertag->curtag;
		m->pertag->curtag = target_tag;
	}
	wsov_current = target;
	return true;
}

void wsov_finish_drop(double x, double y) {
	Client *c = wsov.drag_client;
	struct wsov_cell *target = wsov_drop_cell_at(x, y);
	Monitor *drop_monitor = monitor_at_point(x, y);
	struct wsov_state *source = wsov_current;
	if (c && drop_monitor && source && drop_monitor != source->mon &&
		!workspace_overview_is_active_on(drop_monitor)) {
		wsov_finish_drop_on_normal(x, y);
		return;
	}
	bool cross_monitor_drop = false;
	if (c && drop_monitor && source && drop_monitor != source->mon) {
		struct wsov_state *destination = drop_monitor->workspace_overview;
		if (destination &&
			wsov_transfer_drag_to_monitor(source, destination, x, y)) {
			c = wsov.drag_client;
			target = wsov_cell_for_tag(wsov.target_tag);
			cross_monitor_drop = true;
		}
	}
	if (!c || !target || !wsov_client_eligible(c)) {
		uint32_t tags = wsov_client_tags(c) | wsov_tag_bit(wsov.source_tag);
		wsov_cancel_drag();
		wsov_refresh_workspace_or_rebuild(tags);
		return;
	}

	struct wsov_item *over = NULL;
	wsov_get_drop_target(x, y, &target, &over, NULL, NULL);
	bool was_floating = wsov.drag_was_floating;

	uint32_t source_bit = wsov_tag_bit(wsov.source_tag);
	uint32_t target_tag = target->tag;
	uint32_t target_bit = wsov_tag_bit(target_tag);
	uint32_t old_tags = c->isglobal ? 0 : c->tags;
	uint32_t mods = keyboard_hard_modifiers();
	Client *over_client = over ? over->client : NULL;

	if (!c->isglobal && target_tag != wsov.source_tag) {
		if (mods & WLR_MODIFIER_CTRL)
			c->tags = target_bit;
		else if (mods & WLR_MODIFIER_SHIFT)
			c->tags |= target_bit;
		else
			c->tags = (c->tags & ~source_bit) | target_bit;
		c->tags &= TAGMASK;
		if (!c->tags)
			c->tags = target_bit;
		if (old_tags != c->tags)
			client_reparent_group(c);
	}

	/*
	 * Arrange the target view while the dragged client is still floating, then
	 * restore it immediately before the explicit drop placement.
	 */
	if (!cross_monitor_drop)
		client_view_on_monitor(&(Arg){.ui = target_bit}, false, wsov.mon,
							   false);
	wsov_restore_drag_floating();
	if (over_client &&
		(over_client->isfullscreen || over_client->ismaximizescreen)) {
		if (over_client->isfullscreen)
			client_set_fullscreen(over_client, 0, false);
		if (over_client->ismaximizescreen)
			client_set_maximize_screen(over_client, 0, false);
		over_client->drop_direction = UNDIR;
	}
	if (over_client)
		client_drag_place_tile_on(c, over_client);
	if (was_floating) {
		struct wsov_cell *current_target = wsov_cell_for_tag(target_tag);
		if (current_target)
			wsov_place_floating(c, current_target);
	}

	wsov_set_drop_animation_geometry(c, wsov_cell_for_tag(target_tag),
									 !was_floating);
	client_focus(c, (FocusOpts){.lift = true});
	arrange(wsov.mon, false, false);
	wsov_destroy_drag_live();

	wsov_hide_drop_indicator();
	wsov.pressed = false;
	wsov.moved = false;
	wsov.has_drag_client = false;
	wsov.drag_scroll_direction = 0;
	wsov.drag_scroll_frame_valid = false;
	wsov.source_tag = 0;
	wsov.target_tag = target_tag;
	wsov.scroll_center_tag = target_tag;
	wsov.camera_tag = target_tag;
	wsov_animate_scroll_to_target();
	wsov.drag_return_tag = 0;
	if (!server.cursor_hidden)
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager, "default");
	uint32_t affected_tags = source_bit | target_bit;
	if (c->isglobal)
		affected_tags |= TAGMASK;
	else
		affected_tags |= old_tags | c->tags;
	if (!cross_monitor_drop)
		wsov.drag_client = NULL;
	wsov_refresh_workspace_or_rebuild(affected_tags);
	if (cross_monitor_drop)
		wsov.drag_client = NULL;
}
