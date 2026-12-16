#include "dacpage.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "src/gui/shell/confirm.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/settings/musicsettings.h"
#include "src/system/core/lang.h"
#include "src/system/audio/eq.h"
#include "src/system/audio/usbdac.h"

lv_obj_t *dacpage_screen;

static lv_obj_t *mode_switch;
static lv_obj_t *low_latency_switch;
static lv_obj_t *mode_po_pill;
static lv_obj_t *mode_phone_pill;
static lv_obj_t *gain_low_pill;
static lv_obj_t *gain_high_pill;
static lv_obj_t *rate_label;  // the big sample-rate number
static lv_obj_t *unit_label;  // "kHz" beside it
static lv_obj_t *badge;		  // PCM / DSD pill
static lv_obj_t *badge_label;
static lv_obj_t *status_label;
static const lv_font_t *rate_font_big;
static const lv_font_t *rate_font_small;

// The three quick tiles under the readout, as on the stock DAC screen.
enum { TILE_EQ, TILE_PEQ, TILE_GAIN, TILE_COUNT };
static lv_obj_t *tile_value[TILE_COUNT];
static lv_obj_t *tile_value_label[TILE_COUNT];
static lv_color_t tile_text_color;
static lv_obj_t *charge_btn;
static lv_obj_t *charge_glyph;
static lv_timer_t *poll_timer;
static unsigned last_serial = (unsigned)-1;
static int last_host = -1; // usbdac_host_connected() at the last redraw, -1 when the mode is off
static lv_color_t status_normal_color; // the theme's colour, captured at build time

static void refresh_tiles(void);

static void refresh_charge_glyph(void) {
	if (!charge_glyph) {
		return;
	}
	// A lightning bolt when the cable is allowed to charge, the struck-through
	// one when it is not.
	lv_image_set_src(charge_glyph, usbdac_charging_enabled() ? &icon_zap : &icon_zap_off);
}

// Output mode, like the stock Phone DAC screen's dropdown (PO / Phone):
// PO is the headphone jack (this screen, the DAC mode the player already
// has); Phone routes the same USBDAC stream to the phone Bluetooth sink.
// Values are the pills themselves: 0 = PO, 1 = Phone.
static void refresh_mode_pills(void) {
	if (!mode_po_pill || !mode_phone_pill) return;
	int m = usbdac_output_mode();
	settingsrow_pill_active(mode_po_pill, m == USBDAC_OUTPUT_PO);
	settingsrow_pill_active(mode_phone_pill, m == USBDAC_OUTPUT_PHONE);
}

static void refresh_gain_pills(void) {
	if (!gain_low_pill || !gain_high_pill) return;
	bool hi = musicsettings_high_gain();
	settingsrow_pill_active(gain_low_pill, !hi);
	settingsrow_pill_active(gain_high_pill, hi);
}

static void mode_pick_cb(lv_event_t *e) {
	int v = (int)(intptr_t)lv_event_get_user_data(e);
	usbdac_set_output_mode(v);
	refresh_mode_pills();
}

static void gain_pick_cb(lv_event_t *e) {
	int v = (int)(intptr_t)lv_event_get_user_data(e);
	musicsettings_set_high_gain(v != 0);
	refresh_gain_pills();
	refresh_tiles();
}

static bool tile_is_on(int tile) {
	switch (tile) {
	case TILE_EQ:
		return eq_get_enabled();
	case TILE_PEQ:
		return peq_get_enabled();
	default:
		return musicsettings_high_gain();
	}
}

// What each tile last showed, -1 = not drawn yet. The poll below asks every
// half second; redrawing unchanged tiles that often costs a render on the
// single core, which in low-latency DAC mode (46 ms buffer) is enough to
// delay the AIC worker and crackle the wired output.
static int tile_drawn[TILE_COUNT] = {-1, -1, -1};

static void refresh_tiles(void) {
	for (int i = 0; i < TILE_COUNT; i++) {
		if (!tile_value[i]) {
			continue;
		}
		bool on = tile_is_on(i);
		if (tile_drawn[i] == (int)on) {
			continue;
		}
		tile_drawn[i] = on;
		const char *key = i == TILE_GAIN ? (on ? "dac_gain_high" : "dac_gain_low") : (on ? "dac_val_on" : "dac_val_off");
		lv_label_set_text(tile_value_label[i], tr(key));
		lv_obj_remove_style(tile_value[i], &theme_style_accent_bg, 0);
		lv_obj_remove_style(tile_value[i], &theme_style_card_pressed, 0);
		if (on) {
			lv_obj_add_style(tile_value[i], &theme_style_accent_bg, 0);
			lv_obj_set_style_text_color(tile_value_label[i], theme_on_accent(), 0);
		} else {
			lv_obj_add_style(tile_value[i], &theme_style_card_pressed, 0);
			lv_obj_set_style_text_color(tile_value_label[i], tile_text_color, 0);
		}
	}
}

