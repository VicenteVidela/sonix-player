#include "radiobrain.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/system/core/json.h"

#define KW_MAX 24
#define SLOTS_MAX 24
#define MODS_MAX 48
#define LOCKS_MAX 24
#define MATCH_MAX 6
#define HISTORY_MAX 600

typedef struct {
	char key[48];
	double w;
} kw_t;

typedef struct {
	int from, to;
	kw_t w[KW_MAX];
	int nw;
} slot_t;

typedef struct {
	int season;		 // -1 any; 0 summer, 1 autumn, 2 winter, 3 spring
	unsigned weather; // 0 any, else the one flag it needs
	int weekday;	 // -1 any, 0 weekend, 1 weekday
	bool has_hours;
	int h0, h1;
	bool has_dates;
	char d0[6], d1[6];
	kw_t w[KW_MAX];
	int nw;
} mod_t;

typedef struct {
	char match[MATCH_MAX][40];
	int nm;
	char d0[6], d1[6];
} lock_t;

typedef struct {
	char name[48];
	char **paths;
	int n;
} pool_t;

struct rb_brain {
	char *text;
	long generated;
	rb_station_t st[RB_STATIONS_MAX];
	int nst;
	unsigned weather;
	pool_t *pools;
	int npools;
	slot_t slots[SLOTS_MAX];
	int nslots;
	mod_t mods[MODS_MAX];
	int nmods;
	bool chime_on;
	char chime_all[64];
	int recent_tracks, album_gap;
	lock_t locks[LOCKS_MAX];
	int nlocks;
	char **recycle;
	int nrecycle;
	char *hist[HISTORY_MAX];
	int nhist;
	char last_chime[16];
};

// ---------------------------------------------------------------------------
// reading the pack
// ---------------------------------------------------------------------------

// The object's keys in order: a key is a direct child of the object, its value
// a child of the key (see json_get).
static int next_child(const json_doc_t *d, int parent, int after) {
	if (parent < 0) {
		return -1;
	}
	int end = d->toks[parent].end;
	for (int i = after + 1; i < d->count && d->toks[i].start < end; i++) {
		if (d->toks[i].parent == parent) {
			return i;
		}
	}
	return -1;
}

static int value_of(const json_doc_t *d, int key) {
	for (int v = key + 1; v < d->count; v++) {
		if (d->toks[v].parent == key) {
			return v;
		}
	}
	return -1;
}

static int read_kw(const json_doc_t *d, int obj, kw_t *out, int max) {
	int n = 0;
	for (int k = next_child(d, obj, obj); k >= 0 && n < max; k = next_child(d, obj, k)) {
		if (json_str(d, k, out[n].key, sizeof(out[n].key))) {
			out[n].w = json_double(d, value_of(d, k), 0);
			n++;
		}
	}
	return n;
}

static unsigned weather_flag(const char *s) {
	if (!strcmp(s, "rain")) return RB_RAIN;
	if (!strcmp(s, "snow")) return RB_SNOW;
	if (!strcmp(s, "clear")) return RB_CLEAR;
	if (!strcmp(s, "cloudy")) return RB_CLOUDY;
	if (!strcmp(s, "hot")) return RB_HOT;
	if (!strcmp(s, "cold")) return RB_COLD;
	return 0;
}

static int season_index(const char *s) {
	static const char *names[4] = {"summer", "autumn", "winter", "spring"};
	for (int i = 0; i < 4; i++) {
		if (!strcmp(s, names[i])) return i;
	}
	return -1;
}

static char **read_strings(const json_doc_t *d, int arr, int *count) {
	int n = json_len(d, arr);
	*count = 0;
	if (n <= 0) {
		return NULL;
	}
	char **out = calloc((size_t)n, sizeof(char *));
	if (!out) {
		return NULL;
	}
	char buf[512];
	for (int i = next_child(d, arr, arr); i >= 0 && *count < n; i = next_child(d, arr, i)) {
		if (json_str(d, i, buf, sizeof(buf)) && buf[0]) {
			out[(*count)++] = strdup(buf);
		}
	}
	return out;
}

static char *read_file(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (len <= 0 || len > 8L * 1024 * 1024) {
		fclose(f);
		return NULL;
	}
	char *text = malloc((size_t)len + 1);
	if (text && fread(text, 1, (size_t)len, f) != (size_t)len) {
		free(text);
		text = NULL;
	}
	fclose(f);
	if (text) {
		text[len] = 0;
	}
	return text;
}

