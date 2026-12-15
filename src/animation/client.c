#include "mango/animation/client.h"
#include "mango/animation/common.h"
#include "mango/common/scene_node.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/draw/title-message-bar.h"
#include "mango/input/seat.h"
#include "mango/layout/dwindle.h"
#include "mango/layout/layout.h"
#include "mango/manage/client.h"
#include "mango/manage/drag_drop.h"
#include "mango/manage/misc.h"
#include "mango/manage/monitor.h"
#include "mango/manage/tab.h"
#include "mango/overview/overview.h"
#include "mango/workspace_overview/workspace_overview.h"
#include <math.h>
#include <scenefx/types/wlr_scene.h>
#include <stdint.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/addon.h>
#include <wlr/util/edges.h>
#include <wlr/util/transform.h>
#ifdef XWAYLAND
#include <wlr/xwayland.h>
#endif

struct wayland_scale_data {
	Client *client;
	struct wlr_box view;
	double scale_x;
	double scale_y;
	float output_scale;
	int32_t surface_x;
	int32_t surface_y;
};

struct wayland_scale_surface {
	Client *client;
	struct wlr_surface *surface;
	struct wlr_scene_buffer *buffer;
	struct wlr_fbox input_surface_box;
	int32_t input_width;
	int32_t input_height;
	bool input_scaled;
	struct wl_list link;
	struct wl_listener commit;
	struct wl_listener new_subsurface;
	struct wlr_addon surface_addon;
	wlr_scene_buffer_point_accepts_input_func_t original_point_accepts_input;
};

struct source_box_validation_data {
	const struct wlr_box *clip;
	bool valid;
};

static bool client_update_wayland_clip(Client *c, const struct wlr_box *clip);
static const struct wlr_addon_interface wayland_scale_surface_addon_impl;
static struct wayland_scale_surface *
wayland_scale_surface_add(Client *c, struct wlr_surface *surface);

static struct wayland_scale_surface *
wayland_scale_surface_find(Client *c, struct wlr_surface *surface) {
	if (!c || !surface)
		return NULL;
	struct wlr_addon *addon =
		wlr_addon_find(&surface->addons, c, &wayland_scale_surface_addon_impl);
	if (!addon)
		return NULL;
	struct wayland_scale_surface *state;
	state = wl_container_of(addon, state, surface_addon);
	return state;
}

static bool
wayland_scene_buffer_point_accepts_input(struct wlr_scene_buffer *buffer,
										 double *sx, double *sy) {
	struct wlr_scene_surface *scene_surface =
		wlr_scene_surface_try_from_buffer(buffer);
	if (!scene_surface)
		return false;

	double tx = *sx;
	double ty = *sy;
	MangoSceneNode *node = mango_scene_node_find(&buffer->node);
	Client *c = node && node->type == XDGShell ? node->owner : NULL;
	if (c && c->wayland_scale_active) {
		struct wayland_scale_surface *state =
			wayland_scale_surface_find(c, scene_surface->surface);
		if (state && state->buffer == buffer && state->input_scaled &&
			state->input_width > 0 && state->input_height > 0) {
			tx = state->input_surface_box.x +
				 tx * state->input_surface_box.width / state->input_width;
			ty = state->input_surface_box.y +
				 ty * state->input_surface_box.height / state->input_height;
			*sx = tx;
			*sy = ty;
			return wlr_surface_point_accepts_input(scene_surface->surface, tx,
												   ty);
		}
	}
	tx += scene_surface->WLR_PRIVATE.clip.x;
	ty += scene_surface->WLR_PRIVATE.clip.y;

	*sx = tx;
	*sy = ty;
	return wlr_surface_point_accepts_input(scene_surface->surface, tx, ty);
}

static int32_t wayland_scaled_edge(double offset, double scale) {
	return (int32_t)round(offset * scale);
}

static double wayland_source_overhang(const struct wlr_fbox *src,
									  const struct wlr_buffer *buffer) {
	if (!src || !buffer)
		return 0.0;

	double max_x = -src->x;
	double max_y = -src->y;
	max_x = fmax(max_x, src->x + src->width - buffer->width);
	max_y = fmax(max_y, src->y + src->height - buffer->height);
	return fmax(max_x, max_y);
}

static int32_t wayland_device_length(int32_t length, int32_t offset,
									 float scale) {
	return (int32_t)roundf((float)(offset + length) * scale) -
		   (int32_t)roundf((float)offset * scale);
}

static bool wayland_buffer_is_device_aligned(
	const struct wlr_scene_buffer *buffer, struct wayland_scale_data *scale,
	const struct wlr_box *visible, const struct wlr_box *scaled) {
	if (!buffer || !buffer->buffer || !scale || !visible || !scale->client ||
		!scaled || !scale->client->mon || visible->width <= 0 ||
		visible->height <= 0 || !wlr_box_equal(visible, scaled) ||
		scale->output_scale <= 0.f) {
		return false;
	}

	int32_t offset_x = scale->surface_x + visible->x - scale->client->mon->m.x;
	int32_t offset_y = scale->surface_y + visible->y - scale->client->mon->m.y;
	int32_t device_w =
		wayland_device_length(visible->width, offset_x, scale->output_scale);
	int32_t device_h =
		wayland_device_length(visible->height, offset_y, scale->output_scale);
	bool swapped = buffer->transform == WL_OUTPUT_TRANSFORM_90 ||
				   buffer->transform == WL_OUTPUT_TRANSFORM_270 ||
				   buffer->transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 ||
				   buffer->transform == WL_OUTPUT_TRANSFORM_FLIPPED_270;
	int32_t expected_w = swapped ? device_h : device_w;
	int32_t expected_h = swapped ? device_w : device_h;
	return abs(expected_w - buffer->buffer->width) <= 2 &&
		   abs(expected_h - buffer->buffer->height) <= 2;
}

static int32_t client_open_animation_type(const Client *c) {
	return c->animation_type_open != ANIM_TYPE_UNSET
			   ? c->animation_type_open
			   : config.animation_type_open;
}

static int32_t client_close_animation_type(const Client *c) {
	return c->animation_type_close != ANIM_TYPE_UNSET
			   ? c->animation_type_close
			   : config.animation_type_close;
}

static bool client_no_radius_active(const Client *c) {
	if (!c || !c->mon)
		return false;

	if (c->isfullscreen ||
		(config.no_radius_when_single && c->mon->visible_tiling_clients == 1))
		return true;

	return config.monocle_no_radius && ISFAKETILED(c) && !c->mon->isoverview &&
		   is_monocle_layout(c->mon);
}

bool client_animations_enabled(const Client *c) {
	if (c && c->no_animation)
		return false;
	if (config.animations)
		return true;
	return client_gesture_driven(c);
}

bool client_is_ignore_output_clip(Client *c) {
	return c == server.grab_client ||
		   (!ISSCROLLTILED(c) && !c->animation.tagining &&
			!c->animation.tagouting);
}

struct ivec2 compute_edge_offsets(Client *c) {
	struct ivec2 offsets = {0};
	if (client_is_ignore_output_clip(c))
		return offsets;

	struct wlr_box cur = c->animation.current;
	offsets.width =
		GEZERO(cur.x + cur.width - c->mon->m.x - c->mon->m.width); // right
	offsets.height =
		GEZERO(cur.y + cur.height - c->mon->m.y - c->mon->m.height); // bottom
	offsets.x = GEZERO(c->mon->m.x - cur.x);						 // left
	offsets.y = GEZERO(c->mon->m.y - cur.y);						 // top
	return offsets;
}

void client_actual_size(Client *c, int32_t *width, int32_t *height) {
	*width = c->animation.current.width - 2 * (int32_t)c->bw;
	*height = c->animation.current.height - 2 * (int32_t)c->bw;
}
void set_rect_size(struct wlr_scene_rect *rect, int32_t width, int32_t height) {
	wlr_scene_rect_set_size(rect, GEZERO(width), GEZERO(height));
}
struct fx_corner_radii set_client_corner_location(Client *c) {
	struct fx_corner_radii current_corner_location =
		corner_radii_all(config.border_radius);

	if (client_no_radius_active(c))
		return corner_radii_none();

	if (client_is_ignore_output_clip(c))
		return current_corner_location;

	struct wlr_box target_geom =
		client_animations_enabled(c) ? c->animation.current : c->geom;
	if (target_geom.x + config.border_radius <= c->mon->m.x) {
		current_corner_location.top_left = 0;
		current_corner_location.bottom_left = 0;
	}
	if (target_geom.x + target_geom.width - config.border_radius >=
		c->mon->m.x + c->mon->m.width) {
		current_corner_location.top_right = 0;
		current_corner_location.bottom_right = 0;
	}
	if (target_geom.y + config.border_radius <= c->mon->m.y) {
		current_corner_location.top_left = 0;
		current_corner_location.top_right = 0;
	}
	if (target_geom.y + target_geom.height - config.border_radius >=
		c->mon->m.y + c->mon->m.height) {
		current_corner_location.bottom_left = 0;
		current_corner_location.bottom_right = 0;
	}
	return current_corner_location;
}

bool is_horizontal_stack_layout(Monitor *m) {
	uint32_t tag = get_mon_curtag(m);
	return m->pertag->ltidxs[tag]->id == TILE ||
		   m->pertag->ltidxs[tag]->id == DECK;
}

bool is_horizontal_right_stack_layout(Monitor *m) {
	uint32_t tag = get_mon_curtag(m);
	return m->pertag->ltidxs[tag]->id == RIGHT_TILE;
}

int32_t is_special_animation_rule(Client *c) {
	if (is_scroller_layout(c->mon) && !c->isfloating) {
		return DOWN;
		/* A newly mapped client is not counted until monitor state is
		 * refreshed. When no other tiled client is visible, zero still means
		 * this opening client will be the sole tiled window. Requiring exactly
		 * one selects the generic direction and causes the first frame to start
		 * from the side. */
	} else if (c->mon->visible_tiling_clients <= 1 && !c->isfloating) {
		return DOWN;
	} else if (c->mon->visible_tiling_clients == 2 && !c->isfloating &&
			   !config.new_is_master && is_horizontal_stack_layout(c->mon)) {
		return RIGHT;
	} else if (!c->isfloating && config.new_is_master &&
			   is_horizontal_stack_layout(c->mon)) {
		return LEFT;
	} else if (c->mon->visible_tiling_clients == 2 && !c->isfloating &&
			   !config.new_is_master &&
			   is_horizontal_right_stack_layout(c->mon)) {
		return LEFT;
	} else if (!c->isfloating && config.new_is_master &&
			   is_horizontal_right_stack_layout(c->mon)) {
		return RIGHT;
	} else {
		return UNDIR;
	}
}

void set_overview_enter_animation(Client *c) {
	if (client_gesture_driven(c)) {
		struct wlr_box start = c->overview_backup_geom;
		if (start.width <= 0 || start.height <= 0)
			start = c->animation.current;
		c->animainit_geom = start;
		return;
	}

	struct wlr_box geo = c->geom;
	c->animainit_geom.width = geo.width * 1.2;
	c->animainit_geom.height = geo.height * 1.2;
	c->animainit_geom.x = geo.x + (geo.width - c->animainit_geom.width) / 2;
	c->animainit_geom.y = geo.y + (geo.height - c->animainit_geom.height) / 2;
}

