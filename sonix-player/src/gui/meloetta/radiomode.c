#include "radiomode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/json.h"
#include "src/system/core/lang.h"
#include "src/system/device/system.h"
#include "src/system/meloetta/homesync.h"
#include "src/system/meloetta/radiobrain.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/radio.h"
#include "src/system/net/wifi.h"

lv_obj_t *radiomode_screen;

#define LOGO_PX 64
#define AHEAD 8			   // tracks kept queued past the one playing
#define FIRST_BATCH 9	   // queued when a station starts
#define KEEP_PLAYED 10	   // played tracks kept behind, for previous
#define FILL_MS 1000
#define WEATHER_FRESH (6 * 3600)
#define UUID_PREFIX "cl4p-" // radio.c keeps these out of radio-browser.info's click count

static rb_brain_t *brain;
static unsigned brain_serial = ~0u;
static lv_obj_t *status_label;
static lv_obj_t *list;
static lv_obj_t *rows[RB_STATIONS_MAX];
static lv_obj_t *row_state[RB_STATIONS_MAX];
static cover_image_t logos[RB_STATIONS_MAX];
static bool logo_loaded[RB_STATIONS_MAX];
static lv_timer_t *fill_timer;
static lv_timer_t *view_timer;
static lv_timer_t *watch_timer;

// The offline station playing, or "" when none: what the fill timer tops up.
static char active[16];
static char last_added[600]; // the newest track we queued, to notice a queue replaced under it

// ---------------------------------------------------------------------------
// the pack
// ---------------------------------------------------------------------------

static bool history_path(char *out, size_t size) {
	const char *root = storage_sd_root();
	if (!root || !root[0]) return false;
	snprintf(out, size, "%s/.local/radio-history.txt", root);
	return true;
}

static void ensure_brain(void) {
	if (brain && brain_serial == homesync_pack_serial()) {
		return;
	}
	char path[600];
	rb_brain_t *b = homesync_pack_path(path, sizeof(path)) ? rb_load(path) : NULL;
	brain_serial = homesync_pack_serial();
	if (!b) {
		return; // keep the one we had, if any
	}
	if (history_path(path, sizeof(path))) {
		rb_history_load(b, path);
	}
	rb_free(brain);
	brain = b;
}

static void save_history(void) {
	char path[600];
	if (brain && storage_sd_writable() && history_path(path, sizeof(path))) {
		rb_history_save(brain, path);
	}
}

static bool exists_cb(const char *rel, void *user) {
	(void)user;
	char full[700];
	struct stat st;
	snprintf(full, sizeof(full), "%s/%s", storage_sd_root(), rel);
	return stat(full, &st) == 0 && S_ISREG(st.st_mode);
}

// Santiago's weather as the Weather page last saw it, while that is recent;
// else CL4P-TP's from the pack, while that is; else none (rules skip it).
static unsigned current_weather(void) {
	char path[600];
	struct stat st;
	time_t now = time(NULL);
	snprintf(path, sizeof(path), "%s/.local/weather-0.json", storage_sd_root());
	if (stat(path, &st) == 0 && now - st.st_mtime < WEATHER_FRESH) {
		FILE *f = fopen(path, "rb");
		char *text = f ? calloc(1, (size_t)st.st_size + 1) : NULL;
		unsigned w = 0;
		if (text && fread(text, 1, (size_t)st.st_size, f) == (size_t)st.st_size) {
			json_doc_t d;
			if (json_parse(text, &d)) {
				int cur = json_get(&d, json_root(&d), "current");
				int code = (int)json_obj_long(&d, cur, "weather_code", -1);
				double temp = json_double(&d, json_get(&d, cur, "temperature_2m"), 15);
				if (code >= 0) w = rb_weather_from(code, temp);
				json_free(&d);
			}
		}
		free(text);
		if (f) fclose(f);
		if (w) return w;
	}
	if (brain && now - rb_generated(brain) < WEATHER_FRESH) {
		return rb_pack_weather(brain);
	}
	return 0;
}

// ---------------------------------------------------------------------------
// offline: the queue
// ---------------------------------------------------------------------------

static bool pick_full(const char *channel, const struct tm *now, unsigned weather, bool allow_chime, char *out,
					  size_t size) {
	char rel[512];
	if (!rb_pick(brain, channel, now, weather, allow_chime, exists_cb, NULL, rel, sizeof(rel), NULL, 0)) {
		return false;
	}
	snprintf(out, size, "%s/%s", storage_sd_root(), rel);
	return true;
}