rb_brain_t *rb_load(const char *pack_path) {
	char *text = read_file(pack_path);
	if (!text) {
		return NULL;
	}
	json_doc_t d;
	if (!json_parse(text, &d)) {
		free(text);
		return NULL;
	}
	rb_brain_t *b = calloc(1, sizeof(*b));
	int root = json_root(&d);
	if (!b || json_obj_long(&d, root, "version", 0) != 1) {
		free(b);
		json_free(&d);
		free(text);
		return NULL;
	}
	b->generated = json_obj_long(&d, root, "generated", 0);

	int st = json_get(&d, root, "stations");
	for (int i = next_child(&d, st, st); i >= 0 && b->nst < RB_STATIONS_MAX; i = next_child(&d, st, i)) {
		rb_station_t *s = &b->st[b->nst];
		char color[16] = "";
		json_obj_str(&d, i, "id", s->id, sizeof(s->id));
		json_obj_str(&d, i, "name", s->name, sizeof(s->name));
		json_obj_str(&d, i, "prefix", s->prefix, sizeof(s->prefix));
		json_obj_str(&d, i, "color", color, sizeof(color));
		s->color = (unsigned)strtoul(color[0] == '#' ? color + 1 : color, NULL, 16);
		if (s->id[0] && s->name[0]) {
			b->nst++;
		}
	}

	int w = json_get(&d, root, "weather");
	char buf[64];
	for (int i = next_child(&d, w, w); i >= 0; i = next_child(&d, w, i)) {
		if (json_str(&d, i, buf, sizeof(buf))) {
			b->weather |= weather_flag(buf);
		}
	}

	int rules = json_get(&d, root, "rules");
	int slots = json_get(&d, rules, "slots");
	for (int i = next_child(&d, slots, slots); i >= 0 && b->nslots < SLOTS_MAX; i = next_child(&d, slots, i)) {
		slot_t *s = &b->slots[b->nslots++];
		s->from = (int)json_obj_long(&d, i, "from", 0);
		s->to = (int)json_obj_long(&d, i, "to", 0);
		s->nw = read_kw(&d, json_get(&d, i, "pools"), s->w, KW_MAX);
	}

	int mods = json_get(&d, rules, "modifiers");
	for (int i = next_child(&d, mods, mods); i >= 0 && b->nmods < MODS_MAX; i = next_child(&d, mods, i)) {
		mod_t *m = &b->mods[b->nmods++];
		int when = json_get(&d, i, "when");
		m->season = json_obj_str(&d, when, "season", buf, sizeof(buf)) ? season_index(buf) : -1;
		if (json_get(&d, when, "season") >= 0 && m->season < 0) {
			m->season = 99; // a season this does not know never matches
		}
		m->weather = json_obj_str(&d, when, "weather", buf, sizeof(buf)) ? weather_flag(buf) : 0;
		if (json_get(&d, when, "weather") >= 0 && !m->weather) {
			m->weather = 0x80000000u;
		}
		int wd = json_get(&d, when, "weekday");
		m->weekday = wd < 0 ? -1 : json_bool(&d, wd, false) ? 1 : 0;
		int hours = json_get(&d, when, "hours");
		if (hours >= 0 && json_len(&d, hours) == 2) {
			m->has_hours = true;
			m->h0 = (int)json_long(&d, json_at(&d, hours, 0), 0);
			m->h1 = (int)json_long(&d, json_at(&d, hours, 1), 0);
		}
		int dates = json_get(&d, when, "dates");
		if (dates >= 0 && json_len(&d, dates) == 2) {
			m->has_dates = true;
			json_str(&d, json_at(&d, dates, 0), m->d0, sizeof(m->d0));
			json_str(&d, json_at(&d, dates, 1), m->d1, sizeof(m->d1));
		}
		m->nw = read_kw(&d, json_get(&d, i, "boost"), m->w, KW_MAX);
	}

	int chime = json_get(&d, rules, "chime");
	b->chime_on = json_obj_bool(&d, chime, "enabled", false);
	json_str(&d, json_path(&d, chime, "pools.all"), b->chime_all, sizeof(b->chime_all));

	int avoid = json_get(&d, rules, "avoid");
	b->recent_tracks = (int)json_obj_long(&d, avoid, "recent_tracks", 400);
	if (b->recent_tracks > HISTORY_MAX) {
		b->recent_tracks = HISTORY_MAX;
	}
	b->album_gap = (int)json_obj_long(&d, avoid, "same_album_gap", 2);

	int locks = json_path(&d, rules, "date_locked.rules");
	for (int i = next_child(&d, locks, locks); i >= 0 && b->nlocks < LOCKS_MAX; i = next_child(&d, locks, i)) {
		lock_t *l = &b->locks[b->nlocks];
		int match = json_get(&d, i, "match");
		for (int k = next_child(&d, match, match); k >= 0 && l->nm < MATCH_MAX; k = next_child(&d, match, k)) {
			if (json_str(&d, k, l->match[l->nm], sizeof(l->match[0]))) {
				l->nm++;
			}
		}
		int dates = json_get(&d, i, "dates");
		json_str(&d, json_at(&d, dates, 0), l->d0, sizeof(l->d0));
		json_str(&d, json_at(&d, dates, 1), l->d1, sizeof(l->d1));
		if (l->nm && l->d0[0] && l->d1[0]) {
			b->nlocks++;
		} else {
			memset(l, 0, sizeof(*l));
		}
	}

	b->recycle = read_strings(&d, json_get(&d, root, "recycle"), &b->nrecycle);

	int pools = json_get(&d, root, "pools");
	int np = json_len(&d, pools);
	b->pools = np > 0 ? calloc((size_t)np, sizeof(pool_t)) : NULL;
	for (int k = next_child(&d, pools, pools); b->pools && k >= 0 && b->npools < np; k = next_child(&d, pools, k)) {
		pool_t *p = &b->pools[b->npools];
		if (json_str(&d, k, p->name, sizeof(p->name))) {
			p->paths = read_strings(&d, value_of(&d, k), &p->n);
			b->npools++;
		}
	}

	json_free(&d);
	free(text);
	if (!b->nst || !b->npools) {
		rb_free(b);
		return NULL;
	}
	return b;
}

