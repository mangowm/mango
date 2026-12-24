/* Trackpad gestures (swipe / pinch / hold). */
#include "mango/input/trackpad.h"
#include "mango/animation/client.h"
#include "mango/common/input-event-codes.h"
#include "mango/common/log.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/dispatch/bind.h"
#include "mango/input/device.h"
#include "mango/input/keyboard.h"
#include "mango/input/pointer.h"
#include "mango/input/seat.h"
#include "mango/ipc/ipc.h"
#include "mango/layout/arrange.h"
#include "mango/layout/dwindle.h"
#include "mango/layout/layout.h"
#include "mango/layout/scroll.h"
#include "mango/manage/client.h"
#include "mango/manage/layer.h"
#include "mango/manage/misc.h"
#include "mango/manage/monitor.h"
#include "mango/switcher/switcher.h"
#include "mango/workspace_overview/workspace_overview.h"
#include <math.h>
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
#include <wlr/util/region.h>

bool pointer_is_trackpad(struct wlr_pointer *pointer) {
	struct libinput_device *device;

	if (wlr_input_device_is_libinput(&pointer->base) &&
		(device = wlr_libinput_get_device_handle(&pointer->base))) {
		if (libinput_device_config_tap_get_finger_count(device) > 0) {
			return true;
		}
	}

	return false;
}

bool check_trackpad_disabled(struct wlr_pointer *pointer) {
	if (!config.disable_trackpad)
		return false;

	return pointer_is_trackpad(pointer);
}

bool trackpad_enabled(void) { return !config.disable_trackpad; }

static bool gesture_binding_matches(const GestureBinding *g, uint32_t motion,
									uint32_t fingers) {
	if (server.session_locked)
		' ' // dont fire gesters if session is lcoked
			return false;

	uint32_t mods = keyboard_hard_modifiers();

	return (g->iscommonmode ||
			(g->isdefaultmode && server.key_mode.isdefault) ||
			(strcmp(server.key_mode.mode, g->mode) == 0)) &&
		   CLEANMASK(mods) == CLEANMASK(g->mod) &&
		   fingers == g->fingers_count && g->func &&
		   (g->motion == ALLDIR || motion == g->motion);
}

static bool fire_gesture_motion(uint32_t motion, uint32_t fingers) {
	bool handled = false;

	for (int32_t ji = 0; ji < config.gesture_bindings_count; ji++) {
		const GestureBinding *g = &config.gesture_bindings[ji];
		if (gesture_binding_matches(g, motion, fingers)) {
			if (g->func == move_resize)
				continue;
			g->func(&g->arg);
			handled = true;
		}
	}

	return handled;
}

static bool gesture_has_axis_binding(uint32_t motion) {
	for (int32_t i = 0; i < config.gesture_bindings_count; i++) {
		const GestureBinding *g = &config.gesture_bindings[i];
		if (g->func != move_resize && gesture_binding_matches(g, motion, 2)) {
			return true;
		}
	}
	return false;
}

bool pointer_process_trackpad_axis(const struct wlr_pointer_axis_event *event) {
	uint32_t motion;
	int32_t direction;

	if (event->delta == 0) {
		return false;
	}

	if (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
		motion = event->delta > 0 ? SWIPE_DOWN : SWIPE_UP;
	} else {
		motion = event->delta > 0 ? SWIPE_RIGHT : SWIPE_LEFT;
	}
	direction = event->delta > 0 ? 1 : -1;

	if (!gesture_has_axis_binding(motion)) {
		return false;
	}

	if ((int32_t)event->time_msec - server.axis_apply_time >
			(int32_t)config.axis_bind_apply_timeout ||
		server.axis_apply_dir * direction < 0) {
		keyboard_cancel_pending_release_bind();
		fire_gesture_motion(motion, 2);
		server.axis_apply_time = event->time_msec;
	} else {
		server.axis_apply_time = event->time_msec;
	}
	server.axis_apply_dir = direction;

	return true;
}

static bool pinch_find_binding(uint32_t motion, uint32_t fingers,
							   const GestureBinding **out) {
	for (int32_t i = 0; i < config.gesture_bindings_count; i++) {
		const GestureBinding *g = &config.gesture_bindings[i];
		if (g->func == move_resize)
			continue;
		if (gesture_binding_matches(g, motion, fingers)) {
			if (out)
				*out = g;
			return true;
		}
	}
	return false;
}

static bool pinch_has_binding(uint32_t fingers) {
	return pinch_find_binding(PINCH_INWARD, fingers, NULL) ||
		   pinch_find_binding(PINCH_OUTWARD, fingers, NULL);
}

static uint32_t swipe_opposite_motion(uint32_t motion) {
	if (motion == SWIPE_LEFT)
		return SWIPE_RIGHT;
	if (motion == SWIPE_RIGHT)
		return SWIPE_LEFT;
	if (motion == SWIPE_UP)
		return SWIPE_DOWN;
	return SWIPE_UP;
}

#define SWIPE_LOCK_DISTANCE 16
#define SWIPE_FLICK_MAX_MS 200
#define PINCH_SCALE_THRESHOLD 0.1
#define PINCH_DRIVE_START_THRESHOLD 0.02
#define PINCH_DRIVE_FULL_SCALE 2.0

