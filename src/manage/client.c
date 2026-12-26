#include "mango/manage/client.h"
#include "mango/animation/client.h"
#include "mango/common/input-event-codes.h"
#include "mango/common/log.h"
#include "mango/common/scene_node.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/dispatch/bind.h"
#include "mango/draw/title-message-bar.h"
#include "mango/ext-protocol/foreign-toplevel.h"
#include "mango/ext-protocol/text-input.h"
#include "mango/input/keyboard.h"
#include "mango/input/pointer.h"
#include "mango/input/seat.h"
#include "mango/ipc/ipc.h"
#include "mango/layout/arrange.h"
#include "mango/layout/dwindle.h"
#include "mango/layout/layout.h"
#include "mango/layout/scroll.h"
#include "mango/layout/tag_ratio.h"
#include "mango/manage/drag_drop.h"
#include "mango/manage/layer.h"
#include "mango/manage/misc.h"
#include "mango/manage/monitor.h"
#include "mango/manage/tab.h"
#include "mango/manage/xwayland_primary.h"
#include "mango/overview/overview.h"
#include "mango/switcher/switcher.h"
#include "mango/workspace_overview/workspace_overview.h"
#include <fcntl.h>
#include <scenefx/render/fx_renderer/fx_renderer.h>
#include <scenefx/types/fx/blur_data.h>
#include <scenefx/types/fx/clipped_region.h>
#include <scenefx/types/wlr_scene.h>
#include <unistd.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_color_management_v1.h>
#include <wlr/types/wlr_color_representation_v1.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/transform.h>
#ifdef XWAYLAND
#include <X11/Xlib.h>
#include <wlr/xwayland.h>
#include <xcb/xcb_icccm.h>
#endif

static const char broken[] = "broken";

int32_t client_is_x11(Client *c) {
#ifdef XWAYLAND
	return c->type == X11;
#endif
	return 0;
}

struct wlr_surface *client_surface(Client *c) {
#ifdef XWAYLAND
	if (client_is_x11(c))
		return c->surface.xwayland->surface;
#endif
	return c->surface.xdg->surface;
}

bool client_stay_focused_blocks(Client *incoming) {
	Client *current =
		server.selected_monitor ? server.selected_monitor->sel : NULL;
	if (!incoming || !current || incoming == current || !current->stayfocused ||
		current->iskilling || !current->mon)
		return false;

	struct wlr_surface *surface = client_surface(current);
	return surface && surface->mapped && VISIBLEON(current, current->mon);
}

bool client_uses_transparent_rendering(Client *c) {
	struct wlr_surface *surface = client_surface(c);
	if (!surface) {
		return false;
	}

	/* Client-requested wp_alpha_modifier_v1 state. */
	if (wlr_alpha_modifier_v1_get_surface_state(surface) != NULL) {
		return true;
	}

	/* Clients such as kitty render transparency directly into an alpha buffer.
	 */
	return surface->buffer && !wlr_buffer_is_opaque(&surface->buffer->base);
}
int32_t toplevel_from_wlr_surface(struct wlr_surface *s, Client **pc,
								  LayerSurface **pl) {
	struct wlr_xdg_surface *xdg_surface, *tmp_xdg_surface;
	struct wlr_surface *root_surface;
	struct wlr_layer_surface_v1 *layer_surface;
	Client *c = NULL;
	LayerSurface *l = NULL;
	int32_t type = -1;
#ifdef XWAYLAND
	struct wlr_xwayland_surface *xsurface;
#endif

	if (!s)
		return -1;
	root_surface = wlr_surface_get_root_surface(s);

#ifdef XWAYLAND
	if ((xsurface = wlr_xwayland_surface_try_from_wlr_surface(root_surface))) {
		c = xsurface->data;
		type = c->type;
		goto end;
	}
#endif

	if ((layer_surface =
			 wlr_layer_surface_v1_try_from_wlr_surface(root_surface))) {
		l = layer_surface->data;
		type = LayerShell;
		goto end;
	}

	xdg_surface = wlr_xdg_surface_try_from_wlr_surface(root_surface);
	while (xdg_surface) {
		tmp_xdg_surface = NULL;
		switch (xdg_surface->role) {
		case WLR_XDG_SURFACE_ROLE_POPUP:
			if (!xdg_surface->popup || !xdg_surface->popup->parent)
				return -1;

			tmp_xdg_surface = wlr_xdg_surface_try_from_wlr_surface(
				xdg_surface->popup->parent);

			if (!tmp_xdg_surface)
				return toplevel_from_wlr_surface(xdg_surface->popup->parent, pc,
												 pl);

			xdg_surface = tmp_xdg_surface;
			break;
		case WLR_XDG_SURFACE_ROLE_TOPLEVEL:
			c = xdg_surface->data;
			type = c->type;
			goto end;
		case WLR_XDG_SURFACE_ROLE_NONE:
			return -1;
		}
	}

end:
	if (pl)
		*pl = l;
	if (pc)
		*pc = c;
	return type;
}
void client_activate_surface(struct wlr_surface *s, int32_t activated) {
	struct wlr_xdg_toplevel *toplevel;
#ifdef XWAYLAND
	struct wlr_xwayland_surface *xsurface;
	if ((xsurface = wlr_xwayland_surface_try_from_wlr_surface(s))) {
		if (activated && xsurface->minimized)
			wlr_xwayland_surface_set_minimized(xsurface, false);
		wlr_xwayland_surface_activate(xsurface, activated);
		return;
	}
#endif
	if ((toplevel = wlr_xdg_toplevel_try_from_wlr_surface(s)))
		wlr_xdg_toplevel_set_activated(toplevel, activated);
}

const char *client_get_appid(Client *c) {
#ifdef XWAYLAND
	if (client_is_x11(c))
		return c->surface.xwayland->class ? c->surface.xwayland->class
										  : "broken";
#endif
	return c->surface.xdg->toplevel->app_id ? c->surface.xdg->toplevel->app_id
											: "broken";
}

uint32_t get_client_tag_idx(const Client *c) {
	if (!c || (c->tags & TAG0_MASK))
		return 0;
	return get_tags_first_tag_num(c->tags);
}

int32_t client_get_pid(Client *c) {
	pid_t pid;
#ifdef XWAYLAND
	if (client_is_x11(c))
		return c->surface.xwayland->pid;
#endif
	wl_client_get_credentials(c->surface.xdg->client->client, &pid, NULL, NULL);
	return pid;
}
void client_get_clip(Client *c, struct wlr_box *clip) {
	*clip = (struct wlr_box){
		.x = 0,
		.y = 0,
		.width = c->geom.width - 2 * c->bw,
		.height = c->geom.height - 2 * c->bw,
	};

#ifdef XWAYLAND
	if (client_is_x11(c))
		return;
#endif

	clip->x = c->surface.xdg->geometry.x;
	clip->y = c->surface.xdg->geometry.y;
}

void client_surface_get_source_box(struct wlr_surface *surface,
								   const struct wlr_fbox *surface_box,
								   struct wlr_fbox *source_box) {
	const struct wlr_surface_state *state = &surface->current;
	wlr_surface_get_buffer_source_box(surface, source_box);
	if (wlr_fbox_empty(surface_box) || state->width <= 0 ||
		state->height <= 0) {
		return;
	}

	int buffer_width = state->buffer_width;
	int buffer_height = state->buffer_height;
	wlr_fbox_transform(source_box, source_box, state->transform, buffer_width,
					   buffer_height);
	wlr_output_transform_coords(state->transform, &buffer_width,
								&buffer_height);

	source_box->x += surface_box->x * source_box->width / state->width;
	source_box->y += surface_box->y * source_box->height / state->height;
	source_box->width *= surface_box->width / state->width;
	source_box->height *= surface_box->height / state->height;

	wlr_fbox_transform(source_box, source_box,
					   wlr_output_transform_invert(state->transform),
					   buffer_width, buffer_height);
}

void client_get_geometry(Client *c, struct wlr_box *geom) {
#ifdef XWAYLAND
	if (client_is_x11(c)) {
		/* Converts the X11 geometry back to logical coordinates. */
		struct wlr_box xgeo = {
			.x = c->surface.xwayland->x,
			.y = c->surface.xwayland->y,
			.width = c->surface.xwayland->width,
			.height = c->surface.xwayland->height,
		};
		xwayland_x11_to_logical(&xgeo, c->xwayland_scale);
		*geom = xgeo;
		return;
	}
#endif
	*geom = c->surface.xdg->geometry;
}

Client *client_get_parent(Client *c) {
	Client *p = NULL;
#ifdef XWAYLAND
	if (client_is_x11(c)) {
		if (c->surface.xwayland->parent)
			toplevel_from_wlr_surface(c->surface.xwayland->parent->surface, &p,
									  NULL);
		return p;
	}
#endif
	if (c->surface.xdg->toplevel->parent)
		toplevel_from_wlr_surface(
			c->surface.xdg->toplevel->parent->base->surface, &p, NULL);
	return p;
}

#ifdef XWAYLAND
static bool client_is_transient_descendant(Client *client, Client *ancestor) {
	if (!client || !ancestor || client == ancestor || !client_is_x11(client) ||
		!client_is_x11(ancestor))
		return false;

	if (client->surface.xwayland->parent == ancestor->surface.xwayland)
		return true;

	for (size_t depth = 0; depth < 4; depth++) {
		Client *parent = client_get_parent(client);
		if (!parent || parent == client)
			return false;
		if (parent == ancestor)
			return true;
		client = parent;
	}
	return false;
}
#endif

int32_t client_has_children(Client *c) {
#ifdef XWAYLAND
	if (client_is_x11(c))
		return !wl_list_empty(&c->surface.xwayland->children);
#endif
	/* surface.xdg->link is never empty because it always contains at least the
	 * surface itself. */
	return wl_list_length(&c->surface.xdg->link) > 1;
}

const char *client_get_title(Client *c) {
#ifdef XWAYLAND
	if (client_is_x11(c))
		return c->surface.xwayland->title ? c->surface.xwayland->title
										  : "broken";
#endif
	return c->surface.xdg->toplevel->title ? c->surface.xdg->toplevel->title
										   : "broken";
}
int32_t client_is_float_type(Client *c) {
	struct wlr_xdg_toplevel *toplevel;
	struct wlr_xdg_toplevel_state state;

#ifdef XWAYLAND
	if (client_is_x11(c)) {
		struct wlr_xwayland_surface *surface = c->surface.xwayland;
		xcb_size_hints_t *size_hints = surface->size_hints;

		if (!size_hints)
			return 0;

		if (surface->modal)
			return 1;

		if (wlr_xwayland_surface_has_window_type(
				surface, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG) ||
			wlr_xwayland_surface_has_window_type(
				surface, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH) ||
			wlr_xwayland_surface_has_window_type(
				surface, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLBAR) ||
			wlr_xwayland_surface_has_window_type(
				surface, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_UTILITY)) {
			return 1;
		}

		return size_hints && size_hints->min_width > 0 &&
			   size_hints->min_height > 0 &&
			   (size_hints->max_width == size_hints->min_width ||
				size_hints->max_height == size_hints->min_height);
	}
#endif

	toplevel = c->surface.xdg->toplevel;
	state = toplevel->current;
	return toplevel->parent || (state.min_width != 0 && state.min_height != 0 &&
								(state.min_width == state.max_width ||
								 state.min_height == state.max_height));
}
int32_t client_is_rendered_on_mon(Client *c, Monitor *m) {
	/* This is needed for when you don't want to check formal assignment,
	 * but rather actual displaying of the pixels.
	 * Usually VISIBLEON suffices and is also faster. */
	struct wlr_surface_output *s;
	int32_t unused_lx, unused_ly;
	if (!wlr_scene_node_coords(&c->scene->node, &unused_lx, &unused_ly))
		return 0;
	wl_list_for_each(s, &client_surface(c)->current_outputs,
					 link) if (s->output == m->wlr_output) return 1;
	return 0;
}

int32_t client_is_unmanaged(Client *c) {
#ifdef XWAYLAND
	if (client_is_x11(c))
		return c->surface.xwayland->override_redirect;
#endif
	return 0;
}
void client_notify_enter(struct wlr_surface *s, struct wlr_keyboard *kb) {
	if (!kb) {
		mango_seat_keyboard_notify_enter(server.seat, s, NULL, 0, NULL);
		return;
	}

	size_t num_keys = 0;
	uint32_t keys[WLR_KEYBOARD_KEYS_CAP];
	/* Skip keys consumed by keybindings; they were never sent to clients. */
	for (size_t i = 0; i < kb->num_keycodes && num_keys < WLR_KEYBOARD_KEYS_CAP;
		 i++) {
		if (!keyboard_is_bound_key(kb->keycodes[i] + 8))
			keys[num_keys++] = kb->keycodes[i];
	}
	mango_seat_keyboard_notify_enter(server.seat, s, keys, num_keys,
									 &kb->modifiers);
}

void client_send_close(Client *c) {
	if (!c)
		return;
#ifdef XWAYLAND
	if (client_is_x11(c)) {
		if (c->surface.xwayland)
			wlr_xwayland_surface_close(c->surface.xwayland);
		return;
	}
#endif
	if (c->surface.xdg && c->surface.xdg->toplevel)
		wlr_xdg_toplevel_send_close(c->surface.xdg->toplevel);
}
void client_set_border_color(Client *c, const float color[4]) {
	wlr_scene_rect_set_color(c->border, color);
}

void client_set_state_colors(Client *c, const float border_color[4],
							 const float dim_color[4]) {
	client_set_border_color(c, border_color);

	if (c->dim_node) {
		mango_dim_node_set_color(c->dim_node, dim_color);
	}
}

static void client_notify_fullscreen(Client *c, int32_t fullscreen) {
#ifdef XWAYLAND
	if (client_is_x11(c)) {
		wlr_xwayland_surface_set_fullscreen(c->surface.xwayland, fullscreen);
		return;
	}
#endif
	if (c->surface.xdg->toplevel->scheduled.fullscreen == (bool)fullscreen)
		return;

	wlr_xdg_toplevel_set_fullscreen(c->surface.xdg->toplevel, fullscreen);
}

void client_set_scale(struct wlr_surface *s, float scale) {
	wlr_fractional_scale_v1_notify_scale(s, scale);
	wlr_surface_set_preferred_buffer_scale(s, (int32_t)ceilf(scale));
}

/*
 * Clips the XWayland root surface via source_box.
 *
 * The X11 buffer is physical (apps render 1:1) while clip is mango logical
 * visibility. wlr_scene_subsurface_tree_set_clip would treat clip as surface
 * logical coordinates (XWayland state width/height is actually physical) and
 * scale up the content. Instead clip xwl_root_buffer directly with source_box +
 * dest_size: source_box uses physical coordinates (logical clip *
 * xwayland_scale) to sample 1:1, dest_size uses logical coordinates so display
 * stays logically scaled, and the buffer node is moved to the clip origin so
 * visible content stays at its on-screen position when the window overflows to
 * the left instead of spilling off-screen.
 *
 * A whole visible window uses xwayland_device_source_box instead, so the
 * sampled size matches the device-pixel box wlroots draws and a fractional
 * scale cannot stretch the buffer by one pixel.
 */
#ifdef XWAYLAND
/*
 * Device-pixel size wlroots draws a logical box into: wlr_scene rounds both
 * edges of the box separately (scale_box), so with fractional scaling the drawn
 * size is not round(size * scale) but depends on where the box sits on the
 * output.
 */
static int32_t xwayland_device_length(int32_t length, int32_t offset,
									  float scale) {
	return (int32_t)roundf((float)(offset + length) * scale) -
		   (int32_t)roundf((float)offset * scale);
}

/*
 * Source box (buffer pixels) that maps 1:1 onto the device-pixel box wlroots
 * draws for the logical box at (dest_x, dest_y) sized dest_w x dest_h; (win_x,
 * win_y) is the buffer's own logical origin.
 *
 * Sampling round(size * scale) pixels into a per-edge rounded device box
 * stretches the buffer by one pixel and blurs text at fractional scales. Using
 * the scene's own rounding keeps X11 content pixel-exact; the source box may
 * then overhang the buffer by that pixel, which samples the edge pixel again
 * instead of interpolating it.
 */
static void xwayland_device_source_box(Client *c, int32_t win_x, int32_t win_y,
									   int32_t dest_x, int32_t dest_y,
									   int32_t dest_w, int32_t dest_h,
									   struct wlr_fbox *src) {
	float scale = c->xwayland_scale > 0.f ? c->xwayland_scale : 1.f;
	int32_t mon_x = c->mon ? c->mon->m.x : 0;
	int32_t mon_y = c->mon ? c->mon->m.y : 0;

	src->x = (float)((int32_t)roundf((float)(dest_x - mon_x) * scale) -
					 (int32_t)roundf((float)(win_x - mon_x) * scale));
	src->y = (float)((int32_t)roundf((float)(dest_y - mon_y) * scale) -
					 (int32_t)roundf((float)(win_y - mon_y) * scale));
	src->width = (float)xwayland_device_length(dest_w, dest_x - mon_x, scale);
	src->height = (float)xwayland_device_length(dest_h, dest_y - mon_y, scale);
}
#endif

void client_update_xwayland_clip(Client *c, struct wlr_box *clip) {
#ifdef XWAYLAND
	if (!c->xwl_root_buffer || !c->xwl_root_buffer->buffer)
		return;
	struct wlr_buffer *buf = c->xwl_root_buffer->buffer;
	float scale = c->xwayland_scale > 0.f ? c->xwayland_scale : 1.f;

	/* Records the clip state so it can be restored after a surface commit. */
	c->xwl_clip = *clip;
	c->xwl_clip_active = true;

	if (clip->width <= 0 || clip->height <= 0)
		return;

	/* Buffer origin (client area) and its logical size. */
	int32_t win_x = c->geom.x + (int32_t)c->bw;
	int32_t win_y = c->geom.y + (int32_t)c->bw;
	int32_t inner_w = c->geom.width - 2 * (int32_t)c->bw;
	int32_t inner_h = c->geom.height - 2 * (int32_t)c->bw;
	int32_t current_w = c->animation.current.width - 2 * (int32_t)c->bw;
	int32_t current_h = c->animation.current.height - 2 * (int32_t)c->bw;

	/*
	 * Whole window visible: sample it exactly as the scene draws it, so a
	 * fractional scale cannot stretch the buffer by one pixel. When the scene
	 * draws the window one pixel wider or taller than the buffer, nearest
	 * filtering repeats a pixel instead of interpolating it (sampling outside
	 * the buffer is not allowed). A buffer that did not keep up with the window
	 * (mid-resize) is scaled instead.
	 */
	struct wlr_fbox src;
	bool nearest = false;
	bool device_aligned = clip->x == 0 && clip->y == 0 &&
						  clip->width == inner_w && clip->height == inner_h;
	if (device_aligned) {
		struct wlr_fbox dev;
		xwayland_device_source_box(c, win_x, win_y, win_x, win_y, inner_w,
								   inner_h, &dev);
		/*
		 * Cropping to the drawn box is 1:1 whatever the buffer size is, so a
		 * bigger buffer is always cropped (it may hold a stale or hint-clamped
		 * size). Only a smaller buffer needs nearest filtering to repeat a
		 * pixel, and only for rounding; a stale small buffer is scaled instead.
		 */
		bool overhang =
			dev.width > (float)buf->width || dev.height > (float)buf->height;
		if (dev.width <= 0.f || dev.height <= 0.f ||
			(overhang && (dev.width - (float)buf->width > 2.f ||
						  dev.height - (float)buf->height > 2.f))) {
			device_aligned = false;
		} else {
			nearest = overhang;
			src = (struct wlr_fbox){
				.x = dev.x,
				.y = dev.y,
				.width = MANGO_MIN(dev.width, (float)buf->width - dev.x),
				.height = MANGO_MIN(dev.height, (float)buf->height - dev.y),
			};
		}
	}

	if (!device_aligned) {
		src = (struct wlr_fbox){
			.x = (float)clip->x * scale,
			.y = (float)clip->y * scale,
			.width = (float)clip->width * scale,
			.height = (float)clip->height * scale,
		};
		if (client_animation_needs_scale(c) && current_w > 0 && current_h > 0) {
			src = (struct wlr_fbox){
				.x = (double)clip->x * buf->width / current_w,
				.y = (double)clip->y * buf->height / current_h,
				.width = (double)clip->width * buf->width / current_w,
				.height = (double)clip->height * buf->height / current_h,
			};
		}
		/* Clamps to the physical buffer bounds to prevent out-of-range
		 * sampling. */
		if (src.x < 0.f)
			src.x = 0.f;
		if (src.y < 0.f)
			src.y = 0.f;
		if (src.x + src.width > buf->width)
			src.width = buf->width - src.x;
		if (src.y + src.height > buf->height)
			src.height = buf->height - src.y;
		/*
		 * When the clip origin is beyond the buffer, src.width/height can
		 * become negative; guard against invalid source boxes so
		 * wlr_scene_buffer does not misbehave.
		 */
		if (src.width < 0.f)
			src.width = 0.f;
		if (src.height < 0.f)
			src.height = 0.f;
	}

	wlr_scene_buffer_set_source_box(c->xwl_root_buffer, &src);
	wlr_scene_buffer_set_filter_mode(c->xwl_root_buffer,
									 nearest ? WLR_SCALE_FILTER_NEAREST
											 : WLR_SCALE_FILTER_BILINEAR);
	wlr_scene_buffer_set_dest_size(c->xwl_root_buffer, clip->width,
								   clip->height);
	/* Moves the buffer node to the clip origin so visible content stays at its
	 * original on-screen position. */
	wlr_scene_node_set_position(&c->xwl_root_buffer->node, clip->x, clip->y);
#endif
}
/* Syncs the dest_size (logical size) of the XWayland root surface. */
void client_update_xwayland_dest_size(Client *c) {
#ifdef XWAYLAND
	if (!c->xwl_root_buffer || !c->xwl_root_buffer->buffer)
		return;
	/*
	 * While source_box clipping is active, restore the clip after surface
	 * commit so a still window is not forced back to full size once the
	 * animation ends.
	 */
	if (c->xwl_clip_active) {
		client_update_xwayland_clip(c, &c->xwl_clip);
		return;
	}
	struct wlr_buffer *buf = c->xwl_root_buffer->buffer;
	float scale = c->xwayland_scale > 0.f ? c->xwayland_scale : 1.f;
	int32_t w, h;
	if (client_is_unmanaged(c)) {
		w = (int32_t)roundf(buf->width / scale);
		h = (int32_t)roundf(buf->height / scale);
	} else {
		struct wlr_box cur = c->animation.current;
		w = cur.width - 2 * (int32_t)c->bw;
		h = cur.height - 2 * (int32_t)c->bw;
	}
	if (w > 0 && h > 0) {
		wlr_scene_buffer_set_dest_size(c->xwl_root_buffer, w, h);
		/* Restores full-buffer sampling and the origin; clears leftover clip
		 * state. */
		struct wlr_fbox full = {
			.x = 0,
			.y = 0,
			.width = buf->width,
			.height = buf->height,
		};
		wlr_scene_buffer_set_source_box(c->xwl_root_buffer, &full);
		wlr_scene_node_set_position(&c->xwl_root_buffer->node, 0, 0);
	}
#endif
}
uint32_t client_set_size(Client *c, uint32_t width, uint32_t height,
						 bool force_configure) {
#ifdef XWAYLAND
	if (client_is_x11(c)) {
		struct wlr_xwayland_surface *surface = c->surface.xwayland;

		/* Configure uses physical sizes (see client_get_x11_geometry). */
		struct wlr_box xgeo;
		client_get_x11_geometry(c, &xgeo);
		int32_t xw = xgeo.width;
		int32_t xh = xgeo.height;
		int32_t xx = xgeo.x;
		int32_t xy = xgeo.y;

		xcb_size_hints_t *size_hints = surface->size_hints;
		int32_t width = xw;
		int32_t height = xh;

		if (size_hints && xw < (int32_t)size_hints->min_width)
			width = size_hints->min_width;
		if (size_hints && xh < (int32_t)size_hints->min_height)
			height = size_hints->min_height;

		/*
		 * Skip an identical repeat: arrange reflows the same box many times
		 * while a window is opening. A client ConfigureRequest bypasses this,
		 * it must be answered even when the box is unchanged.
		 */
		if (!force_configure && c->xwl_req_valid && c->xwl_req_x == xx &&
			c->xwl_req_y == xy && c->xwl_req_w == width &&
			c->xwl_req_h == height) {
			return 0;
		}

		c->xwl_req_valid = true;
		c->xwl_req_x = xx;
		c->xwl_req_y = xy;
		c->xwl_req_w = width;
		c->xwl_req_h = height;
		wlr_xwayland_surface_configure(c->surface.xwayland, xx, xy, width,
									   height);
		return 1;
	}
#endif
	if ((int32_t)width == c->surface.xdg->toplevel->current.width &&
		(int32_t)height == c->surface.xdg->toplevel->current.height)
		return 0;

	return wlr_xdg_toplevel_set_size(c->surface.xdg->toplevel, (int32_t)width,
									 (int32_t)height);
}

