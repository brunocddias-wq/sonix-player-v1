#ifndef FORYOU_H
#define FORYOU_H

#include "lvgl/lvgl.h"
#include "src/gui/shell/gui.h"

// "For you": the Music page's way back into tracks that are on the card but
// out of mind. A small menu of ready-made queues -- a surprise, your mix,
// forgotten tracks, never-played tracks and a Smart Mix seeded from a
// favourite -- each picked from the library database off the GUI thread and
// then played straight away.
//
// Opens the menu next to `anchor`; NULL places it near the control that was
// just tapped, or at the top of the screen. GUI thread only.
void foryou_open(lv_obj_t *anchor);

// Plays a random queue from the whole library at once, with no menu: the
// "Surprise me" entry on its own, for a shortcut that wants one tap.
void foryou_surprise(void);

// Hands over the screen geometry for the Mix viagem folder picker. Once, at boot.
void foryou_init(gui_config_t *cfg);

#endif /* FORYOU_H */
