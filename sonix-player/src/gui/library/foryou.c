#include "src/gui/library/foryou.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/library/geniusui.h"
#include "src/gui/library/medialist.h"
#include "src/system/core/lang.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/toast.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/config.h"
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
	// Put away by a tap while it waited (the library can hold it for a while
	// during an update): the person has moved on, so nothing jumps at them now.
	bool watched = toast_busy_showing();
	toast_busy_end();
	atomic_store(&foryou_busy, false);
	if (!watched) {
		library_suggest_free(job->paths, job->count);
		free(job);
		return;
	}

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
		toast_plain("foryou_working"); // the last one is still being picked
		return;
	}
	foryou_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		atomic_store(&foryou_busy, false);
		return;
	}
	job->kind = kind;
	toast_busy_dismissable("foryou_working"); // a tap puts it away: never a dead screen while the library is busy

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

// ---------------------------------------------------------------------------
// Mix viagem, folder by folder
//
// The folders kept out of the mixes are usually there for someone else's
// taste: sertanejo for one, pagode for another. After "shuffled or in order"
// comes one screen, already set the way it was left last time: every folder a
// row with its track count, a tap to include or leave it, a hold to play that
// folder alone right away, and one big button that plays the ones marked.
// The usual case -- same choice as last time -- is a single tap on Play.
// ---------------------------------------------------------------------------

#define TRIP_FOLDERS 32

static gui_config_t *trip_cfg;
static lv_obj_t *trip_screen;
static lv_obj_t *trip_list;
static lv_obj_t *trip_play_btn;
static lv_obj_t *trip_play_label;
static lv_obj_t *trip_all_switch;
static lv_obj_t *trip_shuffle_switch;
static lv_obj_t *trip_rows[TRIP_FOLDERS];
static lv_obj_t *trip_counts_lbl[TRIP_FOLDERS];

static char trip_dirs[TRIP_FOLDERS][512];
static int trip_ndirs;
static bool trip_on[TRIP_FOLDERS];
static int trip_count[TRIP_FOLDERS]; // -1 until counted
static bool trip_shuffled;
static unsigned trip_generation; // a count from an older opening is dropped

// The folders left out last time, one a line beside the config: new folders
// come in marked, and a folder no longer kept out is simply never matched.
static void trip_off_path(char *out, size_t size) {
	const char *cp = config_path();
	const char *slash = cp ? strrchr(cp, '/') : NULL;
	if (slash) {
		snprintf(out, size, "%.*s/trip_folders_off.txt", (int)(slash - cp), cp);
	} else {
		snprintf(out, size, "/usr/data/trip_folders_off.txt");
	}
}

static void trip_load_selection(void) {
	for (int i = 0; i < trip_ndirs; i++) {
		trip_on[i] = true;
	}
	char path[600];
	trip_off_path(path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (!f) {
		return;
	}
	char line[600];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		for (int i = 0; i < trip_ndirs; i++) {
			if (strcmp(line, trip_dirs[i]) == 0) {
				trip_on[i] = false;
			}
		}
	}
	fclose(f);
}

static void trip_save_selection(void) {
	char path[600];
	trip_off_path(path, sizeof(path));
	FILE *f = fopen(path, "w");
	if (!f) {
		return;
	}
	for (int i = 0; i < trip_ndirs; i++) {
		if (!trip_on[i]) {
			fprintf(f, "%s\n", trip_dirs[i]);
		}
	}
	fclose(f);
}

// The last part of the path: what the folder is called on the card.
static const char *trip_folder_name(const char *dir) {
	const char *slash = strrchr(dir, '/');
	return slash && slash[1] ? slash + 1 : dir;
}