void client_set_minimized(Client *c, bool minimize_window) {
#ifdef XWAYLAND
	if (client_is_x11(c)) {
		wlr_xwayland_surface_set_minimized(c->surface.xwayland,
										   minimize_window);
		return;
	}
#endif

	return;
}

void client_set_maximized(Client *c, bool maximized) {
	struct wlr_xdg_toplevel *toplevel;

#ifdef XWAYLAND
	if (client_is_x11(c)) {
		wlr_xwayland_surface_set_maximized(c->surface.xwayland, maximized,
										   maximized);
		return;
	}
#endif
	toplevel = c->surface.xdg->toplevel;
	wlr_xdg_toplevel_set_maximized(toplevel, maximized);
	return;
}

void client_set_tiled(Client *c, uint32_t edges) {
	struct wlr_xdg_toplevel *toplevel;
#ifdef XWAYLAND
	if (client_is_x11(c) && c->force_fakemaximize) {
		wlr_xwayland_surface_set_maximized(c->surface.xwayland,
										   edges != WLR_EDGE_NONE,
										   edges != WLR_EDGE_NONE);
		return;
	}
#endif

	toplevel = c->surface.xdg->toplevel;

	if (wl_resource_get_version(c->surface.xdg->toplevel->resource) >=
		XDG_TOPLEVEL_STATE_TILED_RIGHT_SINCE_VERSION) {
		wlr_xdg_toplevel_set_tiled(c->surface.xdg->toplevel, edges);
	}

	if (c->force_fakemaximize) {
		wlr_xdg_toplevel_set_maximized(toplevel, edges != WLR_EDGE_NONE);
	}
}

void client_sync_tiled_hint(Client *c) {
	if (!c)
		return;

	if (!c->isfloating || c->force_tiled_state) {
		client_set_tiled(c, WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT |
								WLR_EDGE_RIGHT);
	} else {
		client_set_tiled(c, WLR_EDGE_NONE);
	}
}

int32_t client_should_ignore_focus(Client *c) {
#ifdef XWAYLAND
	if (client_is_x11(c)) {
		struct wlr_xwayland_surface *surface = c->surface.xwayland;
		if (!surface->hints)
			return 0;
		return !surface->hints->input;
	}
#endif
	return 0;
}

enum client_focus_mode {
	CLIENT_FOCUS_NEVER,
	CLIENT_FOCUS_ALWAYS,
};

static enum client_focus_mode client_get_focus_mode(Client *c) {
#ifdef XWAYLAND
	if (c && client_is_x11(c) && !client_is_unmanaged(c)) {
		struct wlr_xwayland_surface *surface = c->surface.xwayland;
		switch (wlr_xwayland_surface_icccm_input_model(surface)) {
		case WLR_ICCCM_INPUT_MODEL_PASSIVE:
		case WLR_ICCCM_INPUT_MODEL_LOCAL:
			return CLIENT_FOCUS_ALWAYS;
		case WLR_ICCCM_INPUT_MODEL_GLOBAL:
			if (!wlr_xwayland_surface_has_window_type(
					surface, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NORMAL) &&
				!wlr_xwayland_surface_has_window_type(
					surface, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG))
				return CLIENT_FOCUS_NEVER;
			if (!client_is_float_type(c))
				return CLIENT_FOCUS_ALWAYS;
			return client_should_ignore_focus(c) ? CLIENT_FOCUS_NEVER
												 : CLIENT_FOCUS_ALWAYS;
		case WLR_ICCCM_INPUT_MODEL_NONE:
			return CLIENT_FOCUS_NEVER;
		}
	}
#endif
	return CLIENT_FOCUS_ALWAYS;
}

int32_t client_is_x11_popup(Client *c) {

#ifdef XWAYLAND
	if (client_is_x11(c)) {
		struct wlr_xwayland_surface *surface = c->surface.xwayland;
		// Handles window types that do not need focus.
		const uint32_t no_focus_types[] = {
			WLR_XWAYLAND_NET_WM_WINDOW_TYPE_COMBO,
			WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DND,
			WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
			WLR_XWAYLAND_NET_WM_WINDOW_TYPE_MENU,
			WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NOTIFICATION,
			WLR_XWAYLAND_NET_WM_WINDOW_TYPE_POPUP_MENU,
			WLR_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH,
			WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLTIP,
			WLR_XWAYLAND_NET_WM_WINDOW_TYPE_UTILITY};
		// Checks whether the window type must block focus.
		for (size_t i = 0;
			 i < sizeof(no_focus_types) / sizeof(no_focus_types[0]); ++i) {
			if (wlr_xwayland_surface_has_window_type(surface,
													 no_focus_types[i])) {
				return 1;
			}
		}
	}
#endif
	return 0;
}

int32_t client_should_global(Client *c) {

#ifdef XWAYLAND
	if (client_is_x11(c)) {
		struct wlr_xwayland_surface *surface = c->surface.xwayland;

		if (surface->sticky)
			return 1;
	}
#endif
	return 0;
}

int32_t client_should_overtop(Client *c) {

#ifdef XWAYLAND
	if (client_is_x11(c)) {
		struct wlr_xwayland_surface *surface = c->surface.xwayland;
		if (surface->above)
			return 1;
	}
#endif
	return 0;
}

int32_t client_wants_focus(Client *c) {
#ifdef XWAYLAND
	return client_is_unmanaged(c) &&
		   wlr_xwayland_surface_override_redirect_wants_focus(
			   c->surface.xwayland) &&
		   wlr_xwayland_surface_icccm_input_model(c->surface.xwayland) !=
			   WLR_ICCCM_INPUT_MODEL_NONE;
#endif
	return 0;
}

int32_t client_wants_fullscreen(Client *c) {
#ifdef XWAYLAND
	if (client_is_x11(c))
		return c->surface.xwayland->fullscreen;
#endif
	return c->surface.xdg->toplevel->requested.fullscreen;
}

static void client_move_to_requested_fullscreen_output(Client *c) {
	if (!c || client_is_x11(c) || !c->surface.xdg ||
		!c->surface.xdg->toplevel || !client_surface(c)->mapped || !c->mon)
		return;

	if (!client_wants_fullscreen(c))
		return;

	if (c->isfullscreen)
		return;

	struct wlr_output *output =
		c->surface.xdg->toplevel->requested.fullscreen_output;
	if (!output || output == c->mon->wlr_output)
		return;

	Monitor *m = output->data;
	if (!m)
		return;

	client_set_monitor(c, m, c->tags, false);
}

bool client_request_minimize(Client *c, void *data) {

#ifdef XWAYLAND
	if (client_is_x11(c)) {
		struct wlr_xwayland_minimize_event *event = data;
		return event->minimize;
	}
#endif

	return c->surface.xdg->toplevel->requested.minimized;
}

bool client_request_maximize(Client *c, void *data) {
#ifdef XWAYLAND
	if (client_is_x11(c)) {
		struct wlr_xwayland_surface *surface = c->surface.xwayland;
		return surface->maximized_vert || surface->maximized_horz;
	}
#endif

	return c->surface.xdg->toplevel->requested.maximized;
}

void client_set_size_bound(Client *c) {
	struct wlr_xdg_toplevel *toplevel;
	struct wlr_xdg_toplevel_state state;

#ifdef XWAYLAND
	if (client_is_x11(c)) {
		struct wlr_xwayland_surface *surface = c->surface.xwayland;
		xcb_size_hints_t *size_hints = surface->size_hints;

		if (!size_hints)
			return;

		/* size_hints are X11 physical sizes; convert back to logical before
		 * comparing. */
		float scale = c->xwayland_scale > 0.f ? c->xwayland_scale : 1.f;
		int32_t min_w = (int32_t)roundf(size_hints->min_width / scale);
		int32_t min_h = (int32_t)roundf(size_hints->min_height / scale);
		int32_t max_w = (int32_t)roundf(size_hints->max_width / scale);
		int32_t max_h = (int32_t)roundf(size_hints->max_height / scale);

		if ((uint32_t)c->geom.width - 2 * c->bw < (uint32_t)min_w && min_w > 0)
			c->geom.width = min_w + 2 * c->bw;
		if ((uint32_t)c->geom.height - 2 * c->bw < (uint32_t)min_h && min_h > 0)
			c->geom.height = min_h + 2 * c->bw;
		if ((uint32_t)c->geom.width - 2 * c->bw > (uint32_t)max_w && max_w > 0)
			c->geom.width = max_w + 2 * c->bw;
		if ((uint32_t)c->geom.height - 2 * c->bw > (uint32_t)max_h && max_h > 0)
			c->geom.height = max_h + 2 * c->bw;
		return;
	}
#endif

	toplevel = c->surface.xdg->toplevel;
	state = toplevel->current;
	if ((uint32_t)c->geom.width - 2 * c->bw < state.min_width &&
		state.min_width > 0) {
		c->geom.width = state.min_width + 2 * c->bw;
	}
	if ((uint32_t)c->geom.height - 2 * c->bw < state.min_height &&
		state.min_height > 0) {
		c->geom.height = state.min_height + 2 * c->bw;
	}
	if ((uint32_t)c->geom.width - 2 * c->bw > state.max_width &&
		state.max_width > 0) {
		c->geom.width = state.max_width + 2 * c->bw;
	}
	if ((uint32_t)c->geom.height - 2 * c->bw > state.max_height &&
		state.max_height > 0) {
		c->geom.height = state.max_height + 2 * c->bw;
	}
}

bool check_hit_no_border(Client *c) {
	bool hit_no_border = false;

	if (!c->mon)
		return false;

	if (c->tags <= 0)
		return false;

	if (!server.render_border) {
		hit_no_border = true;
	}

	if (c->mon && !c->mon->isoverview &&
		c->mon->pertag->no_render_border[get_client_tag_idx(c)]) {
		hit_no_border = true;
	}

	if (config.no_border_when_single && c && c->mon &&
		((ISSCROLLTILED(c) && c->mon->visible_fake_tiling_clients == 1) ||
		 c->mon->visible_clients == 1)) {
		hit_no_border = true;
	}

	if (config.monocle_no_border && ISFAKETILED(c) && !c->mon->isoverview &&
		is_monocle_layout(c->mon)) {
		hit_no_border = true;
	}
	return hit_no_border;
}

Client *client_find_terminal(Client *w) {
	Client *c = NULL;

	if (!w->pid || w->isterm || w->no_swallow)
		return NULL;

	wl_list_for_each(c, &server.focus_stack, flink) {
		if (c->isterm && !c->swallowdby && c->pid &&
			is_descendant_process(c->pid, w->pid)) {
			return c;
		}
	}

	return NULL;
}

Client *get_client_by_id_or_title(const char *arg_id, const char *arg_title) {
	Client *target_client = NULL;
	const char *appid, *title;
	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {
		if (!config.scratchpad_cross_monitor &&
			c->mon != server.selected_monitor) {
			continue;
		}

		if (c->swallowing) {
			appid = client_get_appid(c->swallowing);
			title = client_get_title(c->swallowing);
		} else {
			appid = client_get_appid(c);
			title = client_get_title(c);
		}

		if (!appid) {
			appid = broken;
		}

		if (!title) {
			title = broken;
		}

		if (arg_id && strncmp(arg_id, "none", 4) == 0)
			arg_id = NULL;

		if (arg_title && strncmp(arg_title, "none", 4) == 0)
			arg_title = NULL;

		if ((arg_title && regex_match(arg_title, title) && !arg_id) ||
			(arg_id && regex_match(arg_id, appid) && !arg_title) ||
			(arg_id && regex_match(arg_id, appid) && arg_title &&
			 regex_match(arg_title, title))) {
			target_client = c;
			break;
		}
	}
	return target_client;
}

struct wlr_box // Computes the centered coordinates of the client.
client_center_geometry(Client *c, Monitor *tm, struct wlr_box geom,
					   int32_t offsetx, int32_t offsety) {
	struct wlr_box tempbox;
	int32_t offset = 0;
	int32_t len = 0;
	Monitor *m = tm ? tm : server.selected_monitor;

	if (!m)
		return geom;

	uint32_t cbw = c && check_hit_no_border(c) ? c->bw : 0;

	if ((!c || !c->no_force_center) && m) {
		tempbox.x = m->w.x + (m->w.width - geom.width) / 2;
		tempbox.y = m->w.y + (m->w.height - geom.height) / 2;
	} else {
		tempbox.x = geom.x;
		tempbox.y = geom.y;
	}

	tempbox.width = geom.width;
	tempbox.height = geom.height;

	if (offsetx != 0) {
		len = (m->w.width - tempbox.width - 2 * m->gappoh) / 2;
		offset = len * (offsetx / 100.0);
		tempbox.x += offset;

		// Keeps the window inside the screen.
		if (tempbox.x < m->m.x) {
			tempbox.x = m->m.x - cbw;
		}
		if (tempbox.x + tempbox.width > m->m.x + m->m.width) {
			tempbox.x = m->m.x + m->m.width - tempbox.width + cbw;
		}
	}
	if (offsety != 0) {
		len = (m->w.height - tempbox.height - 2 * m->gappov) / 2;
		offset = len * (offsety / 100.0);
		tempbox.y += offset;

		// Keeps the window inside the screen.
		if (tempbox.y < m->m.y) {
			tempbox.y = m->m.y - cbw;
		}
		if (tempbox.y + tempbox.height > m->m.y + m->m.height) {
			tempbox.y = m->m.y + m->m.height - tempbox.height + cbw;
		}
	}

	return tempbox;
}

/* Helper: Check if rule matches client */
bool is_window_rule_matches(const ConfigWinRule *r, const char *appid,
							const char *title) {
	return (r->title && regex_match(r->title, title) && !r->id) ||
		   (r->id && regex_match(r->id, appid) && !r->title) ||
		   (r->id && regex_match(r->id, appid) && r->title &&
			regex_match(r->title, title));
}

Client *center_tiled_select(Monitor *m) {
	Client *c = NULL;
	Client *target_c = NULL;
	int64_t mini_distance = -1;
	int32_t dirx, diry;
	int64_t distance;
	wl_list_for_each(c, &server.clients, link) {
		if (c && VISIBLEON(c, m) && ISSCROLLTILED(c) &&
			client_surface(c)->mapped && !c->isfloating &&
			!client_is_unmanaged(c)) {
			dirx = c->geom.x + c->geom.width / 2 - (m->w.x + m->w.width / 2);
			diry = c->geom.y + c->geom.height / 2 - (m->w.y + m->w.height / 2);
			distance = dirx * dirx + diry * diry;
			if (distance < mini_distance || mini_distance == -1) {
				mini_distance = distance;
				target_c = c;
			}
		}
	}
	return target_c;
}

Client *find_client_by_direction(Client *tc, const Arg *arg,
								 bool findfloating) {
	Client *c = NULL;
	Client *tempFocusClients = NULL;
	Client *tempSameMonitorFocusClients = NULL;
	int64_t distance = LLONG_MAX;
	int64_t same_monitor_distance = LLONG_MAX;
	int64_t best_center_dist = LLONG_MAX;
	int64_t best_same_monitor_center_dist = LLONG_MAX;

	int32_t tc_l = tc->geom.x;
	int32_t tc_r = tc->geom.x + tc->geom.width;
	int32_t tc_t = tc->geom.y;
	int32_t tc_b = tc->geom.y + tc->geom.height;
	int32_t tc_cx = tc_l + tc->geom.width / 2;
	int32_t tc_cy = tc_t + tc->geom.height / 2;

	for (int32_t step = 0; step < 2; step++) {
		if (step == 1 && tempFocusClients)
			break;

		wl_list_for_each(c, &server.clients, link) {
			if (!c || !c->mon || c == tc)
				continue;
			if (!findfloating && c->isfloating)
				continue;
			if (!VISIBLEON(c, c->mon))
				continue;
			if (c->isunglobal)
				continue;
			if (!config.focus_cross_monitor && c->mon != tc->mon)
				continue;
			if (!(c->tags & c->mon->tagset[c->mon->seltags]) && !c->isglobal)
				continue;

			int32_t c_l = c->geom.x;
			int32_t c_r = c->geom.x + c->geom.width;
			int32_t c_t = c->geom.y;
			int32_t c_b = c->geom.y + c->geom.height;
			int32_t c_cx = c_l + c->geom.width / 2;
			int32_t c_cy = c_t + c->geom.height / 2;

			int64_t main_dist = 0;
			int64_t orth_dist = 0;
			bool match_dir = false;

			switch (arg->i) {
			case LEFT:
				if (c_cx < tc_cx || (c_cx == tc_cx && c_l < tc_l)) {
					match_dir = true;
					main_dist = tc_l - c_r;
					orth_dist = (c_b < tc_t)
									? (tc_t - c_b)
									: ((c_t > tc_b) ? (c_t - tc_b) : 0);
				}
				break;
			case RIGHT:
				if (c_cx > tc_cx || (c_cx == tc_cx && c_l > tc_l)) {
					match_dir = true;
					main_dist = c_l - tc_r;
					orth_dist = (c_b < tc_t)
									? (tc_t - c_b)
									: ((c_t > tc_b) ? (c_t - tc_b) : 0);
				}
				break;
			case UP:
				if (c_cy < tc_cy || (c_cy == tc_cy && c_t < tc_t)) {
					match_dir = true;
					main_dist = tc_t - c_b;
					orth_dist = (c_r < tc_l)
									? (tc_l - c_r)
									: ((c_l > tc_r) ? (c_l - tc_r) : 0);
				}
				break;
			case DOWN:
				if (c_cy > tc_cy || (c_cy == tc_cy && c_t > tc_t)) {
					match_dir = true;
					main_dist = c_t - tc_b;
					orth_dist = (c_r < tc_l)
									? (tc_l - c_r)
									: ((c_l > tc_r) ? (c_l - tc_r) : 0);
				}
				break;
			default:
				continue;
			}

			if (!match_dir)
				continue;

			bool orth_overlap;
			if (arg->i == LEFT || arg->i == RIGHT)
				orth_overlap = (c_b >= tc_t && c_t <= tc_b);
			else
				orth_overlap = (c_r >= tc_l && c_l <= tc_r);

			if (config.focusdir_only_zone_overlap && !orth_overlap)
				continue;

			if (step == 0) {
				if (!tc->mon || c->mon != tc->mon)
					continue;
				if (!tc->mon->isoverview &&
					!client_is_in_same_stack(tc, c, NULL))
					continue;
			}

			int64_t penalty = 0;
			if (main_dist < 0) {
				penalty = 10000000000LL;
				main_dist = -main_dist;
			}

			int64_t tmp_distance =
				penalty + (main_dist * main_dist) + (orth_dist * orth_dist);

			// compute the center distance in the orthogonal direction
			// for LEFT/RIGHT, it's the vertical distance; for UP/DOWN, it's the
			// horizontal distance
			int64_t center_dist = (arg->i == UP || arg->i == DOWN)
									  ? (int64_t)c_cx - tc_cx
									  : (int64_t)c_cy - tc_cy;
			if (center_dist < 0)
				center_dist = -center_dist;

			if (tmp_distance < distance ||
				(tmp_distance == distance && center_dist < best_center_dist)) {
				distance = tmp_distance;
				best_center_dist = center_dist;
				tempFocusClients = c;
			}

			if (c->mon == tc->mon &&
				(tmp_distance < same_monitor_distance ||
				 (tmp_distance == same_monitor_distance &&
				  center_dist < best_same_monitor_center_dist))) {
				same_monitor_distance = tmp_distance;
				best_same_monitor_center_dist = center_dist;
				tempSameMonitorFocusClients = c;
			}
		}
	}

	if (tempSameMonitorFocusClients)
		return tempSameMonitorFocusClients;
	return tempFocusClients;
}

Client *direction_select(const Arg *arg) {

	Client *tc = arg->tc ? arg->tc : server.selected_monitor->sel;

	if (!tc)
		return NULL;

	if (tc && (tc->isfullscreen || tc->ismaximizescreen) &&
		(!is_scroller_layout(server.selected_monitor) || tc->isfloating)) {
		return NULL;
	}

	return find_client_by_direction(tc, arg, true);
}

/* We probably should change the name of this, it sounds like
 * will focus the topmost client of this mon, when actually will
 * only return that client */
Client *client_focus_top(Monitor *m) {
	Client *c = NULL;

	if (!m) {
		return NULL;
	}

	wl_list_for_each(c, &server.focus_stack, flink) {
		if (c->iskilling || c->isunglobal)
			continue;
		if (client_get_focus_mode(c) == CLIENT_FOCUS_NEVER)
			continue;
		if (VISIBLEON(c, m) && client_surface(c)->mapped)
			return c;
	}
	return NULL;
}

Client *get_next_stack_client(Client *c, bool reverse, bool skip_master) {
	if (!c || !c->mon)
		return NULL;

	Client *next = NULL;
	if (reverse) {
		wl_list_for_each_reverse(next, &c->link, link) {
			if (&next->link == &server.clients)
				continue; /* wrap past the sentinel node */

			if (next->isunglobal)
				continue;

			if (next != c && next->mon && VISIBLEON(next, c->mon) &&
				(!skip_master || !next->ismaster))
				return next;
		}
	} else {
		wl_list_for_each(next, &c->link, link) {
			if (&next->link == &server.clients)
				continue; /* wrap past the sentinel node */

			if (next->isunglobal)
				continue;

			if (next != c && next->mon && VISIBLEON(next, c->mon) &&
				(!skip_master || !next->ismaster))
				return next;
		}
	}
	return NULL;
}

