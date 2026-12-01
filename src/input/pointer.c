#include "mango/input/pointer.h"
#include "mango/animation/client.h"
#include "mango/common/input-event-codes.h"
#include "mango/common/log.h"
#include "mango/common/scene_node.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/dispatch/bind.h"
#include "mango/input/device.h"
#include "mango/input/keyboard.h"
#include "mango/input/seat.h"
#include "mango/input/trackpad.h"
#include "mango/ipc/ipc.h"
#include "mango/layout/arrange.h"
#include "mango/layout/dwindle.h"
#include "mango/layout/layout.h"
#include "mango/layout/scroll.h"
#include "mango/manage/client.h"
#include "mango/manage/layer.h"
#include "mango/manage/misc.h"
#include "mango/manage/monitor.h"
#include "mango/manage/tab.h"
#include "mango/overview/overview.h"
#include "mango/switcher/switcher.h"
#include "mango/workspace_overview/workspace_overview.h"
#include <scenefx/types/wlr_scene.h>
#include <wlr/backend/libinput.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_pointer_gestures_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#ifdef XWAYLAND
#include <wlr/xwayland.h>
#endif
#include <wlr/util/edges.h>
#include <wlr/util/region.h>
#include <wlr/xcursor.h>

static struct LastCursor last_cursor;
static bool wsov_direct_layer_pointer_pressed;

static bool pointer_wsov_direct_layer_at(double x, double y,
										 struct wlr_surface **surface,
										 double *sx, double *sy) {
	LayerSurface *layer = NULL;
	struct wlr_surface *hit_surface = NULL;
	double hit_x = 0, hit_y = 0;

	if (!workspace_overview_is_active())
		return false;

	node_at_point(x, y, &hit_surface, NULL, &layer, NULL, &hit_x, &hit_y);
	if (!layer || !hit_surface ||
		!workspace_overview_is_active_on(layer->mon) ||
		layer->layer_surface->current.layer < ZWLR_LAYER_SHELL_V1_LAYER_TOP) {
		return false;
	}

	if (surface)
		*surface = hit_surface;
	if (sx)
		*sx = hit_x;
	if (sy)
		*sy = hit_y;
	return true;
}

static double pointer_surface_scale(Client *c) {
#ifdef XWAYLAND
	if (c && client_is_x11(c) && config.xwayland_ignore_scale &&
		c->xwayland_scale > 0.f) {
		return c->xwayland_scale;
	}
#endif
	return 1.0;
}

static void
pointer_constraint_sync_region(struct wlr_pointer_constraint_v1 *constraint) {
	if (!constraint) {
		return;
	}
	if (pixman_region32_not_empty(&constraint->current.region)) {
		pixman_region32_intersect(&constraint->region,
								  &constraint->surface->input_region,
								  &constraint->current.region);
	} else {
		pixman_region32_copy(&constraint->region,
							 &constraint->surface->input_region);
	}
}

static void pointer_region_closest_point(pixman_region32_t *region, double x,
										 double y, double *cx, double *cy) {
	int nrects = 0;
	pixman_box32_t *rects = pixman_region32_rectangles(region, &nrects);
	double best_dist = 0;

	*cx = x;
	*cy = y;
	for (int i = 0; i < nrects; i++) {
		double px = MANGO_MIN(MANGO_MAX(x, rects[i].x1), rects[i].x2 - 1);
		double py = MANGO_MIN(MANGO_MAX(y, rects[i].y1), rects[i].y2 - 1);
		double dist = (px - x) * (px - x) + (py - y) * (py - y);
		if (i == 0 || dist < best_dist) {
			best_dist = dist;
			*cx = px;
			*cy = py;
		}
	}
}

static struct wlr_box pointer_client_warp_box(Client *c) {
	struct wlr_box box = c->animation.current;
	if (box.width <= 0 || box.height <= 0 || box.x < c->geom.x ||
		box.y < c->geom.y || box.x + box.width > c->geom.x + c->geom.width ||
		box.y + box.height > c->geom.y + c->geom.height) {
		box = c->geom;
	}
	return box;
}

static bool
pointer_constraint_hint_position(struct wlr_pointer_constraint_v1 *constraint,
								 Client *c, double *lx, double *ly) {
	if (!c || !constraint || !constraint->current.cursor_hint.enabled) {
		return false;
	}

	struct wlr_box box = pointer_client_warp_box(c);
	double scale = pointer_surface_scale(c);
	double x = box.x + c->bw + constraint->current.cursor_hint.x / scale;
	double y = box.y + c->bw + constraint->current.cursor_hint.y / scale;
	if (!wlr_box_contains_point(&c->geom, x, y)) {
		return false;
	}
	if (c->mon) {
		wlr_box_closest_point(&c->mon->m, x, y, &x, &y);
	}
	*lx = x;
	*ly = y;
	return true;
}

static bool pointer_locked_constraint_applies(
	Client *c, struct wlr_pointer_constraint_v1 *constraint) {
	if (!c || pixman_region32_empty(&constraint->region)) {
		return true;
	}

	double scale = pointer_surface_scale(c);
	struct wlr_box box = pointer_client_warp_box(c);
	double sx = (server.cursor->x - box.x - c->bw) * scale;
	double sy = (server.cursor->y - box.y - c->bw) * scale;
	return pixman_region32_contains_point(&constraint->region, floor(sx),
										  floor(sy), NULL);
}

static bool pointer_locked_applied = false;

static bool pointer_hint_applied = false;
static double pointer_hint_x = 0, pointer_hint_y = 0;

static void
pointer_follow_constraint_hint(struct wlr_pointer_constraint_v1 *constraint,
							   Client *c) {
	double lx, ly;
	if (!pointer_constraint_hint_position(constraint, c, &lx, &ly)) {
		return;
	}
	if (pointer_hint_applied && pointer_hint_x == lx && pointer_hint_y == ly) {
		return;
	}
	pointer_hint_applied = true;
	pointer_hint_x = lx;
	pointer_hint_y = ly;
	wlr_cursor_warp(server.cursor, NULL, lx, ly);
	mango_seat_pointer_warp(constraint->seat,
							constraint->current.cursor_hint.x,
							constraint->current.cursor_hint.y);
}

static bool pointer_cursor_outside_client(Client *c) {
	struct wlr_box box = pointer_client_warp_box(c);
	return server.cursor->x < box.x || server.cursor->y < box.y ||
		   server.cursor->x >= box.x + box.width ||
		   server.cursor->y >= box.y + box.height;
}

static bool pointer_node_enabled(struct wlr_scene_node *node) {
	for (; node; node = node->parent ? &node->parent->node : NULL) {
		if (!node->enabled) {
			return false;
		}
	}
	return true;
}

static bool pointer_client_visible(Client *c) {
	return c && c->mon && !c->mon->isoverview &&
		   !mango_overview_blocks_client_input_on(c->mon) &&
		   client_surface(c)->mapped && VISIBLEON(c, c->mon);
}

static Client *confine_pointer_last = NULL;

#define CONFINE_POINTER_MARGIN 5

static Client *pointer_confine_rule_client(void) {
	Client *c = NULL;
	struct wlr_surface *keyboard_focus =
		server.seat->keyboard_state.focused_surface;

	if (keyboard_focus) {
		toplevel_from_wlr_surface(keyboard_focus, &c, NULL);
	}
	if (!keyboard_focus && !c && server.selected_monitor) {
		c = server.selected_monitor->sel;
	}

	if (!c || !c->confine_pointer || !client_surface(c)->mapped || !c->mon ||
		c->mon->isoverview ||
		mango_overview_blocks_client_input_on(c->mon) || c->isminimized ||
		!VISIBLEON(c, c->mon) || !pointer_node_enabled(&c->scene->node)) {
		return NULL;
	}
	return c;
}

void pointer_check_confine_client(void) {
	Client *c = pointer_confine_rule_client();

	if (c && c != confine_pointer_last && pointer_cursor_outside_client(c)) {
		struct wlr_box box = pointer_client_warp_box(c);
		wlr_cursor_warp(server.cursor, NULL, box.x + box.width / 2.0,
						box.y + box.height / 2.0);
	}
	confine_pointer_last = c;
}

void pointer_client_destroyed(Client *c) {
	if (confine_pointer_last == c) {
		confine_pointer_last = NULL;
	}
}

void pointer_client_replaced(Client *old, Client *new) {
	if (!old || !new || old == new)
		return;

	if (server.grab_client == old)
		server.grab_client = new;

	if (server.drop_client == old) {
		bool draw = old->enable_drop_area_draw;
		old->enable_drop_area_draw = false;
		new->enable_drop_area_draw = draw;
		server.drop_client = new;
	}

	if (server.group_bar_drag_client == old)
		server.group_bar_drag_client = new;

	if (server.group_bar_hover && server.group_bar_hover == old->group_bar) {
		mango_bar_decoration_set_close_hover(server.group_bar_hover, false);
		server.group_bar_hover = NULL;
	}
}

static bool pointer_constraint_surface_visible(
	struct wlr_pointer_constraint_v1 *constraint) {
	Client *c = NULL;
	LayerSurface *l = NULL;

	toplevel_from_wlr_surface(constraint->surface, &c, &l);
	if (c) {
		return pointer_client_visible(c);
	}
	if (l && l->scene) {
		return pointer_node_enabled(&l->scene->node);
	}
	return false;
}

static bool pointer_surface_roots_match(struct wlr_surface *a,
										struct wlr_surface *b) {
	return a && b &&
		   wlr_surface_get_root_surface(a) == wlr_surface_get_root_surface(b);
}

