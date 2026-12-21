#include "mango/input/seat.h"
#include "mango/common/server.h"
#include "mango/manage/client.h"
#include "mango/manage/monitor.h"
#include <wlr/types/wlr_input_method_v2.h>
#include <wlr/types/wlr_pointer_gestures_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_tablet_v2.h>

static bool seat_surface_is_overview_client(struct wlr_surface *surface) {
	Client *client = NULL;
	if (!surface || toplevel_from_wlr_surface(surface, &client, NULL) < 0)
		return false;

	return client && client->mon &&
		   (client->mon->isoverview || client->mon->is_ws_overview);
}

static bool seat_pointer_focus_is_overview_client(struct wlr_seat *seat) {
	return seat && seat->pointer_state.focused_surface &&
		   seat_surface_is_overview_client(seat->pointer_state.focused_surface);
}

static bool seat_input_is_pointer_blocked(struct wlr_seat *seat) {
	return (server.selected_monitor &&
			(server.selected_monitor->isoverview ||
			 server.selected_monitor->is_ws_overview)) ||
		   seat_pointer_focus_is_overview_client(seat);
}

static bool
tablet_tool_focus_is_overview_client(struct wlr_tablet_v2_tablet_tool *tool) {
	return tool && tool->focused_surface &&
		   seat_surface_is_overview_client(tool->focused_surface);
}

void mango_seat_pointer_clear_focus(struct wlr_seat *seat) {
	if (seat)
		wlr_seat_pointer_clear_focus(seat);
}

void mango_seat_pointer_notify_clear_focus(struct wlr_seat *seat) {
	if (seat)
		wlr_seat_pointer_notify_clear_focus(seat);
}

void mango_seat_pointer_notify_enter(struct wlr_seat *seat,
									 struct wlr_surface *surface, double sx,
									 double sy) {
	if (!seat)
		return;

	if (seat_surface_is_overview_client(surface)) {
		wlr_seat_pointer_clear_focus(seat);
		return;
	}

	wlr_seat_pointer_notify_enter(seat, surface, sx, sy);
}

void mango_seat_pointer_notify_motion(struct wlr_seat *seat, uint32_t time_msec,
									  double sx, double sy) {
	if (seat && !seat_pointer_focus_is_overview_client(seat))
		wlr_seat_pointer_notify_motion(seat, time_msec, sx, sy);
}

uint32_t mango_seat_pointer_notify_button(struct wlr_seat *seat,
										  uint32_t time_msec, uint32_t button,
										  enum wl_pointer_button_state state) {
	if (!seat || seat_pointer_focus_is_overview_client(seat))
		return 0;
	return wlr_seat_pointer_notify_button(seat, time_msec, button, state);
}

void mango_seat_pointer_notify_axis(
	struct wlr_seat *seat, uint32_t time_msec, enum wl_pointer_axis orientation,
	double value, int32_t value_discrete, enum wl_pointer_axis_source source,
	enum wl_pointer_axis_relative_direction relative_direction) {
	if (seat && !seat_pointer_focus_is_overview_client(seat))
		wlr_seat_pointer_notify_axis(seat, time_msec, orientation, value,
									 value_discrete, source,
									 relative_direction);
}

void mango_seat_pointer_notify_frame(struct wlr_seat *seat) {
	if (seat && !seat_pointer_focus_is_overview_client(seat))
		wlr_seat_pointer_notify_frame(seat);
}

void mango_seat_pointer_warp(struct wlr_seat *seat, double sx, double sy) {
	if (seat && !seat_pointer_focus_is_overview_client(seat))
		wlr_seat_pointer_warp(seat, sx, sy);
}

void mango_seat_keyboard_notify_clear_focus(struct wlr_seat *seat) {
	if (seat) {
		client_cancel_focus_offer();
		wlr_seat_keyboard_notify_clear_focus(seat);
	}
}

void mango_seat_keyboard_notify_enter(
	struct wlr_seat *seat, struct wlr_surface *surface,
	const uint32_t keycodes[], size_t num_keycodes,
	const struct wlr_keyboard_modifiers *modifiers) {
	if (seat)
		wlr_seat_keyboard_notify_enter(seat, surface, keycodes, num_keycodes,
									   modifiers);
}

