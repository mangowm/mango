#ifndef __MANAGE_MONITOR_STATE_H__
#define __MANAGE_MONITOR_STATE_H__ 1

#include "mango/common/types.h"
#include <stdbool.h>
#include <stdint.h>

struct wlr_output;

typedef struct SavedMonitorState SavedMonitorState;

SavedMonitorState *monitor_state_cache_lookup(struct wlr_output *output);

bool monitor_state_cache_restore(Monitor *m, SavedMonitorState *state);

bool monitor_state_cache_save(Monitor *m);

void monitor_state_cache_cleanup(void);

#endif