static void tile_cb(lv_event_t *e) {
	int tile = (int)(intptr_t)lv_event_get_user_data(e);
	switch (tile) {
	case TILE_EQ:
		eq_set_enabled(!eq_get_enabled());
		break;
	case TILE_PEQ:
		peq_set_enabled(!peq_get_enabled());
		break;
	default:
		musicsettings_set_high_gain(!musicsettings_high_gain());
		break;
	}
	refresh_tiles();
}

// The readout: the rate in large type, its unit beside it, the PCM/DSD pill.
// "--" while nothing is coming from the computer.
static void show_rate(const char *number, const char *unit, const char *format) {
	lv_label_set_text(rate_label, number);
	lv_obj_set_style_text_font(rate_label, strlen(number) > 4 ? rate_font_small : rate_font_big, 0);
	lv_label_set_text(unit_label, unit);
	// The unit and the status follow the number, whose width just changed.
	lv_obj_update_layout(rate_label);
	lv_obj_align_to(unit_label, rate_label, LV_ALIGN_OUT_RIGHT_BOTTOM, 4, -8);
	lv_obj_align_to(status_label, rate_label, LV_ALIGN_OUT_BOTTOM_LEFT, 0, 0);
	if (format) {
		lv_label_set_text(badge_label, format);
		lv_obj_set_hidden(badge, false);
	} else {
		lv_obj_set_hidden(badge, true);
	}
}