static void trip_paint(void) {
	int folders = 0, tracks = 0;
	bool counted = true;
	for (int i = 0; i < trip_ndirs; i++) {
		if (!trip_rows[i]) {
			continue;
		}
		lv_obj_t *row = trip_rows[i];
		lv_obj_t *mark = lv_obj_get_child(row, 2);
		lv_obj_set_style_border_width(row, trip_on[i] ? 2 : 0, 0);
		lv_obj_set_style_border_color(row, theme()->accent, 0);
		lv_obj_set_style_opa(lv_obj_get_child(row, 0), trip_on[i] ? LV_OPA_COVER : LV_OPA_60, 0);
		if (mark) {
			lv_image_set_src(mark, &icon_circle_check);
			lv_obj_set_style_image_opa(mark, trip_on[i] ? LV_OPA_COVER : LV_OPA_20, 0);
			lv_obj_set_style_image_recolor(mark, trip_on[i] ? theme()->accent : theme()->text_secondary, 0);
		}
		if (trip_counts_lbl[i]) {
			if (trip_count[i] >= 0) {
				lv_label_set_text_fmt(trip_counts_lbl[i], tr("foryou_trip_tracks"), trip_count[i]);
			} else {
				lv_label_set_text(trip_counts_lbl[i], "...");
			}
		}
		if (trip_on[i]) {
			folders++;
			if (trip_count[i] >= 0) {
				tracks += trip_count[i];
			} else {
				counted = false;
			}
		}
	}

	if (trip_all_switch) {
		if (folders == trip_ndirs) {
			lv_obj_add_state(trip_all_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(trip_all_switch, LV_STATE_CHECKED);
		}
	}
	if (trip_play_label) {
		if (folders == 0) {
			lv_label_set_text(trip_play_label, tr("foryou_trip_pick_one"));
		} else if (counted) {
			lv_label_set_text_fmt(trip_play_label, tr("foryou_trip_play_n"), tracks);
		} else {
			lv_label_set_text(trip_play_label, tr("foryou_trip_play"));
		}
	}
	if (trip_play_btn) {
		lv_obj_set_style_opa(trip_play_btn, folders ? LV_OPA_COVER : LV_OPA_50, 0);
	}
}

// ---- playing ----------------------------------------------------------------

typedef struct {
	bool shuffled;
	int ndirs;
	char dirs[TRIP_FOLDERS][512];
	int count;
	char **paths;
} trip_job_t;

static void trip_done(void *user) {
	trip_job_t *job = user;
	bool watched = toast_busy_showing(); // see foryou_done
	toast_busy_end();
	atomic_store(&foryou_busy, false);
	if (!watched) {
		// nothing: the busy card was put away by a tap
	} else if (job->count > 0) {
		device_state_play_list_ordered((const char *const *)job->paths, job->count, 0);
		player_refresh_now_playing();
		switch_screen(player_screen);
	} else {
		gui_notify_popup("foryou_none");
	}
	library_suggest_free(job->paths, job->count);
	free(job);
}

static void *trip_worker(void *user) {
	trip_job_t *job = user;
	thread_be_low_priority("mix viagem");
	const char *dirs[TRIP_FOLDERS];
	for (int i = 0; i < job->ndirs; i++) {
		dirs[i] = job->dirs[i];
	}
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	job->count = library_trip_suggest(job->shuffled, dirs, job->ndirs, &job->paths);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	printf("foryou: mix viagem picked %d track(s) in %ld ms%s\n", job->count,
		   (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000),
		   library_scan_running() ? " (library update running)" : "");
	for (int tries = 0; !gui_post(trip_done, job); tries++) {
		if (tries > 100) {
			library_suggest_free(job->paths, job->count);
			free(job);
			atomic_store(&foryou_busy, false);
			return NULL;
		}
		usleep(50 * 1000);
	}
	return NULL;
}

// Plays the marked folders, or only `only` when it is not -1.
static void trip_play(int only) {
	if (!gui_card_available()) {
		gui_notify_no_card();
		return;
	}
	trip_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	job->shuffled = trip_shuffled;
	for (int i = 0; i < trip_ndirs; i++) {
		if (only >= 0 ? i == only : trip_on[i]) {
			snprintf(job->dirs[job->ndirs++], sizeof(job->dirs[0]), "%s", trip_dirs[i]);
		}
	}
	if (job->ndirs == 0) {
		free(job);
		gui_notify_popup("foryou_trip_pick_one");
		return;
	}
	bool expected = false;
	if (!atomic_compare_exchange_strong(&foryou_busy, &expected, true)) {
		free(job);
		toast_plain("foryou_working");
		return;
	}
	toast_busy_dismissable("foryou_working"); // a tap puts it away: never a dead screen while the library is busy
	pthread_t thread;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&thread, &attr, trip_worker, job) != 0) {
		toast_busy_end();
		free(job);
		atomic_store(&foryou_busy, false);
		gui_notify_popup("foryou_none");
	}
	pthread_attr_destroy(&attr);
}

// ---- counting ---------------------------------------------------------------

typedef struct {
	unsigned generation;
	int ndirs;
	char dirs[TRIP_FOLDERS][512];
	int counts[TRIP_FOLDERS];
} trip_count_job_t;

