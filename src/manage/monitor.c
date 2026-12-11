#include "mango/manage/monitor.h"
#include "mango/animation/client.h"
#include "mango/animation/common.h"
#include "mango/animation/layer.h"
#include "mango/common/log.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/dispatch/bind.h"
#include "mango/draw/title-message-bar.h"
#include "mango/ext-protocol/ext-workspace.h"
#include "mango/ext-protocol/foreign-toplevel.h"
#include "mango/ext-protocol/hdr.h"
#include "mango/ext-protocol/tearing.h"
#include "mango/ext-protocol/text-input.h"
#include "mango/ext-protocol/xdg-output.h"
#include "mango/ipc/ipc.h"
#include "mango/layout/arrange.h"
#include "mango/layout/dwindle.h"
#include "mango/layout/layout.h"
#include "mango/layout/scroll.h"
#include "mango/layout/tag_ratio.h"
#include "mango/manage/client.h"
#include "mango/manage/layer.h"
#include "mango/manage/misc.h"
#include "mango/manage/tab.h"
#include "mango/manage/xwayland_primary.h"
#include "mango/workspace_overview/workspace_overview.h"
#include <fcntl.h>
#include <scenefx/render/fx_renderer/fx_renderer.h>
#include <scenefx/types/wlr_scene.h>
#include <stdlib.h>
#include <unistd.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/session.h>
#include <wlr/backend/wayland.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_drm_lease_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_switch.h>

bool is_special_active(const Monitor *m) {
	return m && !m->isoverview && (m->tagset[m->seltags] & TAG0_MASK);
}

uint32_t get_mon_curtag(const Monitor *m) {
	if (!m || !m->pertag)
		return 0;
	// special workspace uses slot 0; all-tags is an ordinary multi-tag view
	// and follows its first tag
	if (is_special_active(m))
		return 0;
	return m->pertag->curtag ? m->pertag->curtag : 1;
}

// true if m still has a live (not minimized/destroyed) special window
bool special_has_clients(const Monitor *m) {
	Client *c;
	if (!m)
		return false;
	wl_list_for_each(c, &server.clients, link) {
		if (c->mon == m && !c->iskilling && !c->isminimized &&
			(c->tags & TAG0_MASK)) {
			return true;
		}
	}
	return false;
}

uint32_t get_monitor_active_tagset(const Monitor *m) {
	if (!m)
		return 0;
	if (is_special_active(m) && m->pertag) {
		uint32_t prev_set = m->tagset[m->seltags ^ 1] & TAGMASK;
		return prev_set ? prev_set
						: (m->pertag->prevtag ? (1U << (m->pertag->prevtag - 1))
											  : 1);
	}
	return m->tagset[m->seltags];
}

static Monitor *dynamic_tag_owners[tag_num_MAX + 1];

uint32_t dynamic_tag_single_mask(uint32_t tags) {
	tags &= TAGMASK;
	return tags ? tags & (~tags + 1) : 0;
}

Monitor *dynamic_tag_owner(uint32_t tags, const Monitor *except) {
	tags = dynamic_tag_single_mask(tags);
	if (!tags)
		return NULL;

	uint32_t tag = get_tags_first_tag_num(tags);
	if (tag >= 1 && tag <= (uint32_t)config.tag_num) {
		Monitor *owner = dynamic_tag_owners[tag];
		if (owner && owner == except)
			return NULL;
		if (owner && owner->wlr_output && owner->wlr_output->enabled &&
			!owner->iscleanuping)
			return owner;
		dynamic_tag_owners[tag] = NULL;
	}

	Monitor *m;
	wl_list_for_each(m, &server.monitors, link) {
		if (m == except || !m->wlr_output || !m->wlr_output->enabled ||
			m->iscleanuping)
			continue;
		uint32_t active = m->tagset[m->seltags] & TAGMASK;
		if (!active)
			active = m->tagset[m->seltags ^ 1] & TAGMASK;
		if (dynamic_tag_single_mask(active) == tags) {
			dynamic_tag_owners[tag] = m;
			return m;
		}
	}

	Client *c;
	wl_list_for_each(c, &server.clients, link) {
		if (!c->mon || c->mon == except || !c->mon->wlr_output ||
			!c->mon->wlr_output->enabled || c->mon->iscleanuping ||
			c->iskilling || c->isglobal || c->isunglobal ||
			c->is_in_scratchpad || c->isminimized || (c->tags & TAG0_MASK) ||
			!(c->tags & tags))
			continue;
		dynamic_tag_owners[tag] = c->mon;
		return c->mon;
	}
	return NULL;
}

uint32_t dynamic_tag_monitor_mask(const Monitor *m) {
	if (!m)
		return 0;
	uint32_t mask = m->tagset[m->seltags] & TAGMASK;
	Client *c;
	wl_list_for_each(c, &server.clients, link) {
		if (c->mon != m || c->iskilling || c->isglobal || c->isunglobal ||
			c->is_in_scratchpad || (c->tags & TAG0_MASK))
			continue;
		mask |= c->tags & TAGMASK;
	}
	if (!mask)
		mask = 1u << (get_mon_curtag(m) ? get_mon_curtag(m) - 1 : 0);
	return mask & TAGMASK;
}

static uint32_t dynamic_tag_client_mask(const Monitor *m) {
	if (!m)
		return 0;
	uint32_t mask = 0;
	Client *c;
	wl_list_for_each(c, &server.clients, link) {
		if (c->mon != m || c->iskilling || c->isglobal || c->isunglobal ||
			c->is_in_scratchpad || (c->tags & TAG0_MASK))
			continue;
		mask |= c->tags & TAGMASK;
	}
	return mask;
}

void dynamic_tag_assign(Monitor *m, uint32_t tags) {
	if (!m)
		return;
	tags = dynamic_tag_single_mask(tags);
	if (!tags)
		return;

	for (uint32_t tag = 1; tag <= (uint32_t)config.tag_num; tag++) {
		if (dynamic_tag_owners[tag] == m)
			dynamic_tag_owners[tag] = NULL;
	}
	uint32_t tag = get_tags_first_tag_num(tags);
	if (tag >= 1 && tag <= (uint32_t)config.tag_num)
		dynamic_tag_owners[tag] = m;
}

void dynamic_tag_clear_monitor(Monitor *m) {
	for (uint32_t tag = 1; tag <= (uint32_t)config.tag_num; tag++) {
		if (dynamic_tag_owners[tag] == m)
			dynamic_tag_owners[tag] = NULL;
	}
}

static uint32_t dynamic_tag_first_unused(uint32_t used) {
	for (uint32_t tag = 1; tag <= (uint32_t)config.tag_num; tag++) {
		uint32_t bit = 1u << (tag - 1);
		if (!(used & bit))
			return bit;
	}
	return 0;
}

typedef struct {
	Monitor *monitor;
	int32_t x, y;
	const char *name;
} DynamicTagMonitorOrder;

static int32_t dynamic_tag_compare_monitors(const void *a, const void *b) {
	const DynamicTagMonitorOrder *ma = a;
	const DynamicTagMonitorOrder *mb = b;

	if (ma->x != mb->x)
		return ma->x < mb->x ? -1 : 1;
	if (ma->y != mb->y)
		return ma->y < mb->y ? -1 : 1;
	return strcmp(ma->name, mb->name);
}