void set_client_open_animation(Client *c, struct wlr_box geo) {
	int32_t slide_direction;
	int32_t horizontal, horizontal_value;
	int32_t vertical, vertical_value;
	int32_t special_direction;
	int32_t center_x, center_y;
	int32_t type = client_open_animation_type(c);

	if (type == ANIM_TYPE_NONE || c->animation.duration == 0) {
		c->animainit_geom = geo;
		return;
	} else if (type == ANIM_TYPE_FADE) {
		c->animainit_geom.width = geo.width;
		c->animainit_geom.height = geo.height;
		c->animainit_geom.x = geo.x;
		c->animainit_geom.y = geo.y;
		return;
	} else if (type == ANIM_TYPE_ZOOM) {
		c->animainit_geom.width = geo.width * config.zoom_initial_ratio;
		c->animainit_geom.height = geo.height * config.zoom_initial_ratio;
		c->animainit_geom.x = geo.x + (geo.width - c->animainit_geom.width) / 2;
		c->animainit_geom.y =
			geo.y + (geo.height - c->animainit_geom.height) / 2;
		return;
	} else {
		special_direction = is_special_animation_rule(c);
		center_x = c->geom.x + c->geom.width / 2;
		center_y = c->geom.y + c->geom.height / 2;
		if (special_direction == UNDIR) {
			horizontal = c->mon->w.x + c->mon->w.width - center_x <
								 center_x - c->mon->w.x
							 ? RIGHT
							 : LEFT;
			horizontal_value = horizontal == LEFT
								   ? center_x - c->mon->w.x
								   : c->mon->w.x + c->mon->w.width - center_x;
			vertical = c->mon->w.y + c->mon->w.height - center_y <
							   center_y - c->mon->w.y
						   ? DOWN
						   : UP;
			vertical_value = vertical == UP
								 ? center_y - c->mon->w.y
								 : c->mon->w.y + c->mon->w.height - center_y;
			slide_direction =
				horizontal_value < vertical_value ? horizontal : vertical;
		} else {
			slide_direction = special_direction;
		}
		c->animainit_geom.width = c->geom.width;
		c->animainit_geom.height = c->geom.height;
		switch (slide_direction) {
		case UP:
			c->animainit_geom.x = c->geom.x;
			c->animainit_geom.y = c->mon->m.y - c->geom.height;
			break;
		case DOWN:
			c->animainit_geom.x = c->geom.x;
			c->animainit_geom.y =
				c->geom.y + c->mon->m.height - (c->geom.y - c->mon->m.y);
			break;
		case LEFT:
			c->animainit_geom.x = c->mon->m.x - c->geom.width;
			c->animainit_geom.y = c->geom.y;
			break;
		case RIGHT:
			c->animainit_geom.x =
				c->geom.x + c->mon->m.width - (c->geom.x - c->mon->m.x);
			c->animainit_geom.y = c->geom.y;
			break;
		default:
			c->animainit_geom.x = c->geom.x;
			c->animainit_geom.y = 0 - c->geom.height;
		}
	}
}

bool client_source_box_clamp(struct wlr_fbox *src, double max_width,
							 double max_height) {
	if (!src || max_width <= 0.0 || max_height <= 0.0) {
		return false;
	}

	/*
	 * Transform math can leave tiny negative coordinates after converting a
	 * clip back to buffer space. scenefx asserts that source boxes are
	 * non-negative, so normalize floating-point noise and keep the box inside
	 * the buffer before handing it to the scene.
	 */
	src->x = fmax(0.0, fmin(src->x, max_width));
	src->y = fmax(0.0, fmin(src->y, max_height));
	src->width = fmax(0.0, fmin(src->width, max_width - src->x));
	src->height = fmax(0.0, fmin(src->height, max_height - src->y));
	return !wlr_fbox_empty(src);
}

bool client_buffer_clamp_source_box(struct wlr_scene_buffer *buffer,
									struct wlr_fbox *src) {
	if (!buffer || !buffer->buffer)
		return false;
	return client_source_box_clamp(src, buffer->buffer->width,
								   buffer->buffer->height);
}

void scene_buffer_apply_effect(struct wlr_scene_buffer *buffer, int32_t sx,
							   int32_t sy, void *data) {
	BufferData *buffer_data = data;

	if (buffer_data->should_scale && buffer_data->height_scale < 1 &&
		buffer_data->width_scale < 1)
		buffer_data->should_scale = false;

	if (buffer_data->should_scale && buffer_data->height_scale == 1 &&
		buffer_data->width_scale < 1)
		buffer_data->should_scale = false;

	if (buffer_data->should_scale && buffer_data->height_scale < 1 &&
		buffer_data->width_scale == 1)
		buffer_data->should_scale = false;

	struct wlr_scene_surface *scene_surface =
		wlr_scene_surface_try_from_buffer(buffer);
	if (scene_surface == NULL)
		return;

	struct wlr_surface *surface = scene_surface->surface;

	if (buffer_data->should_scale
#ifdef XWAYLAND
		&& !wlr_xwayland_surface_try_from_wlr_surface(surface)
#endif
	) {
		int32_t surface_width = surface->current.width;
		int32_t surface_height = surface->current.height;

		surface_width = buffer_data->width_scale < 1
							? surface_width
							: buffer_data->width_scale * surface_width;
		surface_height = buffer_data->height_scale < 1
							 ? surface_height
							 : buffer_data->height_scale * surface_height;

		if (surface_width > buffer_data->width &&
			wlr_subsurface_try_from_wlr_surface(surface) == NULL)
			surface_width = buffer_data->width;

		if (surface_height > buffer_data->height &&
			wlr_subsurface_try_from_wlr_surface(surface) == NULL)
			surface_height = buffer_data->height;

		if (surface_width > buffer_data->width &&
			wlr_subsurface_try_from_wlr_surface(surface) != NULL)
			return;

		if (surface_height > buffer_data->height &&
			wlr_subsurface_try_from_wlr_surface(surface) != NULL)
			return;

		if (surface_height > 0 && surface_width > 0)
			wlr_scene_buffer_set_dest_size(buffer, surface_width,
										   surface_height);
	}

	if (wlr_xdg_popup_try_from_wlr_surface(surface) != NULL)
		return;

	wlr_scene_buffer_set_corner_radii(buffer, buffer_data->corner_location);
}

void buffer_set_effect(Client *c, BufferData data) {
	if (!c || c->iskilling)
		return;

	if (c == server.grab_client)
		data.should_scale = false;

	if (client_no_radius_active(c))
		data.corner_location = corner_radii_none();

	if (config.blur && !c->no_blur)
		wlr_scene_blur_set_corner_radii(c->blur, data.corner_location);

	/* Overview cards get rounded corners directly. */
	if (c->ov_card_tree) {
		overview_card_set_corner_radii(c, data.corner_location);
		return;
	}

	wlr_scene_node_for_each_buffer(&c->scene_surface->node,
								   scene_buffer_apply_effect, &data);
}

void client_draw_shadow(Client *c, struct ivec2 offsets) {
	if (c->iskilling || !client_surface(c)->mapped || c->no_shadow)
		return;

	if (!config.shadows || c->isfullscreen ||
		(!c->isfloating && config.shadow_only_floating)) {
		if (c->shadow->node.enabled)
			wlr_scene_node_set_enabled(&c->shadow->node, false);
		return;
	} else {
		if (c->scene_surface->node.enabled && !c->shadow->node.enabled)
			wlr_scene_node_set_enabled(&c->shadow->node, true);
	}

	bool hit_no_border = check_hit_no_border(c);
	struct fx_corner_radii current_corner_location =
		set_client_corner_location(c);

	int32_t bw = (int32_t)c->bw;
	int32_t bwoffset = bw != 0 && hit_no_border ? bw : 0;

	int32_t width, height;
	client_actual_size(c, &width, &height);

	int32_t delta = config.shadows_size + bw - bwoffset;

	struct wlr_box client_box = {
		.x = bwoffset,
		.y = bwoffset,
		.width = width + 2 * bw - 2 * bwoffset,
		.height = height + 2 * bw - 2 * bwoffset,
	};

	struct wlr_box shadow_box = {
		.x = config.shadows_position_x + bwoffset,
		.y = config.shadows_position_y + bwoffset,
		.width = width + 2 * delta,
		.height = height + 2 * delta,
	};

	struct wlr_box intersection_box;
	wlr_box_intersection(&intersection_box, &client_box, &shadow_box);
	intersection_box.x -= config.shadows_position_x + bwoffset;
	intersection_box.y -= config.shadows_position_y + bwoffset;

	struct clipped_region clipped_region = {
		.area = intersection_box,
		.corners = current_corner_location,
	};

	struct wlr_box cur = c->animation.current;
	struct wlr_box absolute_shadow_box = {
		.x = shadow_box.x + cur.x,
		.y = shadow_box.y + cur.y,
		.width = shadow_box.width,
		.height = shadow_box.height,
	};

	int32_t left, right, top, bottom;
	if (client_is_ignore_output_clip(c)) {
		left = right = top = bottom = 0;
	} else {
		right = GEZERO(absolute_shadow_box.x + absolute_shadow_box.width -
					   c->mon->m.x - c->mon->m.width);
		bottom = GEZERO(absolute_shadow_box.y + absolute_shadow_box.height -
						c->mon->m.y - c->mon->m.height);
		left = GEZERO(c->mon->m.x - absolute_shadow_box.x);
		top = GEZERO(c->mon->m.y - absolute_shadow_box.y);
	}

	left = MANGO_MIN(left, shadow_box.width);
	right = MANGO_MIN(right, shadow_box.width);
	top = MANGO_MIN(top, shadow_box.height);
	bottom = MANGO_MIN(bottom, shadow_box.height);

	wlr_scene_node_set_position(&c->shadow->node, shadow_box.x + left,
								shadow_box.y + top);

	wlr_scene_shadow_set_size(c->shadow,
							  GEZERO(shadow_box.width - left - right),
							  GEZERO(shadow_box.height - top - bottom));

	clipped_region.area.x = clipped_region.area.x - left;
	clipped_region.area.y = clipped_region.area.y - top;

	wlr_scene_shadow_set_clipped_region(c->shadow, clipped_region);
}