struct SwipeDrive {
	bool active;
	bool consumed;
	bool pan;
	bool drag;
	Monitor *mon;
	uint32_t fingers;
	Client *start_sel;
	bool horizontal;
	double base;
	double dir;
	double prev_axis;
	double avg_speed;
	uint32_t speed_points;
	uint32_t first_time;
	uint32_t last_time;
	double drag_prev_dx;
	double drag_prev_dy;
	uint32_t motion;
	double max_delta;
	int32_t (*func)(const Arg *);
	Arg arg;
	bool workspace_overview;
	bool workspace_overview_closing;
};

static struct SwipeDrive swipe_drive;
static bool swipe_active;
static bool swipe_locked;
static bool swipe_horizontal;

struct PinchGesture {
	bool active;
	bool consumed;
	bool action_executed;
	uint32_t fingers;
	double scale;
};

struct PinchDrive {
	bool active;
	Monitor *mon;
	uint32_t motion;
	double progress;
	bool closing;
};

static struct PinchGesture pinch_gesture;
static struct PinchDrive pinch_drive;

bool trackpad_gesture_drag_active(void) {
	return swipe_active && swipe_drive.drag && swipe_drive.active;
}

static FuncType view_opposite_func(FuncType func) {
	if (func == view_to_left)
		return view_to_right;
	if (func == view_to_right)
		return view_to_left;
	if (func == view_to_left_have_client)
		return view_to_right_have_client;
	if (func == view_to_right_have_client)
		return view_to_left_have_client;
	if (func == viewprev_have_client)
		return viewnext_have_client;
	if (func == viewnext_have_client)
		return viewprev_have_client;
	return NULL;
}

static bool swipe_func_is_view(FuncType func) {
	return view_opposite_func(func) != NULL;
}

static bool gesture_func_is_workspace_overview(FuncType func) {
	return func == toggle_workspace_overview ||
		   func == enter_workspace_overview || func == leave_workspace_overview;
}

static bool swipe_func_is_overview(FuncType func) {
	return func == toggle_overview || func == enter_overview ||
		   func == leave_overview || gesture_func_is_workspace_overview(func);
}

static bool gesture_workspace_overview_active(Monitor *m) {
	return m && (m->is_ws_overview || m->workspace_overview);
}

static bool swipe_layout_is_scroller(Monitor *m, bool *vertical) {
	if (!m || !m->pertag)
		return false;
	const Layout *l = m->pertag->ltidxs[get_mon_curtag(m)];
	if (!l)
		return false;
	if (l->id == VERTICAL_SCROLLER) {
		if (vertical)
			*vertical = true;
		return true;
	}
	if (l->id == SCROLLER) {
		if (vertical)
			*vertical = false;
		return true;
	}
	return false;
}

static bool swipe_func_drivable(FuncType func, const Arg *arg, uint32_t motion,
								Monitor *m) {
	if (func == move_resize)
		return true;

	if (swipe_func_is_view(func))
		return true;

	if (func == focus_direction) {
		bool vertical = false;
		if (!swipe_layout_is_scroller(m, &vertical))
			return false;
		if (vertical)
			return arg->i == UP || arg->i == DOWN;
		return arg->i == LEFT || arg->i == RIGHT;
	}

	if (func == toggle_overview) {
		if (motion != SWIPE_UP && motion != SWIPE_DOWN)
			return false;
		return m->isoverview ? motion == SWIPE_DOWN : motion == SWIPE_UP;
	}

	if (func == enter_overview) {
		if (motion != SWIPE_UP && motion != SWIPE_DOWN)
			return false;
		return !m->isoverview;
	}

	if (func == leave_overview) {
		if (motion != SWIPE_UP && motion != SWIPE_DOWN)
			return false;
		return m->isoverview;
	}

	if (gesture_func_is_workspace_overview(func)) {
		if (!config.animations || (motion != SWIPE_UP && motion != SWIPE_DOWN))
			return false;
		if (func == toggle_workspace_overview)
			return gesture_workspace_overview_active(m) ? motion == SWIPE_DOWN
														: motion == SWIPE_UP;
		if (func == enter_workspace_overview)
			return !gesture_workspace_overview_active(m) && motion == SWIPE_UP;
		return gesture_workspace_overview_active(m) && motion == SWIPE_DOWN;
	}

	return false;
}

static bool swipe_find_binding(uint32_t motion, uint32_t fingers,
							   const GestureBinding **out) {
	if (server.session_locked)
		return false;

	uint32_t mods = keyboard_hard_modifiers();

	for (int32_t ji = 0; ji < config.gesture_bindings_count; ji++) {
		const GestureBinding *g = &config.gesture_bindings[ji];
		if ((g->iscommonmode ||
			 (g->isdefaultmode && server.key_mode.isdefault) ||
			 (strcmp(server.key_mode.mode, g->mode) == 0)) &&
			CLEANMASK(mods) == CLEANMASK(g->mod) &&
			fingers == g->fingers_count && g->func &&
			(g->motion == ALLDIR || motion == g->motion)) {
			if (out)
				*out = g;
			return true;
		}
	}
	return false;
}