void dynamic_tag_reconcile(void) {
	if (!config.dynamic_tag || wl_list_empty(&server.monitors))
		return;

	memset(dynamic_tag_owners, 0, sizeof(dynamic_tag_owners));
	size_t count = 0;
	Monitor *m;
	wl_list_for_each(m, &server.monitors, link) {
		if (m->wlr_output && m->wlr_output->enabled && !m->iscleanuping)
			count++;
	}
	if (!count)
		return;

	DynamicTagMonitorOrder *order = calloc(count, sizeof(*order));
	if (!order)
		return;

	size_t i = 0;
	wl_list_for_each(m, &server.monitors, link) {
		if (!m->wlr_output || !m->wlr_output->enabled || m->iscleanuping)
			continue;
		struct wlr_box box = {0};
		wlr_output_layout_get_box(server.output_layout, m->wlr_output, &box);
		order[i++] = (DynamicTagMonitorOrder){
			.monitor = m,
			.x = box.x,
			.y = box.y,
			.name = m->wlr_output->name,
		};
	}
	qsort(order, count, sizeof(*order), dynamic_tag_compare_monitors);

	uint32_t used = 0;
	for (i = 0; i < count; i++) {
		m = order[i].monitor;
		uint32_t client_owned = dynamic_tag_client_mask(m);
		bool special = m->tagset[m->seltags] & TAG0_MASK;
		uint32_t active = m->tagset[m->seltags] & TAGMASK;
		if (!active)
			active = m->tagset[m->seltags ^ 1] & TAGMASK;
		active = dynamic_tag_single_mask(active);
		if (!active || (used & active)) {
			active = dynamic_tag_first_unused(used);
			if (!active) {
				mango_error(
					false, WLR_ERROR,
					"dynamic_tag: more enabled outputs than tags; tag reuse is "
					"unavoidable");
				active = 1u << (i % (size_t)config.tag_num);
			}
		}

		if (special) {
			m->tagset[m->seltags] = TAG0_MASK;
			m->tagset[m->seltags ^ 1] = active;
		} else {
			m->tagset[m->seltags] = active;
			m->tagset[m->seltags ^ 1] =
				dynamic_tag_single_mask(m->tagset[m->seltags ^ 1]);
			if (!m->tagset[m->seltags ^ 1])
				m->tagset[m->seltags ^ 1] = active;
			m->pertag->curtag = get_tags_first_tag_num(active);
		}
		dynamic_tag_assign(m, active);
		used |= active | client_owned;
	}
	Client *c;
	wl_list_for_each(c, &server.clients, link) {
		if (!c->iskilling && !(c->tags & TAG0_MASK))
			c->tags = dynamic_tag_single_mask(c->tags);
	}
	for (i = 0; i < count; i++) {
		m = order[i].monitor;
		uint32_t active = m->tagset[m->seltags] & TAGMASK;
		if (!active)
			active = m->tagset[m->seltags ^ 1] & TAGMASK;
		dynamic_tag_attach_clients(m, active);
	}
	free(order);
	server.tag_combo = false;
}

Monitor *monitor_from_direction(enum wlr_direction dir) {
	struct wlr_output *next;
	if (!wlr_output_layout_get(server.output_layout,
							   server.selected_monitor->wlr_output))
		return server.selected_monitor;
	if ((next = wlr_output_layout_adjacent_output(
			 server.output_layout, 1 << dir,
			 server.selected_monitor->wlr_output, server.selected_monitor->m.x,
			 server.selected_monitor->m.y)))
		return next->data;
	if ((next = wlr_output_layout_farthest_output(
			 server.output_layout,
			 dir ^ (WLR_DIRECTION_LEFT | WLR_DIRECTION_RIGHT |
					WLR_DIRECTION_UP | WLR_DIRECTION_DOWN),
			 server.selected_monitor->wlr_output, server.selected_monitor->m.x,
			 server.selected_monitor->m.y)))
		return next->data;
	return server.selected_monitor;
}

Monitor *monitor_from_cycle(int32_t dir) {
	if (!server.selected_monitor)
		return NULL;

	Monitor *m = server.selected_monitor;
	int32_t nmons = wl_list_length(&server.monitors);

	for (int32_t i = 0; i < nmons; i++) {
		if (dir == MON_NEXT)
			m = wl_container_of(m->link.next, m, link);
		else
			m = wl_container_of(m->link.prev, m, link);
		if (m != server.selected_monitor && m->wlr_output->enabled)
			return m;
	}
	return NULL;
}

bool is_scroller_layout(Monitor *m) {
	if (m->pertag->ltidxs[get_mon_curtag(m)]->id == SCROLLER)
		return true;

	if (m->pertag->ltidxs[get_mon_curtag(m)]->id == VERTICAL_SCROLLER)
		return true;

	return false;
}

bool is_monocle_layout(Monitor *m) {
	if (m->pertag->ltidxs[get_mon_curtag(m)]->id == MONOCLE)
		return true;

	return false;
}

bool is_centertile_layout(Monitor *m) {
	if (m->pertag->ltidxs[get_mon_curtag(m)]->id == CENTER_TILE)
		return true;

	return false;
}

bool is_overcircle_mode(const Monitor *m) {
	return m && m->isoverview && m->ov_tab_layout && !m->is_jump_mode &&
		   !m->ov_normal_mode;
}

void special_sync_top_layer(bool special_active) {
	if (special_active) {
		wlr_scene_node_reparent(&server.layers[LyrTop]->node,
								server.layers_wrap[LyrSpecialTop]);
	} else {
		wlr_scene_node_reparent(&server.layers[LyrTop]->node,
								server.layers_wrap[LyrTop]);
	}
}

// sync the special overlay dim layer to the monitor and view state
void special_update_dim(Monitor *m) {
	if (!m || !m->special_dim_rect)
		return;
	wlr_scene_rect_set_size(m->special_dim_rect, m->m.width, m->m.height);
	wlr_scene_node_set_position(&m->special_dim_rect->node, m->m.x, m->m.y);
	if (is_special_active(m)) {
		wlr_scene_rect_set_color(
			m->special_dim_rect,
			(float[4]){0.0f, 0.0f, 0.0f, config.special_dim});
		wlr_scene_node_set_enabled(&m->special_dim_rect->node, true);
	} else {
		wlr_scene_node_set_enabled(&m->special_dim_rect->node, false);
	}
}

uint32_t get_tag_status(uint32_t tag, Monitor *m) {
	Client *c = NULL;
	uint32_t status = 0;
	wl_list_for_each(c, &server.clients, link) {
		if ((config.dynamic_tag || c->mon == m) &&
			(c->tags & (1u << (tag - 1)) & TAGMASK)) {
			if (c->isurgent) {
				status = 2;
				break;
			}
			status = 1;
		}
	}
	return status;
}

uint32_t get_tags_first_tag_num(uint32_t source_tags) {
	uint32_t i, tag;
	tag = 0;

	if (!source_tags) {
		return 0;
	}

	if (source_tags & TAG0_MASK) {
		return 0;
	}

	for (i = 0; !(tag & 1) && source_tags != 0 && i < (uint32_t)config.tag_num;
		 i++) {
		tag = source_tags >> i;
	}

	if (i == 1) {
		return 1;
	} else if (i >= (uint32_t)config.tag_num) {
		return config.tag_num;
	} else {
		return i;
	}
}

void monitor_copy_tag_layout(Monitor *target, const Monitor *source,
							 uint32_t tag) {
	if (!target || !source || !target->pertag || !source->pertag ||
		tag >= PERTAG_SLOTS || !source->pertag->ltidxs[tag]) {
		return;
	}

	Pertag *dst = target->pertag;
	const Pertag *src = source->pertag;

	dst->nmasters[tag] = src->nmasters[tag];
	dst->mfacts[tag] = src->mfacts[tag];
	dst->no_hide[tag] = src->no_hide[tag];
	dst->no_render_border[tag] = src->no_render_border[tag];
	dst->open_as_floating[tag] = src->open_as_floating[tag];
	dst->scroller_default_proportion[tag] =
		src->scroller_default_proportion[tag];
	dst->scroller_default_proportion_single[tag] =
		src->scroller_default_proportion_single[tag];
	dst->scroller_ignore_proportion_single[tag] =
		src->scroller_ignore_proportion_single[tag];
	dst->ltidxs[tag] = src->ltidxs[tag];
	tag_ratio_state_copy(target, tag, source, tag);

	/* Layout trees, scroller nodes, and tab chains are monitor-owned and
	 * rebuilt on the target after the clients have moved. */
}

