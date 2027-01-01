/* Buffer pacing for windows with a max_fps window rule.
 *
 * While such a window is unfocused, or not on a visible tag, its commits that
 * carry a buffer are held and released max_fps times a second. A client that
 * ignores frame callbacks (immediate mode) then runs out of buffers and waits.
 * The focused, visible window and windows without the rule are never held. */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

#include <wlr/types/wlr_compositor.h>

#include "mango/common/server.h"
#include "mango/manage/client.h"
#include "mango/manage/monitor.h"
#include "mango/manage/throttle.h"

/* Longest sleep while frames are held, in case a state change was missed. */
#define MAX_SLEEP_MS 100
/* At this many held commits the oldest is released early, to bound memory. */
#define MAX_HELD 16

struct paced_surface {
	struct wlr_surface *surface;
	uint32_t held[MAX_HELD]; /* oldest first */
	int count;
	int64_t due_ns; /* when the next buffer is due */
	struct wl_listener client_commit;
	struct wl_listener destroy;
	struct wl_list link;
	struct wl_list waiting_link; /* in waiting only while count > 0 */
};

static struct wl_list surfaces;
static struct wl_list waiting;
static struct wl_listener new_surface_listener;
static struct wl_event_source *timer;
static int64_t wake_ns; /* when the timer fires, 0 if disarmed */

static int64_t now_ns(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* Minimum time between buffers, or 0 for no limit. */
static int64_t interval_ns(struct wlr_surface *surface) {
	struct wlr_surface *root = wlr_surface_get_root_surface(surface);
	Client *c = NULL;
	toplevel_from_wlr_surface(root, &c, NULL);
	if (!c || c->max_fps <= 0 || c->iskilling || !c->mon ||
		client_surface(c) != root)
		return 0;
	bool focused = server.selected_monitor && server.selected_monitor->sel == c;
	if (focused && VISIBLEON(c, c->mon))
		return 0;
	return 1000000000 / c->max_fps;
}

/* An eighth of an interval early is allowed, so a client already running at
 * the limit is not pushed to the next slot. */
static bool slot_open(struct paced_surface *p, int64_t interval, int64_t now) {
	/* The limit may have been raised since the slot was scheduled. */
	if (p->due_ns > now + interval)
		p->due_ns = now + interval;
	return now >= p->due_ns - interval / 8;
}

/* Schedule from the previous due time, not from now, so that early releases
 * and late timers do not shift the average rate. */
static void take_slot(struct paced_surface *p, int64_t interval, int64_t now) {
	/* The extra millisecond covers the timer's resolution. */
	if (p->due_ns < now - interval / 8 - 1000000)
		p->due_ns = now; /* idle or far behind: no catch-up burst */
	p->due_ns += interval;
}

static void release_oldest(struct paced_surface *p) {
	uint32_t seq = p->held[0];
	p->count--;
	for (int i = 0; i < p->count; i++)
		p->held[i] = p->held[i + 1];
	if (p->count == 0)
		wl_list_remove(&p->waiting_link);
	wlr_surface_unlock_cached(p->surface, seq);
}

/* Fire at when_ns, unless the timer already fires sooner. */
static void wake_at(int64_t when_ns, int64_t now) {
	if (wake_ns && wake_ns <= when_ns)
		return;
	int64_t ms = (when_ns - now + 999999) / 1000000;
	if (ms < 1)
		ms = 1;
	if (ms > MAX_SLEEP_MS)
		ms = MAX_SLEEP_MS;
	wake_ns = now + ms * 1000000;
	wl_event_source_timer_update(timer, (int)ms);
}

static int throttle_handle_timer(void *data) {
	int64_t now = now_ns();
	wake_ns = 0;
	struct paced_surface *p, *tmp;
	wl_list_for_each_safe(p, tmp, &waiting, waiting_link) {
		int64_t interval = interval_ns(p->surface);
		if (interval == 0) {
			while (p->count > 0)
				release_oldest(p);
			continue;
		}
		if (slot_open(p, interval, now)) {
			take_slot(p, interval, now);
			release_oldest(p);
		}
		if (p->count > 0)
			wake_at(p->due_ns, now);
	}
	return 0;
}

/* Recheck held frames soon. Deferred to the event loop, so it is safe to call
 * while focus or layout state is only partly updated. */
void throttle_update(void) {
	if (!timer || wl_list_empty(&waiting))
		return;
	int64_t now = now_ns();
	wake_at(now, now);
}

static void throttle_handle_client_commit(struct wl_listener *listener,
										  void *data) {
	struct paced_surface *p = wl_container_of(listener, p, client_commit);
	struct wlr_surface *surface = p->surface;
	if (!(surface->pending.committed & WLR_SURFACE_STATE_BUFFER) ||
		!surface->pending.buffer)
		return;
	int64_t interval = interval_ns(surface);
	if (interval == 0)
		return;
	int64_t now = now_ns();
	/* A client pacing itself passes without delay. */
	if (p->count == 0 && slot_open(p, interval, now)) {
		take_slot(p, interval, now);
		return;
	}
	if (p->count == MAX_HELD)
		release_oldest(p);
	if (p->count == 0)
		wl_list_insert(&waiting, &p->waiting_link);
	p->held[p->count++] = wlr_surface_lock_pending(surface);
	wake_at(p->due_ns, now);
}

static void forget(struct paced_surface *p) {
	wl_list_remove(&p->client_commit.link);
	wl_list_remove(&p->destroy.link);
	wl_list_remove(&p->link);
	if (p->count > 0)
		wl_list_remove(&p->waiting_link);
	free(p);
}

static void throttle_handle_destroy(struct wl_listener *listener, void *data) {
	struct paced_surface *p = wl_container_of(listener, p, destroy);
	/* wlroots frees the held state along with the surface. */
	forget(p);
}

static void throttle_handle_new_surface(struct wl_listener *listener,
										void *data) {
	struct wlr_surface *surface = data;
	struct paced_surface *p = calloc(1, sizeof(*p));
	if (!p)
		return;
	p->surface = surface;
	p->client_commit.notify = throttle_handle_client_commit;
	wl_signal_add(&surface->events.client_commit, &p->client_commit);
	p->destroy.notify = throttle_handle_destroy;
	wl_signal_add(&surface->events.destroy, &p->destroy);
	wl_list_insert(&surfaces, &p->link);
}

void throttle_init(void) {
	wl_list_init(&surfaces);
	wl_list_init(&waiting);
	timer =
		wl_event_loop_add_timer(server.event_loop, throttle_handle_timer, NULL);
	new_surface_listener.notify = throttle_handle_new_surface;
	wl_signal_add(&server.compositor->events.new_surface,
				  &new_surface_listener);
}

void throttle_finish(void) {
	struct paced_surface *p, *tmp;
	wl_list_for_each_safe(p, tmp, &surfaces, link) forget(p);
	wl_list_remove(&new_surface_listener.link);
	wl_event_source_remove(timer);
	timer = NULL;
}
