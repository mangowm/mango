#ifndef __MANAGE_MIRROR_H__
#define __MANAGE_MIRROR_H__ 1

#include "mango/dispatch/bind.h"
#include <stdint.h>

enum mirror_mode {
	MIRROR_FIT,		/* keep aspect ratio, black bars */
	MIRROR_FILL,	/* keep aspect ratio, crop the edges */
	MIRROR_STRETCH, /* ignore aspect ratio */
};

int32_t mirror_mode_from_name(const char *name);

void mirror_schedule_sync(void);

void mirror_reapply_rules(void);

void mirror_renderer_reset(void);

int32_t mirror_monitor(const Arg *arg);
int32_t unmirror_monitor(const Arg *arg);
int32_t toggle_mirror_monitor(const Arg *arg);

#endif