static bool pointer_layer_has_keyboard_focus(void) {
	struct wlr_surface *focus = server.seat->keyboard_state.focused_surface;
	LayerSurface *layer = NULL;
	return focus &&
		   toplevel_from_wlr_surface(focus, NULL, &layer) == LayerShell &&
		   layer;
}

static bool pointer_constraint_activation_allowed(
	struct wlr_pointer_constraint_v1 *constraint,
	struct wlr_surface *pointer_surface) {
	/*
	 * A constraint belongs to the surface the pointer is actually on, not to
	 * selected_monitor->sel. Toplevel locks also stop while a layer-shell
	 * surface owns keyboard focus.
	 */
	if (!constraint ||
		!pointer_surface_roots_match(constraint->surface, pointer_surface) ||
		!pointer_constraint_surface_visible(constraint))
		return false;

	Client *c = NULL;
	toplevel_from_wlr_surface(constraint->surface, &c, NULL);
	return !(c && pointer_layer_has_keyboard_focus());
}

static void pointer_deactivate_active_constraint(void) {
	if (!server.active_constraint)
		return;
	wlr_pointer_constraint_v1_send_deactivated(server.active_constraint);
	server.active_constraint = NULL;
	pointer_locked_applied = false;
	pointer_hint_applied = false;
}

static void pointer_sync_active_constraint_at(double x, double y) {
	if (!server.active_constraint)
		return;

	/* Resolve the new target before a locked constraint can consume motion. */
	struct wlr_surface *surface = NULL;
	node_at_point(x, y, &surface, NULL, NULL, NULL, NULL, NULL);
	if (!pointer_constraint_activation_allowed(server.active_constraint, surface))
		pointer_deactivate_active_constraint();
}

static void
pointer_warp_into_constraint(struct wlr_pointer_constraint_v1 *constraint,
							 Client *c) {
	if (!c || !c->mon || c->mon->isoverview ||
		!pointer_constraint_surface_visible(constraint)) {
		return;
	}

	double lx, ly;
	if (pointer_constraint_hint_position(constraint, c, &lx, &ly) &&
		pointer_cursor_outside_client(c)) {

		wlr_cursor_warp(server.cursor, NULL, lx, ly);
		return;
	}

	double scale = pointer_surface_scale(c);
	pixman_region32_t *region = &constraint->region;
	struct wlr_box box = pointer_client_warp_box(c);
	double sx = (server.cursor->x - box.x - c->bw) * scale;
	double sy = (server.cursor->y - box.y - c->bw) * scale;
	if (pixman_region32_empty(region) ||
		pixman_region32_contains_point(region, floor(sx), floor(sy), NULL)) {
		return;
	}

	double cx, cy;
	pointer_region_closest_point(region, sx, sy, &cx, &cy);

	wlr_cursor_warp(server.cursor, NULL, box.x + c->bw + cx / scale,
					box.y + c->bw + cy / scale);
}

static Client *
pointer_confine_client(struct wlr_pointer_constraint_v1 **constraint_out) {
	struct wlr_pointer_constraint_v1 *constraint = server.active_constraint;
	Client *c = NULL;

	if (constraint) {
		toplevel_from_wlr_surface(constraint->surface, &c, NULL);
		if (pointer_constraint_activation_allowed(
				constraint, server.seat->pointer_state.focused_surface)) {
			*constraint_out = constraint;
			return c;
		}

		pointer_deactivate_active_constraint();
		*constraint_out = NULL;
		return NULL;
	}

	*constraint_out = NULL;
	return NULL;
}

void toggle_hotarea(int32_t x_root, int32_t y_root) {
	// Computes the hot-area coordinates in the lower-left corner; supports
	// multiple monitors.
	Arg arg = {0};

	// At startup selected_monitor may be NULL while the mouse is already in the
	// hot area, so this must be checked to avoid a crash.
	if (!server.selected_monitor)
		return;

	if (server.grab_client)
		return;

	if (config.hotarea_disable_on_fullscreen == 1) {
		Client *focused = server.selected_monitor->sel;
		if (focused && focused->isfullscreen &&
			VISIBLEON(focused, server.selected_monitor)) {
			server.selected_monitor->is_in_hotarea = 0;
			return;
		}
	}

	// Computes different hot-area coordinates for each hot corner.
	int32_t hx, hy;

	switch (config.hotarea_corner) {
	case BOTTOM_RIGHT: // Bottom-right corner
		hx = server.selected_monitor->m.x + server.selected_monitor->m.width -
			 config.hotarea_size;
		hy = server.selected_monitor->m.y + server.selected_monitor->m.height -
			 config.hotarea_size;
		break;
	case TOP_LEFT: // Top-left corner
		hx = server.selected_monitor->m.x + config.hotarea_size;
		hy = server.selected_monitor->m.y + config.hotarea_size;
		break;
	case TOP_RIGHT: // Top-right corner
		hx = server.selected_monitor->m.x + server.selected_monitor->m.width -
			 config.hotarea_size;
		hy = server.selected_monitor->m.y + config.hotarea_size;
		break;
	case BOTTOM_LEFT: // Bottom-left corner (default)
	default:
		hx = server.selected_monitor->m.x + config.hotarea_size;
		hy = server.selected_monitor->m.y + server.selected_monitor->m.height -
			 config.hotarea_size;
		break;
	}

	// Checks whether the pointer is inside the hot area.
	int in_hotarea = 0;

	switch (config.hotarea_corner) {
	case BOTTOM_RIGHT: // Bottom-right corner
		in_hotarea = (y_root > hy && x_root > hx &&
					  x_root <= (server.selected_monitor->m.x +
								 server.selected_monitor->m.width) &&
					  y_root <= (server.selected_monitor->m.y +
								 server.selected_monitor->m.height));
		break;
	case TOP_LEFT: // Top-left corner
		in_hotarea = (y_root < hy && x_root < hx &&
					  x_root >= server.selected_monitor->m.x &&
					  y_root >= server.selected_monitor->m.y);
		break;
	case TOP_RIGHT: // Top-right corner
		in_hotarea = (y_root < hy && x_root > hx &&
					  x_root <= (server.selected_monitor->m.x +
								 server.selected_monitor->m.width) &&
					  y_root >= server.selected_monitor->m.y);
		break;
	case BOTTOM_LEFT: // Bottom-left corner (default)
	default:
		in_hotarea = (y_root > hy && x_root < hx &&
					  x_root >= server.selected_monitor->m.x &&
					  y_root <= (server.selected_monitor->m.y +
								 server.selected_monitor->m.height));
		break;
	}

	if (config.enable_hotarea == 1 &&
		server.selected_monitor->is_in_hotarea == 0 && in_hotarea) {
		/* Hot-area entry: uses the normal grid layout. */
		server.selected_monitor->ov_normal_mode = 1;
		toggle_overview(&arg);
		server.selected_monitor->is_in_hotarea = 1;
	} else if (config.enable_hotarea == 1 &&
			   server.selected_monitor->is_in_hotarea == 1 && !in_hotarea) {
		server.selected_monitor->is_in_hotarea = 0;
	}
}

void // Mouse scroll wheel event
handle_cursor_axis(struct wl_listener *listener, void *data) {
	/* This event is forwarded by the cursor when a pointer emits an axis event,
	 * for example when you move the scroll wheel. */
	struct wlr_pointer_axis_event *event = data;
	ipc_notify_device_event(&event->pointer->base);
	uint32_t mods;
	AxisBinding *a;
	int32_t ji;
	uint32_t adir;
	double target_scroll_factor;
	bool is_trackpad;
	// IDLE_NOTIFY_ACTIVITY;
	pointer_cursor_activity();
	wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);

	if (check_trackpad_disabled(event->pointer)) {
		return;
	}

	is_trackpad = pointer_is_trackpad(event->pointer);
	mods = keyboard_hard_modifiers();
	if (CLEANMASK(mods) == 0 && workspace_overview_handle_axis(event)) {
		return;
	}

	if (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL)
		adir = event->delta > 0 ? AxisDown : AxisUp;
	else
		adir = event->delta > 0 ? AxisRight : AxisLeft;

	if (!is_trackpad) {
		for (ji = 0; ji < config.axis_bindings_count; ji++) {
			a = &config.axis_bindings[ji];
			if ((a->iscommonmode ||
				 (a->isdefaultmode && server.key_mode.isdefault) ||
				 (strcmp(server.key_mode.mode, a->mode) == 0)) &&
				CLEANMASK(mods) == CLEANMASK(a->mod) && // Same modifier set
				(a->dir == ALLDIR || adir == a->dir) &&
				a->func) { // Wheel direction matches and a handler exists

				keyboard_cancel_pending_release_bind();
				if (event->time_msec - server.axis_apply_time >
						config.axis_bind_apply_timeout ||
					server.axis_apply_dir * event->delta < 0) {
					a->func(&a->arg);
					server.axis_apply_time = event->time_msec;
					server.axis_apply_dir = event->delta > 0 ? 1 : -1;
				} else {
					server.axis_apply_dir = event->delta > 0 ? 1 : -1;
					server.axis_apply_time = event->time_msec;
				}
				return; // If matched, do not forward this scroll event to the
						// client.
			}
		}
	}

	target_scroll_factor =
		is_trackpad ? config.trackpad_scroll_factor : config.axis_scroll_factor;

	mango_seat_pointer_notify_axis(
		server.seat, // Forwards the scroll event to the focused client (the
					 // window).
		event->time_msec, event->orientation,
		event->delta * target_scroll_factor,
		roundf(event->delta_discrete * target_scroll_factor), event->source,
		event->relative_direction);
}