static bool swipe_has_running_transition(Monitor *m) {
	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {
		if (c->mon != m || !c->animation.running || !c->need_output_flush)
			continue;
		if (c->animation.action == TAG || c->animation.action == MOVE ||
			c->animation.action == OVERVIEW || c->animation.tagining ||
			c->animation.tagouting)
			return true;
	}
	return false;
}

static void swipe_drive_log_state(Monitor *m, const char *why, bool sel_changed,
								  Client *sel_before) {
	if (!m)
		return;

	int visible = 0;
	int tiled = 0;
	int running = 0;
	int geometry = 0;
	Client *c = NULL;

	wl_list_for_each(c, &server.clients, link) {
		if (c->mon != m)
			continue;
		if (VISIBLEON(c, m)) {
			visible++;
			if (ISTILED(c))
				tiled++;
		}
		if (c->animation.running && c->need_output_flush) {
			running++;
			if (c->animation.action == TAG || c->animation.action == MOVE ||
				c->animation.action == OVERVIEW)
				geometry++;
		}
	}

	mango_error(true, WLR_DEBUG,
				"swipe drive: %s (vis=%d tiled=%d run=%d geom=%d "
				"sel_changed=%d sel_before=%p sel_now=%p)\n",
				why, visible, tiled, running, geometry, sel_changed,
				(void *)sel_before, (void *)m->sel);
}

static void gesture_drive_freeze(Monitor *m) {
	server.gesture_drive_mon = m;
	server.gesture_drive_active = true;
}

static void gesture_drive_unfreeze(void) {
	server.gesture_drive_active = false;
	server.gesture_drive_mon = NULL;
}

static double swipe_drive_axis(void) {
	return swipe_horizontal ? server.swipe_dx : server.swipe_dy;
}

static void swipe_drive_apply(Monitor *m, double p) {
	Client *c = NULL;

	wl_list_for_each(c, &server.clients, link) {
		if (c->mon != m || !c->animation.running || !c->need_output_flush)
			continue;
		if (c->animation.action != TAG && c->animation.action != MOVE &&
			c->animation.action != OVERVIEW && !c->animation.tagining &&
			!c->animation.tagouting)
			continue;
		client_animation_set_progress(c, p);
	}

	request_fresh_all_monitors();
}

static void gesture_drive_apply_workspace_overview(Monitor *m, double p,
												   bool closing) {
	if (!m)
		return;
	workspace_overview_gesture_set_progress(m, closing ? 1.0 - p : p);
}

static bool pinch_func_drivable(FuncType func, Monitor *m) {
	if (!config.animations || !config.gesture_live || !m)
		return false;

	bool active = gesture_workspace_overview_active(m);
	if (func == toggle_workspace_overview)
		return true;
	if (func == enter_workspace_overview)
		return !active || workspace_overview_is_closing_on(m);
	return func == leave_workspace_overview && active;
}

static uint32_t pinch_motion_from_scale(double scale, double threshold) {
	if (scale > 1.0 + threshold)
		return PINCH_OUTWARD;
	if (scale < 1.0 - threshold)
		return PINCH_INWARD;
	return UNDIR;
}

static double pinch_drive_progress(double scale, uint32_t motion) {
	if (!isfinite(scale) || scale <= 0.0)
		return 0.0;

	bool outward = motion == PINCH_OUTWARD;
	if ((outward && scale <= 1.0) || (!outward && scale >= 1.0))
		return 0.0;

	double distance = outward ? log(scale) : -log(scale);
	double start = outward ? log1p(PINCH_DRIVE_START_THRESHOLD)
						   : -log1p(-PINCH_DRIVE_START_THRESHOLD);
	double full = log(PINCH_DRIVE_FULL_SCALE);
	if (distance <= start || full <= start)
		return 0.0;

	double progress = (distance - start) / (full - start);
	return CLAMP_FLOAT(progress, 0.0, 1.0);
}

static void pinch_drive_apply(void) {
	if (!pinch_drive.active || !pinch_drive.mon)
		return;
	gesture_drive_apply_workspace_overview(
		pinch_drive.mon, pinch_drive.progress, pinch_drive.closing);
}

static bool pinch_drive_begin(uint32_t motion, uint32_t fingers, double scale) {
	Monitor *m = server.selected_monitor;
	const GestureBinding *binding = NULL;
	if (!m || !pinch_find_binding(motion, fingers, &binding) ||
		!pinch_func_drivable(binding->func, m))
		return false;

	bool active = gesture_workspace_overview_active(m);
	bool closing = binding->func == leave_workspace_overview ||
				   (binding->func == toggle_workspace_overview && active &&
					!workspace_overview_is_closing_on(m));

	FuncType exec_func = binding->func;
	Arg exec_arg = binding->arg;

	gesture_drive_freeze(m);
	pinch_gesture.action_executed = true;
	exec_func(&exec_arg);
	if (!workspace_overview_gesture_begin(m, closing)) {
		gesture_drive_unfreeze();
		return false;
	}

	pinch_drive.active = true;
	pinch_drive.mon = m;
	pinch_drive.motion = motion;
	pinch_drive.progress = pinch_drive_progress(scale, motion);
	pinch_drive.closing = closing;
	pinch_drive_apply();
	return true;
}

