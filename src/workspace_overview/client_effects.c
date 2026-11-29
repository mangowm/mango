#include "mango/workspace_overview/client_effects.h"

struct wsov_live_effects *
wsov_live_effects_create(struct wlr_scene_tree *parent, struct Client *client) {
	(void)parent;
	(void)client;
	return NULL;
}

bool wsov_live_effects_has_border(struct wsov_live_effects *effects) {
	(void)effects;
	return false;
}

void wsov_live_effects_apply_surface(struct wsov_live_effects *effects,
									 struct wlr_scene_buffer *buffer,
									 double scale) {
	(void)effects;
	(void)buffer;
	(void)scale;
}

void wsov_live_effects_update(struct wsov_live_effects *effects,
							  const struct wlr_box *window_box,
							  const struct wlr_box *monitor_clip,
							  double scale) {
	(void)effects;
	(void)window_box;
	(void)monitor_clip;
	(void)scale;
}

void wsov_live_effects_destroy(struct wsov_live_effects *effects) {
	(void)effects;
}