void client_draw_group_bar(Client *c, struct ivec2 offsets) {
	if (!c || !c->group_bar)
		return;

	if (!client_wants_group_bar(c)) {
		if (c->group_bar->scene->node.enabled)
			wlr_scene_node_set_enabled(&c->group_bar->scene->node, false);
		return;
	}

	/* Owner hidden by tab: hide the whole strip, otherwise its nodes (they are
	 * not children of the window) would float over the visible window. */
	if (c->is_tab_hidden) {
		for (Client *cur = client_group_head(c); cur; cur = cur->group_next) {
			if (cur->group_bar)
				wlr_scene_node_set_enabled(&cur->group_bar->scene->node, false);
		}
		return;
	}

	int count = 0;
	Client *cur = client_group_head(c);
	while (cur) {
		count++;
		cur = cur->group_next;
	}

	int32_t tab_x = c->animation.current.x;
	int32_t tab_y = c->animation.current.y - config.group_bar_height;
	int32_t tw = c->animation.current.width;
	int32_t th = config.group_bar_height;

	int32_t top_over = offsets.y;		  // top
	int32_t bottom_over = offsets.height; // bottom
	int32_t left_over = offsets.x;		  // left
	int32_t right_over = offsets.width;	  // right

	bool in_drag_card = c->drag_card_tree &&
						c->group_bar->scene->node.parent == c->drag_card_tree;
	if (in_drag_card) {
		tab_x = 0;
		tab_y = -(int32_t)config.group_bar_height;
		top_over = bottom_over = left_over = right_over = 0;
	}

	if (top_over > 0) {
		tab_y = c->mon->m.y;
		th = config.group_bar_height - top_over;
	}
	if (bottom_over > 0) {
		th = th - GEZERO(bottom_over - c->animation.current.height);
	}

	if (right_over > 0)
		tw = tw - right_over;
	if (left_over > 0) {
		tab_x = c->mon->m.x;
		tw = tw - left_over;
	}

	if (tw <= 0 || th <= 0) {
		cur = client_group_head(c);
		while (cur) {
			if (cur->group_bar)
				wlr_scene_node_set_enabled(&cur->group_bar->scene->node, false);
			cur = cur->group_next;
		}
		return;
	} else {
		client_check_tab_node_visible(c);
	}

	int32_t bar_w = tw / count;
	int32_t rem = tw % count;
	int32_t x = tab_x;
	cur = client_group_head(c);

	for (int i = 0; i < count && cur; i++) {
		int32_t w = bar_w + (i < rem ? 1 : 0);
		global_draw_group_bar(cur, x, tab_y, w, th);
		x += w;
		cur = cur->group_next;
	}
}
void client_draw_shield(Client *c, struct ivec2 clip_box) {
	if (!c || !c->shield)
		return;

	int32_t shield_x = 0;
	int32_t shield_y = 0;
	int32_t shield_width = 0;
	int32_t shield_height = 0;

	if (server.active_capture_count <= 0 || !c->shield_when_capture) {
		if (c->shield->node.enabled) {
			wlr_scene_node_lower_to_bottom(&c->shield->node);
			wlr_scene_node_set_position(&c->shield->node, 0, 0);
			wlr_scene_rect_set_size(c->shield, c->animation.current.width,
									c->animation.current.height);
			wlr_scene_node_set_enabled(&c->shield->node, false);
		}
		return;
	}

	if (client_is_ignore_output_clip(c)) {
		shield_x = c->bw;
		shield_y = c->bw;
		shield_width = c->animation.current.width - 2 * (int32_t)c->bw;
		shield_height = c->animation.current.height - 2 * (int32_t)c->bw;
	} else {
		shield_x = clip_box.x + (int32_t)c->bw;
		shield_y = clip_box.y + (int32_t)c->bw;
		shield_width = c->animation.current.width - 2 * (int32_t)c->bw -
					   clip_box.width - clip_box.x;
		shield_height = c->animation.current.height - 2 * (int32_t)c->bw -
						clip_box.height - clip_box.y;
	}

	if (shield_width <= 0 || shield_height <= 0) {
		wlr_scene_node_set_enabled(&c->shield->node, false);
		return;
	}

	wlr_scene_node_raise_to_top(&c->shield->node);
	wlr_scene_node_set_position(&c->shield->node, shield_x, shield_y);
	wlr_scene_rect_set_size(c->shield, shield_width, shield_height);
	wlr_scene_node_set_enabled(&c->shield->node, true);
}

void client_draw_dim(Client *c, struct ivec2 clip_box) {
	if (!c || !c->dim_node) {
		return;
	}

	if (c->isfullscreen) {
		mango_dim_node_set_enabled(c->dim_node, false);
		return;
	}

	if (!config.dim_enable) {
		mango_dim_node_set_enabled(c->dim_node, false);
		return;
	}

	int32_t dim_x = 0;
	int32_t dim_y = 0;
	int32_t dim_width = 0;
	int32_t dim_height = 0;

	if (client_is_ignore_output_clip(c)) {
		dim_width = c->animation.current.width - 2 * (int32_t)c->bw;
		dim_height = c->animation.current.height - 2 * (int32_t)c->bw;
	} else {
		dim_x = clip_box.x;
		dim_y = clip_box.y;
		dim_width = c->animation.current.width - 2 * (int32_t)c->bw -
					clip_box.width - clip_box.x;
		dim_height = c->animation.current.height - 2 * (int32_t)c->bw -
					 clip_box.height - clip_box.y;
	}

	if (dim_width <= 0 || dim_height <= 0) {
		mango_dim_node_set_enabled(c->dim_node, false);
		return;
	}

	int32_t radius = 0;
	if (!client_no_radius_active(c)) {
		radius = config.border_radius;
	}

	mango_dim_node_set_radius(c->dim_node, radius);
	mango_dim_node_set_enabled(c->dim_node, true);
	mango_dim_node_set_box(c->dim_node, dim_x, dim_y, dim_width, dim_height);
}

void client_draw_blur(Client *c, struct ivec2 clip_box) {
	if (c->isfullscreen && !client_uses_transparent_rendering(c)) {
		if (c->blur->node.enabled)
			wlr_scene_node_set_enabled(&c->blur->node, false);
		return;
	}

	int32_t blur_x = 0;
	int32_t blur_y = 0;
	int32_t blur_width = 0;
	int32_t blur_height = 0;

	if (config.blur && !c->no_blur) {

		if (client_is_ignore_output_clip(c)) {
			blur_x = c->bw;
			blur_y = c->bw;
			blur_width = c->animation.current.width - 2 * (int32_t)c->bw;
			blur_height = c->animation.current.height - 2 * (int32_t)c->bw;
		} else {
			blur_x = clip_box.x + (int32_t)c->bw;
			blur_y = clip_box.y + (int32_t)c->bw;
			blur_width = c->animation.current.width - 2 * (int32_t)c->bw -
						 clip_box.width - clip_box.x;
			blur_height = c->animation.current.height - 2 * (int32_t)c->bw -
						  clip_box.height - clip_box.y;
		}

		if (blur_width <= 0 || blur_height <= 0) {
			wlr_scene_node_set_enabled(&c->blur->node, false);
			return;
		}

		wlr_scene_node_set_enabled(&c->blur->node, true);
		wlr_scene_node_set_position(&c->blur->node, blur_x, blur_y);
		wlr_scene_blur_set_size(c->blur, blur_width, blur_height);
	} else {
		wlr_scene_node_set_enabled(&c->blur->node, false);
	}
}

void global_draw_group_bar(Client *c, int32_t x, int32_t y, int32_t width,
						   int32_t height) {
	if (!c->group_bar)
		return;

	wlr_scene_node_set_position(&c->group_bar->scene->node, x, y);
	mango_bar_decoration_set_size(c->group_bar, width, height);
}
void client_draw_split_border(Client *c, bool hit_no_border,
							  struct ivec2 offsets) {
	if (c->iskilling || !c->mon || !client_surface(c)->mapped)
		return;

	uint32_t tag = get_client_tag_idx(c);
	const Layout *layout = c->mon->pertag->ltidxs[tag];

	if (hit_no_border || !ISTILED(c) || layout->id != DWINDLE ||
		!config.dwindle_manual_split || c->isfullscreen) {
		if (c->splitindicator[0]->node.enabled)
			wlr_scene_node_set_enabled(&c->splitindicator[0]->node, false);
		if (c->splitindicator[1]->node.enabled)
			wlr_scene_node_set_enabled(&c->splitindicator[1]->node, false);
		return;
	}

	DwindleNode **root = &c->mon->pertag->dwindle_root[tag];
	DwindleNode *dnode = dwindle_find_leaf(*root, c);
	if (!dnode) {
		wlr_scene_node_set_enabled(&c->splitindicator[0]->node, false);
		wlr_scene_node_set_enabled(&c->splitindicator[1]->node, false);
		return;
	}

	if (dnode->custom_leaf_split_h) {
		wlr_scene_node_set_enabled(&c->splitindicator[0]->node, false);
		wlr_scene_node_set_enabled(&c->splitindicator[1]->node, true);
	} else {
		wlr_scene_node_set_enabled(&c->splitindicator[0]->node, true);
		wlr_scene_node_set_enabled(&c->splitindicator[1]->node, false);
	}

	struct wlr_box fullgeom = c->animation.current;
	int32_t bw = (int32_t)c->bw;
	int32_t left = offsets.x, right = offsets.width, top = offsets.y,
			bottom = offsets.height;

	int32_t border_down_width =
		GEZERO(fullgeom.width - 2 * config.border_radius -
			   GEZERO((left + right) - config.border_radius));
	int32_t border_down_height =
		GEZERO(bw - bottom - GEZERO(top + bw - fullgeom.height));

	int32_t border_right_width =
		GEZERO(bw - right - GEZERO(left + bw - fullgeom.width));
	int32_t border_right_height =
		GEZERO(fullgeom.height - 2 * config.border_radius -
			   GEZERO((top + bottom) - config.border_radius));

	int32_t border_down_x =
		GEZERO(config.border_radius + GEZERO(left - config.border_radius));
	int32_t border_down_y =
		GEZERO(fullgeom.height - bw) + GEZERO(top + bw - fullgeom.height);

	int32_t border_right_x =
		GEZERO(fullgeom.width - bw) + GEZERO(left + bw - fullgeom.width);
	int32_t border_right_y =
		GEZERO(config.border_radius + GEZERO(top - config.border_radius));

	set_rect_size(c->splitindicator[0], border_down_width, border_down_height);
	set_rect_size(c->splitindicator[1], border_right_width,
				  border_right_height);
	wlr_scene_node_set_position(&c->splitindicator[0]->node, border_down_x,
								border_down_y);
	wlr_scene_node_set_position(&c->splitindicator[1]->node, border_right_x,
								border_right_y);
}
void client_draw_border(Client *c, struct ivec2 offsets) {
	if (!c || c->iskilling || !client_surface(c)->mapped)
		return;

	if (c->isfullscreen) {
		if (c->border->node.enabled) {
			wlr_scene_node_set_enabled(&c->splitindicator[0]->node, false);
			wlr_scene_node_set_enabled(&c->splitindicator[1]->node, false);
			wlr_scene_node_set_enabled(&c->border->node, false);
			wlr_scene_node_set_position(&c->scene_surface->node, 0, 0);
		}
		return;
	} else {
		if (!c->border->node.enabled)
			wlr_scene_node_set_enabled(&c->border->node, true);
	}

	bool hit_no_border = check_hit_no_border(c);
	client_draw_split_border(c, hit_no_border, offsets);

	struct fx_corner_radii current_corner_location =
		set_client_corner_location(c);

	struct wlr_box cur = c->animation.current;
	int32_t bw = (int32_t)c->bw;
	int32_t left = offsets.x, right = offsets.width, top = offsets.y,
			bottom = offsets.height;

	int32_t inner_surface_width = GEZERO(cur.width - 2 * bw);
	int32_t inner_surface_height = GEZERO(cur.height - 2 * bw);
	int32_t inner_surface_x = GEZERO(bw - left);
	int32_t inner_surface_y = GEZERO(bw - top);

	int32_t rect_x = left;
	int32_t rect_y = top;
	int32_t rect_width = GEZERO(cur.width - left - right);
	int32_t rect_height = GEZERO(cur.height - top - bottom);

	if (left > c->bw)
		inner_surface_width = inner_surface_width - left + bw;
	if (top > c->bw)
		inner_surface_height = inner_surface_height - top + bw;
	if (right > 0)
		inner_surface_width = MANGO_MIN(cur.width, inner_surface_width + right);
	if (bottom > 0)
		inner_surface_height =
			MANGO_MIN(cur.height, inner_surface_height + bottom);

	struct clipped_region clipped_region = {
		.area = {inner_surface_x, inner_surface_y, inner_surface_width,
				 inner_surface_height},
		.corners = current_corner_location,
	};

	wlr_scene_node_set_position(&c->scene_surface->node, c->bw, c->bw);
	wlr_scene_rect_set_size(c->border, rect_width, rect_height);
	wlr_scene_node_set_position(&c->border->node, rect_x, rect_y);
	wlr_scene_rect_set_corner_radii(c->border, current_corner_location);
	wlr_scene_rect_set_clipped_region(c->border, clipped_region);
}
struct ivec2 clip_to_hide(Client *c, struct wlr_box *clip_box,
						  struct ivec2 offsets) {
	struct ivec2 offset = {0};

	if (!ISSCROLLTILED(c) && !c->animation.tagining && !c->animation.tagouted &&
		!c->animation.tagouting)
		return offset;

	int32_t bw = (int32_t)c->bw;
	int32_t left = offsets.x, right = offsets.width, top = offsets.y,
			bottom = offsets.height;

	if (left > 0) {
		offset.x = GEZERO(left - bw);
		clip_box->x += offset.x;
		clip_box->width -= offset.x;
	} else if (right > 0) {
		offset.width = GEZERO(right - bw);
		clip_box->width -= offset.width;
	}

	if (top > 0) {
		offset.y = GEZERO(top - bw);
		clip_box->y += offset.y;
		clip_box->height -= offset.y;
	} else if (bottom > 0) {
		offset.height = GEZERO(bottom - bw);
		clip_box->height -= offset.height;
	}

	if ((clip_box->width + bw <= 0 || clip_box->height + bw <= 0) &&
		(ISSCROLLTILED(c) || c->animation.tagouting || c->animation.tagining)) {
		c->is_clip_to_hide = true;
		client_update_visibility(c);
	} else if (c->is_clip_to_hide &&
			   (VISIBLEON(c, c->mon) || client_gesture_driven(c))) {
		c->is_clip_to_hide = false;
		client_update_visibility(c);
	}

	return offset;
}
int32_t client_drop_zone(const Layout *layout, bool ismaster,
						 int32_t visible_tiling_clients, double rel_x,
						 double rel_y, int32_t width, int32_t height,
						 struct wlr_box *zone) {
	struct wlr_box drop_box = {.width = MANGO_MAX(1, width),
							   .height = MANGO_MAX(1, height)};
	int32_t drop_direction = UNDIR;
	if (!layout) {
		if (zone)
			*zone = drop_box;
		return drop_direction;
	}

	bool dwindle_familiar =
		layout->id == DWINDLE && config.dwindle_drop_simple_split;

	if (dwindle_familiar) {
		bool split_h = width >= height;
		float ratio = config.dwindle_split_ratio;
		if (split_h) {
			if (rel_x < width * 0.5) {
				drop_direction = LEFT;
				drop_box.width = MANGO_MAX(1, (int32_t)(width * ratio));
			} else {
				drop_direction = RIGHT;
				drop_box.x = (int32_t)(width * ratio);
				drop_box.width = MANGO_MAX(1, width - (int32_t)(width * ratio));
			}
		} else {
			if (rel_y < height * 0.5) {
				drop_direction = UP;
				drop_box.height = MANGO_MAX(1, (int32_t)(height * ratio));
			} else {
				drop_direction = DOWN;
				drop_box.y = (int32_t)(height * ratio);
				drop_box.height =
					MANGO_MAX(1, height - (int32_t)(height * ratio));
			}
		}
	} else if (layout->id == TILE || layout->id == DECK ||
			   layout->id == CENTER_TILE || layout->id == RIGHT_TILE) {
		if (ismaster) {
			if (visible_tiling_clients == 1) {
				if (rel_x < width * 0.5) {
					drop_direction = LEFT;
					drop_box.width = width / 2;
				} else {
					drop_direction = RIGHT;
					drop_box.x = width / 2;
					drop_box.width = width / 2;
				}
				drop_box.width = MANGO_MAX(1, drop_box.width);
			}
		} else {
			if (rel_y < height * 0.5) {
				drop_direction = UP;
				drop_box.height = height / 2;
			} else {
				drop_direction = DOWN;
				drop_box.y = height / 2;
				drop_box.height = height / 2;
			}
			drop_box.height = MANGO_MAX(1, drop_box.height);
		}
	} else if (layout->id == VERTICAL_TILE || layout->id == VERTICAL_DECK) {
		if (ismaster) {
			if (visible_tiling_clients == 1) {
				if (rel_y < height * 0.5) {
					drop_direction = UP;
					drop_box.height = height / 2;
				} else {
					drop_direction = DOWN;
					drop_box.y = height / 2;
					drop_box.height = height / 2;
				}
				drop_box.height = MANGO_MAX(1, drop_box.height);
			}
		} else {
			if (rel_x < width * 0.5) {
				drop_direction = LEFT;
				drop_box.width = width / 2;
			} else {
				drop_direction = RIGHT;
				drop_box.x = width / 2;
				drop_box.width = width / 2;
			}
			drop_box.width = MANGO_MAX(1, drop_box.width);
		}
	} else {
		double dist_left = rel_x;
		double dist_right = width - rel_x;
		double dist_top = rel_y;
		double dist_bottom = height - rel_y;

		if (dist_left <= dist_right && dist_left <= dist_top &&
			dist_left <= dist_bottom) {
			drop_direction = LEFT;
			drop_box.width = MANGO_MAX(1, width / 2);
		} else if (dist_right <= dist_top && dist_right <= dist_bottom) {
			drop_direction = RIGHT;
			drop_box.x = width / 2;
			drop_box.width = MANGO_MAX(1, width / 2);
		} else if (dist_top <= dist_bottom) {
			drop_direction = UP;
			drop_box.height = MANGO_MAX(1, height / 2);
		} else {
			drop_direction = DOWN;
			drop_box.y = height / 2;
			drop_box.height = MANGO_MAX(1, height / 2);
		}
	}

	if (zone)
		*zone = drop_box;
	return drop_direction;
}