static bool pinch_drive_end(bool cancelled) {
	if (!pinch_drive.active)
		return false;

	Monitor *m = pinch_drive.mon;
	bool closing = pinch_drive.closing;
	bool commit =
		!cancelled && pinch_drive.progress >= config.gesture_swipe_cancel_ratio;

	gesture_drive_unfreeze();
	if (m) {
		if (commit)
			workspace_overview_gesture_finish(m, closing);
		else
			workspace_overview_gesture_cancel(m, closing);
	}
	request_fresh_all_monitors();
	memset(&pinch_drive, 0, sizeof(pinch_drive));
	return true;
}

static bool swipe_drive_pan_target(Monitor *m, double offset, Client **out) {
	if (!m || !m->sel)
		return false;

	double mon_cx = m->w.x + m->w.width / 2.0;
	double mon_cy = m->w.y + m->w.height / 2.0;
	Client *best = NULL;
	double best_dist = 0;
	bool horizontal = swipe_horizontal;

	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {
		/* Scroller pages include maximized/fullscreen windows, which are
		 * excluded by ISTILED; keep the drag strip consistent with scroller()
		 * so a maximized/fullscreen page can be panned away like any other. */
		if (c->mon != m || !VISIBLEON(c, m) || !ISSCROLLTILED(c))
			continue;

		double cx = c->geom.x + c->geom.width / 2.0;
		double cy = c->geom.y + c->geom.height / 2.0;
		if (horizontal)
			cx += offset;
		else
			cy += offset;

		double dx = cx - mon_cx;
		double dy = cy - mon_cy;
		double dist = dx * dx + dy * dy;
		if (!best || dist < best_dist) {
			best = c;
			best_dist = dist;
		}
	}

	if (out)
		*out = best;
	return best != NULL;
}

static void swipe_drive_apply_pan(Monitor *m, double offset) {
	Client *c = NULL;
	bool horizontal = swipe_horizontal;

	wl_list_for_each(c, &server.clients, link) {
		if (c->mon != m || !VISIBLEON(c, m) || !ISSCROLLTILED(c))
			continue;

		struct wlr_box box = c->geom;
		if (horizontal)
			box.x += (int32_t)llround(offset);
		else
			box.y += (int32_t)llround(offset);

		wlr_scene_node_set_position(&c->scene->node, box.x, box.y);
		c->animation.current = box;
		c->current = box;
		client_set_clip(c);
	}

	request_fresh_all_monitors();
}

/* Computes the pan range that keeps at least one window centrable, then
 * applies a soft rubber band outside of it so the strip never hard-stops
 * mid-gesture. */
static double swipe_drive_pan_offset(Monitor *m, double raw) {
	double lo = 0, hi = 0;
	bool first = true;
	bool horizontal = swipe_horizontal;
	double mon_center = (horizontal ? m->w.width : m->w.height) / 2.0;

	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {
		if (c->mon != m || !VISIBLEON(c, m) || !ISSCROLLTILED(c))
			continue;

		double center = horizontal ? c->geom.x + c->geom.width / 2.0
								   : c->geom.y + c->geom.height / 2.0;
		double center_rel = center - (horizontal ? m->w.x : m->w.y);
		double o = mon_center - center_rel;
		if (first) {
			lo = hi = o;
			first = false;
		} else {
			if (o < lo)
				lo = o;
			if (o > hi)
				hi = o;
		}
	}

	if (first)
		return raw;

	/* Soft rubber band outside the valid range; never a hard stop. */
	if (raw < lo)
		return lo + (raw - lo) * 0.25;
	if (raw > hi)
		return hi + (raw - hi) * 0.25;
	return raw;
}

static bool swipe_drive_pan_flick_target(Monitor *m, double dir,
										 double *out_offset, Client **out) {
	if (!m || !m->sel)
		return false;

	bool horizontal = swipe_horizontal;
	double mon_origin = horizontal ? m->w.x : m->w.y;
	double mon_center = (horizontal ? m->w.width : m->w.height) / 2.0;
	double sel_center = horizontal ? m->sel->geom.x + m->sel->geom.width / 2.0
								   : m->sel->geom.y + m->sel->geom.height / 2.0;
	double base_offset = mon_center - (sel_center - mon_origin);

	Client *best = NULL;
	double best_delta = 0;
	double best_offset = 0;
	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {
		if (c->mon != m || !VISIBLEON(c, m) || !ISSCROLLTILED(c) || c == m->sel)
			continue;

		double center = horizontal ? c->geom.x + c->geom.width / 2.0
								   : c->geom.y + c->geom.height / 2.0;
		double offset = mon_center - (center - mon_origin);
		double delta = (offset - base_offset) * dir;
		if (delta <= 0)
			continue;
		if (!best || delta < best_delta) {
			best = c;
			best_delta = delta;
			best_offset = offset;
		}
	}

	if (!best)
		return false;

	if (out_offset)
		*out_offset = best_offset;
	if (out)
		*out = best;
	return true;
}