void // Mouse button event
handle_cursor_button(struct wl_listener *listener, void *data) {
	struct wlr_pointer_button_event *event = data;

	ipc_notify_device_event(&event->pointer->base);

	if (!pointer_process_button_press(event))
		mango_seat_pointer_notify_button(server.seat, event->time_msec,
										 event->button, event->state);
}

void handle_last_cursor_surface_destroy(struct wl_listener *listener,
										void *data) {
	last_cursor.surface = NULL;
	wl_list_remove(&listener->link);
}

void handle_request_set_cursor_shape(struct wl_listener *listener, void *data) {
	struct wlr_cursor_shape_manager_v1_request_set_shape_event *event = data;
	if (server.cursor_mode != CurNormal && server.cursor_mode != CurPressed)
		return;
	/* While the resize strip owns the cursor keep showing it: the client
	 * gets the cursor back, and re-sends it, once the strip is left. */
	if (server.hover_resize_edge)
		return;
	/* This can be sent by any client, so we check to make sure this one is
	 * actually has pointer focus first. If so, we can tell the cursor to
	 * use the provided cursor shape. */
	if (event->seat_client == server.seat->pointer_state.focused_client) {
		/* Remove surface destroy listener if active */
		if (last_cursor.surface &&
			server.last_cursor_surface_destroy_listener.link.prev != NULL)
			wl_list_remove(&server.last_cursor_surface_destroy_listener.link);

		last_cursor.shape = event->shape;
		last_cursor.surface = NULL;
		if (!server.cursor_hidden)
			wlr_cursor_set_xcursor(server.cursor, server.cursor_manager,
								   wlr_cursor_shape_v1_name(event->shape));
	}
}
void pointer_set_accel(struct libinput_device *device, bool natural_scrolling,
					   uint32_t mouse_accel_profile, double mouse_accel_speed) {
	libinput_device_config_scroll_set_natural_scroll_enabled(device,
															 natural_scrolling);
	if (mouse_accel_profile &&
		libinput_device_config_accel_is_available(device)) {
		libinput_device_config_accel_set_profile(device, mouse_accel_profile);
		libinput_device_config_accel_set_speed(device, mouse_accel_speed);
	} else {
		// profile cannot be directly applied to 0, need to set to 1 first
		libinput_device_config_accel_set_profile(device, 1);
		libinput_device_config_accel_set_profile(device, 0);
		libinput_device_config_accel_set_speed(device, 0);
	}
}

void configure_pointer(struct wlr_input_device *wlr_device,
					   struct libinput_device *device) {
	ConfigDeviceRule *rule = find_device_rule(wlr_device);
	bool is_trackpad = libinput_device_config_tap_get_finger_count(device) > 0;

	/*
	 * devicerule takes priority; falls back to the global config when unset
	 * (trackpad_* for trackpads, mouse_* for mice).
	 */
	int32_t tap_to_click = rule && rule->tap_to_click != -1
							   ? rule->tap_to_click
							   : config.tap_to_click;
	int32_t tap_and_drag = rule && rule->tap_and_drag != -1
							   ? rule->tap_and_drag
							   : config.tap_and_drag;
	int32_t drag_lock =
		rule && rule->drag_lock != -1 ? rule->drag_lock : config.drag_lock;
	uint32_t button_map = rule && rule->button_map != UINT32_MAX
							  ? rule->button_map
							  : config.button_map;
	int32_t natural_scrolling =
		rule && rule->natural_scrolling != -1
			? rule->natural_scrolling
			: (is_trackpad ? config.trackpad_natural_scrolling
						   : config.mouse_natural_scrolling);
	uint32_t accel_profile = rule && rule->accel_profile != -1
								 ? (uint32_t)rule->accel_profile
								 : (is_trackpad ? config.trackpad_accel_profile
												: config.mouse_accel_profile);
	double accel_speed = rule && !isnan(rule->accel_speed)
							 ? rule->accel_speed
							 : (is_trackpad ? config.trackpad_accel_speed
											: config.mouse_accel_speed);
	int32_t disable_while_typing = rule && rule->disable_while_typing != -1
									   ? rule->disable_while_typing
									   : config.trackpad_disable_while_typing;
	int32_t left_handed = rule && rule->left_handed != -1 ? rule->left_handed
						  : is_trackpad ? config.trackpad_left_handed
										: config.mouse_left_handed;
	int32_t middle_button_emulation =
		rule && rule->middle_button_emulation != -1
			? rule->middle_button_emulation
		: is_trackpad ? config.trackpad_middle_button_emulation
					  : config.mouse_middle_button_emulation;
	uint32_t scroll_method = rule && rule->scroll_method != UINT32_MAX
								 ? rule->scroll_method
							 : is_trackpad ? config.trackpad_scroll_method
										   : config.mouse_scroll_method;
	uint32_t scroll_button = rule && rule->scroll_button != UINT32_MAX
								 ? rule->scroll_button
							 : is_trackpad ? config.trackpad_scroll_button
										   : config.mouse_scroll_button;
	uint32_t click_method = rule && rule->click_method != UINT32_MAX
								? rule->click_method
							: is_trackpad ? config.trackpad_click_method
										  : config.mouse_click_method;
	uint32_t send_events_mode = rule && rule->send_events_mode != UINT32_MAX
									? rule->send_events_mode
								: is_trackpad ? config.trackpad_send_events_mode
											  : config.mouse_send_events_mode;

	if (libinput_device_config_tap_get_finger_count(device)) {
		libinput_device_config_tap_set_enabled(device, tap_to_click);
		libinput_device_config_tap_set_drag_enabled(device, tap_and_drag);
		libinput_device_config_tap_set_drag_lock_enabled(device, drag_lock);
		libinput_device_config_tap_set_button_map(device, button_map);
	}
	pointer_set_accel(device, natural_scrolling, accel_profile, accel_speed);

	if (libinput_device_config_dwt_is_available(device))
		libinput_device_config_dwt_set_enabled(device, disable_while_typing);

	if (libinput_device_config_left_handed_is_available(device))
		libinput_device_config_left_handed_set(device, left_handed);

	if (libinput_device_config_middle_emulation_is_available(device))
		libinput_device_config_middle_emulation_set_enabled(
			device, middle_button_emulation);

	if (libinput_device_config_scroll_get_methods(device) !=
		LIBINPUT_CONFIG_SCROLL_NO_SCROLL)
		libinput_device_config_scroll_set_method(device, scroll_method);
	if (libinput_device_config_scroll_get_methods(device) ==
		LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN)
		libinput_device_config_scroll_set_button(device, scroll_button);

	if (libinput_device_config_click_get_methods(device) !=
		LIBINPUT_CONFIG_CLICK_METHOD_NONE)
		libinput_device_config_click_set_method(device, click_method);

	if (libinput_device_config_send_events_get_modes(device))
		libinput_device_config_send_events_set_mode(device, send_events_mode);
}

void pointer_create(struct wlr_pointer *pointer) {
	struct libinput_device *device = NULL;

	if (wlr_input_device_is_libinput(&pointer->base) &&
		(device = wlr_libinput_get_device_handle(&pointer->base))) {

		configure_pointer(&pointer->base, device);

		InputDevice *input_dev = calloc(1, sizeof(InputDevice));
		input_dev->wlr_device = &pointer->base;
		input_dev->libinput_device = device;

		input_dev->destroy_listener.notify = handle_input_device_destroy;
		wl_signal_add(&pointer->base.events.destroy,
					  &input_dev->destroy_listener);

		wl_list_insert(&server.input_devices, &input_dev->link);
	}
	wlr_cursor_attach_input_device(server.cursor, &pointer->base);
}

void handle_pointer_constraint_commit(struct wl_listener *listener,
									  void *data) {
	PointerConstraint *pointer_constraint =
		wl_container_of(listener, pointer_constraint, commit);
	struct wlr_pointer_constraint_v1 *constraint =
		pointer_constraint->constraint;
	Client *c = NULL;

	if (server.active_constraint != constraint) {
		return;
	}

	pointer_constraint_sync_region(constraint);
	toplevel_from_wlr_surface(constraint->surface, &c, NULL);
	if (c && mango_overview_blocks_client_input_on(c->mon)) {
		pointer_deactivate_constraints_for_monitor(c->mon);
		return;
	}
	if (!pointer_constraint_activation_allowed(
			constraint, server.seat->pointer_state.focused_surface)) {
		pointer_deactivate_active_constraint();
		return;
	}
	pointer_warp_into_constraint(constraint, c);
	if (constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		pointer_follow_constraint_hint(constraint, c);
	}
}

void handle_new_pointer_constraint(struct wl_listener *listener, void *data) {
	struct wlr_pointer_constraint_v1 *constraint = data;
	PointerConstraint *pointer_constraint =
		ecalloc(1, sizeof(*pointer_constraint));
	pointer_constraint->constraint = constraint;
	LISTEN(&pointer_constraint->constraint->events.destroy,
		   &pointer_constraint->destroy, handle_pointer_constraint_destroy);
	LISTEN(&constraint->surface->events.commit, &pointer_constraint->commit,
		   handle_pointer_constraint_commit);

	bool pointer_match =
		pointer_surface_roots_match(
			constraint->surface, server.seat->pointer_state.focused_surface);
	if (pointer_match &&
		pointer_constraint_activation_allowed(
			constraint, server.seat->pointer_state.focused_surface)) {
		pointer_constrain_cursor(constraint);
	}
}