static bool tree_cycle_eligible(Client *c, Monitor *m, bool tiled_only) {
	return VISIBLEON(c, m) && !c->iskilling && !c->isunglobal &&
		   client_surface(c)->mapped &&
		   client_get_focus_mode(c) != CLIENT_FOCUS_NEVER &&
		   (!tiled_only || ISTILED(c));
}

static bool client_in_array(Client *c, Client **arr, int32_t n) {
	for (int32_t i = 0; i < n; i++)
		if (arr[i] == c)
			return true;
	return false;
}

Client *get_next_tree_client(Client *sel, bool reverse, bool tiled_only) {
	Monitor *m = sel ? sel->mon : server.selected_monitor;
	if (!m)
		return NULL;

	uint32_t tag = get_mon_curtag(m);
	if (m->pertag->ltidxs[tag]->id != DWINDLE)
		return get_next_stack_client(sel, reverse, false);

	int32_t total_clients = 0;
	Client *c;
	wl_list_for_each(c, &server.clients, link) total_clients++;
	if (total_clients == 0)
		return NULL;

	Client **ring = calloc(total_clients, sizeof(*ring));
	DwindleNode **leaves = calloc(total_clients, sizeof(*leaves));
	Client *result = NULL;
	if (!ring || !leaves)
		goto out;

	/* Tiled windows first, in split tree order. */
	int32_t n = 0;
	int32_t leaf_count = dwindle_collect_leaves(m->pertag->dwindle_root[tag],
												leaves, 0, total_clients);
	for (int32_t i = 0; i < leaf_count; i++) {
		c = leaves[i]->client;
		if (tree_cycle_eligible(c, m, tiled_only) &&
			!client_in_array(c, ring, n))
			ring[n++] = c;
	}

	/* Then everything outside the tree: floating or not yet inserted. */
	wl_list_for_each(c, &server.clients, link) {
		if (tree_cycle_eligible(c, m, tiled_only) &&
			!client_in_array(c, ring, n))
			ring[n++] = c;
	}

	if (n == 0)
		goto out;

	int32_t idx = 0;
	while (idx < n && ring[idx] != sel)
		idx++;

	if (idx == n)
		result = reverse ? ring[n - 1] : ring[0];
	else if (n > 1)
		result = ring[(idx + (reverse ? n - 1 : 1)) % n];

out:
	free(ring);
	free(leaves);
	return result;
}

float *get_border_color(Client *c) {

	if (c->mon != server.selected_monitor) {
		return config.bordercolor;
	} else if (c->isurgent) {
		return config.urgentcolor;
	} else if (c->is_in_scratchpad && server.selected_monitor &&
			   c == server.selected_monitor->sel) {
		return config.scratchpadcolor;
	} else if (c->isglobal && server.selected_monitor &&
			   c == server.selected_monitor->sel) {
		return config.globalcolor;
	} else if (c->isoverlay && server.selected_monitor &&
			   c == server.selected_monitor->sel) {
		return config.overlaycolor;
	} else if (c->ismaximizescreen && server.selected_monitor &&
			   c == server.selected_monitor->sel) {
		return config.maximizescreencolor;
	} else if (server.selected_monitor && c == server.selected_monitor->sel) {
		return config.focuscolor;
	} else {
		return config.bordercolor;
	}
}

float *get_dim_color(Client *c) {

	if (server.selected_monitor && server.selected_monitor->sel == c) {
		return config.dim_focused_color;
	} else {
		return config.dim_unfocused_color;
	}
}

int32_t is_single_bit_set(uint32_t x) { return x && !(x & (x - 1)); }

bool client_only_in_one_tag(Client *c) {
	if (c && (c->tags & TAG0_MASK))
		return true;
	uint32_t masked = c->tags & TAGMASK;
	if (is_single_bit_set(masked)) {
		return true;
	} else {
		return false;
	}
}

bool client_is_in_same_stack(Client *sc, Client *tc, Client *fc) {
	if (!sc || !tc || !sc->mon)
		return false;

	uint32_t id = sc->mon->pertag->ltidxs[get_client_tag_idx(sc)]->id;

	if ((id != SCROLLER && id != VERTICAL_SCROLLER) &&
		tc->mon != server.selected_monitor &&
		(tc->isfullscreen || tc->ismaximizescreen))
		return true;

	if (id == MONOCLE) {
		return !tc->is_tab_hidden;
	}

	if (id == SCROLLER || id == VERTICAL_SCROLLER) {
		Client *source_stack_head = scroll_get_stack_head_client(sc);
		Client *target_stack_head = scroll_get_stack_head_client(tc);
		Client *fc_head = fc ? scroll_get_stack_head_client(fc) : NULL;

		if (fc && fc_head == source_stack_head)
			return false;
		if (source_stack_head == target_stack_head)
			return true;
		else
			return false;
	}

	if (id == TILE || id == VERTICAL_TILE || id == DECK ||
		id == VERTICAL_DECK || id == RIGHT_TILE) {
		if (tc->tab_prev || tc->tab_next)
			return !tc->is_tab_hidden;
		if (tc->ismaster ^ sc->ismaster)
			return false;
		if (fc && !(fc->ismaster ^ sc->ismaster))
			return false;
		else
			return true;
	}

	if (id == CENTER_TILE) {
		if (tc->ismaster ^ sc->ismaster)
			return false;
		if (fc && !(fc->ismaster ^ sc->ismaster))
			return false;
		if (sc->geom.x == tc->geom.x)
			return true;
		else
			return false;
	}

	return false;
}

static int32_t dwindle_node_depth(DwindleNode *node) {
	int32_t depth = 0;
	for (; node && node->parent; node = node->parent)
		depth++;
	return depth;
}

static DwindleNode *dwindle_node_lca(DwindleNode *a, DwindleNode *b) {
	if (!a || !b)
		return NULL;

	int32_t da = dwindle_node_depth(a);
	int32_t db = dwindle_node_depth(b);
	while (da > db) {
		a = a->parent;
		da--;
	}
	while (db > da) {
		b = b->parent;
		db--;
	}
	while (a && b && a != b) {
		a = a->parent;
		b = b->parent;
	}
	return a;
}

/* Dwindle keeps a binary split tree. The focus memory may only kick in when the
 * target `sc` lives in the branch that is directly attached to `fc`, i.e. the
 * sibling subtree created when `fc` itself was split. If the target sits in a
 * higher ancestor branch, it is not part of fc's own subtree and the move is
 * left untouched. Within that directly attached branch the most recently
 * focused client wins, so the focus order is remembered for any tree shape. */
static DwindleNode *dwindle_focus_block_root(DwindleNode *root, Client *sc,
											 Client *fc) {
	DwindleNode *sc_leaf = dwindle_find_leaf(root, sc);
	DwindleNode *fc_leaf = fc ? dwindle_find_leaf(root, fc) : NULL;
	if (!sc_leaf || !fc_leaf || sc_leaf == fc_leaf || !fc_leaf->parent)
		return NULL;

	/* sc must be inside the branch that is directly attached to fc, so the
	 * lca of both leaves has to be fc's own parent. Anything above it is an
	 * ancestor branch of fc and must not use the focus memory. */
	DwindleNode *lca = dwindle_node_lca(sc_leaf, fc_leaf);
	if (lca != fc_leaf->parent)
		return NULL;

	DwindleNode *branch = (lca->first == fc_leaf) ? lca->second : lca->first;
	if (!branch || !branch->is_split)
		return NULL;
	return branch;
}

static bool dwindle_focus_block_has_client(DwindleNode *node, Client *c) {
	if (!node)
		return false;
	if (!node->is_split)
		return node->client == c;
	return dwindle_focus_block_has_client(node->first, c) ||
		   dwindle_focus_block_has_client(node->second, c);
}

Client *get_focused_stack_client(Client *sc, Client *custom_focus_client) {
	if (!sc || sc->isfloating || !server.selected_monitor)
		return sc;

	Client *tc = NULL;
	Client *fc = custom_focus_client ? custom_focus_client
									 : server.selected_monitor->sel;

	if (fc->isfloating || sc->isfloating)
		return sc;

	bool is_dwindle = false;
	DwindleNode *dwindle_block = NULL;

	if (sc->mon && sc->mon->pertag) {
		uint32_t tag = get_client_tag_idx(sc);
		const Layout *layout = sc->mon->pertag->ltidxs[tag];
		if (layout && layout->id == DWINDLE) {
			is_dwindle = true;
			dwindle_block = dwindle_focus_block_root(
				sc->mon->pertag->dwindle_root[tag], sc, fc);
		}
	}

	wl_list_for_each(tc, &server.focus_stack, flink) {
		if (tc->iskilling || tc->isunglobal)
			continue;
		if (!VISIBLEON(tc, sc->mon))
			continue;
		if (tc == fc)
			continue;

		if (is_dwindle) {
			if (dwindle_block &&
				dwindle_focus_block_has_client(dwindle_block, tc))
				return tc;
			continue;
		}

		if (client_is_in_same_stack(sc, tc, fc)) {
			return tc;
		}
	}
	return sc;
}

void reset_fixed_rule_properties(Client *c) {
	if (!c)
		return;

	c->isterm = 0;
	c->allow_csd = 0;
	c->force_fakemaximize = 0;
	c->force_tiled_state = 1;
	c->force_tearing = 0;
	c->no_swallow = 0;
	c->confine_pointer = 0;
	c->stayfocused = 0;
	c->no_focus = 0;
	c->no_fade_in = 0;
	c->no_fade_out = 0;
	c->no_force_center = 0;
	c->no_border = client_is_unmanaged(c) || client_is_x11_popup(c);
	c->no_shadow = 0;
	c->no_radius = 0;
	c->no_animation = 0;
	c->isopensilent = 0;
	c->istagsilent = 0;
	c->shield_when_capture = 0;
	c->ignore_maximize = 1;
	c->ignore_minimize = 1;
	c->no_size_hint = 0;
	c->idleinhibit_when_focus = 0;
	c->vrr_only_fullscreen = 0;
	c->force_render = 0;
	c->activation_bypass = 0;
	c->no_blur = 0;
	c->allow_shortcuts_inhibit = SHORTCUTS_INHIBIT_ENABLE;
	c->focused_opacity = config.focused_opacity;
	c->unfocused_opacity = config.unfocused_opacity;
	c->animation_type_open = ANIM_TYPE_UNSET;
	c->animation_type_close = ANIM_TYPE_UNSET;
}

void apply_fixed_rule_properties(Client *c, const ConfigWinRule *r) {
	APPLY_INT_PROP(c, r, isterm);
	APPLY_INT_PROP(c, r, allow_csd);
	APPLY_INT_PROP(c, r, force_fakemaximize);
	APPLY_INT_PROP(c, r, force_tiled_state);
	APPLY_INT_PROP(c, r, force_tearing);
	APPLY_INT_PROP(c, r, no_swallow);
	APPLY_INT_PROP(c, r, confine_pointer);
	APPLY_INT_PROP(c, r, no_focus);
	APPLY_INT_PROP(c, r, no_fade_in);
	APPLY_INT_PROP(c, r, no_fade_out);
	APPLY_INT_PROP(c, r, no_force_center);
	APPLY_INT_PROP(c, r, stayfocused);
	APPLY_INT_PROP(c, r, no_border);
	APPLY_INT_PROP(c, r, no_shadow);
	APPLY_INT_PROP(c, r, no_radius);
	APPLY_INT_PROP(c, r, no_animation);
	APPLY_INT_PROP(c, r, isopensilent);
	APPLY_INT_PROP(c, r, istagsilent);
	APPLY_INT_PROP(c, r, shield_when_capture);
	APPLY_INT_PROP(c, r, ignore_maximize);
	APPLY_INT_PROP(c, r, ignore_minimize);
	APPLY_INT_PROP(c, r, no_size_hint);
	APPLY_INT_PROP(c, r, idleinhibit_when_focus);
	APPLY_INT_PROP(c, r, vrr_only_fullscreen);
	APPLY_INT_PROP(c, r, force_render);
	APPLY_INT_PROP(c, r, activation_bypass);
	APPLY_INT_PROP(c, r, no_blur);
	APPLY_INT_PROP(c, r, allow_shortcuts_inhibit);

	APPLY_FLOAT_PROP(c, r, focused_opacity);
	APPLY_FLOAT_PROP(c, r, unfocused_opacity);

	APPLY_INT_PROP(c, r, animation_type_open);
	APPLY_INT_PROP(c, r, animation_type_close);
}

void apply_runtime_rule_properties(Client *c, const ConfigWinRule *r) {
	APPLY_INT_PROP(c, r, isfloating);
	APPLY_INT_PROP(c, r, isfullscreen);
	APPLY_INT_PROP(c, r, ismaximizescreen);
	APPLY_INT_PROP(c, r, isfakefullscreen);
	APPLY_INT_PROP(c, r, isnamedscratchpad);
	APPLY_INT_PROP(c, r, isglobal);
	APPLY_INT_PROP(c, r, isoverlay);
	APPLY_INT_PROP(c, r, isunglobal);

	APPLY_FLOAT_PROP(c, r, scroller_proportion);
	APPLY_FLOAT_PROP(c, r, scroller_proportion_single);
}

void apply_initial_rule_properties(Client *c, const ConfigWinRule *r) {
	apply_fixed_rule_properties(c, r);
	apply_runtime_rule_properties(c, r);
}
void set_float_malposition(Client *tc) {
	Client *c = NULL;
	int32_t x, y, offset, xreverse, yreverse;
	x = tc->geom.x;
	y = tc->geom.y;
	xreverse = 1;
	yreverse = 1;

	if (!tc || !tc->mon)
		return;

	offset = MANGO_MIN(tc->mon->w.width / 20, tc->mon->w.height / 20);

	wl_list_for_each(c, &server.clients, link) {
		if (c->isfloating && c != tc && VISIBLEON(c, tc->mon) &&
			abs(x - c->geom.x) < offset && abs(y - c->geom.y) < offset) {

			x = c->geom.x + offset * xreverse;
			y = c->geom.y + offset * yreverse;
			if (x < tc->mon->w.x) {
				x = x + offset;
				xreverse = 1;
			}

			if (y < tc->mon->w.y) {
				y = y + offset;
				yreverse = 1;
			}

			if (x + tc->geom.width > tc->mon->w.x + tc->mon->w.width) {
				x = x - offset;
				xreverse = -1;
			}

			if (y + tc->geom.height > tc->mon->w.y + tc->mon->w.height) {
				y = y - offset;
				yreverse = -1;
			}
		}
	}

	tc->float_geom.x = tc->geom.x = x;
	tc->float_geom.y = tc->geom.y = y;
}

void client_reset_mon_tags(Client *c, Monitor *mon, uint32_t newtags) {
	if (!newtags && mon && !mon->isoverview) {
		c->tags = mon->tagset[mon->seltags];
	} else if (!newtags && mon && mon->isoverview) {
		c->tags = mon->ovbk_current_tagset;
	} else if (newtags) {
		uint32_t masked =
			(newtags & TAG0_MASK) ? TAG0_MASK : (newtags & TAGMASK);
		c->tags = masked ? masked : mon->tagset[mon->seltags];
	} else {
		c->tags = mon->tagset[mon->seltags];
	}
}

void check_match_tag_floating_rule(Client *c, Monitor *mon) {
	if (c->tags && !c->isfloating && mon && !c->swallowing &&
		mon->pertag->open_as_floating[get_tags_first_tag_num(c->tags)]) {
		c->isfloating = 1;
	}
}

void client_set_rules(Client *c, Monitor **rule_mon, uint32_t *rule_tags) {
	/* rule matching */
	const char *appid, *title;
	uint32_t i, newtags = 0;
	ConfigWinRule *r;
	Monitor *m = NULL;
	Client *parent = NULL;
	Monitor *fs_mon = NULL;
	bool rule_set_mon = false;

	if (!c)
		return;

	parent = client_get_parent(c);

	Monitor *mon =
		parent && parent->mon ? parent->mon : server.selected_monitor;

	c->isfloating = client_is_float_type(c) || parent;

	client_update_geometry(c);

	if (!(appid = client_get_appid(c)))
		appid = broken;
	if (!(title = client_get_title(c)))
		title = broken;

	for (i = 0; i < config.window_rules_count; i++) {

		r = &config.window_rules[i];

		// rule matching
		if (!is_window_rule_matches(r, appid, title))
			continue;

		if (r->is_once && r->is_once_applied) {
			continue;
		}

		if (r->is_once &&
			(client_is_x11(c) || !c->surface.xdg->initial_commit)) {
			r->is_once_applied = 1;
		}

		// set general properties
		apply_initial_rule_properties(c, r);

		// // set tags
		if (r->tags) {
			newtags |= r->tags;
		} else if (parent) {
			newtags = parent->tags;
		}

		// set monitor of client
		wl_list_for_each(m, &server.monitors, link) {
			if (match_monitor_spec(r->monitor, m)) {
				mon = m;
				rule_set_mon = true;
			}
		}

		if (c->isnamedscratchpad) {
			c->isfloating = 1;
		}

		if (r->scroller_proportion > 0.0f) {
			c->iscustom_scroller_proportion = 1;
		}

		if (r->scroller_proportion_single > 0.0f) {
			c->iscustom_scroller_proportion_single = 1;
		}

		// set geometry of floating client

		if (r->width > 1)
			c->float_geom.width = r->width;
		else if (r->width > 0 && r->width <= 1)
			c->float_geom.width = round(mon->m.width * r->width);
		if (r->height > 1)
			c->float_geom.height = r->height;
		else if (r->height > 0 && r->height <= 1)
			c->float_geom.height = round(mon->m.height * r->height);

		if (r->width > 0 || r->height > 0) {
			c->iscustomsize = 1;
		}

		if (r->offsetx || r->offsety) {
			c->iscustompos = 1;
			c->float_geom = c->geom = client_center_geometry(
				c, mon, c->float_geom, r->offsetx, r->offsety);
		}
		if (c->isfloating) {
			c->geom = c->float_geom.width > 0 && c->float_geom.height > 0
						  ? c->float_geom
						  : c->geom;
		}
	}

	if (!rule_set_mon && client_wants_fullscreen(c) && !c->isfullscreen &&
		!client_is_x11(c) && c->surface.xdg && c->surface.xdg->toplevel) {
		struct wlr_output *fsout =
			c->surface.xdg->toplevel->requested.fullscreen_output;
		if (fsout)
			fs_mon = fsout->data;
	}
	if (fs_mon)
		mon = fs_mon;

	if (newtags == 0 && parent && (parent->tags & TAG0_MASK)) {
		newtags = TAG0_MASK;
	} else if (newtags == 0 && is_special_active(mon)) {
		newtags = TAG0_MASK;
	}

	if (mon)
		set_size_per(mon, c, false);

	// if no geom rule hit and is normal winodw, use the center pos and record
	// the hit size
	if (!c->iscustompos &&
		(!client_is_x11(c) || c->isnamedscratchpad ||
		 (c->geom.x == 0 && c->geom.y == 0))) {
		struct wlr_box pending_center_geom =
			c->iscustomsize ? c->float_geom : c->geom;
		c->float_geom = c->geom =
			client_center_geometry(c, mon, pending_center_geom, 0, 0);
	} else if (!c->iscustomsize) {
		c->float_geom = c->geom;
	}

	/*-----------------------apply rule action-------------------------*/

	// rule action only apply after map not apply in the init commit
	struct wlr_surface *surface = client_surface(c);
	if (!surface || !surface->mapped)
		return;

	// apply swallow rule
	c->pid = client_get_pid(c);
	if (!c->no_swallow && !c->isfloating && !client_is_float_type(c) &&
		!c->surface.xdg->initial_commit) {
		Client *p = client_find_terminal(c);
		if (p && !p->isminimized) {
			c->swallowing = p;
			p->swallowdby = c;

			mon = p->mon;
			newtags = p->tags;
			client_replace(c, p, false, true);
		}
	}

	int32_t fullscreen_state_backup =
		c->isfullscreen || client_wants_fullscreen(c);
	int32_t maximized_state_backup = c->ismaximizescreen;

	bool stay_focused_blocked = client_stay_focused_blocks(c);
	bool should_init_get_focus =
		!c->isopensilent && client_get_focus_mode(c) != CLIENT_FOCUS_NEVER &&
		mon &&
		(!c->istagsilent || !newtags ||
		 (newtags & mon->tagset[mon->seltags])) &&
		!stay_focused_blocked;

	if (!should_init_get_focus) {
		wl_list_safe_reinsert_prev(&server.focus_stack, &c->flink);
	}

	client_set_monitor(c, mon, newtags, should_init_get_focus);

	client_reparent_group(c);

	if (!c->isfloating) {
		c->old_stack_inner_per = c->stack_inner_per;
		c->old_master_inner_per = c->master_inner_per;
	}

	if (c->mon &&
		!(c->mon == server.selected_monitor &&
		  c->tags & c->mon->tagset[c->mon->seltags]) &&
		!c->isopensilent && !c->istagsilent && !stay_focused_blocked) {
		c->animation.tag_from_rule = true;
		client_view_on_monitor(&(Arg){.ui = c->tags}, true, c->mon, true);
	}

	client_set_fullscreen(c, fullscreen_state_backup, true);

	if (!fullscreen_state_backup && maximized_state_backup) {
		client_set_maximize_screen(c, 1, true);
	}

	if (c->isfakefullscreen) {
		client_set_fake_fullscreen(c, 1);
	}

	if (c->isfloating && !c->iscustompos && !c->isnamedscratchpad) {
		wl_list_safe_reinsert_prev(&server.clients, &c->link);
		set_float_malposition(c);
	}

	// apply named scratchpad rule
	if (c->isnamedscratchpad) {
		apply_named_scratchpad(c);
	}

	// apply overlay rule
	if (c->isoverlay && c->scene) {
		wlr_scene_node_reparent(&c->scene->node,
								server.layers[client_target_layer(c)]);
	}
}

