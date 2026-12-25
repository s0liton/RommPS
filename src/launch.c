/* Starting games: see launch.h. */
#include "launch.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "detect.h"
#include "gameid.h"
#include "library.h"
#include "platform.h"
#include "profiles.h"
#include "state.h"
#include "sync.h"
#include "users.h"
#include "util.h"

#define MAX_PLACES 8  /* the copies of a game, one per emulator that has it */
#define SAVES_WAIT_SEC 25 /* a server that's asleep doesn't get to hold a game back forever */

typedef struct {
    char id[100], name[140];
    char emulator[32], root[PATH_MAX_LEN], core[64], cores_dir[PATH_MAX_LEN], system[64];
    char path[PATH_MAX_LEN];
    double saved; /* its newest save or state of the game */
} way;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    char state[12], error[256], name[256];
    int rom_id;
    unsigned turn; /* a newer launch, and the older one's thread lets go */
    cJSON *run;    /* argv and cwd, for the app */
} g_now = {.state = "idle"};
static int g_back; /* come_back()s waiting for a game to close */

static int within(const char *path, const char *dir) {
    const size_t n = strlen(dir);
    return n && !strncmp(path, dir, n) && path[n] == '/';
}

static int is_retroarch(const profile_map *m) { return !strncmp(m->profile_id, "retroarch", 9); }

/* The core's file is there: a profile can name one the user removed. */
static int core_there(const char *dir, const char *core) {
    static const char *const ends[] = {"_libretro.so", "_libretro_ps4.self", "_libretro.prx"};
    char name[128], p[PATH_MAX_LEN];
    for (size_t i = 0; i < sizeof ends / sizeof *ends; i++) {
        snprintf(name, sizeof name, "%s%s", core, ends[i]);
        path_join(p, sizeof p, dir, name);
        if (file_exists(p)) return 1;
    }
    return 0;
}

/* When this emulator (or core) last saved the game, as of the last sync. Under the state lock. */
static double newest_save(const profile_map *m, int rom_id) {
    static const char *const sections[] = {"saves", "states"};
    char core[80], dirs[sizeof m->bundle_dirs];
    double newest = 0;
    snprintf(core, sizeof core, "/%s/", m->core_name);
    for (int s = 0; s < 2; s++) {
        const cJSON *e;
        cJSON_ArrayForEach(e, state_section(sections[s])) {
            if ((int)jget_num(e, "rom_id", 0) != rom_id) continue;
            int ours = within(e->string, s ? m->state_dir : m->save_dir);
            str_copy(dirs, sizeof dirs, m->bundle_dirs);
            char *save = NULL;
            for (char *t = strtok_r(dirs, ",", &save); t && !ours; t = strtok_r(NULL, ",", &save)) ours = within(e->string, t);
            if (ours && m->by_core[s] && m->core_name[0]) ours = strstr(e->string, core) != NULL;
            const double at = ours ? jget_num(e, "mtime", 0) : 0;
            if (at > newest) newest = at;
        }
    }
    return newest;
}

static int add_way(way **ways, int *n, const way *w) {
    for (int i = 0; i < *n; i++)
        if (!strcmp((*ways)[i].id, w->id)) return 0;
    way *grown = realloc(*ways, sizeof **ways * (size_t)(*n + 1));
    if (!grown) return -1;
    grown[*n] = *w;
    *ways = grown;
    (*n)++;
    return 0;
}

/* RetroArch's cores folder, out of its retroarch.cfg: 110 KB of text, so
 * it's kept from one game to the next. */
typedef struct {
    char root[PATH_MAX_LEN], dir[PATH_MAX_LEN];
} cores_memo;

static void cores_dir(const profile_map *m, cores_memo *memo, char *out, size_t n) {
    if (strcmp(memo->root, m->root) != 0) {
        str_copy(memo->root, sizeof memo->root, m->root);
        if (!profile_ra_dir(m, "libretro_directory", memo->dir, sizeof memo->dir) || !dir_exists(memo->dir))
            path_join(memo->dir, sizeof memo->dir, m->root, "cores");
    }
    str_copy(out, n, memo->dir);
}