void pointer_constrain_cursor(struct wlr_pointer_constraint_v1 *constraint) {
	if (constraint &&
		!pointer_constraint_activation_allowed(
			constraint, server.seat->pointer_state.focused_surface)) {
		if (server.active_constraint == constraint)
			pointer_deactivate_active_constraint();
		return;
	}
	if (server.active_constraint == constraint)
		return;

	pointer_locked_applied = false;
	pointer_hint_applied = false;

	Client *old_client = NULL, *new_client = NULL;
	if (server.active_constraint) {
		toplevel_from_wlr_surface(server.active_constraint->surface,
								  &old_client, NULL);
	}
	if (constraint) {
		toplevel_from_wlr_surface(constraint->surface, &new_client, NULL);
	}

	if (server.active_constraint) {
		if (constraint == NULL) {
			pointer_warp_to_constraint_hint();
		}
		wlr_pointer_constraint_v1_send_deactivated(server.active_constraint);
	}

	server.active_constraint = constraint;

	if (constraint) {
		pointer_constraint_sync_region(constraint);
		wlr_pointer_constraint_v1_send_activated(constraint);

		Client *c = NULL;
		toplevel_from_wlr_surface(constraint->surface, &c, NULL);

		pointer_warp_into_constraint(constraint, c);
	}
}

void pointer_deactivate_constraints_for_monitor(Monitor *m) {
	if (!m || !server.active_constraint)
		return;

	Client *c = NULL;
	LayerSurface *layer = NULL;
	toplevel_from_wlr_surface(server.active_constraint->surface, &c, &layer);
	Monitor *constraint_mon = c ? c->mon : layer ? layer->mon : NULL;
	if (constraint_mon != m)
		return;

	wlr_pointer_constraint_v1_send_deactivated(server.active_constraint);
	server.active_constraint = NULL;
	pointer_locked_applied = false;
	pointer_hint_applied = false;
}

void handle_cursor_frame(struct wl_listener *listener, void *data) {
	/* This event is forwarded by the cursor when a pointer emits an frame
	 * event. Frame events are sent after regular pointer events to group
	 * multiple events together. For instance, two axis events may happen at
	 * the same time, in which case a frame event won't be sent in between.
	 */
	/* Notify the client with pointer focus of the frame event. */
	mango_seat_pointer_notify_frame(server.seat);
}

void pointer_warp_to_constraint_hint(void) {
	Client *c = NULL;

	toplevel_from_wlr_surface(server.active_constraint->surface, &c, NULL);
	double lx, ly;
	if (pointer_constraint_hint_position(server.active_constraint, c, &lx,
										 &ly)) {
		wlr_cursor_warp(server.cursor, NULL, lx, ly);
		mango_seat_pointer_warp(
			server.active_constraint->seat,
			server.active_constraint->current.cursor_hint.x,
			server.active_constraint->current.cursor_hint.y);
	}
}

void handle_drag_icon_destroy(struct wl_listener *listener, void *data) {
	/* Focus enter isn't sent during drag, so refocus the focused node. */
	client_focus(client_focus_top(server.selected_monitor), 1);
	pointer_process_motion(0, NULL, 0, 0, 0, 0);
	wl_list_remove(&listener->link);
	free(listener);
}

void handle_pointer_constraint_destroy(struct wl_listener *listener,
									   void *data) {
	PointerConstraint *pointer_constraint =
		wl_container_of(listener, pointer_constraint, destroy);

	Client *c = NULL;
	toplevel_from_wlr_surface(pointer_constraint->constraint->surface, &c,
							  NULL);

	if (server.active_constraint == pointer_constraint->constraint) {
		pointer_warp_to_constraint_hint();
		server.active_constraint = NULL;
		pointer_locked_applied = false;
		pointer_hint_applied = false;
	}

	wl_list_remove(&pointer_constraint->destroy.link);
	wl_list_remove(&pointer_constraint->commit.link);
	free(pointer_constraint);
}

void handle_cursor_motion_absolute(struct wl_listener *listener, void *data) {
	/* This event is forwarded by the cursor when a pointer emits an
	 * _absolute_ motion event, from 0..1 on each axis. This happens, for
	 * example, when wlroots is running under a Wayland window rather than
	 * KMS+DRM, and you move the mouse over the window. You could enter the
	 * window from any edge, so we have to warp the mouse there. There is
	 * also some hardware which emits these events. */
	struct wlr_pointer_motion_absolute_event *event = data;
	double lx, ly, dx, dy;

	ipc_notify_device_event(&event->pointer->base);

	if (check_trackpad_disabled(event->pointer)) {
		return;
	}

	if (!event->time_msec) /* this is 0 with virtual pointer */
		wlr_cursor_warp_absolute(server.cursor, &event->pointer->base, event->x,
								 event->y);

	wlr_cursor_absolute_to_layout_coords(server.cursor, &event->pointer->base,
										 event->x, event->y, &lx, &ly);
	dx = lx - server.cursor->x;
	dy = ly - server.cursor->y;
	pointer_process_motion(event->time_msec, &event->pointer->base, dx, dy, dx,
						   dy);
}

static int32_t client_resize_grab(Client *c) {
	if (config.border_resize_size > 0)
		return config.border_resize_size;
	return (int32_t)c->bw;
}

/* Returns the subset of `cand` edges of `c` that face another tiled window on
 * the same monitor. Tiled layouts pack windows flush against their neighbours
 * (separated only by the inner gap), so an edge is shared exactly when a tiled
 * window lies on that side of `c` and overlaps it on the perpendicular axis.
 * The neighbour's box is compared as-is, no gap/decoration knowledge needed. */
static uint32_t tiled_shared_edges(Client *c, uint32_t cand) {
	const struct wlr_box *a = &c->geom;
	uint32_t shared = 0;
	Client *o = NULL;

	wl_list_for_each(o, &server.clients, link) {
		if (o == c || o->mon != c->mon || !VISIBLEON(o, o->mon) || !ISTILED(o))
			continue;

		const struct wlr_box *b = &o->geom;
		bool voverlap = a->y < b->y + b->height && b->y < a->y + a->height;
		bool hoverlap = a->x < b->x + b->width && b->x < a->x + a->width;

		if ((cand & WLR_EDGE_LEFT) && !(shared & WLR_EDGE_LEFT) && voverlap &&
			b->x + b->width <= a->x)
			shared |= WLR_EDGE_LEFT;
		if ((cand & WLR_EDGE_RIGHT) && !(shared & WLR_EDGE_RIGHT) && voverlap &&
			b->x >= a->x + a->width)
			shared |= WLR_EDGE_RIGHT;
		if ((cand & WLR_EDGE_TOP) && !(shared & WLR_EDGE_TOP) && hoverlap &&
			b->y + b->height <= a->y)
			shared |= WLR_EDGE_TOP;
		if ((cand & WLR_EDGE_BOTTOM) && !(shared & WLR_EDGE_BOTTOM) &&
			hoverlap && b->y >= a->y + a->height)
			shared |= WLR_EDGE_BOTTOM;

		if ((shared & cand) == cand)
			break;
	}
	return shared;
}

static uint32_t client_resize_edge_at(Client *c, struct wlr_surface *surface,
									  double x, double y) {
	if (!c || !c->scene || !c->scene->node.enabled)
		return 0;
	if (client_is_unmanaged(c) || ISFULLSCREEN(c))
		return 0;
	/* A popup or any other child surface sitting on the border grab strip
	 * must keep receiving its own input instead of resizing the parent. */
	if (surface && surface != client_surface(c))
		return 0;
	if (!c->mon || c->mon->isoverview || !VISIBLEON(c, c->mon))
		return 0;

	int32_t t = client_resize_grab(c);
	if (t <= 0)
		return 0;

	const struct wlr_box *g = &c->geom;
	if (x < g->x || x >= g->x + g->width || y < g->y || y >= g->y + g->height)
		return 0;

	t = MANGO_MIN(t, g->width / 2);
	t = MANGO_MIN(t, g->height / 2);

	uint32_t edge = 0;
	if (x < g->x + t)
		edge |= WLR_EDGE_LEFT;
	if (x >= g->x + g->width - t)
		edge |= WLR_EDGE_RIGHT;
	if (y < g->y + t)
		edge |= WLR_EDGE_TOP;
	if (y >= g->y + g->height - t)
		edge |= WLR_EDGE_BOTTOM;

	if (edge && !c->isfloating) {
		if (!ISTILED(c))
			return 0;
		edge = tiled_shared_edges(c, edge);
	}

	return edge;
}

static const char *resize_cursor_name(uint32_t edge, bool floating) {
	if (floating)
		return wlr_xcursor_get_resize_name((enum wlr_edges)edge);
	return (edge & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) ? "col-resize"
													 : "row-resize";
}

static void pointer_update_resize_cursor(Client *c,
										 struct wlr_surface *surface) {
	if (server.cursor_mode != CurNormal)
		return;
	if (server.session_locked)
		return;

	uint32_t edge = 0;
	if (config.enable_border_resize && !server.cursor_hidden &&
		!server.seat->drag && c)
		edge = client_resize_edge_at(c, surface, server.cursor->x,
									 server.cursor->y);

	bool floating = edge != 0 && c->isfloating;
	bool changed = edge != server.hover_resize_edge ||
				   floating != server.hover_resize_floating;
	uint32_t previous = server.hover_resize_edge;
	if (changed) {
		server.hover_resize_edge = edge;
		server.hover_resize_floating = floating;
	}

	if (server.cursor_hidden)
		return;

	if (edge) {
		/* The strip owns the cursor while it is hovered. Re-applying is a
		 * no-op when unchanged (wlr_cursor_set_xcursor compares names), so
		 * this also repairs the image after an idle hide. */
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager,
							   resize_cursor_name(edge, floating));
	} else if (changed && previous && !server.seat->drag) {
		/* Leaving the strip hands the cursor back to the client: drop the
		 * pointer focus so pointer_focus() re-enters and the client sends
		 * its own cursor again. No remembered client cursor is replayed. */
		mango_seat_pointer_clear_focus(server.seat);
	}
}