void apply_window_snap(Client *c) {
	int32_t snap_up = 99999, snap_down = 99999, snap_left = 99999,
			snap_right = 99999;
	int32_t snap_up_temp = 0, snap_down_temp = 0, snap_left_temp = 0,
			snap_right_temp = 0;
	int32_t snap_up_screen = 0, snap_down_screen = 0, snap_left_screen = 0,
			snap_right_screen = 0;
	int32_t snap_up_mon = 0, snap_down_mon = 0, snap_left_mon = 0,
			snap_right_mon = 0;

	uint32_t cbw = !server.render_border || c->fake_no_border ? c->bw : 0;
	uint32_t tcbw;
	uint32_t cx, cy, cw, ch, tcx, tcy, tcw, tch;
	cx = c->geom.x + cbw;
	cy = c->geom.y + cbw;
	cw = c->geom.width - 2 * cbw;
	ch = c->geom.height - 2 * cbw;

	Client *tc = NULL;
	if (!c || !c->mon || !client_surface(c)->mapped || c->iskilling)
		return;

	/* Workspace overview keeps the drop position under the pointer. Applying
	 * edge/window snapping here shifts the final window away from the preview.
	 */
	if (!c->isfloating || !config.enable_floating_snap ||
		workspace_overview_is_active_on(c->mon))
		return;

	wl_list_for_each(tc, &server.clients, link) {
		if (tc && tc->isfloating && !tc->iskilling &&
			client_surface(tc)->mapped && VISIBLEON(tc, c->mon)) {

			tcbw = !server.render_border || tc->fake_no_border ? tc->bw : 0;
			tcx = tc->geom.x + tcbw;
			tcy = tc->geom.y + tcbw;
			tcw = tc->geom.width - 2 * tcbw;
			tch = tc->geom.height - 2 * tcbw;

			snap_left_temp = cx - tcx - tcw;
			snap_right_temp = tcx - cx - cw;
			snap_up_temp = cy - tcy - tch;
			snap_down_temp = tcy - cy - ch;

			if (snap_left_temp < snap_left && snap_left_temp >= 0) {
				snap_left = snap_left_temp;
			}
			if (snap_right_temp < snap_right && snap_right_temp >= 0) {
				snap_right = snap_right_temp;
			}
			if (snap_up_temp < snap_up && snap_up_temp >= 0) {
				snap_up = snap_up_temp;
			}
			if (snap_down_temp < snap_down && snap_down_temp >= 0) {
				snap_down = snap_down_temp;
			}
		}
	}

	snap_left_mon = cx - c->mon->m.x;
	snap_right_mon = c->mon->m.x + c->mon->m.width - cx - cw;
	snap_up_mon = cy - c->mon->m.y;
	snap_down_mon = c->mon->m.y + c->mon->m.height - cy - ch;

	if (snap_up_mon >= 0 && snap_up_mon < snap_up)
		snap_up = snap_up_mon;
	if (snap_down_mon >= 0 && snap_down_mon < snap_down)
		snap_down = snap_down_mon;
	if (snap_left_mon >= 0 && snap_left_mon < snap_left)
		snap_left = snap_left_mon;
	if (snap_right_mon >= 0 && snap_right_mon < snap_right)
		snap_right = snap_right_mon;

	snap_left_screen = cx - c->mon->w.x;
	snap_right_screen = c->mon->w.x + c->mon->w.width - cx - cw;
	snap_up_screen = cy - c->mon->w.y;
	snap_down_screen = c->mon->w.y + c->mon->w.height - cy - ch;

	if (snap_up_screen >= 0 && snap_up_screen < snap_up)
		snap_up = snap_up_screen;
	if (snap_down_screen >= 0 && snap_down_screen < snap_down)
		snap_down = snap_down_screen;
	if (snap_left_screen >= 0 && snap_left_screen < snap_left)
		snap_left = snap_left_screen;
	if (snap_right_screen >= 0 && snap_right_screen < snap_right)
		snap_right = snap_right_screen;

	if (snap_left < snap_right && snap_left < config.snap_distance) {
		c->geom.x = c->geom.x - snap_left;
	}

	if (snap_right <= snap_left && snap_right < config.snap_distance) {
		c->geom.x = c->geom.x + snap_right;
	}

	if (snap_up < snap_down && snap_up < config.snap_distance) {
		c->geom.y = c->geom.y - snap_up;
	}

	if (snap_down <= snap_up && snap_down < config.snap_distance) {
		c->geom.y = c->geom.y + snap_down;
	}

	c->float_geom = c->geom;
	resize(c, c->geom, (ResizeOpts){.interact = 0});
}
/*
 * Client management: window lifecycle, rules, focus, tiled/floating/fullscreen
 * state switching, and XWayland client handling.
 */
void client_update_geometry(Client *c) {
	if (client_is_x11(c)) {
#ifdef XWAYLAND
		/* Resolve xwayland_scale before reading geometry; otherwise physical
		 * sizes are returned. */
		xwayland_apply_scale(c);
		client_get_geometry(c, &c->geom);
		if (c->isfloating) {
			fix_xwayland_coordinate(&c->geom);
			c->float_geom = c->geom;
		}
#endif
	}
}

void client_init_xwayland(Client *c) {
	if (client_is_x11(c)) {
#ifdef XWAYLAND
		/* Records the XWayland root buffer node. */
		struct wlr_scene_node *child;
		wl_list_for_each(child, &c->scene_surface->children, link) {
			if (child->type != WLR_SCENE_NODE_BUFFER)
				continue;
			struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(child);
			if (wlr_scene_surface_try_from_buffer(buffer)) {
				c->xwl_root_buffer = buffer;
				/* Scene hit-testing must convert logical coordinates to X11
				 * physical coordinates. */
				c->xwl_root_buffer->point_accepts_input =
					xwayland_scene_buffer_point_accepts_input;
				break;
			}
		}
		/* After scene processing, force the root surface to display its logical
		 * size. */
		LISTEN(&client_surface(c)->events.commit, &c->commmitx11,
			   handle_xwayland_surface_commit);
#endif
	}
}

bool client_init_unmanaged(Client *c) {
	if (client_is_unmanaged(c)) {
#ifdef XWAYLAND
		/* Unmanaged clients always are floating */
		xwayland_apply_scale(c);
		/* After applying the scale, recompute c->geom (logical size). */
		client_get_geometry(c, &c->geom);
		struct wlr_box geo = c->geom;
		fix_xwayland_coordinate(&geo);
		struct wlr_box xgeo = geo;
		xwayland_logical_to_x11(&xgeo, c->xwayland_scale);
		wlr_scene_node_set_position(&c->scene->node, geo.x, geo.y);
		wlr_xwayland_surface_configure(c->surface.xwayland, xgeo.x, xgeo.y,
									   xgeo.width, xgeo.height);
		/*
		 * Set dest_size immediately from the buffer actual size (logical =
		 * buffer/scale) so the first frame does not show at physical size and
		 * get scaled before a commit corrects it.
		 */
		client_update_xwayland_dest_size(c);
		LISTEN(&c->surface.xwayland->events.set_geometry, &c->set_geometry,
			   handle_xwayland_surface_set_geometry);
		wlr_scene_node_reparent(&c->scene->node, server.layers[LyrOverlay]);
		if (client_wants_focus(c) && !client_stay_focused_blocks(c)) {
			client_focus(c, (FocusOpts){.lift = true});
			server.exclusive_focus = c;
		}
		return true;
#endif
	}
	return false;
}

void client_set_xwayland(Client *c) {
	if (client_is_x11(c)) {
#ifdef XWAYLAND
		/* c->mon is only determined after applyrules/setmon; apply XWayland
		 * scaling here. overview_backup_geom is snapshotted from the logical
		 * geometry in handle_client_map before any layout runs; do not
		 * overwrite it with transient arranged geometry here, otherwise X11
		 * windows mapped while in overview, and terminals restored after a
		 * swallowed X11 window closes, keep a stale tiny overview card. */
		xwayland_apply_scale(c);
#endif
	}
}
bool xwayland_scene_buffer_point_accepts_input(struct wlr_scene_buffer *buffer,
											   double *sx, double *sy) {
	struct wlr_scene_surface *scene_surface =
		wlr_scene_surface_try_from_buffer(buffer);
	if (!scene_surface)
		return false;

	double surface_x = *sx;
	double surface_y = *sy;
	if (buffer->dst_width > 0 && buffer->dst_height > 0) {
		struct wlr_fbox src = buffer->src_box;
		if (wlr_fbox_empty(&src)) {
			src.width = buffer->buffer->width;
			src.height = buffer->buffer->height;
		}
		surface_x = src.x + surface_x * src.width / (double)buffer->dst_width;
		surface_y = src.y + surface_y * src.height / (double)buffer->dst_height;
	}

	double consumer_scale = 1.0;
	MangoSceneNode *scene_data = mango_scene_node_find(&buffer->node);
	if (scene_data && scene_data->type == X11) {
		Client *c = scene_data->owner;
#ifdef XWAYLAND
		if (config.xwayland_ignore_scale && c->xwayland_scale > 0.f) {
			consumer_scale = c->xwayland_scale;
		}
#endif
	}
	if (!wlr_surface_point_accepts_input(scene_surface->surface, surface_x,
										 surface_y)) {
		return false;
	}
	*sx = surface_x / consumer_scale;
	*sy = surface_y / consumer_scale;
	return true;
}

void handle_new_xdg_toplevel(struct wl_listener *listener, void *data) {
	/* This event is raised when wlr_xdg_shell receives a new xdg surface from a
	 * client, either a toplevel (application window) or popup,
	 * or when wlr_layer_shell receives a new popup from a layer.
	 * If you want to do something tricky with popups you should check if
	 * its parent is wlr_xdg_shell or wlr_layer_shell */
	struct wlr_xdg_toplevel *toplevel = data;
	Client *c = NULL;

	/* Allocate a Client for this surface */
	c = toplevel->base->data = ecalloc(1, sizeof(*c));
	c->animation_type_open = ANIM_TYPE_UNSET;
	c->animation_type_close = ANIM_TYPE_UNSET;
	wl_list_init(&c->wayland_scale_surfaces);
	c->surface.xdg = toplevel->base;
	c->bw = config.borderpx;

	LISTEN(&toplevel->base->surface->events.commit, &c->commit,
		   handle_client_commit);
	LISTEN(&toplevel->base->surface->events.map, &c->map, handle_client_map);
	LISTEN(&toplevel->base->surface->events.unmap, &c->unmap,
		   handle_client_unmap);
	LISTEN(&toplevel->events.destroy, &c->destroy, handle_client_destroy);
	LISTEN(&toplevel->events.request_fullscreen, &c->fullscreen,
		   handle_client_request_fullscreen);
	LISTEN(&toplevel->events.request_maximize, &c->maximize,
		   handle_client_request_maximize);
	LISTEN(&toplevel->events.request_minimize, &c->minimize,
		   handle_client_request_minimize);
	LISTEN(&toplevel->events.set_title, &c->set_title, handle_client_set_title);
}

void init_client_properties(Client *c) {
#ifdef XWAYLAND
	c->xwl_req_valid = false;
	c->xwl_req_x = 0;
	c->xwl_req_y = 0;
	c->xwl_req_w = 0;
	c->xwl_req_h = 0;
#endif
	c->blur_opacity = 1.0f;
	c->is_group_focus = false;
	c->group_prev = NULL;
	c->group_next = NULL;
	c->is_tab_focus = false;
	c->is_tab_hidden = false;
	c->tab_prev = NULL;
	c->tab_next = NULL;
	c->tag_visible = false;
	c->wsov_hidden = false;
	c->snapshot_temp_visible = false;
	c->is_surface_hidden = false;
	c->grid_col_per = 1.0f;
	c->grid_row_per = 1.0f;
	c->jump_label_node = NULL;
	c->group_bar = NULL;
	c->tab_bar = NULL;
	c->dim_node = NULL;
	c->overview_scene_surface = NULL;
	c->drop_direction = UNDIR;
	c->enable_drop_area_draw = false;
	c->isfocusing = false;
	c->isfloating = 0;
	c->stayfocused = 0;
	c->isfakefullscreen = 0;
	c->no_animation = 0;
	c->isopensilent = 0;
	c->istagsilent = 0;
	c->no_swallow = 0;
	c->isterm = 0;
	c->no_blur = 0;
	c->tearing_hint = 0;
	c->overview_isfullscreenbak = 0;
	c->overview_ismaximizescreenbak = 0;
	c->overview_isfloatingbak = 0;
	c->pid = 0;
	c->swallowdby = NULL;
	c->swallowing = NULL;
	c->ismaster = 0;
	c->old_ismaster = 0;
	c->isleftstack = 0;
	c->ismaximizescreen = 0;
	c->isfullscreen = 0;
	c->need_float_size_reduce = 0;
	c->iskilling = 0;
	c->isglobal = 0;
	c->isminimized = 0;
	c->isoverlay = 0;
	c->isunglobal = 0;
	c->is_in_scratchpad = 0;
	c->isfloating_before_scratchpad = 0;
	c->isnamedscratchpad = 0;
	c->need_float_size_reduce = 0;
	c->is_clip_to_hide = 0;
	c->is_restoring_from_ov = 0;
	c->isurgent = 0;
	c->need_output_flush = 0;
	c->scroller_proportion = config.scroller_default_proportion;
	c->is_pending_open_animation = true;
	c->drag_to_tile = false;
	c->drag_state_saved = false;
	c->drag_was_fullscreen = false;
	c->drag_was_maximizescreen = false;
	c->scratchpad_switching_mon = false;
	c->scratchpad_tagin = false;
	c->fake_no_border = false;
	c->focused_opacity = config.focused_opacity;
	c->unfocused_opacity = config.unfocused_opacity;
	c->no_focus = 0;
	c->no_fade_in = 0;
	c->no_fade_out = 0;
	c->no_force_center = 0;
	c->no_border = 0;
	c->no_size_hint = 0;
	c->no_radius = 0;
	c->no_shadow = 0;
	c->ignore_maximize = 1;
	c->ignore_minimize = 1;
	c->iscustomsize = 0;
	c->iscustompos = 0;
	c->iscustom_scroller_proportion = 0;
	c->iscustom_scroller_proportion_single = 0;
	c->master_mfact_per = 0.0f;
	c->master_inner_per = 0.0f;
	c->stack_inner_per = 0.0f;
	c->master_size_weight = 0.0;
	c->stack_size_weight = 0.0;
	c->old_stack_inner_per = 0.0f;
	c->old_master_inner_per = 0.0f;
	c->old_master_mfact_per = 0.0f;
	c->isterm = 0;
	c->allow_csd = 0;
	c->force_fakemaximize = 0;
	c->force_tiled_state = 1;
	c->force_tearing = 0;
	c->allow_shortcuts_inhibit = SHORTCUTS_INHIBIT_ENABLE;
	c->idleinhibit_when_focus = 0;
	c->vrr_only_fullscreen = 0;
	/* On unmap while in overview, destroy the card tree first to avoid a leak.
	 */
	overview_destroy_card(c);
	c->ov_card_tree = NULL;
	wl_list_init(&c->ov_card_surfaces);
	client_drag_card_cancel(c);
	c->drag_card_tree = NULL;
	c->drag_card_effects = NULL;
	memset(&c->drag_card_geom, 0, sizeof(c->drag_card_geom));
	memset(&c->drag_card_source_geom, 0, sizeof(c->drag_card_source_geom));
	wl_list_init(&c->drag_card_surfaces);
	c->force_render = 0;
	c->activation_bypass = 0;
	c->scroller_proportion_single = 0.0f;
	c->float_geom.width = 0;
	c->float_geom.height = 0;
	c->float_geom.x = 0;
	c->float_geom.y = 0;
	c->scroller_stack_proportion = 0.0f;
	memset(c->oldmonname, 0, sizeof(c->oldmonname));
	memcpy(c->opacity_animation.initial_border_color, config.bordercolor,
		   sizeof(c->opacity_animation.initial_border_color));
	memcpy(c->opacity_animation.current_border_color, config.bordercolor,
		   sizeof(c->opacity_animation.current_border_color));
	memcpy(c->opacity_animation.initial_dim_color, config.dim_unfocused_color,
		   sizeof(c->opacity_animation.initial_dim_color));
	memcpy(c->opacity_animation.current_dim_color, config.dim_unfocused_color,
		   sizeof(c->opacity_animation.current_dim_color));
	c->opacity_animation.initial_opacity = c->unfocused_opacity;
	c->opacity_animation.current_opacity = c->unfocused_opacity;
	c->animation.tagining = false;
	c->animation.running = false;
	c->animation.overining = false;
	c->animation.overview_transition = false;
	c->animation.overview_enter_anim_set = false;
	c->animation.tagouting = false;
	c->animation.tagouted = false;

	c->image_capture_scene_surface = NULL;
	c->image_capture_tree = NULL;
	c->image_capture_source = NULL;
	c->shield = NULL;
	c->drag_card_shield = NULL;
	c->overview_card_shield = NULL;

	wl_list_init(&c->link);
	wl_list_init(&c->flink);
}

static void client_insert_tiling_order(Client *c) {
	Client *at_client = NULL;

	if (config.new_is_master && server.selected_monitor &&
		!is_scroller_layout(server.selected_monitor))
		wl_list_insert(&server.clients, &c->link);
	else if (server.selected_monitor &&
			 is_scroller_layout(server.selected_monitor) &&
			 server.selected_monitor->visible_scroll_tiling_clients > 0) {
		if (server.selected_monitor->sel &&
			ISSCROLLTILED(server.selected_monitor->sel) &&
			VISIBLEON(server.selected_monitor->sel, server.selected_monitor)) {
			at_client =
				scroll_get_stack_tail_client(server.selected_monitor->sel);
		} else {
			at_client = center_tiled_select(server.selected_monitor);
		}

		if (at_client)
			wl_list_insert(&at_client->link, &c->link);
		else
			wl_list_insert(server.clients.prev, &c->link);
	} else
		wl_list_insert(server.clients.prev, &c->link);
}

void handle_client_map(struct wl_listener *listener, void *data) {
	/* Called when the surface is mapped, or ready to display on-screen. */
	Client *c = wl_container_of(listener, c, map);
	int32_t i = 0;

	c->id = generate_client_id();

	/* Create scene tree for this client and its border */
	c->scene = client_surface(c)->data =
		wlr_scene_tree_create(server.layers[LyrTile]);
	wlr_scene_node_set_enabled(&c->scene->node, c->type != XDGShell);
	c->scene_surface =
		c->type == XDGShell
			? wlr_scene_xdg_surface_create(c->scene, c->surface.xdg)
			: wlr_scene_subsurface_tree_create(c->scene, client_surface(c));
	c->surface_clip = (struct wlr_box){0};
	if (c->type == XDGShell)
		client_init_wayland_surface_scaling(c);
	mango_scene_node_set(&c->scene->node, c->type, c);

	client_init_xwayland(c);

#ifdef XWAYLAND
	if (client_is_x11(c))
		/* Resolve the XWayland scale before reading the geometry, otherwise
		 * client_get_geometry returns physical sizes. */
		xwayland_apply_scale(c);
#endif
	client_get_geometry(c, &c->geom);

	if (client_is_x11(c))
		init_client_properties(c);

	// set special window properties
	if (client_is_unmanaged(c) || client_is_x11_popup(c)) {
		c->bw = 0;
		c->no_border = 1;
	} else {
		c->bw = config.borderpx;
	}

	if (client_should_global(c)) {
		c->isunglobal = 1;
	}

	// init client geom
	c->geom.width += 2 * c->bw;
	c->geom.height += 2 * c->bw;
	c->float_geom = c->geom;
	c->overview_backup_geom = c->geom;

	struct wayland_string appid, title;
	struct wlr_ext_foreign_toplevel_handle_v1_state foreign_toplevel_state = {
		.app_id = wayland_string_set(&appid, client_get_appid(c)),
		.title = wayland_string_set(&title, client_get_title(c)),
	};

	c->image_capture_scene = wlr_scene_create();
	c->ext_foreign_toplevel = wlr_ext_foreign_toplevel_handle_v1_create(
		server.foreign_toplevel_list, &foreign_toplevel_state);
	c->ext_foreign_toplevel->data = c;

	if (client_is_x11(c)) {
		c->image_capture_scene_surface = wlr_scene_surface_create(
			&c->image_capture_scene->tree, client_surface(c));
	} else {
		c->image_capture_tree = wlr_scene_xdg_surface_create(
			&c->image_capture_scene->tree, c->surface.xdg);
	}

	/* Handle unmanaged clients first so we can return prior create borders
	 */
	if (client_init_unmanaged(c))
		return;
	// extra node

	for (i = 0; i < 2; i++) {
		c->splitindicator[i] = wlr_scene_rect_create(
			c->scene, 0, 0,
			c->isurgent ? config.urgentcolor : config.splitcolor);
		wlr_scene_node_lower_to_bottom(&c->splitindicator[i]->node);
		wlr_scene_node_set_enabled(&c->splitindicator[i]->node, false);
	}

	client_add_group_bar(c);
	client_add_tab_bar(c);
	client_add_jump_label_node(c);
	client_add_dim_node(c);

	c->droparea = wlr_scene_rect_create(c->scene, 0, 0, (float[4]){0});
	wlr_scene_node_lower_to_bottom(&c->droparea->node);
	wlr_scene_node_set_position(&c->droparea->node, 0, 0);
	wlr_scene_node_set_enabled(&c->droparea->node, false);
	client_set_drop_area_color(c);

	c->border = wlr_scene_rect_create(
		c->scene, 0, 0, c->isurgent ? config.urgentcolor : config.bordercolor);
	wlr_scene_node_lower_to_bottom(&c->border->node);
	wlr_scene_node_set_position(&c->border->node, 0, 0);
	wlr_scene_rect_set_corner_radii(c->border,
									corner_radii_all(config.border_radius));
	wlr_scene_node_set_enabled(&c->border->node, true);

	c->shadow =
		wlr_scene_shadow_create(c->scene, 0, 0, config.border_radius,
								config.shadows_blur, config.shadowscolor);

	c->blur = wlr_scene_blur_create(c->scene, 0, 0);
	wlr_scene_node_lower_to_bottom(&c->blur->node);

	wlr_scene_node_lower_to_bottom(&c->shadow->node);
	wlr_scene_node_set_enabled(&c->shadow->node, true);

	c->shield =
		wlr_scene_rect_create(c->scene, 0, 0, (float[4]){0, 0, 0, 0xff});
	/* Keep the shield input-active: node_at_point() resolves this rect back to
	 * the owning client instead of letting hit testing skip to lower nodes. */
	wlr_scene_node_lower_to_bottom(&c->shield->node);
	wlr_scene_node_set_enabled(&c->shield->node, false);

	client_insert_tiling_order(c);

	wl_list_insert(&server.focus_stack, &c->flink);

	client_set_rules(c, NULL, NULL);

	client_set_xwayland(c);

	if (!c->isfloating || c->force_tiled_state) {
		client_set_tiled(c, WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT |
								WLR_EDGE_RIGHT);
	}

	// apply buffer effects of client
	wlr_scene_node_for_each_buffer(&c->scene_surface->node,
								   iter_xdg_scene_buffers, c);
	wlr_scene_node_set_position(&c->scene_surface->node, c->bw, c->bw);

	// set border color
	client_update_border_color(c);

	if (c->mon && c->mon->isoverview) {
		overview_backup_surface(c);
	}

	// make sure the animation is open type
	c->is_pending_open_animation = true;
	resize(c, c->geom, (ResizeOpts){.interact = 0});
	workspace_overview_client_added(c);
	printstatus(IPC_WATCH_ARRANGGE);
}

static bool client_xdg_size_pending(Client *c) {
	struct wlr_xdg_toplevel_state *state = &c->surface.xdg->toplevel->current;

	return state->width != (int32_t)(c->geom.width - 2 * (int32_t)c->bw) ||
		   state->height != (int32_t)(c->geom.height - 2 * (int32_t)c->bw);
}

