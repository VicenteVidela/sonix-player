#include "main_menu.h"

#include <stdint.h>

#include "src/gui/library/audiobooks.h"
#include "src/gui/shell/gridpage.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/morepage.h"
#include "src/gui/meloetta/appspage.h"
#include "src/gui/meloetta/radiomode.h"
#include "src/gui/library/music.h"
#include "src/gui/settings/settings.h"
#include "src/gui/streaming/radiopage.h"
#include "src/gui/wireless/wireless.h"
#include "src/gui/shell/switcher.h"

#include "lvgl/lvgl.h"

lv_obj_t *main_menu_screen;

void main_menu_init(gui_config_t *cfg) {
	// Music and Audiobooks both open with the card out or at a computer, and
	// say so on their own page.
	const grid_entry_t entries[] = {
		// Vicho's order (Meloetta fork, 2026-11-01), left to right and then
		// down. Audiobooks moved into More to make room for Apps.
		{"music", &icon_menu_music, &music_screen},
		// Radio straight on the main menu instead of the Streaming page:
		// the only streaming Vicho uses (2026-11-01).
		// Since 2026-12-08 it is CL4P-TP's four stations (Meloetta Radio,
		// Vicho: "replace radio on home page for this one"); the internet
		// radio directory moved to Apps.
		{"radio", &icon_menu_radio, &radiomode_screen},
		{"apps", &icon_menu_apps, &appspage_screen},
		// The door to the More page, which holds the DAC and anything else
		// that does not fit. The main menu has exactly six tiles, and one of
		// them has to be able to keep growing.
		{"more", &icon_menu_more, &morepage_screen},
		{"wireless", &icon_menu_wireless, &wireless_screen},
		{"settings", &icon_menu_settings, &settings_screen},
	};

	gridpage_build(main_menu_screen, cfg, entries, (int)(sizeof(entries) / sizeof(entries[0])), 2, 3, false);
}