void client_set_drop_area_color(Client *c) {
	if (!c || !c->droparea)
		return;

	float premultiplied[4] = {
		config.dropcolor[0] * config.dropcolor[3],
		config.dropcolor[1] * config.dropcolor[3],
		config.dropcolor[2] * config.dropcolor[3],
		config.dropcolor[3],
	};
	wlr_scene_rect_set_color(c->droparea, premultiplied);
}

void client_set_drop_area(Client *c) {
	bool first_draw = false;

	if (!c || !c->mon)
		return;

	if (!c->enable_drop_area_draw && !c->droparea->node.enabled)
		return;

	if (!c->enable_drop_area_draw && c->droparea->node.enabled) {
		wlr_scene_node_lower_to_bottom(&c->droparea->node);
		wlr_scene_node_set_enabled(&c->droparea->node, false);
		return;
	} else if (c->enable_drop_area_draw && !c->droparea->node.enabled) {
		wlr_scene_node_raise_to_top(&c->droparea->node);
		wlr_scene_node_set_enabled(&c->droparea->node, true);
		first_draw = true;
	}

	int32_t bw = (int32_t)c->bw;
	int32_t client_width = c->geom.width - 2 * bw;
	int32_t client_height = c->geom.height - 2 * bw;

	if (client_width <= 0 || client_height <= 0) {
		wlr_scene_node_set_enabled(&c->droparea->node, false);
		return;
	}

	if (server.drop_to_group && server.drop_client == c) {
		if (!first_draw && c->drop_direction == UNDIR)
			return;
		c->drop_direction = UNDIR;
		wlr_scene_node_set_position(&c->droparea->node, bw, bw);
		wlr_scene_rect_set_size(c->droparea, client_width, client_height);
		return;
	}

	double rel_x = server.cursor->x - c->geom.x - bw;
	double rel_y = server.cursor->y - c->geom.y - bw;
	const Layout *cur_layout = c->mon->pertag->ltidxs[get_client_tag_idx(c)];
	struct wlr_box drop_box;
	int32_t drop_direction = client_drop_zone(
		cur_layout, c->ismaster, c->mon->visible_tiling_clients, rel_x, rel_y,
		client_width, client_height, &drop_box);
	drop_box.x += bw;
	drop_box.y += bw;

	if (!first_draw && c->drop_direction == drop_direction)
		return;
	c->drop_direction = drop_direction;

	wlr_scene_node_set_position(&c->droparea->node, drop_box.x, drop_box.y);
	wlr_scene_rect_set_size(c->droparea, drop_box.width, drop_box.height);
}

static void wayland_buffer_apply_scale(struct wlr_scene_buffer *buffer,
									   int32_t parent_x, int32_t parent_y,
									   struct wayland_scale_data *scale) {
	struct wlr_scene_surface *scene_surface =
		wlr_scene_surface_try_from_buffer(buffer);
	if (!scene_surface)
		return;

	struct wlr_surface *surface = scene_surface->surface;
	struct wayland_scale_surface *state =
		wayland_scale_surface_find(scale->client, surface);
	if (!state)
		return;
	if (state->buffer != buffer) {
		state->buffer = buffer;
		state->original_point_accepts_input = buffer->point_accepts_input;
	}
	state->input_scaled = false;
	int32_t surface_w = surface->current.width;
	int32_t surface_h = surface->current.height;
	if (!buffer->buffer || surface_w <= 0 || surface_h <= 0) {
		wlr_scene_node_set_enabled(&buffer->node, false);
		return;
	}

	int32_t scaled_x = wayland_scaled_edge(parent_x, scale->scale_x);
	int32_t scaled_y = wayland_scaled_edge(parent_y, scale->scale_y);
	struct wlr_box scaled = {
		.x = scaled_x,
		.y = scaled_y,
		.width =
			wayland_scaled_edge((double)parent_x + surface_w, scale->scale_x) -
			scaled_x,
		.height =
			wayland_scaled_edge((double)parent_y + surface_h, scale->scale_y) -
			scaled_y,
	};
	if (scaled.width <= 0)
		scaled.width = 1;
	if (scaled.height <= 0)
		scaled.height = 1;

	struct wlr_box visible;
	if (!wlr_box_intersection(&visible, &scaled, &scale->view)) {
		wlr_scene_node_set_enabled(&buffer->node, false);
		return;
	}

	struct wlr_fbox surface_box = {
		.x = (double)(visible.x - scaled.x) / scale->scale_x,
		.y = (double)(visible.y - scaled.y) / scale->scale_y,
		.width = (double)visible.width / scale->scale_x,
		.height = (double)visible.height / scale->scale_y,
	};
	if (state) {
		state->input_surface_box = surface_box;
		state->input_surface_box.x =
			fmax(0.0, fmin(state->input_surface_box.x, surface_w));
		state->input_surface_box.y =
			fmax(0.0, fmin(state->input_surface_box.y, surface_h));
		state->input_surface_box.width =
			fmax(0.0, fmin(state->input_surface_box.width,
						   (double)surface_w - state->input_surface_box.x));
		state->input_surface_box.height =
			fmax(0.0, fmin(state->input_surface_box.height,
						   (double)surface_h - state->input_surface_box.y));
		state->input_width = visible.width;
		state->input_height = visible.height;
	}

	struct wlr_fbox source_box;
	client_surface_get_source_box(surface, &surface_box, &source_box);
	double overhang = wayland_source_overhang(&source_box, buffer->buffer);
	bool nearest =
		overhang > 0.0 && overhang <= 2.0 &&
		wayland_buffer_is_device_aligned(buffer, scale, &visible, &scaled);
	if (!client_buffer_clamp_source_box(buffer, &source_box)) {
		wlr_scene_node_set_enabled(&buffer->node, false);
		return;
	}
	if (state) {
		state->input_scaled = state->input_surface_box.width > 0.0 &&
							  state->input_surface_box.height > 0.0;
	}

	wlr_scene_node_set_enabled(&buffer->node, surface->mapped);
	wlr_scene_node_set_position(&buffer->node, visible.x - parent_x,
								visible.y - parent_y);
	wlr_scene_buffer_set_source_box(buffer, &source_box);
	wlr_scene_buffer_set_dest_size(buffer, visible.width, visible.height);
	wlr_scene_buffer_set_filter_mode(
		buffer, nearest ? WLR_SCALE_FILTER_NEAREST : WLR_SCALE_FILTER_BILINEAR);
	if (state)
		buffer->point_accepts_input = wayland_scene_buffer_point_accepts_input;
}

