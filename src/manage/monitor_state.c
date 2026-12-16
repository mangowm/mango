#include "mango/manage/monitor_state.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/layout/layout.h"
#include "mango/manage/monitor.h"
#include <stdlib.h>
#include <string.h>
#include <wlr/backend/drm.h>
#include <wlr/types/wlr_output.h>

#define MONITOR_STATE_CACHE_LIMIT 3

struct SavedMonitorState {
	bool used;
	uint64_t saved_at;

	char *name;
	char *make;
	char *model;
	char *serial;

	uint32_t current_tag;
	int32_t layout_ids[PERTAG_SLOTS];

	bool enabled;
	bool only_sleep;
};

struct MonitorStateCache {
	struct SavedMonitorState slots[MONITOR_STATE_CACHE_LIMIT];
	uint64_t next_saved_at;
	size_t count;
};

static bool optional_string_equal(const char *a, const char *b) {
	bool a_empty = !a || !a[0];
	bool b_empty = !b || !b[0];
	if (a_empty || b_empty)
		return a_empty && b_empty;
	return strcmp(a, b) == 0;
}

static bool monitor_state_output_is_supported(struct wlr_output *output) {
	/*
	 * Headless, nested Wayland and nested X11 outputs do not identify a
	 * physical display. Their EDID-like identity fields are commonly empty,
	 * so allowing them into the cache makes unrelated outputs share state.
	 */
	return output && wlr_output_is_drm(output);
}

static bool
monitor_state_identity_matches(const struct SavedMonitorState *state,
							   const struct wlr_output *output) {
	/*
	 * A serial makes the EDID identity unique across connector changes. Without
	 * one, identical monitors cannot be distinguished by EDID, so the connector
	 * name must be part of the key to avoid restoring one monitor's state onto
	 * another. EDID identity fields use null and empty interchangeably.
	 */
	bool has_serial = output->serial && output->serial[0];
	return optional_string_equal(state->serial, output->serial) &&
		   optional_string_equal(state->make, output->make) &&
		   optional_string_equal(state->model, output->model) &&
		   (has_serial || optional_string_equal(state->name, output->name));
}

static void reset_saved_state(struct SavedMonitorState *state) {
	if (!state)
		return;
	free(state->name);
	free(state->make);
	free(state->model);
	free(state->serial);
	memset(state, 0, sizeof(*state));
}

static struct MonitorStateCache *monitor_state_cache_ensure(void) {
	if (server.monitor_state_cache)
		return server.monitor_state_cache;

	server.monitor_state_cache = calloc(1, sizeof(*server.monitor_state_cache));
	return server.monitor_state_cache;
}

static struct SavedMonitorState *
monitor_state_cache_find(struct wlr_output *output) {
	struct MonitorStateCache *cache = server.monitor_state_cache;
	if (!cache || !monitor_state_output_is_supported(output))
		return NULL;

	for (size_t i = 0; i < MONITOR_STATE_CACHE_LIMIT; i++) {
		if (cache->slots[i].used &&
			monitor_state_identity_matches(&cache->slots[i], output))
			return &cache->slots[i];
	}
	return NULL;
}

static void monitor_state_cache_evict_oldest(void) {
	struct MonitorStateCache *cache = server.monitor_state_cache;
	if (!cache)
		return;

	struct SavedMonitorState *oldest = NULL;
	for (size_t i = 0; i < MONITOR_STATE_CACHE_LIMIT; i++) {
		struct SavedMonitorState *state = &cache->slots[i];
		if (state->used && (!oldest || state->saved_at < oldest->saved_at))
			oldest = state;
	}
	if (!oldest)
		return;

	reset_saved_state(oldest);
	cache->count--;
}

SavedMonitorState *monitor_state_cache_lookup(struct wlr_output *output) {
	return monitor_state_cache_find(output);
}

static bool copy_string(char **dst, const char *src) {
	char *copy = src ? strdup(src) : NULL;
	if (src && !copy)
		return false;
	free(*dst);
	*dst = copy;
	return true;
}

static bool save_monitor_identity(struct SavedMonitorState *state,
								  struct wlr_output *output) {
	return copy_string(&state->name, output->name) &&
		   copy_string(&state->make, output->make) &&
		   copy_string(&state->model, output->model) &&
		   copy_string(&state->serial, output->serial);
}

