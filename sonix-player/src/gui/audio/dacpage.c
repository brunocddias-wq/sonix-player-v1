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
#include "src/gui/shell/topbar.h"
#include "src/gui/settings/musicsettings.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/audio/eq.h"
#include "src/system/audio/usbdac.h"

lv_obj_t *dacpage_screen;

static lv_obj_t *mode_switch;
static lv_obj_t *low_latency_switch;
static lv_obj_t *rate_label;  // the big sample-rate number
static lv_obj_t *unit_label;  // "kHz" beside it
static lv_obj_t *badge;		  // PCM / DSD pill
static lv_obj_t *badge_label;
static lv_obj_t *status_label;
static const lv_font_t *rate_font_big;
static const lv_font_t *rate_font_small;
static int status_dy; // status label offset under the rate

// The three quick columns under the readout, as on the stock DAC screen:
// EQ | Modo de saída | Ganho. Cada coluna tem um rótulo pequeno em cima e um
// botão retangular embaixo com o valor atual.
enum { COL_EQ, COL_HOST, COL_GAIN, COL_COUNT };
static lv_obj_t *col_btn[COL_COUNT];
static lv_obj_t *col_value[COL_COUNT];
static int col_drawn[COL_COUNT]; // last value index drawn, -1 = not drawn yet
static lv_obj_t *charge_btn;
static lv_obj_t *charge_glyph;
static lv_timer_t *poll_timer;
static unsigned last_serial = (unsigned)-1;
static int last_host = -1; // usbdac_host_connected() at the last redraw, -1 when the mode is off
static lv_color_t status_normal_color; // the theme's colour, captured at build time
static lv_color_t col_text_color;      // inactive column text, captured at build time
static lv_color_t col_idle_bg;         // inactive button fill, captured at build time

// The stock DAC screen fills the active value (and the PCM/DSD disc) yellow
// with black text, whatever the rest of the theme does.
#define DAC_ACTIVE_BG lv_color_hex(0xF5C518)
#define DAC_ACTIVE_TEXT lv_color_hex(0x000000)

// Landscape view. With the output on PO (the headphone jack) the player lies
// on its side next to the computer, so the page turns 90 degrees: the same
// widgets are moved into a 320x240 frame that is drawn rotated over the page.
// Phone (Bluetooth) keeps the upright page. Nothing is duplicated; the frame
// only borrows the readout card, the columns and the two rows.
static gui_config_t *page_cfg;
static lv_obj_t *page_container; // the upright page's scrolling column
static lv_obj_t *mode_row_obj;
static lv_obj_t *hero_obj;
static lv_obj_t *cols_obj;
static lv_obj_t *latency_row_obj;
static lv_obj_t *land_root;  // the rotated frame, hidden while upright
static lv_obj_t *land_head;  // chevron, title and the charge button
static lv_obj_t *land_body;  // takes the borrowed widgets
static int landscape_shown = -1; // -1 = not applied yet
static int row_h_upright;        // the toggle rows' own height, restored when upright
#define LAND_ROW_H 40            // toggle rows while lying down: the frame is 240 tall

static void refresh_columns(void);
static void apply_orientation(void);

static void refresh_charge_glyph(void) {
	if (!charge_glyph) {
		return;
	}
	// A lightning bolt when the cable is allowed to charge, the struck-through
	// one when it is not.
	lv_image_set_src(charge_glyph, usbdac_charging_enabled() ? &icon_zap : &icon_zap_off);
}

// col_drawn holds each column's last value. The poll below asks every half
// second; redrawing unchanged columns that often costs a render on the single
// core, which in low-latency DAC mode (46 ms buffer) is enough to delay the
// AIC worker and crackle the wired output.

// EQ column: when PEQ is on the column reads "PEQ"; otherwise it shows EQ's
// own On/Off. Tapping toggles PEQ first (turning it off), then EQ.
static int eq_column_value(void) {
	if (peq_get_enabled()) {
		return 2; // PEQ
	}
	return eq_get_enabled() ? 1 : 0; // On / Off
}

// What the cable goes to: 0 = a computer (the player lies on its side, so the
// page turns to landscape), 1 = a phone (held upright). It changes nothing in
// the audio, only how the page stands.
#define DAC_HOST_PC 0
#define DAC_HOST_PHONE 1
static int host_cache = -1; // read once; the poll asks twice a second
static int host_column_value(void) {
	if (host_cache < 0) {
		host_cache = config_get_int("usb", "dac_host", DAC_HOST_PC) == DAC_HOST_PHONE ? DAC_HOST_PHONE : DAC_HOST_PC;
	}
	return host_cache;
}

