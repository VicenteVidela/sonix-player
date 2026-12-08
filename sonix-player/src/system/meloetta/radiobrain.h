#ifndef RADIOBRAIN_H
#define RADIOBRAIN_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

// Meloetta's offline Radio: the same four stations CL4P-TP broadcasts, picked
// from the card instead (Vicho, 2026-12-08: "have the offline radio but when
// connected to wifi search for claptrap").
//
// Everything it knows comes from <card>/.local/radio-pack.json, which home sync
// (homesync.h) fetches from CL4P-TP's /meloetta/pack.json: the rules (time
// slots, season/weather/date modifiers, the Animal Crossing hourly chime,
// repeat avoidance, holiday-locked tracks), the pools as card-relative paths,
// the station list, and the Recycle Bin. This is a port of CL4P-TP's
// ~/ai/scripts/radio/radio_brain.py: when one changes, change the other.
//
// Weather is a bit set. Offline it comes from the Weather page's own cache
// (.local/weather-0.json, Santiago), which home sync keeps fresh.

enum {
	RB_RAIN = 1,
	RB_SNOW = 2,
	RB_CLEAR = 4,
	RB_CLOUDY = 8,
	RB_HOT = 16,
	RB_COLD = 32,
};

#define RB_STATIONS_MAX 8

typedef struct {
	char id[16];	 // mix, vgm, songs, ac
	char name[64];	 // "Save Point FM"
	char prefix[32]; // "/vgm/" on CL4P-TP's radio
	unsigned color;	 // 0xRRGGBB
} rb_station_t;

typedef struct rb_brain rb_brain_t;

// NULL when the file is missing or not a pack this understands.
rb_brain_t *rb_load(const char *pack_path);
void rb_free(rb_brain_t *b);

long rb_generated(const rb_brain_t *b);
int rb_station_count(const rb_brain_t *b);
const rb_station_t *rb_station(const rb_brain_t *b, int index);
// The pack's own idea of the weather when it was exported (CL4P-TP's).
unsigned rb_pack_weather(const rb_brain_t *b);

// Open-Meteo weather code + temperature in C to the bit set.
unsigned rb_weather_from(int code, double temp_c);

// Recently played, card-relative, kept across reboots in a small text file.
void rb_history_load(rb_brain_t *b, const char *path);
void rb_history_save(const rb_brain_t *b, const char *path);

// The next track for station `channel` ("mix", "vgm", "songs", "ac") at local
// time `now`, as a card-relative path in `out`. `exists` is asked about each
// candidate (relative path) so a track missing from the card is skipped; NULL
// trusts the pack. `allow_chime` false keeps the top-of-hour chime out (for
// filling the queue ahead of time). `why` gets a short reason ("hourly chime",
// a pool name). Records the pick in the history.
bool rb_pick(rb_brain_t *b, const char *channel, const struct tm *now, unsigned weather, bool allow_chime,
			 bool (*exists)(const char *rel, void *user), void *user, char *out, size_t size, char *why,
			 size_t why_size);

// The top-of-hour chime alone (mix and vgm call this when the hour turns):
// false when there is none for this hour or it already rang.
bool rb_chime_due(rb_brain_t *b, const char *channel, const struct tm *now, unsigned weather,
				  bool (*exists)(const char *rel, void *user), void *user, char *out, size_t size);

#endif /* RADIOBRAIN_H */