bool monitor_state_cache_save(Monitor *m) {
	if (!m || !m->pertag || !monitor_state_output_is_supported(m->wlr_output))
		return false;

	struct MonitorStateCache *cache = monitor_state_cache_ensure();
	if (!cache)
		return false;

	struct SavedMonitorState *state = monitor_state_cache_find(m->wlr_output);
	if (state) {
		reset_saved_state(state);
		cache->count--;
	} else {
		for (size_t i = 0; i < MONITOR_STATE_CACHE_LIMIT; i++) {
			if (!cache->slots[i].used) {
				state = &cache->slots[i];
				break;
			}
		}
		if (!state && cache->count >= MONITOR_STATE_CACHE_LIMIT) {
			monitor_state_cache_evict_oldest();
			for (size_t i = 0; i < MONITOR_STATE_CACHE_LIMIT; i++) {
				if (!cache->slots[i].used) {
					state = &cache->slots[i];
					break;
				}
			}
		}
	}
	if (!state)
		return false;

	if (!save_monitor_identity(state, m->wlr_output)) {
		reset_saved_state(state);
		return false;
	}

	state->used = true;
	state->saved_at = ++cache->next_saved_at;
	cache->count++;
	state->current_tag = m->pertag->curtag;
	state->enabled = m->wlr_output->enabled;
	state->only_sleep = m->only_sleep;
	for (uint32_t tag = 0; tag < PERTAG_SLOTS; tag++) {
		const Layout *layout = m->pertag->ltidxs[tag];
		state->layout_ids[tag] = layout ? layout->id : -1;
	}
	return true;
}

void monitor_state_cache_apply_output_state(
	Monitor *m, SavedMonitorState *state,
	struct wlr_output_state *output_state) {
	if (!m || !state || !state->used || !output_state)
		return;

	bool enabled = state->enabled && !state->only_sleep;
	wlr_output_state_set_enabled(output_state, enabled);
	m->only_sleep = enabled ? 0 : state->only_sleep;
}

bool monitor_state_cache_restore(Monitor *m, SavedMonitorState *state) {
	if (!m || !m->pertag || !state || !state->used)
		return false;

	uint32_t current_tag = state->current_tag;
	if (current_tag < 1 || current_tag > (uint32_t)config.tag_num)
		current_tag = 1;
	m->tagset[0] = m->tagset[1] = 1u << (current_tag - 1);
	m->seltags = 0;
	m->pertag->curtag = m->pertag->prevtag = current_tag;

	for (uint32_t tag = 0; tag <= (uint32_t)config.tag_num; tag++) {
		int32_t layout_id = state->layout_ids[tag];
		if (layout_id < 0)
			continue;
		for (size_t i = 0; i < LENGTH(layouts); i++) {
			if (layouts[i].id == layout_id) {
				m->pertag->ltidxs[tag] = &layouts[i];
				break;
			}
		}
	}

	struct MonitorStateCache *cache = server.monitor_state_cache;
	state->used = false;
	reset_saved_state(state);
	if (cache && cache->count > 0)
		cache->count--;
	return true;
}

bool monitor_state_cache_set_enabled(const char *spec, bool enabled,
									 bool only_sleep) {
	struct MonitorStateCache *cache = server.monitor_state_cache;
	if (!cache || !spec)
		return false;

	bool matched = false;
	for (size_t i = 0; i < MONITOR_STATE_CACHE_LIMIT; i++) {
		struct SavedMonitorState *state = &cache->slots[i];
		if (!state->used ||
			!match_output_spec((char *)spec, state->name, state->make,
							   state->model, state->serial))
			continue;
		state->enabled = enabled;
		state->only_sleep = enabled ? false : only_sleep;
		matched = true;
	}
	return matched;
}

bool monitor_state_cache_toggle_enabled(const char *spec,
										bool only_sleep_when_disabled) {
	struct MonitorStateCache *cache = server.monitor_state_cache;
	if (!cache || !spec)
		return false;

	bool matched = false;
	for (size_t i = 0; i < MONITOR_STATE_CACHE_LIMIT; i++) {
		struct SavedMonitorState *state = &cache->slots[i];
		if (!state->used ||
			!match_output_spec((char *)spec, state->name, state->make,
							   state->model, state->serial))
			continue;
		state->enabled = !state->enabled;
		state->only_sleep = state->enabled ? false : only_sleep_when_disabled;
		matched = true;
	}
	return matched;
}

void monitor_state_cache_cleanup(void) {
	struct MonitorStateCache *cache = server.monitor_state_cache;
	if (!cache)
		return;

	for (size_t i = 0; i < MONITOR_STATE_CACHE_LIMIT; i++)
		reset_saved_state(&cache->slots[i]);
	free(cache);
	server.monitor_state_cache = NULL;
}