/* Every way to play the game, the best first; any: just the first one found. */
static int ways_of(const profile_map *maps, int n, int rom_id, int any, cores_memo *memo, way **out) {
    char places[MAX_PLACES][PATH_MAX_LEN], dirs[MAX_PLACES][64], last[100] = "";
    int np = 0, k = 0;
    *out = NULL;
    const cJSON *e;
    state_lock();
    cJSON_ArrayForEach(e, state_section("roms")) {
        if ((int)jget_num(e, "rom_id", 0) != rom_id || jget_num(e, "with", 0) > 0 || np == MAX_PLACES) continue;
        str_copy(dirs[np], sizeof dirs[0], jget_str(e, "platform_dir", ""));
        str_copy(places[np++], sizeof places[0], e->string);
    }
    char key[16];
    snprintf(key, sizeof key, "%d", rom_id);
    str_copy(last, sizeof last, jget_str(state_entry("launched", key), "way", ""));
    state_unlock();

    /* The main emulator, then the extras, then RetroArch's other cores. */
    for (int pass = 0; pass < 3; pass++)
        for (int i = 0; i < n; i++) {
            const profile_map *m = &maps[i];
            if ((m->twin ? 2 : m->extra ? 1 : 0) != pass || m->console_games) continue;
            way w;
            memset(&w, 0, sizeof w);
            for (int p = 0; p < np && !w.path[0]; p++) {
                /* RetroArch keeps several systems in a folder now and then, so
                 * the system the game was downloaded for has to match too. */
                if (!within(places[p], m->rom_dir) || (dirs[p][0] && strcmp(dirs[p], m->platform_dir) != 0 && !m->extra)) continue;
                if (!file_exists(places[p]) && !dir_exists(places[p])) continue;
                str_copy(w.path, sizeof w.path, places[p]);
            }
            if (!w.path[0]) continue;
            /* The main emulator's games are mounted into its folder as it starts,
             * which is too late for one it's handed on the way in: it gets the
             * real path instead. With saves sorted by the game's folder that
             * would be another save, so then it isn't offered at all. */
            if (m->mount_title[0] && (m->by_content[0] || m->by_content[1] || m->in_content[0] || m->in_content[1])) continue;
            str_copy(w.emulator, sizeof w.emulator, m->profile_id);
            str_copy(w.root, sizeof w.root, m->root);
            const char *system = detect_esde_for(m->romm_slugs);
            str_copy(w.system, sizeof w.system, system ? system : m->platform_dir);
            if (is_retroarch(m)) {
                str_copy(w.core, sizeof w.core, m->emulator);
                cores_dir(m, memo, w.cores_dir, sizeof w.cores_dir);
                if (!core_there(w.cores_dir, w.core)) continue;
                snprintf(w.id, sizeof w.id, "%s:%s", m->profile_id, w.core);
                snprintf(w.name, sizeof w.name, "%s (%s)", m->profile_name, m->core_name[0] ? m->core_name : w.core);
            } else {
                str_copy(w.id, sizeof w.id, m->profile_id);
                str_copy(w.name, sizeof w.name, m->profile_name);
            }
            const plat_game g = {.emulator = w.emulator, .root = w.root, .core = w.core};
            if (!plat_can_play(&g)) continue;
            if (any) return add_way(out, &k, &w) == 0;
            state_lock();
            w.saved = newest_save(m, rom_id);
            state_unlock();
            if (add_way(out, &k, &w) != 0) break;
        }
    int best = 0;
    for (int i = 1; i < k; i++)
        if ((*out)[i].saved > (*out)[best].saved) best = i;
    for (int i = 0; i < k; i++)
        if (last[0] && !strcmp((*out)[i].id, last)) best = i;
    if (best > 0) {
        const way w = (*out)[best];
        memmove(*out + 1, *out, sizeof **out * (size_t)best);
        (*out)[0] = w;
    }
    return k;
}

static int load_maps(profile_map **maps) {
    config_lock();
    const int n = profiles_expand(g_cfg.profiles, maps);
    config_unlock();
    return n;
}

cJSON *launch_ways(int rom_id) {
    cJSON *out = cJSON_CreateArray();
    if (!plat_can_play(NULL)) return out;
    cores_memo memo = {"", ""};
    profile_map *maps = NULL;
    way *ways = NULL;
    const int n = load_maps(&maps), k = ways_of(maps, n, rom_id, 0, &memo, &ways);
    for (int i = 0; i < k; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", ways[i].id);
        cJSON_AddStringToObject(o, "name", ways[i].name);
        cJSON_AddItemToArray(out, o);
    }
    free(ways);
    profiles_free(maps);
    return out;
}