void pointer_resize_floating_window(Client *gc, double x, double y) {
	uint32_t edge = server.resize_edge;
	int32_t bw = (int32_t)gc->bw;
	int32_t min_w = 1 + 2 * bw;
	int32_t min_h = 1 + 2 * bw;
	int32_t cdx = 0, cdy = 0;
	struct wlr_box box = gc->geom;

	if (edge & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) {
		cdx = (int32_t)round(x) - server.grab_offset_x;
		if (edge & WLR_EDGE_RIGHT) {
			if (gc->geom.width + cdx < min_w)
				cdx = min_w - gc->geom.width;
			box.width = gc->geom.width + cdx;
		} else {
			if (gc->geom.width - cdx < min_w)
				cdx = gc->geom.width - min_w;
			box.x = gc->geom.x + cdx;
			box.width = gc->geom.width - cdx;
		}
	}

	if (edge & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) {
		cdy = (int32_t)round(y) - server.grab_offset_y;
		if (edge & WLR_EDGE_BOTTOM) {
			if (gc->geom.height + cdy < min_h)
				cdy = min_h - gc->geom.height;
			box.height = gc->geom.height + cdy;
		} else {
			if (gc->geom.height - cdy < min_h)
				cdy = gc->geom.height - min_h;
			box.y = gc->geom.y + cdy;
			box.height = gc->geom.height - cdy;
		}
	}

	gc->float_geom = box;

	resize(gc, box, (ResizeOpts){.interact = 1, .drag_edge = edge});
	server.grab_offset_x += cdx;
	server.grab_offset_y += cdy;
}

static void client_begin_drag_float(Client *c) {
	c->drag_to_tile = true;
	exit_scroller_stack(c);
	client_set_floating(c, 1, false);
	c->drag_tile_float_backup_geom = c->float_geom;
	c->old_stack_inner_per = 0.0f;
	c->old_master_inner_per = 0.0f;
	set_size_per(c->mon, c, false);
}

bool pointer_begin_move_resize(Client *gc, uint32_t mode, double x, double y,
							   uint32_t edge) {
	if (server.cursor_mode != CurNormal && server.cursor_mode != CurPressed)
		return false;

	if (!gc || (mode != CurMove && mode != CurResize) ||
		client_is_unmanaged(gc) || gc->isfullscreen || gc->ismaximizescreen) {
		server.grab_client = NULL;
		return false;
	}

	server.grab_client = gc;
	server.grab_is_border_resize = edge != 0;

	if (gc->isfloating == 0 && mode == CurMove)
		client_begin_drag_float(gc);

	if (gc->drag_to_tile && config.drag_tile_to_tile &&
		config.drag_tile_small) {
		gc->geom.x = (int32_t)round(x) - 150;
		gc->geom.y = (int32_t)round(y) - 150;
		gc->geom.width = 300;
		gc->geom.height = 300;
		resize(gc, gc->geom, (ResizeOpts){.interact = 1});
	}

	switch (server.cursor_mode = mode) {
	case CurMove:
		server.grab_offset_x = (int32_t)(x - gc->geom.x);
		server.grab_offset_y = (int32_t)(y - gc->geom.y);
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager, "grab");
		break;
	case CurResize:
		if (gc->isfloating) {
			uint32_t resize_edge = edge;
			if (resize_edge == 0) {
				int32_t corner = config.drag_corner;
				if (corner == 4)
					corner =
						(x - gc->geom.x < gc->geom.x + gc->geom.width - x ? 0
																		  : 1) +
						(y - gc->geom.y < gc->geom.y + gc->geom.height - y ? 0
																		   : 2);
				resize_edge = (corner & 1) ? WLR_EDGE_RIGHT : WLR_EDGE_LEFT;
				resize_edge |= (corner & 2) ? WLR_EDGE_BOTTOM : WLR_EDGE_TOP;
			}
			server.resize_edge = resize_edge;

			int32_t grab_x = (int32_t)round(x);
			int32_t grab_y = (int32_t)round(y);
			/* A border grab already sits on the grabbed edge; only the
			 * drag_corner path warps the pointer onto it. */
			if (config.drag_warp_cursor && edge == 0) {
				double warp_x = x, warp_y = y;
				if (resize_edge & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) {
					grab_x = (resize_edge & WLR_EDGE_RIGHT)
								 ? gc->geom.x + gc->geom.width
								 : gc->geom.x;
					warp_x = grab_x;
				}
				if (resize_edge & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) {
					grab_y = (resize_edge & WLR_EDGE_BOTTOM)
								 ? gc->geom.y + gc->geom.height
								 : gc->geom.y;
					warp_y = grab_y;
				}
				wlr_cursor_warp_closest(server.cursor, NULL, warp_x, warp_y);
			}
			server.grab_offset_x = grab_x;
			server.grab_offset_y = grab_y;

			wlr_cursor_set_xcursor(server.cursor, server.cursor_manager,
								   resize_cursor_name(resize_edge, true));
		} else {
			wlr_cursor_set_xcursor(server.cursor, server.cursor_manager,
								   edge ? resize_cursor_name(edge, false)
										: "grab");
		}
		break;
	}

	server.grab_pointer_x = server.cursor->x;
	server.grab_pointer_y = server.cursor->y;

	return true;
}

void pointer_end_grab_client(bool follow_pointer) {
	Client *gc = server.grab_client;
	Monitor *target_mon = NULL;
	bool moved;
	bool border_resize;

	if (!gc || server.session_locked || server.cursor_mode == CurNormal ||
		server.cursor_mode == CurPressed)
		return;

	moved = server.cursor->x != server.grab_pointer_x ||
			server.cursor->y != server.grab_pointer_y;
	/* A plain click on a resize border must not snap the window; every other
	 * grab keeps snapping as before, even when the pointer never moved. */
	border_resize = server.grab_is_border_resize;
	server.grab_is_border_resize = false;

	server.cursor_mode = CurNormal;
	/* Clear the pointer focus, this way if the cursor is over a surface
	 * we will send an enter event after which the client will provide
	 * us a cursor surface */
	mango_seat_pointer_clear_focus(server.seat);
	pointer_process_motion(0, NULL, 0, 0, 0, 0);
	/* Drop the window off on its new monitor */
	if (gc == server.selected_monitor->sel) {
		server.selected_monitor->sel = NULL;
	}
	target_mon = follow_pointer
					 ? monitor_at_point(server.cursor->x, server.cursor->y)
					 : monitor_at_point(gc->geom.x + gc->geom.width / 2,
										gc->geom.y + gc->geom.height / 2);
	if (!target_mon)
		target_mon = gc->mon;
	set_selected_monitor(target_mon);
	client_update_oldmonname_record(gc, server.selected_monitor);
	client_set_monitor(gc, server.selected_monitor, 0, true);
	/* if the view changed mid-drag, drop onto the current tag
	 * instead of silently returning to the original one */
	if (!VISIBLEON(gc, server.selected_monitor))
		gc->tags =
			server.selected_monitor->tagset[server.selected_monitor->seltags];
	server.selected_monitor->prevsel = ISTILED(server.selected_monitor->sel)
										   ? server.selected_monitor->sel
										   : NULL;
	server.selected_monitor->sel = gc;
	server.grab_client = NULL;
	server.start_drag_window = false;
	if (gc->drag_to_tile && config.drag_tile_to_tile) {
		pointer_place_drag_tile(gc);
		gc->float_geom = gc->drag_tile_float_backup_geom;
	} else if (!border_resize || moved) {
		apply_window_snap(gc);
	}
	gc->drag_to_tile = false;
	if (server.drop_client) {
		server.drop_client->enable_drop_area_draw = false;
		client_set_drop_area(server.drop_client);
		server.drop_client = NULL;
	}
}

static Client *group_bar_target_at(double x, double y, Client *ignore) {
	/* Borrow the transparency flag so the dragged window cannot swallow the
	 * hit test aimed at the bar underneath it. */
	bool scene_hit = false, bar_hit = false;

	if (ignore) {
		scene_hit = mango_scene_node_get_ignore_hit(&ignore->scene->node);
		mango_scene_node_set_ignore_hit(&ignore->scene->node, true);
		if (ignore->group_bar) {
			bar_hit = mango_scene_node_get_ignore_hit(
				&ignore->group_bar->scene->node);
			mango_scene_node_set_ignore_hit(&ignore->group_bar->scene->node,
											true);
		}
	}

	MangoBarDecoration *bar = NULL;
	node_at_point(x, y, NULL, NULL, NULL, &bar, NULL, NULL);

	if (ignore) {
		mango_scene_node_set_ignore_hit(&ignore->scene->node, scene_hit);
		if (ignore->group_bar)
			mango_scene_node_set_ignore_hit(&ignore->group_bar->scene->node,
											bar_hit);
	}

	Client *owner = (bar && bar->node_data) ? (Client *)bar->node_data : NULL;
	Client *target = client_group_active(owner);
	return target != ignore ? target : NULL;
}