void mango_seat_keyboard_enter(struct wlr_seat *seat,
							   struct wlr_surface *surface,
							   const uint32_t keycodes[], size_t num_keycodes,
							   const struct wlr_keyboard_modifiers *modifiers) {
	if (seat)
		wlr_seat_keyboard_enter(seat, surface, keycodes, num_keycodes,
								modifiers);
}

void mango_seat_keyboard_notify_key(struct wlr_seat *seat, uint32_t time_msec,
									uint32_t key, uint32_t state) {
	if (seat)
		wlr_seat_keyboard_notify_key(seat, time_msec, key, state);
}

void mango_seat_keyboard_notify_modifiers(
	struct wlr_seat *seat, const struct wlr_keyboard_modifiers *modifiers) {
	if (seat)
		wlr_seat_keyboard_notify_modifiers(seat, modifiers);
}

void mango_seat_keyboard_send_key(struct wlr_seat *seat, uint32_t time_msec,
								  uint32_t key, uint32_t state) {
	if (seat)
		wlr_seat_keyboard_send_key(seat, time_msec, key, state);
}

void mango_seat_keyboard_send_modifiers(
	struct wlr_seat *seat, const struct wlr_keyboard_modifiers *modifiers) {
	if (seat)
		wlr_seat_keyboard_send_modifiers(seat, modifiers);
}

uint32_t mango_seat_touch_notify_down(struct wlr_seat *seat,
									  struct wlr_surface *surface,
									  uint32_t time_msec, int32_t touch_id,
									  double sx, double sy) {
	if (!seat || seat_surface_is_overview_client(surface))
		return 0;
	return wlr_seat_touch_notify_down(seat, surface, time_msec, touch_id, sx,
									  sy);
}

uint32_t mango_seat_touch_notify_up(struct wlr_seat *seat, uint32_t time_msec,
									int32_t touch_id) {
	if (!seat)
		return 0;
	return wlr_seat_touch_notify_up(seat, time_msec, touch_id);
}

void mango_seat_touch_notify_motion(struct wlr_seat *seat, uint32_t time_msec,
									int32_t touch_id, double sx, double sy) {
	if (!seat)
		return;

	struct wlr_touch_point *point = wlr_seat_touch_get_point(seat, touch_id);
	if ((point && seat_surface_is_overview_client(point->surface)) ||
		(!point && seat_input_is_pointer_blocked(seat)))
		return;

	wlr_seat_touch_notify_motion(seat, time_msec, touch_id, sx, sy);
}

void mango_seat_touch_notify_cancel(struct wlr_seat *seat,
									struct wlr_seat_client *seat_client) {
	if (seat && seat_client)
		wlr_seat_touch_notify_cancel(seat, seat_client);
}

void mango_seat_touch_notify_frame(struct wlr_seat *seat) {
	if (!seat)
		return;

	struct wlr_touch_point *point;
	wl_list_for_each(point, &seat->touch_state.touch_points, link) {
		if (seat_surface_is_overview_client(point->surface))
			return;
	}
	wlr_seat_touch_notify_frame(seat);
}

void mango_seat_touch_notify_clear_focus(struct wlr_seat *seat,
										 uint32_t time_msec, int32_t touch_id) {
	if (seat)
		wlr_seat_touch_notify_clear_focus(seat, time_msec, touch_id);
}

bool mango_tablet_tool_notify_proximity_in(
	struct wlr_tablet_v2_tablet_tool *tool, struct wlr_tablet_v2_tablet *tablet,
	struct wlr_surface *surface) {
	if (!tool || !tablet)
		return false;

	if (seat_surface_is_overview_client(surface)) {
		if (tool->focused_surface)
			wlr_tablet_v2_tablet_tool_notify_proximity_out(tool);
		return false;
	}

	wlr_tablet_v2_tablet_tool_notify_proximity_in(tool, tablet, surface);
	return true;
}

void mango_tablet_tool_notify_proximity_out(
	struct wlr_tablet_v2_tablet_tool *tool) {
	if (tool)
		wlr_tablet_v2_tablet_tool_notify_proximity_out(tool);
}

bool mango_tablet_tool_notify_down(struct wlr_tablet_v2_tablet_tool *tool) {
	if (!tool || tablet_tool_focus_is_overview_client(tool))
		return false;
	wlr_tablet_v2_tablet_tool_notify_down(tool);
	return true;
}

void mango_tablet_tool_notify_up(struct wlr_tablet_v2_tablet_tool *tool) {
	if (tool)
		wlr_tablet_v2_tablet_tool_notify_up(tool);
}