static bool swipe_drive_begin(uint32_t fingers) {
	Monitor *m = server.selected_monitor;
	if (!m)
		return false;
	Client *sel_before = m->sel;

	double axis = swipe_drive_axis();
	uint32_t motion = swipe_horizontal ? (axis < 0 ? SWIPE_LEFT : SWIPE_RIGHT)
									   : (axis < 0 ? SWIPE_UP : SWIPE_DOWN);

	const GestureBinding *binding = NULL;
	if (!swipe_find_binding(motion, fingers, &binding) ||
		!swipe_func_drivable(binding->func, &binding->arg, motion, m))
		return false;

	FuncType exec_func = binding->func;
	Arg exec_arg = binding->arg;

	bool drag = exec_func == move_resize;
	if (!config.gesture_live && !drag)
		return false;

	swipe_drive.consumed = true;
	swipe_drive.mon = m;
	swipe_drive.fingers = fingers;
	swipe_drive.horizontal = swipe_horizontal;
	swipe_drive.dir = axis < 0 ? -1.0 : 1.0;
	swipe_drive.base = axis - swipe_drive.dir * SWIPE_LOCK_DISTANCE;
	swipe_drive.motion = motion;
	swipe_drive.func = exec_func;
	swipe_drive.arg = exec_arg;
	swipe_drive.active = false;
	swipe_drive.pan = false;
	swipe_drive.drag = false;
	swipe_drive.start_sel = sel_before;

	if (drag) {
		Client *target = m->sel;

		if (!pointer_begin_move_resize(target, exec_arg.ui, server.cursor->x,
									   server.cursor->y, 0)) {
			swipe_drive.consumed = false;
			swipe_drive_log_state(m, "drag: no window to move", false,
								  sel_before);
			return false;
		}

		swipe_drive.drag = true;
		swipe_drive.active = true;
		swipe_drive.drag_prev_dx = server.swipe_dx;
		swipe_drive.drag_prev_dy = server.swipe_dy;
		swipe_drive_log_state(m, "dragging window", false, sel_before);
		return true;
	}

	if (exec_func == focus_direction) {
		swipe_drive.base = axis;
		swipe_drive.pan = true;
		swipe_drive.active = true;
		gesture_drive_freeze(m);
		swipe_drive_apply_pan(m, 0.0);
		swipe_drive_log_state(m, "panning scroller", false, sel_before);
		return true;
	}

	if (gesture_func_is_workspace_overview(exec_func)) {
		bool closing = exec_func == leave_workspace_overview ||
					   (exec_func == toggle_workspace_overview &&
						gesture_workspace_overview_active(m));
		gesture_drive_freeze(m);
		exec_func(&exec_arg);
		if (!workspace_overview_gesture_begin(m, closing)) {
			gesture_drive_unfreeze();
			swipe_drive_log_state(m, "workspace overview did not open", false,
								  sel_before);
			return true;
		}

		swipe_drive.workspace_overview = true;
		swipe_drive.workspace_overview_closing = closing;
		swipe_drive.active = true;
		gesture_drive_apply_workspace_overview(m, 0.0, closing);
		swipe_drive_log_state(m,
							  closing ? "closing workspace overview"
									  : "opening workspace overview",
							  false, sel_before);
		return true;
	}

	gesture_drive_freeze(m);
	exec_func(&exec_arg);

	if (!swipe_has_running_transition(m)) {
		gesture_drive_unfreeze();
		swipe_drive_log_state(m, "fired but no transition",
							  m->sel != sel_before, sel_before);
		mango_error(true, WLR_DEBUG,
					"swipe drive: %s fired but produced no transition\n",
					binding->func == toggle_overview   ? "toggle_overview"
					: binding->func == enter_overview  ? "enter_overview"
					: binding->func == leave_overview  ? "leave_overview"
					: binding->func == focus_direction ? "focus_direction"
													   : "view switch");
		return true; /* command had no effect (edge, empty tag, ...) */
	}

	swipe_drive.active = true;
	swipe_drive_apply(m, 0.0);
	swipe_drive_log_state(m, "driving transition", m->sel != sel_before,
						  sel_before);
	mango_error(true, WLR_DEBUG,
				"swipe drive: driving transition, motion=%u fingers=%u\n",
				swipe_drive.motion, swipe_drive.fingers);
	return true;
}

static bool swipe_drive_fire_opposite(void) {
	if (!swipe_drive.func)
		return false;

	if (swipe_func_is_view(swipe_drive.func)) {
		FuncType opposite = view_opposite_func(swipe_drive.func);
		if (!opposite)
			return false;
		opposite(&swipe_drive.arg);
		swipe_drive.func = opposite;
	} else if (swipe_drive.func == focus_direction) {
		Arg a = swipe_drive.arg;
		if (swipe_drive.motion == SWIPE_LEFT)
			a.i = RIGHT;
		else if (swipe_drive.motion == SWIPE_RIGHT)
			a.i = LEFT;
		else if (swipe_drive.motion == SWIPE_UP)
			a.i = DOWN;
		else
			a.i = UP;
		focus_direction(&a);
		swipe_drive.arg = a;
	} else if (swipe_drive.func == toggle_overview) {
		toggle_overview(&swipe_drive.arg);
	} else if (swipe_drive.func == enter_overview) {
		leave_overview(&swipe_drive.arg);
		swipe_drive.func = leave_overview;
	} else if (swipe_drive.func == leave_overview) {
		enter_overview(&swipe_drive.arg);
		swipe_drive.func = enter_overview;
	} else if (gesture_func_is_workspace_overview(swipe_drive.func)) {
		workspace_overview_gesture_cancel(
			swipe_drive.mon, swipe_drive.workspace_overview_closing);
	} else {
		return false;
	}

	swipe_drive.motion = swipe_opposite_motion(swipe_drive.motion);
	swipe_drive.dir = -swipe_drive.dir;
	return true;
}