static void wayland_scale_scene_tree(struct wlr_scene_tree *tree,
									 int32_t parent_x, int32_t parent_y,
									 struct wayland_scale_data *scale) {
	struct wlr_scene_node *node;
	wl_list_for_each(node, &tree->children, link) {
		if (node->type == WLR_SCENE_NODE_TREE) {
			struct wlr_scene_tree *child = wlr_scene_tree_from_node(node);
			wayland_scale_scene_tree(child, parent_x + node->x,
									 parent_y + node->y, scale);
		} else if (node->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
			wayland_buffer_apply_scale(buffer, parent_x, parent_y, scale);
		}
	}
}

static void validate_surface_source_box(struct wlr_surface *surface, int sx,
										int sy, void *data) {
	struct source_box_validation_data *validation = data;
	if (!validation->valid)
		return;

	struct wlr_box surface_box = {
		.x = sx,
		.y = sy,
		.width = surface->current.width,
		.height = surface->current.height,
	};
	struct wlr_box intersection;
	if (!wlr_box_intersection(&intersection, validation->clip, &surface_box))
		return;

	struct wlr_fbox surface_clip = {
		.x = intersection.x - sx,
		.y = intersection.y - sy,
		.width = intersection.width,
		.height = intersection.height,
	};
	struct wlr_fbox source_box;
	client_surface_get_source_box(surface, &surface_clip, &source_box);

	if (source_box.x < 0 || source_box.y < 0 || source_box.width < 0 ||
		source_box.height < 0) {
		validation->valid = false;
	}
}

static bool client_clip_source_boxes_valid(Client *c,
										   const struct wlr_box *clip) {
	struct source_box_validation_data validation = {
		.clip = clip,
		.valid = true,
	};
	wlr_surface_for_each_surface(client_surface(c), validate_surface_source_box,
								 &validation);
	return validation.valid;
}

static void wayland_scene_tree_reset_filter(struct wlr_scene_tree *tree) {
	struct wlr_scene_node *node;
	wl_list_for_each(node, &tree->children, link) {
		if (node->type == WLR_SCENE_NODE_TREE) {
			wayland_scene_tree_reset_filter(wlr_scene_tree_from_node(node));
		} else if (node->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
			if (wlr_scene_surface_try_from_buffer(buffer)) {
				wlr_scene_buffer_set_filter_mode(buffer,
												 WLR_SCALE_FILTER_BILINEAR);
			}
		}
	}
}

static void client_set_surface_clip(Client *c, const struct wlr_box *clip) {
	if (!client_clip_source_boxes_valid(c, clip))
		return;
	if (clip && !wlr_box_empty(clip) && wlr_box_equal(&c->surface_clip, clip))
		return;

	wlr_scene_subsurface_tree_set_clip(&c->scene_surface->node, clip);
	c->surface_clip = clip ? *clip : (struct wlr_box){0};
}

static bool client_wayland_scale_data(Client *c, const struct wlr_box *view,
									  struct wayland_scale_data *scale) {
	if (!c || !c->scene_surface || !c->surface.xdg || !view ||
		wlr_box_empty(view))
		return false;
	struct wlr_box geometry = c->surface.xdg->geometry;
	if (geometry.width <= 0 || geometry.height <= 0)
		return false;

	int32_t surface_x = 0;
	int32_t surface_y = 0;
	wlr_scene_node_coords(&c->scene_surface->node, &surface_x, &surface_y);
	float output_scale =
		c->mon && c->mon->wlr_output && c->mon->wlr_output->scale > 0.f
			? c->mon->wlr_output->scale
			: 1.f;
	*scale = (struct wayland_scale_data){
		.client = c,
		.view = *view,
		.scale_x = (double)view->width / geometry.width,
		.scale_y = (double)view->height / geometry.height,
		.output_scale = output_scale,
		.surface_x = surface_x,
		.surface_y = surface_y,
	};
	return true;
}

static bool wayland_scene_tree_offset(Client *c, struct wlr_scene_tree *tree,
									  int32_t *x, int32_t *y) {
	*x = 0;
	*y = 0;
	struct wlr_scene_node *node = &tree->node;
	while (node && node != &c->scene_surface->node) {
		*x += node->x;
		*y += node->y;
		node = node->parent ? &node->parent->node : NULL;
	}
	return node == &c->scene_surface->node;
}

static void client_replay_wayland_surface(struct wayland_scale_surface *state) {
	Client *c = state ? state->client : NULL;
	struct wlr_scene_node *buffer_node =
		state && state->buffer ? &state->buffer->node : NULL;
	if (!c || !c->wayland_scale_active || !buffer_node ||
		!buffer_node->parent) {
		return;
	}

	struct wayland_scale_data scale;
	if (!client_wayland_scale_data(c, &c->wayland_scale_view, &scale))
		return;

	int32_t parent_x = 0;
	int32_t parent_y = 0;
	if (!wayland_scene_tree_offset(c, buffer_node->parent, &parent_x,
								   &parent_y)) {
		return;
	}
	wayland_scale_scene_tree(buffer_node->parent, parent_x, parent_y, &scale);
}

static bool client_update_wayland_clip(Client *c, const struct wlr_box *clip) {
	if (!c || !c->scene_surface || !c->surface.xdg || !clip)
		return false;

	struct wlr_box geometry = c->surface.xdg->geometry;
	int32_t current_w = c->animation.current.width - 2 * (int32_t)c->bw;
	int32_t current_h = c->animation.current.height - 2 * (int32_t)c->bw;
	int32_t inner_w = c->geom.width - 2 * (int32_t)c->bw;
	int32_t inner_h = c->geom.height - 2 * (int32_t)c->bw;
	bool zoom_like = geometry.width > 0 && geometry.height > 0 &&
					 !wlr_box_empty(clip) && clip->width == current_w &&
					 clip->height == current_h && clip->x == geometry.x &&
					 clip->y == geometry.y &&
					 (clip->width < inner_w || clip->height < inner_h);

	if (!zoom_like) {
		bool was_active = c->wayland_scale_active;
		c->wayland_scale_active = false;
		c->wayland_scale_view = (struct wlr_box){0};
		if (was_active)
			wayland_scene_tree_reset_filter(c->scene_surface);
		client_set_surface_clip(c, clip);
		return false;
	}

	struct wlr_box view = {
		.x = clip->x - geometry.x,
		.y = clip->y - geometry.y,
		.width = clip->width,
		.height = clip->height,
	};
	struct wayland_scale_data scale;
	if (!client_wayland_scale_data(c, &view, &scale))
		return false;

	wlr_scene_subsurface_tree_set_clip(&c->scene_surface->node, NULL);
	c->wayland_scale_active = true;
	c->wayland_scale_view = view;
	wayland_scale_scene_tree(c->scene_surface, 0, 0, &scale);
	c->surface_clip = (struct wlr_box){0};
	return true;
}

static void client_replay_wayland_client(Client *c) {
	if (!c || !c->wayland_scale_active || !c->surface.xdg)
		return;
	struct wlr_box geometry = c->surface.xdg->geometry;
	struct wlr_box clip = c->wayland_scale_view;
	clip.x += geometry.x;
	clip.y += geometry.y;
	client_update_wayland_clip(c, &clip);
}

static void handle_wayland_scale_surface_commit(struct wl_listener *listener,
												void *data) {
	struct wayland_scale_surface *state =
		wl_container_of(listener, state, commit);
	client_replay_wayland_surface(state);
}

static void wayland_scale_surface_addon_destroy(struct wlr_addon *addon) {
	struct wayland_scale_surface *state;
	state = wl_container_of(addon, state, surface_addon);
	wlr_addon_finish(addon);
	wl_list_remove(&state->commit.link);
	wl_list_remove(&state->new_subsurface.link);
	wl_list_remove(&state->link);
	free(state);
}

static const struct wlr_addon_interface wayland_scale_surface_addon_impl = {
	.name = "mango_wayland_scale_surface",
	.destroy = wayland_scale_surface_addon_destroy,
};

static void handle_wayland_scale_new_subsurface(struct wl_listener *listener,
												void *data) {
	struct wayland_scale_surface *state =
		wl_container_of(listener, state, new_subsurface);
	struct wlr_subsurface *subsurface = data;

	wayland_scale_surface_add(state->client, subsurface->surface);
	client_replay_wayland_client(state->client);
}

static struct wayland_scale_surface *
wayland_scale_surface_add(Client *c, struct wlr_surface *surface) {
	if (!c || !surface || wayland_scale_surface_find(c, surface))
		return NULL;

	struct wayland_scale_surface *state =
		ecalloc(1, sizeof(struct wayland_scale_surface));
	state->client = c;
	state->surface = surface;
	state->commit.notify = handle_wayland_scale_surface_commit;
	state->new_subsurface.notify = handle_wayland_scale_new_subsurface;
	wlr_addon_init(&state->surface_addon, &surface->addons, c,
				   &wayland_scale_surface_addon_impl);
	wl_list_insert(c->wayland_scale_surfaces.prev, &state->link);
	wl_signal_add(&surface->events.commit, &state->commit);
	wl_signal_add(&surface->events.new_subsurface, &state->new_subsurface);
	return state;
}

static void wayland_scale_surface_collect(struct wlr_scene_tree *tree,
										  Client *c) {
	struct wlr_scene_node *node;
	wl_list_for_each(node, &tree->children, link) {
		if (node->type == WLR_SCENE_NODE_TREE) {
			wayland_scale_surface_collect(wlr_scene_tree_from_node(node), c);
		} else if (node->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_surface *scene_surface =
				wlr_scene_surface_try_from_buffer(
					wlr_scene_buffer_from_node(node));
			if (scene_surface) {
				wayland_scale_surface_add(c, scene_surface->surface);
			}
		}
	}
}

void client_init_wayland_surface_scaling(Client *c) {
	if (!c || c->type != XDGShell || !c->scene_surface)
		return;
	c->wayland_scale_active = false;
	c->wayland_scale_view = (struct wlr_box){0};
	wayland_scale_surface_collect(c->scene_surface, c);
}

void client_cleanup_wayland_surface_scaling(Client *c) {
	if (!c)
		return;

	bool was_active = c->wayland_scale_active;
	c->wayland_scale_active = false;
	c->wayland_scale_view = (struct wlr_box){0};
	struct wayland_scale_surface *state;
	struct wayland_scale_surface *tmp;
	wl_list_for_each_safe(state, tmp, &c->wayland_scale_surfaces, link) {
		if (state->buffer)
			state->buffer->point_accepts_input =
				state->original_point_accepts_input;
		wl_list_remove(&state->commit.link);
		wl_list_remove(&state->new_subsurface.link);
		wlr_addon_finish(&state->surface_addon);
		wl_list_remove(&state->link);
		free(state);
	}
	if (was_active && c->scene_surface)
		wayland_scene_tree_reset_filter(c->scene_surface);
}

static bool client_clip_surface_to_monitor(Client *c, struct wlr_box *clip) {
	bool needs_monitor_clip = c->animation.running || c->animation.tagining ||
							  c->animation.tagouting ||
							  !client_is_ignore_output_clip(c);
	if (!needs_monitor_clip)
		return true;

	int32_t scene_x = c->animation.current.x;
	int32_t scene_y = c->animation.current.y;
	wlr_scene_node_coords(&c->scene->node, &scene_x, &scene_y);

	struct wlr_box geometry;
	client_get_geometry(c, &geometry);
	struct wlr_box monitor_clip = {
		.x = c->mon->m.x - scene_x - c->scene_surface->node.x + geometry.x,
		.y = c->mon->m.y - scene_y - c->scene_surface->node.y + geometry.y,
		.width = c->mon->m.width,
		.height = c->mon->m.height,
	};
	return wlr_box_intersection(clip, clip, &monitor_clip);
}