// Gets the tagmask of the first tag in tags.
uint32_t get_tags_first_tag(uint32_t source_tags) {
	uint32_t i, tag;
	tag = 0;

	if (!source_tags) {
		return is_special_active(server.selected_monitor)
				   ? TAG0_MASK
				   : (server.selected_monitor
						  ? (1
							 << (server.selected_monitor->pertag->curtag
									 ? server.selected_monitor->pertag->curtag -
										   1
									 : 0))
						  : 1);
	}

	if (source_tags & TAG0_MASK) {
		return TAG0_MASK;
	}

	for (i = 0; !(tag & 1) && source_tags != 0 && i < (uint32_t)config.tag_num;
		 i++) {
		tag = source_tags >> i;
	}

	if (i == 1) {
		return 1;
	} else if (i >= (uint32_t)config.tag_num) {
		return 1 << (config.tag_num - 1);
	} else {
		return 1 << (i - 1);
	}
}

Monitor *monitor_at_point(double x, double y) {
	struct wlr_output *o =
		wlr_output_layout_output_at(server.output_layout, x, y);
	return o ? o->data : NULL;
}

Monitor *get_monitor_nearest_to(int32_t lx, int32_t ly) {
	double closest_x, closest_y;
	wlr_output_layout_closest_point(server.output_layout, NULL, lx, ly,
									&closest_x, &closest_y);

	return output_from_wlr_output(wlr_output_layout_output_at(
		server.output_layout, closest_x, closest_y));
}

bool match_monitor_spec(char *spec, Monitor *m) {
	if (!spec || !m)
		return false;

	// if the spec does not contain a colon, treat it as a match on the monitor
	// name
	if (strchr(spec, ':') == NULL) {
		return regex_match(spec, m->wlr_output->name);
	}

	char *spec_copy = strdup(spec);
	if (!spec_copy)
		return false;

	char *name_rule = NULL;
	char *make_rule = NULL;
	char *model_rule = NULL;
	char *serial_rule = NULL;

	char *token = strtok(spec_copy, "&&");
	while (token) {
		char *colon = strchr(token, ':');
		if (colon) {
			*colon = '\0';
			char *key = token;
			char *value = colon + 1;

			if (strcmp(key, "name") == 0)
				name_rule = strdup(value);
			else if (strcmp(key, "make") == 0)
				make_rule = strdup(value);
			else if (strcmp(key, "model") == 0)
				model_rule = strdup(value);
			else if (strcmp(key, "serial") == 0)
				serial_rule = strdup(value);
		}
		token = strtok(NULL, "&&");
	}

	bool match = true;

	if (name_rule) {
		if (!regex_match(name_rule, m->wlr_output->name))
			match = false;
	}
	if (make_rule) {
		if (!m->wlr_output->make || strcmp(make_rule, m->wlr_output->make) != 0)
			match = false;
	}
	if (model_rule) {
		if (!m->wlr_output->model ||
			strcmp(model_rule, m->wlr_output->model) != 0)
			match = false;
	}
	if (serial_rule) {
		if (!m->wlr_output->serial ||
			strcmp(serial_rule, m->wlr_output->serial) != 0)
			match = false;
	}

	free(spec_copy);
	free(name_rule);
	free(make_rule);
	free(model_rule);
	free(serial_rule);

	return match;
}

Monitor *device_target_monitor(struct wlr_input_device *device) {
	ConfigDeviceRule *rule = find_device_rule(device);
	if (rule && rule->monitor[0]) {
		Monitor *m = NULL;
		wl_list_for_each(m, &server.monitors, link) {
			if (match_monitor_spec(rule->monitor, m))
				return m;
		}
	}

	return server.selected_monitor;
}

bool blur_layer_on_wallpaper(uint32_t layer) {
	switch (layer) {
	case LyrBottom:
	case LyrTile:
	case LyrMaximize:
		return true;
	default:
		return false;
	}
}

bool mango_scene_output_commit(struct wlr_scene_output *scene_output,
							   struct wlr_output_state *state) {
	struct wlr_output *wlr_output = scene_output->output;
	Monitor *m = wlr_output->data;
	bool committed = false;

	bool frame_allow_tearing = check_tearing_frame_allow(m);

	/*
	 * Output state changes such as mode/scale/transform must be committed even
	 * without a scene frame (needs_frame only reflects scene damage), otherwise
	 * wl_output events are not sent.
	 */
	bool state_changed =
		state->committed &
		(WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_SCALE |
		 WLR_OUTPUT_STATE_TRANSFORM | WLR_OUTPUT_STATE_ENABLED |
		 WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED |
		 WLR_OUTPUT_STATE_IMAGE_DESCRIPTION);
	if (!state_changed && !wlr_scene_output_needs_frame(scene_output))
		return true;

	// build the state, attaching the scene's Buffer to it
	bool has_img_desc =
		(state->committed & WLR_OUTPUT_STATE_IMAGE_DESCRIPTION) ||
		scene_output->output->image_description != NULL;
	struct wlr_scene_output_state_options opts = {0};
	if (m->icc_transform && !has_img_desc)
		opts.color_transform = m->icc_transform;
	if (!wlr_scene_output_build_state(scene_output, state, &opts))
		return false;

	if (frame_allow_tearing) {
		state->tearing_page_flip = true;
	} else {
		state->tearing_page_flip = false;
	}

	// test whether tearing is supported
	if (state->tearing_page_flip == true) {
		if (!wlr_output_test_state(wlr_output, state)) {
			// if DRM rejects (e.g. the current output/driver doesn't support
			// tearing), fall back to disabling tearing
			state->tearing_page_flip = false;
		}
	}

	// commit state
	committed = wlr_output_commit_state(wlr_output, state);
	if (!committed && state->tearing_page_flip) {
		// retry once
		state->tearing_page_flip = false;
		committed = wlr_output_commit_state(wlr_output, state);
	}
	if (committed) {
		if (state == &m->pending) {
			wlr_output_state_finish(&m->pending);
			wlr_output_state_init(&m->pending);
		}
	} else {
		mango_error(true, WLR_INFO, "Failed to commit output %s",
					m->wlr_output->name);
		return false;
	}

	return committed;
}

bool mango_output_commit(Monitor *m) {
	bool committed = wlr_output_commit_state(m->wlr_output, &m->pending);
	if (committed) {
		wlr_output_state_finish(&m->pending);
		wlr_output_state_init(&m->pending);
	} else {
		mango_error(true, WLR_ERROR, "Failed to commit frame");
	}
	return committed;
}

struct wlr_output_mode *get_nearest_output_mode(struct wlr_output *output,
												int32_t width, int32_t height,
												float refresh) {
	struct wlr_output_mode *mode, *nearest_mode = NULL;
	float min_diff = 99999.0f;

	wl_list_for_each(mode, &output->modes, link) {
		if (mode->width == width && mode->height == height) {
			float mode_refresh = mode->refresh / 1000.0f;
			float diff = fabsf(mode_refresh - refresh);

			if (diff < min_diff) {
				min_diff = diff;
				nearest_mode = mode;
			}
		}
	}

	return nearest_mode;
}

void enable_adaptive_sync(Monitor *m, struct wlr_output_state *state) {
	if (m->vrr_enable_failed) {
		wlr_output_state_set_adaptive_sync_enabled(state, false);
		return;
	}

	wlr_output_state_set_adaptive_sync_enabled(state, true);
	if (!wlr_output_test_state(m->wlr_output, state)) {
		wlr_output_state_set_adaptive_sync_enabled(state, false);
		m->is_vrr_enabling = false;
		m->vrr_enable_failed = true;
		mango_error(true, WLR_DEBUG,
					"failed to enable adaptive sync for output %s",
					m->wlr_output->name);
	} else {
		m->is_vrr_enabling = true;
		mango_error(true, WLR_INFO, "adaptive sync enabled for output %s",
					m->wlr_output->name);
	}
}

