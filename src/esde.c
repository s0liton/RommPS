/* ES-DE's artwork for the games we download. See esde.h. */
#include "esde.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "covers.h"
#include "library.h"
#include "platform.h"
#include "romm.h"
#include "state.h"
#include "sync.h"
#include "util.h"

#define MAX_INSTALLS 4
#define MAX_TARGETS 16
#define TICK_SEC 60
#define BUSY_SEC 3
#define EVERY_SEC (30 * 60) /* a look even when nothing said so */
#define RETRY_SEC 600 /* RomM didn't answer: the pass is tried again after this */

/* Each of ES-DE's media folders and where RomM keeps that picture: a key of
 * its ss_metadata (ScreenScraper's, kept on RomM only for the kinds its
 * scans are set to store), else the second one. ES-DE's "marquees" are
 * wheels (the game's logo), as its own scraper fetches them. */
static const struct {
    const char *dir, *key, *alt;
} KINDS[] = {
    {"covers", "box2d_path", NULL}, /* else RomM's own cover */
    {"backcovers", "box2d_back_path", NULL},
    {"3dboxes", "box3d_path", NULL},
    {"physicalmedia", "physical_path", NULL},
    {"marquees", "logo_path", "marquee_path"},
    {"fanart", "fanart_path", NULL},
    {"miximages", "miximage_path", "miximage_v2_path"},
    {"titlescreens", "title_screen_path", NULL},
    {"screenshots", NULL, NULL}, /* RomM's first screenshot */
};
#define NKINDS (sizeof KINDS / sizeof KINDS[0])

/* The extensions ES-DE looks for, lower case or it won't find them. */
static const char *const EXTS[] = {".png", ".jpg", ".webp"};
#define NEXTS (sizeof EXTS / sizeof EXTS[0])

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wake = PTHREAD_COND_INITIALIZER;
static int g_woken;

/* Whether snprintf's result (len) fit in out; an empty string if it didn't. */
static int fits(char *out, size_t n, int len) {
    if (len >= 0 && (size_t)len < n) return 1;
    out[0] = 0;
    return 0;
}

/* Where one game's pictures go: <prefix>/<kind><suffix><ext>, prefix being
 * <media>/<system> and suffix "/<folders>/<game>". */
typedef struct {
    char prefix[PATH_MAX_LEN], suffix[PATH_MAX_LEN];
} target;

typedef struct {
    char roms[MAX_INSTALLS][1024], media[MAX_INSTALLS][1024];
    int n;
} installs;

static int enabled(void) {
    config_lock();
    int on = g_cfg.esde_media && g_cfg.setup_complete;
    config_unlock();
    return on;
}

static int paired(void) {
    config_lock();
    int on = config_is_paired();
    config_unlock();
    return on;
}

static int busy(void) { return sync_game_running() || sync_is_running() || library_busy(); }

/* What a folder game's files ES-DE lists inside it, the ones that get
 * pictures of their own: its playlists, disc images and game files first;
 * failing those, everything but readmes, artwork and checksums. */
#define GAME_EXTS ".m3u,.cue,.gdi,.chd,.ccd,.iso,.pbp,.cso,.rvz,.wbfs,.nup,.nsp,.xci,.nsz,.xex,.psvita,.vpk,.zip,.7z"
#define JUNK_EXTS ".txt,.nfo,.pdf,.jpg,.jpeg,.png,.gif,.webp,.sfv,.md5,.sha1,.xml,.json,.html,.url,.ini,.log"

/* Adds a target: <media>/<sys>/<kind>/<sub>. */
static int add_target(target *out, int n, int max, const char *media, const char *sys, const char *sub) {
    if (n >= max) return n;
    for (int i = 0; i < n; i++)
        if (!strcmp(out[i].suffix + 1, sub) && !strncmp(out[i].prefix, media, strlen(media))) return n;
    target *t = &out[n];
    if (fits(t->prefix, sizeof t->prefix, snprintf(t->prefix, sizeof t->prefix, "%s/%s", media, sys)) &&
        fits(t->suffix, sizeof t->suffix, snprintf(t->suffix, sizeof t->suffix, "/%s", sub)))
        return n + 1;
    return n;
}