void client_set_clip(Client *c, float factor) {
	if (c->iskilling || !client_surface(c)->mapped)
		return;
	workspace_overview_client_frame(c);

	if (c->drag_card_tree) {
		client_drag_card_layout(c);
		return;
	}

	/*
	 * Overview card mode: content is shown by the independent card tree; update
	 * the card position/scale here and redraw the decoration nodes to match the
	 * card geometry.
	 */
	if (c->ov_card_tree) {
		struct ivec2 offsets = compute_edge_offsets(c);

		struct wlr_box clip_box;
		struct ivec2 surface_clip_offset;
		int32_t card_w, card_h;
		client_actual_size(c, &card_w, &card_h);
		clip_box =
			(struct wlr_box){.x = 0, .y = 0, .width = card_w, .height = card_h};
		surface_clip_offset = clip_to_hide(c, &clip_box, offsets);

		/* Decorations are drawn against the card geometry. */
		client_draw_border(c, offsets);
		client_draw_shadow(c, offsets);
		client_draw_group_bar(c, offsets);
		client_draw_tabbar(c, offsets);
		client_draw_blur(c, surface_clip_offset);
		client_draw_shield(c, surface_clip_offset);
		client_draw_dim(c, surface_clip_offset);

		overview_layout_card(c);
		if (config.title_message_bar_height > 0 && is_overcircle_mode(c->mon) &&
			c == c->mon->sel)
			title_message_bar_update_geometry(c->mon);
		overview_card_set_corner_radii(c, set_client_corner_location(c));
		return;
	}

	struct ivec2 offsets = compute_edge_offsets(c);

	struct wlr_box clip_box;
	bool should_render_client_surface = false;
	bool wayland_scaled = false;
	struct ivec2 surface_clip_offset;
	BufferData buffer_data;

	struct fx_corner_radii current_corner_location =
		set_client_corner_location(c);

	if (!client_animations_enabled(c) && !c->overview_scene_surface) {
		c->animation.running = false;
		c->animation.tagining = false;
		c->animation.tagouting = false;
		c->need_output_flush = false;
		c->animainit_geom = c->current = c->pending = c->animation.current =
			c->geom;

		client_get_clip(c, &clip_box);
		surface_clip_offset = clip_to_hide(c, &clip_box, offsets);

		client_draw_border(c, offsets);
		client_draw_shadow(c, offsets);
		client_draw_group_bar(c, offsets);
		client_draw_tabbar(c, offsets);
		client_draw_blur(c, surface_clip_offset);
		client_draw_shield(c, surface_clip_offset);
		client_draw_dim(c, surface_clip_offset);

		should_render_client_surface =
			clip_box.width > 0 && clip_box.height > 0;
		c->is_surface_hidden = !should_render_client_surface;
		client_update_visibility(c);

		if (!should_render_client_surface)
			return;

		/*
		 * X11 is clipped with source_box + dest_size (buffer physical size *
		 * scale, clip logical size); wlr_scene clip would scale content by the
		 * physical size.
		 */
		if (client_is_x11(c))
			client_update_xwayland_clip(c, &clip_box);
		else {
			struct wlr_box surface_clip = clip_box;
			if (!client_clip_surface_to_monitor(c, &surface_clip)) {
				c->is_surface_hidden = true;
				client_update_visibility(c);
				return;
			}
			client_update_wayland_clip(c, &surface_clip);
		}

		buffer_set_effect(c, (BufferData){1.0f, 1.0f, clip_box.width,
										  clip_box.height,
										  current_corner_location, false});
		return;
	}

	int32_t width, height;
	client_actual_size(c, &width, &height);

	struct wlr_box geometry;
	client_get_geometry(c, &geometry);
	clip_box = (struct wlr_box){
		.x = geometry.x,
		.y = geometry.y,
		.width = width,
		.height = height,
	};

	if (client_is_x11(c)) {
		clip_box.x = 0;
		clip_box.y = 0;
	}

	surface_clip_offset = clip_to_hide(c, &clip_box, offsets);

	client_draw_border(c, offsets);
	client_draw_shadow(c, offsets);
	client_draw_group_bar(c, offsets);
	client_draw_tabbar(c, offsets);
	client_draw_shield(c, surface_clip_offset);
	client_draw_dim(c, surface_clip_offset);
	client_draw_blur(c, surface_clip_offset);
	/*
	 * During animation, sync the X11 root surface dest_size / clipping
	 * (source_box + dest_size).
	 */
	if (client_is_x11(c))
		client_update_xwayland_clip(c, &clip_box);
	else
		client_update_xwayland_dest_size(c);

	should_render_client_surface = clip_box.width > 0 && clip_box.height > 0;
	bool defer_surface_show = should_render_client_surface &&
							  !client_is_x11(c) &&
							  !client_is_ignore_output_clip(c);
	if (!defer_surface_show) {
		c->is_surface_hidden = !should_render_client_surface;
		client_update_visibility(c);
	}

	if (!should_render_client_surface)
		return;

	if (!client_is_x11(c)) {
		struct wlr_box surface_clip = clip_box;
		if (!client_clip_surface_to_monitor(c, &surface_clip)) {
			c->is_surface_hidden = true;
			client_update_visibility(c);
			return;
		}
		wayland_scaled = client_update_wayland_clip(c, &surface_clip);
		if (defer_surface_show) {
			c->is_surface_hidden = false;
			client_update_visibility(c);
		}
	}

	int32_t actual_surface_width =
		geometry.width - surface_clip_offset.x - surface_clip_offset.width;
	int32_t actual_surface_height =
		geometry.height - surface_clip_offset.y - surface_clip_offset.height;

	if (actual_surface_width <= 0 || actual_surface_height <= 0 || width <= 0 ||
		height <= 0)
		return;

	buffer_data.width = clip_box.width;
	buffer_data.height = clip_box.height;
	buffer_data.corner_location = current_corner_location;

	if (factor == 1.0 && !c->overview_scene_surface) {
		buffer_data.width_scale = 1.0;
		buffer_data.height_scale = 1.0;
		buffer_data.should_scale = false;
	} else {
		buffer_data.width_scale =
			(float)clip_box.width / (float)actual_surface_width;
		buffer_data.height_scale =
			(float)clip_box.height / (float)actual_surface_height;
		/*
		 * Clipping applies to both the animated and committed sizes, so compare
		 * the integer dimensions directly. This keeps slide and fade animations
		 * out of the buffer scaling path without a resolution-dependent
		 * epsilon.
		 */
		buffer_data.should_scale = clip_box.width > actual_surface_width ||
								   clip_box.height > actual_surface_height;
	}

	if (wayland_scaled)
		buffer_data.should_scale = false;
	else if (buffer_data.should_scale && !client_is_x11(c))
		c->surface_clip = (struct wlr_box){0};
	buffer_set_effect(c, buffer_data);
}

void fadeout_client_animation_next_tick(Client *c) {
	if (!c)
		return;

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	int32_t passed_time = timespec_to_ms(&now) - c->animation.time_started;
	double animation_passed =
		c->animation.duration
			? (double)passed_time / (double)c->animation.duration
			: 1.0;

	int32_t type = c->animation.action;
	double factor = find_animation_curve_at(animation_passed, type);

	int32_t width = c->animation.initial.width +
					(c->current.width - c->animation.initial.width) * factor;
	int32_t height = c->animation.initial.height +
					 (c->current.height - c->animation.initial.height) * factor;
	int32_t x = c->animation.initial.x +
				(c->current.x - c->animation.initial.x) * factor;
	int32_t y = c->animation.initial.y +
				(c->current.y - c->animation.initial.y) * factor;

	wlr_scene_node_set_position(&c->scene->node, x, y);

	c->animation.current = (struct wlr_box){
		.x = x,
		.y = y,
		.width = width,
		.height = height,
	};

	double opacity_eased_progress =
		find_animation_curve_at(animation_passed, OPAFADEOUT);
	double percent = config.fadeout_begin_opacity -
					 (opacity_eased_progress * config.fadeout_begin_opacity);
	double opacity = MANGO_MAX(percent, 0);

	if (config.animation_fade_out && !c->no_fade_out)
		scene_snapshot_apply_opacity(c->scene, opacity);

	if (c->mon) {
		bool scaling = client_close_animation_type(c) == ANIM_TYPE_ZOOM;
		scene_snapshot_clip_to_box(c->scene, &c->mon->m, scaling, width,
								   height);
	}

	if (animation_passed >= 1.0) {
		wl_list_remove(&c->fadeout_link);
		/*
		 * The workspace overview keeps pointers to fadeout snapshots while
		 * composing workspace previews. Rebuild those previews after unlinking
		 * but before the snapshot scene is destroyed and the Client is freed.
		 */
		workspace_overview_client_removed(c);
		wlr_scene_node_destroy(&c->scene->node);
		free(c);
	}
}

static void client_set_animated_geometry(Client *c, struct wlr_box box,
										 float factor) {
	if (!client_is_x11(c) && !client_is_ignore_output_clip(c) && c->mon &&
		c->scene_surface && c->scene->node.enabled &&
		c->scene_surface->node.enabled &&
		(box.x != c->scene->node.x || box.y != c->scene->node.y)) {
		int32_t sx = c->scene_surface->node.x, sy = c->scene_surface->node.y;
		int32_t new_sx = c->isfullscreen ? 0 : (int32_t)c->bw;
		int32_t new_sy = new_sx;
		int32_t old_x = 0, old_y = 0;
		wlr_scene_node_coords(&c->scene->node, &old_x, &old_y);
		struct wlr_box geom = {0}, safe_mon, bridge;
		client_get_geometry(c, &geom);
		struct wlr_box old_mon = {
			.x = c->mon->m.x - old_x - sx + geom.x,
			.y = c->mon->m.y - old_y - sy + geom.y,
			.width = c->mon->m.width,
			.height = c->mon->m.height,
		};
		struct wlr_box new_mon = old_mon;
		new_mon.x -= box.x - c->scene->node.x;
		new_mon.y -= box.y - c->scene->node.y;
		/*
		 * Apply an early conservative clip so content that would spill onto a
		 * neighboring output is hidden before the node moves. The final clip is
		 * applied afterward, relaxing it to the correct visible region.
		 */
		if (sx == new_sx && sy == new_sy && !wlr_box_empty(&c->surface_clip) &&
			wlr_box_intersection(&safe_mon, &old_mon, &new_mon) &&
			wlr_box_intersection(&bridge, &c->surface_clip, &safe_mon)) {
			client_update_wayland_clip(c, &bridge);
		} else {
			c->is_surface_hidden = true;
			client_update_visibility(c);
		}
	}

	wlr_scene_node_set_position(&c->scene->node, box.x, box.y);
	c->animation.current = box;
	c->is_pending_open_animation = false;
	client_set_clip(c, factor);
}