void disable_adaptive_sync(Monitor *m, struct wlr_output_state *state) {
	wlr_output_state_set_adaptive_sync_enabled(state, false);
	m->is_vrr_enabling = false;
	m->vrr_enable_failed = false;
}

bool monitor_matches_rule(Monitor *m, const ConfigMonitorRule *rule) {
	if (rule->name != NULL && !regex_match(rule->name, m->wlr_output->name))
		return false;
	if (rule->make != NULL && (m->wlr_output->make == NULL ||
							   strcmp(rule->make, m->wlr_output->make) != 0))
		return false;
	if (rule->model != NULL && (m->wlr_output->model == NULL ||
								strcmp(rule->model, m->wlr_output->model) != 0))
		return false;
	if (rule->serial != NULL &&
		(m->wlr_output->serial == NULL ||
		 strcmp(rule->serial, m->wlr_output->serial) != 0))
		return false;
	return true;
}

struct wlr_color_transform *monitor_load_icc_transform(const char *path) {
	int fd = open(path, O_RDONLY | O_NOCTTY | O_CLOEXEC);
	if (fd == -1) {
		mango_error(true, WLR_ERROR, "Failed to open ICC profile %s", path);
		return NULL;
	}

	struct stat info;
	if (fstat(fd, &info) == -1 || !S_ISREG(info.st_mode) || info.st_size <= 0) {
		close(fd);
		mango_error(true, WLR_ERROR, "Invalid ICC profile file %s", path);
		return NULL;
	}

	size_t size = (size_t)info.st_size;
	void *data = malloc(size);
	if (!data) {
		close(fd);
		return NULL;
	}

	size_t nread = 0;
	while (nread < size) {
		ssize_t r = read(fd, (char *)data + nread, size - nread);
		if ((r == -1 && errno != EINTR) || r == 0) {
			free(data);
			close(fd);
			mango_error(true, WLR_ERROR, "Failed to read ICC profile %s", path);
			return NULL;
		}
		if (r > 0)
			nread += (size_t)r;
	}
	close(fd);

	struct wlr_color_transform *tr =
		wlr_color_transform_init_linear_to_icc(data, size);
	free(data);
	if (!tr)
		mango_error(true, WLR_ERROR, "Failed to parse ICC profile %s", path);
	return tr;
}

/* Loads/updates the ICC transform of the output. */
void monitor_set_icc(Monitor *m, const char *path) {
	if (!path || !path[0]) {
		wlr_color_transform_unref(m->icc_transform);
		m->icc_transform = NULL;
		m->icc_path[0] = '\0';
		return;
	}
	if (m->icc_path[0] && strcmp(m->icc_path, path) == 0)
		return;

	wlr_color_transform_unref(m->icc_transform);
	m->icc_transform = NULL;
	m->icc_path[0] = '\0';

	struct wlr_color_transform *tr = monitor_load_icc_transform(path);
	if (!tr)
		return;
	m->icc_transform = tr;
	snprintf(m->icc_path, sizeof(m->icc_path), "%s", path);
}

/* Applies display parameters from the rule to wlr_output_state; returns whether
 * a custom mode was set. */
bool apply_rule_to_state(Monitor *m, const ConfigMonitorRule *rule,
						 struct wlr_output_state *state) {
	bool mode_set = false;
	m->vrr_enable_failed = false;
	m->vrr_global_enable = rule->vrr >= 0 ? rule->vrr : 0;
	m->hdr_enable = rule->hdr >= 0 ? rule->hdr : 0;
	m->prefer_disable = rule->disable >= 0 ? rule->disable : 0;
	m->hdr_min_lum = rule->hdr_min_lum;
	m->hdr_max_lum = rule->hdr_max_lum;
	m->hdr_max_avg_lum = rule->hdr_max_avg_lum;
	m->hdr_force = rule->hdr_force >= 0 ? rule->hdr_force : 0;
	monitor_set_icc(m, rule->icc);

	if (m->hdr_enable && m->icc_transform)
		mango_error(true, WLR_ERROR,
					"ICC profile ignored on output %s: HDR is enabled",
					m->wlr_output->name);

	if (rule->width > 0 && rule->height > 0 && rule->refresh > 0) {
		struct wlr_output_mode *internal_mode = NULL;
		if (!rule->custom)
			internal_mode = get_nearest_output_mode(
				m->wlr_output, rule->width, rule->height, rule->refresh);
		if (internal_mode) {
			wlr_output_state_set_mode(state, internal_mode);
			mode_set = true;
		} else if (rule->custom || wlr_output_is_headless(m->wlr_output)) {
			wlr_output_state_set_custom_mode(
				state, rule->width, rule->height,
				(int32_t)roundf(rule->refresh * 1000));
			mode_set = true;
		}
	}
	if (m->vrr_global_enable) {
		enable_adaptive_sync(m, state);
	} else {
		disable_adaptive_sync(m, state);
	}
	wlr_output_state_set_enabled(state, !m->prefer_disable);
	wlr_output_state_set_scale(state, rule->scale);
	wlr_output_state_set_transform(state, rule->rr);
	return mode_set;
}

