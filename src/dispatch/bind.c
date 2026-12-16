#include "mango/dispatch/bind.h"
#include "mango/animation/client.h"
#include "mango/common/log.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/config/parse.h"
#include "mango/draw/title-message-bar.h"
#include "mango/ext-protocol/ext-workspace.h"
#include "mango/ext-protocol/foreign-toplevel.h"
#include "mango/ext-protocol/xdg-activation.h"
#include "mango/input/device.h"
#include "mango/input/keyboard.h"
#include "mango/input/pointer.h"
#include "mango/input/seat.h"
#include "mango/ipc/ipc.h"
#include "mango/layout/arrange.h"
#include "mango/layout/dwindle.h"
#include "mango/layout/layout.h"
#include "mango/layout/overview.h"
#include "mango/layout/scroll.h"
#include "mango/layout/tag_ratio.h"
#include "mango/manage/client.h"
#include "mango/manage/misc.h"
#include "mango/manage/monitor.h"
#include "mango/manage/monitor_state.h"
#include "mango/manage/tab.h"
#include "mango/overview/overview.h"
#include "mango/workspace_overview/workspace_overview.h"
#include <fcntl.h>
#include <unistd.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/multi.h>
#include <wlr/backend/session.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_group.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
#include <wordexp.h>

/* Return the 1-based tag called name on monitor m, or 0 if there is none. */
static uint32_t tag_on_monitor(const char *name, Monitor *m) {
	uint32_t tag;

	for (tag = 1; tag <= (uint32_t)config.tag_num; tag++) {
		if (strcmp(get_name_from_tag(tag, m), name) == 0)
			return tag;
	}
	return 0;
}

/* Find the tag called name. With mon_spec only the matching monitor is
 * searched; without it the selected monitor goes first, then the others. */
static uint32_t find_tag_by_name(const char *name, const char *mon_spec,
								 Monitor **mon) {
	Monitor *m;
	uint32_t tag;

	if (mon_spec && *mon_spec) {
		wl_list_for_each(m, &server.monitors, link) {
			if (match_monitor_spec((char *)mon_spec, m) &&
				(tag = tag_on_monitor(name, m))) {
				*mon = m;
				return tag;
			}
		}
		return 0;
	}

	if ((tag = tag_on_monitor(name, server.selected_monitor))) {
		*mon = server.selected_monitor;
		return tag;
	}
	wl_list_for_each(m, &server.monitors, link) {
		if (m != server.selected_monitor && m->wlr_output->enabled &&
			(tag = tag_on_monitor(name, m))) {
			*mon = m;
			return tag;
		}
	}
	return 0;
}

int32_t bind_to_view(const Arg *arg) {
	Arg named;

	if (!server.selected_monitor)
		return 0;

	if (arg->v) {
		Monitor *m;
		uint32_t tag = find_tag_by_name(arg->v, arg->v2, &m);

		if (!tag)
			return 0;
		if (m != server.selected_monitor)
			focus_monitor(&(Arg){.v = m->wlr_output->name, .i = UNDIR});
		named = (Arg){.ui = 1 << (tag - 1), .i = 0};
		arg = &named;
	}
	uint32_t target = arg->ui;

	if (config.view_current_to_back &&
		server.selected_monitor->pertag->curtag &&
		(target & TAGMASK) ==
			(server.selected_monitor
				 ->tagset[server.selected_monitor->seltags])) {
		if (server.selected_monitor->pertag->prevtag)
			target = 1 << (server.selected_monitor->pertag->prevtag - 1);
		else
			// prevtag==0: previous view was the special workspace,
			// decide by the other tagset
			target = (server.selected_monitor
						  ->tagset[server.selected_monitor->seltags ^ 1] &
					  TAG0_MASK)
						 ? TAG0_MASK
						 : 0;
	}

	if (!config.view_current_to_back &&
		(target & TAGMASK) ==
			(server.selected_monitor
				 ->tagset[server.selected_monitor->seltags])) {
		return 0;
	}

	if ((int32_t)target == INT_MIN &&
		server.selected_monitor->pertag->curtag == 0) {
		if (config.view_current_to_back &&
			server.selected_monitor->pertag->prevtag)
			target = 1 << (server.selected_monitor->pertag->prevtag - 1);
		else
			target = 0;
	}

	// TAG0_MASK is INT_MIN too; handle it before the all-tags branch
	if (target == TAG0_MASK) {
		client_switch_view(&(Arg){.ui = target, .i = arg->i}, true);
		return 0;
	}

	if (target == 0 || (int32_t)target == INT_MIN) {
		client_switch_view(&(Arg){.ui = ~0 & TAGMASK, .i = arg->i}, false);
	} else {
		client_switch_view(&(Arg){.ui = target, .i = arg->i}, true);
	}
	return 0;
}

int32_t change_vt(const Arg *arg) {
	struct timespec ts;

	server.allow_frame_scheduling = false;

	wlr_session_change_vt(server.session, arg->ui);

	ts.tv_sec = 0;
	ts.tv_nsec = 100000000;
	nanosleep(&ts, NULL);

	server.allow_frame_scheduling = true;
	return 1;
}

int32_t create_virtual_output(const Arg *arg) {
	if (!wlr_backend_is_multi(server.backend)) {
		mango_error(true, WLR_ERROR, "Expected a multi backend");
		return 0;
	}

	if (arg->v != NULL) {
		Monitor *m;
		wl_list_for_each(m, &server.monitors, link) {
			if (strcmp(m->wlr_output->name, arg->v) == 0) {
				mango_error(true, WLR_ERROR, "Output '%s' already exists",
							arg->v);
				return 0;
			}
		}
	}

	bool done = false;
	server.pending_headless_output_name = arg->v;
	wlr_multi_for_each_backend(server.backend, create_output, &done);
	server.pending_headless_output_name = NULL;

	if (!done) {
		mango_error(true, WLR_ERROR, "Failed to create virtual output");
		return 0;
	}

	if (arg->v) {
		mango_error(true, WLR_INFO, "Virtual output '%s' created", arg->v);
	} else {
		mango_error(true, WLR_INFO, "Virtual output created");
	}
	return 0;
}

int32_t destroy_all_virtual_output(const Arg *arg) {
	if (!wlr_backend_is_multi(server.backend)) {
		mango_error(true, WLR_ERROR, "Expected a multi backend");
		return 0;
	}

	Monitor *m, *tmp;
	wl_list_for_each_safe(m, tmp, &server.monitors, link) {
		if (wlr_output_is_headless(m->wlr_output)) {
			wlr_output_destroy(m->wlr_output);
			mango_error(true, WLR_INFO, "Virtual output destroyed");
		}
	}
	return 0;
}

int32_t reset_gaps(const Arg *arg) {
	if (server.selected_monitor && is_special_active(server.selected_monitor)) {
		setgaps(config.special_gappoh, config.special_gappov,
				config.special_gappih, config.special_gappiv);
	} else {
		setgaps(config.gappoh, config.gappov, config.gappih, config.gappiv);
	}
	return 0;
}

int32_t exchange_client(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c || c->isfloating)
		return 0;

	if ((c->isfullscreen || c->ismaximizescreen) && !is_scroller_layout(c->mon))
		return 0;

	Client *tc = direction_select(arg);
	tc = get_focused_stack_client(tc, arg->tc);

	if (!tc)
		return 0;

	client_exchange(c, tc);
	return 0;
}

int32_t move_client(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c || !c->mon || c->isfloating)
		return 0;

	if ((c->isfullscreen || c->ismaximizescreen) && !is_scroller_layout(c->mon))
		return 0;

	Client *tc = direction_select(arg);

	if (!tc) {
		client_jump_to_monitor(c, monitor_from_direction(arg->i), arg->i);
	} else if (tc->mon != c->mon) {
		client_move_to_monitor(c, tc, arg->i);
	} else if (tc->mon->pertag->ltidxs[get_mon_curtag(tc->mon)]->id ==
			   DWINDLE) {
		dwindle_move_next_to(c, tc, config.dwindle_split_ratio, arg->i);
	} else {
		tc = get_focused_stack_client(tc, c);
		client_exchange(c, tc);
	}

	if (config.warpcursor)
		pointer_warp_to_client(c);
	return 0;
}

int32_t exchange_stack_client(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	Client *tc = NULL;
	if (!c || c->isfloating || c->isfullscreen || c->ismaximizescreen)
		return 0;
	if (arg->i == NEXT) {
		tc = get_next_stack_client(c, false, false);
	} else {
		tc = get_next_stack_client(c, true, false);
	}
	if (tc)
		client_exchange(c, tc);
	return 0;
}

bool view_shift_tag(const Arg *arg, int dir);
bool view_shift_tag_have_client(const Arg *arg, int dir);

int32_t focus_direction(const Arg *arg) {

	if (!server.selected_monitor)
		return 0;

	Client *sel = server.selected_monitor->sel;
	if (!config.focus_cross_monitor && !server.selected_monitor->isoverview &&
		is_monocle_layout(server.selected_monitor) && sel && !sel->isfloating &&
		(arg->i == LEFT || arg->i == RIGHT)) {
		Client *tab_target = tab_get_adjacent_member(sel, arg->i == RIGHT);
		if (tab_target) {
			client_focus(tab_target, 1);
			if (config.warpcursor)
				pointer_warp_to_client(tab_target);
			return 0;
		}
		Arg a = *arg;
		a.i = (arg->i == LEFT) ? PREV : NEXT;
		return focus_stack(&a);
	}

	Client *c = NULL;
	c = direction_select(arg);

	if (c && c->mon != server.selected_monitor && !config.focus_cross_monitor)
		return 0;

	if (c && !server.selected_monitor->isoverview) {
		if (c->mon != server.selected_monitor) {
			Monitor *m = c->mon;
			c = client_focus_top(m);
			if (!c)
				return 0;
			set_selected_monitor(m);
		} else {
			c = get_focused_stack_client(c, arg->tc);
		}
	}
	if (c) {
		client_focus(c, 1);
		if (config.warpcursor)
			pointer_warp_to_client(c);
	} else {
		// no cross-tag/monitor jumps inside the special workspace
		if (!is_special_active(server.selected_monitor)) {
			if (config.focus_cross_tag) {
				if (arg->i == LEFT || arg->i == UP)
					view_shift_tag_have_client(&(Arg){0}, -1);
				if (arg->i == RIGHT || arg->i == DOWN)
					view_shift_tag_have_client(&(Arg){0}, 1);
			} else if (config.focus_cross_monitor) {
				focus_monitor(arg);
			}
		}
	}
	return 0;
}