/* Where ES-DE would look for game's pictures, in each install whose ROMs
 * folder it's in: the game itself and, for a folder, the files ES-DE lists
 * in it (a folder isn't a game to ES-DE unless its name has an extension). */
static int targets_of(const installs *in, const char *game, target *out, int max) {
    int n = 0;
    const int is_dir = dir_exists(game);
    for (int i = 0; i < in->n && n < max; i++) {
        const size_t rl = strlen(in->roms[i]);
        if (strncmp(game, in->roms[i], rl) != 0 || game[rl] != '/') continue;
        const char *rel = game + rl + 1, *slash = strchr(rel, '/');
        if (!slash || slash == rel || !slash[1]) continue; /* not in a system's folder */
        const char *rest = slash + 1, *base = path_basename(rest);
        char sys[256], sub[PATH_MAX_LEN], stem[256];
        snprintf(sys, sizeof sys, "%.*s", (int)(slash - rel), rel);
        if (is_dir) str_copy(sub, sizeof sub, rest); /* "dig.scummvm" stays whole */
        else {
            path_stem(stem, sizeof stem, base);
            if (!fits(sub, sizeof sub, snprintf(sub, sizeof sub, "%.*s%s", (int)(base - rest), rest, stem))) continue;
        }
        n = add_target(out, n, max, in->media[i], sys, sub);
        if (!is_dir) continue;
        for (int pass = 0; pass < 2; pass++) {
            const int before = n;
            DIR *d = opendir(game);
            struct dirent *de;
            while (d && (de = readdir(d)) && n < max) {
                char p[PATH_MAX_LEN], s[PATH_MAX_LEN];
                if (de->d_name[0] == '.') continue;
                const int game_file = ext_in_list(de->d_name, GAME_EXTS);
                if (pass == 0 ? !game_file : game_file || ext_in_list(de->d_name, JUNK_EXTS)) continue;
                path_join(p, sizeof p, game, de->d_name);
                if (!file_exists(p)) continue;
                path_stem(stem, sizeof stem, de->d_name);
                if (fits(s, sizeof s, snprintf(s, sizeof s, "%s/%s", rest, stem)))
                    n = add_target(out, n, max, in->media[i], sys, s);
            }
            if (d) closedir(d);
            if (n > before) break; /* the game files found: the rest are its parts */
        }
    }
    return n;
}

/* Whether path is in one of the installs' media folders. */
static int in_media(const installs *in, const char *path) {
    for (int i = 0; i < in->n; i++) {
        const size_t ml = strlen(in->media[i]);
        if (!strncmp(path, in->media[i], ml) && path[ml] == '/') return 1;
    }
    return 0;
}

/* A RomM path ("roms/4/12/box3d/box3d.png", or one already under /assets)
 * as the asset path covers_get takes. */
static void asset_path(const char *v, char *out, size_t n) {
    if (!strncmp(v, "/assets/", 8)) str_copy(out, n, v);
    else snprintf(out, n, "/assets/romm/resources/%s", v);
}

/* RomM's picture of one kind for rom, or 0 if it has none. */
static int kind_asset(const cJSON *rom, size_t k, char *out, size_t n) {
    const cJSON *ss = cJSON_GetObjectItemCaseSensitive(rom, "ss_metadata");
    const char *v = "";
    if (KINDS[k].key) v = jget_str(ss, KINDS[k].key, "");
    if (!v[0] && KINDS[k].alt) v = jget_str(ss, KINDS[k].alt, "");
    if (!v[0] && !strcmp(KINDS[k].dir, "covers")) v = jget_str(rom, "path_cover_large", "");
    if (!v[0] && !strcmp(KINDS[k].dir, "screenshots")) {
        const cJSON *shots = cJSON_GetObjectItemCaseSensitive(rom, "merged_screenshots");
        const cJSON *first = cJSON_IsArray(shots) ? cJSON_GetArrayItem(shots, 0) : NULL;
        if (cJSON_IsString(first)) v = first->valuestring;
    }
    if (!v[0] || strstr(v, "..")) return 0;
    asset_path(v, out, n);
    return 1;
}

