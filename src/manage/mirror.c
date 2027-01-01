#include "mango/manage/mirror.h"
#include "mango/common/log.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/config/parse.h"
#include "mango/manage/monitor.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/session.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/util/transform.h>

typedef struct Mirror {
	struct wl_list link;
	struct wlr_output *output;
	struct wlr_output *source;
	struct wlr_buffer *buffer;
	int32_t mode;
	bool dirty;
	struct wl_listener frame;
	struct wl_listener request_state;
	struct wl_listener destroy;
	struct wl_listener source_commit;
	struct wl_listener source_destroy;
} Mirror;

typedef struct MirrorOverride {
	struct wl_list link;
	char *output_name;
	char *source_spec;
	int32_t mode;
} MirrorOverride;

static struct wl_list mirrors = {&mirrors, &mirrors};
static struct wl_list overrides = {&overrides, &overrides};
static struct wl_event_source *sync_source;

int32_t mirror_mode_from_name(const char *name) {
	if (!strcasecmp(name, "fit"))
		return MIRROR_FIT;
	if (!strcasecmp(name, "fill"))
		return MIRROR_FILL;
	if (!strcasecmp(name, "stretch"))
		return MIRROR_STRETCH;
	return -1;
}

static bool output_matches_spec(char *spec, struct wlr_output *output) {
	static Monitor probe;
	probe.wlr_output = output;
	return match_monitor_spec(spec, &probe);
}

static const ConfigMonitorRule *output_rule(struct wlr_output *output) {
	static Monitor probe;
	probe.wlr_output = output;
	for (int32_t i = 0; i < config.monitor_rules_count; i++) {
		if (monitor_matches_rule(&probe, &config.monitor_rules[i]))
			return &config.monitor_rules[i];
	}
	return NULL;
}

static MirrorOverride *find_override(const char *output_name) {
	MirrorOverride *o;
	wl_list_for_each(o, &overrides, link) {
		if (!strcmp(o->output_name, output_name))
			return o;
	}
	return NULL;
}

static char *wanted_source(struct wlr_output *output, int32_t *mode) {
	MirrorOverride *o = find_override(output->name);
	if (o) {
		*mode = o->mode;
		return o->source_spec;
	}
	const ConfigMonitorRule *rule = output_rule(output);
	if (rule && rule->mirror) {
		*mode = rule->mirror_mode;
		return rule->mirror;
	}
	return NULL;
}

static Monitor *find_source(char *spec, struct wlr_output *output) {
	Monitor *m;
	if (!spec)
		return NULL;
	wl_list_for_each(m, &server.monitors, link) {
		if (m->wlr_output != output && !m->iscleanuping &&
			(m->wlr_output->enabled || m->only_sleep) &&
			match_monitor_spec(spec, m))
			return m;
	}
	return NULL;
}

static void mirror_drop_buffer(Mirror *mirror) {
	if (mirror->buffer)
		wlr_buffer_unlock(mirror->buffer);
	mirror->buffer = NULL;
}

static void mirror_damage(Mirror *mirror) {
	mirror->dirty = true;
	wlr_output_schedule_frame(mirror->output);
}

static struct wlr_box mirror_box(int32_t mode, int32_t sw, int32_t sh,
								 int32_t dw, int32_t dh) {
	struct wlr_box box = {0, 0, dw, dh};
	if (mode == MIRROR_STRETCH || sw <= 0 || sh <= 0)
		return box;

	bool wider = (int64_t)sw * dh > (int64_t)sh * dw;

	bool match_width = mode == MIRROR_FIT ? wider : !wider;

	if (match_width)
		box.height = (int32_t)(((int64_t)dw * sh + sw / 2) / sw);
	else
		box.width = (int32_t)(((int64_t)dh * sw + sh / 2) / sh);

	box.x = (dw - box.width) / 2;
	box.y = (dh - box.height) / 2;
	return box;
}

static void mirror_render(Mirror *mirror) {
	struct wlr_output *output = mirror->output;
	struct wlr_output_state state;
	wlr_output_state_init(&state);

	struct wlr_render_pass *pass =
		wlr_output_begin_render_pass(output, &state, NULL);
	if (!pass) {
		wlr_output_state_finish(&state);
		return;
	}

	wlr_render_pass_add_rect(pass,
							 &(struct wlr_render_rect_options){
								 .box = {0, 0, output->width, output->height},
								 .color = {0.0f, 0.0f, 0.0f, 1.0f},
								 .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
							 });

	struct wlr_output *source = mirror->source;
	struct wlr_texture *texture = NULL;
	if (source && source->enabled && mirror->buffer)
		texture = wlr_texture_from_buffer(server.renderer, mirror->buffer);

	if (texture) {
		int32_t sw = texture->width, sh = texture->height;
		if (source->transform & WL_OUTPUT_TRANSFORM_90) {
			sw = texture->height;
			sh = texture->width;
		}

		int dw, dh;
		wlr_output_transformed_resolution(output, &dw, &dh);
		struct wlr_box box = mirror_box(mirror->mode, sw, sh, dw, dh);
		wlr_box_transform(
			&box, &box, wlr_output_transform_invert(output->transform), dw, dh);

		enum wl_output_transform transform = wlr_output_transform_compose(
			wlr_output_transform_invert(source->transform), output->transform);

		wlr_render_pass_add_texture(
			pass, &(struct wlr_render_texture_options){
					  .texture = texture,
					  .dst_box = box,
					  .transform = transform,
					  .filter_mode = WLR_SCALE_FILTER_BILINEAR,
				  });
	}

	if (wlr_render_pass_submit(pass) && wlr_output_commit_state(output, &state))
		mirror->dirty = false;

	wlr_texture_destroy(texture);
	wlr_output_state_finish(&state);
}