int32_t focus_window_or_workspace(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	if (server.selected_monitor->isoverview)
		return 0;

	Client *c = NULL;

	c = direction_select(arg);
	if (!server.selected_monitor->isoverview)
		c = get_focused_stack_client(c, arg->tc);
	if (c && c->mon == server.selected_monitor) {
		client_focus(c, 1);
		if (config.warpcursor)
			pointer_warp_to_client(c);
		return 0;
	}

	if (!is_special_active(server.selected_monitor)) {
		int dir = arg->i;

		if (dir == LEFT || dir == UP) {
			if (!view_shift_tag_have_client(&(Arg){0}, -1))
				view_shift_tag(&(Arg){0}, -1);
		} else if (dir == RIGHT || dir == DOWN) {
			if (!view_shift_tag_have_client(&(Arg){0}, 1))
				view_shift_tag(&(Arg){0}, 1);
		}
	}

	return 0;
}

void client_group_join(Client *need_join_client, Client *need_replace_client) {
	Monitor *oldmon = NULL;

	if (!need_join_client || !need_join_client->mon)
		return;

	if (!need_replace_client || !need_replace_client->mon)
		return;

	if (need_join_client == need_replace_client)
		return;

	if (need_join_client->mon->isoverview)
		return;

	if (client_is_group_member(need_join_client)) {
		group_leave(&(Arg){.tc = need_join_client});
	}

	if (need_join_client->mon != need_replace_client->mon) {
		oldmon = need_join_client->mon;
		need_join_client->mon = need_replace_client->mon;
	}

	if (!client_is_group_member(need_replace_client)) {
		need_replace_client->is_group_focus = true;
	}

	need_join_client->group_next = need_replace_client;

	if (need_replace_client->group_prev) {
		need_replace_client->group_prev->group_next = need_join_client;
	}

	need_join_client->group_prev = need_replace_client->group_prev;

	need_replace_client->group_prev = need_join_client;

	client_focus_group_member(need_join_client);
	client_sync_tiled_hint(need_join_client);
	arrange(need_join_client->mon, false, false);

	// oldmon may already be destroyed.
	if (oldmon) {
		arrange(oldmon, false, false);
	}
}

int32_t group_join(const Arg *arg) {

	if (!server.selected_monitor)
		return 0;

	Client *need_join_client = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!need_join_client || !need_join_client->mon)
		return 0;

	if (need_join_client->mon->isoverview)
		return 0;

	client_group_join(need_join_client, direction_select(arg));

	return 0;
}

bool client_group_leave(Client *tc) {
	if (!tc || !tc->mon || !tc->is_group_focus)
		return false;
	if (!client_is_group_member(tc))
		return false;

	if (tc->mon->isoverview)
		return false;

	bool was_visible = tc->tag_visible;
	Client *rc = tc->group_next ? tc->group_next : tc->group_prev;

	client_focus_group_member(rc);
	client_group_detach(tc);

	tc->is_group_focus = false;
	tc->mon = rc->mon;
	client_unpark(tc, rc);
	/* rc stays focused: put tc right behind it in the focus stack. */
	wl_list_remove(&tc->flink);
	wl_list_insert(rc->flink.next, &tc->flink);

	tc->tag_visible = was_visible;
	client_update_visibility(tc);

	if (!client_is_group_member(rc)) {
		rc->is_group_focus = false;
	}

	return true;
}

int32_t group_leave(const Arg *arg) {

	if (!server.selected_monitor)
		return 0;
	Client *tc = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (client_group_leave(tc))
		arrange(tc->mon, false, false);

	return 0;
}

int32_t focus_last(const Arg *arg) {
	Client *c = NULL;
	Client *tc = NULL;
	bool begin = false;
	uint32_t target = 0;

	wl_list_for_each(c, &server.focus_stack, flink) {
		if (c->iskilling || c->isminimized || c->isunglobal ||
			!client_surface(c)->mapped || client_is_unmanaged(c) ||
			client_is_x11_popup(c))
			continue;

		if (server.selected_monitor && !server.selected_monitor->sel) {
			tc = c;
			break;
		}

		if (server.selected_monitor && c == server.selected_monitor->sel &&
			!begin) {
			begin = true;
			continue;
		}

		if (begin) {
			tc = c;
			break;
		}
	}

	if (!tc || !client_surface(tc)->mapped)
		return 0;

	if ((int32_t)tc->tags > 0) {
		client_focus(tc, 1);
		target = get_tags_first_tag(tc->tags);
		client_switch_view(&(Arg){.ui = target}, true);
	}
	return 0;
}

int32_t toggle_trackpad_enable(const Arg *arg) {
	config.disable_trackpad = !config.disable_trackpad;
	return 0;
}

int32_t focus_monitor(const Arg *arg) {
	Client *c = NULL;
	Monitor *m = NULL;
	Monitor *tm = NULL;

	if (arg->i == MON_NEXT || arg->i == MON_PREV) {
		tm = monitor_from_cycle(arg->i);
	} else if (arg->i != UNDIR) {
		tm = monitor_from_direction(arg->i);
	} else if (arg->v) {
		wl_list_for_each(m, &server.monitors, link) {
			if (!m->wlr_output->enabled) {
				continue;
			}
			if (match_monitor_spec(arg->v, m)) {
				tm = m;
				break;
			}
		}
	} else {
		return 0;
	}

	if (!tm || !tm->wlr_output->enabled || tm == server.selected_monitor)
		return 0;

	set_selected_monitor(tm);
	if (config.warpcursor) {
		pointer_warp_to_monitor(server.selected_monitor);
	}
	c = arg->tc ? arg->tc : client_focus_top(server.selected_monitor);
	if (!c) {
		server.selected_monitor->sel = NULL;
		mango_seat_pointer_notify_clear_focus(server.seat);
		mango_seat_keyboard_notify_clear_focus(server.seat);
		client_focus(NULL, 0);
	} else
		client_focus(c, 1);

	return 0;
}

int32_t focus_stack(const Arg *arg) {
	Client *sel = arg->tc ? arg->tc : client_focus_top(server.selected_monitor);
	Client *tc = NULL;

	if (!sel)
		return 0;

	tc = get_next_stack_client(sel, arg->i != NEXT, arg->i2);

	if (!tc)
		return 0;

	client_focus(tc, 1);
	if (config.warpcursor)
		pointer_warp_to_client(tc);
	return 0;
}

/*
 * overcircle: opens/cycles overview (centered tab layout)
 * - not in overview: enters overview
 * - already in overview: cycles windows of the current monitor in insertion
 * order and rearranges.
 */
int32_t over_circle(const Arg *arg) {
	if (!server.selected_monitor || server.grab_client)
		return 0;

	Client *sel = arg->tc ? arg->tc : server.selected_monitor->sel;

	bool next = arg->i == OVERCIRCLE_NEXT || arg->i == OVERCIRCLE_CURRENT_NEXT;
	bool current =
		arg->i == OVERCIRCLE_CURRENT_NEXT || arg->i == OVERCIRCLE_CURRENT_PREV;

	if (server.selected_monitor->isoverview &&
		!server.selected_monitor->is_jump_mode &&
		!server.selected_monitor->ov_normal_mode && sel) {
		server.selected_monitor->ov_tab_layout = 1;
		Client *tc = next ? get_next_stack_client(sel, false, false)
						  : get_next_stack_client(sel, true, false);
		if (!tc)
			return 0;

		client_focus(tc, 1);

		arrange(server.selected_monitor, true, false);
		return 0;
	}

	server.selected_monitor->ov_tab_layout = 1;
	toggle_overview(&(Arg){.tc = arg->tc, .i = current});
	if (!server.selected_monitor->isoverview)
		server.selected_monitor->ov_tab_layout = 0;
	return 0;
}

int32_t group_focus(const Arg *arg) {
	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c || !c->mon)
		return 0;

	if (!client_is_group_member(c)) {
		return 0;
	}

	if (c->mon->isoverview)
		return 0;

	Client *tc = NULL;

	if (arg->i == NEXT) {
		tc = c->group_next;
	} else {
		tc = c->group_prev;
	}

	if (!tc)
		return 0;

	client_focus_group_member(tc);
	arrange(tc->mon, false, false);
	return 0;
}

int32_t inc_nmaster(const Arg *arg) {
	if (!arg || !server.selected_monitor)
		return 0;
	uint32_t tag = get_mon_curtag(server.selected_monitor);
	server.selected_monitor->pertag->nmasters[tag] =
		MANGO_MAX(server.selected_monitor->pertag->nmasters[tag] + arg->i, 0);
	arrange(server.selected_monitor, false, false);
	return 0;
}

int32_t increase_gaps(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	setgaps(server.selected_monitor->gappoh + arg->i,
			server.selected_monitor->gappov + arg->i,
			server.selected_monitor->gappih + arg->i,
			server.selected_monitor->gappiv + arg->i);
	return 0;
}

int32_t increase_inner_gap(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	setgaps(server.selected_monitor->gappoh, server.selected_monitor->gappov,
			server.selected_monitor->gappih + arg->i,
			server.selected_monitor->gappiv + arg->i);
	return 0;
}

int32_t increase_outer_gap(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	setgaps(server.selected_monitor->gappoh + arg->i,
			server.selected_monitor->gappov + arg->i,
			server.selected_monitor->gappih, server.selected_monitor->gappiv);
	return 0;
}

int32_t increase_inner_horizontal_gap(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	setgaps(server.selected_monitor->gappoh, server.selected_monitor->gappov,
			server.selected_monitor->gappih + arg->i,
			server.selected_monitor->gappiv);
	return 0;
}

int32_t increase_inner_vertical_gap(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	setgaps(server.selected_monitor->gappoh, server.selected_monitor->gappov,
			server.selected_monitor->gappih,
			server.selected_monitor->gappiv + arg->i);
	return 0;
}

int32_t increase_outer_horizontal_gap(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	setgaps(server.selected_monitor->gappoh + arg->i,
			server.selected_monitor->gappov, server.selected_monitor->gappih,
			server.selected_monitor->gappiv);
	return 0;
}

int32_t increase_outer_vertical_gap(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	setgaps(server.selected_monitor->gappoh,
			server.selected_monitor->gappov + arg->i,
			server.selected_monitor->gappih, server.selected_monitor->gappiv);
	return 0;
}

int32_t set_master_factor(const Arg *arg) {
	float f;

	if (!arg || !server.selected_monitor ||
		!server.selected_monitor->pertag
			 ->ltidxs[get_mon_curtag(server.selected_monitor)]
			 ->arrange)
		return 0;
	f = arg->f < 1.0
			? arg->f + server.selected_monitor->pertag
						   ->mfacts[get_mon_curtag(server.selected_monitor)]
			: arg->f - 1.0;
	if (f < 0.1 || f > 0.9)
		return 0;

	tag_ratio_state_set_master_mfact(
		server.selected_monitor, get_mon_curtag(server.selected_monitor), f);
	arrange(server.selected_monitor, false, false);
	return 0;
}