/* The extension ES-DE takes for an asset (".png"), or NULL for a kind of
 * picture it can't show. */
static const char *esde_ext(const char *asset) {
    char p[1024];
    str_copy(p, sizeof p, asset);
    char *q = strchr(p, '?');
    if (q) *q = 0;
    const char *e = path_ext(path_basename(p));
    if (str_ieq(e, ".png")) return ".png";
    if (str_ieq(e, ".jpg") || str_ieq(e, ".jpeg")) return ".jpg";
    if (str_ieq(e, ".webp")) return ".webp";
    return NULL;
}

/* Whether path is one of ours (listed in files). */
static int ours(const cJSON *files, const char *path) {
    const cJSON *f;
    cJSON_ArrayForEach(f, files)
        if (!strcmp(jget_str(f, "p", ""), path)) return 1;
    return 0;
}

/* The picture ES-DE would show for base (a path without extension) that
 * isn't ours, if any: it stays, and we leave that one alone. */
static int someone_elses(const cJSON *files, const char *base) {
    for (size_t e = 0; e < NEXTS; e++) {
        char p[PATH_MAX_LEN];
        if (!fits(p, sizeof p, snprintf(p, sizeof p, "%s%s", base, EXTS[e]))) continue;
        if (file_exists(p) && !ours(files, p)) return 1;
    }
    return 0;
}

/* Removes the folders a picture was in, the system's too, if they're empty now. */
static void prune_dirs(const char *file) {
    char d[PATH_MAX_LEN];
    str_copy(d, sizeof d, file);
    for (int depth = 0; depth < 8; depth++) {
        char *slash = strrchr(d, '/');
        if (!slash || slash == d) return;
        *slash = 0;
        /* <media>/<system> is as far up as we go. */
        for (size_t k = 0; k < NKINDS; k++)
            if (!strcmp(path_basename(d), KINDS[k].dir)) {
                if (rmdir(d) == 0 && (slash = strrchr(d, '/')) && slash != d) {
                    *slash = 0;
                    rmdir(d);
                }
                return;
            }
        if (rmdir(d) != 0) return;
    }
}

/* Takes away the pictures we put there (files: [{p, s}]), the ones still as
 * we left them: one that's been replaced since is someone else's now. */
static void remove_ours(const cJSON *files) {
    const cJSON *f;
    cJSON_ArrayForEach(f, files) {
        const char *p = jget_str(f, "p", "");
        if (!p[0] || file_size(p) != (int64_t)jget_num(f, "s", -1)) continue;
        if (remove_file(p) == 0) prune_dirs(p);
    }
}

/* Puts game's pictures in place. 0 when done (even if RomM had none), -1 if
 * RomM couldn't be asked: try again later. */
