#ifndef RADIOMODE_H
#define RADIOMODE_H

#include "src/gui/shell/gui.h"

#include "lvgl/lvgl.h"

// Radio (Apps): CL4P-TP's four stations, live or from the card (Vicho,
// 2026-12-08). One row per station with its logo.
//
// At home (homesync.h says CL4P-TP answered) a tap plays the live broadcast
// through the radio engine, with the album cover of the song on air on the
// player rather than the logo: the station's artwork address is its /cover
// with "?follow", which radio.c fetches again at every new title.
//
// Anywhere else a tap starts the same station from the card: radiobrain.h
// picks with CL4P-TP's rules from the pack home sync keeps on the card, a few
// tracks ahead, topped up as they play, the Animal Crossing chime slipped in
// when the hour turns. Picking anything else to play ends it.

extern lv_obj_t *radiomode_screen;

void radiomode_init(gui_config_t *cfg);

#endif /* RADIOMODE_H */