static void trip_counted(void *user) {
	trip_count_job_t *job = user;
	if (job->generation == trip_generation && job->ndirs == trip_ndirs) {
		memcpy(trip_count, job->counts, sizeof(int) * (size_t)job->ndirs);
		trip_paint();
	}
	free(job);
}

static void *trip_count_worker(void *user) {
	trip_count_job_t *job = user;
	thread_be_low_priority("mix viagem count");
	const char *dirs[TRIP_FOLDERS];
	for (int i = 0; i < job->ndirs; i++) {
		dirs[i] = job->dirs[i];
	}
	library_trip_counts(dirs, job->ndirs, job->counts);
	for (int tries = 0; !gui_post(trip_counted, job); tries++) {
		if (tries > 100) {
			free(job);
			return NULL;
		}
		usleep(50 * 1000);
	}
	return NULL;
}

static void trip_count_start(void) {
	trip_count_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	job->generation = trip_generation;
	job->ndirs = trip_ndirs;
	memcpy(job->dirs, trip_dirs, sizeof(job->dirs));
	pthread_t thread;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&thread, &attr, trip_count_worker, job) != 0) {
		free(job);
	}
	pthread_attr_destroy(&attr);
}

// ---- the screen ---------------------------------------------------------------

static void trip_row_clicked_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	int i = (int)(intptr_t)lv_event_get_user_data(e);
	if (i < 0 || i >= trip_ndirs) {
		return;
	}
	trip_on[i] = !trip_on[i];
	trip_save_selection();
	trip_paint();
}

// A hold: that folder alone, now. Its click that follows is swallowed.
static bool trip_long_pressed;

static void trip_row_long_cb(lv_event_t *e) {
	int i = (int)(intptr_t)lv_event_get_user_data(e);
	if (i < 0 || i >= trip_ndirs) {
		return;
	}
	trip_long_pressed = true;
	trip_play(i);
}

static void trip_row_short_cb(lv_event_t *e) {
	if (trip_long_pressed) {
		trip_long_pressed = false;
		return;
	}
	trip_row_clicked_cb(e);
}

static void trip_all_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(trip_all_switch, LV_STATE_CHECKED);
	for (int i = 0; i < trip_ndirs; i++) {
		trip_on[i] = on;
	}
	trip_save_selection();
	trip_paint();
}

// Shuffled or in order, right on the screen and remembered, instead of asked
// every time before it opens.
static void trip_shuffle_cb(lv_event_t *e) {
	(void)e;
	trip_shuffled = lv_obj_has_state(trip_shuffle_switch, LV_STATE_CHECKED);
	config_set_bool("foryou", "trip_shuffle", trip_shuffled);
}

static void trip_play_cb(lv_event_t *e) {
	(void)e;
	trip_play(-1);
}