void launch_mark(cJSON *games) {
    if (!plat_can_play(NULL) || plat_info()->app_plays) return;
    cores_memo memo = {"", ""};
    profile_map *maps = NULL;
    const int n = load_maps(&maps);
    cJSON *g;
    cJSON_ArrayForEach(g, games) {
        way *ways = NULL;
        if (ways_of(maps, n, (int)jget_num(g, "id", 0), 1, &memo, &ways) > 0) cJSON_AddTrueToObject(g, "play");
        free(ways);
    }
    profiles_free(maps);
}

/* ---------------------------------------------------------------- the file to open */

/* How well a file stands for the game kept as a folder, lowest first; 0: not at all. */
static int file_rank(const char *name) {
    static const char *const order[] = {".m3u", ".cue,.gdi", ".ccd,.mds,.toc", ".rpx,.xex,.wua",
                                        ".chd,.iso,.rvz,.wbfs,.cso,.pbp,.gcm,.wux,.wud,.xiso"};
    if (str_ieq(name, "EBOOT.BIN")) return 1;
    for (size_t i = 0; i < sizeof order / sizeof *order; i++)
        if (ext_in_list(name, order[i])) return (int)i + 2;
    return name[0] == '.' || library_not_game(name) || ext_in_list(name, ".sbi,.sub,.part,.tmp") ? 0 : 9;
}

static void best_file(const char *dir, int depth, char *best, size_t n, int *rank) {
    DIR *d = opendir(dir);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        char p[PATH_MAX_LEN];
        if (de->d_name[0] == '.') continue;
        path_join(p, sizeof p, dir, de->d_name);
        if (dir_exists(p)) {
            if (depth < 3) best_file(p, depth + 1, best, n, rank);
            continue;
        }
        const int r = file_rank(de->d_name);
        if (r && (!*rank || r < *rank || (r == *rank && strcmp(p, best) < 0))) {
            *rank = r;
            str_copy(best, n, p);
        }
    }
    if (d) closedir(d);
}

/* ---------------------------------------------------------------- discs */

/* Ranks that are a disc of their own: cue sheets and the like, and disc
 * images. Not the playlist (2), not EBOOT.BIN (1), not a Wii U or 360 game's
 * one file (5), and not a cue sheet's .bin tracks (9). */
static int disc_rank(int rank) { return rank == 3 || rank == 4 || rank == 6; }

#define MAX_DISCS 16
typedef struct {
    char rel[MAX_DISCS][PATH_MAX_LEN]; /* under the game's folder */
    int n, playlist;                   /* playlist: there's an .m3u for all of them */
} discs;

static int rel_cmp(const void *a, const void *b) { return strcmp(a, b); }

static void collect_discs(const char *top, const char *dir, int depth, discs *d, int *rank) {
    DIR *dh = opendir(dir);
    struct dirent *de;
    while (dh && (de = readdir(dh))) {
        char p[PATH_MAX_LEN];
        if (de->d_name[0] == '.') continue;
        path_join(p, sizeof p, dir, de->d_name);
        if (dir_exists(p)) {
            if (depth < 3) collect_discs(top, p, depth + 1, d, rank);
            continue;
        }
        const int r = file_rank(de->d_name);
        if (r == 2) d->playlist = 1;
        if (!disc_rank(r) || (*rank && r > *rank)) continue;
        if (r < *rank) d->n = 0; /* a better kind of disc: the worse ones were the same discs again */
        *rank = r;
        if (d->n < MAX_DISCS) str_copy(d->rel[d->n++], sizeof d->rel[0], p + strlen(top) + 1);
    }
    if (dh) closedir(dh);
}

/* The discs of a game kept as a folder, in order. Fewer than two: nothing to pick. */
static void discs_in(const way *w, discs *d) {
    int rank = 0;
    memset(d, 0, sizeof *d);
    if (!dir_exists(w->path) || !strcmp(w->system, "dos") || !strcmp(w->system, "scummvm")) return;
    collect_discs(w->path, w->path, 0, d, &rank);
    qsort(d->rel, (size_t)d->n, sizeof d->rel[0], rel_cmp);
}

/* What tells one disc from the others: its name past what they all start
 * with, from the bracket or word that's different. "Gran Turismo 2 (USA)
 * (Disc 2) (Simulation Mode).cue" is "(Disc 2) (Simulation Mode)". */
