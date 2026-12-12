#include "dachub.h"

#include "src/gui/audio/dacpage.h"
#include "src/gui/bluetooth/btsettings.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/gridpage.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"

lv_obj_t *dachub_screen;

// Receiver mode needs the radio checked first, so it is an action, not a page.
static void open_bluetooth_dac(void) { btsettings_open_receiver(); }

void dachub_init(gui_config_t *cfg) {
	if (!dachub_screen) {
		dachub_screen = lv_obj_create(NULL);
	}
	const grid_entry_t entries[] = {
		{"dac_tile_usb", &icon_menu_dac, &dacpage_screen, NULL},
		{"dac_tile_bluetooth", &icon_menu_bluetooth, NULL, open_bluetooth_dac},
	};
	gridpage_build(dachub_screen, cfg, entries, (int)(sizeof(entries) / sizeof(entries[0])), 2, 3, true);
	settingsrow_title(dachub_screen, cfg, "dac");
	player_sheet_attach_drag(dachub_screen, true);
	switcher_attach_back_gesture(dachub_screen);
}