static void handle_mirror_frame(struct wl_listener *listener, void *data) {
	Mirror *mirror = wl_container_of(listener, mirror, frame);

	if (server.session && !server.session->active)
		return;
	if (mirror->dirty && mirror->output->enabled &&
		server.allow_frame_scheduling)
		mirror_render(mirror);
}

static void handle_source_commit(struct wl_listener *listener, void *data) {
	Mirror *mirror = wl_container_of(listener, mirror, source_commit);
	const struct wlr_output_event_commit *event = data;
	const struct wlr_output_state *state = event->state;
	bool changed = false;

	if (state->committed & WLR_OUTPUT_STATE_BUFFER) {
		mirror_drop_buffer(mirror);
		mirror->buffer = wlr_buffer_lock(state->buffer);
		changed = true;
	}
	if ((state->committed & WLR_OUTPUT_STATE_ENABLED) && !state->enabled) {
		mirror_drop_buffer(mirror);
		changed = true;
	}
	if (state->committed & WLR_OUTPUT_STATE_TRANSFORM)
		changed = true;

	if (changed)
		mirror_damage(mirror);
}

static void mirror_detach_source(Mirror *mirror) {
	mirror_drop_buffer(mirror);
	if (!mirror->source)
		return;
	wl_list_remove(&mirror->source_commit.link);
	wl_list_remove(&mirror->source_destroy.link);
	wlr_output_lock_software_cursors(mirror->source, false);
	wlr_output_lock_attach_render(mirror->source, false);
	mirror->source = NULL;
}

static void handle_source_destroy(struct wl_listener *listener, void *data) {
	Mirror *mirror = wl_container_of(listener, mirror, source_destroy);
	mirror_detach_source(mirror);
	mirror_damage(mirror);
	mirror_schedule_sync();
}

static void mirror_attach_source(Mirror *mirror, Monitor *source) {
	struct wlr_output *output = source->wlr_output;

	mirror->source = output;
	LISTEN(&output->events.commit, &mirror->source_commit,
		   handle_source_commit);
	LISTEN(&output->events.destroy, &mirror->source_destroy,
		   handle_source_destroy);

	wlr_output_lock_software_cursors(output, true);
	wlr_output_lock_attach_render(output, true);

	if (source->scene_output && output->enabled) {
		wlr_damage_ring_add_whole(&source->scene_output->damage_ring);
		wlr_output_update_needs_frame(output);
		wlr_output_schedule_frame(output);
	}
	mirror_damage(mirror);
}

static void mirror_free(Mirror *mirror) {
	mirror_detach_source(mirror);
	wl_list_remove(&mirror->frame.link);
	wl_list_remove(&mirror->request_state.link);
	wl_list_remove(&mirror->destroy.link);
	wl_list_remove(&mirror->link);
	free(mirror);
}

static void handle_mirror_destroy(struct wl_listener *listener, void *data) {
	Mirror *mirror = wl_container_of(listener, mirror, destroy);
	mirror_free(mirror);
}

static void handle_mirror_request_state(struct wl_listener *listener,
										void *data) {
	Mirror *mirror = wl_container_of(listener, mirror, request_state);
	const struct wlr_output_event_request_state *event = data;
	if (wlr_output_commit_state(mirror->output, event->state))
		mirror_damage(mirror);
}

static void mirror_start(Monitor *m, Monitor *source, int32_t mode) {
	struct wlr_output *output = m->wlr_output;
	Mirror *mirror = ecalloc(1, sizeof(*mirror));

	if (output->image_description) {
		struct wlr_output_state state;
		wlr_output_state_init(&state);
		wlr_output_state_set_image_description(&state, NULL);
		wlr_output_commit_state(output, &state);
		wlr_output_state_finish(&state);
	}

	mango_error(false, WLR_INFO, "Mirroring %s onto %s",
				source->wlr_output->name, output->name);

	handle_output_destroy(&m->destroy, NULL);

	mirror->output = output;
	mirror->mode = mode;
	wl_list_insert(&mirrors, &mirror->link);
	LISTEN(&output->events.frame, &mirror->frame, handle_mirror_frame);
	LISTEN(&output->events.request_state, &mirror->request_state,
		   handle_mirror_request_state);
	LISTEN(&output->events.destroy, &mirror->destroy, handle_mirror_destroy);

	mirror_attach_source(mirror, source);
}