int32_t kill_client(const Arg *arg) {
	Client *c =
		arg->tc
			? arg->tc
			: (server.selected_monitor ? server.selected_monitor->sel : NULL);
	if (c) {
		if (arg->i == FORCE) {
			client_pending_force_kill(c);
		} else {
			pending_kill_client(c);
		}
	}
	return 0;
}

int32_t smart_kill_client(const Arg *arg) {
	Client *c =
		arg->tc
			? arg->tc
			: (server.selected_monitor ? server.selected_monitor->sel : NULL);
	if (!c || !c->mon)
		return 0;

	if (client_only_in_one_tag(c)) {
		pending_kill_client(c);
		return 0;
	}

	uint32_t view_tags = c->mon->tagset[c->mon->seltags] & TAGMASK;
	uint32_t remaining_tags = c->tags & ~view_tags;
	if (!remaining_tags) {
		pending_kill_client(c);
		return 0;
	}

	c->tags = remaining_tags;
	client_reparent_group(c);
	client_focus(client_focus_top(server.selected_monitor), 1);
	arrange(c->mon, false, false);
	workspace_overview_client_tags_changed(c);
	return 0;
}

int32_t move_resize(const Arg *arg) {
	Client *c = NULL;
	MangoBarDecoration *bar = NULL;

	if (server.cursor_mode != CurNormal && server.cursor_mode != CurPressed)
		return 0;

	node_at_point(server.cursor->x, server.cursor->y, NULL, &c, NULL, &bar,
				  NULL, NULL);
	if (!c && bar && !bar->is_tab)
		c = bar->node_data;
	pointer_begin_move_resize(c, arg->ui, server.cursor->x, server.cursor->y,
							  0);
	return 0;
}

int32_t move_window(const Arg *arg) {
	Client *c =
		arg->tc
			? arg->tc
			: (server.selected_monitor ? server.selected_monitor->sel : NULL);
	if (!c || c->isfullscreen)
		return 0;
	if (!c->isfloating)
		client_set_floating(c, 1, false);

	switch (arg->ui) {
	case NUM_TYPE_MINUS:
		c->geom.x -= arg->i;
		break;
	case NUM_TYPE_PLUS:
		c->geom.x += arg->i;
		break;
	default:
		c->geom.x = arg->i;
		break;
	}

	switch (arg->ui2) {
	case NUM_TYPE_MINUS:
		c->geom.y -= arg->i2;
		break;
	case NUM_TYPE_PLUS:
		c->geom.y += arg->i2;
		break;
	default:
		c->geom.y = arg->i2;
		break;
	}

	c->iscustomsize = 1;
	c->float_geom = c->geom;
	resize(c, c->geom, (ResizeOpts){.interact = 0});
	return 0;
}

int32_t quit(const Arg *arg) {
	wl_display_terminate(server.display);
	return 0;
}

int32_t resize_window(const Arg *arg) {
	Client *c =
		arg->tc
			? arg->tc
			: (server.selected_monitor ? server.selected_monitor->sel : NULL);
	int32_t offsetx = 0, offsety = 0;

	if (!c || c->isfullscreen || c->ismaximizescreen)
		return 0;

	int32_t animations_state_backup = config.animations;
	if (!c->isfloating)
		config.animations = 0;

	if (ISTILED(c)) {
		switch (arg->ui) {
		case NUM_TYPE_MINUS:
			offsetx = -arg->i;
			break;
		case NUM_TYPE_PLUS:
			offsetx = arg->i;
			break;
		default:
			offsetx = arg->i;
			break;
		}

		switch (arg->ui2) {
		case NUM_TYPE_MINUS:
			offsety = -arg->i2;
			break;
		case NUM_TYPE_PLUS:
			offsety = arg->i2;
			break;
		default:
			offsety = arg->i2;
			break;
		}
		resize_tile_client(c, false, offsetx, offsety);
		config.animations = animations_state_backup;
		return 0;
	}

	switch (arg->ui) {
	case NUM_TYPE_MINUS:
		c->geom.width -= arg->i;
		break;
	case NUM_TYPE_PLUS:
		c->geom.width += arg->i;
		break;
	default:
		c->geom.width = arg->i;
		break;
	}

	switch (arg->ui2) {
	case NUM_TYPE_MINUS:
		c->geom.height -= arg->i2;
		break;
	case NUM_TYPE_PLUS:
		c->geom.height += arg->i2;
		break;
	default:
		c->geom.height = arg->i2;
		break;
	}

	c->iscustomsize = 1;
	c->float_geom = c->geom;
	resize(c, c->geom, (ResizeOpts){.interact = 0});
	config.animations = animations_state_backup;
	return 0;
}

int32_t restore_minimized(const Arg *arg) {
	if (server.selected_monitor && server.selected_monitor->isoverview)
		return 0;

	Client *c = NULL;
	Client *focused =
		server.selected_monitor ? server.selected_monitor->sel : NULL;
	if (!focused && server.selected_monitor)
		focused = client_focus_top(server.selected_monitor);

	/* 1. If focused window or any shown scratchpad exists, evict it */
	if (focused && SCRATCHPAD_SHOWN(focused)) {
		c = focused;
	} else {
		Client *tc = NULL;
		wl_list_for_each(tc, &server.clients, link) {
			if ((tc->mon == server.selected_monitor ||
				 config.scratchpad_cross_monitor) &&
				SCRATCHPAD_SHOWN(tc)) {
				c = tc;
				break;
			}
		}
	}

	/* 2. Otherwise, find a minimized window to restore */
	if (!c) {
		wl_list_for_each(c, &server.clients, link) {
			if (c->isminimized && !c->isnamedscratchpad)
				break;
		}
		if (&c->link == &server.clients)
			c = NULL;
	}

	if (!c)
		return 0;

	bool isfloating_before_scratchpad = c->isfloating_before_scratchpad;

	/* Clear scratchpad & minimized state */
	c->is_in_scratchpad = 0;
	c->isfloating_before_scratchpad = 0;
	c->isnamedscratchpad = 0;
	client_pending_minimized_state(c, 0);
	c->iscustomsize = 0;

	/* Restore to the tag where a window currently is focused */
	c->tags =
		(focused && focused != c && focused->tags)
			? focused->tags
			: server.selected_monitor->tagset[server.selected_monitor->seltags];
	c->oldtags = c->tags;
	c->mon = server.selected_monitor;

	c->is_pending_open_animation = true;
	client_set_floating(c, isfloating_before_scratchpad, true);
	client_update_border_color(c);
	client_focus(c, 1);
	workspace_overview_client_tags_changed(c);
	pointer_warp_to_client(c);
	return 0;
}

int32_t set_layout(const Arg *arg) {
	int32_t jk;
	if (!server.selected_monitor)
		return 0;

	for (jk = 0; jk < LENGTH(layouts); jk++) {
		if (strcmp(layouts[jk].name, arg->v) == 0) {
			server.selected_monitor->pertag
				->ltidxs[get_mon_curtag(server.selected_monitor)] =
				&layouts[jk];
			clear_fullscreen_and_maximized_state(server.selected_monitor);
			arrange(server.selected_monitor, false, false);
			printstatus(IPC_WATCH_ARRANGGE);
			return 0;
		}
	}
	return 0;
}

int32_t set_key_mode(const Arg *arg) {
	snprintf(server.key_mode.mode, sizeof(server.key_mode.mode), "%.27s",
			 arg->v);
	if (strcmp(server.key_mode.mode, "default") == 0) {
		server.key_mode.isdefault = true;
	} else {
		server.key_mode.isdefault = false;
	}
	printstatus(IPC_WATCH_KEYMODE);
	return 1;
}

int32_t set_proportion(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	if (server.selected_monitor->isoverview ||
		!is_scroller_layout(server.selected_monitor))
		return 0;

	if (server.selected_monitor->visible_tiling_clients == 1 &&
		!config.scroller_ignore_proportion_single)
		return 0;

	Client *tc = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!tc)
		return 0;

	tc = scroll_get_stack_head_client(tc);
	if (!tc)
		return 0;

	Monitor *m = tc->mon;
	uint32_t tag = get_mon_curtag(m);
	struct TagScrollerState *st = m->pertag->scroller_state[tag];
	struct ScrollerStackNode *node = NULL;

	if (st)
		node = find_scroller_node(st, tc);

	if (node)
		node->scroller_proportion = arg->f;
	tc->scroller_proportion = arg->f;

	uint32_t max_client_width =
		m->w.width - 2 * config.scroller_structs - config.gappih;
	tc->geom.width = max_client_width * arg->f;

	arrange(m, false, false);
	return 0;
}

int32_t switch_proportion_preset(const Arg *arg) {
	float target_proportion = 0;
	if (!server.selected_monitor)
		return 0;

	if (config.scroller_proportion_preset_count == 0)
		return 0;

	if (server.selected_monitor->isoverview ||
		!is_scroller_layout(server.selected_monitor))
		return 0;

	if (server.selected_monitor->visible_tiling_clients == 1 &&
		!config.scroller_ignore_proportion_single)
		return 0;

	Client *tc = arg->tc ? arg->tc : server.selected_monitor->sel;

	if (!tc)
		return 0;

	if (tc->isfloating)
		return 0; // Do not switch scroller proportions for floating windows

	tc = scroll_get_stack_head_client(tc);
	if (!tc)
		return 0;

	Monitor *m = tc->mon;
	uint32_t tag = get_mon_curtag(m);
	struct TagScrollerState *st = m->pertag->scroller_state[tag];
	struct ScrollerStackNode *node = NULL;

	if (st)
		node = find_scroller_node(st, tc);

	float current_proportion =
		node ? node->scroller_proportion : tc->scroller_proportion;

	for (int32_t i = 0; i < config.scroller_proportion_preset_count; i++) {
		if (config.scroller_proportion_preset[i] == current_proportion) {
			if (i == config.scroller_proportion_preset_count - 1)
				target_proportion = config.scroller_proportion_preset[0];
			else
				target_proportion = config.scroller_proportion_preset[i + 1];
			break;
		}
	}

	if (target_proportion == 0.0f)
		target_proportion = config.scroller_proportion_preset[0];

	if (node)
		node->scroller_proportion = target_proportion;
	tc->scroller_proportion = target_proportion;

	uint32_t max_client_width =
		m->w.width - 2 * config.scroller_structs - config.gappih;
	tc->geom.width = max_client_width * target_proportion;

	arrange(m, false, false);
	return 0;
}