static void disc_name(const discs *d, int i, char *out, size_t n) {
    char names[2][PATH_MAX_LEN];
    size_t common = SIZE_MAX;
    for (int k = 0; k < d->n; k++) {
        str_copy(names[k ? 1 : 0], sizeof names[0], path_basename(d->rel[k]));
        char *dot = strrchr(names[k ? 1 : 0], '.');
        if (dot) *dot = 0;
        if (!k) continue;
        size_t c = 0;
        while (names[0][c] && names[0][c] == names[1][c]) c++;
        if (c < common) common = c;
    }
    str_copy(names[0], sizeof names[0], path_basename(d->rel[i]));
    char *dot = strrchr(names[0], '.');
    if (dot) *dot = 0;
    if (common == SIZE_MAX || common > strlen(names[0])) common = 0;
    /* Back to the bracket it's in ("(Disc 1)", not "1)"), else to the word's start. */
    size_t at = common, open = SIZE_MAX;
    for (int depth = 0; at > 0; at--) {
        const char c = names[0][at - 1];
        if (c == ')' || c == ']') depth++;
        else if ((c == '(' || c == '[') && depth-- == 0) {
            open = at - 1;
            break;
        }
    }
    if (open != SIZE_MAX) common = open;
    else
        while (common > 0 && names[0][common - 1] != ' ') common--;
    while (names[0][common] == ' ') common++;
    str_copy(out, n, names[0][common] ? names[0] + common : names[0]);
}

/* The disc picked last time for the game: "all", a disc, or "" for none. Under the state lock. */
static const char *disc_picked(int rom_id) {
    char key[16];
    snprintf(key, sizeof key, "%d", rom_id);
    return jget_str(state_entry("launched", key), "disc", "");
}

cJSON *launch_discs(int rom_id) {
    cJSON *out = cJSON_CreateArray();
    if (!plat_can_play(NULL)) return out;
    cores_memo memo = {"", ""};
    profile_map *maps = NULL;
    way *ways = NULL;
    const int n = load_maps(&maps), k = ways_of(maps, n, rom_id, 0, &memo, &ways);
    profiles_free(maps);
    discs *d = k > 0 ? malloc(sizeof *d) : NULL;
    if (d) discs_in(&ways[0], d);
    if (d && d->n > 1) {
        char picked[PATH_MAX_LEN], name[256];
        state_lock();
        str_copy(picked, sizeof picked, disc_picked(rom_id));
        state_unlock();
        if (d->playlist) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", "all");
            cJSON_AddStringToObject(o, "name", "All discs, swapped in game");
            cJSON_AddItemToArray(out, o);
        }
        for (int i = 0; i < d->n; i++) {
            cJSON *o = cJSON_CreateObject();
            disc_name(d, i, name, sizeof name);
            cJSON_AddStringToObject(o, "id", d->rel[i]);
            cJSON_AddStringToObject(o, "name", name);
            if (!strcmp(picked, d->rel[i])) cJSON_AddTrueToObject(o, "picked");
            cJSON_AddItemToArray(out, o);
        }
    }
    free(d);
    free(ways);
    return out;
}

/* A game kept as a folder: the disc asked for, else the one picked last time,
 * else the playlist, the cue sheet or the one disc in it. DOS and ScummVM
 * games are the folder. */
static void file_to_open(const way *w, const char *disc, char *out, size_t n) {
    char best[PATH_MAX_LEN] = "";
    int rank = 0;
    str_copy(out, n, w->path);
    if (!dir_exists(w->path) || !strcmp(w->system, "dos") || !strcmp(w->system, "scummvm")) return;
    if (disc[0] && strcmp(disc, "all") != 0) {
        path_join(out, n, w->path, disc);
        return;
    }
    best_file(w->path, 0, best, sizeof best, &rank);
    if (rank) str_copy(out, n, best);
}

/* ---------------------------------------------------------------- on its way */

typedef struct {
    way w;
    char name[256];
    char disc[PATH_MAX_LEN]; /* "all", a disc under the game's folder, or "" */
    int rom_id, back;
    unsigned turn;
} launch_job;

typedef struct {
    int rom_id, done, left;
    pthread_mutex_t lock;
} saves_job;