void handle_new_output(struct wl_listener *listener, void *data) {
	struct wlr_output *wlr_output = data;
	const ConfigMonitorRule *r;
	uint32_t i;
	int32_t ji;
	Monitor *m = NULL;
	bool custom_monitor_mode = false;

	if (server.pending_headless_output_name != NULL &&
		wlr_output_is_headless(wlr_output)) {
		wlr_output_set_name(wlr_output, server.pending_headless_output_name);
	}

	if (!wlr_output_init_render(wlr_output, server.allocator, server.renderer))
		return;

	if (wlr_output->non_desktop) {
		if (server.drm_lease_manager) {
			wlr_drm_lease_v1_manager_offer_output(server.drm_lease_manager,
												  wlr_output);
		}
		return;
	}

	struct wl_event_loop *loop = wl_display_get_event_loop(server.display);
	m = wlr_output->data = ecalloc(1, sizeof(*m));
	wlr_output_state_init(&m->pending);
	m->frame_serial = 1;
	m->last_resize_frame = 0;
	m->resize_ignore_skip_frame = false;

	m->iscleanuping = false;
	m->skip_frame_timeout =
		wl_event_loop_add_timer(loop, monitor_skip_frame_timeout_callback, m);
	m->skiping_frame = false;
	m->resizing_count_pending = 0;
	m->resizing_count_current = 0;
	m->carousel_anim_dir = 0;
	m->vrr_global_enable = false;
	m->is_vrr_enabling = false;
	m->vrr_enable_failed = false;
	m->hdr_enable = false;
	m->prefer_disable = false;
	m->is_hdr_enabling = false;
	m->hdr_min_lum = 0.0f;
	m->hdr_max_lum = 0.0f;
	m->hdr_max_avg_lum = 0.0f;
	m->hdr_force = false;

	m->wlr_output = wlr_output;
	m->wlr_output->data = m;

	for (i = 0; i < LENGTH(m->layers); i++)
		wl_list_init(&m->layers[i]);

	m->gappih = config.gappih;
	m->gappiv = config.gappiv;
	m->gappoh = config.gappoh;
	m->gappov = config.gappov;
	m->special_gappih = config.special_gappih;
	m->special_gappiv = config.special_gappiv;
	m->special_gappoh = config.special_gappoh;
	m->special_gappov = config.special_gappov;
	m->isoverview = 0;
	m->overview_input_blocked = false;
	m->workspace_overview_scope = ALL_WORKSPACE;
	m->sel = NULL;
	m->is_in_hotarea = 0;
	m->ov_normal_mode = 0;
	m->ov_tab_layout = 0;
	m->m.x = INT32_MAX;
	m->m.y = INT32_MAX;

	// Temporary pending state used to stage settings while matching rules.
	struct wlr_output_state pending;
	wlr_output_state_init(&pending);
	float scale = 1;
	enum wl_output_transform rr = WL_OUTPUT_TRANSFORM_NORMAL;
	wlr_output_state_set_scale(&pending, scale);
	wlr_output_state_set_transform(&pending, rr);
	wlr_output_state_set_enabled(&pending, true);

	for (ji = 0; ji < config.monitor_rules_count; ji++) {
		r = &config.monitor_rules[ji];

		if (monitor_matches_rule(m, r)) {
			m->m.x = r->x == INT32_MAX ? INT32_MAX : r->x;
			m->m.y = r->y == INT32_MAX ? INT32_MAX : r->y;

			if (apply_rule_to_state(m, r, &pending)) {
				custom_monitor_mode = true;
			}
			break; // Applies only the first matching rule.
		}
	}

	if (!custom_monitor_mode) {
		struct wlr_output_mode *preferred_mode =
			wlr_output_preferred_mode(wlr_output);
		if (preferred_mode) {
			wlr_output_state_set_mode(&pending, preferred_mode);
		} else {
			struct wlr_output_state custom_test_mode;
			wlr_output_state_init(&custom_test_mode);
			wlr_output_state_set_custom_mode(&custom_test_mode, 1920, 1080,
											 60000);
			if (wlr_output_test_state(wlr_output, &custom_test_mode)) {
				wlr_output_state_set_custom_mode(&pending, 1920, 1080, 60000);
			}
			wlr_output_state_finish(&custom_test_mode);
		}
	}

	// ===================================================
	// Builds the final output state including HDR and commits it through the
	// scene.
	// ===================================================
	struct wlr_output_state state;
	wlr_output_state_init(&state);

	// Enable/disable
	if (pending.committed & WLR_OUTPUT_STATE_ENABLED)
		wlr_output_state_set_enabled(&state, pending.enabled);

	// Mode setting
	if (pending.committed & WLR_OUTPUT_STATE_MODE) {
		if (pending.mode_type == WLR_OUTPUT_STATE_MODE_FIXED) {
			wlr_output_state_set_mode(&state, pending.mode);
		} else if (pending.mode_type == WLR_OUTPUT_STATE_MODE_CUSTOM) {
			wlr_output_state_set_custom_mode(&state, pending.custom_mode.width,
											 pending.custom_mode.height,
											 pending.custom_mode.refresh);
		}
	} else {
		// Fallback: use the preferred mode.
		struct wlr_output_mode *pref = wlr_output_preferred_mode(wlr_output);
		if (pref)
			wlr_output_state_set_mode(&state, pref);
	}

	// Scale and transform
	if (pending.committed & WLR_OUTPUT_STATE_SCALE)
		wlr_output_state_set_scale(&state, pending.scale);
	if (pending.committed & WLR_OUTPUT_STATE_TRANSFORM)
		wlr_output_state_set_transform(&state, pending.transform);

	// Adaptive sync (VRR)
	if (pending.committed & WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED)
		wlr_output_state_set_adaptive_sync_enabled(
			&state, pending.adaptive_sync_enabled);

	// HDR settings
	if (m->hdr_enable) {
		output_state_setup_hdr(m, false, &state);
	} else {
		output_enable_hdr(m, &state, false, false);
	}

	// Creates the scene_output if not created yet.
	m->scene_output = wlr_scene_output_create(server.scene, wlr_output);

	// Builds the final commit state through the scene (initializes the
	// swapchain).
	bool has_img_desc =
		(state.committed & WLR_OUTPUT_STATE_IMAGE_DESCRIPTION) ||
		wlr_output->image_description != NULL;
	struct wlr_scene_output_state_options opts = {
		.swapchain = NULL, // Lets the scene create it automatically.
		.color_transform = NULL,
	};
	if (m->icc_transform && !has_img_desc)
		opts.color_transform = m->icc_transform;

	wlr_scene_output_build_state(m->scene_output, &state, &opts);

	wlr_output_commit_state(wlr_output, &state);

	wlr_output_state_finish(&state);
	wlr_output_state_finish(&pending);

	// Adds it to the layout.
	struct wlr_output_layout_output *layout_output;
	if (m->m.x == INT32_MAX || m->m.y == INT32_MAX)
		layout_output =
			wlr_output_layout_add_auto(server.output_layout, wlr_output);
	else
		layout_output = wlr_output_layout_add(server.output_layout, wlr_output,
											  m->m.x, m->m.y);

	wlr_scene_output_layout_add_output(server.scene_layout, layout_output,
									   m->scene_output);

	// Gets the position and effective resolution from the layout, replacing the
	// INT32_MAX "auto placement" sentinel before the nodes below are created.
	wlr_output_layout_get_box(server.output_layout, wlr_output, &m->m);

	// Adds it to the global monitor list.
	wl_list_insert(&server.monitors, &m->link);

	// Initializes Pertag and related state.
	m->pertag = calloc(1, sizeof(Pertag));
	for (int i = 0; i < PERTAG_SLOTS; i++)
		m->pertag->scroller_state[i] = NULL;

	if (server.chvt_backup_tag &&
		regex_match(server.chvt_backup_monitor_name, m->wlr_output->name)) {
		m->tagset[0] = m->tagset[1] =
			(1 << (server.chvt_backup_tag - 1)) & TAGMASK;
		m->pertag->curtag = m->pertag->prevtag = server.chvt_backup_tag;
		server.chvt_backup_tag = 0;
		memset(server.chvt_backup_monitor_name, 0,
			   sizeof(server.chvt_backup_monitor_name));
	} else {
		m->tagset[0] = m->tagset[1] = 1;
		m->pertag->curtag = m->pertag->prevtag = 1;
	}

	for (i = 0; i <= config.tag_num; i++) {
		m->pertag->nmasters[i] = config.default_nmaster;
		m->pertag->mfacts[i] = config.default_mfact;
		m->pertag->ltidxs[i] = &layouts[0];
	}

	// Applies the tag rule.
	parse_tagrule(m);
	dynamic_tag_reconcile();

	if (config.blur) {
		/*
		 * LyrBlur is above root_bg and LyrBg, so the optimized cache contains
		 * the complete output background: root color, wallpaper side bars, and
		 * the background layer surfaces.
		 */
		m->blur = wlr_scene_optimized_blur_create(&server.scene->tree, 0, 0);
		wlr_scene_node_set_position(&m->blur->node, m->m.x, m->m.y);
		wlr_scene_node_reparent(&m->blur->node, server.layers[LyrBlur]);
		wlr_scene_optimized_blur_set_size(m->blur, m->m.width, m->m.height);
	}

	m->special_dim_rect = wlr_scene_rect_create(
		server.layers[LyrSpecialDim], m->m.width, m->m.height,
		(float[4]){0.0f, 0.0f, 0.0f, config.special_dim});
	special_update_dim(m);

	// ext workspace group
	m->ext_group = wlr_ext_workspace_group_handle_v1_create(
		server.ext_workspace_manager, EXT_WORKSPACE_ENABLE_CAPS);
	wlr_ext_workspace_group_handle_v1_output_enter(m->ext_group, m->wlr_output);

	for (i = 1; i <= config.tag_num; i++) {
		add_workspace_by_tag(i, m);
	}

	handle_output_layout_change(NULL, NULL);

	// Sets up the listeners.
	LISTEN(&wlr_output->events.frame, &m->frame, handle_output_frame);
	LISTEN(&wlr_output->events.destroy, &m->destroy, handle_output_destroy);
	LISTEN(&wlr_output->events.request_state, &m->request_state,
		   handle_output_request_state);

	printstatus(IPC_WATCH_ARRANGGE);
}