static void stop_offline(void) {
	active[0] = 0;
	lv_timer_pause(fill_timer);
}

// Still our queue: no live station took over, and the last track we added is
// still in it at or after the one playing. Tracks the user queues in between
// are fine; a new queue (an album, a playlist) is not.
static bool still_ours(int idx, int count) {
	if (radio_is_active() || !last_added[0]) {
		return false;
	}
	char path[600];
	for (int i = idx < 0 ? 0 : idx; i < count; i++) {
		if (playlist_path_at(i, path, sizeof(path)) && strcmp(path, last_added) == 0) {
			return true;
		}
	}
	return false;
}

// Endless (Vicho, 12-08: "can go on forever"): every second, top the queue up
// to AHEAD tracks past the one playing, slip the chime in when the hour turns,
// and drop what was played long ago so the queue never grows.
static void fill_cb(lv_timer_t *t) {
	(void)t;
	int idx = playlist_current_index();
	int count = playlist_count();
	if (!active[0] || !brain || !still_ours(idx, count)) {
		stop_offline(); // the queue is somebody else's now
		return;
	}
	time_t now_t = time(NULL);
	struct tm now;
	localtime_r(&now_t, &now);
	bool changed = false;
	char path[600], rel[512];
	// The weather file is read at most once a minute, not every tick.
	static unsigned weather;
	static time_t weather_at;
	if (now_t - weather_at >= 60) {
		weather = current_weather();
		weather_at = now_t;
	}
	if (rb_chime_due(brain, active, &now, weather, exists_cb, NULL, rel, sizeof(rel))) {
		snprintf(path, sizeof(path), "%s/%s", storage_sd_root(), rel);
		playlist_insert_at(path, idx + 1);
		count++;
		changed = true;
	}
	for (int guard = 0; count - 1 - idx < AHEAD && guard < AHEAD; guard++) {
		if (!pick_full(active, &now, weather, false, path, sizeof(path))) break;
		playlist_insert_at(path, count++);
		snprintf(last_added, sizeof(last_added), "%s", path);
		changed = true;
	}
	if (idx > KEEP_PLAYED + 8) {
		int drop[64], n = 0;
		for (int i = 0; i < idx - KEEP_PLAYED && n < 64; i++) drop[n++] = i;
		playlist_remove(drop, n);
	}
	if (changed) {
		save_history();
	}
}

static void refresh_view(void);

static void start_offline(const rb_station_t *s, bool open_player) {
	time_t now_t = time(NULL);
	struct tm now;
	localtime_r(&now_t, &now);
	unsigned weather = current_weather();
	char paths[FIRST_BATCH][600];
	const char *list_ptrs[FIRST_BATCH];
	int n = 0;
	for (int i = 0; i < FIRST_BATCH; i++) {
		if (pick_full(s->id, &now, weather, i == 0, paths[n], sizeof(paths[n]))) {
			list_ptrs[n] = paths[n];
			n++;
		}
	}
	if (!n) {
		toast_plain(tr("meloradio_empty"));
		return;
	}
	save_history();
	device_state_play_list_ordered(list_ptrs, n, 0);
	snprintf(active, sizeof(active), "%s", s->id);
	snprintf(last_added, sizeof(last_added), "%s", paths[n - 1]);
	lv_timer_resume(fill_timer);
	if (open_player) {
		player_sheet_open(true);
	}
}

// ---------------------------------------------------------------------------
// live
// ---------------------------------------------------------------------------

static void live_station(const rb_station_t *s, radio_station_t *out) {
	memset(out, 0, sizeof(*out));
	snprintf(out->uuid, sizeof(out->uuid), UUID_PREFIX "%s", s->id);
	snprintf(out->name, sizeof(out->name), "%s", s->name);
	snprintf(out->url, sizeof(out->url), "%s%sradio", homesync_server(), s->prefix);
	snprintf(out->favicon, sizeof(out->favicon), "%s%scover?follow", homesync_server(), s->prefix);
	snprintf(out->codec, sizeof(out->codec), "MP3");
	snprintf(out->tags, sizeof(out->tags), "CL4P-TP");
	out->bitrate = 192;
}