static void trip_build_rows(void) {
	lv_obj_clean(trip_list);
	memset(trip_rows, 0, sizeof(trip_rows));
	memset(trip_counts_lbl, 0, sizeof(trip_counts_lbl));

	for (int i = 0; i < trip_ndirs; i++) {
		lv_obj_t *row = lv_btn_create(trip_list);
		lv_obj_set_size(row, lv_pct(100), bp_pick(48, 76));
		lv_obj_add_style(row, &theme_style_card, 0);
		lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(row, 12, 0);
		lv_obj_set_style_shadow_width(row, 0, 0);
		lv_obj_set_style_pad_hor(row, bp_pick(8, 16), 0);
		lv_obj_set_event_bubble(row, true);
		lv_obj_add_event_cb(row, trip_row_short_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
		lv_obj_add_event_cb(row, trip_row_long_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)i);

		lv_obj_t *name = lv_label_create(row); // child 0
		lv_label_set_text(name, trip_folder_name(trip_dirs[i]));
		lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
		lv_obj_set_width(name, lv_pct(80));
		lv_obj_add_style(name, &theme_style_text, 0);
		lv_obj_set_style_text_font(name, &font_ui_24, 0);
		// One line, centred: the track count under it did not fit the V1's row
		// and was drawn over the name, so it is no longer shown.
		lv_obj_align(name, LV_ALIGN_LEFT_MID, 0, 0);

		lv_obj_t *count = lv_label_create(row); // child 1
		lv_obj_add_style(count, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(count, &font_ui_18, 0);
		lv_obj_align(count, LV_ALIGN_BOTTOM_LEFT, 0, bp_pick(-2, -6));
		lv_obj_set_hidden(count, true);
		trip_counts_lbl[i] = count;

		lv_obj_t *mark = lv_image_create(row); // child 2
		lv_obj_add_style(mark, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(mark, LV_OPA_COVER, 0);
		// Smaller than the icon's own size, so the circle sits inside the row.
		lv_image_set_scale(mark, bp_pick(150, 256));
		lv_obj_align(mark, LV_ALIGN_RIGHT_MID, 0, 0);

		trip_rows[i] = row;
	}

	lv_obj_t *hint = lv_label_create(trip_list);
	lv_label_set_text(hint, tr("foryou_trip_hint"));
	lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(hint, lv_pct(100));
	lv_obj_add_style(hint, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(hint, &font_ui_18, 0);
	lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
}

static void trip_build_screen(void) {
	trip_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(trip_screen, trip_cfg, "foryou_trip");

	// The way out of the screen first, where the thumb already is.
	trip_play_btn = lv_btn_create(container);
	lv_obj_set_size(trip_play_btn, lv_pct(100), bp_pick(44, 72));
	lv_obj_add_style(trip_play_btn, &theme_style_accent_bg, 0);
	lv_obj_set_style_radius(trip_play_btn, bp_pick(22, 36), 0);
	lv_obj_set_style_shadow_width(trip_play_btn, 0, 0);
	lv_obj_set_flex_flow(trip_play_btn, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(trip_play_btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(trip_play_btn, 8, 0);
	lv_obj_set_event_bubble(trip_play_btn, true);
	lv_obj_add_event_cb(trip_play_btn, trip_play_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *icon = lv_image_create(trip_play_btn);
	lv_image_set_src(icon, &icon_play);
	lv_obj_set_style_image_recolor(icon, theme_on_accent(), 0);
	lv_obj_set_style_image_recolor_opa(icon, LV_OPA_COVER, 0);

	trip_play_label = lv_label_create(trip_play_btn);
	lv_obj_set_style_text_font(trip_play_label, &font_ui_24, 0);
	lv_obj_set_style_text_color(trip_play_label, theme_on_accent(), 0);

	settingsrow_toggle(container, "foryou_trip_random", &trip_shuffle_switch, trip_shuffle_cb);
	settingsrow_toggle(container, "foryou_trip_all", &trip_all_switch, trip_all_cb);

	trip_list = lv_obj_create(container);
	lv_obj_set_size(trip_list, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(trip_list, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(trip_list, 0, 0);
	lv_obj_set_style_pad_all(trip_list, 0, 0);
	lv_obj_set_style_pad_row(trip_list, bp_pick(4, 8), 0);
	lv_obj_set_flex_flow(trip_list, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_scrollable(trip_list, false);
	lv_obj_set_event_bubble(trip_list, true);

	switcher_attach_back_gesture(trip_screen);
}

// One folder needs no choosing: it plays at once, shuffled or not as last set.
static void trip_choose(void *user) {
	(void)user;
	trip_shuffled = config_get_bool("foryou", "trip_shuffle", true);
	trip_ndirs = library_excluded_folders(trip_dirs, TRIP_FOLDERS);
	if (trip_ndirs <= 0) {
		gui_notify_popup("foryou_trip_no_folders");
		return;
	}
	if (trip_ndirs == 1 || !trip_cfg) {
		trip_load_selection();
		for (int i = 0; i < trip_ndirs; i++) {
			trip_on[i] = trip_ndirs == 1 ? true : trip_on[i];
		}
		trip_play(-1);
		return;
	}
	if (!trip_screen) {
		trip_build_screen();
	}
	trip_load_selection();
	if (trip_shuffled) {
		lv_obj_add_state(trip_shuffle_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(trip_shuffle_switch, LV_STATE_CHECKED);
	}
	for (int i = 0; i < trip_ndirs; i++) {
		trip_count[i] = -1;
	}
	trip_generation++;
	trip_build_rows();
	trip_paint();
	lv_obj_scroll_to_y(lv_obj_get_parent(trip_play_btn), 0, LV_ANIM_OFF);
	switch_screen(trip_screen);
	trip_count_start();
}

void foryou_init(gui_config_t *cfg) { trip_cfg = cfg; }

// Mix viagem: the folders kept out of the mixes, and only those. Asked first
// whether shuffled (across every one of those folders) or in order.
static void foryou_trip(void *user) {
	(void)user;
	if (!library_has_excluded_folders()) {
		gui_notify_popup("foryou_trip_no_folders");
		return;
	}
	// Straight to the screen: shuffled or in order is a switch on it now.
	trip_choose(NULL);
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