int32_t smart_move_window(const Arg *arg) {
	Client *c = NULL, *tc = NULL;
	int32_t nx, ny;
	int32_t buttom, top, left, right, tar;
	if (!server.selected_monitor)
		return 0;
	c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c || c->isfullscreen || !c->mon)
		return 0;
	if (!c->isfloating)
		client_set_floating(c, true, false);
	nx = c->geom.x;
	ny = c->geom.y;

	switch (arg->i) {
	case UP:
		tar = -99999;
		top = c->geom.y;
		ny -= c->mon->w.height / 4;

		wl_list_for_each(tc, &server.clients, link) {
			if (!VISIBLEON(tc, server.selected_monitor) || !tc->isfloating ||
				tc == c)
				continue;
			if (c->geom.x + c->geom.width < tc->geom.x ||
				c->geom.x > tc->geom.x + tc->geom.width)
				continue;
			buttom = tc->geom.y + tc->geom.height + config.gappiv;
			if (top > buttom && ny < buttom) {
				tar = MANGO_MAX(tar, buttom);
			};
		}

		ny = tar == -99999 ? ny : tar;
		ny = MANGO_MAX(ny, c->mon->w.y + c->mon->gappov);
		break;
	case DOWN:
		tar = 99999;
		buttom = c->geom.y + c->geom.height;
		ny += c->mon->w.height / 4;

		wl_list_for_each(tc, &server.clients, link) {
			if (!VISIBLEON(tc, server.selected_monitor) || !tc->isfloating ||
				tc == c)
				continue;
			if (c->geom.x + c->geom.width < tc->geom.x ||
				c->geom.x > tc->geom.x + tc->geom.width)
				continue;
			top = tc->geom.y - config.gappiv;
			if (buttom < top && (ny + c->geom.height) > top) {
				tar = MANGO_MIN(tar, top - c->geom.height);
			};
		}
		ny = tar == 99999 ? ny : tar;
		ny = MANGO_MIN(ny, c->mon->w.y + c->mon->w.height - c->geom.height -
							   c->mon->gappov);
		break;
	case LEFT:
		tar = -99999;
		left = c->geom.x;
		nx -= c->mon->w.width / 6;

		wl_list_for_each(tc, &server.clients, link) {
			if (!VISIBLEON(tc, server.selected_monitor) || !tc->isfloating ||
				tc == c)
				continue;
			if (c->geom.y + c->geom.height < tc->geom.y ||
				c->geom.y > tc->geom.y + tc->geom.height)
				continue;
			right = tc->geom.x + tc->geom.width + config.gappih;
			if (left > right && nx < right) {
				tar = MANGO_MAX(tar, right);
			};
		}

		nx = tar == -99999 ? nx : tar;
		nx = MANGO_MAX(nx, c->mon->w.x + c->mon->gappoh);
		break;
	case RIGHT:
		tar = 99999;
		right = c->geom.x + c->geom.width;
		nx += c->mon->w.width / 6;
		wl_list_for_each(tc, &server.clients, link) {
			if (!VISIBLEON(tc, server.selected_monitor) || !tc->isfloating ||
				tc == c)
				continue;
			if (c->geom.y + c->geom.height < tc->geom.y ||
				c->geom.y > tc->geom.y + tc->geom.height)
				continue;
			left = tc->geom.x - config.gappih;
			if (right < left && (nx + c->geom.width) > left) {
				tar = MANGO_MIN(tar, left - c->geom.width);
			};
		}
		nx = tar == 99999 ? nx : tar;
		nx = MANGO_MIN(nx, c->mon->w.x + c->mon->w.width - c->geom.width -
							   c->mon->gappoh);
		break;
	}

	c->float_geom = (struct wlr_box){
		.x = nx, .y = ny, .width = c->geom.width, .height = c->geom.height};
	c->iscustomsize = 1;
	resize(c, c->float_geom, (ResizeOpts){.interact = 1});
	return 0;
}

int32_t smart_resize_window(const Arg *arg) {
	Client *c = NULL, *tc = NULL;
	int32_t nw, nh;
	int32_t buttom, top, left, right, tar;
	if (!server.selected_monitor)
		return 0;
	c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c || c->isfullscreen)
		return 0;
	if (!c->isfloating)
		client_set_floating(c, true, false);
	nw = c->geom.width;
	nh = c->geom.height;

	switch (arg->i) {
	case UP:
		nh -= server.selected_monitor->w.height / 8;
		nh = MANGO_MAX(nh, server.selected_monitor->w.height / 10);
		break;
	case DOWN:
		tar = -99999;
		buttom = c->geom.y + c->geom.height;
		nh += server.selected_monitor->w.height / 8;

		wl_list_for_each(tc, &server.clients, link) {
			if (!VISIBLEON(tc, server.selected_monitor) || !tc->isfloating ||
				tc == c)
				continue;
			if (c->geom.x + c->geom.width < tc->geom.x ||
				c->geom.x > tc->geom.x + tc->geom.width)
				continue;
			top = tc->geom.y - config.gappiv;
			if (buttom < top && (nh + c->geom.y) > top) {
				tar = MANGO_MAX(tar, top - c->geom.y);
			};
		}
		nh = tar == -99999 ? nh : tar;
		if (c->geom.y + nh + config.gappov >
			server.selected_monitor->w.y + server.selected_monitor->w.height)
			nh = server.selected_monitor->w.y +
				 server.selected_monitor->w.height - c->geom.y - config.gappov;
		break;
	case LEFT:
		nw -= server.selected_monitor->w.width / 16;
		nw = MANGO_MAX(nw, server.selected_monitor->w.width / 10);
		break;
	case RIGHT:
		tar = 99999;
		right = c->geom.x + c->geom.width;
		nw += server.selected_monitor->w.width / 16;
		wl_list_for_each(tc, &server.clients, link) {
			if (!VISIBLEON(tc, server.selected_monitor) || !tc->isfloating ||
				tc == c)
				continue;
			if (c->geom.y + c->geom.height < tc->geom.y ||
				c->geom.y > tc->geom.y + tc->geom.height)
				continue;
			left = tc->geom.x - config.gappih;
			if (right < left && (nw + c->geom.x) > left) {
				tar = MANGO_MIN(tar, left - c->geom.x);
			};
		}

		nw = tar == 99999 ? nw : tar;
		if (c->geom.x + nw + config.gappoh >
			server.selected_monitor->w.x + server.selected_monitor->w.width)
			nw = server.selected_monitor->w.x +
				 server.selected_monitor->w.width - c->geom.x - config.gappoh;
		break;
	}

	c->float_geom = (struct wlr_box){
		.x = c->geom.x, .y = c->geom.y, .width = nw, .height = nh};
	c->iscustomsize = 1;
	resize(c, c->float_geom, (ResizeOpts){.interact = 1});
	return 0;
}

int32_t center_window(const Arg *arg) {
	Client *c =
		arg->tc
			? arg->tc
			: (server.selected_monitor ? server.selected_monitor->sel : NULL);

	if (!c || c->isfullscreen || c->ismaximizescreen)
		return 0;

	if (c->isfloating) {
		c->float_geom = client_center_geometry(c, c->mon, c->geom, 0, 0);
		c->iscustomsize = 1;
		resize(c, c->float_geom, (ResizeOpts){.interact = 1});
		return 0;
	}

	if (!is_scroller_layout(server.selected_monitor))
		return 0;

	Client *stack_head = scroll_get_stack_head_client(c);
	if (server.selected_monitor->pertag
			->ltidxs[get_mon_curtag(server.selected_monitor)]
			->id == SCROLLER) {
		stack_head->geom.x =
			server.selected_monitor->w.x +
			(server.selected_monitor->w.width - stack_head->geom.width) / 2;
	} else {
		stack_head->geom.y =
			server.selected_monitor->w.y +
			(server.selected_monitor->w.height - stack_head->geom.height) / 2;
	}

	arrange(server.selected_monitor, false, false);
	return 0;
}

int32_t spawn_shell(const Arg *arg) {
	if (!arg->v)
		return 0;

	// hand the child an activation token so it can request activation
	const char *activation_token = xdg_activation_v1_export_token();

	pid_t pid = fork();
	if (pid < 0) {
		mango_error(true, WLR_ERROR,
					"mango: fork failed while executing command '%s': %s\n",
					(char *)arg->v, strerror(errno));
		return 0;
	}
	if (pid == 0) {
		if (activation_token)
			setenv("XDG_ACTIVATION_TOKEN", activation_token, 1);

		dup2(STDERR_FILENO, STDOUT_FILENO);
		setsid();

		execlp("sh", "sh", "-c", arg->v, (char *)NULL);
		execlp("bash", "bash", "-c", arg->v, (char *)NULL);

		mango_error(true, WLR_DEBUG,
					"mango: failed to execute command '%s' with shell: %s\n",
					(char *)arg->v, strerror(errno));
		_exit(EXIT_FAILURE);
	}
	return 0;
}

int32_t spawn(const Arg *arg) {
	if (!arg->v)
		return 0;

	// hand the child an activation token so it can request activation
	const char *activation_token = xdg_activation_v1_export_token();
	// wordexp allocates memory, so expand before forking.
	wordexp_t p = {0};
	int ret = wordexp(arg->v, &p, 0);
	if (ret != 0) {
		if (ret == WRDE_NOSPACE)
			wordfree(&p);
		mango_error(true, WLR_ERROR, "mango: wordexp failed for command '%s'\n",
					(char *)arg->v);
		return 0;
	}

	if (p.we_wordc == 0 || !p.we_wordv || !p.we_wordv[0]) {
		mango_error(true, WLR_ERROR,
					"mango: command '%s' expanded to an empty command\n",
					(char *)arg->v);
		wordfree(&p);
		return 0;
	}

	pid_t pid = fork();
	if (pid < 0) {
		mango_error(true, WLR_ERROR,
					"mango: fork failed while executing command '%s': %s\n",
					(char *)arg->v, strerror(errno));
		wordfree(&p);
		return 0;
	}
	if (pid == 0) {
		if (activation_token)
			setenv("XDG_ACTIVATION_TOKEN", activation_token, 1);

		dup2(STDERR_FILENO, STDOUT_FILENO);
		setsid();

		execvp(p.we_wordv[0], p.we_wordv);

		mango_error(true, WLR_DEBUG, "mango: execvp '%s' failed: %s\n",
					p.we_wordv[0], strerror(errno));
		_exit(EXIT_FAILURE);
	}
	wordfree(&p);
	return 0;
}