static void start_live(int index) {
	radio_station_t all[RB_STATIONS_MAX];
	int n = rb_station_count(brain);
	for (int i = 0; i < n; i++) {
		live_station(rb_station(brain, i), &all[i]);
	}
	stop_offline();
	radio_set_list(all, n); // previous/next walk the four stations
	radio_play(&all[index]);
	player_sheet_open(true);
}

// ---------------------------------------------------------------------------
// the view
// ---------------------------------------------------------------------------

static bool live_is(const rb_station_t *s) {
	radio_station_t cur;
	char uuid[40];
	snprintf(uuid, sizeof(uuid), UUID_PREFIX "%s", s->id);
	return radio_is_active() && radio_current_station(&cur) && strcmp(cur.uuid, uuid) == 0;
}

// Live to card on its own (Vicho, 12-08: "when already playing and goes
// offline it should start the offline mode on its own"): while one of our
// live stations is playing, Wi-Fi going away -- or the stream failing to come
// back for LOST_SECS -- starts the same station from the card. A paused
// station is left alone.
#define LOST_SECS 8
static void watch_cb(lv_timer_t *t) {
	(void)t;
	static time_t trouble_since, playing_at;
	radio_station_t cur;
	time_t now_t = time(NULL);
	if (!radio_is_active() || !radio_current_station(&cur) || strncmp(cur.uuid, UUID_PREFIX, strlen(UUID_PREFIX)) != 0) {
		trouble_since = playing_at = 0;
		return;
	}
	if (radio_is_playing()) {
		playing_at = now_t;
	} else {
		// Stopped: by the user (no error, leave it) or by the engine giving up
		// on a dead connection shortly after it was playing (take over).
		radio_now_t now;
		radio_get_now(&now);
		if (!now.error[0] || !playing_at || now_t - playing_at > 60) {
			trouble_since = 0;
			return;
		}
	}
	wifi_status_t w;
	wifi_get_status(&w);
	bool gone = w.state != WIFI_STATE_CONNECTED;
	if (!gone && radio_is_connecting()) {
		time_t now = time(NULL);
		if (!trouble_since) trouble_since = now;
		gone = now - trouble_since >= LOST_SECS;
	} else if (!gone) {
		trouble_since = 0;
	}
	if (!gone) {
		return;
	}
	trouble_since = playing_at = 0;
	ensure_brain();
	const char *id = cur.uuid + strlen(UUID_PREFIX);
	for (int i = 0; i < rb_station_count(brain); i++) {
		const rb_station_t *s = rb_station(brain, i);
		if (strcmp(s->id, id) == 0) {
			radio_clear();
			start_offline(s, false);
			return;
		}
	}
}

static void row_cb(lv_event_t *e) {
	int i = (int)(intptr_t)lv_event_get_user_data(e);
	ensure_brain();
	const rb_station_t *s = rb_station(brain, i);
	if (!s) {
		return;
	}
	if (homesync_is_home()) {
		start_live(i);
	} else {
		start_offline(s, true);
	}
	refresh_view();
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, bool dim) {
	lv_obj_t *l = lv_label_create(parent);
	lv_label_set_text(l, "");
	lv_obj_add_style(l, dim ? &theme_style_text_dim : &theme_style_text, 0);
	lv_obj_set_style_text_font(l, font, 0);
	return l;
}