static int gain_column_value(void) {
	return musicsettings_high_gain() ? 1 : 0; // High / Low
}

static const char *column_key(int col, int value) {
	switch (col) {
	case COL_EQ:
		switch (value) {
		case 2: return "peq";
		case 1: return "dac_val_on";
		default: return "dac_val_off";
		}
	case COL_HOST:
		return value == DAC_HOST_PC ? "dac_host_pc" : "dac_host_phone";
	default: // COL_GAIN
		return value == 0 ? "dac_gain_low" : "dac_gain_high";
	}
}

static void refresh_columns(void) {
	int values[COL_COUNT] = {eq_column_value(), host_column_value(), gain_column_value()};
	for (int i = 0; i < COL_COUNT; i++) {
		if (!col_btn[i]) {
			continue;
		}
		if (col_drawn[i] == values[i]) {
			continue;
		}
		col_drawn[i] = values[i];
		lv_label_set_text(col_value[i], tr(column_key(i, values[i])));
		// PC / Phone is a choice, not an on/off: always the plain grey button.
		bool active = i != COL_HOST && values[i] != 0;
		lv_obj_set_style_bg_color(col_btn[i], active ? DAC_ACTIVE_BG : col_idle_bg, 0);
		lv_obj_set_style_text_color(col_value[i], active ? DAC_ACTIVE_TEXT : col_text_color, 0);
	}
}