static void swipe_drive_apply_drag(Monitor *m, uint32_t time) {
	double distance = config.gesture_swipe_distance;
	double scale_x, scale_y;
	double dx, dy;

	if (!server.grab_client || !m || distance <= 0)
		return;

	scale_x = (double)m->w.width / distance;
	scale_y = (double)m->w.height / distance;

	dx = (server.swipe_dx - swipe_drive.drag_prev_dx) * scale_x;
	dy = (server.swipe_dy - swipe_drive.drag_prev_dy) * scale_y;
	swipe_drive.drag_prev_dx = server.swipe_dx;
	swipe_drive.drag_prev_dy = server.swipe_dy;

	if (dx == 0.0 && dy == 0.0)
		return;

	pointer_process_motion(time, NULL, dx, dy, dx, dy);
	request_fresh_all_monitors();
}

/* Advance the driven transition on every swipe update.  Returns true when the
 * compositor took over the gesture. */
static bool swipe_drive_update(uint32_t fingers, uint32_t time) {
	if (!swipe_active)
		return false;

	double adx = fabs(server.swipe_dx);
	double ady = fabs(server.swipe_dy);
	if (!swipe_locked) {
		if (adx < SWIPE_LOCK_DISTANCE && ady < SWIPE_LOCK_DISTANCE)
			return false;
		swipe_locked = true;
		swipe_horizontal = adx >= ady;
	}

	double axis = swipe_drive_axis();
	double step = fabs(axis - swipe_drive.prev_axis);
	swipe_drive.prev_axis = axis;
	if (swipe_drive.speed_points < 1000) {
		swipe_drive.avg_speed =
			(swipe_drive.avg_speed * swipe_drive.speed_points + step) /
			(swipe_drive.speed_points + 1);
		if (swipe_drive.speed_points == 0)
			swipe_drive.first_time = time;
		swipe_drive.speed_points++;
		swipe_drive.last_time = time;
	}

	if (!swipe_drive.active) {
		if (swipe_drive.consumed)
			return true;
		return swipe_drive_begin(fingers);
	}

	Monitor *m = swipe_drive.mon;

	if (swipe_drive.drag) {
		swipe_drive_apply_drag(m, time);
		return true;
	}

	double distance = config.gesture_swipe_distance;
	double delta = (axis - swipe_drive.base) * swipe_drive.dir;
	double p = delta / distance;

	if (swipe_drive.pan) {
		double extent = swipe_horizontal ? m->w.width : m->w.height;
		double raw = ((axis - swipe_drive.base) / distance) * extent;
		double offset = swipe_drive_pan_offset(m, raw);
		swipe_drive_apply_pan(m, offset);
		return true;
	}

	if (swipe_drive.workspace_overview) {
		double p = delta / distance;
		if (p < 0.0)
			p = 0.0;
		if (p > 1.0)
			p = 1.0;
		gesture_drive_apply_workspace_overview(
			m, p, swipe_drive.workspace_overview_closing);
		return true;
	}

	if (p >= 1.0) {
		swipe_drive_apply(m, 1.0);
		return true;
	}

	if (delta > swipe_drive.max_delta)
		swipe_drive.max_delta = delta;
	if (p < 0.0)
		p = 0.0;
	if (p > 1.0)
		p = 1.0;
	swipe_drive_apply(m, p);
	return true;
}