static void build_rows(void) {
	lv_obj_clean(list);
	for (int i = 0; i < RB_STATIONS_MAX; i++) {
		if (logo_loaded[i]) {
			cover_free(&logos[i]);
			logo_loaded[i] = false;
		}
		rows[i] = row_state[i] = NULL;
	}
	for (int i = 0; i < rb_station_count(brain); i++) {
		const rb_station_t *s = rb_station(brain, i);
		lv_obj_t *r = rows[i] = lv_obj_create(list);
		lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_all(r, 12, 0);
		lv_obj_set_style_pad_column(r, 14, 0);
		lv_obj_set_style_radius(r, 16, 0);
		lv_obj_set_style_border_width(r, 0, 0);
		lv_obj_set_style_bg_color(r, theme()->surface, 0);
		lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
		lv_obj_set_style_border_color(r, lv_color_hex(s->color), 0);
		lv_obj_set_scrollable(r, false);
		lv_obj_set_clickable(r, true);
		lv_obj_add_event_cb(r, row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		// The logo, or a dot in the station's colour until home sync brings it.
		char logo[600];
		if (homesync_logo_path(s->id, logo, sizeof(logo)) &&
			cover_load_image_file(logo, LOGO_PX, LOGO_PX, COVER_FIT_CONTAIN, &logos[i])) {
			logo_loaded[i] = true;
			lv_obj_t *img = lv_image_create(r);
			lv_image_set_src(img, &logos[i].dsc);
		} else {
			lv_obj_t *dot = lv_obj_create(r);
			lv_obj_set_size(dot, LOGO_PX, LOGO_PX);
			lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
			lv_obj_set_style_border_width(dot, 0, 0);
			lv_obj_set_style_bg_color(dot, lv_color_hex(s->color), 0);
			lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
			lv_obj_set_clickable(dot, false);
		}
		lv_obj_t *col = lv_obj_create(r);
		lv_obj_set_style_bg_opa(col, 0, 0);
		lv_obj_set_style_border_width(col, 0, 0);
		lv_obj_set_style_pad_all(col, 0, 0);
		lv_obj_set_flex_grow(col, 1);
		lv_obj_set_height(col, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_clickable(col, false);
		lv_obj_t *name = label(col, &font_ui_24_bold, false);
		lv_label_set_text(name, s->name);
		lv_obj_set_style_text_color(name, lv_color_hex(s->color), 0);
		row_state[i] = label(col, &font_ui_18, true);
	}
}

static void refresh_view(void) {
	unsigned had = brain_serial;
	ensure_brain();
	if (brain && (had != brain_serial || !rows[0])) {
		build_rows();
	}
	bool home = homesync_is_home();
	if (!brain) {
		lv_label_set_text(status_label, tr("meloradio_nopack"));
	} else {
		lv_label_set_text(status_label, tr(home ? "meloradio_live" : "meloradio_offline"));
	}
	for (int i = 0; i < rb_station_count(brain); i++) {
		const rb_station_t *s = rb_station(brain, i);
		bool on = live_is(s) || (active[0] && strcmp(active, s->id) == 0);
		if (row_state[i]) {
			lv_label_set_text(row_state[i], on ? tr("meloradio_onair") : "");
		}
		if (rows[i]) {
			lv_obj_set_style_border_width(rows[i], on ? 3 : 0, 0);
		}
	}
}

static void view_cb(lv_timer_t *t) {
	(void)t;
	refresh_view();
}

static void loaded_cb(lv_event_t *e) {
	(void)e;
	refresh_view();
	lv_timer_resume(view_timer);
}

static void unloaded_cb(lv_event_t *e) {
	(void)e;
	lv_timer_pause(view_timer);
}

void radiomode_init(gui_config_t *cfg) {

	lv_obj_add_style(radiomode_screen, &theme_style_screen, 0);
	lv_obj_set_scrollable(radiomode_screen, false);
	settingsrow_title(radiomode_screen, cfg, "meloradio");

	int top = settingsrow_content_top(cfg);
	int32_t width = (int32_t)cfg->screen_width - 2 * cfg->padding;
	list = lv_obj_create(radiomode_screen);
	lv_obj_set_style_bg_opa(list, 0, 0);
	lv_obj_set_style_border_width(list, 0, 0);
	lv_obj_set_style_pad_all(list, 0, 0);
	lv_obj_set_pos(list, cfg->padding, top);
	lv_obj_set_size(list, width, (int32_t)cfg->screen_height - top - 44);
	lv_obj_set_scroll_dir(list, LV_DIR_VER);
	lv_obj_set_style_pad_row(list, 12, 0);
	lv_obj_set_style_pad_bottom(list, cfg->padding, 0);
	lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);

	status_label = label(radiomode_screen, &font_ui_18, true);
	lv_obj_set_width(status_label, width);
	lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_align(status_label, LV_ALIGN_BOTTOM_MID, 0, -cfg->padding);

	fill_timer = lv_timer_create(fill_cb, FILL_MS, NULL);
	lv_timer_pause(fill_timer);
	watch_timer = lv_timer_create(watch_cb, 1000, NULL); // always on: see watch_cb
	view_timer = lv_timer_create(view_cb, 2000, NULL);
	lv_timer_pause(view_timer);
	lv_obj_add_event_cb(radiomode_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(radiomode_screen, unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
}