static void mirror_stop(Mirror *mirror) {
	struct wlr_output *output = mirror->output;

	mango_error(false, WLR_INFO, "Stopped mirroring onto %s", output->name);
	mirror_free(mirror);
	handle_new_output(NULL, output);
}

static void mirror_sync(void *data) {
	Mirror *mirror, *tmp;
	Monitor *m, *source;
	int32_t mode = MIRROR_FIT;

	sync_source = NULL;

	wl_list_for_each_safe(mirror, tmp, &mirrors, link) {
		source =
			find_source(wanted_source(mirror->output, &mode), mirror->output);
		if (!source) {
			mirror_stop(mirror);
			continue;
		}
		if (mirror->source != source->wlr_output) {
			mirror_detach_source(mirror);
			mirror_attach_source(mirror, source);
		}
		if (mirror->mode != mode) {
			mirror->mode = mode;
			mirror_damage(mirror);
		}
	}

	bool started;
	do {
		started = false;
		wl_list_for_each(m, &server.monitors, link) {
			if (!m->wlr_output->enabled)
				continue;
			source =
				find_source(wanted_source(m->wlr_output, &mode), m->wlr_output);
			if (source) {
				mirror_start(m, source, mode);
				started = true;
				break;
			}
		}
	} while (started);
}

void mirror_schedule_sync(void) {
	if (!sync_source)
		sync_source =
			wl_event_loop_add_idle(server.event_loop, mirror_sync, NULL);
}

void mirror_reapply_rules(void) {
	Mirror *mirror;
	wl_list_for_each(mirror, &mirrors, link) {
		const ConfigMonitorRule *rule = output_rule(mirror->output);
		if (!rule)
			continue;

		struct wlr_output_state state;
		wlr_output_state_init(&state);
		wlr_output_state_set_transform(&state, rule->rr);
		if (rule->width > 0 && rule->height > 0 && rule->refresh > 0) {
			struct wlr_output_mode *mode = NULL;
			if (!rule->custom)
				mode = get_nearest_output_mode(mirror->output, rule->width,
											   rule->height, rule->refresh);
			if (mode)
				wlr_output_state_set_mode(&state, mode);
			else if (rule->custom || wlr_output_is_headless(mirror->output))
				wlr_output_state_set_custom_mode(
					&state, rule->width, rule->height,
					(int32_t)(rule->refresh * 1000 + 0.5f));
		}
		if (wlr_output_commit_state(mirror->output, &state))
			mirror_damage(mirror);
		wlr_output_state_finish(&state);
	}
}

void mirror_renderer_reset(void) {
	Mirror *mirror;
	wl_list_for_each(mirror, &mirrors, link) {
		mirror_drop_buffer(mirror);
		wlr_output_init_render(mirror->output, server.allocator,
							   server.renderer);
		mirror_damage(mirror);
	}
}

static struct wlr_output *find_output(char *spec) {
	Mirror *mirror;
	Monitor *m;
	if (!spec)
		return NULL;
	wl_list_for_each(mirror, &mirrors, link) {
		if (output_matches_spec(spec, mirror->output))
			return mirror->output;
	}
	wl_list_for_each(m, &server.monitors, link) {
		if (match_monitor_spec(spec, m))
			return m->wlr_output;
	}
	return NULL;
}

static void set_override(struct wlr_output *output, const char *source_spec,
						 int32_t mode) {
	MirrorOverride *o = find_override(output->name);
	if (!o) {
		o = ecalloc(1, sizeof(*o));
		o->output_name = strdup(output->name);
		wl_list_insert(&overrides, &o->link);
	}
	free(o->source_spec);
	o->source_spec = source_spec ? strdup(source_spec) : NULL;
	o->mode = mode;
	mirror_schedule_sync();
}

int32_t mirror_monitor(const Arg *arg) {
	struct wlr_output *output = find_output(arg->v);
	int32_t mode = MIRROR_FIT;

	if (arg->v3 && *arg->v3 && strcmp(arg->v3, "0"))
		mode = mirror_mode_from_name(arg->v3);

	if (!output || mode < 0 || !find_source(arg->v2, output)) {
		mango_error(true, WLR_ERROR,
					"mirror_monitor: need a connected output, a different "
					"enabled source that is not a mirror, and fit, fill or "
					"stretch");
		return 0;
	}

	set_override(output, arg->v2, mode);
	return 0;
}

int32_t unmirror_monitor(const Arg *arg) {
	struct wlr_output *output = find_output(arg->v);
	if (output)
		set_override(output, NULL, MIRROR_FIT);
	return 0;
}

int32_t toggle_mirror_monitor(const Arg *arg) {
	struct wlr_output *output = find_output(arg->v);
	Mirror *mirror;

	if (!output)
		return 0;
	wl_list_for_each(mirror, &mirrors, link) {
		if (mirror->output == output)
			return unmirror_monitor(arg);
	}
	return mirror_monitor(arg);
}