int32_t spawn_on_empty(const Arg *arg) {
	bool is_empty = true;
	Client *c = NULL;

	wl_list_for_each(c, &server.clients, link) {
		if (arg->ui & c->tags && c->mon == server.selected_monitor) {
			is_empty = false;
			break;
		}
	}
	if (!is_empty) {
		client_switch_view(arg, true);
		return 0;
	} else {
		client_switch_view(arg, true);
		spawn_shell(arg);
	}
	return 0;
}

int32_t switch_keyboard_layout(const Arg *arg) {
	if (!server.keyboard_group || !server.keyboard_group->wlr_group ||
		!server.seat) {
		mango_error(true, WLR_ERROR, "Invalid keyboard group or seat");
		return 0;
	}

	struct wlr_keyboard *keyboard = &server.keyboard_group->wlr_group->keyboard;
	if (!keyboard || !keyboard->keymap) {
		mango_error(true, WLR_ERROR, "Invalid keyboard or keymap");
		return 0;
	}

	xkb_layout_index_t current = xkb_state_serialize_layout(
		keyboard->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
	const int32_t num_layouts = xkb_keymap_num_layouts(keyboard->keymap);
	if (num_layouts < 2) {
		mango_error(true, WLR_INFO, "Only one layout available");
		return 0;
	}

	xkb_layout_index_t next = 0;
	if (arg->i > 0 && arg->i <= num_layouts) {
		next = arg->i - 1;
	} else {
		next = (current + 1) % num_layouts;
	}

	uint32_t depressed = keyboard->modifiers.depressed;
	uint32_t latched = keyboard->modifiers.latched;
	uint32_t locked_mods = keyboard->modifiers.locked;

	wlr_keyboard_notify_modifiers(keyboard, depressed, latched, locked_mods,
								  next);

	wlr_seat_set_keyboard(server.seat, keyboard);
	mango_seat_keyboard_notify_modifiers(server.seat, &keyboard->modifiers);

	InputDevice *id;
	wl_list_for_each(id, &server.input_devices, link) {
		if (id->wlr_device->type != WLR_INPUT_DEVICE_KEYBOARD ||
			id->standalone) {
			/* Standalone keyboards keep their own keymap/layout and are not
			 * synced on layout switches. */
			continue;
		}

		struct wlr_keyboard *tkb = (struct wlr_keyboard *)id->device_data;

		wlr_keyboard_notify_modifiers(tkb, depressed, latched, locked_mods,
									  next);
	}

	printstatus(IPC_WATCH_KB_LAYOUT);
	return 0;
}

int32_t switch_layout(const Arg *arg) {

	int32_t jk, ji;
	char *target_layout_name = NULL;
	uint32_t len;

	if (!server.selected_monitor)
		return 0;

	uint32_t tag = get_mon_curtag(server.selected_monitor);

	if (config.circle_layout_count != 0) {
		for (jk = 0; jk < config.circle_layout_count; jk++) {

			len = MANGO_MAX(
				strlen(config.circle_layout[jk]),
				strlen(server.selected_monitor->pertag->ltidxs[tag]->name));

			if (strncmp(config.circle_layout[jk],
						server.selected_monitor->pertag->ltidxs[tag]->name,
						len) == 0) {
				target_layout_name = jk == config.circle_layout_count - 1
										 ? config.circle_layout[0]
										 : config.circle_layout[jk + 1];
				break;
			}
		}

		if (!target_layout_name) {
			target_layout_name = config.circle_layout[0];
		}

		for (ji = 0; ji < LENGTH(layouts); ji++) {
			len =
				MANGO_MAX(strlen(layouts[ji].name), strlen(target_layout_name));
			if (strncmp(layouts[ji].name, target_layout_name, len) == 0) {
				server.selected_monitor->pertag->ltidxs[tag] = &layouts[ji];

				break;
			}
		}
		clear_fullscreen_and_maximized_state(server.selected_monitor);
		arrange(server.selected_monitor, false, false);
		printstatus(IPC_WATCH_ARRANGGE);
		return 0;
	}

	for (jk = 0; jk < LENGTH(layouts); jk++) {
		if (strcmp(layouts[jk].name,
				   server.selected_monitor->pertag->ltidxs[tag]->name) == 0) {
			server.selected_monitor->pertag->ltidxs[tag] =
				jk == LENGTH(layouts) - 1 ? &layouts[0] : &layouts[jk + 1];
			clear_fullscreen_and_maximized_state(server.selected_monitor);
			arrange(server.selected_monitor, false, false);
			printstatus(IPC_WATCH_ARRANGGE);
			return 0;
		}
	}
	return 0;
}

int32_t tag(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	Client *target_client = arg->tc ? arg->tc : server.selected_monitor->sel;
	tag_client(arg, target_client);
	return 0;
}

int32_t tag_monitor(const Arg *arg) {
	Monitor *m = NULL, *cm = NULL;
	if (!server.selected_monitor)
		return 0;
	Client *c = arg->tc ? arg->tc : client_focus_top(server.selected_monitor);

	if (!c)
		return 0;

	if (arg->i == MON_NEXT || arg->i == MON_PREV) {
		m = monitor_from_cycle(arg->i);
	} else if (arg->i != UNDIR) {
		m = monitor_from_direction(arg->i);
	} else if (arg->v) {
		wl_list_for_each(cm, &server.monitors, link) {
			if (!cm->wlr_output->enabled) {
				continue;
			}
			if (match_monitor_spec(arg->v, cm)) {
				m = cm;
				break;
			}
		}
	} else {
		return 0;
	}

	if (!m || !m->wlr_output->enabled)
		return 0;

	uint32_t newtags = arg->ui ? arg->ui : arg->i2 ? c->tags : 0;
	uint32_t target;

	if (c->mon == m) {
		client_switch_view(&(Arg){.ui = newtags}, true);
		return 0;
	}

	if (!client_set_monitor_adapted(c, m, newtags, true))
		return 0;

	set_selected_monitor(c->mon);
	target = get_tags_first_tag(c->tags);

	client_switch_view(&(Arg){.ui = target}, true);
	client_focus(c, 1);
	if (c->isfloating) {
		resize(c, c->geom, (ResizeOpts){.interact = 1});
	} else {
		arrange(server.selected_monitor, false, false);
	}
	if (config.warpcursor) {
		pointer_warp_to_monitor(c->mon);
	}
	return 0;
}

int32_t tag_silent(const Arg *arg) {
	Client *fc = NULL;
	Client *target_client =
		arg->tc
			? arg->tc
			: (server.selected_monitor ? server.selected_monitor->sel : NULL);

	if (!target_client)
		return 0;

	target_client->tags =
		(arg->ui & TAG0_MASK) ? TAG0_MASK : (arg->ui & TAGMASK);
	client_reparent_group(target_client);
	wl_list_for_each(fc, &server.clients, link) {
		if (fc && fc != target_client && target_client->tags & fc->tags &&
			ISFULLSCREEN(fc) && !target_client->isfloating) {
			clear_fullscreen_flag(fc);
		}
	}
	client_focus(client_focus_top(server.selected_monitor), 1);
	arrange(target_client->mon, false, false);
	return 0;
}

int32_t tag_to_left(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *sel = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (sel != NULL &&
		__builtin_popcount(
			server.selected_monitor->tagset[server.selected_monitor->seltags] &
			TAGMASK) == 1) {
		uint32_t target =
			server.selected_monitor->tagset[server.selected_monitor->seltags] >>
			1;

		if (target == 0) {
			if (!config.tag_carousel)
				return 0;
			target = (1 << (config.tag_num - 1)) & TAGMASK;
			server.selected_monitor->carousel_anim_dir = -1;
		}

		Arg a = {.ui = target & TAGMASK, .i = arg->i, .tc = sel};
		tag(&a);
		server.selected_monitor->carousel_anim_dir = 0;
	}
	return 0;
}

int32_t tag_to_right(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *sel = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (sel != NULL &&
		__builtin_popcount(
			server.selected_monitor->tagset[server.selected_monitor->seltags] &
			TAGMASK) == 1) {
		uint32_t target =
			server.selected_monitor->tagset[server.selected_monitor->seltags]
			<< 1;

		if (!(target & TAGMASK)) {
			if (!config.tag_carousel)
				return 0;
			target = 1;
			server.selected_monitor->carousel_anim_dir = 1;
		}

		Arg a = {.ui = target & TAGMASK, .i = arg->i, .tc = sel};
		tag(&a);
		server.selected_monitor->carousel_anim_dir = 0;
	}
	return 0;
}

int32_t toggle_named_scratchpad(const Arg *arg) {
	Client *target_client = NULL;
	char *arg_id = arg->v;
	char *arg_title = arg->v2;

	if (server.selected_monitor && server.selected_monitor->isoverview)
		return 0;

	target_client = get_client_by_id_or_title(arg_id, arg_title);

	if (!target_client && arg->v3) {
		Arg arg_spawn = {.v = arg->v3};
		spawn_shell(&arg_spawn);
		return 0;
	}

	target_client->isnamedscratchpad = 1;
	apply_named_scratchpad(target_client);
	return 0;
}

int32_t toggle_render_border(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	server.render_border = !server.render_border;
	arrange(server.selected_monitor, false, false);
	return 0;
}

int32_t toggle_scratchpad(const Arg *arg) {
	Client *c = NULL;
	Client *shown = NULL;
	Client *hidden = NULL;
	Client *tmp = NULL;

	if (server.selected_monitor && server.selected_monitor->isoverview)
		return 0;

	wl_list_for_each_safe(c, tmp, &server.clients, link) {
		if (!config.scratchpad_cross_monitor &&
			c->mon != server.selected_monitor) {
			continue;
		}

		if (config.single_scratchpad && c->isnamedscratchpad &&
			!c->isminimized) {
			set_minimized(c);
			continue;
		}

		if (c->isnamedscratchpad)
			continue;

		if (!shown && SCRATCHPAD_SHOWN(c))
			shown = c;
		else if (c->is_in_scratchpad)
			hidden = c; // LIFO insertion puts the oldest scratchpad last.
	}

	if (shown)
		switch_scratchpad_client_state(shown);
	else if (hidden)
		switch_scratchpad_client_state(hidden);
	return 0;
}

static void special_tag_migrate_clients(Monitor *target) {
	bool layout_copied = false;
	Client *c;

	wl_list_for_each(c, &server.clients, link) {
		if (!c->mon || !c->mon->wlr_output || c->mon == target ||
			c->iskilling || !(c->tags & TAG0_MASK)) {
			continue;
		}

		Monitor *oldmon = c->mon;
		if (!layout_copied) {
			monitor_copy_tag_layout(target, oldmon, 0);
			layout_copied = true;
		}
		client_set_monitor_adapted(c, target, TAG0_MASK, false);
	}
}

static uint32_t special_tag_previous_tagset(const Monitor *m) {
	uint32_t previous = m->tagset[m->seltags ^ 1] & TAGMASK;
	return previous
			   ? previous
			   : (m->pertag->prevtag ? (1U << (m->pertag->prevtag - 1)) : 1);
}

static void special_tag_prepare_target(Monitor *target) {
	if (!config.special_tag_cross_monitor || !target || !target->wlr_output ||
		!target->wlr_output->enabled) {
		return;
	}

	Monitor *m;
	wl_list_for_each(m, &server.monitors, link) {
		if (m == target || !m->wlr_output || !m->wlr_output->enabled ||
			m->isoverview || !is_special_active(m)) {
			continue;
		}
		client_view_on_monitor(&(Arg){.ui = special_tag_previous_tagset(m)},
							   true, m, false);
	}

	special_tag_migrate_clients(target);
}

// toggle the special workspace view on a given monitor
void toggle_special_tag_mon(Monitor *m) {
	if (!m || m->isoverview || workspace_overview_is_active_on(m))
		return;

	set_selected_monitor(m);
	if (is_special_active(m)) {
		/* Toggle back to previous tagset (supports multi-tag views) */
		client_view_on_monitor(&(Arg){.ui = special_tag_previous_tagset(m)},
							   true, m, true);
	} else {
		special_tag_prepare_target(m);
		/* Switch to tag 0 */
		client_switch_view(&(Arg){.ui = TAG0_MASK}, true);
	}
}

int32_t toggle_special_tag(const Arg *arg) {
	Monitor *m = (arg && arg->tc && arg->tc->mon) ? arg->tc->mon
												  : server.selected_monitor;
	toggle_special_tag_mon(m);
	return 0;
}

static void tag_special_tag_internal(const Arg *arg, bool silent) {
	if (!server.selected_monitor ||
		workspace_overview_is_active_on(server.selected_monitor))
		return;
	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c)
		return;

	Monitor *m = c->mon ? c->mon : server.selected_monitor;
	if (c->tags & TAG0_MASK) {
		/* Return window from tag 0 to normal tag */
		uint32_t target =
			(m->pertag->prevtag > 0)
				? (1 << (m->pertag->prevtag - 1))
				: ((m->pertag->curtag > 0) ? (1 << (m->pertag->curtag - 1))
										   : 1);
		if (silent)
			tag_silent(&(Arg){.ui = target, .tc = c});
		else
			tag(&(Arg){.ui = target, .tc = c});

	} else {
		/* Send window to tag 0 */
		special_tag_prepare_target(m);
		if (silent)
			tag_silent(&(Arg){.ui = TAG0_MASK, .tc = c});
		else {
			tag(&(Arg){.ui = TAG0_MASK, .tc = c});
			/* Switch to tag 0 so user sees the window */
			if (!is_special_active(m)) {
				toggle_special_tag(&(Arg){0});
			}
		}
	}
}

