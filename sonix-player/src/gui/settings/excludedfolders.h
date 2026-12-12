#ifndef EXCLUDEDFOLDERS_H
#define EXCLUDEDFOLDERS_H

#include "src/gui/shell/gui.h"

#include "lvgl/lvgl.h"

// The folders kept out of the mixes, the shuffle and the statistics
// (library_path_excluded): the card's folders, and those inside a music folder,
// each with a switch. Their tracks stay in the library, the browser and search.
extern lv_obj_t *excludedfolders_screen;

void excludedfolders_init(gui_config_t *cfg);

#endif /* EXCLUDEDFOLDERS_H */