void pointer_process_motion(uint32_t time, struct wlr_input_device *device,
							double dx, double dy, double dx_unaccel,
							double dy_unaccel) {
	Monitor *pointer_mon = monitor_at_point(server.cursor->x, server.cursor->y);
	bool wsov_active = workspace_overview_pointer_is_pressed() ||
					   workspace_overview_is_active_on(pointer_mon);
	if (wsov_active) {
		if (time) {
			mango_relative_pointer_send_relative_motion(
				server.relative_pointer_manager, server.seat,
				(uint64_t)time * 1000, dx, dy, dx_unaccel, dy_unaccel);
			wlr_cursor_move(server.cursor, device, dx, dy);
			pointer_cursor_activity();
			wlr_idle_notifier_v1_notify_activity(server.idle_notifier,
												 server.seat);
			set_selected_monitor(
				monitor_at_point(server.cursor->x, server.cursor->y));
			struct wlr_surface *surface = NULL;
			double sx = 0, sy = 0;
			if (pointer_wsov_direct_layer_at(server.cursor->x, server.cursor->y,
											 &surface, &sx, &sy)) {
				pointer_focus(NULL, surface, sx, sy, time);
				if (workspace_overview_pointer_is_pressed()) {
					workspace_overview_handle_motion(server.cursor->x,
													 server.cursor->y);
				}
			} else {
				pointer_focus(NULL, NULL, 0, 0, time);
				workspace_overview_handle_motion(server.cursor->x,
												 server.cursor->y);
			}
		}
		return;
	}

	double sx = 0, sy = 0, sx_confined, sy_confined;
	Client *c = NULL, *w = NULL;
	Client *closet_drop_client = NULL;
	LayerSurface *l = NULL;
	MangoBarDecoration *bar = NULL;
	struct wlr_surface *surface = NULL;
	bool should_lock = false;

	/* time is 0 in internal calls meant to restore pointer focus. */
	if (time) {
		pointer_sync_active_constraint_at(server.cursor->x, server.cursor->y);
		mango_relative_pointer_send_relative_motion(
			server.relative_pointer_manager, server.seat, (uint64_t)time * 1000,
			dx, dy, dx_unaccel, dy_unaccel);

		if (server.cursor_mode != CurResize && server.cursor_mode != CurMove) {
			struct wlr_pointer_constraint_v1 *constraint = NULL;
			Client *cc = pointer_confine_client(&constraint);
			struct wlr_pointer_constraint_v1 *active = server.active_constraint;

			if (active && active->type == WLR_POINTER_CONSTRAINT_V1_LOCKED &&
				pointer_constraint_surface_visible(active) &&
				(constraint ||
				 active->surface ==
					 server.seat->pointer_state.focused_surface)) {
				if (pointer_locked_constraint_applies(cc, active)) {
					pointer_follow_constraint_hint(active, cc);
					pointer_locked_applied = true;
					return;
				}

				if (pointer_locked_applied) {
					pointer_locked_applied = false;
					pointer_warp_to_constraint_hint();
				}
			}

			if (cc) {
				double scale = pointer_surface_scale(cc);
				pixman_region32_t *region = &constraint->region;
				struct wlr_box box = pointer_client_warp_box(cc);
				sx = (server.cursor->x - box.x - cc->bw) * scale;
				sy = (server.cursor->y - box.y - cc->bw) * scale;
				if (wlr_region_confine(region, sx, sy, sx + dx * scale,
									   sy + dy * scale, &sx_confined,
									   &sy_confined)) {
					dx = (sx_confined - sx) / scale;
					dy = (sy_confined - sy) / scale;
				} else {
					dx = 0;
					dy = 0;
				}
			}
		}

		Client *rule_client = pointer_confine_rule_client();
		if (!server.active_constraint && rule_client) {
			struct wlr_box box = pointer_client_warp_box(rule_client);
			double min_x = box.x + rule_client->bw + CONFINE_POINTER_MARGIN;
			double min_y = box.y + rule_client->bw + CONFINE_POINTER_MARGIN;
			double max_x = box.x + box.width - rule_client->bw -
						   CONFINE_POINTER_MARGIN - 1;
			double max_y = box.y + box.height - rule_client->bw -
						   CONFINE_POINTER_MARGIN - 1;

			if (max_x < min_x) {
				max_x = min_x;
			}
			if (max_y < min_y) {
				max_y = min_y;
			}
			dx = MANGO_MIN(MANGO_MAX(server.cursor->x + dx, min_x), max_x) -
				 server.cursor->x;
			dy = MANGO_MIN(MANGO_MAX(server.cursor->y + dy, min_y), max_y) -
				 server.cursor->y;
		}

		wlr_cursor_move(server.cursor, device, dx, dy);
		pointer_cursor_activity();
		wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);

		Monitor *oldmon = server.selected_monitor;
		set_selected_monitor(
			monitor_at_point(server.cursor->x, server.cursor->y));
		if (oldmon != server.selected_monitor)
			printstatus(IPC_WATCH_MONITOR | IPC_WATCH_ALL_MONITORS);
	}

	/* Find the client under the pointer and send the event along. */
	node_at_point(server.cursor->x, server.cursor->y, &surface, &c, NULL, &bar,
				  &sx, &sy);

	/* While a grab owns the pointer the bar under it is not really hovered. */
	if (server.cursor_mode != CurMove && server.cursor_mode != CurResize) {
		MangoBarDecoration *hover = NULL;
		if (bar) {
			double lx = server.cursor->x - bar->scene->node.x;
			double ly = server.cursor->y - bar->scene->node.y;
			if (mango_bar_decoration_close_contains(bar, lx, ly))
				hover = bar;
		}
		if (server.group_bar_hover != hover) {
			if (server.group_bar_hover)
				mango_bar_decoration_set_close_hover(server.group_bar_hover,
													 false);
			if (hover)
				mango_bar_decoration_set_close_hover(hover, true);
			server.group_bar_hover = hover;
		}
	}

	if (server.cursor_mode == CurPressed && !server.seat->drag &&
		surface != server.seat->pointer_state.focused_surface &&
		toplevel_from_wlr_surface(server.seat->pointer_state.focused_surface,
								  &w, &l) >= 0) {
		c = w;
		surface = server.seat->pointer_state.focused_surface;
		sx = server.cursor->x - (l ? l->scene->node.x : w->geom.x);
		sy = server.cursor->y - (l ? l->scene->node.y : w->geom.y);
	}

	/* Update drag icon's position */
	wlr_scene_node_set_position(&server.drag_icon->node,
								(int32_t)round(server.cursor->x),
								(int32_t)round(server.cursor->y));

	if (server.group_bar_drag_pending) {
		double ddx = server.cursor->x - server.group_bar_drag_x;
		double ddy = server.cursor->y - server.group_bar_drag_y;
		if (ddx * ddx + ddy * ddy >= 25.0) {
			Client *dc = server.group_bar_drag_client;
			server.group_bar_drag_pending = false;
			server.group_bar_drag_client = NULL;
			if (dc && !dc->iskilling) {
				if (client_is_group_member(dc))
					client_group_leave(dc);
				client_focus(dc, 1);
				pointer_begin_move_resize(dc, CurMove, server.cursor->x,
										  server.cursor->y, 0);
			}
		}
	}

	pointer_update_resize_cursor(c, surface);

	/* If we are currently grabbing the mouse, handle and return */
	if (server.cursor_mode == CurMove) {
		/* Move the grabbed client to the new position. */
		server.grab_client->iscustomsize = 1;
		server.grab_client->float_geom = (struct wlr_box){
			.x = (int32_t)round(server.cursor->x) - server.grab_offset_x,
			.y = (int32_t)round(server.cursor->y) - server.grab_offset_y,
			.width = server.grab_client->geom.width,
			.height = server.grab_client->geom.height};
		Client *target = NULL;
		if (server.grab_client->drag_to_tile)
			target = group_bar_target_at(server.cursor->x, server.cursor->y,
										 server.grab_client);
		server.drop_to_group = target != NULL;
		if (config.drag_tile_to_tile && server.grab_client->drag_to_tile)
			closet_drop_client =
				target ? target : find_closest_tiled_client(server.grab_client);
		else
			closet_drop_client = target;

		if (closet_drop_client && server.drop_client &&
			closet_drop_client != server.drop_client) {
			server.drop_client->enable_drop_area_draw = false;
			client_set_drop_area(server.drop_client);
			server.drop_client = closet_drop_client;
			server.drop_client->enable_drop_area_draw = true;
			client_set_drop_area(server.drop_client);
		} else if (closet_drop_client) {
			server.drop_client = closet_drop_client;
			server.drop_client->enable_drop_area_draw = true;
			client_set_drop_area(server.drop_client);
		} else if (server.drop_client) {
			server.drop_client->enable_drop_area_draw = false;
			client_set_drop_area(server.drop_client);
			server.drop_client = NULL;
		}
		resize(server.grab_client, server.grab_client->float_geom,
			   (ResizeOpts){.interact = 1});
		return;
	} else if (server.cursor_mode == CurResize) {
		if (server.grab_client->isfloating) {
			server.grab_client->iscustomsize = 1;
			Monitor *m = server.grab_client->mon;
			if (m && m->last_resize_frame != m->frame_serial) {
				m->last_resize_frame = m->frame_serial;
				pointer_resize_floating_window(
					server.grab_client, server.cursor->x, server.cursor->y);
			}
			return;
		} else {
			resize_tile_client(server.grab_client, true, 0, 0);
			return;
		}
	}

	/* If there's no client surface under the cursor, set the cursor image
	 * to a default. This is what makes the cursor image appear when you
	 * move it off of a client or over its border. */
	if (!surface && !server.seat->drag && !server.cursor_hidden)
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager, "default");

	if (c && c->mon && !c->animation.running &&
		(INSIDEMON(c) || !ISSCROLLTILED(c))) {
		server.scroller_focus_lock = 0;
	}

	should_lock = false;
	double speed = 0.0f;

	if (config.edge_scroller_pointer_focus) {
		speed = sqrt(dx * dx + dy * dy);
	}

	if (!server.scroller_focus_lock || !(c && c->mon && !INSIDEMON(c))) {
		if (c && c->mon && ISSCROLLTILED(c) && is_scroller_layout(c->mon) &&
			!INSIDEMON(c)) {
			should_lock = true;
		}

		if (!((!config.edge_scroller_pointer_focus ||
			   speed < config.edge_scroller_focus_allow_speed) &&
			  c && c->mon && ISSCROLLTILED(c) && is_scroller_layout(c->mon) &&
			  !INSIDEMON(c))) {
			pointer_focus(c, surface, sx, sy, time);
		}

		if (should_lock && c && c->mon && ISTILED(c) && c == c->mon->sel) {
			server.scroller_focus_lock = 1;
		}
	}

	/* Internal focus rebases need an explicit frame for clients to process. */
	if (!time) {
		mango_seat_pointer_notify_frame(server.seat);
	}
}