int32_t tag_special_tag(const Arg *arg) {
	tag_special_tag_internal(arg, false);
	return 0;
}

int32_t tag_special_silent(const Arg *arg) {
	tag_special_tag_internal(arg, true);
	return 0;
}

int32_t toggle_fake_fullscreen(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	Client *sel = arg->tc ? arg->tc : client_focus_top(server.selected_monitor);
	if (sel)
		client_set_fake_fullscreen(sel, !sel->isfakefullscreen);
	return 0;
}

int32_t toggle_floating(const Arg *arg) {
	if (!server.selected_monitor || server.grab_client)
		return 0;

	Client *sel = arg->tc ? arg->tc : client_focus_top(server.selected_monitor);

	if (server.selected_monitor && server.selected_monitor->isoverview)
		return 0;

	if (!sel)
		return 0;

	bool isfloating = sel->isfloating;

	if ((sel->isfullscreen || sel->ismaximizescreen)) {
		isfloating = 1;
	} else {
		isfloating = !sel->isfloating;
	}

	client_set_floating(sel, isfloating, false);
	return 0;
}

int32_t toggle_fullscreen(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *sel = arg->tc ? arg->tc : client_focus_top(server.selected_monitor);
	if (!sel)
		return 0;

	sel->is_in_scratchpad = 0;
	sel->isnamedscratchpad = 0;

	if (sel->isfullscreen)
		client_set_fullscreen(sel, 0, true);
	else
		client_set_fullscreen(sel, 1, true);
	return 0;
}

int32_t toggle_global(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c)
		return 0;

	if (c->is_in_scratchpad) {
		c->is_in_scratchpad = 0;
		c->isnamedscratchpad = 0;
	}
	c->isglobal ^= 1;
	client_update_border_color(c);
	if (workspace_overview_is_active_on(c->mon))
		arrange(c->mon, false, false);
	return 0;
}

int32_t toggle_gaps(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	server.enable_gaps ^= 1;
	arrange(server.selected_monitor, false, false);
	return 0;
}

int32_t toggle_group_bar(const Arg *arg) {
	config.always_show_group_bar ^= 1;

	Monitor *m = NULL;
	wl_list_for_each(m, &server.monitors, link) {
		if (m->wlr_output->enabled)
			arrange(m, false, false);
	}
	return 0;
}

int32_t toggle_maximize_screen(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *sel = arg->tc ? arg->tc : client_focus_top(server.selected_monitor);
	if (!sel)
		return 0;

	sel->is_in_scratchpad = 0;
	sel->isnamedscratchpad = 0;

	if (sel->ismaximizescreen)
		client_set_maximize_screen(sel, 0, true);
	else
		client_set_maximize_screen(sel, 1, true);

	client_update_border_color(sel);
	return 0;
}

int32_t toggle_overlay(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c || !c->mon || c->isfullscreen) {
		return 0;
	}

	c->isoverlay ^= 1;

	client_reparent_group(c);
	client_update_border_color(c);
	if (workspace_overview_is_active_on(c->mon))
		arrange(c->mon, false, false);
	return 0;
}

int32_t toggle_tag(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	uint32_t newtags;
	Client *sel = arg->tc ? arg->tc : client_focus_top(server.selected_monitor);
	if (!sel)
		return 0;
	if (sel->mon && sel->mon->isoverview)
		return 0;
	// special workspace windows only belong to tag0; use tag_special_tag to
	// move them back to a normal tag
	if (sel->tags & TAG0_MASK)
		return 0;

	if ((int32_t)arg->ui == INT_MIN && sel->tags != (~0 & TAGMASK)) {
		newtags = ~0 & TAGMASK;
	} else if ((int32_t)arg->ui == INT_MIN && sel->tags == (~0 & TAGMASK)) {
		uint32_t tag = sel->mon->pertag->curtag;
		if (!tag)
			tag = get_tags_first_tag_num(sel->mon->tagset[sel->mon->seltags]);
		if (!tag)
			tag = 1;
		newtags = 1u << (tag - 1);
	} else {
		newtags = sel->tags ^ (arg->ui & TAGMASK);
	}

	if (newtags) {
		sel->tags = newtags;
		client_reparent_group(sel);
		client_focus(client_focus_top(server.selected_monitor), 1);
		arrange(server.selected_monitor, false, false);
		workspace_overview_client_tags_changed(sel);
	}
	printstatus(IPC_WATCH_ARRANGGE);
	return 0;
}

void toggle_view_on_monitor(const Arg *arg, Monitor *m) {
	uint32_t newtagset;
	uint32_t target;

	if (!m || m->isoverview)
		return;

	target = arg->ui == 0 ? ~0 & TAGMASK : arg->ui;

	newtagset = m->tagset[m->seltags] ^ (target & TAGMASK);

	if (newtagset) {
		uint32_t oldtag = m->pertag->curtag;
		m->tagset[m->seltags] = newtagset;
		m->pertag->curtag = get_tags_first_tag_num(newtagset);
		if (oldtag != m->pertag->curtag)
			m->pertag->prevtag = oldtag;
		client_focus(client_focus_top(m), 1);
		arrange(m, false, true);
	}
	printstatus(IPC_WATCH_ARRANGGE);
}

int32_t toggle_view(const Arg *arg) {
	toggle_view_on_monitor(arg, server.selected_monitor);
	return 0;
}

static uint32_t tags_last_tag_num(uint32_t tags) {
	uint32_t i, last = 0;

	for (i = 1; i <= (uint32_t)config.tag_num; i++) {
		if (tags & (1u << (i - 1)))
			last = i;
	}
	return last;
}

static uint32_t tag_gather_last_tag_num(Monitor *m) {
	uint32_t last = 0, n;
	Client *c = NULL;

	wl_list_for_each(c, &server.clients, link) {
		if (c->mon != m || c->iskilling || (c->tags & TAG0_MASK))
			continue;
		n = tags_last_tag_num(c->tags & TAGMASK);
		if (n > last)
			last = n;
	}

	if (++last > (uint32_t)config.tag_num)
		last = (uint32_t)config.tag_num;
	return last;
}

bool view_shift_tag(const Arg *arg, int dir) {
	Monitor *m = server.selected_monitor;
	uint32_t cur, target, last;
	bool wrapped = false;

	if (!m)
		return false;

	if (m->isoverview || m->pertag->curtag == 0)
		return false;

	cur = get_tags_first_tag_num(m->tagset[m->seltags]);
	last = config.tag_gather ? tag_gather_last_tag_num(m)
							 : (uint32_t)config.tag_num;
	target = m->tagset[m->seltags];

	if (dir < 0) {
		target >>= 1;

		if (target == 0) {
			if (!config.tag_carousel)
				return false;
			target = 1u << (last - 1);
			wrapped = true;
		}
	} else {
		target <<= 1;

		if (config.tag_carousel && cur >= last) {
			target = 1;
			wrapped = true;
		} else if (!(target & TAGMASK)) {
			return false;
		}
	}

	target &= TAGMASK;

	if (target == (m->tagset[m->seltags] & TAGMASK))
		return false;

	if (wrapped)
		m->carousel_anim_dir = dir < 0 ? -1 : 1;

	client_switch_view(&(Arg){.ui = target, .i = arg->i}, true);
	m->carousel_anim_dir = 0;
	return true;
}