void client_animation_next_tick(Client *c) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	int32_t passed_time = timespec_to_ms(&now) - c->animation.time_started;
	double animation_passed =
		c->animation.duration
			? (double)passed_time / (double)c->animation.duration
			: 1.0;

	int32_t type = c->animation.action == NONE ? MOVE : c->animation.action;
	double factor = find_animation_curve_at(animation_passed, type);

	int32_t width = c->animation.initial.width +
					(c->current.width - c->animation.initial.width) * factor;
	int32_t height = c->animation.initial.height +
					 (c->current.height - c->animation.initial.height) * factor;
	int32_t x = c->animation.initial.x +
				(c->current.x - c->animation.initial.x) * factor;
	int32_t y = c->animation.initial.y +
				(c->current.y - c->animation.initial.y) * factor;

	struct wlr_box box = {
		.x = x,
		.y = y,
		.width = width,
		.height = height,
	};
	client_set_animated_geometry(c, box, factor);

	if (animation_passed >= 1.0) {
		c->animation.action = MOVE;
		c->animation.tagining = false;
		c->animation.running = false;
		c->animation.overining = false;

		if (c->animation.tagouting) {
			c->animation.tagouting = false;
			client_update_visibility(c);
			c->animation.tagouted = true;
			c->animation.current = c->geom;
			client_set_clip(c, 1.0f);
		} else {
			/* Snap to the final box: an interpolated one can be a pixel off,
			 * which leaves X11 content stretched (blurry). */
			client_set_finish_geometry(c);
		}

		Client *pointer_c = NULL;
		double sx, sy;
		node_at_point(server.cursor->x, server.cursor->y, NULL, &pointer_c,
					  NULL, NULL, &sx, &sy);
		struct wlr_surface *surface =
			pointer_c && pointer_c == c ? client_surface(pointer_c) : NULL;

		if (surface && server.selected_monitor &&
			pointer_c == server.selected_monitor->sel &&
			!server.selected_monitor->isoverview) {
			double notify_sx = sx;
			double notify_sy = sy;
#ifdef XWAYLAND
			if (client_is_x11(pointer_c) && config.xwayland_ignore_scale &&
				pointer_c->xwayland_scale > 0.f) {
				notify_sx *= pointer_c->xwayland_scale;
				notify_sy *= pointer_c->xwayland_scale;
			}
#endif
			mango_seat_pointer_notify_enter(server.seat, surface, notify_sx,
											notify_sy);
		}

		c->need_output_flush = false;
	}
}
void init_fadeout_client(Client *c) {
	if (!c->mon || c->mon->iscleanuping || client_is_unmanaged(c))
		return;

	if (!c->scene)
		return;

	if (c->shield_when_capture && server.active_capture_count > 0)
		return;

	if (client_close_animation_type(c) == ANIM_TYPE_NONE)
		return;

	Client *fadeout_client = ecalloc(1, sizeof(*fadeout_client));
	fadeout_client->animation_type_open = ANIM_TYPE_UNSET;
	fadeout_client->animation_type_close = ANIM_TYPE_UNSET;

	c->snapshot_temp_visible = true;
	client_update_visibility(c);
	client_set_border_color(c, config.bordercolor);
	if (c->ov_card_tree) {
		/*
		 * Closing in overview: the fadeout snapshot is based on the
		 * already-scaled card tree. Snapshotting accumulates node coordinates,
		 * but card tree coordinates are relative to (bw,bw), so a direct
		 * snapshot would land near the layer origin; temporarily move the card
		 * tree to the card's absolute screen coordinates before snapshotting.
		 */
		int32_t abs_x = c->animation.current.x + (int32_t)c->bw;
		int32_t abs_y = c->animation.current.y + (int32_t)c->bw;
		wlr_scene_node_set_position(&c->ov_card_tree->node, abs_x, abs_y);
		fadeout_client->scene = wlr_scene_tree_snapshot(
			&c->ov_card_tree->node, server.layers[LyrFadeOut]);
		overview_destroy_card(c);
		c->overview_scene_surface = NULL;
	} else {
		fadeout_client->scene =
			wlr_scene_tree_snapshot(&c->scene->node, server.layers[LyrFadeOut]);
	}
	c->snapshot_temp_visible = false;
	client_update_visibility(c);

	if (!fadeout_client->scene) {
		free(fadeout_client);
		return;
	}

	fadeout_client->animation.duration =
		animation_duration_for_type(CLOSE, config.animation_duration_close);
	fadeout_client->geom = fadeout_client->current =
		fadeout_client->animainit_geom = fadeout_client->animation.initial =
			c->animation.current;
	fadeout_client->mon = c->mon;
	fadeout_client->tags = c->tags;
	fadeout_client->isglobal = c->isglobal;
	fadeout_client->animation_type_close = c->animation_type_close;
	fadeout_client->animation.action = CLOSE;
	fadeout_client->bw = c->bw;
	fadeout_client->no_fade_out = c->no_fade_out;

	fadeout_client->animation.initial.x = 0;
	fadeout_client->animation.initial.y = 0;

	if (client_close_animation_type(c) == ANIM_TYPE_FADE) {
		fadeout_client->current.x = 0;
		fadeout_client->current.y = 0;
		fadeout_client->current.width = 0;
		fadeout_client->current.height = 0;
	} else if (client_close_animation_type(c) == ANIM_TYPE_SLIDE) {
		fadeout_client->current.y =
			c->geom.y + c->geom.height / 2 >= c->mon->m.y + c->mon->m.height / 2
				? c->mon->m.y + c->mon->m.height - c->animation.current.y
				: c->mon->m.y - c->geom.height - c->animation.current.y;
		fadeout_client->current.x = 0;
	} else {
		fadeout_client->current.y =
			(fadeout_client->geom.height -
			 fadeout_client->geom.height * config.zoom_end_ratio) /
			2;
		fadeout_client->current.x =
			(fadeout_client->geom.width -
			 fadeout_client->geom.width * config.zoom_end_ratio) /
			2;
		fadeout_client->current.width =
			fadeout_client->geom.width * config.zoom_end_ratio;
		fadeout_client->current.height =
			fadeout_client->geom.height * config.zoom_end_ratio;
	}

	fadeout_client->animation.time_started = get_now_in_ms();
	/*
	 * The workspace overview composes its own copy of the fadeout snapshot.
	 * Keep the original LyrFadeOut node disabled while wsov is active so it
	 * cannot show through wsov's transparent background.
	 */
	wlr_scene_node_set_enabled(&fadeout_client->scene->node,
							   !workspace_overview_is_active_on(c->mon));
	wl_list_insert(&server.fadeout_clients, &fadeout_client->fadeout_link);

	request_fresh_all_monitors();
}
void client_set_finish_geometry(Client *c) {
	if (!c || !c->scene)
		return;

	wlr_scene_node_set_position(&c->scene->node, c->pending.x, c->pending.y);
	c->animation.current = c->animainit_geom = c->animation.initial =
		c->pending = c->current = c->geom;
	client_set_clip(c, 1.0);
	c->need_output_flush = false;
}
void client_animation_set_progress(Client *c, double p) {
	if (!c || !c->scene)
		return;

	if (p < 0.0)
		p = 0.0;
	if (p > 1.0)
		p = 1.0;

	const struct wlr_box *from = &c->animation.initial;
	const struct wlr_box *to = &c->current;

	int32_t width =
		(int32_t)llround(from->width + (to->width - from->width) * p);
	int32_t height =
		(int32_t)llround(from->height + (to->height - from->height) * p);
	int32_t x = (int32_t)llround(from->x + (to->x - from->x) * p);
	int32_t y = (int32_t)llround(from->y + (to->y - from->y) * p);

	struct wlr_box box = {
		.x = x,
		.y = y,
		.width = width,
		.height = height,
	};
	client_set_animated_geometry(c, box, 1.0f);
}
void client_animation_resume(Client *c, double remaining) {
	if (!c || !c->scene)
		return;

	if (!c->animation.running)
		return;

	if (!config.animations || c->animation.duration == 0 || remaining < 0.05) {
		client_animation_set_progress(c, 1.0);
		c->animation.action = MOVE;
		c->animation.tagining = false;
		c->animation.overining = false;
		c->animation.running = false;
		if (c->animation.tagouting) {
			c->animation.tagouting = false;
			client_update_visibility(c);
			c->animation.tagouted = true;
			c->animation.current = c->geom;
			client_set_clip(c, 1.0f);
		}
		c->need_output_flush = false;
		return;
	}

	c->animation.initial = c->animation.current;
	c->animation.time_started = get_now_in_ms();
	c->animation.running = true;
	c->need_output_flush = true;
	request_fresh_all_monitors();
}
void client_commit(Client *c) {
	c->current = c->pending;

	if (c->animation.should_animate) {
		/* For an in-flight animation, resize() has already copied
		 * animation.current into animainit_geom. Only seed the current frame
		 * for a new animation; otherwise initial must continue from the
		 * current rendered position. */
		if (!c->animation.running)
			c->animation.current = c->animainit_geom;

		c->animation.initial = c->animainit_geom;
		c->animation.time_started = get_now_in_ms();
		c->animation.running = true;
		c->animation.should_animate = false;
	} else {
		if (!c->animation.running) {
			c->animation.current = c->geom;
		}
	}

	// When animation is disabled, set the surface position and size early
	// so pointer_process_motion focus does not hit the surface from the
	// previous frame.
	if (!client_animations_enabled(c))
		client_set_finish_geometry(c);

	request_fresh_all_monitors();
}
void client_set_pending_state(Client *c) {
	if (!c || c->iskilling)
		return;

	if (!client_animations_enabled(c))
		c->animation.should_animate = false;
	else if (c->animation.tagining)
		c->animation.should_animate = true;
	else if (c->animation.action == OVERVIEW &&
			 c->animation.overview_enter_anim_set)
		/* Overview enter animation: force start after setting the zoom; not
		 * forced during pre-arrangement to avoid jitter. */
		c->animation.should_animate = true;
	else if (c == server.grab_client ||
			 (!c->is_pending_open_animation &&
			  wlr_box_equal(&c->current, &c->pending)))
		c->animation.should_animate = false;
	else
		c->animation.should_animate = true;

	if (client_open_animation_type(c) == ANIM_TYPE_NONE &&
		c->animation.action == OPEN)
		c->animation.duration = 0;

	if (server.start_drag_window) {
		c->animation.should_animate = false;
		c->animation.duration = 0;
	}

	if (c->no_animation) {
		c->animation.should_animate = false;
		c->animation.duration = 0;
	}

	client_commit(c);
	c->dirty = true;
}
void resize(Client *c, struct wlr_box geo, ResizeOpts opts) {
	if (!c || !c->mon || !client_surface(c)->mapped)
		return;

	if (!c->mon)
		return;

	c->need_output_flush = true;
	c->dirty = true;

	struct wlr_box *bbox = (opts.interact || c->isfloating || c->isfullscreen)
							   ? &server.scene_geometry
							   : &c->mon->w;
	struct wlr_box clip;

	/* Border state can change with the visible client set during arrange, so
	 * resolve it before geometry normalization adds the border minimum. */
	if (c->no_border || c->iskilling)
		c->bw = 0;
	else if (!c->isfullscreen)
		c->bw = config.borderpx;

	bool hit_no_border = check_hit_no_border(c);
	if (hit_no_border) {
		c->bw = 0;
		c->fake_no_border = true;
	} else {
		c->fake_no_border = false;
	}

	if (is_scroller_layout(c->mon) &&
		(!c->isfloating || c == server.grab_client)) {
		c->geom = geo;
		c->geom.width = MANGO_MAX(1 + 2 * (int32_t)c->bw, c->geom.width);
		c->geom.height = MANGO_MAX(1 + 2 * (int32_t)c->bw, c->geom.height);
	} else {
		c->geom = geo;
		client_set_bounds(c, bbox);
	}

	if (!c->no_size_hint && !c->ismaximizescreen && !c->isfullscreen &&
		c->isfloating) {
		int32_t anchor_right = c->geom.x + c->geom.width;
		int32_t anchor_bottom = c->geom.y + c->geom.height;
		client_set_size_bound(c);
		if (opts.drag_edge & WLR_EDGE_LEFT)
			c->geom.x = anchor_right - c->geom.width;
		if (opts.drag_edge & WLR_EDGE_TOP)
			c->geom.y = anchor_bottom - c->geom.height;
	}

	if (!c->is_pending_open_animation)
		c->animation.begin_fade_in = false;

	if (c->animation.overining) {
		c->animation.action = OVERVIEW;
		c->animation.duration =
			animation_duration_for_type(TAG, config.animation_duration_tag);
	} else if (c->animation.action == OPEN && !c->animation.tagining &&
			   !c->animation.tagouting && wlr_box_equal(&c->geom, &c->current))
		; /* keep current action */
	else if (c->animation.tagouting) {
		c->animation.duration =
			animation_duration_for_type(TAG, config.animation_duration_tag);
		c->animation.action = TAG;
	} else if (c->animation.tagining) {
		c->animation.duration =
			animation_duration_for_type(TAG, config.animation_duration_tag);
		c->animation.action = TAG;
	} else if (c->is_pending_open_animation) {
		c->animation.duration =
			animation_duration_for_type(OPEN, config.animation_duration_open);
		c->animation.action = OPEN;
	} else {
		c->animation.duration =
			animation_duration_for_type(MOVE, config.animation_duration_move);
		c->animation.action = MOVE;
	}

	if (c->animation.tagouting)
		c->animainit_geom = c->animation.current;
	else if (c->animation.tagining) {
		c->animainit_geom.height = c->animation.current.height;
		c->animainit_geom.width = c->animation.current.width;
	} else if (c->is_pending_open_animation)
		set_client_open_animation(c, c->geom);
	else
		c->animainit_geom = c->animation.current;

	if (!c->mon->isoverview)
		c->configure_serial =
			client_set_size(c, c->geom.width - 2 * c->bw,
							c->geom.height - 2 * c->bw, opts.force_configure);

	if (c->configure_serial != 0)
		c->mon->resizing_count_pending++;

	if (c == server.grab_client) {
		struct ivec2 offsets = compute_edge_offsets(c);

		c->animation.running = false;
		c->animation.tagining = false;
		c->animation.tagouting = false;
		c->need_output_flush = false;
		c->animainit_geom = c->current = c->pending = c->animation.current =
			c->geom;
		wlr_scene_node_set_position(&c->scene->node, c->geom.x, c->geom.y);

		client_draw_border(c, offsets);
		client_get_clip(c, &clip);
		client_draw_group_bar(c, offsets);
		client_draw_tabbar(c, offsets);
		client_draw_shadow(c, offsets);

		struct ivec2 surface_clip_offset = clip_to_hide(c, &clip, offsets);
		client_draw_shield(c, surface_clip_offset);
		client_draw_dim(c, surface_clip_offset);
		client_draw_blur(c, surface_clip_offset);

		if (client_is_x11(c))
			client_update_xwayland_clip(c, &clip);
		else
			client_update_wayland_clip(c, &clip);
		return;
	}

	if (!c->animation.tagouting && !c->iskilling)
		c->pending = c->geom;

	if (c->swallowing && c->animation.action == OPEN)
		c->animainit_geom = c->swallowing->animation.current;

	if (c->swallowdby)
		c->animainit_geom = c->geom;

	if ((c->isglobal || c->isunglobal) && c->isfloating &&
		c->animation.action == TAG)
		c->animainit_geom = c->geom;

	if (c->scratchpad_switching_mon && c->isfloating)
		c->animainit_geom = c->geom;

	if (!opts.skip_ov_enter_anim && c->mon->isoverview &&
		c->animation.overining && !c->animation.overview_enter_anim_set) {
		if (client_gesture_driven(c)) {
			set_overview_enter_animation(c);
			c->animation.overining = false;
			c->animation.overview_enter_anim_set = true;
		} else {
			c->animation.overining = false;
			if (c != c->mon->sel && c->animation.action == OVERVIEW) {
				c->animation.overview_enter_anim_set = true;
				set_overview_enter_animation(c);
			}
		}
	}

	client_set_pending_state(c);
	if (opts.skip_animation) {
		c->animation.running = false;
		c->animation.should_animate = false;
		c->animation.duration = 0;
		c->animation.tagining = false;
		c->animation.tagouting = false;
		c->animation.action = MOVE;
		client_set_finish_geometry(c);
	}
	client_update_border_color(c);
}