static int add_game(const char *game, int rom_id, const target *t, int nt, const cJSON *old_files, cJSON *files) {
    char path[64];
    snprintf(path, sizeof path, "/api/roms/%d", rom_id);
    long st = 0;
    cJSON *rom = romm_call("GET", path, NULL, &st);
    if (st == 404) {
        cJSON_Delete(rom);
        return 0; /* gone from RomM: nothing to show */
    }
    if (st != 200 || !rom) {
        cJSON_Delete(rom);
        return -1;
    }
    char done[256] = "";
    int failed = 0;
    for (size_t k = 0; k < NKINDS && !failed; k++) {
        char asset[1200];
        if (!kind_asset(rom, k, asset, sizeof asset)) continue;
        const char *ext = esde_ext(asset);
        if (!ext) continue;
        char *body = NULL;
        size_t len = 0;
        int fetched = 0;
        for (int i = 0; i < nt; i++) {
            char base[PATH_MAX_LEN], dest[PATH_MAX_LEN];
            if (!fits(base, sizeof base, snprintf(base, sizeof base, "%s/%s%s", t[i].prefix, KINDS[k].dir, t[i].suffix)) ||
                !fits(dest, sizeof dest, snprintf(dest, sizeof dest, "%s.webp", base)))
                continue; /* too long a path to be one */
            if (someone_elses(old_files, base)) continue;
            if (!fetched) {
                const int rc = covers_get(asset, &body, &len);
                fetched = 1;
                if (rc < 0) failed = rc == -1;
                if (rc != 0) break; /* RomM doesn't have it after all */
            }
            /* Ours from before, in another format: it goes, or ES-DE could show it first. */
            for (size_t e = 0; e < NEXTS; e++) {
                if (fits(dest, sizeof dest, snprintf(dest, sizeof dest, "%s%s", base, EXTS[e])) && strcmp(EXTS[e], ext) &&
                    ours(old_files, dest))
                    remove_file(dest);
            }
            if (!fits(dest, sizeof dest, snprintf(dest, sizeof dest, "%s%s", base, ext))) continue;
            if (mkdir_parent(dest) != 0 || write_file_atomic(dest, body, len) != 0) {
                LOGW("ES-DE: could not write %s", dest);
                continue;
            }
            cJSON *f = cJSON_CreateObject();
            jset_str(f, "p", dest);
            jset_num(f, "s", (double)len);
            cJSON_AddItemToArray(files, f);
            if (i == 0) {
                const size_t dl = strlen(done);
                snprintf(done + dl, sizeof done - dl, "%s%s", dl ? ", " : "", KINDS[k].dir);
            }
        }
        free(body);
    }
    if (!failed && done[0]) LOGI("ES-DE artwork for %s: %s", jget_str(rom, "name", path_basename(game)), done);
    cJSON_Delete(rom);
    return failed ? -1 : 0;
}

/* One look at what's installed against what we've given ES-DE. 0 when it's
 * all done, 1 if it stopped for something more important, -1 if RomM
 * couldn't be reached. */