static void swipe_drive_end(bool cancelled) {
	Monitor *m = swipe_drive.mon;

	if (swipe_drive.drag) {
		pointer_end_grab_client(false);
		swipe_drive.drag = false;
		swipe_drive.active = false;
		swipe_drive.consumed = false;
		swipe_drive.speed_points = 0;
		swipe_drive.avg_speed = 0;
		return;
	}

	if (swipe_drive.active && m) {
		if (swipe_drive.pan) {
			double axis = swipe_drive_axis();
			double distance = config.gesture_swipe_distance;
			double extent = swipe_horizontal ? m->w.width : m->w.height;
			double raw = ((axis - swipe_drive.base) / distance) * extent;
			double offset = swipe_drive_pan_offset(m, raw);

			gesture_drive_unfreeze();

			Client *target = NULL;
			swipe_drive_pan_target(m, offset, &target);

			uint32_t dur = swipe_drive.last_time - swipe_drive.first_time;
			bool speed_hit = swipe_drive.speed_points > 0 &&
							 swipe_drive.avg_speed >=
								 config.gesture_swipe_min_speed_to_force;
			bool quick_hit =
				swipe_drive.speed_points > 0 && dur <= SWIPE_FLICK_MAX_MS;

			if (target == swipe_drive.start_sel && (speed_hit || quick_hit)) {
				double dir = raw < 0 ? -1.0 : 1.0;
				double flick_offset = offset;

				if (swipe_drive_pan_flick_target(m, dir, &flick_offset,
												 &target))
					offset = flick_offset;
			}

			if (!cancelled && target && target != swipe_drive.start_sel) {
				mango_error(true, WLR_DEBUG,
							"swipe drive: pan commit, offset=%.0f target=%p\n",
							offset, (void *)target);

				int32_t shift = (int32_t)llround(offset);
				if (shift) {
					Client *c = NULL;
					wl_list_for_each(c, &server.clients, link) {
						if (c->mon != m || !VISIBLEON(c, m) ||
							!ISSCROLLTILED(c))
							continue;
						if (swipe_horizontal)
							c->geom.x += shift;
						else
							c->geom.y += shift;
					}
				}

				client_focus(target, 1, false);
				arrange(m, false, false);
			} else {
				mango_error(true, WLR_DEBUG,
							"swipe drive: pan revert, offset=%.0f\n", offset);
				arrange(m, false, false);
			}

			swipe_drive.active = false;
			swipe_drive.consumed = false;
			swipe_drive.speed_points = 0;
			swipe_drive.avg_speed = 0;
			return;
		}

		double axis = swipe_drive_axis();
		double distance = config.gesture_swipe_distance;
		double delta = (axis - swipe_drive.base) * swipe_drive.dir;
		double p = delta / distance;
		if (p < 0.0)
			p = 0.0;
		if (p > 1.0)
			p = 1.0;

		uint32_t dur = swipe_drive.last_time - swipe_drive.first_time;
		bool flick =
			swipe_drive.speed_points > 0 &&
			delta >= swipe_drive.max_delta - SWIPE_LOCK_DISTANCE &&
			(swipe_drive.avg_speed >= config.gesture_swipe_min_speed_to_force ||
			 dur <= SWIPE_FLICK_MAX_MS);
		bool commit =
			!cancelled &&
			(swipe_func_is_overview(swipe_drive.func) ||
			 delta >= distance * config.gesture_swipe_cancel_ratio || flick);

		gesture_drive_unfreeze();

		if (commit) {
			mango_error(true, WLR_DEBUG,
						"swipe drive: commit, p=%.2f speed=%.1f\n", p,
						swipe_drive.avg_speed);
			if (swipe_drive.workspace_overview) {
				workspace_overview_gesture_finish(
					m, swipe_drive.workspace_overview_closing);
			} else {
				Client *c = NULL;
				wl_list_for_each(c, &server.clients, link) {
					if (c->mon != m || !c->animation.running ||
						!c->need_output_flush)
						continue;
					if (c->animation.action != TAG &&
						c->animation.action != MOVE &&
						c->animation.action != OVERVIEW &&
						!c->animation.tagining && !c->animation.tagouting)
						continue;

					client_animation_resume(c, 1.0 - p);
				}
			}
			request_fresh_all_monitors();
			if (!config.animations)
				pointer_process_motion(0, NULL, 0, 0, 0, 0);
		} else {
			mango_error(true, WLR_DEBUG,
						"swipe drive: revert, p=%.2f speed=%.1f\n", p,
						swipe_drive.avg_speed);
			swipe_drive_fire_opposite();
		}

		swipe_drive.active = false;
	}

	swipe_drive.consumed = false;
	swipe_drive.speed_points = 0;
	swipe_drive.avg_speed = 0;
}

void handle_cursor_swipe_begin(struct wl_listener *listener, void *data) {
	struct wlr_pointer_swipe_begin_event *event = data;

	if (!trackpad_enabled()) {
		return;
	}

	keyboard_cancel_pending_release_bind();

	gesture_drive_unfreeze();
	swipe_active = true;
	swipe_locked = false;
	swipe_horizontal = false;
	memset(&swipe_drive, 0, sizeof(swipe_drive));
	server.swipe_fingers = event->fingers;
	server.swipe_dx = 0;
	server.swipe_dy = 0;

	// Forward swipe begin event to client
	mango_pointer_gestures_send_swipe_begin(
		server.pointer_gestures, server.seat, event->time_msec, event->fingers);
}

void handle_cursor_swipe_update(struct wl_listener *listener, void *data) {
	struct wlr_pointer_swipe_update_event *event = data;

	if (!trackpad_enabled()) {
		return;
	}

	server.swipe_fingers = event->fingers;
	// Accumulate swipe distance
	server.swipe_dx += event->dx;
	server.swipe_dy += event->dy;

	if (!server.session_locked)
		swipe_drive_update(event->fingers, event->time_msec);

	// Forward swipe update event to client
	mango_pointer_gestures_send_swipe_update(server.pointer_gestures,
											 server.seat, event->time_msec,
											 event->dx, event->dy);
}