void handle_cursor_motion(struct wl_listener *listener, void *data) {
	/* This event is forwarded by the cursor when a pointer emits a
	 * _relative_ pointer motion event (i.e. a delta) */
	struct wlr_pointer_motion_event *event = data;
	ipc_notify_device_event(&event->pointer->base);
	/* The cursor doesn't move unless we tell it to. The cursor
	 * automatically handles constraining the motion to the output layout,
	 * as well as any special configuration applied for the specific input
	 * device which generated the event. You can pass NULL for the device if
	 * you want to move the cursor around without any input. */

	if (check_trackpad_disabled(event->pointer)) {
		return;
	}

	pointer_process_motion(event->time_msec, &event->pointer->base,
						   event->delta_x, event->delta_y, event->unaccel_dx,
						   event->unaccel_dy);
	toggle_hotarea(server.cursor->x, server.cursor->y);
}
void pointer_focus(Client *c, struct wlr_surface *surface, double sx, double sy,
				   uint32_t time) {
	struct timespec now;

	/* A data-device drag owns pointer focus, while its keyboard grab keeps the
	 * previous keyboard surface. Do not turn each drag motion into a focus
	 * change: the keyboard focus would be restored after the drag ends. */
	if (config.sloppyfocus && !server.start_drag_window && !server.seat->drag &&
		c && time && c->scene && c->scene->node.enabled &&
		(!c->mon || !is_overcircle_mode(c->mon)) && !c->animation.tagining &&
		(surface != server.seat->pointer_state.focused_surface ||
		 (server.selected_monitor && server.selected_monitor->sel &&
		  server.selected_monitor->sel != c)) &&
		!client_is_unmanaged(c) && VISIBLEON(c, c->mon))
		client_focus(c, 0);

	if (server.active_constraint &&
		!pointer_constraint_activation_allowed(server.active_constraint, surface))
		pointer_deactivate_active_constraint();

	/* If surface is NULL, clear pointer focus */
	if (!surface) {
		mango_seat_pointer_notify_clear_focus(server.seat);
		return;
	}

	if (!time) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		time = now.tv_sec * 1000 + now.tv_nsec / 1000000;
	}

	/* Let the client know that the mouse cursor has entered one
	 * of its surfaces, and make keyboard focus follow if desired.
	 * wlroots makes this a no-op if surface is already focused */

	/* X11 windows use physical sizes, so surface-local coordinates are also
	 * multiplied by xwayland_scale. */
	double scale = pointer_surface_scale(c);
	sx *= scale;
	sy *= scale;

	if (!c || !c->mon || !c->mon->isoverview) {
		// don't let window get pointer focus,
		// avoid game window force grab pointer in overview mode
		struct wlr_surface *old_focus =
			server.seat->pointer_state.focused_surface;
		mango_seat_pointer_notify_enter(server.seat, surface, sx, sy);

		if (surface != old_focus) {
			struct wlr_pointer_constraint_v1 *constraint;
			wl_list_for_each(constraint,
							 &server.pointer_constraints->constraints, link) {
				if (constraint->surface == surface) {
					pointer_constrain_cursor(constraint);
					break;
				}
			}
		}
	}

	mango_seat_pointer_notify_motion(server.seat, time, sx, sy);
}

void handle_request_start_drag(struct wl_listener *listener, void *data) {
	struct wlr_seat_request_start_drag_event *event = data;

	if (wlr_seat_validate_pointer_grab_serial(server.seat, event->origin,
											  event->serial))
		wlr_seat_start_pointer_drag(server.seat, event->drag, event->serial);
	else
		wlr_data_source_destroy(event->drag->source);
}

void handle_request_set_cursor(struct wl_listener *listener, void *data) {
	/* This event is raised by the seat when a client provides a cursor
	 * image */
	struct wlr_seat_pointer_request_set_cursor_event *event = data;
	/* If we're "grabbing" the cursor, don't use the client's image, we will
	 * restore it after "grabbing" sending a leave event, followed by a
	 * enter event, which will result in the client requesting set the
	 * cursor surface
	 */
	if (server.cursor_mode != CurNormal && server.cursor_mode != CurPressed)
		return;
	/* While the resize strip owns the cursor keep showing it: the client
	 * gets the cursor back, and re-sends it, once the strip is left. */
	if (server.hover_resize_edge)
		return;
	/* This can be sent by any client, so we check to make sure this one is
	 * actually has pointer focus first. If so, we can tell the cursor to
	 * use the provided surface as the cursor image. It will set the
	 * hardware cursor on the output that it's currently on and continue to
	 * do so as the cursor moves between outputs. */
	if (event->seat_client == server.seat->pointer_state.focused_client) {
		/* Clear previous surface destroy listener if any */
		if (last_cursor.surface &&
			server.last_cursor_surface_destroy_listener.link.prev != NULL)
			wl_list_remove(&server.last_cursor_surface_destroy_listener.link);

		last_cursor.shape = 0;
		last_cursor.surface = event->surface;
		last_cursor.hotspot_x = event->hotspot_x;
		last_cursor.hotspot_y = event->hotspot_y;

		/* Track surface destruction to avoid dangling pointer */
		if (event->surface)
			wl_signal_add(&event->surface->events.destroy,
						  &server.last_cursor_surface_destroy_listener);

		if (!server.cursor_hidden)
			wlr_cursor_set_surface(server.cursor, event->surface,
								   event->hotspot_x, event->hotspot_y);
	}
}

void handle_start_drag(struct wl_listener *listener, void *data) {
	struct wlr_drag *drag = data;
	if (!drag->icon)
		return;

	drag->icon->data =
		&wlr_scene_drag_icon_create(server.drag_icon, drag->icon)->node;
	LISTEN_STATIC(&drag->icon->events.destroy, handle_drag_icon_destroy);
}

void pointer_cursor_activity(void) {
	wl_event_source_timer_update(server.hide_cursor_source,
								 config.cursor_hide_timeout * 1000);

	if (!server.cursor_hidden)
		return;

	server.cursor_hidden = false;

	if (last_cursor.shape)
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager,
							   wlr_cursor_shape_v1_name(last_cursor.shape));
	else if (last_cursor.surface)
		wlr_cursor_set_surface(server.cursor, last_cursor.surface,
							   last_cursor.hotspot_x, last_cursor.hotspot_y);
}

int32_t pointer_hide_cursor(void *data) {
	wlr_cursor_unset_image(server.cursor);
	server.cursor_hidden = true;
	return 1;
}

void pointer_warp_to_client(const Client *c) {
	if (INSIDEMON(c)) {
		wlr_cursor_warp_closest(server.cursor, NULL,
								c->geom.x + c->geom.width / 2.0,
								c->geom.y + c->geom.height / 2.0);
		pointer_process_motion(0, NULL, 0, 0, 0, 0);
	}
}

void pointer_warp_to_monitor(Monitor *m) {
	wlr_cursor_warp_closest(server.cursor, NULL, m->w.x + m->w.width / 2.0,
							m->w.y + m->w.height / 2.0);
	wlr_cursor_set_xcursor(server.cursor, server.cursor_manager, "default");
	pointer_cursor_activity();
}

void handle_new_virtual_pointer(struct wl_listener *listener, void *data) {
	struct wlr_virtual_pointer_v1_new_pointer_event *event = data;
	struct wlr_input_device *device = &event->new_pointer->pointer.base;

	seat_device_add(device);
	wlr_cursor_attach_input_device(server.cursor, device);
	if (event->suggested_output)
		wlr_cursor_map_input_to_output(server.cursor, device,
									   event->suggested_output);

	pointer_cursor_activity();
}
Client *find_closest_tiled_client(Client *c) {
	Client *tc, *closest = NULL;
	long min_dist = LONG_MAX;
	Monitor *cursor_mon = monitor_at_point(server.cursor->x, server.cursor->y);

	wl_list_for_each(tc, &server.clients, link) {
		if (tc == c || !ISTILED(tc) || !VISIBLEON(tc, cursor_mon))
			continue;

		if (server.cursor->x >= tc->geom.x &&
			server.cursor->x < tc->geom.x + tc->geom.width &&
			server.cursor->y >= tc->geom.y &&
			server.cursor->y < tc->geom.y + tc->geom.height) {
			return tc;
		}

		int32_t dx =
			tc->geom.x + (int32_t)(tc->geom.width / 2) - server.cursor->x;
		int32_t dy =
			tc->geom.y + (int32_t)(tc->geom.height / 2) - server.cursor->y;
		long dist = (long)dx * dx + (long)dy * dy;

		if (dist < min_dist) {
			min_dist = dist;
			closest = tc;
		}
	}

	return closest;
}