static void column_cb(lv_event_t *e) {
	int col = (int)(intptr_t)lv_event_get_user_data(e);
	switch (col) {
	case COL_EQ:
		if (peq_get_enabled()) {
			peq_set_enabled(false);
		} else {
			eq_set_enabled(!eq_get_enabled());
		}
		break;
	case COL_HOST:
		host_cache = host_column_value() == DAC_HOST_PC ? DAC_HOST_PHONE : DAC_HOST_PC;
		config_set_int("usb", "dac_host", host_cache);
		config_save();
		// A computer has power to spare; a phone pays for every milliamp the
		// player draws. The lightning button still overrides it afterwards.
		usbdac_set_charging(host_cache == DAC_HOST_PC);
		refresh_charge_glyph(); // no popup: it would stand upright over the turned page
		refresh_columns();
		apply_orientation(); // PC lies the page down, Phone stands it up
		return;
	default: // COL_GAIN
		musicsettings_set_high_gain(!musicsettings_high_gain());
		break;
	}
	refresh_columns();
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
	lv_obj_align_to(status_label, rate_label, LV_ALIGN_OUT_BOTTOM_LEFT, 0, status_dy);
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
	refresh_columns();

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
	refresh_columns();
	apply_orientation(); // a no-op unless the output mode changed elsewhere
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

static void land_back_cb(lv_event_t *e) {
	(void)e;
	back_btn_cb(NULL); // the same way out as the chevron, guard included
}

// The rotated frame: 320x240, centred on the 240x320 page and turned a
// quarter clockwise around its middle, so it covers the panel exactly. The
// player is meant to lie with its top to the left. LVGL maps touches back
// through the rotation, so the borrowed widgets stay tappable.
static void build_landscape_frame(void) {
	const int w = (int)page_cfg->screen_height; // landscape width = panel height
	const int h = (int)page_cfg->screen_width;
	const bool compact = page_cfg->screen_width < 320;

	land_root = lv_obj_create(dacpage_screen);
	lv_obj_remove_style_all(land_root);
	lv_obj_add_style(land_root, &theme_style_screen, 0);
	lv_obj_set_style_bg_opa(land_root, LV_OPA_COVER, 0);
	lv_obj_set_size(land_root, w, h);
	lv_obj_set_pos(land_root, (h - w) / 2, (w - h) / 2);
	lv_obj_set_style_transform_pivot_x(land_root, w / 2, 0);
	lv_obj_set_style_transform_pivot_y(land_root, h / 2, 0);
	lv_obj_set_style_transform_rotation(land_root, 900, 0);
	lv_obj_set_style_pad_all(land_root, compact ? 6 : 10, 0);
	lv_obj_set_flex_flow(land_root, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(land_root, compact ? 4 : 8, 0);
	lv_obj_remove_flag(land_root, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_hidden(land_root, true);

	land_head = lv_obj_create(land_root);
	lv_obj_remove_style_all(land_head);
	lv_obj_set_size(land_head, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(land_head, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(land_head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(land_head, 4, 0);
	lv_obj_remove_flag(land_head, LV_OBJ_FLAG_SCROLLABLE);

	lv_obj_t *back = lv_btn_create(land_head);
	lv_obj_remove_style_all(back);
	lv_obj_set_size(back, compact ? 28 : 40, compact ? 28 : 40);
	lv_obj_t *chevron = lv_image_create(back);
	lv_image_set_src(chevron, &icon_chevron_left);
	lv_obj_add_style(chevron, &theme_style_icon, 0);
	settingsrow_scale_corner_icon(chevron, page_cfg);
	lv_obj_center(chevron);
	lv_obj_add_event_cb(back, land_back_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *title = lv_label_create(land_head);
	lv_obj_add_style(title, &theme_style_text, 0);
	lv_obj_set_style_text_font(title, compact ? &font_ui_22_bold : &font_ui_32, 0);
	lv_label_set_text(title, tr("dac"));

	land_body = lv_obj_create(land_root);
	lv_obj_remove_style_all(land_body);
	lv_obj_set_width(land_body, lv_pct(100));
	lv_obj_set_flex_grow(land_body, 1);
	lv_obj_set_flex_flow(land_body, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(land_body, compact ? 4 : 8, 0);
	lv_obj_remove_flag(land_body, LV_OBJ_FLAG_SCROLLABLE);
}

// Lies the page down for PO and stands it up for Phone. Cheap when nothing
// changed, so the half-second poll may call it.
static void apply_orientation(void) {
	if (!land_root) {
		return;
	}
	int want = host_column_value() == DAC_HOST_PC ? 1 : 0;
	if (want == landscape_shown) {
		if (want && lv_screen_active() == dacpage_screen && !topbar_is_hidden()) {
			topbar_set_hidden(true); // a page change put the status bar back
		}
		return;
	}
	landscape_shown = want;

	lv_obj_t *target = want ? land_body : page_container;
	lv_obj_set_parent(mode_row_obj, target);
	lv_obj_set_parent(hero_obj, target);
	lv_obj_set_parent(cols_obj, target);
	lv_obj_set_parent(latency_row_obj, target);

	// Lying down the frame is only 240 tall: the status line moves up into the
	// header beside the title, and the two toggle rows get shorter.
	if (want) {
		lv_obj_set_parent(status_label, land_head);
		lv_obj_set_width(status_label, 1);
		lv_obj_set_flex_grow(status_label, 1);
		lv_label_set_long_mode(status_label, LV_LABEL_LONG_DOT);
		lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_RIGHT, 0);
		lv_obj_set_height(mode_row_obj, LAND_ROW_H);
		lv_obj_set_height(latency_row_obj, LAND_ROW_H);
	} else {
		lv_obj_set_parent(status_label, hero_obj);
		lv_obj_set_flex_grow(status_label, 0);
		lv_obj_set_width(status_label, lv_pct(100));
		lv_label_set_long_mode(status_label, LV_LABEL_LONG_WRAP);
		lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_LEFT, 0);
		lv_obj_set_height(mode_row_obj, row_h_upright);
		lv_obj_set_height(latency_row_obj, row_h_upright);
	}

	if (want) {
		lv_obj_set_parent(charge_btn, land_head);
		lv_obj_set_hidden(land_root, false);
		lv_obj_move_foreground(land_root);
	} else {
		lv_obj_set_parent(charge_btn, dacpage_screen);
		settingsrow_place_corner_button(charge_btn, page_cfg, 0);
		lv_obj_move_foreground(charge_btn);
		lv_obj_set_hidden(land_root, true);
	}

	// The status bar and the page chevron live on the top layer, upright; they
	// would sit sideways across the turned frame, which has its own chevron.
	bool here = lv_screen_active() == dacpage_screen;
	back_btn_hide_on_screen(dacpage_screen, want);
	if (here) {
		topbar_set_hidden(want);
	}
	// The readout re-aligns its unit and status to the number's new place.
	last_serial = (unsigned)-1;
	refresh();
}

static void loaded_cb(lv_event_t *e) {
	(void)e;
	last_serial = (unsigned)-1;
	// Every page load shows the status bar again; the turned frame hides it.
	if (landscape_shown == 1) {
		topbar_set_hidden(true);
	}
	apply_orientation();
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
	lv_obj_set_style_pad_all(hero, compact ? 6 : 16, 0);
	lv_obj_set_style_radius(hero, compact ? 14 : 20, 0);
	lv_obj_set_style_border_width(hero, 0, 0);
	lv_obj_set_style_margin_top(hero, compact ? 0 : 12, 0);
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
	lv_obj_set_style_bg_color(badge, DAC_ACTIVE_BG, 0);
	lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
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
	lv_obj_set_style_text_color(badge_label, DAC_ACTIVE_TEXT, 0);
	lv_label_set_text(badge_label, "PCM");
	lv_obj_center(badge_label);
	lv_obj_set_hidden(badge, true);

	status_label = lv_label_create(hero);
	lv_obj_set_width(status_label, lv_pct(100));
	lv_label_set_long_mode(status_label, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(status_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(status_label, compact ? &font_ui_14 : &font_ui_20, 0);
	// Digits have no descender, so on the small screen the status can ride up
	// into the empty bottom of the big number's line.
	status_dy = compact ? -8 : 4;
	lv_obj_align_to(status_label, rate_label, LV_ALIGN_OUT_BOTTOM_LEFT, 0, status_dy);
	lv_label_set_text(status_label, "");
	status_normal_color = lv_obj_get_style_text_color(status_label, LV_PART_MAIN);

	// EQ | Mode | Gain: one row of three equal columns, as on the stock
	// DAC screen. Each column is a small caption over a rounded button holding
	// the value; the active value is filled yellow, the rest dark grey.
	// One-line captions keep the low-latency row on screen.
	col_text_color = lv_obj_get_style_text_color(status_label, LV_PART_MAIN);
	const lv_font_t *caption_font = compact ? &font_ui_14 : &font_ui_18;
	lv_obj_t *cols = lv_obj_create(container);
	lv_obj_remove_style_all(cols);
	lv_obj_set_size(cols, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(cols, LV_FLEX_FLOW_ROW);
	lv_obj_set_style_pad_column(cols, compact ? 6 : 10, 0);
	lv_obj_set_style_margin_top(cols, compact ? 0 : 6, 0);
	lv_obj_remove_flag(cols, LV_OBJ_FLAG_SCROLLABLE);
	static const char *const col_captions[COL_COUNT] = {"dac_tile_eq", "dac_host_caption", "dac_tile_gain"};
	for (int i = 0; i < COL_COUNT; i++) {
		// flex_grow shares what is left after the gaps; a percentage width
		// plus the gaps overflowed the row and clipped the last column.
		lv_obj_t *col = lv_obj_create(cols);
		lv_obj_remove_style_all(col);
		lv_obj_set_height(col, LV_SIZE_CONTENT);
		lv_obj_set_width(col, 1);
		lv_obj_set_flex_grow(col, 1);
		lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_row(col, compact ? 2 : 4, 0);
		lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
		lv_obj_add_flag(col, LV_OBJ_FLAG_CLICKABLE);

		lv_obj_t *caption = lv_label_create(col);
		lv_obj_add_style(caption, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(caption, caption_font, 0);
		lv_obj_set_style_text_align(caption, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_width(caption, lv_pct(100));
		lv_label_set_long_mode(caption, LV_LABEL_LONG_DOT);
		lv_label_set_text(caption, tr(col_captions[i]));

		lv_obj_t *btn = lv_obj_create(col);
		lv_obj_add_style(btn, &theme_style_card_pressed, 0);
		lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
		col_idle_bg = lv_obj_get_style_bg_color(btn, LV_PART_MAIN);
		lv_obj_set_size(btn, lv_pct(100), compact ? 32 : 52);
		lv_obj_set_style_radius(btn, compact ? 8 : 12, 0);
		lv_obj_set_style_border_width(btn, 0, 0);
		lv_obj_set_style_shadow_width(btn, 0, 0);
		lv_obj_set_style_pad_all(btn, 0, 0);
		lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
		lv_obj_remove_flag(btn, LV_OBJ_FLAG_CLICKABLE); // the column takes the press
		col_btn[i] = btn;
		lv_obj_add_event_cb(col, column_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *value = lv_label_create(btn);
		lv_obj_set_style_text_font(value, compact ? &font_ui_16 : &font_ui_22_bold, 0);
		lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_width(value, lv_pct(94));
		lv_label_set_long_mode(value, LV_LABEL_LONG_DOT);
		lv_obj_center(value);
		col_value[i] = value;
		col_drawn[i] = -1;
	}
	refresh_columns();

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

	// The page no longer offers the Bluetooth output (Phone); the wired DAC
	// always plays on the jack, so an old Phone choice must not leave the jack
	// silent with no way back from this screen.
	if (usbdac_output_mode() != USBDAC_OUTPUT_PO) {
		usbdac_set_output_mode(USBDAC_OUTPUT_PO);
	}

	page_cfg = cfg;
	page_container = container;
	mode_row_obj = mode_row;
	hero_obj = hero;
	cols_obj = cols;
	latency_row_obj = latency_row;
	row_h_upright = lv_obj_get_style_height(latency_row, LV_PART_MAIN);
	build_landscape_frame();

	lv_obj_add_event_cb(dacpage_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_set_back_guard(dacpage_screen, back_guard);

	poll_timer = lv_timer_create(poll_cb, 500, NULL);
	(void)poll_timer;
}
