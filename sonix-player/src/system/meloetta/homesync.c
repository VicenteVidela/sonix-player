#include "homesync.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "lvgl/lvgl.h"
#include "src/gui/shell/gui.h"
#include "src/system/core/config.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/meloetta/radiobrain.h"
#include "src/system/net/http.h"
#include "src/system/net/wifi.h"

#define DEFAULT_SERVER "http://192.168.100.11:8094"
#define TICK_MS 15000
#define RECHECK_HOME_SECS 300 // at home: look again every five minutes
#define RECHECK_AWAY_SECS 120 // on some other Wi-Fi: every two
#define PROBE_TIMEOUT_SECS 4
#define PACK_EVERY_SECS 900
#define PACK_LIMIT (6 * 1024 * 1024)
#define PACK_TIMEOUT_SECS 30
#define HOOKS_MAX 8

static char server[160];
static void (*hooks[HOOKS_MAX])(void);
static int hook_count;
static bool home;
static bool probing;
static bool packing;
static bool was_connected;
static time_t last_probe;
static time_t last_home;
static time_t last_pack;
static unsigned pack_serial;

const char *homesync_server(void) { return server; }
bool homesync_is_home(void) { return home; }
time_t homesync_last_home(void) { return last_home; }
unsigned homesync_pack_serial(void) { return pack_serial; }

void homesync_register(void (*hook)(void)) {
	if (hook && hook_count < HOOKS_MAX) {
		hooks[hook_count++] = hook;
	}
}

static bool local_dir(char *out, size_t size) {
	const char *root = storage_sd_root();
	if (!root || !root[0]) {
		return false;
	}
	snprintf(out, size, "%s/.local", root);
	return true;
}

bool homesync_pack_path(char *out, size_t size) {
	char dir[400];
	if (!local_dir(dir, sizeof(dir))) {
		return false;
	}
	snprintf(out, size, "%s/radio-pack.json", dir);
	return true;
}

bool homesync_logo_path(const char *id, char *out, size_t size) {
	char dir[400];
	if (!local_dir(dir, sizeof(dir))) {
		return false;
	}
	snprintf(out, size, "%s/radio-logos/%s.png", dir, id);
	return true;
}

// Written beside the target and renamed over it, so a half-written file never
// replaces a good one.
static bool write_atomic(const char *path, const char *data, size_t len) {
	char tmp[600];
	snprintf(tmp, sizeof(tmp), "%s.part", path);
	FILE *f = fopen(tmp, "wb");
	if (!f) {
		return false;
	}
	bool ok = fwrite(data, 1, len, f) == len;
	fflush(f);
	fsync(fileno(f));
	ok = fclose(f) == 0 && ok;
	if (ok && rename(tmp, path) == 0) {
		return true;
	}
	unlink(tmp);
	return false;
}

// ---------------------------------------------------------------------------
// the pack, on a thread of its own
// ---------------------------------------------------------------------------

typedef struct {
	char server[160];
	bool replaced;
} pack_job_t;

static void pack_done(void *user) {
	pack_job_t *job = user;
	packing = false;
	if (job->replaced) {
		pack_serial++;
	}
	free(job);
}

static void *pack_main(void *arg) {
	pack_job_t *job = arg;
	thread_be_background("radiopack");
	char path[600], url[300];
	char *body = NULL;
	size_t len = 0;
	snprintf(url, sizeof(url), "%s/meloetta/pack.json", job->server);
	if (storage_sd_writable() && homesync_pack_path(path, sizeof(path)) &&
		http_get(url, &body, &len, PACK_LIMIT, PACK_TIMEOUT_SECS) && len > 2 && body[0] == '{') {
		job->replaced = write_atomic(path, body, len);
	}
	free(body);

	// The logos, once each: they change only when CL4P-TP's stations do, and a
	// new pack is the moment to notice a new station.
	rb_brain_t *b = homesync_pack_path(path, sizeof(path)) ? rb_load(path) : NULL;
	for (int i = 0; b && i < rb_station_count(b); i++) {
		const rb_station_t *s = rb_station(b, i);
		char logo[600];
		struct stat st;
		if (!homesync_logo_path(s->id, logo, sizeof(logo)) || stat(logo, &st) == 0) {
			continue;
		}
		char dir[600];
		snprintf(dir, sizeof(dir), "%s", logo);
		char *slash = strrchr(dir, '/');
		if (slash) {
			*slash = 0;
			mkdir(dir, 0755);
		}
		snprintf(url, sizeof(url), "%s%slogo.png", job->server, s->prefix);
		char *png = NULL;
		size_t plen = 0;
		if (http_get(url, &png, &plen, 1024 * 1024, PACK_TIMEOUT_SECS) && plen > 8 && memcmp(png, "\x89PNG", 4) == 0) {
			if (write_atomic(logo, png, plen)) {
				job->replaced = true; // the page redraws for a new logo too
			}
		}
		free(png);
	}
	rb_free(b);

	if (!gui_post(pack_done, job)) {
		free(job);
	}
	return NULL;
}

static void pack_start(void) {
	if (packing || time(NULL) - last_pack < PACK_EVERY_SECS) {
		return;
	}
	pack_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	snprintf(job->server, sizeof(job->server), "%s", server);
	pthread_t t;
	if (pthread_create(&t, NULL, pack_main, job) != 0) {
		free(job);
		return;
	}
	pthread_detach(t);
	packing = true;
	last_pack = time(NULL);
}

// ---------------------------------------------------------------------------
// is this home?
// ---------------------------------------------------------------------------

typedef struct {
	char url[200];
	bool ok;
} probe_t;

static void probe_done(void *user) {
	probe_t *p = user;
	probing = false;
	home = p->ok;
	free(p);
	if (!home) {
		return;
	}
	last_home = time(NULL);
	for (int i = 0; i < hook_count; i++) {
		hooks[i]();
	}
	pack_start();
}

static void *probe_main(void *arg) {
	probe_t *p = arg;
	thread_be_background("homesync");
	char *body = NULL;
	p->ok = http_get(p->url, &body, NULL, 256, PROBE_TIMEOUT_SECS) && body && strncmp(body, "ok", 2) == 0;
	free(body);
	if (!gui_post(probe_done, p)) {
		free(p);
	}
	return NULL;
}

static void probe_start(void) {
	probe_t *p = calloc(1, sizeof(*p));
	if (!p) {
		return;
	}
	snprintf(p->url, sizeof(p->url), "%s/health", server);
	pthread_t t;
	if (pthread_create(&t, NULL, probe_main, p) != 0) {
		free(p);
		return;
	}
	pthread_detach(t);
	probing = true;
	last_probe = time(NULL);
}

static void tick(lv_timer_t *t) {
	(void)t;
	wifi_status_t w;
	wifi_get_status(&w);
	bool connected = w.state == WIFI_STATE_CONNECTED;
	bool just_connected = connected && !was_connected;
	was_connected = connected;
	if (!connected) {
		home = false;
		return;
	}
	if (probing) {
		return;
	}
	time_t gap = home ? RECHECK_HOME_SECS : RECHECK_AWAY_SECS;
	if (just_connected || time(NULL) - last_probe >= gap) {
		probe_start();
	}
}

void homesync_init(void) {
	snprintf(server, sizeof(server), "%s", config_get("homesync", "server", DEFAULT_SERVER));
	size_t n = strlen(server);
	while (n && server[n - 1] == '/') {
		server[--n] = 0;
	}
	lv_timer_create(tick, TICK_MS, NULL);
}