void mango_tablet_tool_notify_motion(struct wlr_tablet_v2_tablet_tool *tool,
									 double x, double y) {
	if (tool && !tablet_tool_focus_is_overview_client(tool))
		wlr_tablet_v2_tablet_tool_notify_motion(tool, x, y);
}

void mango_tablet_tool_notify_pressure(struct wlr_tablet_v2_tablet_tool *tool,
									   double pressure) {
	if (tool && !tablet_tool_focus_is_overview_client(tool))
		wlr_tablet_v2_tablet_tool_notify_pressure(tool, pressure);
}

void mango_tablet_tool_notify_distance(struct wlr_tablet_v2_tablet_tool *tool,
									   double distance) {
	if (tool && !tablet_tool_focus_is_overview_client(tool))
		wlr_tablet_v2_tablet_tool_notify_distance(tool, distance);
}

void mango_tablet_tool_notify_tilt(struct wlr_tablet_v2_tablet_tool *tool,
								   double x, double y) {
	if (tool && !tablet_tool_focus_is_overview_client(tool))
		wlr_tablet_v2_tablet_tool_notify_tilt(tool, x, y);
}

void mango_tablet_tool_notify_rotation(struct wlr_tablet_v2_tablet_tool *tool,
									   double degrees) {
	if (tool && !tablet_tool_focus_is_overview_client(tool))
		wlr_tablet_v2_tablet_tool_notify_rotation(tool, degrees);
}

void mango_tablet_tool_notify_slider(struct wlr_tablet_v2_tablet_tool *tool,
									 double position) {
	if (tool && !tablet_tool_focus_is_overview_client(tool))
		wlr_tablet_v2_tablet_tool_notify_slider(tool, position);
}

void mango_tablet_tool_notify_wheel(struct wlr_tablet_v2_tablet_tool *tool,
									double degrees, int32_t clicks) {
	if (tool && !tablet_tool_focus_is_overview_client(tool))
		wlr_tablet_v2_tablet_tool_notify_wheel(tool, degrees, clicks);
}

void mango_tablet_tool_notify_button(
	struct wlr_tablet_v2_tablet_tool *tool, uint32_t button,
	enum zwp_tablet_pad_v2_button_state state) {
	if (tool && !tablet_tool_focus_is_overview_client(tool))
		wlr_tablet_v2_tablet_tool_notify_button(tool, button, state);
}

uint32_t mango_tablet_pad_notify_enter(struct wlr_tablet_v2_tablet_pad *pad,
									   struct wlr_tablet_v2_tablet *tablet,
									   struct wlr_surface *surface) {
	if (!pad || !tablet || seat_surface_is_overview_client(surface))
		return 0;
	return wlr_tablet_v2_tablet_pad_notify_enter(pad, tablet, surface);
}

uint32_t mango_tablet_pad_notify_leave(struct wlr_tablet_v2_tablet_pad *pad,
									   struct wlr_surface *surface) {
	if (!pad || !surface)
		return 0;
	return wlr_tablet_v2_tablet_pad_notify_leave(pad, surface);
}

void mango_tablet_pad_notify_button(struct wlr_tablet_v2_tablet_pad *pad,
									size_t button, uint32_t time,
									enum zwp_tablet_pad_v2_button_state state) {
	if (pad && !seat_input_is_pointer_blocked(server.seat))
		wlr_tablet_v2_tablet_pad_notify_button(pad, button, time, state);
}

void mango_tablet_pad_notify_strip(struct wlr_tablet_v2_tablet_pad *pad,
								   uint32_t strip, double position, bool finger,
								   uint32_t time) {
	if (pad && !seat_input_is_pointer_blocked(server.seat))
		wlr_tablet_v2_tablet_pad_notify_strip(pad, strip, position, finger,
											  time);
}

void mango_tablet_pad_notify_ring(struct wlr_tablet_v2_tablet_pad *pad,
								  uint32_t ring, double position, bool finger,
								  uint32_t time) {
	if (pad && !seat_input_is_pointer_blocked(server.seat))
		wlr_tablet_v2_tablet_pad_notify_ring(pad, ring, position, finger, time);
}

void mango_tablet_pad_notify_mode(struct wlr_tablet_v2_tablet_pad *pad,
								  size_t group, uint32_t mode, uint32_t time) {
	if (pad && !seat_input_is_pointer_blocked(server.seat))
		wlr_tablet_v2_tablet_pad_notify_mode(pad, group, mode, time);
}