void handle_client_commit(struct wl_listener *listener, void *data) {
	Client *c = wl_container_of(listener, c, commit);
	struct wlr_box *new_geo;

	if (c->mon && c->mon->is_ws_overview)
		workspace_overview_client_commit(c);

	/* Overview card nodes are independent scene_surfaces that auto-update on
	 * commit; nothing to handle here. */

	if (c->surface.xdg->initial_commit) {
		// xdg client will first enter this before mapnotify
		init_client_properties(c);
		client_set_rules(c, NULL, NULL);
		if (c->mon) {
			client_set_scale(client_surface(c), c->mon->wlr_output->scale);
		}
		client_set_monitor(c, NULL, 0, true);

		uint32_t serial = wlr_xdg_surface_schedule_configure(c->surface.xdg);
		if (serial > 0) {
			c->configure_serial = serial;
		}

		uint32_t wm_caps = WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN;

		if (!c->ignore_minimize)
			wm_caps |= WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE;

		if (!c->ignore_maximize)
			wm_caps |= WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE;

		wlr_xdg_toplevel_set_wm_capabilities(c->surface.xdg->toplevel, wm_caps);

		if (c->mon) {
			wlr_xdg_toplevel_set_bounds(c->surface.xdg->toplevel,
										c->mon->w.width - 2 * c->bw,
										c->mon->w.height - 2 * c->bw);
		}

		if (c->decoration)
			handle_xdg_decoration_mode_request(&c->set_decoration_mode,
											   c->decoration);
		return;
	}

	if (client_is_parked(c))
		return;

	if (!c || c->iskilling || c->animation.tagouting || c->animation.tagouted ||
		c->animation.tagining)
		return;

	if (c->configure_serial &&
		c->configure_serial <= c->surface.xdg->current.configure_serial)
		c->configure_serial = 0;

	if (!c->dirty) {
		new_geo = &c->surface.xdg->geometry;
		/* Only re-run resize() while the client has not adopted the size we
		 * requested, or when its window geometry origin (what the clip shows)
		 * moved. */
		c->dirty = client_xdg_size_pending(c) || new_geo->x != c->xdg_geo_x ||
				   new_geo->y != c->xdg_geo_y;
	}

	if (c == server.grab_client || !c->dirty)
		return;

	resize(c, c->geom, (ResizeOpts){.interact = 0});

	new_geo = &c->surface.xdg->geometry;
	c->xdg_geo_x = new_geo->x;
	c->xdg_geo_y = new_geo->y;
	c->dirty = client_xdg_size_pending(c);
}

static void client_tag_states_update(Client *old, Client *new, bool replace) {
	if (!old)
		return;
	if (replace && (!new || old == new))
		return;
	bool tab_changed = false;
	bool scroller_changed = false;
	Monitor *m;
	wl_list_for_each(m, &server.monitors, link) {
		if (!m->pertag)
			continue;
		for (uint32_t tag = 0; tag < PERTAG_SLOTS; tag++) {
			if (m->pertag->scroller_state[tag]) {
				if (replace)
					scroller_changed |=
						scroller_replace_client_in_tag(m, tag, old, new);
				else
					scroller_remove_client_in_tag(m, tag, old);
			}
			if (m->pertag->dwindle_root[tag]) {
				if (replace)
					dwindle_replace_client_in_tag(m, tag, old, new);
				else
					dwindle_remove_client_in_tag(m, tag, old);
			}
			if (m->pertag->tag_ratio_state[tag]) {
				if (replace)
					tag_ratio_state_replace_client_in_tag(m, tag, old, new);
				else
					tag_ratio_state_remove_client_in_tag(m, tag, old);
			}
			if (m->pertag->tab_state[tag]) {
				if (replace)
					tab_changed |= tab_replace_client_in_tag(m, tag, old, new);
				else
					tab_changed |= tab_remove_client_in_tag(m, tag, old);
			}
		}
	}
	if (replace && scroller_changed && old->mon)
		scroller_sync_current(old->mon);
	if (tab_changed && old->mon)
		tab_sync_current(old->mon);
}

static void client_tag_states_replace(Client *old, Client *new) {
	client_tag_states_update(old, new, true);
}

static void client_tag_states_remove(Client *c) {
	client_tag_states_update(c, NULL, false);
}

void handle_client_unmap(struct wl_listener *listener, void *data) {
	/* Called when the surface is unmapped, and should no longer be shown.
	 */
	Client *c = wl_container_of(listener, c, unmap);
	Monitor *m = NULL;
	Monitor *unmapped_mon = c->mon;
	Client *nextfocus = NULL;
	/* Capture this before removing c: the generic unmap path keeps using the
	 * now-empty active tag and can otherwise clear the overview selection. */
	bool wsov_active_workspace_emptied =
		unmapped_mon && unmapped_mon->is_ws_overview &&
		workspace_overview_active_workspace_will_empty(c);
	c->iskilling = 1;
	client_drag_card_cancel(c);
	switcher_remove_client(c);
	struct ScrollerStackNode *target_node =
		c->mon ? find_scroller_node(
					 c->mon->pertag->scroller_state[get_client_tag_idx(c)], c)
			   : NULL;

	Client *prev_stack_client = target_node && target_node->prev_in_stack
									? target_node->prev_in_stack->client
									: NULL;
	Client *next_stack_client = target_node && target_node->next_in_stack
									? target_node->next_in_stack->client
									: NULL;

	if (config.animations && !client_is_parked(c) && !c->is_clip_to_hide &&
		!c->isminimized && (!c->mon || VISIBLEON(c, c->mon)))
		init_fadeout_client(c);

	// If the client is in a stack, remove it from the stack

	bool replaced = false;
	if (c->swallowing) {
		c->swallowing->mon = c->mon;
		client_replace(c->swallowing, c, false, true);
		replaced = true;
	} else if (client_is_group_member(c) && c->is_group_focus) {
		Client *group_replacement =
			c->group_next ? c->group_next : c->group_prev;
		group_replacement->mon = c->mon;
		client_replace(group_replacement, c, false, false);
		replaced = true;
	}
	if (!replaced)
		client_tag_states_remove(c);
	workspace_overview_client_removed(c);

	if (c == server.grab_client) {
		server.cursor_mode = CurNormal;
		server.grab_client = NULL;
		server.grab_button = 0;
		if (server.drop_client) {
			server.drop_client->enable_drop_area_draw = false;
			client_set_drop_area(server.drop_client);
			server.drop_client = NULL;
		}
	}

	if (c == server.drop_client) {
		server.drop_client = NULL;
	}

	wl_list_for_each(m, &server.monitors, link) {
		if (!m->wlr_output->enabled) {
			continue;
		}
		if (c == m->sel) {
			m->sel = NULL;
		}
		if (c == m->prevsel) {
			m->prevsel = NULL;
		}
	}

	if (c->mon && c->mon == server.selected_monitor) {
		if (next_stack_client && next_stack_client != c && !c->swallowing) {
			nextfocus = next_stack_client;
		} else if (prev_stack_client && prev_stack_client != c &&
				   !c->swallowing) {
			nextfocus = prev_stack_client;
		} else {
			nextfocus = client_focus_top(server.selected_monitor);
		}

		if (nextfocus && !VISIBLEON(nextfocus, server.selected_monitor)) {
			nextfocus = client_focus_top(server.selected_monitor);
		}

		if (nextfocus) {
			client_focus(nextfocus, (FocusOpts){.lift = true});
		}

		if (!nextfocus && server.selected_monitor->isoverview) {
			Arg arg = {0};
			toggle_overview(&arg);
		}
	}

#ifdef XWAYLAND
	if (client_is_x11(c)) {
		if (c->commmitx11.link.prev && c->commmitx11.link.next &&
			c->commmitx11.link.prev != &c->commmitx11.link) {
			wl_list_remove(&c->commmitx11.link);
			wl_list_init(&c->commmitx11.link);
		}
	}
#endif

	if (client_is_unmanaged(c)) {
#ifdef XWAYLAND
		if (client_is_x11(c)) {
			if (c->set_geometry.link.prev && c->set_geometry.link.next &&
				c->set_geometry.link.prev != &c->set_geometry.link) {
				wl_list_remove(&c->set_geometry.link);
				wl_list_init(&c->set_geometry.link);
			}
		}
#endif
		if (c == server.exclusive_focus)
			server.exclusive_focus = NULL;
		if (client_surface(c) == server.seat->keyboard_state.focused_surface)
			client_focus(client_focus_top(server.selected_monitor),
						 (FocusOpts){.lift = true});
	} else {

		client_group_detach(c);

		if (!wl_list_empty(&c->link))
			wl_list_remove(&c->link);
		client_set_monitor(c, NULL, 0, true);
		if (!wl_list_empty(&c->flink))
			wl_list_remove(&c->flink);
	}

	if (c->foreign_toplevel) {
		wlr_foreign_toplevel_handle_v1_destroy(c->foreign_toplevel);
		c->foreign_toplevel = NULL;
	}

	if (c->ext_foreign_toplevel) {
		wlr_ext_foreign_toplevel_handle_v1_destroy(c->ext_foreign_toplevel);
		c->ext_foreign_toplevel = NULL;
	}

	if (c->swallowing) {
		client_set_maximize_screen(c->swallowing, c->ismaximizescreen, true);
		client_set_fullscreen(c->swallowing, c->isfullscreen, true);
		c->swallowing->swallowdby = NULL;
		c->swallowing = NULL;
	}

	if (c->swallowdby) {
		c->swallowdby->swallowing = NULL;
		c->swallowdby = NULL;
	}

	if (c->jump_label_node) {
		mango_jump_label_node_destroy(c->jump_label_node);
		c->jump_label_node = NULL;
	}

	client_remove_group_bar(c);
	client_remove_tab_bar(c);

	if (c->dim_node) {
		mango_dim_node_destroy(c->dim_node);
		c->dim_node = NULL;
	}

	if (c->image_capture_scene) {
		wlr_scene_node_destroy(&c->image_capture_scene->tree.node);
		c->image_capture_scene = NULL;
		c->image_capture_tree = NULL;
		c->image_capture_scene_surface = NULL;
		c->image_capture_source = NULL;
	}

	init_client_properties(c);

	if (c->type == XDGShell)
		client_cleanup_wayland_surface_scaling(c);
	wlr_scene_node_destroy(&c->scene->node);
	/* This must run after client_set_monitor() and the generic focus cleanup.
	 */
	workspace_overview_client_unmapped(c, unmapped_mon,
									   wsov_active_workspace_emptied);
	printstatus(IPC_WATCH_ARRANGGE);
	pointer_process_motion(0, NULL, 0, 0, 0, 0);
}

void handle_client_destroy(struct wl_listener *listener, void *data) {
	/* Called when the xdg_toplevel is destroyed. */
	Client *c = wl_container_of(listener, c, destroy);
	client_drag_card_cancel(c);
	wl_list_remove(&c->destroy.link);
	wl_list_remove(&c->set_title.link);
	wl_list_remove(&c->fullscreen.link);
	wl_list_remove(&c->maximize.link);
	wl_list_remove(&c->minimize.link);
#ifdef XWAYLAND
	if (c->type != XDGShell) {
		wl_list_remove(&c->activate.link);
		wl_list_remove(&c->associate.link);
		wl_list_remove(&c->configure.link);
		wl_list_remove(&c->dissociate.link);
		wl_list_remove(&c->set_hints.link);
	} else
#endif
	{
		wl_list_remove(&c->commit.link);
		wl_list_remove(&c->map.link);
		wl_list_remove(&c->unmap.link);
	}
	/*
	 * Decoration listeners are attached to deco->events; wlroots tears down
	 * decorations around the toplevel, so remove the listeners when the
	 * client/toplevel is destroyed.
	 */
	if (c->decoration) {
		wl_list_remove(&c->destroy_decoration.link);
		wl_list_remove(&c->set_decoration_mode.link);
	}
	switcher_remove_client(c);
	workspace_overview_client_removed(c);
	pointer_client_destroyed(c);
	client_tag_states_remove(c);
	free(c);
}

void handle_client_request_fullscreen(struct wl_listener *listener,
									  void *data) {
	Client *c = wl_container_of(listener, c, fullscreen);

	if (!c || c->iskilling || client_is_parked(c))
		return;

	client_move_to_requested_fullscreen_output(c);
	client_set_fullscreen(c, client_wants_fullscreen(c), true);
}

void handle_client_request_maximize(struct wl_listener *listener, void *data) {

	Client *c = wl_container_of(listener, c, maximize);

	if (!c || !c->mon || c->iskilling || c->ignore_maximize ||
		client_is_parked(c))
		return;

	if (!client_is_x11(c) && !c->surface.xdg->initialized) {
		return;
	}

	if (client_request_maximize(c, data)) {
		client_set_maximize_screen(c, 1, true);
	} else {
		client_set_maximize_screen(c, 0, true);
	}
}

void handle_client_request_minimize(struct wl_listener *listener, void *data) {

	Client *c = wl_container_of(listener, c, minimize);

	if (!c || !c->mon || c->iskilling || c->isminimized || client_is_parked(c))
		return;

	if (client_request_minimize(c, data) && !c->ignore_minimize) {
		if (!c->isminimized)
			set_minimized(c);
		client_set_minimized(c, true);
	} else {
		if (c->isminimized)
			unminimize(c);
		client_set_minimized(c, false);
	}
}

void handle_client_set_title(struct wl_listener *listener, void *data) {
	Client *c = wl_container_of(listener, c, set_title);

	if (!c || c->iskilling)
		return;

	const char *title = client_get_title(c);
	client_update_group_bar_title(c);
	client_update_tab_bar_title(c);
	title_message_bar_update_title(c);
	workspace_overview_client_title_changed(c);

	struct wayland_string wayland_title;
	const char *clamped_title = wayland_string_set(&wayland_title, title);
	if (c->foreign_toplevel)
		wlr_foreign_toplevel_handle_v1_set_title(c->foreign_toplevel,
												 clamped_title);
	if (c->ext_foreign_toplevel) {
		wlr_ext_foreign_toplevel_handle_v1_update_state(
			c->ext_foreign_toplevel,
			&(struct wlr_ext_foreign_toplevel_handle_v1_state){
				.title = clamped_title,
				.app_id = c->ext_foreign_toplevel->app_id,
			});
	}
	if (c == client_focus_top(c->mon))
		printstatus(IPC_WATCH_ARRANGGE);
}

void handle_client_activation_request(struct wl_listener *listener,
									  void *data) {
	struct wlr_xdg_activation_v1_request_activate_event *event = data;
	Client *c = NULL;
	toplevel_from_wlr_surface(event->surface, &c, NULL);

	if (!c || !c->foreign_toplevel)
		return;

	if (client_stay_focused_blocks(c)) {
		if (c != client_focus_top(server.selected_monitor)) {
			c->isurgent = 1;
			if (client_surface(c)->mapped)
				client_update_border_color(c);
		}
		return;
	}

	if (config.focus_on_activate && !c->istagsilent &&
		c != server.selected_monitor->sel) {
		if (c->tags & TAG0_MASK) {
			if (is_special_active(c->mon)) {
				client_focus(c, (FocusOpts){.lift = true});
			} else {
				toggle_special_tag_mon(c->mon);
			}
			return;
		}
		client_active(c);
	} else if (c != client_focus_top(server.selected_monitor)) {
		c->isurgent = 1;
		if (client_surface(c)->mapped)
			client_update_border_color(c);
		printstatus(IPC_WATCH_ARRANGGE);
	}
}

void pending_kill_client(Client *c) {
	if (!c || c->iskilling)
		return;
	client_send_close(c);
}

bool client_blur_uses_wallpaper(Client *c) {
	if (!c)
		return false;
	return config.blur_optimized ||
		   blur_layer_on_wallpaper(client_target_layer(c));
}

void client_sync_blur_optimized(Client *c) {
	if (!c || !c->blur)
		return;
	wlr_scene_blur_set_should_only_blur_bottom_layer(
		c->blur, client_blur_uses_wallpaper(c));
}

void iter_xdg_scene_buffers(struct wlr_scene_buffer *buffer, int32_t sx,
							int32_t sy, void *user_data) {
	Client *c = user_data;

	struct wlr_scene_surface *scene_surface =
		wlr_scene_surface_try_from_buffer(buffer);
	if (!scene_surface) {
		return;
	}

	struct wlr_surface *surface = scene_surface->surface;
	/* we dont blur subsurfaces */
	if (wlr_subsurface_try_from_wlr_surface(surface) != NULL)
		return;

	if (config.blur && c && !c->no_blur) {
		client_sync_blur_optimized(c);
	}
}

void scene_buffer_apply_opacity(struct wlr_scene_buffer *buffer, int32_t sx,
								int32_t sy, void *data) {
	wlr_scene_buffer_set_opacity(buffer, *(double *)data);
}

void client_set_opacity(Client *c, double opacity) {
	opacity = CLAMP_FLOAT(opacity, 0.0f, 1.0f);
	wlr_scene_node_for_each_buffer(&c->scene_surface->node,
								   scene_buffer_apply_opacity, &opacity);
}

void client_ensure_constraint(Client *c) {
	if (!c || !client_surface(c) ||
		mango_overview_blocks_client_input_on(c->mon)) {
		return;
	}
	struct wlr_pointer_constraint_v1 *constraint;
	wl_list_for_each(constraint, &server.pointer_constraints->constraints,
					 link) {
		if (constraint->surface == client_surface(c)) {
			pointer_constrain_cursor(constraint);
			break;
		}
	}
}

static void end_xdg_popup_grab(void) {
	if (!server.xdg_shell || !server.seat ||
		wl_list_empty(&server.xdg_shell->popup_grabs))
		return;

	struct wlr_xdg_popup_grab *grab =
		wl_container_of(server.xdg_shell->popup_grabs.next, grab, link);
	if (grab->seat != server.seat)
		return;

	if (server.seat->pointer_state.grab == &grab->pointer_grab)
		wlr_seat_pointer_end_grab(server.seat);
	if (server.seat->keyboard_state.grab == &grab->keyboard_grab)
		wlr_seat_keyboard_end_grab(server.seat);
	if (server.seat->touch_state.grab == &grab->touch_grab)
		wlr_seat_touch_end_grab(server.seat);
}

void client_focus(Client *c, FocusOpts opts) {
	Client *last_focus_client = NULL;
	Monitor *um = NULL;

	struct wlr_surface *old_keyboard_focus_surface =
		server.seat->keyboard_state.focused_surface;

	if (server.session_locked)
		return;

	if (c && c->iskilling)
		return;

	struct wlr_surface *surface = c ? client_surface(c) : NULL;
	if (c && (!surface || !surface->mapped))
		return;

	if (c && c->no_focus)
		return;

	if (client_get_focus_mode(c) == CLIENT_FOCUS_NEVER)
		return;

#ifdef XWAYLAND
	if (opts.sloppy) {
		Client *focused =
			server.selected_monitor ? server.selected_monitor->sel : NULL;
		if (client_is_transient_descendant(focused, c))
			return;
	}

#endif

	if (c && opts.lift) {
		client_raise_group(c);
		client_raise_tab(c);
	}

	if (c && client_surface(c) == old_keyboard_focus_surface &&
		server.selected_monitor && server.selected_monitor->sel) {
		client_ensure_constraint(c);
		return;
	}

	if (server.selected_monitor && server.selected_monitor->sel &&
		server.selected_monitor->sel != c &&
		server.selected_monitor->sel->foreign_toplevel) {
		wlr_foreign_toplevel_handle_v1_set_activated(
			server.selected_monitor->sel->foreign_toplevel, false);
	}

	last_focus_client =
		server.selected_monitor ? server.selected_monitor->sel : NULL;
	struct wlr_surface *focused_surface =
		server.seat->pointer_state.focused_surface;
	Client *focused_client = NULL;
	LayerSurface *focused_layer = NULL;
	toplevel_from_wlr_surface(focused_surface, &focused_client, &focused_layer);
	if ((c && focused_layer) || (!focused_layer && (!c || focused_client != c)))
		end_xdg_popup_grab();

	if (c && !c->iskilling && !client_is_unmanaged(c) && c->mon) {

		set_selected_monitor(c->mon);
		server.selected_monitor->prevsel = server.selected_monitor->sel;
		server.selected_monitor->sel = c;
		c->isfocusing = true;

		tab_sync_focus(c);

		if (last_focus_client && last_focus_client != c)
			client_check_tab_node_visible(last_focus_client);
		client_check_tab_node_visible(c);

		check_keep_idle_inhibit(c);
		check_vrr_enable(c);

		if (last_focus_client && !last_focus_client->iskilling &&
			last_focus_client != c) {
			last_focus_client->isfocusing = false;
			client_set_unfocused_opacity_animation(last_focus_client);
		}

		client_set_focused_opacity_animation(c);

		// decide whether need to re-arrange

		// change focus link position
		wl_list_remove(&c->flink);
		wl_list_insert(&server.focus_stack, &c->flink);

		if (c && server.selected_monitor->prevsel &&
			TAGMATCH(server.selected_monitor->prevsel,
					 server.selected_monitor) &&
			TAGMATCH(c, server.selected_monitor) && !c->isfloating &&
			(is_scroller_layout(server.selected_monitor) ||
			 is_monocle_layout(server.selected_monitor) || c->tab_prev ||
			 c->tab_next)) {
			arrange(server.selected_monitor, false, false);
		}

		// change border color
		c->isurgent = 0;
	}

	// update other monitor focus disappear
	wl_list_for_each(um, &server.monitors, link) {
		if (um->wlr_output->enabled && um != server.selected_monitor &&
			um->sel && !um->sel->iskilling && um->sel->isfocusing) {

			um->sel->isfocusing = false;
			client_set_unfocused_opacity_animation(um->sel);

			if (um->sel->foreign_toplevel) {
				wlr_foreign_toplevel_handle_v1_set_activated(
					um->sel->foreign_toplevel, false);
			}
		}
	}

	if (c && !c->iskilling && c->foreign_toplevel)
		wlr_foreign_toplevel_handle_v1_set_activated(c->foreign_toplevel, true);

	/* Deactivate old client if focus is changing */
	if (old_keyboard_focus_surface &&
		(!c || client_surface(c) != old_keyboard_focus_surface)) {
		/* If an exclusive_focus layer is focused, don't focus or activate
		 * the client, but only update its position in focus_stack to render its
		 * border with focuscolor and focus it after the exclusive_focus
		 * layer is closed. */
		Client *w = NULL;
		LayerSurface *l = NULL;
		int32_t type =
			toplevel_from_wlr_surface(old_keyboard_focus_surface, &w, &l);
		if (type == LayerShell && l->scene->node.enabled &&
			l->layer_surface->current.layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP &&
			l == server.exclusive_focus) {
			return;
		} else if (w && w == server.exclusive_focus && client_wants_focus(w)) {
			return;
			/* Don't deactivate old_keyboard_focus_surface client if the new
			 * one wants focus, as this causes issues with winecfg and
			 * probably other clients */
		} else if (w && !client_is_unmanaged(w) &&
				   (!c || !client_wants_focus(c))) {
			client_activate_surface(old_keyboard_focus_surface, 0);
		}
	}
	printstatus(IPC_WATCH_ARRANGGE);

	if (!c) {

		if (server.selected_monitor && server.selected_monitor->sel &&
			(!VISIBLEON(server.selected_monitor->sel,
						server.selected_monitor) ||
			 server.selected_monitor->sel->iskilling ||
			 !client_surface(server.selected_monitor->sel)->mapped)) {
			server.selected_monitor->sel->isfocusing = false;
			client_set_unfocused_opacity_animation(
				server.selected_monitor->sel);
			server.selected_monitor->sel = NULL;
		}

		// clear text input focus state
		mango_im_relay_set_focus(server.input_method_relay, NULL);
		mango_seat_keyboard_notify_clear_focus(server.seat);
		check_vrr_enable(c);
		if (server.active_constraint) {
			pointer_constrain_cursor(NULL);
		}
		pointer_check_confine_client();
		return;
	}

	/* Change cursor surface */
	pointer_process_motion(0, NULL, 0, 0, 0, 0);

	/* Have a client, so focus its top-level wlr_surface */
	client_notify_enter(client_surface(c), wlr_seat_get_keyboard(server.seat));

	/* Set text input focus after keyboard enter, matching sway. This avoids
	 * clients such as kitty issuing a second enable which clears the cursor
	 * rectangle before the position is updated. */
	mango_im_relay_set_focus(server.input_method_relay, client_surface(c));

	/* Activate the new client */
	client_activate_surface(client_surface(c), 1);

	if (server.active_constraint &&
		server.active_constraint->surface != client_surface(c)) {
		pointer_constrain_cursor(NULL);
	}

	if (!server.active_constraint && !opts.sloppy && config.warpcursor &&
		config.cursor_open_warp && c->is_pending_open_animation) {
		pointer_warp_to_client(c);
	}

	client_ensure_constraint(c);

	pointer_check_confine_client();
}

