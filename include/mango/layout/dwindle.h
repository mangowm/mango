#ifndef __DWINDLE_H__
#define __DWINDLE_H__

#include "mango/common/types.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct DwindleNode DwindleNode;
struct DwindleNode {
	bool is_split;
	bool split_h;
	bool split_locked;
	bool custom_leaf_split_h;
	float ratio;
	float drag_init_ratio;
	int32_t container_x;
	int32_t container_y;
	int32_t container_w;
	int32_t container_h;
	DwindleNode *parent;
	DwindleNode *first;
	DwindleNode *second;
	Client *client;
};

DwindleNode *dwindle_new_leaf(Client *c);

int count_block_items(DwindleNode *node, bool split_h);
int get_block_path_and_ratios(DwindleNode *target, bool split_h,
							  DwindleNode ***path, float **p);
DwindleNode *dwindle_find_leaf(DwindleNode *node, Client *c);
DwindleNode *dwindle_first_leaf(DwindleNode *node);
DwindleNode *dwindle_last_leaf(DwindleNode *node);
/* Appends the leaves under node to out[], in order (first subtree before
 * second). Returns the new count. Never writes more than cap entries. */
int32_t dwindle_collect_leaves(DwindleNode *node, DwindleNode **out,
							   int32_t count, int32_t cap);
void dwindle_free_tree(DwindleNode *node);
void dwindle_remove(DwindleNode **root, Client *c);
void dwindle_insert(DwindleNode **root, Client *new_c, Client *focused,
					float ratio, bool as_first, bool split_h, bool lock);
void dwindle_assign(DwindleNode *node, int32_t ax, int32_t ay, int32_t aw,
					int32_t ah, int32_t gap_h, int32_t gap_v);
void dwindle_move_next_to(Client *c, Client *target, float ratio, int32_t dir);
void dwindle_swap_clients(Client *c1, Client *c2);
void dwindle_resize_client(Monitor *m, Client *c);
void dwindle_resize_client_step(Monitor *m, Client *c, int32_t dx, int32_t dy);
void dwindle_remove_client_in_tag(Monitor *m, uint32_t tag, Client *c);
void dwindle_replace_client_in_tag(Monitor *m, uint32_t tag, Client *old,
								   Client *new);
void dwindle_insert_with_config(DwindleNode **root, Client *new_c,
								Client *focused, float ratio);
void dwindle(Monitor *m);
void cleanup_monitor_dwindle(Monitor *m);

// Counts nodes in the same direction (N_old).
#endif