bool view_shift_tag_have_client(const Arg *arg, int dir) {
	if (!server.selected_monitor)
		return false;

	if (server.selected_monitor->isoverview ||
		is_special_active(server.selected_monitor))
		return false;

	uint32_t n;
	uint32_t current = get_tags_first_tag_num(
		server.selected_monitor->tagset[server.selected_monitor->seltags]);
	bool found = false;
	bool wrapped = false;

	if (dir < 0) {
		for (n = current - 1; n >= 1; n--) {
			if (get_tag_status(n, server.selected_monitor)) {
				found = true;
				break;
			}
		}

		if (!found && config.tag_carousel) {
			for (n = (uint32_t)config.tag_num; n > current; n--) {
				if (get_tag_status(n, server.selected_monitor)) {
					found = true;
					wrapped = true;
					break;
				}
			}
		}
	} else {
		for (n = current + 1; n <= (uint32_t)config.tag_num; n++) {
			if (get_tag_status(n, server.selected_monitor)) {
				found = true;
				break;
			}
		}

		if (!found && config.tag_carousel) {
			for (n = 1; n < current; n++) {
				if (get_tag_status(n, server.selected_monitor)) {
					found = true;
					wrapped = true;
					break;
				}
			}
		}
	}

	if (found) {
		if (wrapped)
			server.selected_monitor->carousel_anim_dir = (dir < 0) ? -1 : 1;
		client_switch_view(&(Arg){.ui = (1 << (n - 1)) & TAGMASK, .i = arg->i},
						   true);
		server.selected_monitor->carousel_anim_dir = 0;
		return true;
	}
	return false;
}

int32_t view_to_left(const Arg *arg) {
	view_shift_tag(arg, -1);
	return 0;
}

int32_t view_to_right(const Arg *arg) {
	view_shift_tag(arg, 1);
	return 0;
}

int32_t view_insert(const Arg *arg) {
	uint32_t cur, curmask, target;

	if (!server.selected_monitor || server.selected_monitor->isoverview)
		return 0;

	curmask =
		server.selected_monitor->tagset[server.selected_monitor->seltags] &
		TAGMASK;
	if (!curmask || (curmask & (curmask - 1)))
		return 0;
	cur = get_tags_first_tag_num(curmask);
	if (!cur)
		return 0;

	if (arg->i == NEXT) {
		if (cur >= (uint32_t)config.tag_num)
			return 0;
		target = cur + 1;
	} else if (cur == 1) {
		target = cur;
	} else if (get_tag_status(cur - 1, server.selected_monitor) == 0) {
		target = cur - 1;
	} else {
		target = cur;
	}

	if (get_tag_status(target, server.selected_monitor) == 0) {
		client_switch_view(&(Arg){.ui = (1u << (target - 1)) & TAGMASK}, true);
		return 0;
	}

	if (target >= (uint32_t)config.tag_num ||
		get_tag_status((uint32_t)config.tag_num, server.selected_monitor))
		return 0;

	view_insert_shift_tags(server.selected_monitor, target);
	int32_t tag_gather_bak = config.tag_gather;
	config.tag_gather = 0;
	client_switch_view(&(Arg){.ui = (1u << (target - 1)) & TAGMASK}, true);
	config.tag_gather = tag_gather_bak;
	return 0;
}

int32_t view_to_left_have_client(const Arg *arg) {
	view_shift_tag_have_client(arg, -1);
	return 0;
}

int32_t view_to_right_have_client(const Arg *arg) {
	view_shift_tag_have_client(arg, 1);
	return 0;
}

int32_t viewprev_have_client(const Arg *arg) {
	view_shift_tag_have_client(arg, -1);
	return 0;
}

int32_t viewnext_have_client(const Arg *arg) {
	view_shift_tag_have_client(arg, 1);
	return 0;
}

int32_t view_cross_monitor(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	focus_monitor(&(Arg){.v = arg->v, .i = UNDIR});
	client_view_on_monitor(arg, true, server.selected_monitor, true);
	return 0;
}

int32_t tag_cross_monitor(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c)
		return 0;

	if (match_monitor_spec(arg->v, server.selected_monitor)) {
		tag_client(arg, c);
		return 0;
	}

	Arg a = {.ui = arg->ui, .i = UNDIR, .v = arg->v, .tc = c};
	tag_monitor(&a);
	return 0;
}

/* arg->ui: tag (1-based), arg->v: name ("" resets), arg->v2: monitor spec
 * (NULL or "" = all monitors). */
int32_t tag_rename(const Arg *arg) {
	Monitor *m;
	bool renamed = false;

	if (arg->ui < 1 || arg->ui > (uint32_t)config.tag_num || !arg->v)
		return -1;

	wl_list_for_each(m, &server.monitors, link) {
		if (arg->v2 && *(char *)arg->v2 &&
			!match_monitor_spec((char *)arg->v2, m))
			continue;
		set_tag_name(arg->ui, arg->v, m);
		ipc_notify_tags(m);
		renamed = true;
	}
	if (!renamed)
		return -1;
	ipc_notify_all_tags();
	// Waybar's mango module only listens to "watch all-monitors".
	ipc_notify_all_monitors();
	return 0;
}

int32_t combo_view(const Arg *arg) {
	uint32_t newtags = arg->ui & TAGMASK;

	if (!newtags || !server.selected_monitor)
		return 0;

	if (server.tag_combo) {
		server.selected_monitor->tagset[server.selected_monitor->seltags] |=
			newtags;
		client_focus(client_focus_top(server.selected_monitor), 1);
		arrange(server.selected_monitor, false, false);
	} else {
		server.tag_combo = true;
		client_switch_view(&(Arg){.ui = newtags}, true);
	}

	printstatus(IPC_WATCH_ARRANGGE);
	return 0;
}

int32_t zoom(const Arg *arg) {
	Client *c = NULL,
		   *sel = arg->tc ? arg->tc : client_focus_top(server.selected_monitor);

	if (!sel || !server.selected_monitor ||
		!server.selected_monitor->pertag
			 ->ltidxs[get_mon_curtag(server.selected_monitor)]
			 ->arrange ||
		sel->isfloating)
		return 0;

	wl_list_for_each(c, &server.clients,
					 link) if (VISIBLEON(c, server.selected_monitor) &&
							   !c->isfloating) {
		if (c != sel)
			break;
		sel = NULL;
	}

	if (&c->link == &server.clients)
		return 0;

	if (!sel)
		sel = c;
	wl_list_remove(&sel->link);
	wl_list_insert(&server.clients, &sel->link);

	client_focus(sel, 1);
	arrange(server.selected_monitor, false, false);
	return 0;
}

int32_t setoption(const Arg *arg) {
	parse_option(&config, arg->v, arg->v2, 0);
	override_config();
	reset_option();
	return 0;
}

int32_t minimize_window(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	if (server.selected_monitor && server.selected_monitor->isoverview)
		return 0;

	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (c && !c->isminimized) {
		set_minimized(c);
	}
	return 0;
}

void fix_mon_tagset_from_overview(Monitor *m) {
	if (m->tagset[m->seltags] == (m->ovbk_prev_tagset & TAGMASK)) {
		m->tagset[m->seltags ^ 1] = m->ovbk_current_tagset;
		m->pertag->prevtag = get_tags_first_tag_num(m->ovbk_current_tagset);
	} else {
		m->tagset[m->seltags ^ 1] = m->ovbk_prev_tagset;
		m->pertag->prevtag = get_tags_first_tag_num(m->ovbk_prev_tagset);
	}
}

static bool overview_client_on_current_tags(Client *c, bool only_current,
											uint32_t current_tags) {
	return !only_current || c->isglobal || (c->tags & current_tags);
}

/* Enter or leave overview mode on the given monitor. */
void set_overview(const Arg *arg, bool enter, Monitor *m) {
	Client *c = NULL;
	Client *sel = NULL;
	uint32_t target = 0;
	uint32_t visible_client_number = 0;
	bool only_current = false;
	uint32_t current_tags = 0;

	if (!arg || !m || m->is_ws_overview)
		return;

	only_current = arg->i == 1;
	sel = arg->tc ? arg->tc : m->sel;
	m->isoverview = enter;

	if (!enter) {
		m->ov_tab_layout = 0;
		title_message_bar_hide(m);
		if (m->is_jump_mode)
			finish_jump_mode(m);
	}

	if (enter) {
		current_tags = m->tagset[m->seltags] & TAGMASK;
		wl_list_for_each(c, &server.clients, link) {
			if (!c || c->mon != m)
				continue;
			if (!client_is_unmanaged(c) && !client_is_x11_popup(c) &&
				!c->isminimized && !c->isunglobal && !(c->tags & TAG0_MASK) &&
				overview_client_on_current_tags(c, only_current, current_tags))
				visible_client_number++;
		}
		if (visible_client_number > 0) {
			m->ovbk_current_tagset = m->tagset[m->seltags];
			m->ovbk_prev_tagset = m->tagset[m->seltags ^ 1];
			target = only_current ? current_tags : (~0 & TAGMASK);
		} else {
			m->isoverview = false;
			m->ov_tab_layout = 0;
			title_message_bar_hide(m);
			return;
		}
	} else if (sel && (sel->tags & TAGMASK) != 0) {
		target = get_tags_first_tag(sel->tags);
	} else {
		target =
			m->ovbk_current_tagset
				? (m->ovbk_current_tagset & TAGMASK)
				: (m->pertag->prevtag ? (1 << (m->pertag->prevtag - 1)) : 1);
		if (!target)
			target = 1;
	}

	if (enter) {
		mango_seat_pointer_clear_focus(server.seat);

		if (server.cursor_hidden) {
			pointer_cursor_activity();
		} else {
			wlr_cursor_set_xcursor(server.cursor, server.cursor_manager,
								   "default");
		}

		wl_list_for_each(c, &server.clients, link) {
			if (!c || c->mon != m)
				continue;
			if (client_is_unmanaged(c) || client_is_x11_popup(c) ||
				c->isunglobal || c->isminimized || (c->tags & TAG0_MASK) ||
				!client_surface(c)->mapped ||
				!overview_client_on_current_tags(c, only_current, current_tags))
				continue;
			c->animation.overining = true;
			if (!m->ov_normal_mode)
				/* Overview modes: finish the entry animation in the unified
				 * rearrange after entering. */
				c->animation.overview_enter_anim_set = true;
			else
				/* Hot-area entry: set zoom during view arrangement. */
				c->animation.overview_enter_anim_set = false;
			overview_backup(c);
		}
	} else {
		m->ov_normal_mode =
			0; /* Clears hot-area normal mode when exiting overview. */

		m->tagset[m->seltags] = target;
		wl_list_for_each(c, &server.clients, link) {
			if (c && c->mon == m && !c->iskilling && !client_is_unmanaged(c) &&
				!c->isunglobal && !c->isminimized && !client_is_x11_popup(c) &&
				client_surface(c)->mapped && !(c->tags & TAG0_MASK)) {
				overview_restore(c, &(Arg){.ui = target});
			}
		}
	}

	client_view_on_monitor(&(Arg){.ui = target}, false, m, true);

	/* Finish the entry animation in one place for every overview mode. */
	if (enter && !m->ov_normal_mode) {

		Client *cc = NULL;
		wl_list_for_each(cc, &server.clients, link) {
			if (cc && cc->mon == m && !client_is_unmanaged(cc) &&
				!client_is_x11_popup(cc) && !(cc->tags & TAG0_MASK))
				cc->animation.overview_enter_anim_set = false;
		}
		arrange(m, true, false);
	}
	fix_mon_tagset_from_overview(m);
	refresh_monitors_workspaces_status(m);

	if (!enter && sel && (sel->tags & target)) {
		client_focus(sel, 1);
	}

	return;
}