void client_active(Client *c) {
	uint32_t target;

	if (client_is_unmanaged(c)) {
		client_focus(c, (FocusOpts){.lift = true});
		return;
	}

	if (c->swallowdby)
		return;

	if (!c->mon && !client_group_swap_focus(c))
		return;

	if (c->is_in_scratchpad) {
		bool visible =
			SCRATCHPAD_SHOWN(c) && (c->tags & c->mon->tagset[c->mon->seltags]);
		if (visible) {
			client_focus(c, (FocusOpts){.lift = true});
		} else if (c->isnamedscratchpad) {
			apply_named_scratchpad(c);
		} else {
			switch_scratchpad_client_state(c);
		}
		return;
	}

	if (c->isminimized) {
		c->is_in_scratchpad = 0;
		c->isnamedscratchpad = 0;
		client_update_border_color(c);
		show_hide_client(c);
		arrange(c->mon, true, false);
		return;
	}

	target = get_tags_first_tag(c->tags);
	client_view_on_monitor(&(Arg){.ui = target}, true, c->mon, true);
	client_focus(c, (FocusOpts){.lift = true});
}

void client_view_on_monitor(const Arg *arg, bool want_animation, Monitor *m,
							bool changefocus) {
	uint32_t i, tmptag;

	if (!m || (arg->ui != (~0 & TAGMASK) && m->isoverview)) {
		return;
	}
	if (m->is_ws_overview && arg->ui != UINT32_MAX && (arg->ui & TAG0_MASK))
		return;

	if (arg->ui == 0) {
		return;
	}

	if (arg->ui == UINT32_MAX) {
		if (m->tagset[0] != m->tagset[1]) {
			m->pertag->prevtag = get_tags_first_tag_num(m->tagset[m->seltags]);
			m->seltags ^= 1; /* toggle sel tagset */
			m->pertag->curtag = get_tags_first_tag_num(m->tagset[m->seltags]);
			goto toggleseltags;
		} else {
			return;
		}
	}

	if ((m->tagset[m->seltags] & arg->ui & (TAGMASK | TAG0_MASK)) != 0) {
		want_animation = false;
	}

	m->seltags ^= 1; /* toggle sel tagset */

	if (arg->ui & (TAGMASK | TAG0_MASK)) {
		m->tagset[m->seltags] = arg->ui & (TAGMASK | TAG0_MASK);
		tmptag = m->pertag->curtag;

		if (arg->ui & TAG0_MASK)
			m->pertag->curtag = 0;
		else {
			for (i = 0; !(arg->ui & 1 << i) && i < (uint32_t)config.tag_num &&
						arg->ui != 0;
				 i++)
				;
			m->pertag->curtag = i >= (uint32_t)config.tag_num
									? (uint32_t)config.tag_num
									: i + 1;
		}

		m->pertag->prevtag =
			tmptag == m->pertag->curtag ? m->pertag->prevtag : tmptag;
	} else {
		tmptag = m->pertag->prevtag;
		m->pertag->prevtag = m->pertag->curtag;
		m->pertag->curtag = tmptag;
	}

toggleseltags:

	if (changefocus)
		client_focus(client_focus_top(m), (FocusOpts){.lift = true});
	arrange(m, want_animation, true);
	printstatus(IPC_WATCH_ARRANGGE);
}

void client_switch_view(const Arg *arg, bool want_animation) {
	Monitor *m = NULL;
	if (arg->i) {
		client_view_on_monitor(arg, want_animation, server.selected_monitor,
							   true);
		wl_list_for_each(m, &server.monitors, link) {
			if (!m->wlr_output->enabled || m == server.selected_monitor)
				continue;
			// only arrange, not change monitor focus
			client_view_on_monitor(arg, want_animation, m, false);
		}
	} else {
		client_view_on_monitor(arg, want_animation, server.selected_monitor,
							   true);
	}
}

void tag_client(const Arg *arg, Client *target_client) {
	bool tags_changed = false;
	if (target_client && (arg->ui & (TAGMASK | TAG0_MASK))) {

		uint32_t old_tags = target_client->tags;
		target_client->tags =
			(arg->ui & TAG0_MASK) ? TAG0_MASK : (arg->ui & TAGMASK);
		tags_changed = old_tags != target_client->tags;
		client_reparent_group(target_client);
		if (arg->ui & TAG0_MASK) {
			arrange(target_client->mon, false, false);
		}
		client_switch_view(&(Arg){.ui = arg->ui, .i = arg->i}, true);

	} else {
		client_switch_view(arg, true);
	}

	client_focus(target_client, (FocusOpts){.lift = true});
	if (tags_changed)
		workspace_overview_client_tags_changed(target_client);
	printstatus(IPC_WATCH_ARRANGGE);
}

void show_hide_client(Client *c) {
	uint32_t target = 1;

	if (!c || !c->mon)
		return;

	set_size_per(c->mon, c, false);
	target = get_tags_first_tag(c->oldtags);

	if (!c->is_in_scratchpad) {
		tag_client(&(Arg){.ui = target}, c);
	} else {
		c->tags = c->mon->tagset[c->mon->seltags];
		c->isminimized = 0;
		arrange(c->mon, false, false);
	}
	client_pending_minimized_state(c, 0);
	client_focus(c, (FocusOpts){.lift = true});

	if (c->foreign_toplevel)
		wlr_foreign_toplevel_handle_v1_set_activated(c->foreign_toplevel, true);
}

void client_set_monitor(Client *c, Monitor *m, uint32_t newtags, bool focus) {
	Monitor *oldmon = c->mon;

	if (oldmon == m)
		return;

	if (oldmon && oldmon->sel == c) {
		oldmon->sel = NULL;
	}

	if (oldmon && oldmon->prevsel == c) {
		oldmon->prevsel = NULL;
	}

	c->mon = m;

	/* Scene graph sends surface leave/enter events on move and resize */
	if (oldmon)
		arrange(oldmon, false, false);

	if (client_is_parked(c))
		return;

	if (m) {
		/* Make sure window actually overlaps with the monitor */
		reset_foreign_tolevel(c, oldmon, m);
		resize(c, c->geom, (ResizeOpts){.interact = 0});
		client_reset_mon_tags(c, m, newtags);
		check_match_tag_floating_rule(c, m);
		tag_ratio_state_seed_client(c);
		client_set_floating(c, c->isfloating, false);
		client_set_fullscreen(c, c->isfullscreen,
							  true); /* This will call arrange(c->mon) */
	}

	if (focus) {
		client_focus(c, (FocusOpts){.lift = true});
	}
}

static void client_adapt_geometry_to_monitor(Client *c, Monitor *oldmon) {
	if (!c || !c->mon || !oldmon || oldmon->w.width <= 0 ||
		oldmon->w.height <= 0 || c->mon->w.width <= 0 ||
		c->mon->w.height <= 0) {
		return;
	}

	c->float_geom.width = (int32_t)((int64_t)c->float_geom.width *
									c->mon->w.width / oldmon->w.width);
	c->float_geom.height = (int32_t)((int64_t)c->float_geom.height *
									 c->mon->w.height / oldmon->w.height);
	c->float_geom = client_center_geometry(c, c->mon, c->float_geom, 0, 0);
}

bool client_set_monitor_adapted(Client *c, Monitor *m, uint32_t newtags,
								bool focus) {
	if (!c || !m || !c->mon || c->mon == m) {
		return false;
	}

	Monitor *oldmon = c->mon;
	client_set_monitor(c, m, newtags, focus);
	if (c->mon != m) {
		return false;
	}

	client_update_oldmonname_record(c, m);
	client_adapt_geometry_to_monitor(c, oldmon);
	if (c->isfloating) {
		c->geom = c->float_geom;
	}
	return true;
}

void client_change_mon(Client *c, Monitor *m) {
	client_set_monitor(c, m, c->tags, true);
	if (c->isfloating) {
		c->float_geom = c->geom =
			client_center_geometry(c, c->mon, c->geom, 0, 0);
	}
}

void view_insert_shift_tags(Monitor *m, uint32_t target) {
	Client *c;
	uint32_t map[tag_num_MAX + 1] = {0};
	uint32_t i;

	if (!m || target < 1 || target >= (uint32_t)config.tag_num)
		return;

	if (get_tag_status((uint32_t)config.tag_num, m))
		return;

	for (i = 1; i <= (uint32_t)config.tag_num; i++) {
		if (i < target)
			map[i] = i;
		else if (i < (uint32_t)config.tag_num)
			map[i] = i + 1;
		else
			map[i] = i;
	}

	wl_list_for_each(c, &server.clients, link) {
		if (c->mon != m || c->iskilling)
			continue;
		c->tags = tag_remap_mask(c->tags, map);
	}

	m->tagset[m->seltags] = tag_remap_mask(m->tagset[m->seltags], map);
	m->tagset[m->seltags ^ 1] = tag_remap_mask(m->tagset[m->seltags ^ 1], map);
	m->ovbk_current_tagset = tag_remap_mask(m->ovbk_current_tagset, map);
	m->ovbk_prev_tagset = tag_remap_mask(m->ovbk_prev_tagset, map);

	if (m->pertag->curtag <= (uint32_t)config.tag_num && map[m->pertag->curtag])
		m->pertag->curtag = map[m->pertag->curtag];
	if (m->pertag->prevtag <= (uint32_t)config.tag_num &&
		map[m->pertag->prevtag])
		m->pertag->prevtag = map[m->pertag->prevtag];

	for (i = (uint32_t)config.tag_num - 1; i >= target; i--) {
		tag_gather_move_pertag(m, i + 1, i);
	}
}

static void client_set_floating_internal(Client *c, int32_t floating,
										 bool want_animation, bool rearrange) {

	struct wlr_box target_box;
	c->isfloating = floating;
	bool window_size_outofrange = false;

	if (!c || !c->mon || !client_surface(c)->mapped || c->iskilling)
		return;

	target_box = c->geom;

	if (floating == 1 && c != server.grab_client) {

		if (c->isfullscreen) {
			client_pending_fullscreen_state(c, 0);
			client_notify_fullscreen(c, 0);
		}

		client_pending_maximized_state(c, 0);
		exit_scroller_stack(c);

		// Recomputes the centered coordinates.
		if (!client_is_x11(c) && !c->iscustompos)
			target_box = client_center_geometry(c, c->mon, target_box, 0, 0);
		else
			target_box = c->geom;

		// restore to the memeroy geom
		if (c->float_geom.width > 0 && c->float_geom.height > 0) {
			if (c->mon &&
				c->float_geom.width >= c->mon->w.width - config.gappoh) {
				c->float_geom.width = c->mon->w.width * 0.9;
				window_size_outofrange = true;
			}
			if (c->mon &&
				c->float_geom.height >= c->mon->w.height - config.gappov) {
				c->float_geom.height = c->mon->w.height * 0.9;
				window_size_outofrange = true;
			}
			if (window_size_outofrange) {
				c->float_geom =
					client_center_geometry(c, c->mon, c->float_geom, 0, 0);
			}
			resize(c, c->float_geom, (ResizeOpts){.interact = 0});
		} else {
			resize(c, target_box, (ResizeOpts){.interact = 0});
		}

		c->need_float_size_reduce = 0;
	} else if (c->isfloating && c == server.grab_client) {
		c->need_float_size_reduce = 0;
	} else {
		c->need_float_size_reduce = 1;
		c->is_in_scratchpad = 0;
		c->isnamedscratchpad = 0;
		set_size_per(c->mon, c, false);
	}

	client_reparent_group(c);

	if (!c->force_fakemaximize)
		client_set_maximized(c, false);

	client_sync_tiled_hint(c);

	if (rearrange)
		arrange(c->mon, want_animation, false);

	if (!c->isfloating) {
		c->old_master_inner_per = c->master_inner_per;
		c->old_stack_inner_per = c->stack_inner_per;
	}

	client_update_border_color(c);
	printstatus(IPC_WATCH_ARRANGGE);
}

void client_set_floating(Client *c, int32_t floating, bool want_animation) {
	client_set_floating_internal(c, floating, want_animation, true);
}

void client_set_fullscreen(
	Client *c, int32_t fullscreen,
	bool rearrange) // Uses the custom fullscreen proxy for its own fullscreen.
{

	if (!c || !c->mon || !client_surface(c)->mapped || c->iskilling ||
		c == server.grab_client)
		return;

	if (c->mon->isoverview)
		return;

	c->isfullscreen = fullscreen;

	client_notify_fullscreen(c, fullscreen);
	client_pending_fullscreen_state(c, fullscreen);

	if (fullscreen) {

		if (c->ismaximizescreen && !c->force_fakemaximize) {
			client_set_maximized(c, false);
		}

		client_pending_maximized_state(c, 0);

		exit_scroller_stack(c);
		c->isfakefullscreen = 0;

		c->bw = 0;
		if (!is_scroller_layout(c->mon) || c->isfloating)
			resize(c, c->mon->m, (ResizeOpts){.interact = 1});

	} else {
		c->bw = c->no_border ? 0 : config.borderpx;
		if (c->isfloating)
			client_set_floating_internal(c, 1, false, false);
	}

	client_reparent_group(c);
	if (fullscreen)
		client_raise_group(c);
	check_vrr_enable(c);
	check_keep_idle_inhibit(c);

	if (rearrange)
		arrange(c->mon, false, false);
	workspace_overview_client_stack_changed(c);
}

void client_set_fake_fullscreen(Client *c, int32_t fakefullscreen) {
	c->isfakefullscreen = fakefullscreen;
	if (!c->mon)
		return;

	if (c->isfullscreen)
		client_set_fullscreen(c, 0, true);

	client_notify_fullscreen(c, fakefullscreen);
}

static void maximize_screen_gaps(Client *c, int32_t *gappoh, int32_t *gappov) {
	*gappoh = config.gappoh;
	*gappov = config.gappov;
	if (config.monocle_no_gap && c->mon && !c->mon->isoverview &&
		is_monocle_layout(c->mon)) {
		*gappoh = 0;
		*gappov = 0;
	}
}

void client_set_maximize_screen(Client *c, int32_t maximizescreen,
								bool rearrange) {
	struct wlr_box maximizescreen_box;
	int32_t gappoh, gappov;
	if (!c || !c->mon || !client_surface(c)->mapped || c->iskilling ||
		c == server.grab_client)
		return;

	if (c->mon->isoverview)
		return;

	client_pending_maximized_state(c, maximizescreen);

	if (maximizescreen) {

		if (c->isfullscreen) {
			client_pending_fullscreen_state(c, 0);
			client_notify_fullscreen(c, 0);
		}

		exit_scroller_stack(c);

		maximize_screen_gaps(c, &gappoh, &gappov);

		maximizescreen_box.x = c->mon->w.x + gappoh;
		maximizescreen_box.y = c->mon->w.y + gappov;
		maximizescreen_box.width = c->mon->w.width - 2 * gappoh;
		maximizescreen_box.height = c->mon->w.height - 2 * gappov;

		if (client_wants_group_bar(c)) {
			maximizescreen_box.height -= config.group_bar_height;
			maximizescreen_box.y += config.group_bar_height;
		}

		if (!is_scroller_layout(c->mon) || c->isfloating)
			resize(c, maximizescreen_box, (ResizeOpts){.interact = 0});
	} else {
		c->bw = c->no_border ? 0 : config.borderpx;
		if (c->isfloating)
			client_set_floating_internal(c, 1, false, false);
	}

	client_reparent_group(c);

	if (!c->force_fakemaximize && !c->ismaximizescreen) {
		client_set_maximized(c, false);
	} else if (!c->force_fakemaximize && c->ismaximizescreen) {
		client_set_maximized(c, true);
	}

	if (rearrange)
		arrange(c->mon, false, false);
}

void reset_maximizescreen_size(Client *c) {
	struct wlr_box geom;
	int32_t gappoh, gappov;

	/* Scroller positions maximized clients together with their stack. Resetting
	 * them here would overwrite that geometry before the layout runs. */
	if (!c || !c->mon || is_scroller_layout(c->mon))
		return;

	maximize_screen_gaps(c, &gappoh, &gappov);

	geom.x = c->mon->w.x + gappoh;
	geom.y = c->mon->w.y + gappov;
	geom.width = c->mon->w.width - 2 * gappoh;
	geom.height = c->mon->w.height - 2 * gappov;

	if (client_wants_group_bar(c)) {
		geom.height -= config.group_bar_height;
		geom.y += config.group_bar_height;
	}

	resize(c, geom, (ResizeOpts){.interact = 0});
}

void set_minimized(Client *c) {

	if (!c || !c->mon || c == server.grab_client)
		return;

	if (!c->is_in_scratchpad)
		c->isfloating_before_scratchpad = c->isfloating;

	c->isglobal = 0;

	c->oldtags = c->mon->tagset[c->mon->seltags];
	c->tags = 0;
	client_pending_minimized_state(c, 1);
	c->is_in_scratchpad = 1;
	client_reparent_group(c);

	client_focus(client_focus_top(server.selected_monitor),
				 (FocusOpts){.lift = true});
	arrange(c->mon, false, false);

	if (c->foreign_toplevel)
		wlr_foreign_toplevel_handle_v1_set_activated(c->foreign_toplevel,
													 false);

	wl_list_remove(&c->link); // Removes it from its previous position.
	wl_list_insert(&server.clients, &c->link); // Inserts it at the tail.
}

void unminimize(Client *c) {
	if (!c || !c->mon)
		return;

	if (SCRATCHPAD_SHOWN(c)) {
		client_pending_minimized_state(c, 0);
		c->is_in_scratchpad = 0;
		c->isnamedscratchpad = 0;
		client_reparent_group(c);
		client_update_border_color(c);
		return;
	}

	if (c->isminimized) {
		set_size_per(c->mon, c, false);
		c->tags = c->mon->tagset[c->mon->seltags];
		c->is_in_scratchpad = 0;
		c->isnamedscratchpad = 0;
		client_pending_minimized_state(c, 0);
		client_reparent_group(c);
		client_update_border_color(c);
		arrange(c->mon, false, false);
		client_focus(c, (FocusOpts){.lift = true});
		if (c->foreign_toplevel)
			wlr_foreign_toplevel_handle_v1_set_activated(c->foreign_toplevel,
														 true);
		return;
	}
}

void exit_scroller_stack(Client *c) {
	if (!c || !c->mon)
		return;

	uint32_t tag = get_client_tag_idx(c);
	struct TagScrollerState *st = c->mon->pertag->scroller_state[tag];
	if (st) {
		struct ScrollerStackNode *n = find_scroller_node(st, c);
		if (n) {
			c->scroller_proportion = n->scroller_proportion;
			c->scroller_proportion_single = n->scroller_proportion_single;
			c->scroller_stack_proportion = n->scroller_stack_weight;
			scroller_node_remove(st, n);
			return;
		}
	}
}

void clear_visible_fullscreen_and_maximize_screen_state(Monitor *m) {
	Client *fc = NULL;
	wl_list_for_each(fc, &server.clients, link) {
		if (fc && VISIBLEON(fc, m) && ISFULLSCREEN(fc)) {
			clear_fullscreen_and_maximize_screen_state(fc);
		}
	}
}

void clear_fullscreen_and_maximize_screen_state(Client *c) {
	uint32_t id = c->mon->pertag->ltidxs[get_client_tag_idx(c)]->id;

	if (!c->isfloating && (id == SCROLLER || id == VERTICAL_SCROLLER)) {
		return;
	}

	if (c->isfullscreen) {
		client_set_fullscreen(c, false, false);
	}

	if (c->ismaximizescreen) {
		client_set_maximize_screen(c, 0, false);
	}
}

void client_pending_fullscreen_state(Client *c, int32_t isfullscreen) {
	c->isfullscreen = isfullscreen;

	if (c->foreign_toplevel && !c->iskilling)
		wlr_foreign_toplevel_handle_v1_set_fullscreen(c->foreign_toplevel,
													  isfullscreen);
}

void client_pending_maximized_state(Client *c, int32_t ismaximized) {
	c->ismaximizescreen = ismaximized;
	if (c->foreign_toplevel && !c->iskilling)
		wlr_foreign_toplevel_handle_v1_set_maximized(c->foreign_toplevel,
													 ismaximized);
}

void client_pending_minimized_state(Client *c, int32_t isminimized) {
	c->isminimized = isminimized;
	if (c->foreign_toplevel && !c->iskilling)
		wlr_foreign_toplevel_handle_v1_set_minimized(c->foreign_toplevel,
													 isminimized);
}

void show_scratchpad(Client *c) {
	if (c->isfullscreen || c->ismaximizescreen) {
		client_pending_fullscreen_state(c, 0);
		client_pending_maximized_state(c, 0);
		c->bw = c->no_border ? 0 : config.borderpx;
	}

	if (!c->isfloating) {
		client_set_floating(c, 1, false);
	}

	if (!c->iscustomsize) {
		bool force_width = config.scratchpad_width_ratio > 0.0f;
		bool force_height = config.scratchpad_height_ratio > 0.0f;

		if (force_width || force_height) {
			if (force_width)
				c->geom.width = c->mon->w.width * config.scratchpad_width_ratio;
			if (force_height)
				c->geom.height =
					c->mon->w.height * config.scratchpad_height_ratio;
			// Recomputes the centered coordinates.
			c->float_geom = c->geom = c->animainit_geom = c->animation.current =
				client_center_geometry(c, c->mon, c->geom, 0, 0);
			c->iscustomsize = 1;
			resize(c, c->geom, (ResizeOpts){.interact = 0});
		}
	}

	client_reparent_group(c);
	c->oldtags = c->mon->tagset[c->mon->seltags];
	wl_list_safe_reinsert_next(&server.clients, &c->link);
	show_hide_client(c);
	client_update_border_color(c);
}