void pointer_place_drag_tile_on(Client *c, Client *closest) {
	if (closest && closest->mon) {
		const Layout *layout =
			closest->mon->pertag->ltidxs[get_client_tag_idx(closest)];

		if (closest->drop_direction == UNDIR) {
			client_set_floating(c, 0, false);
			wl_list_safe_reinsert_prev(&closest->link, &c->link);
			arrange(closest->mon, false, false);
			return;
		}

		if (layout->id == SCROLLER) {
			scroller_drop_tile(c, closest, 0);
			return;
		}
		if (layout->id == VERTICAL_SCROLLER) {
			scroller_drop_tile(c, closest, 1);
			return;
		}
		if (layout->id == DWINDLE) {
			uint32_t tag = get_client_tag_idx(c);
			bool insert_before = (closest->drop_direction == LEFT ||
								  closest->drop_direction == UP);
			bool split_h = (closest->drop_direction == LEFT ||
							closest->drop_direction == RIGHT);
			dwindle_insert(&c->mon->pertag->dwindle_root[tag], c, closest,
						   config.dwindle_split_ratio, insert_before, split_h,
						   !config.dwindle_drop_simple_split);
			client_set_floating(c, 0, false);
			return;
		}

		if (layout->id == RIGHT_TILE) {
			if (closest->drop_direction == LEFT) {
				wl_list_safe_reinsert_next(&closest->link, &c->link);
			} else if (closest->drop_direction == RIGHT) {
				wl_list_safe_reinsert_prev(&closest->link, &c->link);
			} else if (closest->drop_direction == UP) {
				wl_list_safe_reinsert_prev(&closest->link, &c->link);
			} else {
				wl_list_safe_reinsert_next(&closest->link, &c->link);
			}
			client_set_floating(c, 0, false);
			return;
		}

		if (closest->drop_direction == LEFT || closest->drop_direction == UP) {
			wl_list_safe_reinsert_prev(&closest->link, &c->link);
		} else {
			wl_list_safe_reinsert_next(&closest->link, &c->link);
		}
	}

	client_set_floating(c, 0, false);
}

void pointer_place_drag_tile(Client *c) {
	pointer_place_drag_tile_on(c, find_closest_tiled_client(c));
}

bool pointer_process_button_press(struct wlr_pointer_button_event *event) {
	uint32_t mods;
	Client *c = NULL;
	LayerSurface *l = NULL;
	MangoBarDecoration *bar = NULL;
	struct wlr_surface *surface;
	struct wlr_surface *wsov_layer_surface = NULL;
	double wsov_layer_sx = 0, wsov_layer_sy = 0;
	bool wsov_layer_hit;
	bool route_to_wsov_layer;
	int32_t ji;
	const MouseBinding *m;
	struct wlr_surface *old_pointer_focus_surface =
		server.seat->pointer_state.focused_surface;

	pointer_cursor_activity();
	wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);

	if (event->pointer && check_trackpad_disabled(event->pointer)) {
		return true;
	}

	if (trackpad_gesture_drag_active()) {
		return true;
	}

	keyboard_cancel_pending_release_bind();
	Monitor *pointer_mon = monitor_at_point(server.cursor->x, server.cursor->y);
	bool wsov_active = workspace_overview_pointer_is_pressed() ||
					   workspace_overview_is_active_on(pointer_mon);

	switch (event->state) {
	case WL_POINTER_BUTTON_STATE_PRESSED:
		server.cursor_mode = CurPressed;
		wsov_layer_hit = pointer_wsov_direct_layer_at(
			server.cursor->x, server.cursor->y, &wsov_layer_surface,
			&wsov_layer_sx, &wsov_layer_sy);
		wsov_direct_layer_pointer_pressed = wsov_layer_hit;
		if (!server.session_locked && wsov_active && !wsov_layer_hit) {
			pointer_focus(NULL, NULL, 0, 0, 0);
			return workspace_overview_handle_button(event);
		}
		if (wsov_layer_hit)
			pointer_focus(NULL, wsov_layer_surface, wsov_layer_sx,
						  wsov_layer_sy, 0);

		set_selected_monitor(
			monitor_at_point(server.cursor->x, server.cursor->y));
		if (server.session_locked)
			break;

		if (switcher_is_active() &&
			(event->button == BTN_LEFT || event->button == BTN_RIGHT)) {
			Client *switcher_c =
				switcher_client_at(server.cursor->x, server.cursor->y);
			if (!switcher_c)
				switcher_close();
			else if (event->button == BTN_LEFT)
				switcher_commit_client(switcher_c);
			else
				pending_kill_client(switcher_c);
			mango_seat_pointer_notify_clear_focus(server.seat);
			return true;
		}

		node_at_point(server.cursor->x, server.cursor->y, &surface, NULL, NULL,
					  &bar, NULL, NULL);
		if (toplevel_from_wlr_surface(surface, &c, &l) >= 0) {
			if (c && c->scene && c->scene->node.enabled &&
				c->mon && !c->mon->isoverview && VISIBLEON(c, c->mon) &&
				(!client_is_unmanaged(c) || client_wants_focus(c)))
				client_focus(c, 1);

			if (surface != old_pointer_focus_surface) {
				mango_seat_pointer_notify_clear_focus(server.seat);
				pointer_process_motion(0, NULL, 0, 0, 0, 0);
			}

			// Focuses the layer that requests interactive focus, but must not
			// steal focus from an exclusive-focus layer.
			// Skip it when the layer surface already has keyboard focus:
			// layer_focus() clears the keyboard focus first, so the client
			// would get wl_keyboard.leave + enter for the same surface on
			// every click. GTK3 treats that leave as a lost grab and closes
			// its popovers (a popover over a popover never gets the click).
			if (l && !server.exclusive_focus &&
				l->layer_surface->current.keyboard_interactive ==
					ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND &&
				server.seat->keyboard_state.focused_surface !=
					l->layer_surface->surface) {
				layer_focus(l);
			}
		}

		// In overview mode, left click jumps and right click closes windows.
		if (server.selected_monitor && server.selected_monitor->isoverview &&
			event->button == BTN_LEFT && c) {
			toggle_overview(&(Arg){.tc = c});
			return true;
		}

		if (server.selected_monitor && server.selected_monitor->isoverview &&
			event->button == BTN_RIGHT && c) {
			pending_kill_client(c);
			return true;
		}

		if (bar && !bar->is_tab && bar->node_data &&
			event->button == BTN_LEFT) {
			Client *tc = bar->node_data;
			double lx = server.cursor->x - bar->scene->node.x;
			double ly = server.cursor->y - bar->scene->node.y;

			if (mango_bar_decoration_close_contains(bar, lx, ly)) {
				pending_kill_client(tc);
				return true;
			}

			client_handle_decorate_click(bar);

			if (!tc->isfullscreen && !tc->ismaximizescreen &&
				!client_is_unmanaged(tc)) {
				server.group_bar_drag_pending = true;
				server.group_bar_drag_client = tc;
				server.group_bar_drag_x = server.cursor->x;
				server.group_bar_drag_y = server.cursor->y;
			}
			return true;
		}

		/* Optionally close the clicked tab with a right click. */
		if (bar && bar->is_tab && bar->node_data &&
			event->button == BTN_RIGHT && config.monocle_right_button_close) {
			pending_kill_client((Client *)bar->node_data);
			return true;
		}

		// handle click on tile node
		client_handle_decorate_click(bar);

		mods = keyboard_hard_modifiers();

		for (ji = 0; ji < config.mouse_bindings_count; ji++) {
			m = &config.mouse_bindings[ji];

			if ((m->iscommonmode ||
				 (m->isdefaultmode && server.key_mode.isdefault) ||
				 (strcmp(server.key_mode.mode, m->mode) == 0)) &&
				CLEANMASK(mods) == CLEANMASK(m->mod) &&
				event->button == m->button && m->func) {
				m->func(&m->arg);
				return true;
			}
		}

		/* Don't send the press to the surface that a bar/tab click switched
		 * to. The seat drops its release too, so the client never sees a
		 * click. */
		if (bar)
			return true;

		if (event->button == BTN_LEFT && c && !bar &&
			config.enable_border_resize) {
			uint32_t edge = client_resize_edge_at(c, surface, server.cursor->x,
												  server.cursor->y);
			if (edge &&
				pointer_begin_move_resize(c, CurResize, server.cursor->x,
										  server.cursor->y, edge))
				return true;
		}
		break;
	case WL_POINTER_BUTTON_STATE_RELEASED:
		route_to_wsov_layer = wsov_direct_layer_pointer_pressed;
		wsov_direct_layer_pointer_pressed = false;
		if (!server.session_locked && wsov_active && !route_to_wsov_layer)
			return workspace_overview_handle_button(event);

		server.group_bar_drag_pending = false;
		server.drop_to_group = false;
		server.group_bar_drag_client = NULL;
		if (server.cursor_mode == CurMove && server.grab_client &&
			server.grab_client->drag_to_tile) {
			Client *jc = server.grab_client;
			Client *target =
				group_bar_target_at(server.cursor->x, server.cursor->y, jc);
			if (target) {
				server.grab_client = NULL;
				server.cursor_mode = CurNormal;
				server.start_drag_window = false;
				jc->drag_to_tile = false;
				if (server.drop_client) {
					server.drop_client->enable_drop_area_draw = false;
					client_set_drop_area(server.drop_client);
					server.drop_client = NULL;
				}
				client_group_join(jc, target);
				mango_seat_pointer_clear_focus(server.seat);
				return true;
			}
		}
		/* If you released any buttons, we exit interactive move/resize mode. */
		if (!server.session_locked && server.cursor_mode != CurNormal &&
			server.cursor_mode != CurPressed) {
			pointer_end_grab_client(true);
			return true;
		} else {
			server.cursor_mode = CurNormal;
		}
		break;
	}
	/* If the event wasn't handled by the compositor, return false */
	return false;
}