static void set_state(const launch_job *j, const char *state, const char *error, cJSON *run) {
    pthread_mutex_lock(&g_lock);
    if (g_now.turn == j->turn) {
        str_copy(g_now.state, sizeof g_now.state, state);
        str_copy(g_now.error, sizeof g_now.error, error);
        cJSON_Delete(g_now.run);
        g_now.run = run;
        run = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    cJSON_Delete(run);
}

/* Whichever of the two comes out last frees the job. */
static void saves_done(saves_job *s) {
    pthread_mutex_lock(&s->lock);
    const int last = s->left;
    s->left = s->done = 1;
    pthread_mutex_unlock(&s->lock);
    if (last) free(s);
}

static void *saves_thread(void *arg) {
    saves_job *s = arg;
    sync_before_game(s->rom_id);
    saves_done(s);
    return NULL;
}

/* The game's saves, from wherever it was played last. The sync at the game's
 * start would come too late: RetroArch has read its save by then. */
static void bring_saves(int rom_id) {
    saves_job *s = calloc(1, sizeof *s);
    if (!s) return;
    s->rom_id = rom_id;
    pthread_mutex_init(&s->lock, NULL);
    if (thread_start(saves_thread, s) != 0) {
        free(s);
        return;
    }
    int done = 0;
    for (int i = 0; i < SAVES_WAIT_SEC * 10 && !done; i++) {
        usleep(100 * 1000);
        pthread_mutex_lock(&s->lock);
        done = s->done;
        pthread_mutex_unlock(&s->lock);
    }
    if (!done) LOGW("launch: the saves are still syncing after %d seconds, starting anyway", SAVES_WAIT_SEC);
    saves_done(s);
}

static int still_ours(const launch_job *j) {
    pthread_mutex_lock(&g_lock);
    const int ours = g_now.turn == j->turn;
    pthread_mutex_unlock(&g_lock);
    return ours;
}

/* The game closed and nothing else opened: the app again, where it was
 * started from. Whoever opened something else meanwhile meant it. */
static void come_back(const launch_job *j) {
    char title[16], game[16] = "";
    int quiet = 0;
    for (int i = 0; i < 30 && !game[0]; i++) {
        sleep(1);
        if (plat_running_title(title, sizeof title) > 0 && !plat_is_app(title)) str_copy(game, sizeof game, title);
    }
    while (game[0] && still_ours(j)) {
        sleep(2);
        const int r = plat_running_title(title, sizeof title);
        if (r > 0 && strcmp(title, game) != 0) return;
        quiet = r == 0 ? quiet + 1 : 0;
        if (quiet < 2) continue;
        plat_show_app();
        return;
    }
}

int launch_other_open(void) {
    char title[32] = "";
    const int r = plat_running_title(title, sizeof title);
    return r <= 0 ? r : !plat_is_app(title) && strncmp(title, "NPXS", 4) != 0;
}

int launch_busy(void) {
    pthread_mutex_lock(&g_lock);
    const int busy = g_back || !strcmp(g_now.state, "saves");
    pthread_mutex_unlock(&g_lock);
    return busy;
}

static void going_back(int n) {
    pthread_mutex_lock(&g_lock);
    g_back += n;
    pthread_mutex_unlock(&g_lock);
}

static void *launch_thread(void *arg) {
    launch_job *j = arg;
    char file[PATH_MAX_LEN], err[256] = "";
    bring_saves(j->rom_id);
    file_to_open(&j->w, j->disc, file, sizeof file);
    char vita[16] = "", apps[PATH_MAX_LEN];
    if (!strcmp(j->w.system, "psvita")) {
        path_join(apps, sizeof apps, j->w.root, "ux0/app");
        if (gameid_vita(j->w.path, apps, vita, sizeof vita, NULL, 0) < 0) vita[0] = 0;
    }
    const plat_game g = {.emulator = j->w.emulator, .name = j->w.name, .root = j->w.root, .core = j->w.core,
                         .cores_dir = j->w.cores_dir, .system = j->w.system, .path = file, .title_id = vita};
    cJSON *run = cJSON_CreateObject();
    int rc = -1;
    /* The saves took a while, and starting a game closes what's open. */
    if (!plat_info()->app_plays && launch_other_open() == 1) snprintf(err, sizeof err, "something else was opened meanwhile");
    else rc = plat_play(&g, run, err, sizeof err);
    if (rc < 0) {
        LOGW("launch: %s in %s: %s", j->name, j->w.name, err);
        set_state(j, "failed", err, NULL);
        cJSON_Delete(run);
    } else {
        LOGI("launch: %s in %s: %s", j->name, j->w.name, file);
        if (!cJSON_GetObjectItemCaseSensitive(run, "argv")) {
            cJSON_Delete(run);
            run = NULL;
        }
        const int back = !run && j->back;
        if (back) going_back(1); /* ahead of the state, so launch_busy() never blinks */
        set_state(j, run ? "ready" : "started", "", run);
        if (back) {
            come_back(j);
            going_back(-1);
        }
    }
    free(j);
    return NULL;
}

int launch_start(int rom_id, const char *id, const char *disc, int back, char *err, int en) {
    if (!plat_can_play(NULL)) {
        snprintf(err, (size_t)en, "games can't be started from here on this %s", plat_here());
        return -1;
    }
    if (!plat_info()->app_plays && sync_game_running()) {
        snprintf(err, (size_t)en, "a game is running. Close it first");
        return -1;
    }
    if (users_waiting(err, en)) return -1;
    cores_memo memo = {"", ""};
    profile_map *maps = NULL;
    way *ways = NULL;
    const int n = load_maps(&maps), k = ways_of(maps, n, rom_id, 0, &memo, &ways);
    profiles_free(maps);
    int pick = id && id[0] ? -1 : 0;
    for (int i = 0; i < k && pick < 0; i++)
        if (!strcmp(ways[i].id, id)) pick = i;
    if (pick < 0 || pick >= k) {
        snprintf(err, (size_t)en, k ? "that emulator can't start this game" : "no emulator here can be started with this game");
        free(ways);
        return -1;
    }
    launch_job *j = calloc(1, sizeof *j);
    if (!j) {
        snprintf(err, (size_t)en, "out of memory");
        free(ways);
        return -1;
    }
    j->w = ways[pick];
    j->rom_id = rom_id;
    j->back = back;
    free(ways);
    /* Only one of the game's own discs, never a path from outside: what's
     * asked for has to be on the list, or it's whatever was picked before. */
    discs *d = malloc(sizeof *d);
    if (!d) {
        snprintf(err, (size_t)en, "out of memory");
        free(j);
        return -1;
    }
    discs_in(&j->w, d);
    state_lock();
    const int asked = disc && disc[0];
    str_copy(j->disc, sizeof j->disc, asked ? disc : disc_picked(rom_id));
    state_unlock();
    int known = !j->disc[0] || (!strcmp(j->disc, "all") && d->playlist);
    for (int i = 0; i < d->n && !known; i++) known = !strcmp(d->rel[i], j->disc);
    free(d);
    if (!known && asked) {
        snprintf(err, (size_t)en, "that disc isn't in the game's folder any more");
        free(j);
        return -1;
    }
    if (!known) j->disc[0] = 0; /* picked once, gone since: as if never */
    char key[16];
    snprintf(key, sizeof key, "%d", rom_id);
    state_lock();
    str_copy(j->name, sizeof j->name, jget_str(state_entry("roms", j->w.path), "name", ""));
    /* Only a pick is remembered: otherwise the newest save goes on deciding. */
    if ((id && id[0]) || asked) {
        cJSON *e = state_entry_ensure("launched", key);
        if (id && id[0]) jset_str(e, "way", j->w.id);
        if (asked) jset_str(e, "disc", j->disc);
        state_save();
    }
    state_unlock();
    if (!j->name[0]) str_copy(j->name, sizeof j->name, path_basename(j->w.path));

    pthread_mutex_lock(&g_lock);
    const int busy = !strcmp(g_now.state, "saves");
    if (!busy) {
        j->turn = ++g_now.turn;
        str_copy(g_now.state, sizeof g_now.state, "saves");
        str_copy(g_now.name, sizeof g_now.name, j->w.name);
        g_now.error[0] = 0;
        g_now.rom_id = rom_id;
        cJSON_Delete(g_now.run);
        g_now.run = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    if (busy || thread_start(launch_thread, j) != 0) {
        snprintf(err, (size_t)en, busy ? "a game is being started already" : "out of memory");
        if (!busy) set_state(j, "idle", "", NULL);
        free(j);
        return -1;
    }
    return 0;
}

cJSON *launch_status(void) {
    cJSON *o = cJSON_CreateObject();
    pthread_mutex_lock(&g_lock);
    cJSON_AddStringToObject(o, "state", g_now.state);
    cJSON_AddNumberToObject(o, "rom_id", g_now.rom_id);
    cJSON_AddStringToObject(o, "name", g_now.name);
    cJSON_AddStringToObject(o, "error", g_now.error);
    if (g_now.run) {
        cJSON *c;
        while ((c = cJSON_DetachItemFromArray(g_now.run, 0))) cJSON_AddItemToObject(o, c->string, c);
        cJSON_Delete(g_now.run);
        g_now.run = NULL;
        str_copy(g_now.state, sizeof g_now.state, "started");
    }
    pthread_mutex_unlock(&g_lock);
    return o;
}