bool switch_scratchpad_client_state(Client *c) {
	if (!c || !c->mon)
		return false;

	if (config.scratchpad_cross_monitor && server.selected_monitor &&
		c->mon != server.selected_monitor && c->is_in_scratchpad) {
		// Saves the original monitor for size computation.
		Monitor *oldmon = c->mon;
		c->scratchpad_switching_mon = true;
		c->mon = server.selected_monitor;
		reset_foreign_tolevel(c, oldmon, c->mon);
		client_update_oldmonname_record(c, server.selected_monitor);

		client_adapt_geometry_to_monitor(c, oldmon);

		// Only a visible scratchpad needs focus and returns true.
		if (SCRATCHPAD_SHOWN(c)) {
			c->tags = get_tags_first_tag(
				server.selected_monitor
					->tagset[server.selected_monitor->seltags]);
			resize(c, c->float_geom, (ResizeOpts){.interact = 0});
			arrange(server.selected_monitor, false, false);
			client_focus(c, (FocusOpts){.lift = true});
			c->scratchpad_switching_mon = false;
			return true;
		} else {
			resize(c, c->float_geom, (ResizeOpts){.interact = 0});
			c->scratchpad_switching_mon = false;
		}
	}

	// visible on this tag -> hide
	if (SCRATCHPAD_SHOWN(c) && (c->mon->tagset[c->mon->seltags] & c->tags)) {
		set_minimized(c);
		return true;
	} else if (c->is_in_scratchpad) {
		// not visible on this tag: move the scratchpad here and show it
		c->tags = c->mon->tagset[c->mon->seltags];
		c->oldtags = c->tags;
		c->scratchpad_tagin = true; // apply the scratchpad tagin animation
		if (SCRATCHPAD_SHOWN(c)) {
			arrange(c->mon, false, false);
			client_focus(c, (FocusOpts){.lift = true});
		} else {
			show_scratchpad(c);
		}
		return true;
	}

	return false;
}

void apply_named_scratchpad(Client *target_client) {
	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {

		if (!config.scratchpad_cross_monitor &&
			c->mon != server.selected_monitor) {
			continue;
		}

		if (config.single_scratchpad && SCRATCHPAD_SHOWN(c) &&
			c != target_client) {
			set_minimized(c);
		}
	}

	if (!target_client->is_in_scratchpad) {
		set_minimized(target_client);
		switch_scratchpad_client_state(target_client);
	} else
		switch_scratchpad_client_state(target_client);
}

void client_update_border_color(Client *c) {
	if (!c || !c->mon)
		return;

	float *border_color = get_border_color(c);
	float *dim_color = get_dim_color(c);
	memcpy(c->opacity_animation.target_border_color, border_color,
		   sizeof(c->opacity_animation.target_border_color));
	memcpy(c->opacity_animation.target_dim_color, dim_color,
		   sizeof(c->opacity_animation.target_dim_color));
	client_set_state_colors(c, border_color, dim_color);
}

void client_add_dim_node(Client *c) {
	c->dim_node =
		mango_dim_node_create(c->scene_surface, config.dim_unfocused_color);
	if (!c->dim_node) {
		return;
	}

	mango_dim_node_set_enabled(c->dim_node, false);
}

void client_exchange(Client *c1, Client *c2) {
	if (c1 == NULL || c2 == NULL ||
		(!config.exchange_cross_monitor && c1->mon != c2->mon)) {
		return;
	}

	Monitor *m1 = c1->mon;
	Monitor *m2 = c2->mon;
	const Layout *layout1 = m1->pertag->ltidxs[get_client_tag_idx(c1)];
	const Layout *layout2 = m2->pertag->ltidxs[get_client_tag_idx(c2)];

	if (layout1->id == SCROLLER || layout2->id == SCROLLER ||
		layout1->id == VERTICAL_SCROLLER || layout2->id == VERTICAL_SCROLLER) {
		exchange_two_scroller_clients(c1, c2);
		return;
	}

	if (layout1->id == DWINDLE && layout2->id == DWINDLE) {
		dwindle_swap_clients(c1, c2);
		return;
	}

	client_swap_layout_properties(c1, c2);

	wl_list_swap(&c1->link, &c2->link);

	if (m1 != m2) {
		client_swap_monitors_and_tags(c1, c2);
	}

	finish_exchange_arrange_and_focus(c1, c2, m1, m2);
}

bool client_is_parked(Client *c) { return c && wl_list_empty(&c->link); }

static void client_unlink(Client *c) {
	if (!c || client_is_parked(c))
		return;
	wl_list_remove(&c->link);
	wl_list_init(&c->link);
	wl_list_remove(&c->flink);
	wl_list_init(&c->flink);
}

void client_park(Client *c) {
	client_unlink(c);
	if (!c)
		return;
	c->animation.running = false;
	c->mon = NULL;
}

void client_unpark(Client *c, Client *anchor) {
	if (!c)
		return;

	if (anchor && !client_is_parked(anchor)) {
		wl_list_safe_reinsert_next(&anchor->link, &c->link);
		wl_list_safe_reinsert_prev(&anchor->flink, &c->flink);
	} else if (client_is_parked(c)) {
		wl_list_insert(server.clients.prev, &c->link);
		wl_list_insert(&server.focus_stack, &c->flink);
	}
}

void client_replace(Client *c, Client *w, bool is_group_change_member,
					bool is_swallow) {
	workspace_overview_client_replaced(w, c);
	pointer_client_replaced(w, c);

	c->bw = w->bw;
	c->isfloating = w->isfloating;
	c->isurgent = w->isurgent;
	c->is_in_scratchpad = w->is_in_scratchpad;
	c->isfloating_before_scratchpad = w->isfloating_before_scratchpad;
	c->tags = w->tags;
	c->geom = w->geom;
	c->float_geom = w->float_geom;
	c->stack_inner_per = w->stack_inner_per;
	c->master_inner_per = w->master_inner_per;
	c->stack_size_weight = w->stack_size_weight;
	c->master_size_weight = w->master_size_weight;
	c->master_mfact_per = w->master_mfact_per;
	c->grid_col_per = w->grid_col_per;
	c->grid_row_per = w->grid_row_per;
	c->grid_col_idx = w->grid_col_idx;
	c->grid_row_idx = w->grid_row_idx;
	c->scroller_proportion = w->scroller_proportion;
	c->isglobal = w->isglobal;
	c->isoverlay = w->isoverlay;
	c->overview_backup_geom = w->overview_backup_geom;
	c->animation.current = w->animation.current;
	c->scroller_stack_proportion = w->scroller_stack_proportion;
	c->drag_to_tile = w->drag_to_tile;
	c->drag_tile_float_backup_geom = w->drag_tile_float_backup_geom;
	c->drag_state_saved = w->drag_state_saved;
	c->drag_was_fullscreen = w->drag_was_fullscreen;
	c->drag_was_maximizescreen = w->drag_was_maximizescreen;
	client_tag_states_replace(w, c);

	if (is_swallow || !is_group_change_member) {
		client_group_replace(w, c);
	}

	client_unpark(c, w);
	mango_bar_decoration_set_focus(c->group_bar,
								   server.selected_monitor &&
									   c == server.selected_monitor->sel);

	/* If the old window is in overview, destroy its card tree. */
	overview_destroy_card(w);
	if (w->overview_scene_surface) {
		w->overview_scene_surface = NULL;
	}

	if (c->mon && c->mon->isoverview) {
		overview_backup_surface(c);
	}

	if (w->group_bar && !is_group_change_member) {
		wlr_scene_node_set_enabled(&w->group_bar->scene->node, false);
	}

	wlr_scene_node_set_enabled(&w->jump_label_node->scene->node, false);

	c->tag_visible = w->tag_visible;
	c->wsov_hidden = w->wsov_hidden;
	w->tag_visible = false;
	client_update_visibility(w);
	client_update_visibility(c);

	if (w->foreign_toplevel) {
		wlr_foreign_toplevel_handle_v1_output_leave(w->foreign_toplevel,
													w->mon->wlr_output);
		wlr_foreign_toplevel_handle_v1_destroy(w->foreign_toplevel);
		w->foreign_toplevel = NULL;
	}

	if (!c->foreign_toplevel && c->mon)
		add_foreign_toplevel(c);
	else if (c->foreign_toplevel && c->mon) {
		wlr_foreign_toplevel_handle_v1_output_enter(c->foreign_toplevel,
													c->mon->wlr_output);
	}

	client_pending_fullscreen_state(c, w->isfullscreen);
	client_pending_maximized_state(c, w->ismaximizescreen);
	client_pending_minimized_state(c, w->isminimized);

	if (w->iskilling)
		client_unlink(w);
	else
		client_park(w);
}

static int32_t monitor_move_direction(const Monitor *from, const Monitor *to) {
	if (!from || !to || from == to)
		return UNDIR;

	int64_t dx = ((int64_t)to->m.x + to->m.width / 2) -
				 ((int64_t)from->m.x + from->m.width / 2);
	int64_t dy = ((int64_t)to->m.y + to->m.height / 2) -
				 ((int64_t)from->m.y + from->m.height / 2);
	int64_t adx = dx < 0 ? -dx : dx;
	int64_t ady = dy < 0 ? -dy : dy;

	if (!adx && !ady)
		return UNDIR;
	if (adx >= ady)
		return dx > 0 ? RIGHT : LEFT;
	return dy > 0 ? DOWN : UP;
}

static void client_reassign_monitor(Client *c, Monitor *m) {
	Monitor *old_mon = c->mon;

	if (!old_mon || !m || old_mon == m)
		return;

	if (old_mon->sel == c)
		old_mon->sel = NULL;
	if (old_mon->prevsel == c)
		old_mon->prevsel = NULL;

	c->mon = m;
	if (!VISIBLEON(c, m))
		client_reset_mon_tags(c, m, 0);
	tag_ratio_state_seed_client(c);
	m->sel = c;
	set_selected_monitor(m);
}

bool client_jump_to_monitor(Client *c, Monitor *m, int32_t dir) {
	if (!c || !c->mon || !m || c->mon == m)
		return false;
	if (!config.exchange_cross_monitor ||
		monitor_move_direction(c->mon, m) != dir)
		return false;

	Monitor *old_mon = c->mon;
	client_reassign_monitor(c, m);

	arrange(old_mon, false, false);
	arrange(m, false, false);
	return true;
}

void client_move_to_monitor(Client *c, Client *target, int32_t dir) {
	if (!c || !c->mon || !target || !target->mon || c == target)
		return;

	Monitor *src_mon = c->mon;
	Monitor *dst_mon = target->mon;

	if (src_mon == dst_mon || !config.exchange_cross_monitor ||
		monitor_move_direction(src_mon, dst_mon) != dir)
		return;

	const Layout *layout = dst_mon->pertag->ltidxs[get_mon_curtag(dst_mon)];

	if (layout->id == DWINDLE) {
		dwindle_move_next_to(c, target, config.dwindle_split_ratio, dir);
		return;
	}

	bool insert_before = (dir == RIGHT || dir == UP);

	client_reassign_monitor(c, dst_mon);

	if (layout->id == SCROLLER || layout->id == VERTICAL_SCROLLER) {
		bool along_axis = (layout->id == VERTICAL_SCROLLER)
							  ? (dir == UP || dir == DOWN)
							  : (dir == LEFT || dir == RIGHT);
		if (!along_axis) {
			scroller_insert_stack(c, target, insert_before);
		} else if (insert_before) {
			Client *head = scroll_get_stack_head_client(target);
			wl_list_safe_reinsert_prev(&head->link, &c->link);
		} else {
			Client *tail = scroll_get_stack_tail_client(target);
			wl_list_safe_reinsert_next(&tail->link, &c->link);
		}
	} else if (insert_before) {
		wl_list_safe_reinsert_prev(&target->link, &c->link);
	} else {
		wl_list_safe_reinsert_next(&target->link, &c->link);
	}

	arrange(src_mon, false, false);
	arrange(dst_mon, false, false);
}

void client_update_oldmonname_record(Client *c, Monitor *m) {
	if (!c || c->iskilling || !client_surface(c)->mapped)
		return;
	memset(c->oldmonname, 0, sizeof(c->oldmonname));
	strncpy(c->oldmonname, m->wlr_output->name, sizeof(c->oldmonname) - 1);
	c->oldmonname[sizeof(c->oldmonname) - 1] = '\0';
}

void client_set_bounds(Client *c, struct wlr_box *bbox) {
	/* set minimum possible */
	c->geom.width = MANGO_MAX(1 + 2 * (int32_t)c->bw, c->geom.width);
	c->geom.height = MANGO_MAX(1 + 2 * (int32_t)c->bw, c->geom.height);

	if (c->geom.x >= bbox->x + bbox->width)
		c->geom.x = bbox->x + bbox->width - c->geom.width;
	if (c->geom.y >= bbox->y + bbox->height)
		c->geom.y = bbox->y + bbox->height - c->geom.height;
	if (c->geom.x + c->geom.width <= bbox->x)
		c->geom.x = bbox->x;
	if (c->geom.y + c->geom.height <= bbox->y)
		c->geom.y = bbox->y;
}

void client_swap_layout_properties(Client *c1, Client *c2) {
	// grid property swap
	double grid_col_per = c1->grid_col_per;
	double grid_row_per = c1->grid_row_per;
	int32_t grid_col_idx = c1->grid_col_idx;
	int32_t grid_row_idx = c1->grid_row_idx;

	c1->grid_col_per = c2->grid_col_per;
	c1->grid_row_per = c2->grid_row_per;
	c1->grid_col_idx = c2->grid_col_idx;
	c1->grid_row_idx = c2->grid_row_idx;

	c2->grid_col_per = grid_col_per;
	c2->grid_row_per = grid_row_per;
	c2->grid_col_idx = grid_col_idx;
	c2->grid_row_idx = grid_row_idx;

	// master / stack property swap
	double master_inner_per = c1->master_inner_per;
	double master_mfact_per = c1->master_mfact_per;
	double stack_inner_per = c1->stack_inner_per;
	double master_size_weight = c1->master_size_weight;
	double stack_size_weight = c1->stack_size_weight;

	c1->master_inner_per = c2->master_inner_per;
	c1->master_mfact_per = c2->master_mfact_per;
	c1->stack_inner_per = c2->stack_inner_per;
	c1->master_size_weight = c2->master_size_weight;
	c1->stack_size_weight = c2->stack_size_weight;

	c2->master_inner_per = master_inner_per;
	c2->master_mfact_per = master_mfact_per;
	c2->stack_inner_per = stack_inner_per;
	c2->master_size_weight = master_size_weight;
	c2->stack_size_weight = stack_size_weight;
}

void client_swap_monitors_and_tags(Client *c1, Client *c2) {
	Monitor *tmp_mon = c2->mon;
	uint32_t tmp_tags = c2->tags;
	c2->mon = c1->mon;
	c1->mon = tmp_mon;
	c2->tags = c1->tags;
	c1->tags = tmp_tags;
	tag_ratio_state_seed_client(c1);
	tag_ratio_state_seed_client(c2);
}

void finish_exchange_arrange_and_focus(Client *c1, Client *c2, Monitor *m1,
									   Monitor *m2) {
	if (m1 != m2) {
		arrange(c1->mon, false, false);
		arrange(c2->mon, false, false);
	} else {
		arrange(c1->mon, false, false);
	}

	wl_list_safe_reinsert_next(&c1->flink, &c2->flink);

	if (config.warpcursor)
		pointer_warp_to_client(c1);
}

void client_tile_resize(Client *c, struct wlr_box geo, int32_t interact) {
	if (!ISFAKETILED(c) || !c->mon)
		return;

	if (!c->mon->isoverview && !c->isfullscreen && client_wants_group_bar(c)) {
		geo.y = geo.y + config.group_bar_height;
		geo.height -= config.group_bar_height;
	}

	if (!c->mon->isoverview && !c->isfullscreen && config.tab_bar_height > 0 &&
		(c->tab_prev || c->tab_next)) {
		geo.y = geo.y + (int32_t)config.tab_bar_height;
		geo.height -= (int32_t)config.tab_bar_height;
	}

	if ((!c->isfullscreen && !c->ismaximizescreen) ||
		is_scroller_layout(c->mon)) {
		resize(c, geo, (ResizeOpts){.interact = interact});
	}
}

uint32_t generate_client_id(void) { return ++server.next_client_id; }

bool client_gesture_driven(const Client *c) {
	return server.gesture_drive_active && c &&
		   c->mon == server.gesture_drive_mon;
}

/* Single place judging whether a window's nodes should be enabled.
 * Each flag below is owned by the mechanism that sets it; this only reads. */
bool client_should_visible(Client *c) {
	if (!c || !c->scene)
		return false;

	if (c->wsov_hidden)
		return false;

	if (c->drag_card_tree)
		return false;

	if (c->snapshot_temp_visible)
		return true;

	if (c->isminimized && !c->animation.tagouting)
		return false;

	if (c->is_clip_to_hide)
		return false;

	if (c->ov_card_tree)
		return true;

	if (c->mon && c->mon->isoverview && c->overview_scene_surface)
		return true;

	if (c->is_tab_hidden)
		return false;

	if (c->iskilling)
		return false;

	if (c->animation.tagouting)
		return true;

	if (client_gesture_driven(c) &&
		(c->animation.tagining || c->animation.tagouting))
		return true;

	return c->tag_visible;
}

/*
 * Mark the window's own scene tree as pointer-transparent while it animates
 * out on a tag change. The group bar and tab bar are chain-wide strips built
 * from separate scene trees, so they are handled by their own chain helpers
 * instead of being flagged one member at a time.
 */
static void client_update_input_penetration(Client *c) {
	mango_scene_node_set_ignore_hit(&c->scene->node, c->animation.tagouting);
	tab_update_input_penetration(c);
}

void client_update_visibility(Client *c) {
	if (!c || !c->scene)
		return;

	if (c->wsov_hidden && c->mon && !c->mon->is_ws_overview &&
		!workspace_overview_is_closing_on(c->mon))
		c->wsov_hidden = false;

	client_update_input_penetration(c);

	bool show = client_should_visible(c);

	if (c->scene->node.enabled != show)
		wlr_scene_node_set_enabled(&c->scene->node, show);

	bool surface_show =
		!c->is_surface_hidden && !c->ov_card_tree && !c->overview_scene_surface;

	if (c->scene_surface && c->scene_surface->node.enabled != surface_show)
		wlr_scene_node_set_enabled(&c->scene_surface->node, surface_show);
}

void client_pending_force_kill(Client *c) {
	if (!c)
		return;
	kill(c->pid, SIGKILL);
}

void client_add_jump_label_node(Client *c) {
	c->jump_label_node =
		mango_jump_label_node_create(c->scene, config.jumplabeldata);
	if (!c->jump_label_node)
		return;
	/* In overview, labels must be displayed above the card tree. */
	if (c->ov_card_tree)
		wlr_scene_node_raise_to_top(&c->jump_label_node->scene->node);
	else
		wlr_scene_node_lower_to_bottom(&c->jump_label_node->scene->node);
	wlr_scene_node_set_enabled(&c->jump_label_node->scene->node, false);
}

// scene layer a client belongs to; only clients actually tagged with tag 0
// belong to the special layers
uint32_t client_target_layer(Client *c) {
	bool special_overlay = (c->tags & TAG0_MASK);

	if (c->isoverlay)
		return special_overlay ? LyrSpecialOverlay : LyrOverlay;

	if (config.float_full_to_top) {
		if (special_overlay)
			return c->isfloating || c->isfullscreen ? LyrTop
				   : c->ismaximizescreen			? LyrSpecialMaximize
													: LyrSpecialTile;

		if (is_special_active(c->mon))
			return c->isfullscreen		 ? LyrFullscreen
				   : c->isfloating		 ? LyrFloat
				   : c->ismaximizescreen ? LyrMaximize
										 : LyrTile;

		return c->isfloating || c->isfullscreen ? LyrTop
			   : c->ismaximizescreen			? LyrMaximize
												: LyrTile;
	}

	if (special_overlay)
		return c->isfullscreen		 ? LyrSpecialFullscreen
			   : c->isfloating		 ? LyrSpecialFloat
			   : c->ismaximizescreen ? LyrSpecialMaximize
									 : LyrSpecialTile;

	return c->isfullscreen		 ? LyrFullscreen
		   : c->isfloating		 ? LyrFloat
		   : c->ismaximizescreen ? LyrMaximize
								 : LyrTile;
}

// sync client scene to its target layer
void client_sync_layer(Client *c) {
	if (!c || !c->scene || !c->mon)
		return;
	client_update_input_penetration(c);
	if (c->scene->node.parent != server.layers[client_target_layer(c)])
		client_reparent_group(c);
	client_sync_blur_optimized(c);
}

bool client_wants_group_bar(Client *c) {
	if (!c)
		return false;
	if (client_is_group_member(c))
		return true;
	return config.always_show_group_bar;
}

void client_add_group_bar(Client *c) {

	if (config.group_bar_height <= 0) {
		return;
	}

	uint32_t layer = client_target_layer(c);

	c->group_bar = mango_bar_decoration_create(
		c, GroupBar, false, server.layers[layer], config.groupbardata, 0, 0);
	if (!c->group_bar)
		return;
	wlr_scene_node_lower_to_bottom(&c->group_bar->scene->node);
	wlr_scene_node_set_enabled(&c->group_bar->scene->node, false);
	mango_bar_decoration_set_close_color(c->group_bar,
										 config.group_bar_button_color);
	client_update_group_bar_title(c);
}

void client_update_group_bar_title(Client *c) {
	if (!c || !c->group_bar)
		return;
	mango_bar_decoration_update(c->group_bar, client_get_title(c),
								c->mon ? c->mon->wlr_output->scale
								: server.selected_monitor
									? server.selected_monitor->wlr_output->scale
									: 1.0f);
}

void client_set_group_bar_config(Client *c) {
	if (!c || !c->group_bar)
		return;
	mango_bar_decoration_apply_config(c->group_bar, &config.groupbardata);
	mango_bar_decoration_set_close_color(c->group_bar,
										 config.group_bar_button_color);
}

void client_remove_group_bar(Client *c) {
	if (!c || !c->group_bar)
		return;
	if (server.group_bar_hover == c->group_bar)
		server.group_bar_hover = NULL;
	if (server.group_bar_drag_client == c) {
		server.group_bar_drag_client = NULL;
		server.group_bar_drag_pending = false;
	}
	mango_bar_decoration_destroy(c->group_bar);
	c->group_bar = NULL;
}

bool client_group_swap_focus(Client *c) {
	if (!client_is_group_member(c) || c->is_group_focus)
		return false;

	Client *head = client_group_head(c);
	Client *cur_focusing = client_group_focused(head);

	if (!cur_focusing || !cur_focusing->mon)
		return false;

	if (cur_focusing->mon->isoverview)
		return false;

	cur_focusing->is_group_focus = false;
	c->mon = cur_focusing->mon;
	client_replace(c, cur_focusing, true, false);
	mango_bar_decoration_set_focus(cur_focusing->group_bar, false);

	c->is_group_focus = true;
	mango_bar_decoration_set_focus(c->group_bar, true);

	client_reparent_group(c);

	return true;
}

void client_focus_group_member(Client *c) {
	if (!client_group_swap_focus(c))
		return;

	client_focus(c, (FocusOpts){.lift = true});

	arrange(c->mon, false, false);
}