static void refresh(void) {
	usbdac_state_t st;
	usbdac_get_state(&st);
	refresh_tiles();
	refresh_mode_pills();
	refresh_gain_pills();

	// The switch follows the mode rather than the finger: a start that failed
	// must not leave the toggle sitting proudly in the on position.
	if (st.active || st.starting) {
		lv_obj_add_state(mode_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(mode_switch, LV_STATE_CHECKED);
	}

	// Dimmed when the mode is off, but never LV_STATE_DISABLED: a disabled LVGL
	// object stops receiving presses altogether, so the button stays clickable
	// and explains itself instead of silently doing nothing.
	lv_obj_set_style_opa(charge_glyph, st.active ? LV_OPA_COVER : LV_OPA_40, 0);
	refresh_charge_glyph();

	// Back to the theme's colour unless the checks below make it red. Set, never
	// removed: lv_obj_remove_style(obj, NULL, ...) drops every local style on
	// that part, width, font and alignment included. The colour to restore is
	// captured at build time, before anything local is set over it.
	lv_obj_set_style_text_color(status_label, status_normal_color, 0);

	if (st.error[0]) {
		show_rate("--", "", NULL);
		lv_label_set_text(status_label, st.error);
		lv_obj_set_style_text_color(status_label, lv_color_make(224, 27, 36), 0);
		return;
	}

	if (st.starting) {
		show_rate("--", "", NULL);
		lv_label_set_text(status_label, tr("dac_turning_on_2"));
		return;
	}

	if (!st.active) {
		show_rate("--", "", NULL);
		lv_label_set_text(status_label, ""); // off: the switch above already says so
		return;
	}

	if (!st.streaming) {
		show_rate("--", "kHz", NULL);
		lv_label_set_text(status_label, tr(usbdac_host_connected() ? "dac_waiting" : "dac_connect_pc"));
		return;
	}

	// The rate is the host's choice: the gadget announces the whole range and
	// the computer picks one. Sample rate only: the driver always delivers
	// 32-bit words whatever the host negotiated, so a bit depth would always
	// read 32.
	char number[16];
	if (st.sample_rate % 1000 == 0) {
		snprintf(number, sizeof(number), "%d", st.sample_rate / 1000);
	} else {
		snprintf(number, sizeof(number), "%.1f", st.sample_rate / 1000.0);
	}
	show_rate(number, "kHz", st.dsd ? "DSD" : "PCM");
	lv_label_set_text(status_label, tr(st.low_latency_fallback ? "dac_low_latency_fallback" : "dac_playing"));
}

static void poll_cb(lv_timer_t *timer) {
	(void)timer;
	if (lv_screen_active() != dacpage_screen) {
		return;
	}
	// EQ, PEQ and gain can also change from the control centre.
	refresh_tiles();
	unsigned now = usbdac_serial();
	// The cable going in or out does not touch the DAC state, so watch the
	// controller too while the mode is on.
	// No sysfs read while audio is streaming: the host is connected by
	// definition, and the read is one more thing for the single core.
	int host = -1;
	if (usbdac_is_active()) {
		usbdac_state_t st;
		usbdac_get_state(&st);
		host = st.streaming ? 1 : (int)usbdac_host_connected();
	}
	if (now == last_serial && host == last_host) {
		return;
	}
	last_serial = now;
	last_host = host;
	refresh();
}

// Applies whatever the switch currently says.
static void apply_mode_from_switch(void) {
	if (lv_obj_has_state(mode_switch, LV_STATE_CHECKED)) {
		usbdac_start(); // a failure lands in the state, and refresh() shows it
	} else {
		usbdac_stop();
	}
	last_serial = (unsigned)-1;
	refresh();
}

// The whole row toggles, not just the switch: a 68x36 switch at the far edge of
// the screen is a small target, and the row gives one the width of the page
// whatever else may sit over that corner.
static void mode_row_cb(lv_event_t *e) {
	(void)e;
	if (lv_obj_has_state(mode_switch, LV_STATE_CHECKED)) {
		lv_obj_remove_state(mode_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_add_state(mode_switch, LV_STATE_CHECKED);
	}
	apply_mode_from_switch();
}

static void mode_cb(lv_event_t *e) {
	(void)e;
	// The stored switch rather than the event target, matching every other
	// toggle in the settings pages: the target of a VALUE_CHANGED can be the
	// row rather than the switch depending on how the row was built.
	apply_mode_from_switch();
}

static void apply_low_latency_from_switch(void) {
	usbdac_set_low_latency(lv_obj_has_state(low_latency_switch, LV_STATE_CHECKED));
	last_serial = (unsigned)-1;
	refresh();
}

static void low_latency_row_cb(lv_event_t *e) {
	(void)e;
	if (lv_obj_has_state(low_latency_switch, LV_STATE_CHECKED)) {
		lv_obj_remove_state(low_latency_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_add_state(low_latency_switch, LV_STATE_CHECKED);
	}
	apply_low_latency_from_switch();
}

static void low_latency_cb(lv_event_t *e) {
	(void)e;
	apply_low_latency_from_switch();
}

static bool leaving;

// Leaves for real; the guard below lets the chevron through once `leaving` is
// set. Deferred by one turn of the event loop because really_leave() runs from
// inside the confirmation dialog's own handler, and navigating out from under a
// dialog that is still closing leaves the screen change undone.
static void leave_async(void *user) {
	(void)user;
	back_btn_cb(NULL);
	leaving = false;
}

static void really_leave(void *user) {
	(void)user;
	usbdac_stop();
	last_serial = (unsigned)-1;
	refresh();
	leaving = true;
	lv_async_call(leave_async, NULL);
}

// The back chevron and the swipe both come through here. Returning true means
// "handled, stay put": DAC mode is not something to wander out of by accident
// with a computer streaming through the cable. Once it is off the guard steps
// aside and back works as it does anywhere else.
static bool back_guard(void) {
	if (leaving || !usbdac_is_active()) {
		return false;
	}
	confirm_show("dac_leave_dac_mode",
				 "dac_leave_confirm_note", "leave",
				 really_leave, NULL);
	return true;
}

static void charge_cb(lv_event_t *e) {
	(void)e;
	if (!usbdac_is_active()) {
		gui_notify_popup("dac_turn_dac_mode_on_first");
		return;
	}
	// The choice is written to the config, so a player set never to charge in
	// DAC mode stays that way across reboots.
	bool now_on = !usbdac_charging_enabled();
	usbdac_set_charging(now_on);
	refresh_charge_glyph();

	// The two glyphs differ by one thin diagonal stroke, which at 34 px is not
	// enough to tell a state change from a button that did nothing. Say it in
	// words as well.
	gui_notify_popup(now_on ? "dac_usb_charging_on" : "dac_usb_charging_off");
}

bool dacpage_is_holding(void) {
	return usbdac_is_active() && lv_screen_active() == dacpage_screen;
}

// Same shape as the corner buttons on the music page.
static lv_obj_t *corner_button(gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph, lv_obj_t **glyph_out) {
	lv_obj_t *button = lv_btn_create(dacpage_screen);
	settingsrow_place_corner_button(button, cfg, slot);
	lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(button, 0, 0);
	lv_obj_set_style_shadow_width(button, 0, 0);
	lv_obj_set_style_pad_all(button, 0, 0);

	lv_obj_t *icon = lv_image_create(button);
	lv_image_set_src(icon, glyph);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	settingsrow_scale_corner_icon(icon, cfg);
	lv_obj_center(icon);
	if (glyph_out) {
		*glyph_out = icon;
	}
	return button;
}

static void loaded_cb(lv_event_t *e) {
	(void)e;
	last_serial = (unsigned)-1;
	refresh();
}

void dacpage_init(gui_config_t *cfg) {
	const bool compact = cfg->screen_width < 320;
	lv_obj_t *container = settingsrow_page(dacpage_screen, cfg, "dac");

	// The mode is a switch, not a side effect of arriving: the page can be
	// looked at, and the charging button read, without the cable being taken
	// over the moment it opens.
	mode_switch = NULL;
	lv_obj_t *mode_row = settingsrow_toggle(container, "dac_mode", &mode_switch, mode_cb);
	lv_obj_set_clickable(mode_row, true);
	lv_obj_add_event_cb(mode_row, mode_row_cb, LV_EVENT_CLICKED, NULL);

	// The readout card, in the stock DAC screen's spirit: the rate in large
	// type with its unit, a PCM/DSD pill at the right, the status underneath.
	rate_font_big = compact ? &font_ui_64_bold : &font_ui_72;
	rate_font_small = &font_ui_36_bold;
	lv_obj_t *hero = lv_obj_create(container);
	lv_obj_add_style(hero, &theme_style_card, 0);
	lv_obj_set_size(hero, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_pad_all(hero, compact ? 10 : 16, 0);
	lv_obj_set_style_radius(hero, compact ? 14 : 20, 0);
	lv_obj_set_style_border_width(hero, 0, 0);
	lv_obj_set_style_margin_top(hero, compact ? 4 : 12, 0);
	lv_obj_remove_flag(hero, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_remove_flag(hero, LV_OBJ_FLAG_CLICKABLE);

	rate_label = lv_label_create(hero);
	lv_obj_add_style(rate_label, &theme_style_text, 0);
	lv_obj_set_style_text_font(rate_label, rate_font_big, 0);
	lv_label_set_text(rate_label, "--");
	lv_obj_align(rate_label, LV_ALIGN_TOP_LEFT, 0, 0);

	unit_label = lv_label_create(hero);
	lv_obj_add_style(unit_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(unit_label, compact ? &font_ui_20_bold : &font_ui_24_bold, 0);
	lv_label_set_text(unit_label, "");
	lv_obj_align_to(unit_label, rate_label, LV_ALIGN_OUT_RIGHT_BOTTOM, 4, -8);

	badge = lv_obj_create(hero);
	lv_obj_add_style(badge, &theme_style_accent_bg, 0);
	int badge_side = compact ? 44 : 64;
	lv_obj_set_size(badge, badge_side, badge_side);
	lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_border_width(badge, 0, 0);
	lv_obj_set_style_pad_all(badge, 0, 0);
	lv_obj_remove_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_remove_flag(badge, LV_OBJ_FLAG_CLICKABLE);
	lv_obj_align(badge, LV_ALIGN_TOP_RIGHT, 0, compact ? 10 : 14);
	badge_label = lv_label_create(badge);
	lv_obj_set_style_text_font(badge_label, compact ? &font_ui_16 : &font_ui_22_bold, 0);
	lv_obj_set_style_text_color(badge_label, theme_on_accent(), 0);
	lv_label_set_text(badge_label, "PCM");
	lv_obj_center(badge_label);
	lv_obj_set_hidden(badge, true);

	status_label = lv_label_create(hero);
	lv_obj_set_width(status_label, lv_pct(100));
	lv_label_set_long_mode(status_label, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(status_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(status_label, compact ? &font_ui_14 : &font_ui_20, 0);
	lv_obj_align_to(status_label, rate_label, LV_ALIGN_OUT_BOTTOM_LEFT, 0, compact ? 0 : 4);
	lv_label_set_text(status_label, "");
	status_normal_color = lv_obj_get_style_text_color(status_label, LV_PART_MAIN);

	// EQ, PEQ and gain, one tap each, as on the stock DAC screen.
	lv_obj_t *tiles = lv_obj_create(container);
	lv_obj_remove_style_all(tiles);
	lv_obj_set_size(tiles, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(tiles, LV_FLEX_FLOW_ROW);
	lv_obj_set_style_pad_column(tiles, compact ? 6 : 10, 0);
	lv_obj_set_style_margin_top(tiles, compact ? 2 : 8, 0);
	lv_obj_remove_flag(tiles, LV_OBJ_FLAG_SCROLLABLE);
	static const char *const captions[TILE_COUNT] = {"dac_tile_eq", "dac_tile_peq", "dac_tile_gain"};
	lv_obj_t *probe = lv_label_create(tiles);
	lv_obj_add_style(probe, &theme_style_text, 0);
	tile_text_color = lv_obj_get_style_text_color(probe, LV_PART_MAIN);
	lv_obj_delete(probe);
	for (int i = 0; i < TILE_COUNT; i++) {
		lv_obj_t *tile = lv_obj_create(tiles);
		lv_obj_remove_style_all(tile);
		lv_obj_set_height(tile, LV_SIZE_CONTENT);
		lv_obj_set_flex_grow(tile, 1);
		lv_obj_set_flex_flow(tile, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_flex_align(tile, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_row(tile, 2, 0);
		lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
		lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
		lv_obj_add_event_cb(tile, tile_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *caption = lv_label_create(tile);
		lv_obj_add_style(caption, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(caption, compact ? &font_ui_14 : &font_ui_18, 0);
		lv_label_set_text(caption, tr(captions[i]));

		lv_obj_t *value = lv_obj_create(tile);
		lv_obj_set_size(value, lv_pct(100), compact ? 34 : 48);
		lv_obj_set_style_radius(value, compact ? 10 : 14, 0);
		lv_obj_set_style_border_width(value, 0, 0);
		lv_obj_set_style_pad_all(value, 0, 0);
		lv_obj_remove_flag(value, LV_OBJ_FLAG_SCROLLABLE);
		lv_obj_remove_flag(value, LV_OBJ_FLAG_CLICKABLE); // the tile takes the press
		tile_value[i] = value;
		lv_obj_t *value_label = lv_label_create(value);
		lv_obj_set_style_text_font(value_label, compact ? &font_ui_18 : &font_ui_24_bold, 0);
		lv_obj_center(value_label);
		tile_value_label[i] = value_label;
		tile_drawn[i] = -1;
	}
	refresh_tiles();

	// Output mode and gain as pill groups, like the stock Phone DAC screen:
	// PO (headphone jack) vs Phone (Bluetooth sink), and Low vs High gain.
	// Storing the pills' int keeps the two groups symmetric with the rest of
	// the settings pages.
	lv_obj_t *mode_pills;
	settingsrow_pills(container, "dac_output_mode", &mode_pills);
	mode_po_pill = settingsrow_pill(mode_pills, "dac_mode_po", USBDAC_OUTPUT_PO, mode_pick_cb);
	mode_phone_pill = settingsrow_pill(mode_pills, "dac_mode_phone", USBDAC_OUTPUT_PHONE, mode_pick_cb);
	refresh_mode_pills();

	lv_obj_t *gain_pills;
	settingsrow_pills(container, "dac_gain", &gain_pills);
	gain_low_pill = settingsrow_pill(gain_pills, "dac_gain_low", 0, gain_pick_cb);
	gain_high_pill = settingsrow_pill(gain_pills, "dac_gain_high", 1, gain_pick_cb);
	refresh_gain_pills();

	// Smaller ALSA buffering is opt-in. It is saved across boots and can be
	// changed while the host is streaming; the worker reopens its output PCM
	// on the next input block, using a standard-buffer fallback if needed.
	low_latency_switch = NULL;
	lv_obj_t *latency_row = settingsrow_toggle(container, "dac_low_latency", &low_latency_switch, low_latency_cb);
	if (usbdac_low_latency_enabled()) {
		lv_obj_add_state(low_latency_switch, LV_STATE_CHECKED);
	}
	lv_obj_set_clickable(latency_row, true);
	lv_obj_add_event_cb(latency_row, low_latency_row_cb, LV_EVENT_CLICKED, NULL);

	charge_btn = corner_button(cfg, 0, &icon_zap, &charge_glyph);
	lv_obj_add_event_cb(charge_btn, charge_cb, LV_EVENT_CLICKED, NULL);
	// settingsrow_title reserves CORNER_BTN_SIZE on the right, but the settings
	// container spans the whole screen and is built after this button, so the
	// button must come to the front to stay reachable.
	lv_obj_move_foreground(charge_btn);
	lv_obj_set_style_opa(charge_glyph, LV_OPA_40, 0);
	refresh_charge_glyph();

	lv_obj_add_event_cb(dacpage_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_set_back_guard(dacpage_screen, back_guard);

	poll_timer = lv_timer_create(poll_cb, 500, NULL);
	(void)poll_timer;
}
