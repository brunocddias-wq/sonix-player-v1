#ifndef GUI_DACHUB_H
#define GUI_DACHUB_H

#include "src/gui/shell/gui.h"

#include "lvgl/lvgl.h"

// The DAC page the home tile opens: two tiles, the USB DAC (the cable) and the
// Bluetooth DAC (receiver mode), laid out like the Music and Wireless pages.
extern lv_obj_t *dachub_screen;

void dachub_init(gui_config_t *cfg);

#endif /* GUI_DACHUB_H */
