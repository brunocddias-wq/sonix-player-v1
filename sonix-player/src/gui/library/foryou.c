#include "src/gui/library/foryou.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "src/gui/library/geniusui.h"
#include "src/gui/library/medialist.h"
#include "src/system/core/lang.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/utils.h"
#include "src/system/library/library.h"
#include "src/system/playback/device_state.h"

// How long a suggested queue is. Long enough to carry a commute, short enough
// that the queries stay quick on a card with tens of thousands of tracks.
#define FORYOU_QUEUE 50

typedef struct {
	library_suggest_t kind;
	int count;
	char **paths;
} foryou_job_t;

// One job at a time: a second tap while the first is still picking is ignored.
static atomic_bool foryou_busy;

static void foryou_play(const foryou_job_t *job) {
	device_state_play_list_ordered((const char *const *)job->paths, job->count, 0);
	player_refresh_now_playing();
	switch_screen(player_screen);
}

static void foryou_start(library_suggest_t kind);

static void foryou_done(void *user) {
	foryou_job_t *job = user;
	toast_busy_end();
	atomic_store(&foryou_busy, false);

	if (job->kind == LIBRARY_SUGGEST_FAVOURITE) {
		if (job->count > 0 && geniusui_available()) {
			// Smart Mix asks for the size and plays the mix itself.
			geniusui_start(job->paths[0]);
		} else if (job->count == 0) {
			toast_plain("foryou_need_plays");
			foryou_start(LIBRARY_SUGGEST_SURPRISE);
		} else {
			gui_notify_popup("smartmix_no_data");
		}
	} else if (job->count > 0) {
		foryou_play(job);
	} else if (job->kind == LIBRARY_SUGGEST_MIX || job->kind == LIBRARY_SUGGEST_REDISCOVER) {
		// Nothing heard yet (or nothing heard long enough ago): say so, and
		// play something anyway rather than leave the tap answered by nothing.
		toast_plain("foryou_need_plays");
		foryou_start(LIBRARY_SUGGEST_SURPRISE);
	} else {
		gui_notify_popup("foryou_none");
	}
	library_suggest_free(job->paths, job->count);
	free(job);
}

static void *foryou_worker(void *user) {
	foryou_job_t *job = user;
	thread_be_low_priority("for you");
	bool trip = job->kind == LIBRARY_SUGGEST_TRIP_RANDOM || job->kind == LIBRARY_SUGGEST_TRIP_ORDER;
	int want = job->kind == LIBRARY_SUGGEST_FAVOURITE ? 1 : trip ? LIBRARY_TRIP_MAX : FORYOU_QUEUE;
	job->count = library_suggest(job->kind, want, &job->paths);
	// The post queue is only full for a moment; keep trying rather than lose
	// the result and leave the busy card up.
	for (int tries = 0; !gui_post(foryou_done, job); tries++) {
		if (tries > 100) {
			fprintf(stderr, "foryou: GUI post queue stayed full\n");
			library_suggest_free(job->paths, job->count);
			free(job);
			atomic_store(&foryou_busy, false);
			return NULL;
		}
		usleep(50 * 1000);
	}
	return NULL;
}

static void foryou_start(library_suggest_t kind) {
	if (!gui_card_available()) {
		gui_notify_no_card();
		return;
	}
	if (!library_is_open() || library_track_count() <= 0) {
		gui_notify_popup("foryou_empty");
		return;
	}
	bool expected = false;
	if (!atomic_compare_exchange_strong(&foryou_busy, &expected, true)) {
		return;
	}
	foryou_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		atomic_store(&foryou_busy, false);
		return;
	}
	job->kind = kind;
	toast_busy("foryou_working");

	pthread_t thread;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&thread, &attr, foryou_worker, job) != 0) {
		toast_busy_end();
		free(job);
		atomic_store(&foryou_busy, false);
		gui_notify_popup("foryou_none");
	}
	pthread_attr_destroy(&attr);
}

static void foryou_action(void *user) { foryou_start((library_suggest_t)(intptr_t)user); }

void foryou_surprise(void) { foryou_start(LIBRARY_SUGGEST_SURPRISE); }

// "Back", first in each menu: closes it, which the popover does before any action.
static void foryou_back(void *user) { (void)user; }

// Mix viagem: the folders kept out of the mixes, and only those. Asked first
// whether shuffled (across every one of those folders) or in order.
static void foryou_trip(void *user) {
	(void)user;
	if (!library_has_excluded_folders()) {
		gui_notify_popup("foryou_trip_no_folders");
		return;
	}
	// The system's own question card: what is about to play, then the two
	// ways of playing it. A tap outside puts it away.
	confirm_show_with_cancel("foryou_trip", "foryou_trip_message", "foryou_trip_random", foryou_action,
							 (void *)(intptr_t)LIBRARY_SUGGEST_TRIP_RANDOM, "foryou_trip_order", foryou_action,
							 (void *)(intptr_t)LIBRARY_SUGGEST_TRIP_ORDER);
	confirm_dismiss_outside();
}

// The tracks skipped three times or more, as a list that plays like any other.
static void foryou_ignored(void *user) {
	(void)user;
	if (!gui_card_available()) {
		gui_notify_no_card();
		return;
	}
	char **paths = NULL, **titles = NULL, **artists = NULL;
	int n = library_ignored_tracks(500, &paths, &titles, &artists);
	if (n <= 0) {
		gui_notify_popup("foryou_ignored_empty");
		return;
	}
	medialist_open_paths(tr("foryou_ignored"), (const char *const *)paths, (const char *const *)titles,
						 (const char *const *)artists, n, NULL);
	library_ignored_free(paths, titles, artists, n);
}

void foryou_open(lv_obj_t *anchor) {
	if (!anchor) {
		// The tile or menu row that was just tapped, while its click is still
		// being handled; otherwise the top of the page.
		lv_obj_t *active = lv_indev_active() ? lv_indev_get_active_obj() : NULL;
		anchor = (active && lv_obj_is_visible(active)) ? active : lv_screen_active();
	}
	popover_item_t items[8];
	int n = 0;
	items[n++] = (popover_item_t){"foryou_back", foryou_back, NULL, false, false};
	items[n++] = (popover_item_t){"foryou_surprise", foryou_action, (void *)(intptr_t)LIBRARY_SUGGEST_SURPRISE, false, false};
	items[n++] = (popover_item_t){"foryou_mix", foryou_action, (void *)(intptr_t)LIBRARY_SUGGEST_MIX, false, false};
	items[n++] = (popover_item_t){"foryou_rediscover", foryou_action, (void *)(intptr_t)LIBRARY_SUGGEST_REDISCOVER, false, false};
	items[n++] = (popover_item_t){"foryou_unheard", foryou_action, (void *)(intptr_t)LIBRARY_SUGGEST_UNHEARD, false, false};
	if (geniusui_available()) {
		items[n++] = (popover_item_t){"foryou_smartmix", foryou_action, (void *)(intptr_t)LIBRARY_SUGGEST_FAVOURITE, false, false};
	}
	items[n++] = (popover_item_t){"foryou_trip", foryou_trip, NULL, false, false};
	items[n++] = (popover_item_t){"foryou_ignored", foryou_ignored, NULL, false, false};
	popover_show(anchor, items, n);
}
