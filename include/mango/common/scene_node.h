#ifndef __MANGO_COMMON_SCENE_NODE_H__
#define __MANGO_COMMON_SCENE_NODE_H__ 1

#include <scenefx/types/wlr_scene.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>

struct wlr_scene_node;

/* Payload for wlr_scene_node.data. */
typedef struct MangoSceneNode {
	uint32_t type; /* client kind: XDGShell / X11 / LayerShell / ... */
	void *owner;   /* Client / LayerSurface / MangoBarDecoration / ... */
	bool ignore_hit;
	struct wl_listener destroy;
} MangoSceneNode;

/* Allocates a payload for `node`, freed when the node is destroyed. */
MangoSceneNode *mango_scene_node_set(struct wlr_scene_node *node, uint32_t type,
									 void *owner);

/* Nearest payload on `node` or one of its ancestors, or NULL if there is
 * none. */
MangoSceneNode *mango_scene_node_find(struct wlr_scene_node *node);

/* Toggle the pointer-transparency flag of `node`'s payload. No-op when the
 * node carries no payload. */
void mango_scene_node_set_ignore_hit(struct wlr_scene_node *node,
									 bool ignore_hit);

/* Current value of the pointer-transparency flag; false without a payload. */
bool mango_scene_node_get_ignore_hit(struct wlr_scene_node *node);

/*
 * Read-only equivalent of wlr_scene_node_at(): returns the topmost node that
 * accepts pointer input at (lx, ly), skipping any subtree whose payload has
 * ignore_hit set. `nx` / `ny` receive node-local coordinates and may be NULL.
 */
struct wlr_scene_node *mango_scene_node_at(struct wlr_scene_node *node,
										   double lx, double ly, double *nx,
										   double *ny);

void mango_scene_buffer_set_geometry(struct wlr_scene_buffer *buffer,
									 bool enabled, int32_t x, int32_t y,
									 const struct wlr_fbox *src, int32_t width,
									 int32_t height,
									 enum wlr_scale_filter_mode filter_mode);

/*
 * Scene rectangles require premultiplied colors, while mango's configured and
 * computed colors use straight alpha. These wrappers perform that conversion
 * at the wlroots boundary.
 */
struct wlr_scene_rect *mango_scene_rect_create(struct wlr_scene_tree *parent,
											   int width, int height,
											   const float color[4]);
void mango_scene_rect_set_color(struct wlr_scene_rect *rect,
								const float color[4]);

#endif
