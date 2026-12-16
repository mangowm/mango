#ifndef __MANAGE_MONITOR_STATE_H__
#define __MANAGE_MONITOR_STATE_H__ 1

#include "mango/common/types.h"
#include <stdbool.h>
#include <stdint.h>

struct wlr_output;
struct wlr_output_state;

typedef struct SavedMonitorState SavedMonitorState;

SavedMonitorState *monitor_state_cache_lookup(struct wlr_output *output);

void monitor_state_cache_apply_output_state(
	Monitor *m, SavedMonitorState *state,
	struct wlr_output_state *output_state);

bool monitor_state_cache_restore(Monitor *m, SavedMonitorState *state);

bool monitor_state_cache_save(Monitor *m);

bool monitor_state_cache_set_enabled(const char *spec, bool enabled,
									 bool only_sleep);

bool monitor_state_cache_toggle_enabled(const char *spec,
										bool only_sleep_when_disabled);

void monitor_state_cache_cleanup(void);

#endif
