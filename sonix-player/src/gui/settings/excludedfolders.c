#include "excludedfolders.h"

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"
#include "src/system/device/system.h"
#include "src/system/library/library.h"

#define CANDIDATE_MAX 96

typedef struct {
	char path[512];
	char label[200];
	bool on;
} candidate_t;

lv_obj_t *excludedfolders_screen;

static lv_obj_t *list;
static lv_obj_t *empty_label;
static candidate_t *candidates;
static int candidate_count;

static bool is_dir(const char *path) {
	struct stat st;
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

// The folder a library usually lives in, whose own folders are offered too:
// "Músicas/Grazi" as well as "Músicas".
static bool is_music_folder(const char *name) {
	static const char *const NAMES[] = {"music", "musics", "musicas", "músicas", "musica", "música", "musik", "musique"};
	for (size_t i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]); i++) {
		if (strcasecmp(name, NAMES[i]) == 0) {
			return true;
		}
	}
	return false;
}

static bool candidate_known(const char *path) {
	for (int i = 0; i < candidate_count; i++) {
		if (strcmp(candidates[i].path, path) == 0) {
			return true;
		}
	}
	return false;
}

static void candidate_push(const char *path, const char *label) {
	if (candidate_count >= CANDIDATE_MAX || candidate_known(path)) {
		return;
	}
	candidate_t *c = &candidates[candidate_count++];
	snprintf(c->path, sizeof(c->path), "%s", path);
	snprintf(c->label, sizeof(c->label), "%s", label);
	c->on = library_path_excluded(path);
}

static int candidate_cmp(const void *a, const void *b) {
	return strcasecmp(((const candidate_t *)a)->label, ((const candidate_t *)b)->label);
}

static void scan_dir(const char *dir, const char *label_prefix, bool descend) {
	DIR *d = opendir(dir);
	if (!d) {
		return;
	}
	struct dirent *e;
	while ((e = readdir(d)) != NULL && candidate_count < CANDIDATE_MAX) {
		if (e->d_name[0] == '.') {
			continue;
		}
		char path[512];
		if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path) || !is_dir(path)) {
			continue;
		}
		char label[200];
		snprintf(label, sizeof(label), "%s%s", label_prefix, e->d_name);
		candidate_push(path, label);
		if (descend && is_music_folder(e->d_name)) {
			char prefix[200];
			snprintf(prefix, sizeof(prefix), "%s / ", e->d_name);
			scan_dir(path, prefix, false);
		}
	}
	closedir(d);
}

static void load_candidates(void) {
	candidate_count = 0;
	const char *root = storage_sd_root();
	if (root) {
		scan_dir(root, "", true);
	}
	// What is excluded already stays on the list even if it is no longer one of
	// the folders scanned above, so it can still be switched back.
	char saved[32][512];
	int n = library_excluded_folders(saved, 32);
	for (int i = 0; i < n; i++) {
		const char *label = saved[i];
		size_t rl = root ? strlen(root) : 0;
		if (root && strncmp(saved[i], root, rl) == 0 && saved[i][rl] == '/') {
			label = saved[i] + rl + 1;
		}
		candidate_push(saved[i], label);
	}
	qsort(candidates, (size_t)candidate_count, sizeof(candidates[0]), candidate_cmp);
}

static void save(void) {
	const char *dirs[32];
	int n = 0;
	for (int i = 0; i < candidate_count && n < 32; i++) {
		if (candidates[i].on) {
			dirs[n++] = candidates[i].path;
		}
	}
	library_save_excluded_folders(dirs, n);
}

static void toggle_cb(lv_event_t *e) {
	lv_obj_t *sw = lv_event_get_target(e);
	int i = (int)(intptr_t)lv_obj_get_user_data(sw);
	if (i < 0 || i >= candidate_count) {
		return;
	}
	candidates[i].on = lv_obj_has_state(sw, LV_STATE_CHECKED);
	save();
}

static void rebuild(void) {
	lv_obj_clean(list);
	load_candidates();
	for (int i = 0; i < candidate_count; i++) {
		lv_obj_t *sw = NULL;
		settingsrow_toggle(list, candidates[i].label, &sw, toggle_cb);
		if (sw) {
			lv_obj_set_user_data(sw, (void *)(intptr_t)i);
			lv_obj_set_state(sw, LV_STATE_CHECKED, candidates[i].on);
		}
	}
	lv_obj_set_hidden(empty_label, candidate_count > 0);
}

static void screen_cb(lv_event_t *e) {
	if (lv_event_get_code(e) == LV_EVENT_SCREEN_LOAD_START) {
		rebuild();
	}
}

void excludedfolders_init(gui_config_t *cfg) {
	candidates = calloc(CANDIDATE_MAX, sizeof(*candidates));
	excludedfolders_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(excludedfolders_screen, cfg, "excluded_folders_title");

	lv_obj_t *note = lv_label_create(container);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, lv_pct(100));
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_22, 0);
	lv_label_set_text(note, tr("excluded_folders_note"));

	list = lv_obj_create(container);
	lv_obj_remove_style_all(list);
	lv_obj_set_size(list, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_pad_row(list, 8, 0);
	lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_event_bubble(list, true);

	empty_label = lv_label_create(container);
	lv_label_set_long_mode(empty_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(empty_label, lv_pct(100));
	lv_obj_set_style_text_align(empty_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(empty_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(empty_label, &font_ui_24, 0);
	lv_obj_set_style_pad_top(empty_label, 40, 0);
	lv_label_set_text(empty_label, tr("excluded_folders_empty"));

	lv_obj_add_event_cb(excludedfolders_screen, screen_cb, LV_EVENT_SCREEN_LOAD_START, NULL);
	switcher_attach_back_gesture(excludedfolders_screen);
}