void handle_output_destroy(struct wl_listener *listener, void *data) {
	Monitor *m = wl_container_of(listener, m, destroy);
	LayerSurface *l = NULL, *tmp = NULL;
	uint32_t i;

	m->iscleanuping = true;
	dynamic_tag_clear_monitor(m);

	/* Disconnect the output from the scene before restoring visibility for
	 * workspace overview. Otherwise, revealing clients can send enter events
	 * to an output that is already being destroyed. */
	wlr_scene_output_destroy(m->scene_output);
	m->scene_output = NULL;

	workspace_overview_monitor_destroy(m);

	Client *c, *ctmp;
	wl_list_for_each_safe(c, ctmp, &server.fadeout_clients, fadeout_link) {
		if (c->mon != m) {
			continue;
		}
		wl_list_remove(&c->fadeout_link);
		wlr_scene_node_destroy(&c->scene->node);
		free(c);
	}
	wl_list_for_each_safe(l, tmp, &server.fadeout_layers, fadeout_link) {
		if (l->mon != m) {
			continue;
		}
		wl_list_remove(&l->fadeout_link);
		wlr_scene_node_destroy(&l->scene->node);
		free(l);
	}

	/* m->layers[i] are intentionally not unlinked */
	for (i = 0; i < LENGTH(m->layers); i++) {
		wl_list_for_each_safe(l, tmp, &m->layers[i], link)
			wlr_layer_surface_v1_destroy(l->layer_surface);
	}

	// clean ext-workspaces grouplab
	wlr_ext_workspace_group_handle_v1_output_leave(m->ext_group, m->wlr_output);
	wlr_ext_workspace_group_handle_v1_destroy(m->ext_group);
	cleanup_workspaces_by_monitor(m);

	wl_list_remove(&m->destroy.link);
	wl_list_remove(&m->frame.link);
	wl_list_remove(&m->link);
	wl_list_remove(&m->request_state.link);
	if (m->lock_surface)
		handle_session_lock_surface_destroy(&m->destroy_lock_surface, NULL);
	m->wlr_output->data = NULL;

	wlr_output_layout_remove(server.output_layout, m->wlr_output);

	monitor_close(m);
	if (m->blur) {
		wlr_scene_node_destroy(&m->blur->node);
		m->blur = NULL;
	}
	if (m->special_dim_rect) {
		wlr_scene_node_destroy(&m->special_dim_rect->node);
		m->special_dim_rect = NULL;
	}
	title_message_bar_finish(m);
	if (m->skip_frame_timeout) {
		monitor_stop_skip_frame_timer(m);
		wl_event_source_remove(m->skip_frame_timeout);
		m->skip_frame_timeout = NULL;
	}
	m->wlr_output->data = NULL;

	cleanup_monitor_dwindle(m);
	cleanup_monitor_scroller(m);
	cleanup_monitor_tab(m);
	cleanup_monitor_tag_ratio_states(m);

	wlr_color_transform_unref(m->icc_transform);
	m->icc_transform = NULL;
	wlr_output_state_finish(&m->pending);
	free(m->pertag);
	free(m);
}

void set_selected_monitor(Monitor *m) { server.selected_monitor = m; }

void monitor_close(Monitor *m) {
	/* update selected_monitor if needed and
	 * move closed monitor's clients to the focused one */
	Client *c = NULL;
	int32_t nmons = wl_list_length(&server.monitors);

	if (server.gesture_drive_mon == m) {
		server.gesture_drive_active = false;
		server.gesture_drive_mon = NULL;
	}

	if (m->isoverview) {
		toggle_overview(&(Arg){0});
	}

	if (!nmons) {
		set_selected_monitor(NULL);
	} else if (m == server.selected_monitor) {
		Monitor *next = NULL;
		Monitor *cand = NULL, *tmp = NULL;
		/* don't switch to disabled monitors */
		wl_list_for_each_safe(cand, tmp, &server.monitors, link) {
			if (cand->wlr_output->enabled) {
				next = cand;
				break;
			}
		}
		set_selected_monitor(next);
	}

	wl_list_for_each(c, &server.clients, link) {
		if (c->mon == m) {

			if (server.selected_monitor == NULL) {
				if (c->foreign_toplevel) {
					wlr_foreign_toplevel_handle_v1_output_leave(
						c->foreign_toplevel, c->mon->wlr_output);
					wlr_foreign_toplevel_handle_v1_destroy(c->foreign_toplevel);
					c->foreign_toplevel = NULL;
				}

				client_set_group_mon(c, NULL);
			} else {
				client_set_group_mon(c, server.selected_monitor);
			}
			// record the oldmonname which is used to restore
			if (c->oldmonname[0] == '\0') {
				client_update_oldmonname_record(c, m);
			}
		}
	}
	if (server.selected_monitor) {
		client_focus(client_focus_top(server.selected_monitor), 1);
		printstatus(IPC_WATCH_ARRANGGE);
	}
}

void handle_output_request_state(struct wl_listener *listener, void *data) {
	/* This ensures nested backends can be resized */
	Monitor *m = wl_container_of(listener, m, request_state);
	const struct wlr_output_event_request_state *event = data;

	if (event->state->committed == WLR_OUTPUT_STATE_MODE) {

		switch (event->state->mode_type) {
		case WLR_OUTPUT_STATE_MODE_FIXED:
			wlr_output_state_set_mode(&m->pending, event->state->mode);
			break;
		case WLR_OUTPUT_STATE_MODE_CUSTOM:
			wlr_output_state_set_custom_mode(&m->pending,
											 event->state->custom_mode.width,
											 event->state->custom_mode.height,
											 event->state->custom_mode.refresh);
			break;
		}
		handle_output_layout_change(NULL, NULL);
		wlr_output_schedule_frame(m->wlr_output);
		return;
	}

	if (!wlr_output_commit_state(m->wlr_output, event->state)) {
		mango_error(false, WLR_ERROR,
					"Backend requested a new state that could not be applied");
	}
}

void create_output(struct wlr_backend *b, void *data) {
	bool *done = data;
	if (*done) {
		return;
	}

	if (wlr_backend_is_wl(b)) {
		wlr_wl_output_create(b);
		*done = true;
	} else if (wlr_backend_is_headless(b)) {
		wlr_headless_add_output(b, 1920, 1080);
		*done = true;
	}
#if WLR_HAS_X11_BACKEND
	else if (wlr_backend_is_x11(b)) {
		wlr_x11_output_create(b);
		*done = true;
	}
#endif
}