static int pass(void) {
    installs in = {.n = 0};
    const int on = enabled() && plat_info()->esde_dirs;
    if (on) in.n = plat_info()->esde_dirs(in.roms, in.media, MAX_INSTALLS);

    state_lock();
    cJSON *roms = cJSON_Duplicate(state_section("roms"), 1);
    cJSON *ledger = cJSON_Duplicate(state_section("esde"), 1);
    state_unlock();
    if (!roms || !ledger) {
        cJSON_Delete(roms);
        cJSON_Delete(ledger);
        return 0;
    }

    /* What's ours for a game that's gone, moved, or is another game now, or
     * all of it once this is turned off. A game whose file can't be seen
     * (its card is out) or an ES-DE not found this time (the same) keeps
     * its pictures: they'd be taken for someone else's when it's back. */
    target t[MAX_TARGETS];
    for (cJSON *l = ledger->child, *next; l; l = next) {
        next = l->next;
        const cJSON *e = cJSON_GetObjectItemCaseSensitive(roms, l->string);
        int keep = on && e && (int)jget_num(e, "rom_id", 0) == (int)jget_num(l, "rom_id", -1);
        if (keep && in.n && (file_exists(l->string) || dir_exists(l->string)))
            keep = targets_of(&in, l->string, t, MAX_TARGETS) > 0;
        /* Pictures in a media folder ES-DE doesn't read (any more): they go,
         * and the game's are put where it does. */
        if (keep && in.n) {
            const cJSON *f;
            cJSON_ArrayForEach(f, cJSON_GetObjectItemCaseSensitive(l, "files")) {
                if (!in_media(&in, jget_str(f, "p", ""))) keep = 0;
            }
        }
        if (keep) continue;
        remove_ours(cJSON_GetObjectItemCaseSensitive(l, "files"));
        state_lock();
        state_entry_remove("esde", l->string);
        state_save();
        state_unlock();
        cJSON_Delete(cJSON_DetachItemViaPointer(ledger, l)); /* so the game's done again below */
    }

    int rc = 0;
    const cJSON *e;
    cJSON_ArrayForEach(e, roms) {
        if (!in.n || !paired()) break;
        const int rom_id = (int)jget_num(e, "rom_id", 0);
        const char *stamp = jget_str(e, "cover", "");
        if (rom_id <= 0) continue;
        const cJSON *had = cJSON_GetObjectItemCaseSensitive(ledger, e->string);
        if (!file_exists(e->string) && !dir_exists(e->string)) continue;
        const int nt = targets_of(&in, e->string, t, MAX_TARGETS);
        if (!nt) continue;
        /* Done, unless RomM's pictures changed or there are other places for
         * them now (a file added to a folder game, an older build's record). */
        if (had && (int)jget_num(had, "rom_id", -1) == rom_id && !strcmp(jget_str(had, "stamp", ""), stamp) &&
            (int)jget_num(had, "targets", -1) == nt)
            continue;
        if (busy()) {
            rc = 1;
            break;
        }
        const cJSON *old_files = had ? cJSON_GetObjectItemCaseSensitive(had, "files") : NULL;
        cJSON *files = cJSON_CreateArray();
        if (add_game(e->string, rom_id, t, nt, old_files, files) != 0) {
            cJSON_Delete(files);
            rc = -1;
            break;
        }
        /* Ours from before that weren't put there again (RomM dropped that picture). */
        cJSON *stale = cJSON_CreateArray();
        const cJSON *f;
        cJSON_ArrayForEach(f, old_files)
            if (!ours(files, jget_str(f, "p", ""))) cJSON_AddItemToArray(stale, cJSON_Duplicate(f, 1));
        remove_ours(stale);
        cJSON_Delete(stale);
        state_lock();
        cJSON *rec = state_entry_ensure("esde", e->string);
        jset_num(rec, "rom_id", rom_id);
        jset_str(rec, "stamp", stamp);
        jset_num(rec, "targets", nt);
        cJSON_DeleteItemFromObjectCaseSensitive(rec, "files");
        cJSON_AddItemToObject(rec, "files", files);
        state_save();
        state_unlock();
    }
    cJSON_Delete(roms);
    cJSON_Delete(ledger);
    return rc;
}

static void *worker(void *arg) {
    (void)arg;
    time_t retry_at = 0, last = 0;
    int pending = 1; /* a pass at start: games installed before this, or removed while it was off */
    for (;;) {
        pthread_mutex_lock(&g_lock);
        if (!g_woken) {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_sec += pending ? BUSY_SEC : TICK_SEC; /* something to do: back as soon as it's quiet */
            pthread_cond_timedwait(&g_wake, &g_lock, &until);
        }
        if (g_woken) pending = 1;
        g_woken = 0;
        pthread_mutex_unlock(&g_lock);
        /* Games also go without us (deleted by hand, then forgotten by a sync). */
        if (time(NULL) - last >= EVERY_SEC) pending = 1;
        if (!pending || time(NULL) < retry_at || busy()) continue;
        last = time(NULL);
        const int rc = pass();
        pending = rc != 0;
        retry_at = rc < 0 ? time(NULL) + RETRY_SEC : 0;
    }
    return NULL;
}

void esde_wake(void) {
    pthread_mutex_lock(&g_lock);
    g_woken = 1;
    pthread_cond_broadcast(&g_wake);
    pthread_mutex_unlock(&g_lock);
}

void esde_init(void) {
    if (plat_info()->esde_dirs) thread_start(worker, NULL);
}