void handle_cursor_swipe_end(struct wl_listener *listener, void *data) {
	struct wlr_pointer_swipe_end_event *event = data;

	if (!trackpad_enabled()) {
		return;
	}

	bool consumed = swipe_drive.consumed;
	/* A lock engaging mid-swipe must revert, not commit, the driven
	 * transition. */
	swipe_drive_end(event->cancelled || server.session_locked);

	if (!consumed && !event->cancelled) {
		/* No finger-driven transition: keep the previous release-based
		 * behavior so short flicks and non-drivable bindings still work. */
		pointer_process_swipe_end(event);
	}

	// Forward swipe end event to client
	mango_pointer_gestures_send_swipe_end(server.pointer_gestures, server.seat,
										  event->time_msec, event->cancelled);

	swipe_active = false;
	server.swipe_dx = 0;
	server.swipe_dy = 0;
}

void handle_cursor_pinch_begin(struct wl_listener *listener, void *data) {
	struct wlr_pointer_pinch_begin_event *event = data;

	if (!trackpad_enabled()) {
		return;
	}

	keyboard_cancel_pending_release_bind();

	if (pinch_drive.active)
		pinch_drive_end(true);
	memset(&pinch_gesture, 0, sizeof(pinch_gesture));
	memset(&pinch_drive, 0, sizeof(pinch_drive));
	pinch_gesture.active = true;
	pinch_gesture.fingers = event->fingers;
	pinch_gesture.scale = 1.0;
	pinch_gesture.consumed = pinch_has_binding(event->fingers);

	if (pinch_gesture.consumed)
		return;

	// Forward pinch begin event to client
	mango_pointer_gestures_send_pinch_begin(
		server.pointer_gestures, server.seat, event->time_msec, event->fingers);
}

void handle_cursor_pinch_update(struct wl_listener *listener, void *data) {
	struct wlr_pointer_pinch_update_event *event = data;

	if (!trackpad_enabled()) {
		return;
	}

	if (pinch_gesture.active && pinch_gesture.consumed) {
		pinch_gesture.scale = event->scale;
		if (server.session_locked)
			return;
		if (pinch_drive.active) {
			pinch_drive.progress =
				pinch_drive_progress(pinch_gesture.scale, pinch_drive.motion);
			pinch_drive_apply();
		} else if (!pinch_gesture.action_executed) {
			uint32_t motion = pinch_motion_from_scale(
				pinch_gesture.scale, PINCH_DRIVE_START_THRESHOLD);
			if (motion != UNDIR)
				pinch_drive_begin(motion, pinch_gesture.fingers,
								  pinch_gesture.scale);
		}
		return;
	}

	// Forward pinch update event to client
	mango_pointer_gestures_send_pinch_update(
		server.pointer_gestures, server.seat, event->time_msec, event->dx,
		event->dy, event->scale, event->rotation);
}

void handle_cursor_pinch_end(struct wl_listener *listener, void *data) {
	struct wlr_pointer_pinch_end_event *event = data;

	if (!trackpad_enabled()) {
		return;
	}

	bool consumed = pinch_gesture.active && pinch_gesture.consumed;
	bool action_executed = pinch_gesture.action_executed;
	uint32_t fingers = pinch_gesture.fingers;
	double scale = pinch_gesture.scale;
	bool drove = pinch_drive_end(event->cancelled || server.session_locked);
	memset(&pinch_gesture, 0, sizeof(pinch_gesture));

	if (consumed) {
		if (event->cancelled || drove || action_executed)
			return;

		uint32_t motion = pinch_motion_from_scale(scale, PINCH_SCALE_THRESHOLD);
		if (motion != UNDIR)
			fire_gesture_motion(motion, fingers);
		return;
	}

	// Forward pinch end event to client
	mango_pointer_gestures_send_pinch_end(server.pointer_gestures, server.seat,
										  event->time_msec, event->cancelled);
}

void handle_cursor_hold_begin(struct wl_listener *listener, void *data) {
	struct wlr_pointer_hold_begin_event *event = data;

	if (!trackpad_enabled()) {
		return;
	}

	keyboard_cancel_pending_release_bind();

	// Forward hold begin event to client
	mango_pointer_gestures_send_hold_begin(server.pointer_gestures, server.seat,
										   event->time_msec, event->fingers);
}

void handle_cursor_hold_end(struct wl_listener *listener, void *data) {
	struct wlr_pointer_hold_end_event *event = data;

	if (!trackpad_enabled()) {
		return;
	}

	// Forward hold end event to client
	mango_pointer_gestures_send_hold_end(server.pointer_gestures, server.seat,
										 event->time_msec, event->cancelled);
}

// New from here
int32_t pointer_process_swipe_end(struct wlr_pointer_swipe_end_event *event) {
	uint32_t motion;
	uint32_t adx = (int32_t)round(fabs(server.swipe_dx));
	uint32_t ady = (int32_t)round(fabs(server.swipe_dy));

	if (event->cancelled) {
		return 0;
	}

	// Require absolute distance movement beyond a small thresh-hold
	if (adx * adx + ady * ady <
		config.swipe_min_threshold * config.swipe_min_threshold) {
		return 0;
	}

	if (adx > ady) {
		motion = server.swipe_dx < 0 ? SWIPE_LEFT : SWIPE_RIGHT;
	} else {
		motion = server.swipe_dy < 0 ? SWIPE_UP : SWIPE_DOWN;
	}

	return fire_gesture_motion(motion, server.swipe_fingers) ? 1 : 0;
}