void handle_output_layout_change(struct wl_listener *listener, void *data) {
	/*
	 * Called whenever the output layout changes: adding or removing a
	 * monitor, changing an output's mode or position, etc. This is where
	 * the change officially happens and we update geometry, window
	 * positions, focus, and the stored configuration in wlroots'
	 * output-manager implementation.
	 */
	struct wlr_output_configuration_v1 *output_config =
		wlr_output_configuration_v1_create();
	Client *c = NULL;
	struct wlr_output_configuration_head_v1 *config_head;
	Monitor *m = NULL;
	int32_t mon_pos_offsetx, mon_pos_offsety, oldx, oldy;

	/* First remove from the layout the disabled monitors */
	wl_list_for_each(m, &server.monitors, link) {
		if (m->wlr_output->enabled)
			continue;
		config_head = wlr_output_configuration_head_v1_create(output_config,
															  m->wlr_output);
		config_head->state.enabled = 0;

		if (m->only_sleep) {
			continue;
		}
		/* Remove this output from the layout to avoid cursor enter inside
		 * it */
		wlr_output_layout_remove(server.output_layout, m->wlr_output);

		monitor_close(m);
		m->m = m->w = (struct wlr_box){0};
	}
	/* Insert outputs that need to */
	wl_list_for_each(m, &server.monitors, link) {
		if (m->wlr_output->enabled &&
			!wlr_output_layout_get(server.output_layout, m->wlr_output))
			wlr_output_layout_add_auto(server.output_layout, m->wlr_output);
	}

	/* Now that we update the output layout we can get its box */
	wlr_output_layout_get_box(server.output_layout, NULL,
							  &server.scene_geometry);
	dynamic_tag_reconcile();

	wlr_scene_node_set_position(&server.root_bg->node, server.scene_geometry.x,
								server.scene_geometry.y);
	wlr_scene_rect_set_size(server.root_bg, server.scene_geometry.width,
							server.scene_geometry.height);

	/* Make sure the clients are hidden when mango is locked */
	wlr_scene_node_set_position(&server.locked_bg->node,
								server.scene_geometry.x,
								server.scene_geometry.y);
	wlr_scene_rect_set_size(server.locked_bg, server.scene_geometry.width,
							server.scene_geometry.height);

	wl_list_for_each(m, &server.monitors, link) {
		if (!m->wlr_output->enabled)
			continue;
		config_head = wlr_output_configuration_head_v1_create(output_config,
															  m->wlr_output);

		oldx = m->m.x;
		oldy = m->m.y;
		/* Get the effective monitor geometry to use for surfaces */
		wlr_output_layout_get_box(server.output_layout, m->wlr_output, &m->m);
		m->w = m->m;
		mon_pos_offsetx = m->m.x - oldx;
		mon_pos_offsety = m->m.y - oldy;

		wl_list_for_each(c, &server.clients, link) {
#ifdef XWAYLAND
			// When the monitor scale changes, reapply XWayland scaling and
			// reconfigure windows.
			if (client_is_x11(c) && c->mon == m) {
				xwayland_apply_scale(c);
				if (client_surface(c)->mapped)
					resize(c, c->geom, (ResizeOpts){.interact = 0});
			}
#endif
			// floating window position auto adjust the change of monitor
			// position
			if (c->isfloating && c->mon == m) {
				c->geom.x += mon_pos_offsetx;
				c->geom.y += mon_pos_offsety;
				c->float_geom = c->geom;
				if (VISIBLEON(c, m))
					resize(c, c->geom, (ResizeOpts){.interact = 1});
			}

			// restore window to old monitor
			if (c->mon && c->mon != m && client_surface(c)->mapped &&
				strcmp(c->oldmonname, m->wlr_output->name) == 0) {
				client_change_mon(c, m);
			}
		}

		/*
		 must put it under the floating window position adjustment,
		 Otherwise, incorrect floating window calculations will occur here.
		  */
		wlr_scene_output_set_position(m->scene_output, m->m.x, m->m.y);

		if (config.blur && m->blur) {
			wlr_scene_node_set_position(&m->blur->node, m->m.x, m->m.y);
			wlr_scene_optimized_blur_set_size(m->blur, m->m.width, m->m.height);
		}

		special_update_dim(m);

		if (m->lock_surface) {
			struct wlr_scene_tree *scene_tree = m->lock_surface->surface->data;
			wlr_scene_node_set_position(&scene_tree->node, m->m.x, m->m.y);
			wlr_session_lock_surface_v1_configure(m->lock_surface, m->m.width,
												  m->m.height);
		}

		/* Calculate the effective monitor geometry to use for clients */
		arrange_layers(m);
		/* Don't move clients to the left output when plugging monitors */
		arrange(m, false, false);
		/* make sure fullscreen clients have the right size */
		if ((c = client_focus_top(m)) && c->isfullscreen)
			resize(c, m->m, (ResizeOpts){.interact = 0});

		config_head->state.x = m->m.x;
		config_head->state.y = m->m.y;

		if (!server.selected_monitor)
			set_selected_monitor(m);
	}

	if (server.selected_monitor &&
		server.selected_monitor->wlr_output->enabled) {
		wl_list_for_each(c, &server.clients, link) {
			if (!c->mon && client_surface(c)->mapped) {
				c->mon = server.selected_monitor;
				reset_foreign_tolevel(c, NULL, c->mon);
			}
			if (c->tags == 0 && !c->is_in_scratchpad) {
				c->tags = server.selected_monitor
							  ->tagset[server.selected_monitor->seltags];
				set_size_per(server.selected_monitor, c, false);
			}
		}
		client_focus(client_focus_top(server.selected_monitor), 1);
		if (server.selected_monitor->lock_surface) {
			client_notify_enter(server.selected_monitor->lock_surface->surface,
								wlr_seat_get_keyboard(server.seat));
			client_activate_surface(
				server.selected_monitor->lock_surface->surface, 1);
		}
	}

	/* FIXME: figure out why the cursor image is at 0,0 after turning all
	 * the monitors on.
	 * Move the cursor image where it used to be. It does not generate a
	 * wl_pointer.motion event for the clients, it's only the image what
	 * it's at the wrong position after all. */
	wlr_cursor_move(server.cursor, NULL, 0, 0);

	wl_list_for_each(m, &server.monitors, link) {
		if (m->wlr_output->enabled)
			workspace_overview_monitor_changed(m);
	}

	wlr_output_manager_v1_set_configuration(server.output_manager,
											output_config);

	/* Updates xdg-output details after layout changes. */
	xdg_output_update_all();

#ifdef XWAYLAND
	/* XWayland's output list may have changed (hotplug, DPMS or a config
	 * reload). Reapply the primary output selected by the monitor rules. */
	xwayland_primary_update();
#endif
}

void handle_output_manager_apply(struct wl_listener *listener, void *data) {
	struct wlr_output_configuration_v1 *config = data;
	output_manager_apply_or_test(config, 0);
}

void output_manager_apply_or_test(struct wlr_output_configuration_v1 *config,
								  int32_t test) {
	/*
	 * Called when a client such as wlr-randr requests a change in output
	 * configuration. This is only one way that the layout can be changed,
	 * so any Monitor information should be updated by updatemons() after an
	 * output_layout.change event, not here.
	 */
	struct wlr_output_configuration_head_v1 *config_head;
	int32_t ok = 1;

	wl_list_for_each(config_head, &config->heads, link) {
		struct wlr_output *wlr_output = config_head->state.output;
		Monitor *m = wlr_output->data;
		struct wlr_output_state state;

		/* Ensure displays previously disabled by
		 * wlr-output-power-management-v1 are properly handled*/
		m->only_sleep = 0;

		wlr_output_state_init(&state);
		wlr_output_state_set_enabled(&state, config_head->state.enabled);
		if (!config_head->state.enabled)
			goto apply_or_test;

		if (config_head->state.mode)
			wlr_output_state_set_mode(&state, config_head->state.mode);
		else
			wlr_output_state_set_custom_mode(
				&state, config_head->state.custom_mode.width,
				config_head->state.custom_mode.height,
				config_head->state.custom_mode.refresh);

		wlr_output_state_set_transform(&state, config_head->state.transform);
		wlr_output_state_set_scale(&state, config_head->state.scale);

		m->vrr_enable_failed = false;
		if (config_head->state.adaptive_sync_enabled) {
			enable_adaptive_sync(m, &state);
		} else {
			disable_adaptive_sync(m, &state);
		}

	apply_or_test:
		ok &= test ? wlr_output_test_state(wlr_output, &state)
				   : wlr_output_commit_state(wlr_output, &state);

		/* Don't move monitors if position wouldn't change, this to avoid
		 * wlroots marking the output as manually configured.
		 * wlr_output_layout_add does not like disabled outputs */
		if (!test && wlr_output->enabled &&
			(m->m.x != config_head->state.x || m->m.y != config_head->state.y))
			wlr_output_layout_add(server.output_layout, wlr_output,
								  config_head->state.x, config_head->state.y);

		wlr_output_state_finish(&state);
	}

	if (ok)
		wlr_output_configuration_v1_send_succeeded(config);
	else
		wlr_output_configuration_v1_send_failed(config);
	wlr_output_configuration_v1_destroy(config);

	handle_output_layout_change(NULL, NULL);
}