bool client_draw_fadeout_frame(Client *c) {
	if (!c)
		return false;

	fadeout_client_animation_next_tick(c);
	return true;
}

void client_start_focus_animation(Client *c, bool focused) {
	float *border_color = get_border_color(c);
	float *dim_color = get_dim_color(c);

	c->opacity_animation.duration =
		animation_duration_for_type(FOCUS, config.animation_duration_focus);
	c->opacity_animation.target_opacity =
		focused ? c->focused_opacity : c->unfocused_opacity;
	memcpy(c->opacity_animation.target_border_color, border_color,
		   sizeof(c->opacity_animation.target_border_color));
	memcpy(c->opacity_animation.target_dim_color, dim_color,
		   sizeof(c->opacity_animation.target_dim_color));
	c->opacity_animation.initial_opacity = c->opacity_animation.current_opacity;
	memcpy(c->opacity_animation.initial_border_color,
		   c->opacity_animation.current_border_color,
		   sizeof(c->opacity_animation.initial_border_color));
	memcpy(c->opacity_animation.initial_dim_color,
		   c->opacity_animation.current_dim_color,
		   sizeof(c->opacity_animation.initial_dim_color));
	c->opacity_animation.time_started = get_now_in_ms();
	c->opacity_animation.running = true;
}

static void client_interpolate_focus_animation(Client *c,
											   double linear_progress) {
	double eased_progress = find_animation_curve_at(linear_progress, FOCUS);

	c->opacity_animation.current_opacity =
		c->opacity_animation.initial_opacity +
		(c->opacity_animation.target_opacity -
		 c->opacity_animation.initial_opacity) *
			eased_progress;

	for (int32_t i = 0; i < 4; i++) {
		c->opacity_animation.current_border_color[i] =
			c->opacity_animation.initial_border_color[i] +
			(c->opacity_animation.target_border_color[i] -
			 c->opacity_animation.initial_border_color[i]) *
				eased_progress;
		c->opacity_animation.current_dim_color[i] =
			c->opacity_animation.initial_dim_color[i] +
			(c->opacity_animation.target_dim_color[i] -
			 c->opacity_animation.initial_dim_color[i]) *
				eased_progress;
	}
}

bool client_step_focus_animation(Client *c, double linear_progress) {
	client_interpolate_focus_animation(c, linear_progress);

	client_set_opacity(c, c->opacity_animation.current_opacity);
	client_set_state_colors(c, c->opacity_animation.current_border_color,
							c->opacity_animation.current_dim_color);

	c->opacity_animation.running = linear_progress < 1.0;
	return c->opacity_animation.running;
}

void client_set_unfocused_opacity_animation(Client *c) {
	wlr_scene_node_raise_to_top(&c->border->node);
	if (!config.animations) {
		client_update_border_color(c);
		return;
	}

	client_start_focus_animation(c, false);
}
void client_set_focused_opacity_animation(Client *c) {
	wlr_scene_node_lower_to_bottom(&c->border->node);
	if (c->shadow) {
		wlr_scene_node_lower_to_bottom(&c->shadow->node);
	}

	if (!config.animations) {
		client_update_border_color(c);
		return;
	}

	client_start_focus_animation(c, true);
}

bool client_set_focus_opacity(Client *c) {
	if (config.blur && !c->no_blur && c->blur_opacity != 1.0f &&
		c->animation.action != OPEN) {
		c->blur_opacity = 1.0f;
		wlr_scene_blur_set_strength(c->blur, 1.0f);
		wlr_scene_blur_set_alpha(c->blur, 1.0f);
	}

	float *border_color = get_border_color(c);
	if (c->isfullscreen) {
		c->opacity_animation.running = false;
		client_set_opacity(c, 1);
	} else if (c->animation.running && c->animation.action == OPEN) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);

		int32_t passed_time = timespec_to_ms(&now) - c->animation.time_started;
		double linear_progress =
			c->animation.duration
				? (double)passed_time / (double)c->animation.duration
				: 1.0;

		double opacity_eased_progress =
			find_animation_curve_at(linear_progress, OPAFADEIN);
		float percent = config.animation_fade_in && !c->no_fade_in
							? opacity_eased_progress
							: 1.0;
		float opacity =
			(server.selected_monitor && c == server.selected_monitor->sel)
				? c->focused_opacity
				: c->unfocused_opacity;
		float target_opacity = percent * (1.0 - config.fadein_begin_opacity) +
							   config.fadein_begin_opacity;

		if (config.animations && c->opacity_animation.running) {
			int32_t focus_passed =
				timespec_to_ms(&now) - c->opacity_animation.time_started;
			double focus_progress =
				c->opacity_animation.duration
					? (double)focus_passed /
						  (double)c->opacity_animation.duration
					: 1.0;

			client_interpolate_focus_animation(c, focus_progress);
			opacity = c->opacity_animation.current_opacity;
			if (focus_progress >= 1.0) {
				c->opacity_animation.running = false;
			}
		} else {
			memcpy(c->opacity_animation.current_border_color,
				   c->opacity_animation.target_border_color,
				   sizeof(c->opacity_animation.current_border_color));
			memcpy(c->opacity_animation.current_dim_color,
				   c->opacity_animation.target_dim_color,
				   sizeof(c->opacity_animation.current_dim_color));
		}

		if (target_opacity > opacity)
			target_opacity = opacity;

		c->opacity_animation.current_opacity = target_opacity;
		client_set_opacity(c, target_opacity);
		if (config.blur && !c->no_blur && !client_blur_uses_wallpaper(c)) {
			float blur_val = MIN(percent * (1.0 - config.fadein_begin_opacity) +
									 config.fadein_begin_opacity,
								 1.0);
			c->blur_opacity = blur_val;
			wlr_scene_blur_set_strength(c->blur, blur_val);
			wlr_scene_blur_set_alpha(c->blur, blur_val);
		}
		client_set_state_colors(c, c->opacity_animation.current_border_color,
								c->opacity_animation.current_dim_color);
	} else if (config.animations && c->opacity_animation.running) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);

		int32_t passed_time =
			timespec_to_ms(&now) - c->opacity_animation.time_started;
		double linear_progress =
			c->opacity_animation.duration
				? (double)passed_time / (double)c->opacity_animation.duration
				: 1.0;

		if (client_step_focus_animation(c, linear_progress))
			return true;
	} else if (server.selected_monitor && c == server.selected_monitor->sel) {
		c->opacity_animation.running = false;
		c->opacity_animation.current_opacity = c->focused_opacity;
		memcpy(c->opacity_animation.current_border_color, border_color,
			   sizeof(c->opacity_animation.current_border_color));
		memcpy(c->opacity_animation.current_dim_color, get_dim_color(c),
			   sizeof(c->opacity_animation.current_dim_color));
		client_set_opacity(c, c->focused_opacity);
	} else {
		c->opacity_animation.running = false;
		c->opacity_animation.current_opacity = c->unfocused_opacity;
		memcpy(c->opacity_animation.current_border_color, border_color,
			   sizeof(c->opacity_animation.current_border_color));
		memcpy(c->opacity_animation.current_dim_color, get_dim_color(c),
			   sizeof(c->opacity_animation.current_dim_color));
		client_set_opacity(c, c->unfocused_opacity);
	}

	return false;
}

bool client_draw_frame(Client *c) {
	bool need_next_tick = false;
	bool force_render = false;

	if (!c || !client_surface(c)->mapped)
		return false;

	if (c->drag_card_tree) {
		bool need_more_frames = client_set_focus_opacity(c);
		client_drag_card_layout(c);
		return need_more_frames;
	}

	// always render when scene is disabled
	if (c->force_render && !c->scene->node.enabled) {
		force_render = client_force_render(c);
		need_next_tick = force_render || need_next_tick;
	}

	if (server.gesture_drive_active && c->mon == server.gesture_drive_mon &&
		c->animation.running && c->need_output_flush) {
		return client_set_focus_opacity(c);
	}

	if (!c->need_output_flush)
		return client_set_focus_opacity(c) || need_next_tick;

	if (config.animations && c->animation.running) {
		need_next_tick = true;
		client_animation_next_tick(c);
	} else {
		client_set_finish_geometry(c);
	}

	bool need_fade_focus = client_set_focus_opacity(c);

	return need_next_tick || need_fade_focus;
}