void client_check_tab_node_visible(Client *c) {

	if (!c || !c->mon)
		return;

	Client *cur = client_group_head(c);
	while (cur) {
		bool show = !c->mon->isoverview && cur->group_bar &&
					client_wants_group_bar(cur) && TAGMATCH(c, c->mon) &&
					ISNORMAL(c) && !c->isfullscreen;
		if (!cur->group_bar) {
			cur = cur->group_next;
			continue;
		}
		bool focused =
			server.selected_monitor && cur == server.selected_monitor->sel;
		bool show_close = show && config.group_bar_close_button_enable;
		/* The strip is drawn from one bar node per member; keep the whole
		 * group in sync so a hidden member cannot leave a clickable
		 * segment behind. */
		wlr_scene_node_set_enabled(&cur->group_bar->scene->node, show);
		mango_scene_node_set_ignore_hit(&cur->group_bar->scene->node, !show);
		mango_bar_decoration_set_focus(cur->group_bar, show && focused);
		mango_bar_decoration_set_close(cur->group_bar, show_close,
									   config.group_bar_button_size,
									   config.group_bar_button_margin);
		cur = cur->group_next;
	}
}

static void client_raise_transient_children(Client *c) {
	if (!c || !c->scene || !c->scene->node.parent)
		return;

#ifdef XWAYLAND
	if (client_is_x11(c)) {
		struct wlr_xwayland_surface *surface;
		wl_list_for_each_reverse(surface, &c->surface.xwayland->children,
								 parent_link) {
			Client *child = surface->data;
			if (!child || !child->scene ||
				child->scene->node.parent != c->scene->node.parent ||
				client_get_parent(child) != c)
				continue;

			struct wlr_surface *child_surface = client_surface(child);
			if (child_surface && child_surface->mapped) {
				if (child->group_bar)
					wlr_scene_node_raise_to_top(&child->group_bar->scene->node);
				wlr_scene_node_raise_to_top(&child->scene->node);
				client_raise_transient_children(child);
			}
		}
		return;
	}
#endif

	struct wlr_xdg_surface *xdg_surface;
	wl_list_for_each_reverse(xdg_surface, &c->surface.xdg->client->surfaces,
							 link) {
		if (xdg_surface->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL)
			continue;

		Client *child = xdg_surface->data;
		if (!child || !child->scene ||
			child->scene->node.parent != c->scene->node.parent ||
			client_get_parent(child) != c)
			continue;

		struct wlr_surface *surface = client_surface(child);
		if (surface && surface->mapped) {
			if (child->group_bar)
				wlr_scene_node_raise_to_top(&child->group_bar->scene->node);
			wlr_scene_node_raise_to_top(&child->scene->node);
			client_raise_transient_children(child);
		}
	}
}

void client_raise_group(Client *c) {
	if (!c || !c->mon)
		return;

	Client *cur = client_group_head(c);
	while (cur) {
		if (cur->group_bar) {
			wlr_scene_node_raise_to_top(&cur->group_bar->scene->node);
		}
		wlr_scene_node_raise_to_top(&cur->scene->node);
		cur = cur->group_next;
	}

	client_raise_transient_children(c);
}

void client_reparent_group(Client *c) {
	if (!c || !c->mon)
		return;

	int32_t layer = client_target_layer(c);

	Client *cur = client_group_head(c);
	while (cur) {
		if (cur->group_bar) {
			wlr_scene_node_reparent(&cur->group_bar->scene->node,
									server.layers[layer]);
		}
		wlr_scene_node_reparent(&cur->scene->node, server.layers[layer]);
		client_sync_blur_optimized(cur);
		cur = cur->group_next;
	}

	if (c->tab_prev || c->tab_next) {
		client_reparent_tab(c);
	}
}

void client_handle_decorate_click(MangoBarDecoration *bar) {

	if (!bar || !bar->node_data)
		return;

	Client *c = bar->node_data;
	if (bar->is_tab)
		tab_focus_member(c);
	else if (!client_is_group_member(c))
		client_focus(c, (FocusOpts){.lift = true});
	else
		client_focus_group_member(c);
}

void client_set_group_mon(Client *c, Monitor *m) {
	Client *cur = client_group_head(c);
	while (cur) {
		if (!client_is_parked(cur))
			client_change_mon(cur, m);
		cur = cur->group_next;
	}
}

void client_set_group_config(Client *c) {
	Client *cur = client_group_head(c);
	while (cur) {
		mango_jump_label_node_apply_config(cur->jump_label_node,
										   &config.jumplabeldata);
		client_set_drop_area_color(cur);
		wlr_scene_rect_set_color(cur->splitindicator[0], config.splitcolor);
		wlr_scene_rect_set_color(cur->splitindicator[1], config.splitcolor);
		client_set_group_bar_config(cur);
		cur = cur->group_next;
	}
}

Client *client_chain_head(Client *c, size_t prev_off) {
	if (!c)
		return NULL;
	Client *head = c;
	for (;;) {
		Client *prev = *(Client **)((char *)head + prev_off);
		if (!prev)
			break;
		head = prev;
	}
	return head;
}

Client *client_group_head(Client *c) {
	return client_chain_head(c, CLIENT_GROUP_PREV_OFF);
}

bool client_is_group_member(const Client *c) {
	return c && (c->group_prev || c->group_next);
}

Client *client_group_focused(Client *c) {
	for (Client *it = c; it; it = it->group_next)
		if (it->is_group_focus)
			return it;
	return NULL;
}

Client *client_group_active(Client *c) {
	if (!c)
		return NULL;
	for (Client *it = client_group_head(c); it; it = it->group_next)
		if (it->mon)
			return it;
	return NULL;
}

void client_chain_unlink(Client *c, size_t prev_off, size_t next_off) {
	if (!c)
		return;
	Client *prev = *(Client **)((char *)c + prev_off);
	Client *next = *(Client **)((char *)c + next_off);
	if (prev)
		*(Client **)((char *)prev + next_off) = next;
	if (next)
		*(Client **)((char *)next + prev_off) = prev;
	*(Client **)((char *)c + prev_off) = NULL;
	*(Client **)((char *)c + next_off) = NULL;
}

static void client_group_mark_dirty(Client *c) {
	for (Client *it = client_group_head(c); it; it = it->group_next)
		it->need_output_flush = true;
}

void client_group_detach(Client *c) {
	if (!c)
		return;

	Client *anchor = c->group_prev ? c->group_prev : c->group_next;

	client_chain_unlink(c, CLIENT_GROUP_PREV_OFF, CLIENT_GROUP_NEXT_OFF);
	c->is_group_focus = false;
	client_group_mark_dirty(anchor);
}

void client_group_replace(Client *old, Client *new) {
	client_group_detach(new);

	new->group_prev = old->group_prev;
	new->group_next = old->group_next;
	if (old->group_prev)
		old->group_prev->group_next = new;
	if (old->group_next)
		old->group_next->group_prev = new;
	old->group_prev = NULL;
	old->group_next = NULL;

	if (client_is_parked(old) || (!client_is_group_member(new))) {
		new->is_group_focus = false;
	} else {
		new->is_group_focus = old->is_group_focus;
	}

	client_group_mark_dirty(new);
}

void mango_surface_frame_done(struct wlr_surface *surface, int sx, int sy,
							  void *data) {
	wlr_surface_send_frame_done(surface, data);
}
// Feeds frame callbacks to all surfaces (including subsurfaces) of hidden
// windows so clients keep rendering in overview previews (stops frame callback
// throttling). wlr_scene_node_for_each_buffer cannot walk the original
// scene_surface tree: after snapshotting it is disabled, and scenefx skips
// disabled nodes (wlr_scene.c scene_node_for_each_scene_buffer), so no surface
// gets fed and ordinary windows stall without frame callbacks.
void client_send_frame_done(Client *c, const struct timespec *now) {
	struct wlr_surface *s = client_surface(c);
	if (!s)
		return;
	wlr_surface_for_each_surface(s, mango_surface_frame_done, (void *)now);
}

bool client_force_render(Client *c) {
	if (!c || !c->mon || c->iskilling || !client_surface(c)->mapped ||
		c->scene->node.enabled)
		return false;

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	client_send_frame_done(c, &now);
	return true;
}
/*
 * Gets the monitor of the current XWayland client (falls back to the selected
 * monitor when not bound yet).
 */
#ifdef XWAYLAND
Monitor *xwayland_monitor(Client *c) {
	Monitor *m = c ? c->mon : NULL;
	if (!m)
		m = server.selected_monitor;
	return m;
}

/* X11 coordinate scale relative to logical coordinates: monitor scale with fzs,
 * otherwise 1. */
float xwayland_client_scale(Client *c) {
	if (config.xwayland_ignore_scale) {
		Monitor *m = xwayland_monitor(c);
		/* Uses a float scale so windows display exactly 1:1. */
		return m ? m->wlr_output->scale : 1.0f;
	}
	return 1.0f;
}

/* Tells X11 clients at which resolution to render. */
float xwayland_preferred_scale(Client *c) {
	if (config.xwayland_ignore_scale)
		return 1.0f;
	Monitor *m = xwayland_monitor(c);
	return m ? m->wlr_output->scale : 1.0f;
}

/* Updates the XWayland scale and notifies the client. */
void xwayland_apply_scale(Client *c) {
	if (!client_is_x11(c) || !client_surface(c))
		return;
	c->xwayland_scale = xwayland_client_scale(c);
	client_set_scale(client_surface(c), xwayland_preferred_scale(c));
}

/*
 * X11 (XWayland) coordinates start at the top-left corner of the output layout.
 * XWayland places its outputs at the positions it is told, so the X11 screen
 * carries no dead space above or left of the layout and the root origin matches
 * the top-left monitor, which is what X11 clients assume.
 */
void xwayland_screen_origin(int32_t *x, int32_t *y) {
	*x = server.scene_geometry.x;
	*y = server.scene_geometry.y;
}

/* Wayland logical coordinates -> X11 physical coordinates. */
void xwayland_logical_to_x11(struct wlr_box *box, float scale) {
	if (scale <= 0.f)
		scale = 1.f;
	int32_t ox, oy;
	xwayland_screen_origin(&ox, &oy);
	box->x = (int32_t)roundf((box->x - ox) * scale);
	box->y = (int32_t)roundf((box->y - oy) * scale);
	box->width = (int32_t)roundf(box->width * scale);
	box->height = (int32_t)roundf(box->height * scale);
}

/* X11 physical coordinates -> Wayland logical coordinates. */
void xwayland_x11_to_logical(struct wlr_box *box, float scale) {
	if (scale <= 0.f)
		scale = 1.f;
	int32_t ox, oy;
	xwayland_screen_origin(&ox, &oy);
	box->x = (int32_t)roundf(box->x / scale) + ox;
	box->y = (int32_t)roundf(box->y / scale) + oy;
	box->width = (int32_t)roundf(box->width / scale);
	box->height = (int32_t)roundf(box->height / scale);
}

/* X11 (physical) geometry a client window is configured with. Fullscreen X11
 * windows take the output's physical (rotation-aware) resolution: the truncated
 * layout box scaled back (2560 / 1.5 -> 1706 -> 2559) is 1px short of it. */
void client_get_x11_geometry(Client *c, struct wlr_box *xgeo) {
	if (config.xwayland_ignore_scale && c->isfullscreen && c->mon &&
		!client_is_unmanaged(c)) {
		/* Fullscreen: the window is exactly the output, so configure it with
		 * the physical resolution. */
		int32_t width, height, ox, oy;
		wlr_output_transformed_resolution(c->mon->wlr_output, &width, &height);
		xwayland_screen_origin(&ox, &oy);
		xgeo->x = (int32_t)roundf((c->mon->m.x - ox) * c->xwayland_scale);
		xgeo->y = (int32_t)roundf((c->mon->m.y - oy) * c->xwayland_scale);
		xgeo->width = width;
		xgeo->height = height;
	} else {
		/* Others (non-fullscreen, xwayland_ignore_scale off, unmanaged):
		 * logical geometry -> physical coordinates, X11 renders 1:1. */
		xgeo->x = c->geom.x + (int32_t)c->bw;
		xgeo->y = c->geom.y + (int32_t)c->bw;
		xgeo->width = c->geom.width - 2 * (int32_t)c->bw;
		xgeo->height = c->geom.height - 2 * (int32_t)c->bw;
		xwayland_logical_to_x11(xgeo, c->xwayland_scale);
	}
}

void fix_xwayland_coordinate(struct wlr_box *geom) {
	if (!server.selected_monitor)
		return;

	// 1. If the window is already inside the currently active monitor, return.
	if (geom->x >= server.selected_monitor->m.x &&
		geom->x <=
			server.selected_monitor->m.x + server.selected_monitor->m.width &&
		geom->y >= server.selected_monitor->m.y &&
		geom->y <=
			server.selected_monitor->m.y + server.selected_monitor->m.height)
		return;

	geom->x = server.selected_monitor->m.x +
			  (server.selected_monitor->m.width - geom->width) / 2;
	geom->y = server.selected_monitor->m.y +
			  (server.selected_monitor->m.height - geom->height) / 2;
}

void handle_xwayland_surface_request_activate(struct wl_listener *listener,
											  void *data) {
	Client *c = wl_container_of(listener, c, activate);
	bool need_arrange = false;

	if (!c || c->iskilling || !c->mon || !c->foreign_toplevel ||
		client_is_unmanaged(c))
		return;

	if (c && c->swallowdby)
		return;

	if (client_stay_focused_blocks(c)) {
		if (c != client_focus_top(server.selected_monitor)) {
			c->isurgent = 1;
			if (client_surface(c)->mapped)
				client_update_border_color(c);
		}
		return;
	}

	if (c->tags & TAG0_MASK) {
		if (is_special_active(c->mon)) {
			client_focus(c, (FocusOpts){.lift = true});
		} else {
			toggle_special_tag_mon(c->mon);
		}
		return;
	}

	if (c->is_in_scratchpad) {
		client_active(c);
		return;
	}

	if (c->isminimized) {
		client_pending_minimized_state(c, 0);
		c->tags = c->mon->tagset[c->mon->seltags];
		c->is_in_scratchpad = 0;
		c->isnamedscratchpad = 0;
		client_update_border_color(c);
		if (VISIBLEON(c, c->mon)) {
			need_arrange = true;
		}
	}

	if (config.focus_on_activate && !c->istagsilent &&
		c != server.selected_monitor->sel) {
		if (!(c->mon == server.selected_monitor &&
			  c->tags & c->mon->tagset[c->mon->seltags]))
			client_view_on_monitor(&(Arg){.ui = c->tags}, true, c->mon, true);
		client_focus(c, (FocusOpts){.lift = true});
		need_arrange = true;
	} else if (c != client_focus_top(server.selected_monitor)) {
		c->isurgent = 1;
		if (client_surface(c)->mapped)
			client_update_border_color(c);
	}

	if (need_arrange) {
		arrange(c->mon, false, false);
	}

	printstatus(IPC_WATCH_ARRANGGE);
}

void handle_xwayland_surface_request_configure(struct wl_listener *listener,
											   void *data) {
	Client *c = wl_container_of(listener, c, configure);
	if (!c)
		return;
	struct wlr_xwayland_surface_configure_event *event = data;
	struct wlr_box new_geo;
	new_geo.x = event->x;
	new_geo.y = event->y;
	new_geo.width = event->width;
	new_geo.height = event->height;
	/* event is in X11 physical sizes; convert back to Wayland logical
	 * coordinates. */
	xwayland_x11_to_logical(&new_geo, c->xwayland_scale);
	fix_xwayland_coordinate(&new_geo);

	if (!client_surface(c) || !client_surface(c)->mapped) {
		struct wlr_box xgeo = new_geo;
		xwayland_logical_to_x11(&xgeo, c->xwayland_scale);
		wlr_xwayland_surface_configure(c->surface.xwayland, xgeo.x, xgeo.y,
									   xgeo.width, xgeo.height);
		return;
	}

	/* The client is parked (e.g. it unmapped itself and is about to be
	 * re-mapped). Its configure request must still be answered above, but there
	 * is nothing to lay out until it is mapped again. */
	if (client_is_parked(c))
		return;

	if (client_is_unmanaged(c)) {
		struct wlr_box xgeo = new_geo;
		xwayland_logical_to_x11(&xgeo, c->xwayland_scale);
		wlr_scene_node_set_position(&c->scene->node, new_geo.x, new_geo.y);
		wlr_xwayland_surface_configure(c->surface.xwayland, xgeo.x, xgeo.y,
									   xgeo.width, xgeo.height);
		return;
	}

	/*
	 * The request must be answered even when the assigned box did not change,
	 * so force this resize and drop the dedup record in case it never reaches
	 * client_set_size().
	 */
	c->xwl_req_valid = false;

	if (c->isfloating && c != server.grab_client) {
		new_geo.x = new_geo.x - c->bw;
		new_geo.y = new_geo.y - c->bw;
		new_geo.width = new_geo.width + c->bw * 2;
		new_geo.height = new_geo.height + c->bw * 2;
		fix_xwayland_coordinate(&new_geo);

		resize(c,
			   (struct wlr_box){.x = new_geo.x,
								.y = new_geo.y,
								.width = new_geo.width,
								.height = new_geo.height},
			   (ResizeOpts){.force_configure = true});
	} else {
		/* The layout ignores the request; answer with the box it assigned and
		 * re-run arrange. */
		resize(c, c->geom, (ResizeOpts){.force_configure = true});
		arrange(c->mon, false, false);
	}
}

void handle_new_xwayland_surface(struct wl_listener *listener, void *data) {
	struct wlr_xwayland_surface *xsurface = data;
	Client *c = NULL;

	/* Allocate a Client for this surface */
	c = xsurface->data = ecalloc(1, sizeof(*c));
	c->animation_type_open = ANIM_TYPE_UNSET;
	c->animation_type_close = ANIM_TYPE_UNSET;
	c->surface.xwayland = xsurface;
	c->type = X11;
	/* Listen to the various events it can emit */
	LISTEN(&xsurface->events.associate, &c->associate,
		   handle_xwayland_surface_associate);
	LISTEN(&xsurface->events.destroy, &c->destroy, handle_client_destroy);
	LISTEN(&xsurface->events.dissociate, &c->dissociate,
		   handle_xwayland_surface_dissociate);
	LISTEN(&xsurface->events.request_activate, &c->activate,
		   handle_xwayland_surface_request_activate);
	LISTEN(&xsurface->events.request_configure, &c->configure,
		   handle_xwayland_surface_request_configure);
	LISTEN(&xsurface->events.request_fullscreen, &c->fullscreen,
		   handle_client_request_fullscreen);
	LISTEN(&xsurface->events.set_hints, &c->set_hints,
		   handle_xwayland_surface_set_hints);
	LISTEN(&xsurface->events.set_title, &c->set_title, handle_client_set_title);
	LISTEN(&xsurface->events.request_maximize, &c->maximize,
		   handle_client_request_maximize);
	LISTEN(&xsurface->events.request_minimize, &c->minimize,
		   handle_client_request_minimize);
}

void handle_xwayland_surface_commit(struct wl_listener *listener, void *data) {
	Client *c = wl_container_of(listener, c, commmitx11);
	struct wlr_surface_state *state = &c->surface.xwayland->surface->current;

	/* Overview card nodes are independent scene_surfaces that auto-update on
	 * commit. */

	/* Compares the acked X11 geometry with the one mango configured. */
	struct wlr_box xgeo;
	client_get_x11_geometry(c, &xgeo);

	if (xgeo.width == (int32_t)state->width &&
		xgeo.height == (int32_t)state->height &&
		(int32_t)c->surface.xwayland->x == xgeo.x &&
		(int32_t)c->surface.xwayland->y == xgeo.y) {
		c->configure_serial = 0;
	}

	/* After scene processing, force the root surface to display its logical
	 * size. */
	client_update_xwayland_dest_size(c);
	if (c->mon && c->mon->is_ws_overview)
		workspace_overview_client_commit(c);
}

void handle_xwayland_surface_associate(struct wl_listener *listener,
									   void *data) {
	Client *c = wl_container_of(listener, c, associate);
	struct wlr_surface *surface = client_surface(c);

	LISTEN(&surface->events.map, &c->map, handle_client_map);
	LISTEN(&surface->events.unmap, &c->unmap, handle_client_unmap);

	/* Workaround a race in the upstream wlroots xwm.
	 * TODO(wlroots): remove the workaround.
	 * See: https://gitlab.freedesktop.org/wlroots/wlroots/-/merge_requests/5479
	 */
	if (wlr_surface_has_buffer(surface)) {
		wlr_surface_map(surface);
	}
}

void handle_xwayland_surface_dissociate(struct wl_listener *listener,
										void *data) {
	Client *c = wl_container_of(listener, c, dissociate);
	wl_list_remove(&c->map.link);
	wl_list_remove(&c->unmap.link);
	c->xwl_root_buffer = NULL;
	c->xwl_clip_active = false;
}

void handle_xwayland_surface_set_hints(struct wl_listener *listener,
									   void *data) {
	Client *c = wl_container_of(listener, c, set_hints);
	struct wlr_surface *surface = client_surface(c);
	if (c == client_focus_top(server.selected_monitor) || !c ||
		!c->surface.xwayland->hints)
		return;

	c->isurgent = xcb_icccm_wm_hints_get_urgency(c->surface.xwayland->hints);
	printstatus(IPC_WATCH_ARRANGGE);

	if (c->isurgent && surface && surface->mapped)
		client_update_border_color(c);
}

void handle_xwayland_ready(struct wl_listener *listener, void *data) {
	struct wlr_xcursor *xcursor;

	/* assign the one and only seat */
	wlr_xwayland_set_seat(server.xwayland, server.seat);

	xwayland_primary_init();

	/* The default cursor is loaded at the monitor scale to avoid upscaling
	 * under HiDPI. */
	float cursor_scale =
		server.selected_monitor &&
				server.selected_monitor->wlr_output->scale > 0.f
			? server.selected_monitor->wlr_output->scale
			: 1.f;
	if ((xcursor = wlr_xcursor_manager_get_xcursor(server.cursor_manager,
												   "default", cursor_scale))) {
		struct wlr_xcursor_image *image = xcursor->images[0];
		struct wlr_buffer *buffer = wlr_xcursor_image_get_buffer(image);
		wlr_xwayland_set_cursor(server.xwayland, buffer,
								xcursor->images[0]->hotspot_x,
								xcursor->images[0]->hotspot_y);
	}

	/* xwayland can't auto sync the keymap, so we do it manually
	  and we need to wait the xwayland completely inited
	 */
	wl_event_source_timer_update(server.sync_keymap, 500);
}

void handle_xwayland_surface_set_geometry(struct wl_listener *listener,
										  void *data) {
	Client *c = wl_container_of(listener, c, set_geometry);
	struct wlr_box geo = {
		.x = c->surface.xwayland->x,
		.y = c->surface.xwayland->y,
		.width = c->surface.xwayland->width,
		.height = c->surface.xwayland->height,
	};
	/* xwayland->x/y are X11 physical sizes; convert back to Wayland logical
	 * coordinates. */
	xwayland_x11_to_logical(&geo, c->xwayland_scale);
	wlr_scene_node_set_position(&c->scene->node, geo.x, geo.y);
}

#endif