int32_t toggle_overview(const Arg *arg) {
	if (!server.selected_monitor || server.grab_client)
		return 0;

	set_overview(arg, !server.selected_monitor->isoverview,
				 server.selected_monitor);
	return 0;
}

int32_t enter_overview(const Arg *arg) {
	if (!server.selected_monitor || server.grab_client ||
		server.selected_monitor->isoverview)
		return 0;

	set_overview(arg, true, server.selected_monitor);
	return 0;
}

int32_t leave_overview(const Arg *arg) {
	if (!server.selected_monitor || server.grab_client ||
		!server.selected_monitor->isoverview)
		return 0;

	set_overview(arg, false, server.selected_monitor);
	return 0;
}

int32_t toggle_jump(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	if (server.selected_monitor->is_ws_overview)
		return 0;

	if (!server.selected_monitor->isoverview)
		begin_jump_mode(server.selected_monitor);

	toggle_overview(arg);
	return 0;
}

int32_t disable_monitor(const Arg *arg) {
	Monitor *m = NULL;
	bool matched = false;

	wl_list_for_each(m, &server.monitors, link) {
		if (match_monitor_spec(arg->v, m)) {
			matched = true;
			monitor_set_output_enabled(m, &m->pending, false);
			if (mango_output_commit(m))
				m->only_sleep = 0;
			handle_output_layout_change(NULL, NULL);
			break;
		}
	}
	if (!matched)
		monitor_state_cache_set_enabled(arg->v, false, false);
	return 0;
}

int32_t enable_monitor(const Arg *arg) {
	Monitor *m = NULL;
	bool matched = false;

	wl_list_for_each(m, &server.monitors, link) {
		if (match_monitor_spec(arg->v, m)) {
			matched = true;
			monitor_set_output_enabled(m, &m->pending, true);
			if (mango_output_commit(m))
				m->only_sleep = 0;
			handle_output_layout_change(NULL, NULL);
			break;
		}
	}
	if (!matched)
		monitor_state_cache_set_enabled(arg->v, true, false);
	return 0;
}

int32_t toggle_monitor(const Arg *arg) {
	Monitor *m = NULL;
	bool matched = false;

	wl_list_for_each(m, &server.monitors, link) {
		if (match_monitor_spec(arg->v, m)) {
			matched = true;
			bool enabled = !m->wlr_output->enabled;
			monitor_set_output_enabled(m, &m->pending, enabled);
			if (mango_output_commit(m))
				m->only_sleep = 0;
			handle_output_layout_change(NULL, NULL);
			break;
		}
	}
	if (!matched)
		monitor_state_cache_toggle_enabled(arg->v, false);
	return 0;
}

int32_t sleep_monitor(const Arg *arg) {
	Monitor *m = NULL;
	bool matched = false;

	wl_list_for_each(m, &server.monitors, link) {
		if (match_monitor_spec(arg->v, m)) {
			matched = true;
			monitor_set_output_enabled(m, &m->pending, false);
			if (mango_output_commit(m))
				m->only_sleep = 1;
			handle_output_layout_change(NULL, NULL);
			break;
		}
	}
	if (!matched)
		monitor_state_cache_set_enabled(arg->v, false, true);
	return 0;
}

int32_t wakeup_monitor(const Arg *arg) {
	Monitor *m = NULL;
	bool matched = false;

	wl_list_for_each(m, &server.monitors, link) {
		if (match_monitor_spec(arg->v, m)) {
			matched = true;
			monitor_set_output_enabled(m, &m->pending, true);
			if (mango_output_commit(m))
				m->only_sleep = 0;
			handle_output_layout_change(NULL, NULL);
			break;
		}
	}
	if (!matched)
		monitor_state_cache_set_enabled(arg->v, true, false);
	return 0;
}

int32_t sleep_toggle_monitor(const Arg *arg) {
	Monitor *m = NULL;
	bool matched = false;

	wl_list_for_each(m, &server.monitors, link) {
		if (match_monitor_spec(arg->v, m)) {
			matched = true;
			bool enabled = !m->wlr_output->enabled;
			monitor_set_output_enabled(m, &m->pending, enabled);
			if (mango_output_commit(m))
				m->only_sleep = !enabled;
			handle_output_layout_change(NULL, NULL);
			break;
		}
	}
	if (!matched)
		monitor_state_cache_toggle_enabled(arg->v, true);
	return 0;
}

void scroller_apply_stack(Client *c, Client *target_client, int32_t direction) {
	if (!c || !c->mon || c->isfloating || !is_scroller_layout(c->mon))
		return;

	Monitor *m = c->mon;
	uint32_t tag = get_client_tag_idx(c);

	bool is_horizontal = (m->pertag->ltidxs[tag]->id == SCROLLER);

	if (is_horizontal && (direction == UP || direction == DOWN))
		return;
	if (!is_horizontal && (direction == LEFT || direction == RIGHT))
		return;

	struct TagScrollerState *st = ensure_scroller_state(m, tag);

	struct ScrollerStackNode *cnode = find_scroller_node(st, c);

	if (!cnode)
		return;

	struct ScrollerStackNode *tnode =
		target_client ? find_scroller_node(st, target_client) : NULL;

	if (direction == UNDIR && target_client && target_client->mon == c->mon) {
		scroller_insert_stack(c, target_client, false);
		return;
	}

	if (cnode->prev_in_stack || cnode->next_in_stack) {
		struct ScrollerStackNode *move_out_refer_node =
			cnode->prev_in_stack ? cnode->prev_in_stack : cnode->next_in_stack;
		scroller_node_remove(st, cnode);

		update_scroller_state(c->mon);

		Client *stack_head =
			scroll_get_stack_head_client(move_out_refer_node->client);
		Client *stack_tail =
			scroll_get_stack_tail_client(move_out_refer_node->client);

		if (direction == LEFT || direction == UP) {
			if (c != stack_head) {
				wl_list_safe_reinsert_prev(&stack_head->link, &c->link);
			}
		} else if (direction == RIGHT || direction == DOWN) {
			if (c != stack_tail) {
				wl_list_safe_reinsert_next(&stack_head->link, &c->link);
			}
		}
		sync_scroller_state_to_clients(m, tag);
		arrange(m, false, false);
		return;
	}

	if (!tnode || target_client->mon != c->mon)
		return;

	struct ScrollerStackNode *tail = tnode;
	while (tail->next_in_stack)
		tail = tail->next_in_stack;

	scroller_insert_stack(c, tail->client, false);

	if (c != tail->client) {
		wl_list_remove(&c->link);
		wl_list_insert(&tail->client->link, &c->link);
	}
	return;
}

int32_t scroller_stack(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c || !c->mon || c->isfloating ||
		!is_scroller_layout(server.selected_monitor))
		return 0;

	Client *target_client = find_client_by_direction(c, arg, false);

	scroller_apply_stack(c, target_client, arg->i);
	return 0;
}

int32_t toggle_all_floating(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *ref = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!ref)
		return 0;

	bool should_floating = !ref->isfloating;

	Client *c;
	wl_list_for_each(c, &server.clients, link) {
		if (VISIBLEON(c, server.selected_monitor)) {
			if (c->isfloating && !should_floating) {
				c->old_master_inner_per = 0.0f;
				c->old_stack_inner_per = 0.0f;
				set_size_per(server.selected_monitor, c, false);
			}

			if (c->isfloating != should_floating) {
				client_set_floating(c, should_floating, false);
			}
		}
	}

	wl_list_for_each_reverse(c, &server.focus_stack, flink) {
		if (!VISIBLEON(c, server.selected_monitor))
			continue;
		client_raise_group(c);
		client_raise_tab(c);
	}
	return 0;
}

void dwindle_set_split_direction(Client *c, bool istoggle, bool horizontal) {
	uint32_t tag = get_client_tag_idx(c);
	const Layout *layout = c->mon->pertag->ltidxs[tag];

	if (layout->id != DWINDLE)
		return;

	DwindleNode **root = &c->mon->pertag->dwindle_root[tag];
	DwindleNode *leaf = dwindle_find_leaf(*root, c);

	if (!leaf)
		return;

	if (istoggle) {
		leaf->custom_leaf_split_h = !leaf->custom_leaf_split_h;
	} else if (horizontal) {
		leaf->custom_leaf_split_h = true;
	} else {
		leaf->custom_leaf_split_h = false;
	}
	bool hit_no_border = check_hit_no_border(c);
	struct ivec2 offsets = compute_edge_offsets(c);
	client_draw_split_border(c, hit_no_border, offsets);
	return;
}

int32_t dwindle_toggle_split_direction(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c || !c->mon || c->isfloating)
		return 0;
	dwindle_set_split_direction(c, true, false);
	return 0;
}

int32_t dwindle_split_horizontal(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c || !c->mon || c->isfloating)
		return 0;
	dwindle_set_split_direction(c, false, true);
	return 0;
}

int32_t dwindle_split_vertical(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;

	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c || !c->mon || c->isfloating)
		return 0;
	dwindle_set_split_direction(c, false, false);
	return 0;
}

int32_t dwindle_toggle_current_split(const Arg *arg) {
	if (!server.selected_monitor)
		return 0;
	Client *c = arg->tc ? arg->tc : server.selected_monitor->sel;
	if (!c || !c->mon || c->isfloating)
		return 0;

	uint32_t tag = get_client_tag_idx(c);
	const Layout *layout = c->mon->pertag->ltidxs[tag];
	if (layout->id != DWINDLE)
		return 0;

	DwindleNode *root = c->mon->pertag->dwindle_root[tag];
	DwindleNode *leaf = dwindle_find_leaf(root, c);
	if (!leaf || !leaf->parent)
		return 0;

	DwindleNode *parent = leaf->parent;
	parent->split_h = !parent->split_h;
	parent->split_locked = true;

	arrange(c->mon, false, false);
	return 0;
}

int32_t focus_by_id(const Arg *arg) {
	if (!server.selected_monitor || !arg->tc)
		return 0;

	client_active(arg->tc);
	return 0;
}

int32_t load_config_file(const Arg *arg) {
	snprintf(server.cli_config_path, sizeof(server.cli_config_path), "%s",
			 arg->v);
	return reload_config(arg);
}