void handle_output_manager_test(struct wl_listener *listener, void *data) {
	struct wlr_output_configuration_v1 *config = data;
	output_manager_apply_or_test(config, 1);
}

void handle_output_power_manager_set_mode(struct wl_listener *listener,
										  void *data) {
	struct wlr_output_power_v1_set_mode_event *event = data;
	Monitor *m = event->output->data;

	if (!m)
		return;

	wlr_output_state_set_enabled(&m->pending, event->mode);
	mango_output_commit(m);
	m->only_sleep = !event->mode;
	handle_output_layout_change(NULL, NULL);
}

void monitor_stop_skip_frame_timer(Monitor *m) {
	if (m->skip_frame_timeout)
		wl_event_source_timer_update(m->skip_frame_timeout, 0);
	m->skiping_frame = false;
	m->resizing_count_pending = 0;
	m->resizing_count_current = 0;
}

int monitor_skip_frame_timeout_callback(void *data) {
	Monitor *m = data;
	Client *c, *tmp;

	wl_list_for_each_safe(c, tmp, &server.clients, link) {
		c->configure_serial = 0;
	}

	monitor_stop_skip_frame_timer(m);
	wlr_output_schedule_frame(m->wlr_output);

	return 1;
}

void monitor_check_skip_frame_timeout(Monitor *m) {
	if (m->skiping_frame &&
		m->resizing_count_pending == m->resizing_count_current) {
		return;
	}

	if (m->skip_frame_timeout) {
		m->resizing_count_current = m->resizing_count_pending;
		m->skiping_frame = true;
		wl_event_source_timer_update(m->skip_frame_timeout, 100); // 100ms
	}
}

void handle_output_frame(struct wl_listener *listener, void *data) {
	Monitor *m = wl_container_of(listener, m, frame);
	Client *c = NULL, *tmp = NULL;
	LayerSurface *l = NULL, *tmpl = NULL;
	int32_t i;
	struct wl_list *layer_list;
	struct timespec now;
	bool need_more_frames = false;
	bool resizing_on_this_mon = false;
	bool resize_ignore_skip_frame;

	if (server.session && !server.session->active) {
		return;
	}

	if (!m->wlr_output->enabled || !server.allow_frame_scheduling)
		return;

	m->frame_serial++;
	resize_ignore_skip_frame = m->resize_ignore_skip_frame;
	m->resize_ignore_skip_frame = false;

	// Draws layers and fade-out effects.
	for (i = 0; i < LENGTH(m->layers); i++) {
		layer_list = &m->layers[i];
		wl_list_for_each_safe(l, tmpl, layer_list, link) {
			need_more_frames = layer_draw_frame(l) || need_more_frames;
		}
	}
	wl_list_for_each_safe(c, tmp, &server.fadeout_clients, fadeout_link) {
		need_more_frames = client_draw_fadeout_frame(c) || need_more_frames;
	}

	wl_list_for_each_safe(l, tmpl, &server.fadeout_layers, fadeout_link) {
		need_more_frames = layer_draw_fadeout_frame(l) || need_more_frames;
	}
	wl_list_for_each(c, &server.clients, link) {
		need_more_frames = client_draw_frame(c) || need_more_frames;

		if (!c->force_render && c->configure_serial &&
			client_is_rendered_on_mon(c, m))
			resizing_on_this_mon = true;
	}
	if (!config.animations && !server.grab_client && !need_more_frames &&
		resizing_on_this_mon && !resize_ignore_skip_frame) {
		monitor_check_skip_frame_timeout(m);
		goto skip;
	}

	if (m->skiping_frame) {
		monitor_stop_skip_frame_timer(m);
	}

	/* WSOV nodes are shared scene nodes; every output must refresh before
	 * commit. */
	if (workspace_overview_is_active())
		workspace_overview_prepare_output_frame(m);

	mango_scene_output_commit(m->scene_output, &m->pending);

skip:
	// Sends frame-done notifications.
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(m->scene_output, &now);

	// If more frames are needed, ensure the next frame is scheduled.
	if (need_more_frames && server.allow_frame_scheduling) {
		request_fresh_all_monitors();
	}
}

void check_vrr_enable(Client *c) {
	Monitor *m = c && c->mon ? c->mon : server.selected_monitor;

	if (!m)
		return;

	if (!c && m && !m->iscleanuping && m->is_vrr_enabling &&
		!m->vrr_global_enable) {
		disable_adaptive_sync(m, &m->pending);
		mango_output_commit(m);
		return;
	}

	if (!c)
		return;

	if (VISIBLEON(c, c->mon) && c->vrr_only_fullscreen && c->isfullscreen &&
		!c->mon->is_vrr_enabling && !c->mon->vrr_enable_failed) {
		enable_adaptive_sync(c->mon, &m->pending);
		mango_output_commit(m);
		return;
	}

	if (!c->mon->is_vrr_enabling && c->mon->vrr_global_enable &&
		!c->mon->vrr_enable_failed) {
		enable_adaptive_sync(c->mon, &m->pending);
		mango_output_commit(m);
	} else if (c->mon->is_vrr_enabling && !c->mon->vrr_global_enable &&
			   (!c->vrr_only_fullscreen || !c->isfullscreen)) {
		disable_adaptive_sync(c->mon, &m->pending);
		mango_output_commit(m);
	}
}

/*
 * Output / Monitor: output creation/destruction, mode/adaptive sync/ICC,
 * output manager protocol, rendering, and frame-skip control.
 */
static void do_renderer_recreate(void *data) {
	struct wlr_renderer *old_drw = server.renderer;
	struct wlr_allocator *old_alloc = server.allocator;
	struct Monitor *m = NULL;

	server.recreate_renderer_source = NULL;

	if (!(server.renderer = fx_renderer_create(server.backend)))
		die("couldn't recreate renderer");

	if (!(server.allocator =
			  wlr_allocator_autocreate(server.backend, server.renderer)))
		die("couldn't recreate allocator");

	wl_list_remove(&server.gpu_reset_listener.link);
	wl_signal_add(&server.renderer->events.lost, &server.gpu_reset_listener);

	wlr_compositor_set_renderer(server.compositor, server.renderer);

	wl_list_for_each(m, &server.monitors, link) {
		wlr_output_init_render(m->wlr_output, server.allocator,
							   server.renderer);
	}

	wlr_allocator_destroy(old_alloc);
	wlr_renderer_destroy(old_drw);
}

void handle_renderer_lost(struct wl_listener *listener, void *data) {
	if (server.recreate_renderer_source)
		return;

	mango_error(true, WLR_DEBUG, "gpu reset");

	server.recreate_renderer_source =
		wl_event_loop_add_idle(server.event_loop, do_renderer_recreate, NULL);
}

void setgaps(int32_t oh, int32_t ov, int32_t ih, int32_t iv) {
	if (!server.selected_monitor)
		return;
	if (server.selected_monitor->pertag &&
		is_special_active(server.selected_monitor)) {
		server.selected_monitor->special_gappoh = MANGO_MAX(oh, 0);
		server.selected_monitor->special_gappov = MANGO_MAX(ov, 0);
		server.selected_monitor->special_gappih = MANGO_MAX(ih, 0);
		server.selected_monitor->special_gappiv = MANGO_MAX(iv, 0);
	} else {
		server.selected_monitor->gappoh = MANGO_MAX(oh, 0);
		server.selected_monitor->gappov = MANGO_MAX(ov, 0);
		server.selected_monitor->gappih = MANGO_MAX(ih, 0);
		server.selected_monitor->gappiv = MANGO_MAX(iv, 0);
	}
	arrange(server.selected_monitor, false, false);
}