void rb_free(rb_brain_t *b) {
	if (!b) {
		return;
	}
	for (int i = 0; i < b->npools; i++) {
		for (int j = 0; j < b->pools[i].n; j++) free(b->pools[i].paths[j]);
		free(b->pools[i].paths);
	}
	free(b->pools);
	for (int i = 0; i < b->nrecycle; i++) free(b->recycle[i]);
	free(b->recycle);
	for (int i = 0; i < b->nhist; i++) free(b->hist[i]);
	free(b);
}

long rb_generated(const rb_brain_t *b) { return b ? b->generated : 0; }
int rb_station_count(const rb_brain_t *b) { return b ? b->nst : 0; }
const rb_station_t *rb_station(const rb_brain_t *b, int i) { return b && i >= 0 && i < b->nst ? &b->st[i] : NULL; }
unsigned rb_pack_weather(const rb_brain_t *b) { return b ? b->weather : 0; }

// Same thresholds as radio_brain.py (HOT_C 29, COLD_C 5).
unsigned rb_weather_from(int code, double temp) {
	unsigned w;
	if (code == 71 || code == 73 || code == 75 || code == 77 || code == 85 || code == 86) {
		w = RB_SNOW;
	} else if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82) || code >= 95) {
		w = RB_RAIN;
	} else if (code >= 0 && code <= 1) {
		w = RB_CLEAR;
	} else {
		w = RB_CLOUDY;
	}
	if (temp >= 29) {
		w |= RB_HOT;
	} else if (temp <= 5) {
		w |= RB_COLD;
	}
	return w;
}

// ---------------------------------------------------------------------------
// history
// ---------------------------------------------------------------------------

static void remember(rb_brain_t *b, const char *rel) {
	char *copy = strdup(rel);
	if (!copy) {
		return;
	}
	if (b->nhist == HISTORY_MAX) {
		free(b->hist[0]);
		memmove(b->hist, b->hist + 1, (HISTORY_MAX - 1) * sizeof(char *));
		b->nhist--;
	}
	b->hist[b->nhist++] = copy;
}

void rb_history_load(rb_brain_t *b, const char *path) {
	FILE *f = b ? fopen(path, "r") : NULL;
	if (!f) {
		return;
	}
	char line[600];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (line[0]) {
			remember(b, line);
		}
	}
	fclose(f);
}

