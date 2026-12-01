#ifndef __INPUT_POINTER_H__
#define __INPUT_POINTER_H__

#include "mango/common/types.h"
#include <libinput.h>
#include <stdbool.h>
#include <stdint.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_pointer.h>

/* Resize corners. */
enum { TOP_LEFT, TOP_RIGHT, BOTTOM_LEFT, BOTTOM_RIGHT };

/* Trackpad gesture directions. */
enum {
	SWIPE_UP,
	SWIPE_DOWN,
	SWIPE_LEFT,
	SWIPE_RIGHT,
	PINCH_INWARD = 6,
	PINCH_OUTWARD,
};

/* Cursor states. */
enum { CurNormal, CurPressed, CurMove, CurResize }; /* cursor */

/* Scroll wheel direction. */
enum { AxisUp, AxisDown, AxisLeft, AxisRight };

typedef struct PointerConstraint {
	struct wlr_pointer_constraint_v1 *constraint;
	struct wl_listener destroy;
	struct wl_listener commit;
} PointerConstraint;

struct LastCursor {
	enum wp_cursor_shape_device_v1_shape shape;
	struct wlr_surface *surface;
	int32_t hotspot_x;
	int32_t hotspot_y;
};

void toggle_hotarea(int32_t x_root, int32_t y_root);
void // Mouse scroll wheel event
handle_cursor_axis(struct wl_listener *listener, void *data);
Client *find_closest_tiled_client(Client *c);
void pointer_place_drag_tile(Client *c);
void pointer_place_drag_tile_on(Client *c, Client *target);
void // Mouse button event
handle_cursor_button(struct wl_listener *listener, void *data);
bool pointer_process_button_press(struct wlr_pointer_button_event *event);
void handle_last_cursor_surface_destroy(struct wl_listener *listener,
										void *data);
void handle_request_set_cursor_shape(struct wl_listener *listener, void *data);

void pointer_set_accel(struct libinput_device *device, bool natural_scrolling,
					   uint32_t mouse_accel_profile, double mouse_accel_speed);
void configure_pointer(struct wlr_input_device *wlr_device,
					   struct libinput_device *device);
void pointer_create(struct wlr_pointer *pointer);
void handle_new_pointer_constraint(struct wl_listener *listener, void *data);
void handle_pointer_constraint_commit(struct wl_listener *listener, void *data);
void pointer_constrain_cursor(struct wlr_pointer_constraint_v1 *constraint);
void pointer_deactivate_constraints_for_monitor(Monitor *m);
void pointer_check_confine_client(void);
void pointer_client_destroyed(Client *c);
void pointer_client_replaced(Client *old, Client *new);
void handle_cursor_frame(struct wl_listener *listener, void *data);
void pointer_warp_to_constraint_hint(void);
void handle_drag_icon_destroy(struct wl_listener *listener, void *data);
void handle_pointer_constraint_destroy(struct wl_listener *listener,
									   void *data);
void handle_cursor_motion_absolute(struct wl_listener *listener, void *data);
void pointer_resize_floating_window(Client *gc, double x, double y);
bool pointer_begin_move_resize(Client *gc, uint32_t mode, double x, double y,
							   uint32_t edge);
void pointer_end_grab_client(bool follow_pointer);
void pointer_process_motion(uint32_t time, struct wlr_input_device *device,
							double dx, double dy, double dx_unaccel,
							double dy_unaccel);
void handle_cursor_motion(struct wl_listener *listener, void *data);
void pointer_focus(Client *c, struct wlr_surface *surface, double sx, double sy,
				   uint32_t time);
void handle_request_start_drag(struct wl_listener *listener, void *data);
void handle_request_set_cursor(struct wl_listener *listener, void *data);
void handle_start_drag(struct wl_listener *listener, void *data);
void pointer_cursor_activity(void);
int32_t pointer_hide_cursor(void *data);
void pointer_warp_to_client(const Client *c);
void pointer_warp_to_monitor(Monitor *m);
void handle_new_virtual_pointer(struct wl_listener *listener, void *data);

#endif
