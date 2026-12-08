#ifndef HOMESYNC_H
#define HOMESYNC_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

// Home sync: everything that talks to CL4P-TP runs as soon as Meloetta is on
// the home network, not only when its page is opened (Vicho, 2026-12-08: "all
// that syncs on wifi be called always when connected to home network: notes,
// fabularium, weather, and whatnot").
//
// "Home" means CL4P-TP's radio answers GET /health ([homesync] server, default
// http://192.168.100.11:8094): any other Wi-Fi is just Wi-Fi. Checked when
// Wi-Fi comes up, then every few minutes while it stays up. On each
// successful check every registered hook runs on the UI thread (each keeps
// its own minimum gap: Notes a minute, Weather half an hour, Fabularium five
// minutes), and home sync itself refreshes the Radio pack
// (<card>/.local/radio-pack.json) and the station logos
// (<card>/.local/radio-logos/<id>.png).

// Starts the check. Call once, after the pages that register hooks.
void homesync_init(void);

// A page's "sync now if due" function, run on the UI thread at every home
// check. Up to eight.
void homesync_register(void (*hook)(void));

// On the home network as of the last check.
bool homesync_is_home(void);

// When home was last confirmed (0: never since boot).
time_t homesync_last_home(void);

// CL4P-TP's radio, no trailing slash: "http://192.168.100.11:8094".
const char *homesync_server(void);

// Bumped when the Radio pack on the card was replaced.
unsigned homesync_pack_serial(void);

// Where the pack and history live on the card; false with no card.
bool homesync_pack_path(char *out, size_t size);
bool homesync_logo_path(const char *station_id, char *out, size_t size);

#endif /* HOMESYNC_H */