void rb_history_save(const rb_brain_t *b, const char *path) {
	if (!b) {
		return;
	}
	char tmp[600];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return;
	}
	for (int i = 0; i < b->nhist; i++) {
		fprintf(f, "%s\n", b->hist[i]);
	}
	if (fclose(f) == 0) {
		rename(tmp, path);
	}
}

// ---------------------------------------------------------------------------
// deciding
// ---------------------------------------------------------------------------

static int season_of(const struct tm *t) {
	int m = t->tm_mon + 1;
	if (m == 12 || m <= 2) return 0;
	if (m <= 5) return 1;
	if (m <= 8) return 2;
	return 3;
}

static bool in_hours(int h, int a, int b) { return a < b ? (a <= h && h < b) : (h >= a || h < b); }

static void stem_of(const char *rel, char *out, size_t size) {
	const char *base = strrchr(rel, '/');
	base = base ? base + 1 : rel;
	snprintf(out, size, "%s", base);
	char *dot = strrchr(out, '.');
	if (dot && dot != out) {
		*dot = 0;
	}
}

static void lower(char *s) {
	for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

// "8PM", "12AM (Rainy)": the hour in 0..23, or -1. Like HOUR_RE in
// radio_brain.py: one or two digits not preceded by a digit, then AM/PM at a
// word end.
static int chime_hour(const char *rel) {
	char s[256];
	stem_of(rel, s, sizeof(s));
	for (int i = 0; s[i]; i++) {
		if (!isdigit((unsigned char)s[i]) || (i > 0 && isdigit((unsigned char)s[i - 1]))) {
			continue;
		}
		int j = i, h = 0;
		while (isdigit((unsigned char)s[j]) && j - i < 2) {
			h = h * 10 + (s[j] - '0');
			j++;
		}
		if (isdigit((unsigned char)s[j])) {
			continue;
		}
		bool am = s[j] == 'A' && s[j + 1] == 'M', pm = s[j] == 'P' && s[j + 1] == 'M';
		char after = s[j + 2];
		if ((am || pm) && !(isalnum((unsigned char)after) || after == '_')) {
			h %= 12;
			return pm ? h + 12 : h;
		}
	}
	return -1;
}

static const char *chime_variant(const char *rel) {
	char s[256];
	stem_of(rel, s, sizeof(s));
	lower(s);
	if (strstr(s, "rain")) return "rain";
	if (strstr(s, "snow") || strstr(s, "winter")) return "snow";
	if (strstr(s, "cherry")) return "blossom";
	return strchr(s, '(') ? "other" : "clear";
}

static const pool_t *pool_named(const rb_brain_t *b, const char *name) {
	for (int i = 0; i < b->npools; i++) {
		if (!strcmp(b->pools[i].name, name)) return &b->pools[i];
	}
	return NULL;
}

static bool in_list(char *const *list, int from, int to, const char *s) {
	for (int i = from; i < to; i++) {
		if (!strcmp(list[i], s)) return true;
	}
	return false;
}

static bool same_dir(const char *a, const char *b) {
	const char *sa = strrchr(a, '/'), *sb = strrchr(b, '/');
	size_t la = sa ? (size_t)(sa - a) : 0, lb = sb ? (size_t)(sb - b) : 0;
	return la == lb && strncmp(a, b, la) == 0;
}

static bool date_ok(const rb_brain_t *b, const char *rel, const char *md) {
	char s[256];
	stem_of(rel, s, sizeof(s));
	lower(s);
	for (int i = 0; i < b->nlocks; i++) {
		const lock_t *l = &b->locks[i];
		for (int k = 0; k < l->nm; k++) {
			if (strstr(s, l->match[k])) {
				if (strcmp(l->d0, l->d1) <= 0) {
					return strcmp(l->d0, md) <= 0 && strcmp(md, l->d1) <= 0;
				}
				return strcmp(md, l->d0) >= 0 || strcmp(md, l->d1) <= 0;
			}
		}
	}
	return true;
}

static bool is_ac(const char *rel) {
	char s[512];
	snprintf(s, sizeof(s), "/%s", rel);
	lower(s);
	return strstr(s, "/animal crossing/") != NULL;
}

static bool ok_track(const rb_brain_t *b, const char *rel, int hour, const char *md) {
	int recent_from = b->nhist - b->recent_tracks;
	if (in_list(b->hist, recent_from < 0 ? 0 : recent_from, b->nhist, rel)) return false;
	if (in_list(b->recycle, 0, b->nrecycle, rel)) return false;
	for (int i = b->nhist - b->album_gap; i < b->nhist; i++) {
		if (i >= 0 && same_dir(b->hist[i], rel)) return false;
	}
	if (!date_ok(b, rel, md)) return false;
	if (is_ac(rel)) {
		int h = chime_hour(rel);
		return h < 0 || h == hour;
	}
	return true;
}

static double frand(void) { return (double)rand() / ((double)RAND_MAX + 1.0); }

// One random entry of `cands` (n of them) that the card has, trying a few.
static const char *choose_existing(char **cands, int n, bool (*exists)(const char *, void *), void *user) {
	for (int tries = 0; n > 0 && tries < 12; tries++) {
		int i = (int)(frand() * n);
		if (!exists || exists(cands[i], user)) {
			return cands[i];
		}
		cands[i] = cands[--n]; // gone from the card: never ask again this pick
	}
	return NULL;
}

static const char *chime(const rb_brain_t *b, const struct tm *now, unsigned weather, int avoid_last,
						 bool (*exists)(const char *, void *), void *user, char **scratch) {
	const pool_t *all = pool_named(b, b->chime_all);
	if (!all) return NULL;
	int n = 0;
	for (int i = 0; i < all->n; i++) {
		if (chime_hour(all->paths[i]) == now->tm_hour) scratch[n++] = all->paths[i];
	}
	if (!n) return NULL;
	int from = b->nhist - avoid_last;
	int m = 0;
	for (int i = 0; i < n; i++) {
		if (!in_list(b->hist, from < 0 ? 0 : from, b->nhist, scratch[i])) scratch[m++] = scratch[i];
	}
	if (m) n = m;

	int sea = season_of(now);
	const char *want;
	if (weather & RB_RAIN) want = "rain";
	else if ((weather & RB_SNOW) || sea == 2) want = "snow";
	else if (sea == 3 && (now->tm_mon == 8 || now->tm_mon == 9) && frand() < 0.5) want = "blossom";
	else want = "clear";

	const char *tiers[3] = {want, "clear", NULL};
	for (int t = 0; t < 3; t++) {
		char **c = scratch + n; // second half of scratch for the tier
		int k = 0;
		for (int i = 0; i < n; i++) {
			if (!tiers[t] || !strcmp(chime_variant(scratch[i]), tiers[t])) c[k++] = scratch[i];
		}
		const char *p = choose_existing(c, k, exists, user);
		if (p) return p;
	}
	return NULL;
}

static void mix(const rb_brain_t *b, const char *channel, const struct tm *now, unsigned weather, kw_t *w, int *nw) {
	*nw = 0;
	int h = now->tm_hour;
	for (int i = 0; i < b->nslots; i++) {
		if (in_hours(h, b->slots[i].from, b->slots[i].to)) {
			memcpy(w, b->slots[i].w, sizeof(kw_t) * (size_t)b->slots[i].nw);
			*nw = b->slots[i].nw;
			break;
		}
	}
	char md[6];
	strftime(md, sizeof(md), "%m-%d", now);
	int sea = season_of(now);
	bool weekday = now->tm_wday >= 1 && now->tm_wday <= 5;
	for (int i = 0; i < b->nmods; i++) {
		const mod_t *m = &b->mods[i];
		if (m->season >= 0 && m->season != sea) continue;
		if (m->weather && !(m->weather & weather)) continue;
		if (m->weekday >= 0 && m->weekday != (int)weekday) continue;
		if (m->has_hours && !in_hours(h, m->h0, m->h1)) continue;
		if (m->has_dates && !(strcmp(m->d0, md) <= 0 && strcmp(md, m->d1) <= 0)) continue;
		for (int k = 0; k < m->nw; k++) {
			int j = 0;
			while (j < *nw && strcmp(w[j].key, m->w[k].key)) j++;
			if (j == *nw) {
				if (*nw >= KW_MAX * 2) continue;
				w[j] = m->w[k];
				w[j].w = 0;
				(*nw)++;
			}
			w[j].w += m->w[k].w;
		}
	}
	int out = 0;
	for (int j = 0; j < *nw; j++) {
		bool songs = strncmp(w[j].key, "songs-", 6) == 0;
		if (!strcmp(channel, "vgm") && songs) continue;
		if (!strcmp(channel, "songs") && !songs) continue;
		w[out++] = w[j];
	}
	*nw = out;
}

static void finish(rb_brain_t *b, const char *path, char *out, size_t size, char *why, size_t why_size,
				   const char *reason) {
	snprintf(out, size, "%s", path);
	if (why) snprintf(why, why_size, "%s", reason);
	remember(b, path);
}

bool rb_chime_due(rb_brain_t *b, const char *channel, const struct tm *now, unsigned weather,
				  bool (*exists)(const char *, void *), void *user, char *out, size_t size) {
	if (!b || !b->chime_on || !strcmp(channel, "songs") || !strcmp(channel, "ac") || now->tm_min >= 30) {
		return false;
	}
	char key[16];
	strftime(key, sizeof(key), "%Y%m%d%H", now);
	if (!strcmp(key, b->last_chime)) {
		return false;
	}
	snprintf(b->last_chime, sizeof(b->last_chime), "%s", key);
	const pool_t *all = pool_named(b, b->chime_all);
	char **scratch = all ? calloc((size_t)all->n * 2 + 2, sizeof(char *)) : NULL;
	const char *p = scratch ? chime(b, now, weather, 0, exists, user, scratch) : NULL;
	if (p) finish(b, p, out, size, NULL, 0, NULL);
	free(scratch);
	return p != NULL;
}

bool rb_pick(rb_brain_t *b, const char *channel, const struct tm *now, unsigned weather, bool allow_chime,
			 bool (*exists)(const char *, void *), void *user, char *out, size_t size, char *why,
			 size_t why_size) {
	if (!b) {
		return false;
	}
	int biggest = 0;
	for (int i = 0; i < b->npools; i++) {
		if (b->pools[i].n > biggest) biggest = b->pools[i].n;
	}
	char **scratch = calloc((size_t)biggest * 2 + 2, sizeof(char *));
	if (!scratch) {
		return false;
	}
	bool done = false;
	if (!strcmp(channel, "ac")) {
		const char *p = chime(b, now, weather, 3, exists, user, scratch);
		if (p) {
			finish(b, p, out, size, why, why_size, "Animal Crossing clock");
			done = true;
		}
	} else if (allow_chime && rb_chime_due(b, channel, now, weather, exists, user, out, size)) {
		if (why) snprintf(why, why_size, "hourly chime");
		done = true;
	}
	if (!done && strcmp(channel, "ac") != 0) {
		kw_t w[KW_MAX * 2];
		int nw;
		mix(b, channel, now, weather, w, &nw);
		char md[6];
		strftime(md, sizeof(md), "%m-%d", now);
		for (int relax = 0; relax < 2 && !done; relax++) {
			// Pools still in play, each with its weight; drawn from, and dropped
			// when nothing in it can play, until one gives a track.
			double total = 0;
			const pool_t *pools[KW_MAX * 2];
			double weights[KW_MAX * 2];
			int np = 0;
			for (int j = 0; j < nw; j++) {
				const pool_t *p = pool_named(b, w[j].key);
				if (p && p->n && w[j].w > 0) {
					pools[np] = p;
					weights[np] = w[j].w;
					total += w[j].w;
					np++;
				}
			}
			while (np && !done) {
				double r = frand() * total;
				int k = 0;
				while (k < np - 1 && r >= weights[k]) r -= weights[k++];
				const pool_t *p = pools[k];
				int n = 0;
				for (int i = 0; i < p->n; i++) {
					const char *rel = p->paths[i];
					bool good = relax ? (!is_ac(rel) || chime_hour(rel) < 0 || chime_hour(rel) == now->tm_hour) &&
											date_ok(b, rel, md)
									  : ok_track(b, rel, now->tm_hour, md);
					if (good) scratch[n++] = p->paths[i];
				}
				const char *got = choose_existing(scratch, n, exists, user);
				if (got) {
					finish(b, got, out, size, why, why_size, p->name);
					done = true;
				} else {
					total -= weights[k];
					pools[k] = pools[np - 1];
					weights[k] = weights[np - 1];
					np--;
				}
			}
		}
	}
	free(scratch);
	return done;
}
