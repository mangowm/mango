#include "mango/workspace_overview/workspace_overview_internal.h"

bool wsov_create_drop_indicator(void) {
	if (!wsov.root)
		return false;

	wsov.drop_fill = wlr_scene_rect_create(wsov.root, 1, 1, (float[4]){0});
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
	if (source_item->client->isfloating) {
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

	wsov.drag_preview_x = x;
	wsov.drag_preview_y = y;
	wsov.drag_width = width;
	wsov.drag_height = height;
	wsov.moved = true;
	wsov_layout_live_projection();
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

void wsov_finish_drop(double x, double y) {
	Client *c = wsov.drag_client;
	struct wsov_cell *target = wsov_drop_cell_at(x, y);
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
	client_view_on_monitor(&(Arg){.ui = target_bit}, false, wsov.mon, false);
	wsov_restore_drag_floating();
	clear_fullscreen_for_incoming_tiled_client(c);
	if (over_client &&
		(over_client->isfullscreen || over_client->ismaximizescreen)) {
		if (over_client->isfullscreen)
			client_set_fullscreen(over_client, 0, false);
		if (over_client->ismaximizescreen)
			client_set_maximize_screen(over_client, 0, false);
		over_client->drop_direction = UNDIR;
	}
	if (over_client)
		pointer_place_drag_tile_on(c, over_client);
	if (was_floating) {
		struct wsov_cell *current_target = wsov_cell_for_tag(target_tag);
		if (current_target)
			wsov_place_floating(c, current_target);
	}

	wsov_set_drop_animation_geometry(c, wsov_cell_for_tag(target_tag),
									 !was_floating);
	client_focus(c, 1);
	arrange(wsov.mon, false, false);
	wsov_destroy_drag_live();

	wsov_hide_drop_indicator();
	wsov.pressed = false;
	wsov.moved = false;
	wsov.has_drag_client = false;
	wsov.drag_scroll_direction = 0;
	wsov.drag_scroll_frame_valid = false;
	wsov.drag_client = NULL;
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
	wsov_refresh_workspace_or_rebuild(affected_tags);
}