void mango_pointer_gestures_send_swipe_begin(
	struct wlr_pointer_gestures_v1 *gestures, struct wlr_seat *seat,
	uint32_t time_msec, uint32_t fingers) {
	if (gestures && !seat_input_is_pointer_blocked(seat))
		wlr_pointer_gestures_v1_send_swipe_begin(gestures, seat, time_msec,
												 fingers);
}

void mango_pointer_gestures_send_swipe_update(
	struct wlr_pointer_gestures_v1 *gestures, struct wlr_seat *seat,
	uint32_t time_msec, double dx, double dy) {
	if (gestures && !seat_input_is_pointer_blocked(seat))
		wlr_pointer_gestures_v1_send_swipe_update(gestures, seat, time_msec, dx,
												  dy);
}

void mango_pointer_gestures_send_swipe_end(
	struct wlr_pointer_gestures_v1 *gestures, struct wlr_seat *seat,
	uint32_t time_msec, bool cancelled) {
	if (gestures && !seat_input_is_pointer_blocked(seat))
		wlr_pointer_gestures_v1_send_swipe_end(gestures, seat, time_msec,
											   cancelled);
}

void mango_pointer_gestures_send_pinch_begin(
	struct wlr_pointer_gestures_v1 *gestures, struct wlr_seat *seat,
	uint32_t time_msec, uint32_t fingers) {
	if (gestures && !seat_input_is_pointer_blocked(seat))
		wlr_pointer_gestures_v1_send_pinch_begin(gestures, seat, time_msec,
												 fingers);
}

void mango_pointer_gestures_send_pinch_update(
	struct wlr_pointer_gestures_v1 *gestures, struct wlr_seat *seat,
	uint32_t time_msec, double dx, double dy, double scale, double rotation) {
	if (gestures && !seat_input_is_pointer_blocked(seat))
		wlr_pointer_gestures_v1_send_pinch_update(gestures, seat, time_msec, dx,
												  dy, scale, rotation);
}

void mango_pointer_gestures_send_pinch_end(
	struct wlr_pointer_gestures_v1 *gestures, struct wlr_seat *seat,
	uint32_t time_msec, bool cancelled) {
	if (gestures && !seat_input_is_pointer_blocked(seat))
		wlr_pointer_gestures_v1_send_pinch_end(gestures, seat, time_msec,
											   cancelled);
}

void mango_pointer_gestures_send_hold_begin(
	struct wlr_pointer_gestures_v1 *gestures, struct wlr_seat *seat,
	uint32_t time_msec, uint32_t fingers) {
	if (gestures && !seat_input_is_pointer_blocked(seat))
		wlr_pointer_gestures_v1_send_hold_begin(gestures, seat, time_msec,
												fingers);
}

void mango_pointer_gestures_send_hold_end(
	struct wlr_pointer_gestures_v1 *gestures, struct wlr_seat *seat,
	uint32_t time_msec, bool cancelled) {
	if (gestures && !seat_input_is_pointer_blocked(seat))
		wlr_pointer_gestures_v1_send_hold_end(gestures, seat, time_msec,
											  cancelled);
}

void mango_relative_pointer_send_relative_motion(
	struct wlr_relative_pointer_manager_v1 *manager, struct wlr_seat *seat,
	uint64_t time_usec, double dx, double dy, double dx_unaccel,
	double dy_unaccel) {
	if (manager && !seat_input_is_pointer_blocked(seat))
		wlr_relative_pointer_manager_v1_send_relative_motion(
			manager, seat, time_usec, dx, dy, dx_unaccel, dy_unaccel);
}

bool mango_input_method_keyboard_grab_send_key(
	struct wlr_input_method_keyboard_grab_v2 *keyboard_grab, uint32_t time,
	uint32_t key, uint32_t state) {
	if (!keyboard_grab)
		return false;
	wlr_input_method_keyboard_grab_v2_send_key(keyboard_grab, time, key, state);
	return true;
}

bool mango_input_method_keyboard_grab_send_modifiers(
	struct wlr_input_method_keyboard_grab_v2 *keyboard_grab,
	struct wlr_keyboard_modifiers *modifiers) {
	if (!keyboard_grab)
		return false;
	wlr_input_method_keyboard_grab_v2_send_modifiers(keyboard_grab, modifiers);
	return true;
}
