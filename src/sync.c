#include "sync.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "duckcard.h"
#include "presets.h"
#include "bundle.h"
#include "gcmem.h"
#include "gameid.h"
#include "http.h"
#include "library.h"
#include "memcard.h"
#include "n64.h"
#include "platform.h"
#include "profiles.h"
#include "ps2card.h"
#include "romm.h"
#include "events.h"
#include "firmware.h"
#include "saveswap.h"
#include "state.h"
#include "statefmt.h"
#include "switchid.h"
#include "users.h"
#include "util.h"
#include "zip.h"

/* Never treated as games. */
/* .psvita: what ES-DE launches a Vita game by (library.c writes it beside the game). */
static const char *IGNORED_EXTS = ".part,.tmp,.png,.jpg,.jpeg,.txt,.nfo,.xml,.json,.cfg,.opt,.srm,.state*,.sav,.psvita";

typedef struct {
    char path[PATH_MAX_LEN];
    int rom_id;
    const profile_map *map;
    char stems[8][256];
    int nstems;
    char md5[33];
    /* For profiles that name files by them (save_stems, state_stems): */
    char serial[24];      /* a PS1 disc's, "SCUS-94194" */
    char fnv64[17];       /* FNV-1a 64 of the game file */
    char fnv64_uc[17];    /* the same in capitals (BigPEmu's names) */
    char n64_md5[33];     /* an N64 ROM's MD5 as mupen64plus computes it */
    char crc[9];          /* a PS2 disc's, as PCSX2 names its states: "248E6126" */
    char safe_stem[256];  /* stems[0], non-alphanumerics as "_" */
    char game_id[GAME_ID_MAX]; /* a disc's, "GAFE01" (DolphinPS4 names states by it), or a title's */
    char duck_card[256];  /* DuckStation's card for it, "Title (USA)_1" (src/duckcard.h) */
    char duck_up[260];    /* the name RomM gets it under: the file it boots, "<stem>_1.mcd" */
    int duck_off;      /* its settings give it no card of its own: DUCK_OFF + 1, DUCK_SHARED + 1 */
    rom_rules rules;
} local_rom;

static int rom_game_id(const local_rom *r, char *out, size_t n);
static const char *emu_name(const profile_map *m);

typedef struct {
    char path[PATH_MAX_LEN];
    int rom_id;
    char slot[48];
    char hash[33];
    time_t mtime;
    int64_t mtime_ns;
    int64_t size;
    const profile_map *map;
    const local_rom *rom;
    int is_bundle;          /* several files synced as one zip, see bundle.h */
    char game_id[GAME_ID_MAX];
    char upload_name[256];
    /* GameCube saves in a GCI folder keep the form RomM has them in (gc_form):
     * "zip" (the folder's files for the game), "gci" (one of them, gc_file)
     * or "card" (a whole memory card with them on it). */
    char gc_form[8];
    char gc_file[PATH_MAX_LEN];
    char ps2_identity[33]; /* ps2: the saves' identity (ps2card_collect) */
    /* switch, ryujinx: the hash without the device save (what 1.4.2 and
     * older synced), and whether the device save is all there is. */
    char user_hash[33];
    int device_only;
} local_file;

typedef struct {
    profile_map *maps;
    int nmaps;
    local_rom *roms;
    int nroms, caproms;
    int *rom_slots; /* indexes into roms, hashed by path; -1: free */
    int rom_slots_cap; /* a power of two, at least twice nroms */
    local_file *saves;
    int nsaves, capsaves;
    local_file *states;
    int nstates, capstates;
    cJSON *platforms;
    long server_status; /* of the platform list; 0 when the server never answered */
    char slot[32], device_id[64];
    int keep_backups;
    int server_versions;
    conflict_policy policy;
    cJSON *romm_saves; /* RomM's saves of each game asked about, this sync: {"<rom id>": [...]} */
    cJSON *romm_has;   /* the games RomM has any save of, from negotiate: {"<rom id>": true}; NULL: unknown */
    cJSON *nx_files;   /* RomM's Switch games by their files' names, listed when first asked (nx_find_file) */
    char nx_for[512];  /* the platforms nx_files lists */
    int nx_failed;     /* RomM didn't answer for all of it */
} scan_ctx;

static pthread_mutex_t g_run_lock = PTHREAD_MUTEX_INITIALIZER; /* one sync at a time */

/* Saves this pass put in place from RomM, or kept in a conflict: the ones
 * sharing gives the others, whatever the dates say. A game that writes its
 * save as it starts leaves an older copy with a newer date (PS5N64's, beside
 * the RomM save just chosen for RetroArch). Under g_run_lock. */
static char g_fresh[16][PATH_MAX_LEN];
static int g_nfresh;

static void mark_fresh(const char *path) {
    for (int i = 0; i < g_nfresh; i++)
        if (!strcmp(g_fresh[i], path)) return;
    if (g_nfresh < (int)(sizeof g_fresh / sizeof *g_fresh)) str_copy(g_fresh[g_nfresh++], sizeof g_fresh[0], path);
}

static int is_fresh(const char *path) {
    for (int i = 0; i < g_nfresh; i++)
        if (!strcmp(g_fresh[i], path)) return 1;
    return 0;
}
static pthread_mutex_t g_req_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_req_cond = PTHREAD_COND_INITIALIZER;
static char g_req_reason[64];
static volatile int g_running;
static volatile time_t g_last_run;
static char g_phase[128] = "idle";
static cJSON *g_play_sessions; /* guarded by g_req_lock */
static cJSON *g_unmatched;     /* guarded by state_lock */
static cJSON *g_strays;        /* guarded by state_lock */
static cJSON *g_roots;         /* folders scanned by the last sync, guarded by state_lock */
/* The lists the sync running now fills, swapped in when its scan is done:
 * the watcher never sees one half made (its folders gone for a moment, their
 * saves back as if new, and a sync for nothing). */
static cJSON *g_roots_next, *g_bundle_roots_next;
static cJSON *g_bundle_roots;  /* bundle folders, watched for any file, guarded by state_lock */
static volatile int g_game_running;
static volatile int g_stop; /* sync_stop() */
static volatile int g_sync_count;

static void set_phase(const char *p) { str_copy(g_phase, sizeof g_phase, p); }


static char *url_q(const char *s) { return http_escape(s ? s : ""); }

/* This console's slots: its own ("autosave"), and the ones derived from it
 * ("autosave-rtc", "autosave-<emulator>"). Other slots are other devices'. */
static int our_slot(const scan_ctx *c, const char *slot) {
    size_t n = strlen(c->slot);
    return !strncmp(slot, c->slot, n) && (slot[n] == 0 || slot[n] == '-');
}

static const char *slot_for(const scan_ctx *c, const profile_map *m, const char *file,
                            char *buf, size_t n) {
    /* The main save uses the shared slot so other RomM clients pair with it.
     * Extra files such as .rtc get a slot of their own. */
    char first[32];
    str_copy(first, sizeof first, m->save_exts);
    char *comma = strchr(first, ',');
    if (comma) *comma = 0;
    const char *ext = path_ext(file);
    char base[64];
    /* An extra emulator whose saves can't be shared keeps them apart. */
    if (m->own_slot) snprintf(base, sizeof base, "%s-%s", c->slot, m->profile_id);
    else str_copy(base, sizeof base, c->slot);
    if (!first[0] || str_ieq(ext, first) || str_ieq(path_basename(file), first)) {
        str_copy(buf, n, base);
    } else {
        snprintf(buf, n, "%s-%s", base, ext[0] == '.' ? ext + 1 : ext);
    }
    return buf;
}

/* The slot a game's bundled saves sync in: the console's, or for a core
 * twin whose saves are a kind of their own (profile_map.apart) one of its
 * own, "autosave-mame": RetroArch's MAME zips never meet the arcade entry's
 * .srm saves in one slot. */
static void bundle_slot(const scan_ctx *c, const profile_map *m, char *out, size_t n) {
    if (m->apart) snprintf(out, n, "%s-%s", c->slot, m->emulator);
    else str_copy(out, n, c->slot);
}

/* Whether an emulator's saves can sit among the games in dir: its save folder
 * is dir or inside it, or isn't one plain folder. Fceuxs5's FDS saves are
 * .fds disks like the games, but in a folder of their own. */
static int saves_among_games(const profile_map *m, const char *dir) {
    if (!m->save_dir[0] || strchr(m->save_dir, '{')) return 1;
    const size_t n = strlen(dir);
    return !strncmp(m->save_dir, dir, n) && (m->save_dir[n] == 0 || m->save_dir[n] == '/');
}

static int ignored_rom_file(const char *name, const profile_map *m, const char *dir) {
    if (name[0] == '.') return 1;
    if (ext_in_list(name, IGNORED_EXTS)) return 1;
    if (ext_in_list(name, m->save_exts) && saves_among_games(m, dir)) return 1;
    if (ext_in_list(name, m->state_exts)) return 1;
    return 0;
}

static void add_stem(local_rom *r, const char *stem) {
    if (!stem[0] || r->nstems >= 8) return;
    for (int i = 0; i < r->nstems; i++)
        if (!strcmp(r->stems[i], stem)) return;
    str_copy(r->stems[r->nstems++], sizeof r->stems[0], stem);
}


/* The disc or file of a game that a serial or hash is read from: the game
 * itself, or for a folder its first .cue, .chd, .iso or .bin. */
static int game_file(const local_rom *r, char *out, size_t n) {
    if (!dir_exists(r->path)) {
        str_copy(out, n, r->path);
        return 0;
    }
    static const char *const order[] = {".cue", ".chd", ".iso", ".bin"};
    for (int k = 0; k < 4; k++) {
        DIR *d = opendir(r->path);
        struct dirent *de;
        while (d && (de = readdir(d))) {
            if (de->d_name[0] != '.' && str_ends_with_ci(de->d_name, order[k])) {
                path_join(out, n, r->path, de->d_name);
                closedir(d);
                return 0;
            }
        }
        if (d) closedir(d);
    }
    return -1;
}

static int map_uses(const profile_map *m, const char *var) {
    return strstr(m->save_stems, var) || strstr(m->state_stems, var) || strstr(m->save_name, var) ||
           strstr(m->save_names_by_core, var) ||
           strstr(m->state_name, var) || strstr(m->resume_states, var);
}

/* The template variables a game's file names can use. */
static void name_vars(const local_rom *r, const char *ext, const char *vars[21]) {
    /* An unknown CRC stays a placeholder, so a name made with it names nothing. */
    const char *v[] = {"rom_stem", r->stems[0], "ext", ext ? ext : "", "rom_md5", r->md5, "serial", r->serial,
                       "rom_fnv64", r->fnv64, "rom_fnv64_uc", r->fnv64_uc, "rom_stem_safe", r->safe_stem, "game_id", r->game_id,
                       "crc", r->crc[0] ? r->crc : "{crc}", "duck_card", r->duck_card[0] ? r->duck_card : "{duck_card}",
                       NULL};
    memcpy(vars, v, sizeof v);
}

/* The first of a profile's names ("{serial}_1{ext},{rom_stem}_1{ext}") this
 * game has every value for, or -1. One already in `dir` (when given) comes
 * first: the emulator keeps using the file it has. */
static int first_known_name(const char *tmpls, const char *const vars[21], const char *dir, char *out, size_t n) {
    for (int pass = dir ? 0 : 1; pass < 2; pass++) {
        char list[256], *save = NULL;
        str_copy(list, sizeof list, tmpls);
        for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            str_template(out, n, t, vars);
            if (!out[0] || out[0] == '_' || out[0] == '.' || strchr(out, '{')) continue;
            if (pass == 1) return 0;
            char path[PATH_MAX_LEN], lower[256];
            path_join(path, sizeof path, dir, out);
            if (file_exists(path)) return 0;
            /* or in lower case, as SwanStationPS5 also reads it */
            str_copy(lower, sizeof lower, out);
            for (char *p = lower; *p; p++) *p = (char)tolower((unsigned char)*p);
            path_join(path, sizeof path, dir, lower);
            if (file_exists(path)) {
                str_copy(out, n, lower);
                return 0;
            }
        }
    }
    out[0] = 0;
    return -1;
}

/* DuckStation's card for a game ({duck_card}, src/duckcard.h): by its
 * settings and the database of the DuckStation installed; without one, the
 * card holding the game's saves, else the likeliest name. Only the name is
 * kept, in the game's state entry (duck_card); 1 if that entry changed. */
static int duck_name(local_rom *r, cJSON *e) {
    const profile_map *m = r->map;
    char boot[PATH_MAX_LEN] = "", copies[PATH_MAX_LEN], dirs[PATH_MAX_LEN * 2], stem[256];
    /* The file DuckStation is given: a folder's playlist, else its disc. */
    if (dir_exists(r->path)) {
        DIR *d = opendir(r->path);
        struct dirent *de;
        while (d && (de = readdir(d)) && !boot[0])
            if (de->d_name[0] != '.' && str_ends_with_ci(de->d_name, ".m3u")) path_join(boot, sizeof boot, r->path, de->d_name);
        if (d) closedir(d);
        if (!boot[0] && game_file(r, boot, sizeof boot) != 0) str_copy(boot, sizeof boot, r->path);
    } else {
        str_copy(boot, sizeof boot, r->path);
    }
    if (!r->serial[0] && str_ends_with_ci(boot, ".m3u")) {
        char first[PATH_MAX_LEN];
        if (duck_m3u_first(boot, first, sizeof first) != 0 || gameid_psx(first, r->serial, sizeof r->serial) != 0)
            r->serial[0] = 0;
    }
    path_join(copies, sizeof copies, plat_data_dir(), "duckstation");
    const char *proc = getenv("ROMM_SYNC_PROC");
    duck_probe_running(proc && *proc ? proc : "/proc", copies);
    if (!presets_fill(m->profile_id, "{duckdb}", dirs, sizeof dirs)) dirs[0] = 0;
    const duck_db *db = duck_db_for(dirs, m->root, copies);
    const duck_game g = {boot, r->serial, m->root, m->save_dir};
    int sure = 0;
    const duck_kind k = duck_card_stem(db, &g, 1, stem, sizeof stem, &sure);
    r->duck_off = k == DUCK_PER_GAME ? 0 : (int)k + 1;
    r->duck_card[0] = 0;
    if (k != DUCK_PER_GAME) return 0;
    const char *had = e ? jget_str(e, "duck_card", "") : "";
    if (!sure && !db && had[0] && jget_num(e, "duck_sure", 0) && !strcmp(jget_str(e, "duck_boot", ""), boot)) {
        /* Worked out from the database before, which isn't there now. */
        str_copy(stem, sizeof stem, had);
        sure = 1;
    } else if (!sure) {
        char owned[256];
        const char *serials[] = {r->serial};
        if (duck_card_by_owner(m->save_dir, 1, serials, 1, owned, sizeof owned)) str_copy(stem, sizeof stem, owned);
    }
    str_copy(r->duck_card, sizeof r->duck_card, stem);
    /* On RomM it goes as the other clients name it (sigil: the loaded
     * file's stem, the .m3u's for a playlist), not by DuckStation's titles. */
    char up[256];
    path_stem(up, sizeof up, path_basename(boot));
    snprintf(r->duck_up, sizeof r->duck_up, "%s_1.mcd", up);
    if (!e) return 0;
    if (strcmp(had, stem) != 0)
        LOGI("%s: DuckStation's memory card for it is %s.mcd%s", path_basename(r->path), stem, sure ? "" : " (a guess)");
    const int changed = strcmp(had, stem) != 0 || jget_num(e, "duck_sure", -1) != sure ||
                        strcmp(jget_str(e, "duck_boot", ""), boot) != 0;
    jset_str(e, "duck_card", stem);
    jset_num(e, "duck_sure", sure);
    jset_str(e, "duck_boot", boot);
    return changed;
}

/* A game DuckStation gives no card of its own: none of its saves sync. */
static void duck_rules(local_rom *r) {
    if (!r->duck_off) return;
    r->rules.sync_saves = 0;
    str_copy(r->rules.sync_note, sizeof r->rules.sync_note,
             r->duck_off == DUCK_SHARED + 1
                 ? "DuckStation gives this game the memory card every game shares, not one of its own."
                 : "DuckStation keeps no memory card for this game (its Memory Card setting is off).");
}

/* Works out what the profile's extra names need (cached per file in the
 * state's roms entry, keyed by size and mtime), then adds those names.
 * 1 if the entry changed: a value wasn't cached, or its file changed. */
static int add_derived_stems(local_rom *r, cJSON *e) {
    const profile_map *m = r->map;
    const int nbase = r->nstems; /* the game's own names, before any made from them */
    int changed = 0;
    size_t k = 0;
    for (const char *p = r->stems[0]; *p && k + 1 < sizeof r->safe_stem; p++)
        r->safe_stem[k++] = isalnum((unsigned char)*p) ? *p : '_';
    r->safe_stem[k] = 0;
    char file[PATH_MAX_LEN];
    int need_serial = map_uses(m, "{serial}") || map_uses(m, "{duck_card}"),
        need_fnv = map_uses(m, "{rom_fnv64}") || map_uses(m, "{rom_fnv64_uc}"), need_crc = map_uses(m, "{crc}");
    const int need_n64 = m->n64_split_dir[0] != 0;
    if ((need_serial || need_fnv || need_crc || need_n64) && game_file(r, file, sizeof file) == 0) {
        double size = (double)file_size(file), mtime = (double)file_mtime(file);
        int fresh = e && jget_num(e, "id_size", -1) == size && jget_num(e, "id_mtime", -1) == mtime;
        if (need_serial) {
            if (fresh && cJSON_GetObjectItemCaseSensitive(e, "serial"))
                str_copy(r->serial, sizeof r->serial, jget_str(e, "serial", ""));
            else {
                changed = 1;
                if (gameid_psx(file, r->serial, sizeof r->serial) != 0) r->serial[0] = 0;
            }
        }
        if (need_fnv) {
            if (fresh && cJSON_GetObjectItemCaseSensitive(e, "fnv64"))
                str_copy(r->fnv64, sizeof r->fnv64, jget_str(e, "fnv64", ""));
            else {
                changed = 1;
                if (fnv1a64_file_hex(file, r->fnv64) != 0) r->fnv64[0] = 0;
            }
            for (size_t i = 0; i < sizeof r->fnv64_uc; i++) r->fnv64_uc[i] = (char)toupper((unsigned char)r->fnv64[i]);
        }
        if (need_n64) {
            if (fresh && cJSON_GetObjectItemCaseSensitive(e, "n64_md5"))
                str_copy(r->n64_md5, sizeof r->n64_md5, jget_str(e, "n64_md5", ""));
            else {
                changed = 1;
                if (n64_rom_md5(file, r->n64_md5) != 0) r->n64_md5[0] = 0;
            }
        }
        if (need_crc) {
            uint32_t crc;
            if (fresh && cJSON_GetObjectItemCaseSensitive(e, "crc"))
                str_copy(r->crc, sizeof r->crc, jget_str(e, "crc", ""));
            else {
                changed = 1;
                if (gameid_ps2_crc(file, &crc) == 0) snprintf(r->crc, sizeof r->crc, "%08X", crc);
                else r->crc[0] = 0;
            }
        }
        if (e) {
            jset_num(e, "id_size", size);
            jset_num(e, "id_mtime", mtime);
            if (need_serial) jset_str(e, "serial", r->serial);
            if (need_fnv) jset_str(e, "fnv64", r->fnv64);
            if (need_crc) jset_str(e, "crc", r->crc);
            if (need_n64) jset_str(e, "n64_md5", r->n64_md5);
        }
    }
    if (map_uses(m, "{duck_card}") && duck_name(r, e)) changed = 1;
    const char *vars[21];
    name_vars(r, "", vars);
    for (int pass = 0; pass < 2; pass++) {
        char list[256], *save = NULL;
        str_copy(list, sizeof list, pass ? m->state_stems : m->save_stems);
        for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            char stem[256];
            str_template(stem, sizeof stem, t, vars);
            /* A template whose value is unknown (no serial) names nothing. */
            if (stem[0] && !strchr(stem, '{') && strcmp(stem, "_1") != 0 && stem[0] != '_') add_stem(r, stem);
        }
    }
    /* A game in a folder can be named after any file in it, not just the
     * folder: SwanStationPS5 names a card after the disc or .m3u it boots. */
    for (int s = 1; s < nbase; s++) {
        char list[256], *save = NULL;
        str_copy(list, sizeof list, m->save_stems);
        for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (!strstr(t, "{rom_stem}")) continue;
            vars[1] = r->stems[s]; /* {rom_stem}'s value */
            char stem[256];
            str_template(stem, sizeof stem, t, vars);
            if (stem[0] && !strchr(stem, '{') && stem[0] != '_') add_stem(r, stem);
        }
    }
    vars[1] = r->stems[0];
    /* Names other cores of the emulator give the save ("core=template;..."). */
    char list[256], *save = NULL;
    str_copy(list, sizeof list, m->save_names_by_core);
    for (char *t = strtok_r(list, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(t, '='), stem[256];
        if (!eq) continue;
        str_template(stem, sizeof stem, eq + 1, vars);
        if (stem[0] && !strchr(stem, '{') && stem[0] != '_') add_stem(r, stem);
    }
    return e && changed;
}

static int platform_ids_for_map(const scan_ctx *c, const profile_map *m, int *ids, int max) {
    int n = 0;
    const cJSON *p;
    cJSON_ArrayForEach(p, c->platforms) {
        if (n >= max) break;
        if (profile_map_handles(m, jget_str(p, "slug", NULL), jget_str(p, "fs_slug", NULL)))
            ids[n++] = (int)jget_num(p, "id", 0);
    }
    return n;
}

struct server_rom_match {
    const char *name, *stem;
    cJSON *exact, *by_stem; /* copies of the matching games */
};

/* An exact file name match wins; otherwise the first game with the same stem. */
static int match_server_rom(const cJSON *it, const cJSON *page, int first, void *ctx) {
    struct server_rom_match *m = ctx;
    if (!it) return 0;
    if (str_ieq(jget_str(it, "fs_name", ""), m->name)) {
        m->exact = cJSON_Duplicate(it, 1);
        return 1;
    }
    if (!m->by_stem && str_ieq(jget_str(it, "fs_name_no_ext", ""), m->stem)) m->by_stem = cJSON_Duplicate(it, 1);
    return 0;
}

/* A Switch game's files go straight into the games folder (library.c), so
 * one RomM keeps as a folder, the game with its update say, can't be found
 * by the folder's name. It's found by its file's, among the files of every
 * Switch game RomM has: listed once a sync, and only when a file asks. Each
 * file stands for its game as record_local_rom wants it. */
static void nx_list_file(cJSON *idx, const cJSON *it, const char *file) {
    if (!file[0] || cJSON_GetObjectItemCaseSensitive(idx, file)) return; /* the first game holding it keeps it */
    char stem[256];
    path_stem(stem, sizeof stem, file);
    cJSON *g = cJSON_AddObjectToObject(idx, file);
    cJSON_AddNumberToObject(g, "id", jget_num(it, "id", 0));
    cJSON_AddNumberToObject(g, "platform_id", jget_num(it, "platform_id", 0));
    cJSON_AddStringToObject(g, "name", jget_str(it, "name", ""));
    cJSON_AddStringToObject(g, "path_cover_small", jget_str(it, "path_cover_small", ""));
    cJSON_AddStringToObject(g, "fs_name", file);
    cJSON_AddStringToObject(g, "fs_name_no_ext", stem);
}

static int nx_list_game(const cJSON *it, const cJSON *page, int first, void *ctx) {
    (void)page, (void)first;
    if (!it) return 0;
    const cJSON *files = cJSON_GetObjectItemCaseSensitive(it, "files"), *f;
    if (cJSON_GetArraySize(files) == 0) nx_list_file(ctx, it, jget_str(it, "fs_name", "")); /* a game that's one file */
    cJSON_ArrayForEach(f, files) nx_list_file(ctx, it, path_basename(jget_str(f, "file_name", "")));
    return 0;
}

/* RomM's game holding a Switch file of this name, a copy, or NULL. */
static cJSON *nx_find_file(scan_ctx *c, const char *platforms, const char *name) {
    if (!c->nx_files || strcmp(c->nx_for, platforms) != 0) {
        char path[1024];
        long st = 0;
        cJSON_Delete(c->nx_files);
        c->nx_files = cJSON_CreateObject();
        str_copy(c->nx_for, sizeof c->nx_for, platforms);
        /* RomM 5.4 lists a game's files only when asked. */
        snprintf(path, sizeof path, "/api/roms?with_files=true&with_total=false&with_char_index=false" ROMS_LEAN "%s", platforms);
        if (romm_list(path, 0, 5000, nx_list_game, c->nx_files, &st) < 0) LOGW("could not list RomM's Switch games (HTTP %ld)", st);
        c->nx_failed = st == 0 || st >= 500;
    }
    const cJSON *g = cJSON_GetObjectItemCaseSensitive(c->nx_files, name);
    return g ? cJSON_Duplicate(g, 1) : NULL;
}

/* The RomM game whose file name matches a local file or folder. *asked is
 * 0 when RomM didn't answer: that's no miss, it's asked again next time. */
static cJSON *resolve_rom_on_server(scan_ctx *c, const profile_map *m, const char *name, int is_dir, int *asked) {
    int ids[16];
    int nids = platform_ids_for_map(c, m, ids, 16);
    *asked = 1;
    if (nids == 0) return NULL;
    char stem[256], path[2048], platforms[512] = "";
    if (is_dir)
        str_copy(stem, sizeof stem, name);
    else
        path_stem(stem, sizeof stem, name);
    char *q = url_q(stem);
    int o = snprintf(path, sizeof path, "/api/roms?search_term=%s&with_total=false&with_char_index=false" ROMS_LEAN, q);
    free(q);
    for (int i = 0, k = 0; i < nids; i++)
        k += snprintf(platforms + k, sizeof platforms - (size_t)k, "&platform_ids=%d", ids[i]);
    snprintf(path + o, sizeof path - (size_t)o, "%s", platforms);

    struct server_rom_match match = {name, stem, NULL, NULL};
    long st = 0;
    romm_list(path, 0, 50, match_server_rom, &match, &st);
    *asked = st > 0 && st < 500;
    if (match.exact) {
        cJSON_Delete(match.by_stem);
        return match.exact;
    }
    if (match.by_stem || is_dir || !*asked || !profile_map_handles(m, "switch", NULL)) return match.by_stem;
    cJSON *held = nx_find_file(c, platforms, name);
    *asked = held || !c->nx_failed;
    return held;
}

/* Whether a comma separated list has item. */
static int list_has(const char *list, const char *item) {
    size_t n = strlen(item);
    for (const char *p = list; n && (p = strstr(p, item)); p += n)
        if ((p == list || p[-1] == ',') && (p[n] == ',' || !p[n])) return 1;
    return 0;
}

static void record_local_rom(const char *path, int rom_id, const profile_map *m, const cJSON *srv,
                             const char *md5, const local_rom *r) {
    const char *name = jget_str(srv, "name", ""), *fs_name = jget_str(srv, "fs_name", "");
    cJSON *e = state_entry_ensure("roms", path);
    jset_num(e, "rom_id", rom_id);
    /* For the app's "on this console" row: the cover and the platform. */
    jset_num(e, "platform_id", jget_num(srv, "platform_id", 0));
    jset_str(e, "cover", jget_str(srv, "path_cover_small", ""));
    jset_str(e, "profile", m->profile_id);
    jset_str(e, "platform_dir", m->platform_dir);
    jset_str(e, "name", name);
    jset_str(e, "fs_name", fs_name);
    if (md5 && md5[0]) jset_str(e, "md5", md5);
    /* Found again after RomM let its game go (forget_gone): the update and
     * DLC that came with that one come with this one, and go with it. */
    const int was = (int)jget_num(e, "gone_id", 0);
    cJSON *x;
    if (was > 0 && was != rom_id)
        cJSON_ArrayForEach(x, state_section("roms")) if ((int)jget_num(x, "with", 0) == was) jset_num(x, "with", rom_id);
    cJSON_DeleteItemFromObjectCaseSensitive(e, "gone_id");
    cJSON *stems = cJSON_CreateArray();
    for (int i = 0; i < r->nstems; i++) cJSON_AddItemToArray(stems, cJSON_CreateString(r->stems[i]));
    if (cJSON_GetObjectItemCaseSensitive(e, "stems"))
        cJSON_ReplaceItemInObjectCaseSensitive(e, "stems", stems);
    else
        cJSON_AddItemToObject(e, "stems", stems);
    cJSON_DeleteItemFromObjectCaseSensitive(e, "miss_at");
    cJSON_DeleteItemFromObjectCaseSensitive(e, "miss_dirs");
}

/* Renames files in dir (and its folders one level down, RetroArch's per-core
 * ones) named "<old>.<ext>" to "<new>.<ext>", unless that's taken. */
static void rename_by_stem(const char *dir, const char *old_stem, const char *new_stem, int depth) {
    DIR *d = opendir(dir);
    struct dirent *de;
    size_t ol = strlen(old_stem);
    while (d && (de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        char from[PATH_MAX_LEN], to[PATH_MAX_LEN + 256];
        path_join(from, sizeof from, dir, de->d_name);
        if (dir_exists(from)) {
            if (depth == 0) rename_by_stem(from, old_stem, new_stem, 1);
            continue;
        }
        if (strncmp(de->d_name, old_stem, ol) != 0 || de->d_name[ol] != '.') continue;
        snprintf(to, sizeof to, "%s/%s%s", dir, new_stem, de->d_name + ol);
        if (file_exists(to) || rename(from, to) != 0) continue;
        LOGI("renamed %s -> %s", from, to);
        state_lock();
        static const char *const sections[] = {"saves", "states"};
        for (int i = 0; i < 2; i++) {
            cJSON *sec = state_section(sections[i]), *e = cJSON_DetachItemFromObjectCaseSensitive(sec, from);
            if (e) cJSON_AddItemToObject(sec, to, e);
        }
        state_unlock();
    }
    if (d) closedir(d);
}

/* Version 1.1.1 downloaded a game RomM keeps as a folder holding one file as
 * a single file named after the folder, with no extension, which emulators
 * don't list. It becomes that folder with the file inside under its own
 * name, as downloads do now; its saves and states take the file's name, which
 * is what the emulator looks for. Returns 1 when it moved the game. */
static int fix_bare_rom(const profile_map *m, const char *path, int rom_id) {
    char api[64];
    long st = 0;
    snprintf(api, sizeof api, "/api/roms/%d", rom_id);
    cJSON *rom = romm_call("GET", api, NULL, &st);
    const cJSON *files = cJSON_GetObjectItemCaseSensitive(rom, "files");
    const char *fn = path_basename(jget_str(cJSON_GetArrayItem(files, 0), "file_name", ""));
    int done = 0;
    if (st == 200 && cJSON_GetArraySize(files) == 1 && path_ext(fn)[0] && name_is_plain(fn) &&
        !strcmp(jget_str(rom, "fs_name", ""), path_basename(path))) {
        char tmp[PATH_MAX_LEN + 8], inside[PATH_MAX_LEN + 256];
        snprintf(tmp, sizeof tmp, "%s.moving", path);
        snprintf(inside, sizeof inside, "%s/%s", path, fn);
        if (rename(path, tmp) == 0) {
            if (mkdir_p(path) == 0 && rename(tmp, inside) == 0) {
                char old_stem[256], new_stem[256];
                str_copy(old_stem, sizeof old_stem, path_basename(path));
                path_stem(new_stem, sizeof new_stem, fn);
                LOGI("moved %s into %s, so the emulator lists it", path, inside);
                state_lock();
                cJSON *e = state_entry("roms", path);
                if (e) {
                    cJSON_DeleteItemFromObjectCaseSensitive(e, "stems");
                    cJSON *stems = cJSON_AddArrayToObject(e, "stems");
                    cJSON_AddItemToArray(stems, cJSON_CreateString(old_stem));
                    cJSON_AddItemToArray(stems, cJSON_CreateString(new_stem));
                }
                state_unlock();
                if (strcmp(old_stem, new_stem) != 0) {
                    rename_by_stem(m->save_dir, old_stem, new_stem, 0);
                    if (strcmp(m->state_dir, m->save_dir) != 0) rename_by_stem(m->state_dir, old_stem, new_stem, 0);
                }
                done = 1;
            } else {
                rmdir(path);
                rename(tmp, path); /* put it back as it was */
            }
        }
    }
    cJSON_Delete(rom);
    return done;
}

/* The [title id] a Switch file's name carries, as it is; 0 for none. */
static uint64_t nx_name_title(const char *path) {
    const char *name = path_basename(path);
    for (const char *b = strchr(name, '['); b; b = strchr(b + 1, '['))
        if (strspn(b + 1, "0123456789abcdefABCDEF") == 16 && b[17] == ']') return strtoull(b + 1, NULL, 16);
    return 0;
}

/* What a record says its Switch file is: the name's title id, else the one
 * read from inside it ("title_id"). Under state_lock. */
static uint64_t nx_record_title(const cJSON *e) {
    const uint64_t named = nx_name_title(e->string);
    return named ? named : strtoull(jget_str(e, "title_id", "0"), NULL, 16);
}

static int nx_is_addon(uint64_t id) {
    const switchid_kind k = switchid_kind_of(id);
    return k == SWITCHID_UPDATE || k == SWITCHID_DLC;
}

/* prod.keys' header_key, from the emulator's keys folder: where RomM's keys
 * go, and where the user's own already are, or the emulator wouldn't run a
 * thing. keys gets where it looked. 1 when there's one. */
static int nx_header_key(const profile_map *m, unsigned char key[32], char *keys, size_t n) {
    return firmware_find(m, "prod.keys", keys, n) == 0 && switchid_header_key(keys, key) == 0;
}

uint64_t sync_nx_title(const profile_map *m, const char *path, int fresh) {
    uint64_t id = nx_name_title(path);
    if (id) return id;
    if (!fresh) {
        state_lock();
        const cJSON *e = state_entry("roms", path);
        id = e ? strtoull(jget_str(e, "title_id", "0"), NULL, 16) : 0;
        state_unlock();
        if (id) return id;
    }
    char keys[PATH_MAX_LEN];
    unsigned char key[32];
    const int have = nx_header_key(m, key, keys, sizeof keys);
    if (switchid_title(path, have ? key : NULL, &id) != 0) return 0;
    char hex[20];
    snprintf(hex, sizeof hex, "%016llX", (unsigned long long)id);
    state_lock();
    cJSON *e = state_entry("roms", path);
    if (e) jset_str(e, "title_id", hex); /* headers don't change: read once */
    state_unlock();
    return id;
}

/* A Switch game's update or DLC, in a games folder it shares with games
 * (the update_dir default): by the title id in its name (an update's ends in
 * 800, a DLC's is past the game's 1000), as the download that brought it
 * said ("with"), or, the name saying nothing ("Some Game v3.0.3.nsp"), by
 * what's inside. Not a game: its saves are its game's, and going up again
 * under its own RomM id is a second copy nobody asked for. Inside saying
 * nothing either (no prod.keys), it's a game, as it always was. */
static int nx_addon(const profile_map *m, const char *path) {
    if (!profile_map_handles(m, "switch", NULL)) return 0;
    const uint64_t named = nx_name_title(path);
    if (nx_is_addon(named)) return 1;
    state_lock();
    const cJSON *e = state_entry("roms", path);
    const int with = e && jget_num(e, "with", 0) > 0;
    state_unlock();
    if (with || named) return with;
    return nx_is_addon(sync_nx_title(m, path, 0));
}

static void rom_slot_put(int *slots, int cap, const scan_ctx *c, int idx) {
    size_t i = str_hash(c->roms[idx].path) & (size_t)(cap - 1);
    while (slots[i] >= 0) i = (i + 1) & (size_t)(cap - 1);
    slots[i] = idx;
}

/* roms[idx] into the hash the duplicate check reads; 0, or -1 out of memory. */
static int rom_slot_add(scan_ctx *c, int idx) {
    if (2 * (idx + 1) > c->rom_slots_cap) {
        int cap = c->rom_slots_cap ? c->rom_slots_cap : 256;
        while (2 * (idx + 1) > cap) cap *= 2;
        int *slots = malloc(sizeof *slots * (size_t)cap);
        if (!slots) return -1;
        memset(slots, 0xff, sizeof *slots * (size_t)cap);
        for (int k = 0; k < idx; k++) rom_slot_put(slots, cap, c, k);
        free(c->rom_slots);
        c->rom_slots = slots;
        c->rom_slots_cap = cap;
    }
    rom_slot_put(c->rom_slots, c->rom_slots_cap, c, idx);
    return 0;
}

/* The game is in roms already for this emulator. */
static int rom_seen(const scan_ctx *c, const char *path, const profile_map *m) {
    if (!c->rom_slots) { /* (no memory for the hash) */
        for (int i = 0; i < c->nroms; i++)
            if (!strcmp(c->roms[i].path, path) && !strcmp(c->roms[i].map->profile_id, m->profile_id) &&
                !strcmp(c->roms[i].map->emulator, m->emulator) && c->roms[i].map->apart == m->apart)
                return 1;
        return 0;
    }
    for (size_t i = str_hash(path) & (size_t)(c->rom_slots_cap - 1); c->rom_slots[i] >= 0;
         i = (i + 1) & (size_t)(c->rom_slots_cap - 1)) {
        const local_rom *r = &c->roms[c->rom_slots[i]];
        if (!strcmp(r->path, path) && !strcmp(r->map->profile_id, m->profile_id) &&
            !strcmp(r->map->emulator, m->emulator) && r->map->apart == m->apart) /* (a core twin has its own) */
            return 1;
    }
    return 0;
}

static void scan_games_in(scan_ctx *c, const profile_map *m, const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    time_t now = time(NULL);
    /* Every game's record, by a hash: looked up one by one, cJSON walks the
     * whole section each time, and with a big library the scan went quadratic. */
    state_index *recs = state_index_new("roms");
    /* Records with new derived names are saved once, after the folder: saving
     * writes the whole state, and a save per game made a scan of a few hundred
     * PS1 games take minutes on a PS5 with a big library. */
    int changed = 0;
    while ((de = readdir(d))) {
        if (ignored_rom_file(de->d_name, m, dir)) continue;
        char path[PATH_MAX_LEN];
        path_join(path, sizeof path, dir, de->d_name);
        int is_dir = dir_exists(path);
        if (!is_dir && !file_exists(path)) continue;
        if (nx_addon(m, path)) continue;

        /* Several platforms of one emulator can share a folder. Other
         * emulators playing the same folder (an extra with a mount, or one
         * set to the main one's games) each have the game, for their saves. */
        if (rom_seen(c, path, m)) continue;

        local_rom r;
        memset(&r, 0, sizeof r);
        str_copy(r.path, sizeof r.path, path);
        r.map = m;
        char stem[256];
        if (is_dir) {
            add_stem(&r, de->d_name);
            DIR *sd = opendir(path);
            struct dirent *se;
            char only[256] = "";
            int files = 0;
            while (sd && (se = readdir(sd))) {
                if (se->d_name[0] == '.') continue;
                path_stem(stem, sizeof stem, se->d_name);
                if (ext_in_list(se->d_name, ".cue,.m3u,.gdi,.chd,.ccd,.iso,.pbp")) add_stem(&r, stem);
                if (files++ == 0) str_copy(only, sizeof only, stem);
            }
            if (sd) closedir(sd);
            /* One file in the folder (RomM keeps some single-file games so):
             * emulators name its saves after that file. */
            if (files == 1) {
                /* The emulator names saves after the file inside, so new
                 * saves take its name (the folder's still matches old ones). */
                add_stem(&r, only);
                for (int k = 1; k < r.nstems; k++)
                    if (!strcmp(r.stems[k], only)) {
                        char first[sizeof r.stems[0]];
                        str_copy(first, sizeof first, r.stems[0]);
                        str_copy(r.stems[0], sizeof r.stems[0], only);
                        str_copy(r.stems[k], sizeof r.stems[k], first);
                    }
            }
        } else {
            path_stem(stem, sizeof stem, de->d_name);
            add_stem(&r, stem);
        }

        state_lock();
        cJSON *e = recs ? state_index_get(recs, path) : state_entry("roms", path);
        int rom_id = e ? (int)jget_num(e, "rom_id", 0) : 0;
        time_t miss_at = e ? (time_t)jget_num(e, "miss_at", 0) : 0;
        /* A folder that holds several of the emulator's systems (Porpoise:
         * GameCube and Wii): a game is the system's it matched for, and a
         * miss for one system doesn't stop the others asking. */
        const char *was_dir = e ? jget_str(e, "platform_dir", "") : "";
        const int other_system = e && rom_id && was_dir[0] && !strcmp(jget_str(e, "profile", ""), m->profile_id) &&
                                 strcmp(was_dir, m->platform_dir) != 0;
        if (miss_at && !list_has(jget_str(e, "miss_dirs", ""), m->platform_dir)) miss_at = 0;
        if (other_system) {
            state_unlock();
            continue;
        }
        /* Seen under this emulator now (an older version named its profile otherwise). */
        if (e && rom_id && strcmp(jget_str(e, "profile", ""), m->profile_id) != 0) {
            int stale = 1; /* no profile has that name now */
            for (int k = 0; k < c->nmaps && stale; k++) stale = strcmp(c->maps[k].profile_id, jget_str(e, "profile", "")) != 0;
            /* In a folder shared by systems, the system it was recorded for takes it. */
            int theirs = 0;
            for (int k = 0; k < c->nmaps && stale && was_dir[0] && strcmp(was_dir, m->platform_dir) != 0; k++)
                theirs |= !strcmp(c->maps[k].profile_id, m->profile_id) && !strcmp(c->maps[k].platform_dir, was_dir);
            if (theirs) {
                state_unlock();
                continue;
            }
            if (stale) {
                jset_str(e, "profile", m->profile_id);
                jset_str(e, "platform_dir", m->platform_dir);
            }
        }
        if (e) {
            const cJSON *s;
            cJSON_ArrayForEach(s, cJSON_GetObjectItemCaseSensitive(e, "stems"))
                if (cJSON_IsString(s)) add_stem(&r, s->valuestring);
            str_copy(r.md5, sizeof r.md5, jget_str(e, "md5", ""));
        }
        state_unlock();

        /* Ask RomM about new files. Misses are retried after a day. */
        if (!rom_id && (!miss_at || now - miss_at > 86400)) {
            int asked;
            cJSON *srv = resolve_rom_on_server(c, m, de->d_name, is_dir, &asked);
            state_lock();
            if (srv) {
                rom_id = (int)jget_num(srv, "id", 0);
                add_stem(&r, jget_str(srv, "fs_name_no_ext", ""));
                str_copy(r.md5, sizeof r.md5, jget_str(srv, "md5_hash", ""));
                record_local_rom(path, rom_id, m, srv, r.md5, &r);
                LOGI("matched %s -> RomM rom %d", path, rom_id);
            } else if (asked) {
                cJSON *ne = state_entry_ensure("roms", path);
                char dirs[256];
                const char *had = jget_str(ne, "miss_dirs", "");
                if (list_has(had, m->platform_dir)) str_copy(dirs, sizeof dirs, had);
                else snprintf(dirs, sizeof dirs, "%s%s%s", had, had[0] ? "," : "", m->platform_dir);
                jset_num(ne, "rom_id", 0);
                jset_num(ne, "miss_at", (double)now);
                jset_str(ne, "miss_dirs", dirs);
                jset_str(ne, "profile", m->profile_id);
            }
            state_unlock();
            cJSON_Delete(srv);
        }
        if (!rom_id) {
            state_lock();
            cJSON_AddItemToArray(g_unmatched, cJSON_CreateString(path));
            state_unlock();
            continue;
        }
        if (!is_dir && !path_ext(de->d_name)[0] && fix_bare_rom(m, path, rom_id)) {
            char fixed[PATH_MAX_LEN];
            str_copy(fixed, sizeof fixed, path); /* the folder, now */
            DIR *sd = opendir(fixed);
            struct dirent *se;
            while (sd && (se = readdir(sd)))
                if (se->d_name[0] != '.') {
                    path_stem(stem, sizeof stem, se->d_name);
                    add_stem(&r, stem);
                }
            if (sd) closedir(sd);
        }
        r.rom_id = rom_id;
        if (map_uses(m, "{game_id}") && rom_game_id(&r, r.game_id, sizeof r.game_id) != 0) r.game_id[0] = 0;
        if (m->save_stems[0] || m->state_stems[0] || map_uses(m, "{rom_stem_safe}") || m->n64_split_dir[0]) {
            state_lock();
            changed |= add_derived_stems(&r, recs ? state_index_get(recs, path) : state_entry("roms", path));
            state_unlock();
        }
        profile_rules_for(m, path, &r.rules);
        duck_rules(&r);
        if (c->nroms == c->caproms) {
            const int want = c->caproms ? c->caproms * 2 : 64;
            local_rom *grown = realloc(c->roms, sizeof *c->roms * (size_t)want);
            if (!grown) {
                LOGE("no memory for more games in %s: %s is left out of this sync", dir, de->d_name);
                continue;
            }
            c->roms = grown;
            c->caproms = want;
        }
        c->roms[c->nroms++] = r;
        if (rom_slot_add(c, c->nroms - 1) != 0) { /* the duplicate check goes the slow way */
            free(c->rom_slots);
            c->rom_slots = NULL;
            c->rom_slots_cap = 0;
        }
    }
    closedir(d);
    state_index_free(recs);
    if (changed) {
        state_lock();
        state_save();
        state_unlock();
    }
}

/* The emulator's games: rom_dir's, and those in folders it still plays from
 * but no longer gets games in (old_rom_dirs). Those stay put, saves and all. */
static void scan_rom_dir(scan_ctx *c, const profile_map *m) {
    char list[sizeof m->old_rom_dirs], *save = NULL;
    scan_games_in(c, m, m->rom_dir);
    str_copy(list, sizeof list, m->old_rom_dirs);
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save))
        if (strcmp(t, m->rom_dir) != 0) scan_games_in(c, m, t);
}


/* The folder the emulator reads this game's saves (or states) from. Returns 0
 * when saves are sorted by core and the core name isn't known. */
static int expected_dir(const local_rom *r, int states, char *out, size_t n) {
    const rom_rules *ru = &r->rules;
    /* A folder per game, by its id (Porpoise's states/GAFE01) or its file's
     * name (Seedee5's nvram/<game>/cdimono1). */
    const char *at = strstr(states ? ru->state_dir : ru->save_dir, "{game_id}");
    if (at) {
        char id[GAME_ID_MAX];
        if (rom_game_id(r, id, sizeof id) != 0) return 0;
        const char *dir = states ? ru->state_dir : ru->save_dir;
        snprintf(out, n, "%.*s%s%s", (int)(at - dir), dir, id, at + 9);
        return 1;
    }
    const char *dir = states ? ru->state_dir : ru->save_dir, *stem = strstr(dir, "{rom_stem}");
    if (stem) {
        snprintf(out, n, "%.*s%s%s", (int)(stem - dir), dir, r->stems[0], stem + 10);
        return 1;
    }
    char content_dir[PATH_MAX_LEN];
    str_copy(content_dir, sizeof content_dir, r->path);
    if (!dir_exists(r->path)) { /* multi-file games are folders themselves */
        char *slash = strrchr(content_dir, '/');
        if (slash) *slash = 0;
    }
    if (ru->in_content[states]) {
        str_copy(out, n, content_dir);
        return 1;
    }
    char tmp[PATH_MAX_LEN];
    str_copy(out, n, states ? ru->state_dir : ru->save_dir);
    if (ru->by_content[states]) {
        path_join(tmp, sizeof tmp, out, path_basename(content_dir));
        str_copy(out, n, tmp);
    }
    if (ru->by_core[states]) {
        if (!r->map->core_name[0]) return 0;
        path_join(tmp, sizeof tmp, out, r->map->core_name);
        str_copy(out, n, tmp);
    }
    return 1;
}

static void base_dir(const local_rom *r, int states, char *out, size_t n);

/* The path is the folder or in it. */
static int path_within(const char *path, const char *folder) {
    size_t l = strlen(folder);
    while (l > 1 && folder[l - 1] == '/') l--;
    return l && !strncmp(path, folder, l) && (path[l] == 0 || path[l] == '/');
}

/* The emulators a folder of saves is in: the ones whose root, save or state
 * folder is the deepest holding it (several when they share it). A file
 * there is a stray of theirs or nobody's, never one to move over into
 * another emulator's folder (a 1.3.0 user lost SwanStationPS5's card to a
 * PSXS5 that wasn't even installed). */
typedef struct {
    char ids[8][32];
    int n;
    size_t depth;
} folder_owners;

static void owner_if_deeper(folder_owners *o, const char *folder, const char *dir, const char *id) {
    size_t l = strlen(folder);
    while (l > 1 && folder[l - 1] == '/') l--;
    if (!path_within(dir, folder) || l < o->depth) return;
    if (l > o->depth) {
        o->n = 0;
        o->depth = l;
    }
    for (int i = 0; i < o->n; i++)
        if (!strcmp(o->ids[i], id)) return;
    if (o->n < (int)(sizeof o->ids / sizeof o->ids[0])) str_copy(o->ids[o->n++], sizeof o->ids[0], id);
}

static void folder_owners_of(const scan_ctx *c, const char *dir, folder_owners *o) {
    memset(o, 0, sizeof *o);
    char base[PATH_MAX_LEN];
    for (int i = 0; i < c->nmaps; i++) owner_if_deeper(o, c->maps[i].root, dir, c->maps[i].profile_id);
    for (int i = 0; i < c->nroms; i++)
        for (int states = 0; states < 2; states++) {
            base_dir(&c->roms[i], states, base, sizeof base);
            owner_if_deeper(o, base, dir, c->roms[i].map->profile_id);
        }
}

static int folder_owned_by(const folder_owners *o, const char *id) {
    for (int i = 0; i < o->n; i++)
        if (!strcmp(o->ids[i], id)) return 1;
    return 0;
}

/* The game a save belongs to, by name: "Game" owns "Game.srm", "Game.1a2b.sav"
 * and "Game.state3". *active is 0 when the file isn't where the emulator reads it.
 * With owners, only the games of the emulators whose folder it's in. */
static const local_rom *match_rom(const scan_ctx *c, const char *file_dir, const char *file_name,
                                  int states, int *active, const folder_owners *owners) {
    const local_rom *best = NULL, *best_active = NULL;
    size_t best_len = 0, best_active_len = 0;
    for (int i = 0; i < c->nroms; i++) {
        const local_rom *r = &c->roms[i];
        if (!r->rules.sync_saves || (states && !r->map->sync_states) || (!states && r->map->save_layout[0])) continue;
        if (owners && !folder_owned_by(owners, r->map->profile_id)) continue;
        if (!ext_in_list(file_name, states ? r->map->state_exts : r->map->save_exts)) continue;
        const char *dir = states ? r->rules.state_dir : r->rules.save_dir;
        if (strstr(dir, "{game_id}") || strstr(dir, "{rom_stem}")) {
            char exp[PATH_MAX_LEN];
            if (expected_dir(r, states, exp, sizeof exp) && !strcmp(exp, file_dir)) {
                *active = 1;
                return r;
            }
            continue;
        }
        for (int s = 0; s < r->nstems; s++) {
            size_t l = strlen(r->stems[s]);
            /* In any case: SwanStationPS5 takes "slus-01272_1.mcd" for SLUS-01272. */
            if (strncasecmp(file_name, r->stems[s], l) != 0 || file_name[l] != '.') continue;
            char exp[PATH_MAX_LEN];
            int known = expected_dir(r, states, exp, sizeof exp);
            /* Unknown core folder: accept it anywhere below the base folder. */
            int here = known && !strcmp(exp, file_dir);
            if (!known) {
                base_dir(r, states, exp, sizeof exp);
                here = path_within(file_dir, exp);
            }
            if (here && l > best_active_len) {
                best_active = r;
                best_active_len = l;
            }
            if (l > best_len) {
                best = r;
                best_len = l;
            }
        }
    }
    *active = best_active != NULL;
    return best_active ? best_active : best;
}

static void add_file(local_file **arr, int *n, int *cap, const local_file *f) {
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 64;
        *arr = realloc(*arr, sizeof **arr * (size_t)*cap);
    }
    (*arr)[(*n)++] = *f;
}

/* DeSmuME's .dsv: the DS cartridge save, then 122 bytes of its own: the snip
 * line below, six numbers (size, padded size, save type, address size,
 * memory size, version) and the cookie. Everyone else (melonDS, PS5-ECAM,
 * RomM's player) keeps the save alone, so the save is what's compared, sent
 * and shared, and the footer is DeSmuME's business. */
#define DSV_SNIP "|<--Snip above here to create a raw sav by excluding this DeSmuME savedata footer:"
#define DSV_COOKIE "|-DESMUME SAVE-|"
#define DSV_FOOTER (sizeof DSV_SNIP - 1 + 24 + sizeof DSV_COOKIE - 1)

static size_t dsv_save_len(const char *b, size_t n) {
    if (n < DSV_FOOTER || memcmp(b + n - (sizeof DSV_COOKIE - 1), DSV_COOKIE, sizeof DSV_COOKIE - 1) != 0) return n;
    return n - DSV_FOOTER;
}

/* A save's hash: a .dsv's without its footer. */
static int save_md5(const char *path, char out[33]) {
    char tail[sizeof DSV_COOKIE - 1];
    const int64_t n = file_size(path);
    FILE *fp = n >= (int64_t)DSV_FOOTER ? fopen(path, "rb") : NULL;
    const int dsv = fp && fseek(fp, -(long)sizeof tail, SEEK_END) == 0 && fread(tail, 1, sizeof tail, fp) == sizeof tail &&
                    !memcmp(tail, DSV_COOKIE, sizeof tail);
    if (fp) fclose(fp);
    if (!dsv) return md5_file_hex(path, out);
    size_t len = 0;
    char *b = read_file(path, &len);
    if (!b) return -1;
    md5_hex(b, dsv_save_len(b, len), out);
    free(b);
    return 0;
}

/* DeSmuME's type for a save of n bytes (its save_types table), and how many
 * address bytes the chip takes. */
static void dsv_type(size_t n, uint32_t *type, uint32_t *addr) {
    static const uint32_t sizes[] = {0, 512, 8192, 65536, 32768, 262144, 524288, 1048576, 2097152, 4194304,
                                     8388608, 16777216, 33554432, 67108864};
    *type = 0;
    for (uint32_t i = 1; i < sizeof sizes / sizeof *sizes; i++)
        if (sizes[i] == n) *type = i;
    *addr = n <= 512 ? 1 : n <= 65536 ? 2 : 3;
}

/* Fceuxs5 keeps a Famicom Disk System game's save as the whole disk, played
 * instead of the game's own: a save another emulator made (a .sav of the
 * changes) would be a broken disk there. Only a disk image goes in: 65500
 * bytes a side, each starting with its "*NINTENDO-HVC*" block, after an
 * optional 16-byte "FDS" header. */
static int fds_disk_ok(const char *path, const char *dest) {
    size_t len = 0;
    unsigned char *b = (unsigned char *)read_file(path, &len);
    size_t at = b && len >= 16 && !memcmp(b, "FDS\x1a", 4) ? 16 : 0;
    int ok = b && len > at && (len - at) % 65500 == 0;
    for (size_t side = at; ok && side < len; side += 65500) ok = b[side] == 0x01 && !memcmp(b + side + 1, "*NINTENDO-HVC*", 14);
    if (b && !ok) LOGW("RomM's save for %s isn't a Famicom Disk System disk: not using it", dest ? path_basename(dest) : "a disk game");
    free(b);
    return ok;
}

/* A save made ready for an emulator keeping it in format: footer off (one
 * DeSmuME sent), and DeSmuME's put on for "nds-dsv": the one dest has when
 * the size matches, else one made for the size. In place; 0 when done or
 * nothing needed doing. */
static int fit_save(const char *format, const char *path, const char *dest) {
    if (!strcmp(format, "fds-disk")) return fds_disk_ok(path, dest) ? 0 : -1;
    if (strcmp(profiles_save_family(format), "nds-raw") != 0) return 0;
    size_t len = 0;
    char *b = read_file(path, &len);
    if (!b) return -1;
    const size_t save = dsv_save_len(b, len);
    if (strcmp(format, "nds-dsv") != 0) {
        const int rc = save == len ? 0 : write_file_atomic(path, b, save);
        free(b);
        return rc;
    }
    char footer[DSV_FOOTER];
    size_t had = 0;
    char *old = dest ? read_file(dest, &had) : NULL;
    if (old && dsv_save_len(old, had) == save && had == save + DSV_FOOTER) {
        memcpy(footer, old + save, DSV_FOOTER);
    } else {
        unsigned char nums[24];
        uint32_t type, addr;
        dsv_type(save, &type, &addr);
        const uint32_t v[6] = {(uint32_t)save, (uint32_t)save, type, addr, (uint32_t)save, 0};
        for (int i = 0; i < 6; i++)
            for (int k = 0; k < 4; k++) nums[i * 4 + k] = (unsigned char)(v[i] >> (8 * k));
        memcpy(footer, DSV_SNIP, sizeof DSV_SNIP - 1);
        memcpy(footer + sizeof DSV_SNIP - 1, nums, sizeof nums);
        memcpy(footer + sizeof DSV_SNIP - 1 + sizeof nums, DSV_COOKIE, sizeof DSV_COOKIE - 1);
    }
    free(old);
    char *out = malloc(save + DSV_FOOTER);
    int rc = -1;
    if (out) {
        memcpy(out, b, save);
        memcpy(out + save, footer, DSV_FOOTER);
        rc = write_file_atomic(path, out, save + DSV_FOOTER);
    }
    free(out);
    free(b);
    return rc;
}

/* Reuse the recorded hash only if the file is untouched, down to the
 * nanosecond. Seconds weren't good enough: SRAM saves never change size, and
 * emulators are happy to rewrite them twice in the same second. */
static void hash_cached(const char *section, local_file *f) {
    char ns[24];
    snprintf(ns, sizeof ns, "%lld", (long long)f->mtime_ns);
    state_lock();
    cJSON *e = state_entry(section, f->path);
    if (e && !strcmp(jget_str(e, "mtime_ns", ""), ns) && (int64_t)jget_num(e, "size", -1) == f->size)
        str_copy(f->hash, sizeof f->hash, jget_str(e, "hash", ""));
    state_unlock();
    if (!f->hash[0]) save_md5(f->path, f->hash);
}

static int already_seen(const scan_ctx *c, const char *path) {
    for (int i = 0; i < c->nsaves; i++)
        if (!strcmp(c->saves[i].path, path)) return 1;
    for (int i = 0; i < c->nstates; i++)
        if (!strcmp(c->states[i].path, path)) return 1;
    const cJSON *e;
    cJSON_ArrayForEach(e, g_strays)
        if (!strcmp(jget_str(e, "path", ""), path)) return 1;
    return 0;
}

static void add_stray(const local_rom *r, const char *path, int states) {
    char exp_dir[PATH_MAX_LEN], exp[PATH_MAX_LEN];
    expected_dir(r, states, exp_dir, sizeof exp_dir);
    path_join(exp, sizeof exp, exp_dir, path_basename(path));
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "path", path);
    cJSON_AddStringToObject(o, "expected_path", exp);
    cJSON_AddBoolToObject(o, "expected_exists", file_exists(exp));
    cJSON_AddBoolToObject(o, "state", states);
    cJSON_AddNumberToObject(o, "rom_id", r->rom_id);
    cJSON_AddStringToObject(o, "emulator", r->map->profile_name);
    state_lock();
    cJSON *e = state_entry("roms", r->path);
    cJSON_AddStringToObject(o, "rom_name", e ? jget_str(e, "name", "") : "");
    cJSON_AddItemToArray(g_strays, o);
    state_unlock();
}

/* Saves on a PS1 memory card (directory frames starting one), or -1 when
 * it isn't one. */
static int psx_card_saves(const profile_map *m, const char *path) {
    if (strcmp(m->save_format, "psx-card") != 0) return -1;
    unsigned char dir[16 * 128];
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    size_t n = fread(dir, 1, sizeof dir, fp);
    fclose(fp);
    if (n < sizeof dir || dir[0] != 'M' || dir[1] != 'C') return -1;
    int used = 0;
    for (int i = 1; i < 16; i++) used += dir[i * 128] == 0x51;
    return used;
}

static void scan_file_dir(scan_ctx *c, const char *dir, int depth, int states) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    folder_owners owners;
    int owners_known = 0;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        char path[PATH_MAX_LEN];
        path_join(path, sizeof path, dir, de->d_name);
        if (dir_exists(path)) {
            /* Sorted layouts go two levels deep. */
            if (depth < 2) scan_file_dir(c, path, depth + 1, states);
            continue;
        }
        if (str_ends_with_ci(de->d_name, ".tmp") || str_ends_with_ci(de->d_name, ".part")) continue;
        if (already_seen(c, path)) continue;
        int active = 0;
        const local_rom *r = match_rom(c, dir, de->d_name, states, &active, NULL);
        if (!r) continue;
        if (!active) {
            /* Possibly an old copy: reported, as a game's of the emulator
             * whose folder it's in (never another's), and left alone. */
            if (!owners_known) folder_owners_of(c, dir, &owners);
            owners_known = 1;
            r = match_rom(c, dir, de->d_name, states, &active, &owners);
            if (r) add_stray(r, path, states);
            continue;
        }

        local_file f;
        memset(&f, 0, sizeof f);
        str_copy(f.path, sizeof f.path, path);
        f.rom_id = r->rom_id;
        f.map = r->map;
        f.rom = r;
        f.mtime = file_mtime(path);
        f.mtime_ns = file_mtime_ns(path);
        f.size = file_size(path);
        if (!states) {
            slot_for(c, r->map, de->d_name, f.slot, sizeof f.slot);
            /* One file per game and slot; the newest wins. */
            int replaced = 0;
            for (int i = 0; i < c->nsaves; i++) {
                local_file *o = &c->saves[i];
                if (o->rom_id == f.rom_id && !strcmp(o->slot, f.slot)) {
                    /* Said once per pair while running, not at every sync. */
                    static cJSON *told;
                    char key[2 * PATH_MAX_LEN + 8];
                    snprintf(key, sizeof key, "%s|%s", o->path, f.path);
                    state_lock();
                    if (!told) told = cJSON_CreateObject();
                    const int first = !cJSON_GetObjectItemCaseSensitive(told, key);
                    if (first) cJSON_AddTrueToObject(told, key);
                    state_unlock();
                    if (first)
                        LOGW("two local saves for rom %d slot %s: %s, %s (using newest)", f.rom_id, f.slot, o->path, f.path);
                    /* A blank card (an emulator made a fresh one under another
                     * name) never beats one with saves on it. */
                    int fo = psx_card_saves(r->map, f.path), oo = psx_card_saves(r->map, o->path);
                    /* Same second (a save shared from the other emulator gets the
                     * time of the one it came from): the one already tracked stays,
                     * or a fresh one reads as a conflict. Neither tracked, the
                     * nanoseconds decide, since utimes left the copy whole seconds.
                     * Anything but readdir order, which differs by filesystem. */
                    int newer = f.mtime > o->mtime;
                    if (f.mtime == o->mtime) {
                        state_lock();
                        const int ft = cJSON_GetObjectItemCaseSensitive(state_section("saves"), f.path) != NULL,
                                  ot = cJSON_GetObjectItemCaseSensitive(state_section("saves"), o->path) != NULL;
                        state_unlock();
                        newer = ft != ot ? ft : f.mtime_ns > o->mtime_ns;
                    }
                    int take = fo == 0 && oo > 0 ? 0 : oo == 0 && fo > 0 ? 1 : newer;
                    if (take) {
                        hash_cached("saves", &f);
                        *o = f;
                    }
                    replaced = 1;
                    break;
                }
            }
            if (replaced) continue;
            hash_cached("saves", &f);
            add_file(&c->saves, &c->nsaves, &c->capsaves, &f);
        } else {
            hash_cached("states", &f);
            add_file(&c->states, &c->nstates, &c->capstates, &f);
        }
    }
    closedir(d);
}

static void scan_bundles(scan_ctx *c);

/* Base folder a game's saves (or states) live under, before sorting. */
static void base_dir(const local_rom *r, int states, char *out, size_t n) {
    if (r->rules.in_content[states]) {
        str_copy(out, n, r->path);
        if (!dir_exists(r->path)) {
            char *slash = strrchr(out, '/');
            if (slash) *slash = 0;
        }
    } else {
        str_copy(out, n, states ? r->rules.state_dir : r->rules.save_dir);
        /* A folder per game ("states/{game_id}", "nvram/{rom_stem}/cdimono1"):
         * scan from its parent. */
        char *id = strstr(out, "/{game_id}");
        if (!id) id = strstr(out, "/{rom_stem}");
        if (id) *id = 0;
    }
}

static void scan_saves(scan_ctx *c) {
    state_lock();
    cJSON_Delete(g_strays);
    g_strays = cJSON_CreateArray();
    cJSON_Delete(g_roots_next);
    g_roots_next = cJSON_CreateArray();
    cJSON_Delete(g_bundle_roots_next);
    g_bundle_roots_next = cJSON_CreateArray();
    state_unlock();
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < c->nroms; i++) {
            if (!c->roms[i].rules.sync_saves) continue;
            char dir[PATH_MAX_LEN];
            base_dir(&c->roms[i], pass, dir, sizeof dir);
            int seen = 0;
            for (int k = 0; k < i && !seen; k++) {
                char other[PATH_MAX_LEN];
                if (!c->roms[k].rules.sync_saves) continue;
                base_dir(&c->roms[k], pass, other, sizeof other);
                seen = !strcmp(other, dir);
            }
            if (seen || !dir[0]) continue;
            scan_file_dir(c, dir, 0, pass);
            state_lock();
            cJSON_AddItemToArray(g_roots_next, cJSON_CreateString(dir));
            state_unlock();
        }
    }
    scan_bundles(c);
    state_lock();
    cJSON_Delete(g_roots);
    g_roots = g_roots_next;
    cJSON_Delete(g_bundle_roots);
    g_bundle_roots = g_bundle_roots_next;
    g_roots_next = g_bundle_roots_next = NULL;
    state_unlock();
}


static void nx_settle(const profile_map *maps, int n);

/* How often the server's records were forgotten (a new pairing), and the
 * count the last whole scan began at: until they agree, the games here are
 * still being matched, and one not reached yet looks like it isn't here. */
static int g_forgot, g_matched;

static int scan_prepare(scan_ctx *c) {
    saveswap_audit(); /* whatever's back in place of the one who left goes before it's seen */
    memset(c, 0, sizeof *c);
    g_nfresh = 0;
    config_lock();
    c->nmaps = profiles_expand(g_cfg.profiles, &c->maps);
    str_copy(c->slot, sizeof c->slot, g_cfg.slot);
    str_copy(c->device_id, sizeof c->device_id, g_cfg.device_id);
    c->keep_backups = g_cfg.keep_backups;
    c->server_versions = g_cfg.server_versions;
    c->policy = g_cfg.conflicts;
    config_unlock();
    nx_settle(c->maps, c->nmaps);

    long st = 0;
    c->platforms = romm_call("GET", "/api/platforms", NULL, &st);
    c->server_status = st;
    if (st != 200 || !cJSON_IsArray(c->platforms)) {
        LOGE("could not list platforms (HTTP %ld)", st);
        return -1;
    }
    state_lock();
    cJSON_Delete(g_unmatched);
    g_unmatched = cJSON_CreateArray();
    state_unlock();
    /* The records as they were forgotten last when the scan began: one that
     * was under way when a pairing forgot them hasn't matched everything. */
    const int forgot = __atomic_load_n(&g_forgot, __ATOMIC_RELAXED);
    for (int i = 0; i < c->nmaps; i++) scan_rom_dir(c, &c->maps[i]);
    __atomic_store_n(&g_matched, forgot, __ATOMIC_RELAXED);
    return 0;
}

int sync_matching(void) {
    return __atomic_load_n(&g_matched, __ATOMIC_RELAXED) != __atomic_load_n(&g_forgot, __ATOMIC_RELAXED);
}

static void scan_free(scan_ctx *c) {
    cJSON_Delete(c->romm_saves);
    cJSON_Delete(c->romm_has);
    cJSON_Delete(c->nx_files);
    profiles_free(c->maps);
    free(c->roms);
    free(c->rom_slots);
    free(c->saves);
    free(c->states);
    cJSON_Delete(c->platforms);
}

void sync_scan_local_roms(void) {
    if (!config_is_paired()) return;
    pthread_mutex_lock(&g_run_lock);
    scan_ctx c;
    if (scan_prepare(&c) == 0) {
        state_lock();
        state_save();
        state_unlock();
    }
    scan_free(&c);
    pthread_mutex_unlock(&g_run_lock);
}


static void backup_file(const scan_ctx *c, const char *path, int rom_id) {
    if (c->keep_backups <= 0 || !file_exists(path)) return;
    char dir[PATH_MAX_LEN], dst[PATH_MAX_LEN], sub[32];
    snprintf(sub, sizeof sub, "backups/%d", rom_id);
    path_join(dir, sizeof dir, plat_data_dir(), sub);
    mkdir_p(dir);
    char ts[32];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", &tm);
    snprintf(dst, sizeof dst, "%s/%s.%s", dir, path_basename(path), ts);
    if (copy_file(path, dst) == 0) LOGI("backed up %s -> %s", path, dst);

    /* Keep the newest keep_backups copies. */
    DIR *d = opendir(dir);
    if (!d) return;
    char names[64][256];
    int n = 0;
    struct dirent *de;
    size_t bl = strlen(path_basename(path));
    while ((de = readdir(d)) && n < 64)
        if (!strncmp(de->d_name, path_basename(path), bl) && de->d_name[bl] == '.')
            str_copy(names[n++], sizeof names[0], de->d_name);
    closedir(d);
    for (int i = 0; i < n; i++)
        for (int k = i + 1; k < n; k++)
            if (strcmp(names[k], names[i]) < 0) {
                char t[256];
                memcpy(t, names[i], sizeof t);
                memcpy(names[i], names[k], sizeof t);
                memcpy(names[k], t, sizeof t);
            }
    for (int i = 0; i < n - c->keep_backups; i++) {
        char p[PATH_MAX_LEN];
        path_join(p, sizeof p, dir, names[i]);
        unlink(p);
    }
}

/* Whether a save here (a bundle's "<dir>#<id>") was ever synced with RomM. */
static int ever_synced(const char *path) {
    state_lock();
    const cJSON *e = state_entry("saves", path);
    const int known = e && jget_num(e, "synced_at", 0) > 0;
    state_unlock();
    return known;
}

/* Whether a save was made while its emulator ran, in the last run RommPS saw
 * of it (main.c reports each): someone played and saved, it's no leftover. */
static int saved_in_last_run(const profile_map *m, time_t mtime) {
    if (!m || !m->app_title[0]) return 0;
    state_lock();
    const cJSON *e = state_entry("runs", m->app_title);
    const time_t start = e ? (time_t)jget_num(e, "start", 0) : 0, end = e ? (time_t)jget_num(e, "end", 0) : 0;
    state_unlock();
    /* Some write the card a moment after the game says it closed. */
    return start > 0 && mtime >= start - 5 && mtime <= end + 120;
}

/* Whether a copy of a game's saves counts against another emulator's: one
 * RomM knows does, and so does one saved in its emulator's last run. Not one
 * an emulator just turned on came with, saved before RommPS ever saw it
 * (Brilliant Diamond: PS5CEMU-HAR's old save, opened last, would have
 * replaced ProsperoEden's on RomM and in ProsperoEden). */
static int counts(const char *path, const profile_map *m, time_t mtime) {
    return ever_synced(path) || saved_in_last_run(m, mtime);
}

/* Of two copies of one game's saves in two emulators, whether a beats b: one
 * that counts beats one that doesn't, else the one saved last. */
static int beats(int a_counts, time_t a_mtime, int b_counts, time_t b_mtime) {
    if (a_counts != b_counts) return a_counts;
    return a_mtime > b_mtime;
}

/* server_hash: RomM's hash of the version synced, when it's known ("" when not). */
static void record_save(const local_file *f, int save_id, const char *hash, const char *server_hash) {
    state_lock();
    cJSON *e = state_entry_ensure("saves", f->path);
    jset_num(e, "rom_id", f->rom_id);
    jset_str(e, "slot", f->slot);
    jset_str(e, "hash", hash ? hash : f->hash);
    jset_str(e, "server_hash", server_hash ? server_hash : "");
    jset_num(e, "mtime", (double)(f->is_bundle ? f->mtime : file_mtime(f->path)));
    jset_num(e, "size", (double)(f->is_bundle ? f->size : file_size(f->path)));
    if (!f->is_bundle) {
        char ns[24];
        snprintf(ns, sizeof ns, "%lld", (long long)file_mtime_ns(f->path));
        jset_str(e, "mtime_ns", ns);
    }
    if (save_id) jset_num(e, "save_id", save_id);
    jset_num(e, "synced_at", (double)time(NULL));
    state_entry_remove("too_big", f->path);
    state_entry_remove("conflicts", f->path);
    state_entry_remove("unplaced", f->path);
    state_unlock();
}

static const local_file *find_save(const scan_ctx *c, int rom_id, const char *slot);


/* ---- PS2 memory cards (pcsx2_cards in profiles.h) ---- */

/* The disc a PS2 game's CRC is read from: the file, or a folder game's first image. */
static void ps2_disc(const local_rom *r, char *out, size_t n) {
    str_copy(out, n, r->path);
    if (!dir_exists(r->path)) return;
    DIR *d = opendir(r->path);
    struct dirent *de;
    out[0] = 0;
    while (d && (de = readdir(d)) && !out[0])
        if (ext_in_list(de->d_name, ".iso,.chd,.cue,.bin")) path_join(out, n, r->path, de->d_name);
    if (d) closedir(d);
}

/* The name the emulator knows the game by ({rom_stem}): its file's, or for a
 * folder game the first image's, which is the one it starts. */
static void ps2_stem(const local_rom *r, char *out, size_t n) {
    char disc[PATH_MAX_LEN];
    ps2_disc(r, disc, sizeof disc);
    path_stem(out, n, disc[0] ? disc : r->path);
}

/* PCSX2's CRC of the game ("248E6126"), kept with the game while its file
 * stays the same. 0 when known. */
static int ps2_crc(const local_rom *r, char out[9]) {
    char disc[PATH_MAX_LEN], key[64];
    ps2_disc(r, disc, sizeof disc);
    struct stat st;
    if (!disc[0] || stat(disc, &st) != 0) return -1;
    snprintf(key, sizeof key, "%lld:%lld", (long long)st.st_mtime, (long long)st.st_size);
    state_lock();
    cJSON *e = state_entry("roms", r->path);
    int have = e && !strcmp(jget_str(e, "ps2_crc_key", ""), key) && strlen(jget_str(e, "ps2_crc", "")) == 8;
    if (have) str_copy(out, 9, jget_str(e, "ps2_crc", ""));
    state_unlock();
    if (have) return 0;
    uint32_t crc;
    if (gameid_ps2_crc(disc, &crc) != 0) return -1;
    snprintf(out, 9, "%08X", crc);
    state_lock();
    if ((e = state_entry("roms", r->path))) {
        jset_str(e, "ps2_crc", out);
        jset_str(e, "ps2_crc_key", key);
    }
    state_unlock();
    return 0;
}

/* The game's own settings file, its names filled in; 0 when it has one. */
static int ps2_game_ini(const local_rom *r, char *out, size_t n) {
    const char *tpl = r->map->pc_game_ini;
    char stem[256], serial[24] = "", crc[9] = "";
    if (!tpl[0]) return -1;
    ps2_stem(r, stem, sizeof stem);
    if (strstr(tpl, "{serial}") && rom_game_id(r, serial, sizeof serial) != 0) return -1;
    if (strstr(tpl, "{crc}") && ps2_crc(r, crc) != 0) return -1;
    const char *vars[] = {"rom_stem", stem, "serial", serial, "crc", crc, NULL};
    str_template(out, n, tpl, vars);
    return 0;
}

/* The memory card settings in one file: later files win, as the emulator
 * applies them (PS5SX2: gs.ini, then the game's own). */
static void ps2_slot_settings(const char *path, int ini, ps2_cards *out, int on[2]) {
    char *txt = path[0] ? read_file(path, NULL) : NULL;
    for (int s = 0; txt && s < 2; s++) {
        char key[32], v[256];
        snprintf(key, sizeof key, "Slot%d_Filename", s + 1);
        if (ps2card_setting(txt, ini, key, v, sizeof v) == 0 && v[0]) str_copy(out->slot[s], sizeof out->slot[s], v);
        snprintf(key, sizeof key, "Slot%d_Enable", s + 1);
        if (ps2card_setting(txt, ini, key, v, sizeof v) == 0) on[s] = strcasecmp(v, "false") != 0 && strcmp(v, "0") != 0;
    }
    free(txt);
}

/* The card folder and the cards in the slots: PCSX2's Mcd001.ps2 and
 * Mcd002.ps2, unless the emulator's settings or the game's own name others
 * ("" for a slot with no card in it). */
static void ps2_cards_for(const local_rom *r, ps2_cards *out) {
    memset(out, 0, sizeof *out);
    profile_card_dir(r->map, out->dir, sizeof out->dir);
    if (!dir_exists(out->dir)) out->dir[0] = 0;
    str_copy(out->slot[0], sizeof out->slot[0], "Mcd001.ps2");
    str_copy(out->slot[1], sizeof out->slot[1], "Mcd002.ps2");
    const int ini = !strcmp(r->map->pc_format, "ini");
    int on[2] = {1, 1};
    char game[PATH_MAX_LEN];
    ps2_slot_settings(r->map->pc_global_ini, ini, out, on);
    const int global_slot1 = on[0];
    int game_slot1 = 0; /* the game's settings say anything of slot 1 */
    if (ps2_game_ini(r, game, sizeof game) == 0) {
        ps2_slot_settings(game, ini, out, on);
        char *txt = read_file(game, NULL), v[256];
        game_slot1 = txt && (ps2card_setting(txt, ini, "Slot1_Filename", v, sizeof v) == 0 ||
                             ps2card_setting(txt, ini, "Slot1_Enable", v, sizeof v) == 0);
        free(txt);
    }
    /* The emulator's own card per game (Crux2): slot 1 holds it unless the
     * game's settings say anything of slot 1 or it's off for every game. */
    if (r->map->pc_auto_card[0] && global_slot1 && !game_slot1) {
        char *txt = read_file(r->map->pc_global_ini, NULL), v[16] = "", serial[24], card[64];
        const int auto_on = !txt || ps2card_setting(txt, 1, r->map->pc_auto_card, v, sizeof v) != 0 ||
                            (strcasecmp(v, "false") != 0 && strcmp(v, "0") != 0);
        free(txt);
        if (auto_on && rom_game_id(r, serial, sizeof serial) == 0 &&
            ps2card_db_card(r->map->pc_game_db, serial, card, sizeof card) == 0)
            str_copy(out->slot[0], sizeof out->slot[0], card);
    }
    for (int s = 0; s < 2; s++)
        if (!on[s]) out->slot[s][0] = 0;
}

/* Whether the emulator is closed, so its cards, settings or hard disk can
 * change: none of its processes runs (a console resting with it open still
 * has them). */
int sync_app_closed(const char *app_title) {
    const int alive = app_title[0] ? plat_app_alive(app_title) : -1;
    return alive == 0 || (alive < 0 && !g_game_running);
}

static int emulator_closed(const profile_map *m) { return sync_app_closed(m->app_title); }

/* One card per game: a game whose settings name no card for slot 1 gets its
 * own ("Tekken 5 (USA).ps2"), with its saves from the card it played on so
 * far copied onto it; that card stays as it was. Slot 2 is left alone, so
 * games that look for another game's saves still find those. */
static void ps2_own_card(const local_rom *r, const char *serial) {
    const profile_map *m = r->map;
    if (strcmp(m->save_layout, "ps2") != 0 || !m->pc_own_card[0] || !m->cards_active || strcmp(m->cards_mode, "per_game") != 0)
        return;
    const int ini = !strcmp(m->pc_format, "ini");
    char path[PATH_MAX_LEN], v[256], stem[256], own[256];
    if (ps2_game_ini(r, path, sizeof path) != 0) return;
    char *txt = read_file(path, NULL);
    const int named = txt && ps2card_setting(txt, ini, "Slot1_Filename", v, sizeof v) == 0 && v[0];
    free(txt);
    if (named || !emulator_closed(m)) return;
    ps2_cards now;
    ps2_cards_for(r, &now);
    if (!now.dir[0]) return;
    ps2_stem(r, stem, sizeof stem);
    const char *vars[] = {"rom_stem", stem, NULL};
    str_template(own, sizeof own, m->pc_own_card, vars);
    if (!own[0] || strchr(own, '/') || !strcmp(own, now.slot[1])) return;
    char card[PATH_MAX_LEN];
    path_join(card, sizeof card, now.dir, own);
    if (!file_exists(card) && !dir_exists(card)) {
        /* Made now, formatted: the game finds it ready, and what comes from
         * RomM lands on it, never on the shared card in slot 2. */
        if (ps2card_blank(card) != 0) {
            LOGW("%s: can't make its memory card, %s", path_basename(r->path), card);
            return;
        }
        ps2_cards from = now, to = now;
        from.slot[1][0] = to.slot[1][0] = 0;
        str_copy(to.slot[0], sizeof to.slot[0], own);
        unsigned char *unit = NULL;
        size_t len = 0;
        char hash[33], name[256], identity[33];
        int rc = from.slot[0][0] ? ps2card_collect(&from, r->path, serial, &unit, &len, hash, name, identity) : 0;
        const int had = unit != NULL;
        if (rc == 0 && had) rc = ps2card_restore(&to, r->path, serial, unit, len);
        free(unit);
        if (rc != 0) {
            unlink(card);
            return;
        }
        if (had) LOGI("%s: its saves on %s copied to its own card, %s", path_basename(r->path), from.slot[0], own);
    }
    if (ps2card_set_setting(path, ini, "Slot1_Filename", own) != 0) {
        LOGW("%s: can't write %s", path_basename(r->path), path);
        return;
    }
    LOGI("%s: plays on its own memory card, %s (%s)", path_basename(r->path), own, path);
}

/* Candidate folders for a game's bundled saves. */
static int bundle_bases(const local_rom *r, char bases[][PATH_MAX_LEN], int max) {
    if (!strcmp(r->map->save_layout, "ps2")) { /* the slot cards themselves */
        ps2_cards pc;
        ps2_cards_for(r, &pc);
        int n = 0;
        for (int s = 0; s < 2 && n < max && pc.dir[0]; s++)
            if (pc.slot[s][0] && (s == 0 || strcmp(pc.slot[1], pc.slot[0]) != 0)) path_join(bases[n++], PATH_MAX_LEN, pc.dir, pc.slot[s]);
        return n;
    }
    if (!strcmp(r->map->save_layout, "xbox")) {
        /* The hard disk kept as folders, when the emulator names one
         * ("bundle_dirs": XPSemu 3's /data/xpsemu/hdd) and it's there. That
         * beats an image left beside it: the folders only turn up once a
         * version that keeps them has run, and that one can't read the image. */
        char list[2048], *save = NULL;
        const char *vars[] = {"root", r->map->root, NULL};
        str_template(list, sizeof list, r->map->bundle_dirs, vars);
        for (char *t = strtok_r(list, ",", &save); t && max > 0; t = strtok_r(NULL, ",", &save))
            if (dir_exists(t)) {
                str_copy(bases[0], PATH_MAX_LEN, t);
                return 1;
            }
        /* Else the image, wherever xemu.toml says. */
        char toml[PATH_MAX_LEN];
        path_join(toml, sizeof toml, r->map->root, "xemu.toml");
        char *t = read_file(toml, NULL), *at = t ? strstr(t, "hdd_path") : NULL;
        char *q = at ? strpbrk(at, "'\"\n") : NULL;
        char *end = q && *q != '\n' ? strchr(q + 1, *q) : NULL;
        if (end && end - q - 1 > 0 && (size_t)(end - q) < PATH_MAX_LEN) {
            memcpy(bases[0], q + 1, (size_t)(end - q - 1));
            bases[0][end - q - 1] = 0;
        } else {
            path_join(bases[0], PATH_MAX_LEN, r->map->root, "xbox_hdd.qcow2");
        }
        free(t);
        return max > 0;
    }
    const char *tpl = r->map->bundle_dirs[0] ? r->map->bundle_dirs : profile_bundle_defaults(r->map->save_layout);
    if (!tpl[0]) return 0;
    char save_path[PATH_MAX_LEN], list[2048], *save = NULL;
    if (!expected_dir(r, 0, save_path, sizeof save_path)) str_copy(save_path, sizeof save_path, r->rules.save_dir);
    const char *vars[] = {"save_path", save_path, "save_root", r->rules.save_dir, "bios", r->map->bios_dir, "root", r->map->root,
                          "switch_user", r->map->switch_user, "player_dir", r->map->own_dir, "xuid", r->map->xuid, NULL};
    /* {game_id} stays as it is: bundle_open fills it in, and the folder it
     * names may not be there yet (bundle.h). */
    str_template(list, sizeof list, tpl, vars);
    int n = 0;
    for (char *t = strtok_r(list, ",", &save); t && n < max; t = strtok_r(NULL, ",", &save))
        str_copy(bases[n++], PATH_MAX_LEN, t);
    return n;
}

/* An Xbox disk skipped because xemu still ran, during this sync. */
static int g_disk_busy;

/* An Xbox hard disk that's an image, not folders: xemu keeps it open as it
 * runs, so it's only written while xemu is closed. Folders follow the rules
 * every other emulator's saves do. */
static int xbox_image(const local_rom *r) {
    char base[1][PATH_MAX_LEN];
    return !strcmp(r->map->save_layout, "xbox") && bundle_bases(r, base, 1) > 0 && !dir_exists(base[0]);
}

/* psp, ps3: the other title ids a game's saves came down from RomM under
 * (bundle.also). One that's another game's own id here stays that game's:
 * with both releases around, the original keeps its folders. */
static void save_ids_of(const char *game_id, char *out, size_t n) {
    char list[64], *save = NULL;
    size_t o = 0;
    out[0] = 0;
    state_lock();
    str_copy(list, sizeof list, jget_str(state_entry("save_ids", game_id), "also", ""));
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        int owned = 0;
        const cJSON *e;
        cJSON_ArrayForEach(e, state_section("roms")) owned |= !strcasecmp(jget_str(e, "game_id", ""), t);
        if (!owned && o + strlen(t) + 2 <= n) o += (size_t)snprintf(out + o, n - o, "%s%s", o ? "," : "", t);
    }
    state_unlock();
}

static void save_ids_learn(const char *game_id, const char *ids) {
    char all[64], list[64], *save = NULL;
    state_lock();
    cJSON *e = state_entry_ensure("save_ids", game_id);
    str_copy(all, sizeof all, jget_str(e, "also", ""));
    str_copy(list, sizeof list, ids);
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        const size_t o = strlen(all);
        if (strstr(all, t) || o + strlen(t) + 2 > sizeof all) continue;
        snprintf(all + o, sizeof all - o, "%s%s", o ? "," : "", t);
        LOGI("%s: its saves also go by %s", game_id, t);
    }
    jset_str(e, "also", all);
    state_unlock();
}

/* The console's own games: whether the game is open, its save data the
 * console's to write. Unknown counts as open while any game runs. */
static int console_game_open(const local_rom *r, const char *game_id) {
    if (!r->map->console_games) return 0;
    const int alive = plat_app_alive(game_id);
    return alive > 0 || (alive < 0 && g_game_running);
}

/* Whether a zip holds a console save image ("<title id>/sdimg_<name>"). */
static int image_entry(const char *name, size_t nl) {
    size_t at = nl;
    while (at > 0 && name[at - 1] != '/') at--;
    return nl - at > 6 && !strncmp(name + at, "sdimg_", 6);
}
static int image_stop(void *ctx, const unsigned char *p, size_t n) {
    (void)ctx, (void)p, (void)n;
    return 1;
}
static int zip_has_save_image(const char *zip) { return zip_stream_first(zip, image_entry, image_stop, NULL) != 1; }

static int bundle_for_rom(const local_rom *r, const char *game_id, bundle *b) {
    char bases[6][PATH_MAX_LEN], also[64] = "";
    int n = bundle_bases(r, bases, 6);
    /* xemu writes its image as it goes: while it runs, the copy made last. */
    if (n && !strcmp(r->map->save_layout, "xbox") && !dir_exists(bases[0]) && !emulator_closed(r->map)) {
        bases[0][0] = 0;
        g_disk_busy = 1;
    }
    if (!strcmp(r->map->save_layout, "psp") || !strcmp(r->map->save_layout, "ps3")) save_ids_of(game_id, also, sizeof also);
    if (!strcmp(r->map->save_layout, "wiiu")) str_copy(also, sizeof also, r->map->wiiu_account);
    return n ? bundle_open(b, r->map->save_layout, game_id, also, bases, n) : -1;
}

static int bundle_reopen(const local_file *f, bundle *b) { return bundle_for_rom(f->rom, f->game_id, b); }

static int norm_eq(const char *a, const char *b) {
    char x[256], y[256];
    size_t i = 0, j = 0;
    for (; *a && i < sizeof x - 1; a++) if (isalnum((unsigned char)*a)) x[i++] = (char)tolower((unsigned char)*a);
    for (; *b && j < sizeof y - 1; b++) if (isalnum((unsigned char)*b)) y[j++] = (char)tolower((unsigned char)*b);
    x[i] = y[j] = 0;
    return i >= 4 && j >= 4 && (strstr(x, y) || strstr(y, x));
}

/* PSP saves name their game in PARAM.SFO; used when the disc can't be read. */
static int psp_id_from_saves(const local_rom *r, const char *name, char *out, size_t n) {
    char bases[6][PATH_MAX_LEN];
    int nb = bundle_bases(r, bases, 6);
    for (int i = 0; i < nb; i++) {
        DIR *d = opendir(bases[i]);
        struct dirent *de;
        while (d && (de = readdir(d))) {
            char sfo[PATH_MAX_LEN], title[256];
            snprintf(sfo, sizeof sfo, "%s/%s/PARAM.SFO", bases[i], de->d_name);
            if (strlen(de->d_name) < 9 || sfo_file_get(sfo, "TITLE", title, sizeof title) != 0) continue;
            if (!norm_eq(title, name)) continue;
            snprintf(out, n, "%.9s", de->d_name);
            closedir(d);
            return 0;
        }
        if (d) closedir(d);
    }
    return -1;
}

/* A Switch game's title id from its file's name, as dumps carry it
 * ("Pokemon Brilliant Diamond [0100000011D90000][v0].nsp"), or from a folder
 * game's files. An update's id names its game (the last three digits 000), as
 * the game's save folder does. */
static int switch_title(const char *path, char *out, size_t n) {
    const char *name = path_basename(path);
    for (const char *p = strchr(name, '['); p; p = strchr(p + 1, '[')) {
        size_t k = 0;
        while (k < 16 && isxdigit((unsigned char)p[1 + k])) k++;
        if (k != 16 || p[17] != ']') continue;
        char hex[17];
        memcpy(hex, p + 1, 16);
        hex[16] = 0;
        snprintf(out, n, "%016llX", strtoull(hex, NULL, 16) & ~0xFFFULL);
        return 0;
    }
    DIR *d = dir_exists(path) ? opendir(path) : NULL;
    struct dirent *de;
    int rc = -1;
    while (d && rc != 0 && (de = readdir(d)))
        if (de->d_name[0] != '.') rc = switch_title(de->d_name, out, n);
    if (d) closedir(d);
    return rc;
}

/* No id in the name ("New Pokemon Snap (World) (En,Ja,Fr,De,Es,It,Zh,Ko).xci"):
 * the one inside the file (switchid.h). Most files only say with prod.keys'
 * header_key (nx_header_key). */
static int switch_title_inside(const local_rom *r, char *out, size_t n) {
    static int said; /* missing keys are missing for every game: once a run will do */
    char keys[PATH_MAX_LEN];
    unsigned char key[32];
    const int have = nx_header_key(r->map, key, keys, sizeof keys);
    const int rc = switchid_from_file(r->path, have ? key : NULL, out, n);
    if (rc == -2 && !said) {
        said = 1;
        LOGW("%s: no header_key in %s, Switch games without a title id in their name go by RomM's",
             r->map->profile_name, keys[0] ? keys : "prod.keys");
    }
    return rc == 0 ? 0 : -1;
}

/* The RomM id of the Switch game with this title id (switchid_game_of) the
 * emulator has here, 0 for none. Under state_lock. */
static int nx_game_here(const profile_map *m, uint64_t game) {
    const cJSON *e;
    cJSON_ArrayForEach(e, state_section("roms")) {
        const int rom = (int)jget_num(e, "rom_id", 0);
        const uint64_t id = nx_record_title(e);
        if (rom > 0 && jget_num(e, "with", 0) <= 0 && switchid_kind_of(id) == SWITCHID_GAME && switchid_game_of(id) == game &&
            !strcmp(jget_str(e, "profile", ""), m->profile_id) && (file_exists(e->string) || dir_exists(e->string)))
            return rom;
    }
    return 0;
}

/* An update's or DLC's record joins its game's: it goes with it ("with":
 * removed with it, never a game of its own), and what a sync did with it as
 * a game is the game's now. Same title, same save folder, same save: its
 * history carries over, so the game doesn't meet its own save as a
 * stranger's. Under state_lock. */
static void nx_join(cJSON *e, int game_rom) {
    const int rom = (int)jget_num(e, "rom_id", 0);
    jset_num(e, "with", game_rom);
    static const char *const synced[] = {"saves", "states"};
    for (size_t i = 0; i < sizeof synced / sizeof *synced; i++) {
        cJSON *x;
        cJSON_ArrayForEach(x, state_section(synced[i])) if ((int)jget_num(x, "rom_id", 0) == rom) jset_num(x, "rom_id", game_rom);
    }
}

void sync_nx_link(const profile_map *m, const char *path) {
    int joined = 0;
    state_lock();
    cJSON *e = state_entry("roms", path), *x;
    const uint64_t id = e ? nx_record_title(e) : 0;
    const int rom = e ? (int)jget_num(e, "rom_id", 0) : 0;
    if (rom > 0 && jget_num(e, "with", 0) <= 0 && nx_is_addon(id)) {
        const int game = nx_game_here(m, switchid_game_of(id));
        if (game > 0) {
            nx_join(e, game);
            LOGI("%s goes with game %d", path_basename(path), game);
            joined++;
        }
    } else if (rom > 0 && jget_num(e, "with", 0) <= 0 && switchid_kind_of(id) == SWITCHID_GAME) {
        cJSON_ArrayForEach(x, state_section("roms")) {
            const uint64_t t = nx_record_title(x);
            if (x == e || jget_num(x, "rom_id", 0) <= 0 || jget_num(x, "with", 0) > 0 || !nx_is_addon(t) ||
                switchid_game_of(t) != switchid_game_of(id) || strcmp(jget_str(x, "profile", ""), m->profile_id) != 0)
                continue;
            nx_join(x, rom);
            LOGI("%s goes with game %d, downloaded after it", path_basename(x->string), rom);
            joined++;
        }
    }
    if (joined) state_save();
    state_unlock();
}

/* Switch updates and DLC whose names don't say so ("Animal Crossing New
 * Horizons v3.0.3.nsp", an entry of its own in RomM) came down into the
 * games folder as games before anyone looked inside them, and synced their
 * game's save as their own. Each is told for what it is now: no game id or
 * conflict of its own, with its game when that's here, and moved where the
 * emulator takes updates and DLC (when that's not the games folder), never
 * while it runs. Nothing in the way is replaced. Under g_run_lock. */
static void nx_settle(const profile_map *maps, int n) {
    if (library_busy()) return; /* a download could be writing where one goes */
    for (int i = 0; i < n; i++) {
        const profile_map *m = &maps[i];
        int seen = m->twin || !profile_map_handles(m, "switch", NULL);
        for (int k = 0; k < i && !seen; k++) seen = !strcmp(maps[k].profile_id, m->profile_id);
        if (seen) continue;
        char (*paths)[PATH_MAX_LEN] = NULL;
        int np = 0, cap = 0, changed = 0;
        const cJSON *e;
        state_lock();
        cJSON_ArrayForEach(e, state_section("roms")) {
            if (jget_num(e, "rom_id", 0) <= 0 || nx_name_title(e->string) || strcmp(jget_str(e, "profile", ""), m->profile_id) != 0)
                continue;
            if (np == cap) {
                void *grown = realloc(paths, sizeof *paths * (size_t)(cap ? cap * 2 : 8));
                if (!grown) break;
                paths = grown;
                cap = cap ? cap * 2 : 8;
            }
            str_copy(paths[np++], PATH_MAX_LEN, e->string);
        }
        state_unlock();
        /* What each is, games too, before any is matched with its game. */
        uint64_t *ids = calloc((size_t)(np ? np : 1), sizeof *ids);
        for (int k = 0; ids && k < np; k++)
            if (file_exists(paths[k]) || dir_exists(paths[k])) ids[k] = sync_nx_title(m, paths[k], 0);
        for (int k = 0; ids && k < np; k++) {
            if (!nx_is_addon(ids[k])) continue;
            const char *name = path_basename(paths[k]);
            const int update = switchid_kind_of(ids[k]) == SWITCHID_UPDATE;
            state_lock();
            cJSON *rec = state_entry("roms", paths[k]);
            const int rom = rec ? (int)jget_num(rec, "rom_id", 0) : 0;
            if (rom > 0 && cJSON_GetObjectItemCaseSensitive(rec, "game_id")) {
                /* Synced as a game: its conflicts were its game's to settle, and a sync of the game finds any again. */
                cJSON_DeleteItemFromObjectCaseSensitive(rec, "game_id");
                cJSON *sec = state_section("conflicts"), *x = sec->child;
                while (x) {
                    cJSON *next = x->next;
                    if ((int)jget_num(x, "rom_id", 0) == rom) cJSON_Delete(cJSON_DetachItemViaPointer(sec, x));
                    x = next;
                }
                LOGI("%s is %s of %016llX, not a game: its saves are the game's", name, update ? "an update" : "DLC",
                     (unsigned long long)switchid_game_of(ids[k]));
                changed++;
            }
            const int game = rom > 0 && jget_num(rec, "with", 0) <= 0 ? nx_game_here(m, switchid_game_of(ids[k])) : 0;
            if (game > 0) {
                nx_join(rec, game);
                LOGI("%s goes with game %d", name, game);
                changed++;
            }
            state_unlock();
            const char *into = update ? m->update_dir : m->dlc_dir;
            char dir[PATH_MAX_LEN], to[PATH_MAX_LEN];
            str_copy(dir, sizeof dir, paths[k]);
            char *slash = strrchr(dir, '/');
            if (slash) *slash = 0;
            path_join(to, sizeof to, into, name);
            if (rom <= 0 || !into[0] || strcmp(dir, m->rom_dir) != 0 || !strcmp(into, m->rom_dir) || file_exists(to) ||
                dir_exists(to) || !file_exists(paths[k]) || plat_is_mount(m->rom_dir))
                continue;
            if (!emulator_closed(m)) {
                /* Said once per file while it waits, not at every sync. */
                static cJSON *told;
                state_lock();
                if (!told) told = cJSON_CreateObject();
                const int first = told && !cJSON_GetObjectItemCaseSensitive(told, paths[k]);
                if (first) cJSON_AddTrueToObject(told, paths[k]);
                state_unlock();
                if (first) LOGI("%s moves to %s once %s is closed", name, into, m->profile_name);
                continue;
            }
            if (mkdir_p(into) != 0 || move_file(paths[k], to) != 0) {
                LOGW("could not move %s to %s", paths[k], into);
                continue;
            }
            state_lock();
            state_rekey(paths[k], to);
            state_unlock();
            LOGI("moved %s to %s, where %s looks for %s", name, into, m->profile_name, update ? "updates" : "DLC");
            events_add("game", "moved", rom, to, m->profile_name, update ? "An update, into the updates folder" : "DLC, into its folder");
            changed++;
        }
        if (changed) {
            state_lock();
            state_save();
            state_unlock();
        }
        free(ids);
        free(paths);
    }
}

void sync_nx_settle(const profile_map *maps, int n) {
    if (pthread_mutex_trylock(&g_run_lock) != 0) return; /* the sync running settles them itself */
    nx_settle(maps, n);
    pthread_mutex_unlock(&g_run_lock);
}

/* RomM no longer has the game this file was matched to (a rescan gives games
 * new ids, a merge folds two into one): the match goes, and the next scan
 * finds it again by name. What was synced with that game goes too: its saves
 * meet the game they're matched to next as a device's that never synced
 * them, not with a history that was another game's. gone_id keeps the old
 * id for the update and DLC that came with it (record_local_rom). */
static void forget_gone(const char *path, int rom_id) {
    state_lock();
    cJSON *e = state_entry("roms", path);
    const int had = e && (int)jget_num(e, "rom_id", 0) == rom_id, addon = had && jget_num(e, "with", 0) > 0;
    if (had) {
        jset_num(e, "rom_id", 0);
        jset_num(e, "gone_id", rom_id);
        cJSON_DeleteItemFromObjectCaseSensitive(e, "game_id");
        cJSON_DeleteItemFromObjectCaseSensitive(e, "miss_at");
        static const char *const synced[] = {"saves", "states", "conflicts"};
        for (size_t i = 0; i < sizeof synced / sizeof *synced; i++) {
            cJSON *sec = state_section(synced[i]), *x = sec->child;
            while (x) {
                cJSON *next = x->next;
                if ((int)jget_num(x, "rom_id", 0) == rom_id) cJSON_Delete(cJSON_DetachItemViaPointer(sec, x));
                x = next;
            }
        }
    }
    state_unlock();
    /* An update or DLC isn't looked for: it follows its game. */
    if (had) LOGI("%s: RomM no longer has game %d%s", path_basename(path), rom_id, addon ? "" : ", looked for again by name");
}

static void forget_gone_rom(const local_rom *r) { forget_gone(r->path, r->rom_id); }

/* Games RomM still has though its list left them out (hidden from it, or on
 * another platform now), so they aren't asked about at every sync. Under
 * g_run_lock. */
static struct { int id; time_t at; } g_kept[32];
static int g_kept_next;

static int kept_lately(int id, time_t now) {
    for (size_t i = 0; i < sizeof g_kept / sizeof *g_kept; i++)
        if (g_kept[i].id == id && now - g_kept[i].at < 86400) return 1;
    return 0;
}

static int cmp_int(const void *a, const void *b) {
    const int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

typedef struct {
    int *ids, n;
    int whole;
} rom_index;

/* rom_id_index: every game the list holds, whatever the page. Taken only
 * when it holds as many as the list's total says, and some. */
static int take_rom_index(const cJSON *it, const cJSON *page, int first, void *ctx) {
    (void)it;
    rom_index *x = ctx;
    const cJSON *all = cJSON_GetObjectItemCaseSensitive(page, "rom_id_index"), *total = cJSON_GetObjectItemCaseSensitive(page, "total"), *id;
    const int n = cJSON_GetArraySize(all);
    if (!first || x->ids || !cJSON_IsArray(all) || !cJSON_IsNumber(total) || (int)total->valuedouble != n || n == 0) return 1;
    if (!(x->ids = malloc(sizeof *x->ids * (size_t)n))) return 1;
    cJSON_ArrayForEach(id, all) if (cJSON_IsNumber(id) && id->valuedouble >= 1) x->ids[x->n++] = (int)id->valuedouble;
    x->whole = x->n == n;
    qsort(x->ids, (size_t)x->n, sizeof *x->ids, cmp_int);
    return 1;
}

#define GONE_ASKS 16 /* games asked about one at a time, a sync; the rest wait */

/* Each sync, the games here are checked against RomM's list of their
 * platforms' games. One a merge or a rescan took away is let go and matched
 * again by name, even when no request for it ever came back 404 (an upload a
 * proxy turned away first, a game id known since). Only a whole list counts,
 * and only RomM's own 404 for the game lets one go: an outage, a list cut
 * short or an empty one, a game the list hides, never do. Returns how many
 * files were let go. */
static int forget_gone_roms(void) {
    typedef struct { int id, platform; char *path; } here;
    here *all = NULL;
    int n = 0, cap = 0, np = 0, gone = 0, platforms[64];
    const cJSON *e;
    state_lock();
    cJSON_ArrayForEach(e, state_section("roms")) {
        const int id = (int)jget_num(e, "rom_id", 0), platform = (int)jget_num(e, "platform_id", 0);
        if (id <= 0 || platform <= 0) continue;
        if (n == cap) {
            here *grown = realloc(all, sizeof *all * (size_t)(cap ? cap * 2 : 64));
            if (!grown) break;
            all = grown;
            cap = cap ? cap * 2 : 64;
        }
        all[n] = (here){id, platform, strdup(e->string)};
        if (all[n].path) n++;
    }
    state_unlock();
    /* Off the lock: a sleeping drive holds nobody up. */
    char path[1536];
    int o = snprintf(path, sizeof path, "/api/roms?with_char_index=false&with_filter_values=false&with_rom_id_index=true");
    for (int i = 0; i < n; i++) {
        int listed = 0;
        for (int k = 0; k < np; k++) listed |= platforms[k] == all[i].platform;
        const int full = np == 64 || o + 32 > (int)sizeof path; /* a platform left out: its games aren't judged */
        if ((!file_exists(all[i].path) && !dir_exists(all[i].path)) || (!listed && full)) {
            all[i].id = 0;
        } else if (!listed) {
            platforms[np++] = all[i].platform;
            o += snprintf(path + o, sizeof path - (size_t)o, "&platform_ids=%d", all[i].platform);
        }
    }
    rom_index idx = {NULL, 0, 0};
    long st = 0;
    if (np) romm_list(path, 0, 1, take_rom_index, &idx, &st);
    if (np && !idx.whole) LOGD("RomM's list of games didn't come whole (HTTP %ld): none let go", st);
    const time_t now = time(NULL);
    int asked[GONE_ASKS], na = 0;
    for (int i = 0; idx.whole && i < n && na < GONE_ASKS; i++) {
        const int id = all[i].id;
        int dup = 0;
        for (int k = 0; k < na; k++) dup |= asked[k] == id;
        if (id <= 0 || dup || bsearch(&id, idx.ids, (size_t)idx.n, sizeof *idx.ids, cmp_int) || kept_lately(id, now)) continue;
        asked[na++] = id;
        char api[64];
        long rst = 0;
        snprintf(api, sizeof api, "/api/roms/%d", id);
        cJSON *rom = romm_call("GET", api, NULL, &rst);
        /* RomM's own answer ({"detail": ...}), not a proxy's page. */
        if (rst == 404 && cJSON_IsString(cJSON_GetObjectItemCaseSensitive(rom, "detail"))) {
            for (int k = i; k < n; k++)
                if (all[k].id == id) {
                    forget_gone(all[k].path, id);
                    gone++;
                }
        } else if (rst == 200 && rom) {
            g_kept[g_kept_next].id = id;
            g_kept[g_kept_next].at = now;
            g_kept_next = (g_kept_next + 1) % (int)(sizeof g_kept / sizeof *g_kept);
            /* On another platform now: the list it's on next time. */
            const int on = (int)jget_num(rom, "platform_id", 0);
            cJSON *x;
            state_lock();
            cJSON_ArrayForEach(x, state_section("roms")) if (on > 0 && (int)jget_num(x, "rom_id", 0) == id) jset_num(x, "platform_id", on);
            state_unlock();
        }
        cJSON_Delete(rom);
        if (rst == 0) break; /* RomM stopped answering: the rest wait */
    }
    for (int i = 0; i < n; i++) free(all[i].path);
    free(all);
    free(idx.ids);
    return gone;
}

/* folder: the game's name, the way its save folder is named. A file's
 * without its extension (MAME's nvram/<set>), a folder's whole: a Windows
 * game's Wine prefix is named after its folder, and "Hades II v1.0" has no
 * ".0" to drop. Returns its length, cut to fit or not. */
static size_t folder_game_name(const char *path, char *out, size_t n) {
    char name[PATH_MAX_LEN];
    if (dir_exists(path)) str_copy(name, sizeof name, path_basename(path));
    else path_stem(name, sizeof name, path_basename(path));
    str_copy(out, n, name);
    return strlen(name);
}

/* The disc a Saturn game's product number is read from, as YmirStation picks
 * it: a playlist's first disc; in a folder, its playlist's, else the first
 * disc image by name ("(Disc 1)"). "" when there's none. */
static void saturn_first_disc(const char *path, char *out, size_t n) {
    char pick[PATH_MAX_LEN];
    str_copy(pick, sizeof pick, path);
    if (dir_exists(path)) {
        char best[256] = "";
        int best_list = 0;
        DIR *d = opendir(path);
        struct dirent *de;
        while (d && (de = readdir(d))) {
            const int list = str_ends_with_ci(de->d_name, ".m3u");
            if (de->d_name[0] == '.' || (!list && !ext_in_list(de->d_name, ".chd,.cue,.iso")) || list < best_list) continue;
            if (best[0] && list == best_list && strcmp(de->d_name, best) >= 0) continue;
            str_copy(best, sizeof best, de->d_name);
            best_list = list;
        }
        if (d) closedir(d);
        pick[0] = 0;
        if (best[0]) path_join(pick, sizeof pick, path, best);
    }
    if (str_ends_with_ci(pick, ".m3u")) {
        char first[PATH_MAX_LEN];
        if (duck_m3u_first(pick, first, sizeof first) != 0) first[0] = 0;
        str_copy(pick, sizeof pick, first);
    }
    str_copy(out, n, pick);
}

/* The game's id: from the disc image, RomM (title_id, 5.3+), or its PSP saves. */
static int rom_game_id(const local_rom *r, char *out, size_t n) {
    out[0] = 0;
    char name[256] = "";
    state_lock();
    cJSON *e = state_entry("roms", r->path);
    if (e) {
        str_copy(out, n, jget_str(e, "game_id", ""));
        str_copy(name, sizeof name, jget_str(e, "name", ""));
    }
    state_unlock();
    if (out[0]) return 0;

    /* A front end that lists its games' ids (PSFlyCast), then the disc
     * ("disc_id": "dreamcast" or "saturn"). RomM has no title id for these, so
     * it isn't asked. */
    const int saturn = !strcmp(r->map->disc_id, "saturn");
    if (r->map->game_ids[0] || !strcmp(r->map->disc_id, "dreamcast") || saturn) {
        char disc[PATH_MAX_LEN] = "";
        int ok = r->map->game_ids[0] && gameid_from_list(r->map->game_ids, r->map->root, r->path, out, n) == 0;
        if (!ok && saturn) {
            saturn_first_disc(r->path, disc, sizeof disc);
        } else if (!ok && dir_exists(r->path)) {
            DIR *d = opendir(r->path);
            struct dirent *de;
            while (d && (de = readdir(d)) && !disc[0])
                if (ext_in_list(de->d_name, ".gdi,.chd,.cue,.iso")) path_join(disc, sizeof disc, r->path, de->d_name);
            if (d) closedir(d);
        } else if (!ok) {
            str_copy(disc, sizeof disc, r->path);
        }
        if (!ok && (!disc[0] || (saturn ? gameid_saturn(disc, out, n) : gameid_dreamcast(disc, out, n)) != 0)) {
            out[0] = 0;
            return -1;
        }
        state_lock();
        e = state_entry("roms", r->path);
        if (e) jset_str(e, "game_id", out);
        state_unlock();
        LOGI("game id for %s is %s", path_basename(r->path), out);
        return 0;
    }

    char disc[PATH_MAX_LEN];
    str_copy(disc, sizeof disc, r->path);
    if (dir_exists(r->path)) { /* multi-file game: use its first disc image */
        DIR *d = opendir(r->path);
        struct dirent *de;
        disc[0] = 0;
        while (d && (de = readdir(d)) && !disc[0])
            if (ext_in_list(de->d_name, ".iso,.cso,.rvz,.wia,.gcm,.ciso,.wbfs,.cci,.3ds,.cxi,.cia,.chd,.xiso")) path_join(disc, sizeof disc, r->path, de->d_name);
        if (d) closedir(d);
    }
    const char *layout = r->map->save_layout;
    const int title = !strcmp(layout, "3ds") || !strcmp(layout, "wiiu"), nx = !strcmp(layout, "switch") || !strcmp(layout, "ryujinx") || !strcmp(layout, "nxslot"),
              x360 = !strcmp(layout, "x360"), xbox = x360 || !strcmp(layout, "xbox");
    int ok = 0, settled = 1;
    if (x360) { /* a GOD or STFS package has no XEX to read: RomM's save_target */
        ok = gameid_x360(r->path, out, n) == 0 || (disc[0] && gameid_x360(disc, out, n) == 0);
    } else if (xbox) {
        ok = gameid_xbox(r->path, out, n) == 0 || (disc[0] && gameid_xbox(disc, out, n) == 0);
    } else if (nx) {
        ok = switch_title(r->path, out, n) == 0 || switch_title_inside(r, out, n) == 0;
    } else if (title) {
        /* The front end's list first (a .wux can't be read without its disc
         * key), then the game file's header. */
        char lib[PATH_MAX_LEN];
        path_join(lib, sizeof lib, r->map->root, "library.json");
        ok = gameid_from_library(lib, layout, r->path, out, n) == 0 ||
             (!strcmp(layout, "3ds") && disc[0] && gameid_3ds(disc, out, n) == 0);
    } else if (!strcmp(layout, "ps2")) {
        ok = disc[0] && gameid_psx(disc, out, n) == 0; /* SYSTEM.CNF's BOOT2: "SLUS-21059" */
    } else if (!strcmp(layout, "folder")) {
        /* Cut short, it'd name some other folder, or none: no id, then
         * (game_file_problem says why). */
        ok = folder_game_name(r->path, out, n) < n && out[0];
    } else if (!strcmp(layout, "ps4")) {
        /* A disk image says nothing until the console has it mounted: its
         * name's word (or RomM's) is asked again until then. */
        const int image = r->map->console_games && gameid_ps_image(r->path, r->map->image_mounts, out, n) == 0;
        ok = image || gameid_ps4(r->path, out, n) == 0;
        if (r->map->console_games && !image && !dir_exists(r->path) && !str_ends_with_ci(r->path, ".pkg")) settled = 0;
    } else if (!strcmp(layout, "scummvm")) {
        /* ScummVM's target for it: ES-DE's .scummvm file, else scummvm.ini's entry for its folder. */
        char ini[PATH_MAX_LEN];
        path_join(ini, sizeof ini, r->map->root, "scummvm.ini");
        ok = gameid_scummvm(r->path, ini, out, n) == 0;
        settled = ok; /* added to ScummVM later: asked again */
    } else if (!strcmp(layout, "psvita")) {
        /* The save folder, not the title id: a title sharing another's saves
         * names it in param.sfo. Vita3K's installed copy has the last word. */
        char apps[PATH_MAX_LEN], tid[16];
        path_join(apps, sizeof apps, r->map->root, "ux0/app");
        const int rc = gameid_vita(r->path, apps, tid, sizeof tid, out, n);
        ok = rc >= 0;
        settled = rc == 0; /* a .pkg not installed yet: asked again once it is */
    } else if (!strcmp(layout, "ps3")) {
        /* A disc image (any name: RPCS3 doesn't mind) or a game folder. */
        ok = gameid_ps3(r->path, out, n) == 0 || (disc[0] && gameid_ps3(disc, out, n) == 0);
    } else {
        ok = disc[0] && (!strcmp(layout, "psp") ? gameid_psp(disc, out, n) : gameid_dolphin(disc, out, n)) == 0;
    }
    /* RomM's title id, "MONKEY", isn't a ScummVM target or a MAME set. */
    if (!ok && strcmp(layout, "scummvm") != 0 && strcmp(layout, "folder") != 0) {
        char api[64];
        long st = 0;
        snprintf(api, sizeof api, "/api/roms/%d", r->rom_id);
        cJSON *rom = romm_call("GET", api, NULL, &st);
        if (st == 404) forget_gone_rom(r);
        /* An Xbox or 360 game's save folder is RomM's save_target, "4D530004"
         * (an Xbox title id is "MS-004"). */
        const char *tid = jget_str(rom, xbox ? "save_target" : "title_id", "");
        size_t o = 0;
        for (; *tid && o + 1 < n; tid++) if (isalnum((unsigned char)*tid)) out[o++] = (char)toupper((unsigned char)*tid);
        out[o] = 0;
        ok = title || nx ? o == 16 : xbox ? o == 8 : o >= 4;
        if (!strcmp(layout, "psvita")) settled = 0; /* RomM's TITLE_ID, maybe not where it saves */
        /* A PS2 serial keeps its dash, as the saves on a card name it. */
        if (!strcmp(layout, "ps2") && o == 9 && o + 1 < n) {
            memmove(out + 5, out + 4, 6);
            out[4] = '-';
        }
        cJSON_Delete(rom);
    }
    if (!ok && !strcmp(r->map->save_layout, "psp")) {
        if (!name[0]) path_stem(name, sizeof name, r->path);
        ok = psp_id_from_saves(r, name, out, n) == 0;
    }
    if (!ok) {
        out[0] = 0;
        return -1;
    }
    if (!settled) return 0;
    state_lock();
    e = state_entry("roms", r->path);
    if (e) jset_str(e, "game_id", out);
    state_unlock();
    LOGI("game id for %s is %s", path_basename(r->path), out);
    return 0;
}

/* ---- GameCube: the form RomM keeps a game's saves in ----
 * RomM is the authority: a game's saves go up in the form they're there in.
 *   zip   the game's .gci files zipped (this app's own form, and the default)
 *   gci   a single .gci, as other apps send it
 *   card  a whole memory card (.raw), as Dolphin keeps one: this console's
 *         saves for the game are put on a copy of RomM's card (kept in
 *         gccards/<rom id>.raw), so the card's other saves stay as they are. */

static const char *gc_form_of_name(const char *file_name) {
    if (str_ends_with_ci(file_name, ".gci")) return "gci";
    if (ext_in_list(file_name, ".raw,.gcp,.mcp")) return "card";
    return "zip";
}

static void gc_card_cache(int rom_id, char *out, size_t n) {
    char dir[PATH_MAX_LEN];
    path_join(dir, sizeof dir, plat_data_dir(), "gccards");
    snprintf(out, n, "%s/%d.raw", dir, rom_id);
}

static void gc_form_get(const local_rom *r, char *form, size_t n, char *name, size_t nn) {
    state_lock();
    cJSON *e = state_entry("roms", r->path);
    str_copy(form, n, e ? jget_str(e, "gc_form", "zip") : "zip");
    if (name) str_copy(name, nn, e ? jget_str(e, "gc_name", "") : "");
    state_unlock();
}

static void gc_form_set(const local_rom *r, const char *form, const char *name) {
    state_lock();
    cJSON *e = state_entry("roms", r->path);
    if (e) {
        jset_str(e, "gc_form", form);
        if (name && name[0]) jset_str(e, "gc_name", name);
    }
    state_unlock();
}

/* Fetches a save's content without telling RomM this console has it. */
static int gc_fetch(int save_id, const char *dest) {
    char api[64];
    snprintf(api, sizeof api, "/api/saves/%d/content", save_id);
    http_resp resp;
    mkdir_parent(dest);
    if (romm_download(api, dest, NULL, NULL, &resp) != 0) {
        LOGW("save %d: %s", save_id, resp.error);
        unlink(dest);
        return -1;
    }
    return 0;
}

static int gc_is_card_file(const char *path) {
    size_t len = 0;
    char *data = read_file(path, &len);
    gc_card card;
    int ok = data && gc_card_open(&card, (const unsigned char *)data, len) == 0;
    if (ok) gc_card_free(&card);
    free(data);
    return ok;
}

/* Which form RomM has the game's saves in: its newest one in this console's
 * slot, or else its newest one anywhere. For a card, a copy of it is kept
 * here so this console's saves can be put on it. */
static void gc_learn_form(const scan_ctx *c, const local_rom *r) {
    char api[64];
    snprintf(api, sizeof api, "/api/saves?rom_id=%d", r->rom_id);
    long st = 0;
    cJSON *all = romm_call("GET", api, NULL, &st);
    const cJSON *s, *mine = NULL, *any = NULL;
    cJSON_ArrayForEach(s, (st == 200 ? all : NULL)) {
        if ((int)jget_num(s, "rom_id", 0) != r->rom_id) continue;
        const char *up = jget_str(s, "updated_at", "");
        if (!any || strcmp(up, jget_str(any, "updated_at", "")) > 0) any = s;
        if (!strcmp(jget_str(s, "slot", ""), c->slot) && (!mine || strcmp(up, jget_str(mine, "updated_at", "")) > 0))
            mine = s;
    }
    const cJSON *pick = mine ? mine : any;
    if (!pick && st == 200) { /* nothing on RomM: this app's own form, no card kept */
        char cache[PATH_MAX_LEN];
        gc_card_cache(r->rom_id, cache, sizeof cache);
        unlink(cache);
        gc_form_set(r, "zip", NULL);
    }
    if (pick) {
        /* RomM stamps the names it keeps: "MemoryCardA.USA [2026-10-14_16-39-01].raw". */
        char name[256];
        str_copy(name, sizeof name, jget_str(pick, "file_name", ""));
        char *open = strrchr(name, '['), *close = open ? strchr(open, ']') : NULL;
        if (open && close && open > name && open[-1] == ' ') memmove(open - 1, close + 1, strlen(close + 1) + 1);
        const char *form = gc_form_of_name(name);
        char was[8];
        gc_form_get(r, was, sizeof was, NULL, 0);
        if (strcmp(was, form) != 0) LOGI("%s: RomM keeps its saves as %s (%s)", path_basename(r->path), form, name);
        gc_form_set(r, form, name);
        char cache[PATH_MAX_LEN];
        gc_card_cache(r->rom_id, cache, sizeof cache);
        if (strcmp(form, "card") != 0) unlink(cache); /* RomM keeps no card for it now */
        if (!strcmp(form, "card") && !file_exists(cache) && gc_fetch((int)jget_num(pick, "id", 0), cache) == 0 &&
            !gc_is_card_file(cache)) {
            LOGW("%s: RomM's save %s isn't a GameCube memory card", path_basename(r->path), name);
            unlink(cache);
        }
    }
    cJSON_Delete(all);
}

/* .gci files taken off a card. */
typedef struct {
    unsigned char *g[32];
    size_t n[32];
    int count;
} gc_list;

static void gc_keep(const unsigned char *g, size_t n, void *ud) {
    gc_list *l = ud;
    if (l->count >= 32 || !(l->g[l->count] = malloc(n))) return;
    memcpy(l->g[l->count], g, n);
    l->n[l->count++] = n;
}

static void gc_list_free(gc_list *l) {
    for (int k = 0; k < l->count; k++) free(l->g[k]);
    l->count = 0;
}

/* RomM's card with this console's saves for the game on it, in place of the
 * card's own. Unchanged saves leave the card exactly as RomM has it. */
static int gc_virtual_card(int rom_id, const bundle *b, unsigned char **out, size_t *out_n) {
    char cache[PATH_MAX_LEN];
    gc_card_cache(rom_id, cache, sizeof cache);
    size_t len = 0;
    char *raw = read_file(cache, &len);
    gc_card card;
    if (!raw || gc_card_open(&card, (const unsigned char *)raw, len) != 0) {
        free(raw);
        return -1;
    }
    free(raw);
    /* Same saves, same bytes (where each sits on the card aside)? */
    gc_list on_card = {0};
    gc_card_saves(&card, b->game_id, gc_keep, &on_card);
    int same = on_card.count == b->n;
    for (int i = 0; same && i < b->n; i++) {
        size_t gl = 0;
        char *g = read_file(b->files[i].path, &gl);
        int match = 0;
        for (int k = 0; g && k < on_card.count && !match; k++)
            match = on_card.n[k] == gl && !memcmp(on_card.g[k], g, 0x36) &&
                    !memcmp(on_card.g[k] + 0x38, g + 0x38, gl - 0x38);
        same = match;
        free(g);
    }
    gc_list_free(&on_card);
    int rc = 0;
    if (!same) {
        gc_card_remove(&card, b->game_id);
        for (int i = 0; i < b->n && rc == 0; i++) {
            size_t gl = 0;
            char *g = read_file(b->files[i].path, &gl);
            if (!g || gc_card_put(&card, (const unsigned char *)g, gl) != 0) {
                LOGW("%s doesn't fit on RomM's memory card", b->files[i].name);
                rc = -1;
            }
            free(g);
        }
    }
    if (rc == 0) {
        *out = card.data;
        *out_n = card.size;
        card.data = NULL;
    }
    gc_card_free(&card);
    return rc;
}

/* The one .gci that goes up when RomM keeps a single one: the same save as
 * RomM's, or the newest. */
static int gc_pick_gci(const bundle *b, const char *server_name, char *out, size_t n) {
    time_t best = 0;
    out[0] = 0;
    for (int i = 0; i < b->n; i++)
        if (server_name && !strcmp(b->files[i].name, server_name)) {
            str_copy(out, n, b->files[i].path);
            return 0;
        }
    for (int i = 0; i < b->n; i++) {
        time_t t = file_mtime(b->files[i].path);
        if (!out[0] || t > best) {
            best = t;
            str_copy(out, n, b->files[i].path);
        }
    }
    return out[0] ? 0 : -1;
}

/* The unit sigil makes of a PS2 game's saves; 0 with *unit NULL when it has none. */
static int ps2_unit(const local_rom *r, const char *serial, unsigned char **unit, size_t *len, char hash[33],
                    char name[256], char identity[33]) {
    ps2_cards pc;
    ps2_cards_for(r, &pc);
    return ps2card_collect(&pc, r->path, serial, unit, len, hash, name, identity);
}

/* Its hash, name and identity, kept per game while the files it's made of stay
 * as they are: making it reads the whole card. */
static void ps2_unit_hash(const local_rom *r, const bundle *b, char hash[33], char name[256], char identity[33]) {
    ps2_cards pc;
    ps2_cards_for(r, &pc);
    char key[640], card[PATH_MAX_LEN + 32];
    snprintf(key, sizeof key, "%lld:%lld:%d:%s:%s", (long long)b->mtime, (long long)b->size, b->n, pc.slot[0], pc.slot[1]);
    /* Kept per card, not per game file: emulators playing one file through
     * a mount each have their own card, and would undo each other's. */
    snprintf(card, sizeof card, "%s#%s", b->dir, b->game_id);
    state_lock();
    cJSON *e = state_entry("ps2_units", card);
    /* An entry from before identities were kept is made again. */
    int fresh = e && !strcmp(jget_str(e, "ps2_key", ""), key) && jget_str(e, "ps2_identity", "")[0];
    if (fresh) {
        str_copy(hash, 33, jget_str(e, "ps2_hash", ""));
        str_copy(name, 256, jget_str(e, "ps2_name", ""));
        str_copy(identity, 33, jget_str(e, "ps2_identity", ""));
    }
    state_unlock();
    if (fresh) return;
    unsigned char *unit = NULL;
    size_t len = 0;
    if (ps2card_collect(&pc, r->path, b->game_id, &unit, &len, hash, name, identity) != 0) hash[0] = identity[0] = 0;
    free(unit);
    state_lock();
    e = hash[0] ? state_entry_ensure("ps2_units", card) : NULL;
    if (e) {
        jset_str(e, "ps2_key", key);
        jset_str(e, "ps2_hash", hash);
        jset_str(e, "ps2_name", name);
        jset_str(e, "ps2_identity", identity);
    }
    state_unlock();
}

/* The saves RomM's copy holds, as of the last sync: their identity, and the
 * hash RomM has for its copy. The same saves with other timestamps (another
 * console's _pcsx2_index) make another unit, so they're told apart by
 * identity, and RomM is given its own hash for them. */
static void ps2_note_synced(const local_rom *r, const char *identity, const char *server_hash) {
    if (!identity[0] || !server_hash || !server_hash[0]) return;
    state_lock();
    cJSON *e = state_entry("roms", r->path);
    if (e) {
        jset_str(e, "ps2_synced_identity", identity);
        jset_str(e, "ps2_synced_hash", server_hash);
    }
    state_unlock();
}

static void ps2_hash_for_romm(const local_rom *r, const char *identity, char hash[33]) {
    state_lock();
    cJSON *e = state_entry("roms", r->path);
    if (e && identity[0] && !strcmp(jget_str(e, "ps2_synced_identity", ""), identity))
        str_copy(hash, 33, jget_str(e, "ps2_synced_hash", hash));
    state_unlock();
}

static void fill_bundle_file(local_file *f, const scan_ctx *c, const local_rom *r, const bundle *b) {
    memset(f, 0, sizeof *f);
    snprintf(f->path, sizeof f->path, "%s#%s", b->dir, b->game_id);
    f->rom_id = r->rom_id;
    f->map = r->map;
    f->rom = r;
    f->is_bundle = 1;
    str_copy(f->game_id, sizeof f->game_id, b->game_id);
    bundle_slot(c, r->map, f->slot, sizeof f->slot);
    f->mtime = b->mtime;
    f->size = b->size;
    if (!strcmp(r->map->save_layout, "switch") || !strcmp(r->map->save_layout, "ryujinx")) {
        bundle_hashes(b, f->hash, f->user_hash);
        f->device_only = bundle_device_only(b);
    } else {
        bundle_hash(b, f->hash);
    }
    if (!strcmp(r->map->save_layout, "ps2")) {
        char identity[33];
        ps2_unit_hash(r, b, f->hash, f->upload_name, identity); /* no hash: not sent (scan_bundles) */
        str_copy(f->ps2_identity, sizeof f->ps2_identity, identity);
        ps2_hash_for_romm(r, identity, f->hash);
    } else if (!strcmp(r->map->save_layout, "psp") || !strcmp(r->map->save_layout, "ps3")) {
        snprintf(f->upload_name, sizeof f->upload_name, "%s.zip", b->game_id);
    } else if (!strcmp(r->map->save_layout, "switch") || !strcmp(r->map->save_layout, "ryujinx") || !strcmp(r->map->save_layout, "nxslot") ||
               !strcmp(r->map->save_layout, "xbox") ||
               !strcmp(r->map->save_layout, "x360") || !strcmp(r->map->save_layout, "psvita") ||
               !strcmp(r->map->save_layout, "ps4") || !strcmp(r->map->save_layout, "folder") ||
               !strcmp(r->map->save_layout, "scummvm")) {
        snprintf(f->upload_name, sizeof f->upload_name, "%s.zip", b->game_id);
    } else if (!strcmp(r->map->save_layout, "3ds") || !strcmp(r->map->save_layout, "wiiu")) {
        /* As RomM's save units name them: the title id's low half. */
        snprintf(f->upload_name, sizeof f->upload_name, "%s.zip", strlen(b->game_id) == 16 ? b->game_id + 8 : b->game_id);
        for (char *p = f->upload_name; *p; p++) *p = (char)tolower((unsigned char)*p);
    } else {
        char stem[200];
        path_stem(stem, sizeof stem, r->path);
        snprintf(f->upload_name, sizeof f->upload_name, "%s.zip", stem);
    }
    if (strcmp(r->map->save_layout, "gci") != 0) return;
    /* In the form RomM has it: the hash RomM would give what we'd send. */
    char form[8], name[256];
    gc_form_get(r, form, sizeof form, name, sizeof name);
    if (!strcmp(form, "gci") && gc_pick_gci(b, name, f->gc_file, sizeof f->gc_file) == 0) {
        str_copy(f->gc_form, sizeof f->gc_form, "gci");
        md5_file_hex(f->gc_file, f->hash);
        str_copy(f->upload_name, sizeof f->upload_name, name[0] ? name : path_basename(f->gc_file));
    } else if (!strcmp(form, "card")) {
        unsigned char *card = NULL;
        size_t n = 0;
        str_copy(f->gc_form, sizeof f->gc_form, "card");
        if (gc_virtual_card(r->rom_id, b, &card, &n) == 0) {
            md5_hex(card, n, f->hash);
            free(card);
        } else {
            f->hash[0] = 0; /* no card to put them on: not sent (scan_bundles) */
        }
        str_copy(f->upload_name, sizeof f->upload_name, name[0] ? name : "MemoryCardA.raw");
    }
}

/* A bundle's folder for the watcher (watch.c), once. Caller holds state_lock. */
static void watch_bundle_dir(const char *dir) {
    const cJSON *d;
    if (!dir[0]) return;
    cJSON_ArrayForEach(d, g_bundle_roots_next) if (cJSON_IsString(d) && !strcmp(d->valuestring, dir)) return;
    cJSON_AddItemToArray(g_bundle_roots_next, cJSON_CreateString(dir));
}

static void scan_bundles(scan_ctx *c) {
    for (int i = 0; i < c->nroms; i++) {
        const local_rom *r = &c->roms[i];
        if (!r->rules.sync_saves || !bundle_supported(r->map->save_layout)) continue;
        char id[GAME_ID_MAX];
        bundle b;
        if (rom_game_id(r, id, sizeof id) != 0) continue;
        ps2_own_card(r, id);
        if (console_game_open(r, id)) {
            LOGD("%s is open: its save data waits until it's closed", id);
            continue;
        }
        if (bundle_for_rom(r, id, &b) != 0) continue;
        /* An Xbox image's save folder is our own copy: the sync once xemu closes sees its changes. */
        if (strcmp(r->map->save_layout, "xbox") != 0 || dir_exists(b.base)) {
            state_lock();
            watch_bundle_dir(b.dir);
            watch_bundle_dir(b.dir2); /* a device save changes on its own too */
            state_unlock();
        }
        if (!strcmp(r->map->save_layout, "gci")) gc_learn_form(c, r);
        if (b.n > 0) {
            local_file f;
            fill_bundle_file(&f, c, r, &b);
            /* Another emulator's copy of the game already here: the one saved
             * last goes up (a leftover RomM never saw doesn't beat one it
             * knows, nor a device save alone one with the user's), and the
             * other gets it after (share_bundle_saves). */
            int at = -1;
            for (int k = 0; k < c->nsaves && at < 0; k++)
                if (c->saves[k].rom_id == r->rom_id && !strcmp(c->saves[k].slot, f.slot)) at = k;
            if (!f.hash[0]) {
                if (strcmp(r->map->save_layout, "ps2") != 0) /* ps2card logged why */
                    LOGW("%s: its saves can't go on RomM's memory card yet", path_basename(r->path));
            } else if (at < 0) {
                add_file(&c->saves, &c->nsaves, &c->capsaves, &f);
            } else if (c->saves[at].is_bundle && !strcmp(c->saves[at].map->save_layout, r->map->save_layout) &&
                       (f.device_only != c->saves[at].device_only
                            ? !f.device_only
                            : beats(counts(f.path, f.map, f.mtime), f.mtime,
                                    counts(c->saves[at].path, c->saves[at].map, c->saves[at].mtime), c->saves[at].mtime))) {
                c->saves[at] = f;
            }
        }
        bundle_free(&b);
    }
}

/* RomM's upload limit, as its 413 gives it ("Request body exceeds the
 * maximum allowed size of 536870912 bytes"): a save zip over it isn't sent.
 * Kept a day, as the server's admin can raise it (MAX_ASSET_UPLOAD_SIZE_BYTES
 * in RomM's environment) and nothing says when they have. 0 when unknown,
 * which a reverse proxy's 413 leaves it. */
#define UPLOAD_LIMIT_KEEP_SEC (24 * 3600)

static int64_t upload_limit(void) {
    state_lock();
    const cJSON *s = state_section("server");
    const double limit = jget_num(s, "upload_limit", 0), at = jget_num(s, "upload_limit_at", 0);
    state_unlock();
    return limit > 0 && (double)time(NULL) - at < UPLOAD_LIMIT_KEEP_SEC ? (int64_t)limit : 0;
}

static void learn_upload_limit(const cJSON *reply) {
    static const char said[] = "maximum allowed size of ";
    const char *at = strstr(jget_str(reply, "detail", ""), said);
    const long long limit = at ? strtoll(at + sizeof said - 1, NULL, 10) : 0;
    if (limit <= 0) return;
    state_lock();
    cJSON *s = state_section("server");
    jset_num(s, "upload_limit", (double)limit);
    jset_num(s, "upload_limit_at", (double)time(NULL));
    state_unlock();
}

/* A GameCube save from RomM that's a memory card or a single .gci: the
 * game's saves on it replace the game's .gci files here. 1 when placed, 0
 * when it's neither (a zip), -1 when it can't be used. The bundle is listed
 * again. */
static int gc_place(const local_rom *r, bundle *b, const char *file) {
    size_t len = 0;
    char *data = read_file(file, &len);
    if (!data) return -1;
    const unsigned char *u = (const unsigned char *)data;
    gc_card card;
    int rc = 0;
    if (gc_card_open(&card, u, len) == 0) {
        gc_list on_card = {0};
        gc_card_saves(&card, b->game_id, gc_keep, &on_card);
        if (on_card.count) {
            for (int i = 0; i < b->n; i++) unlink(b->files[i].path);
            mkdir_p(b->dir);
        } else {
            LOGI("RomM's memory card has no saves for %s: keeping this console's", b->game_id);
        }
        for (int k = 0; k < on_card.count; k++) {
            char name[256], path[PATH_MAX_LEN];
            gc_gci_name(on_card.g[k], name, sizeof name);
            path_join(path, sizeof path, b->dir, name);
            if (write_file_atomic(path, on_card.g[k], on_card.n[k]) != 0) rc = -1;
        }
        gc_list_free(&on_card);
        gc_card_free(&card);
        char cache[PATH_MAX_LEN];
        gc_card_cache(r->rom_id, cache, sizeof cache);
        mkdir_parent(cache);
        if (rc == 0) rc = copy_file(file, cache) == 0 ? 1 : -1;
        if (rc > 0) gc_form_set(r, "card", NULL);
    } else if (gc_gci_valid(u, len)) {
        /* Over the same save here, or beside the others. */
        char path[PATH_MAX_LEN] = "";
        for (int i = 0; i < b->n && !path[0]; i++) {
            size_t gl = 0;
            char *g = read_file(b->files[i].path, &gl);
            if (g && gl >= GC_DENTRY && gc_gci_same_save((const unsigned char *)g, u)) str_copy(path, sizeof path, b->files[i].path);
            free(g);
        }
        if (!path[0]) {
            char name[256];
            gc_gci_name(u, name, sizeof name);
            mkdir_p(b->dir);
            path_join(path, sizeof path, b->dir, name);
        }
        rc = write_file_atomic(path, u, len) == 0 ? 1 : -1;
        if (rc > 0) gc_form_set(r, "gci", NULL);
    }
    free(data);
    if (rc > 0) {
        char id[GAME_ID_MAX];
        str_copy(id, sizeof id, b->game_id);
        bundle_free(b);
        if (bundle_for_rom(r, id, b) != 0) rc = -1;
    }
    return rc;
}

static int notify_on(void);

/* The game's name for a toast: RomM's, else its file's. */
static void game_name(const local_rom *r, char *out, size_t n) {
    state_lock();
    const cJSON *e = state_entry("roms", r->path);
    str_copy(out, n, e ? jget_str(e, "name", "") : "");
    state_unlock();
    if (!out[0]) path_stem(out, n, r->path);
}

/* ---- game files a save can't be placed for ----
 * A game whose id can't be read from its file (a copy cut short on the RomM
 * server, a damaged image) can't have its save put where the emulator looks
 * for it. Syncing again won't mend that, a whole copy will: it's said once
 * for the file as it is, then the game's save is skipped quietly. */

static void size_text(char *out, size_t n, uint64_t bytes) {
    if (bytes >= 1000000000ull) snprintf(out, n, "%.1f GB", (double)bytes / 1e9);
    else snprintf(out, n, "%d MB", (int)(bytes / 1000000ull));
}

/* Whether the file's trouble was said already, as it is now; it is from here on. */
static int said_unreadable(const char *path) {
    char now[48];
    snprintf(now, sizeof now, "%lld:%lld", (long long)file_size(path), (long long)file_mtime(path));
    state_lock();
    cJSON *e = state_entry("roms", path);
    const int said = e && !strcmp(jget_str(e, "unreadable", ""), now);
    if (e && !said) {
        jset_str(e, "unreadable", now);
        state_save();
    }
    state_unlock();
    return said;
}

int game_file_problem(const char *path, const char *layout, char *out, size_t n) {
    uint64_t need = 0, have = 0;
    char name[GAME_ID_MAX];
    out[0] = 0;
    if (!strcmp(layout, "folder") && folder_game_name(path, name, sizeof name) >= sizeof name) {
        snprintf(out, n, "its name is over %d characters: rename it on your RomM server", GAME_ID_MAX - 1);
        return 1;
    }
    if (strcmp(layout, "xbox") != 0 || dir_exists(path) || gameid_xbox_short(path, &need, &have) != 1) return 0;
    char got[24], all[24];
    size_text(got, sizeof got, have);
    size_text(all, sizeof all, need);
    snprintf(out, n, "the game file is incomplete (%s of %s): replace it on your RomM server, then download it again", got,
             all);
    said_unreadable(path);
    return 1;
}

static void say_unreadable(const local_rom *r) {
    if (said_unreadable(r->path)) return;
    char why[256], name[256];
    if (!game_file_problem(r->path, r->map->save_layout, why, sizeof why))
        str_copy(why, sizeof why, "its game id can't be read from its file");
    LOGE("%s: its save can't sync, %s", path_basename(r->path), why);
    events_add("save", "failed", r->rom_id, r->path, emu_name(r->map), "Game file unreadable");
    if (!notify_on()) return;
    game_name(r, name, sizeof name);
    plat_notify("%s: %s\nIts saves can't sync: %s", plat_product(), name, why);
}

/* A newer save that can't go onto an emulator while it's open: said once a
 * game and emulator (again after 15 minutes), so nobody plays on the old one
 * without knowing. */
static void say_save_waits(const local_rom *r) {
    static struct { int rom_id; char profile[64]; time_t at; } told[32];
    static int next;
    /* The console's own games have nothing to close but themselves. */
    const char *what = r->map->console_games ? "the game" : r->map->profile_name;
    LOGI("%s: its save comes down once %s is closed", path_basename(r->path), what);
    const time_t now = time(NULL);
    for (int i = 0; i < 32; i++)
        if (told[i].rom_id == r->rom_id && !strcmp(told[i].profile, r->map->profile_id) && now - told[i].at < 15 * 60) return;
    const int at = next++ % 32;
    told[at].rom_id = r->rom_id;
    str_copy(told[at].profile, sizeof told[at].profile, r->map->profile_id);
    told[at].at = now;
    if (!notify_on()) return;
    char name[256];
    game_name(r, name, sizeof name);
    plat_notify("%s: %s\nIts newer save comes down once %s is closed", plat_product(), name, what);
}

/* A save that waits for its game to run once in the emulator (Ryujinx): said
 * once a run, for each game. */
static void say_start_once(const local_rom *r) {
    static int told[64], ntold;
    for (int i = 0; i < ntold; i++)
        if (told[i] == r->rom_id) return;
    if (ntold < 64) told[ntold++] = r->rom_id;
    char name[256];
    game_name(r, name, sizeof name);
    if (r->map->console_games) {
        /* The console makes a game's save data, and keeps count of it: RomM's
         * only ever goes over one it made. */
        LOGI("%s: RomM's save waits until the game has saved once on this console", name);
        if (notify_on()) plat_notify("%s: save once in %s\nThen RomM's save comes down", plat_product(), name);
        return;
    }
    LOGI("%s: RomM's save waits until %s has run it once", name, r->map->profile_name);
    if (notify_on()) plat_notify("%s: start %s once in %s\nThen its save comes down", plat_product(), name, r->map->profile_name);
}

/* An emulator that resumes a game where it was left (quick resume) puts the
 * game's memory back as it was, with the save the game read back then: a save
 * that came in since only shows after a fresh boot, and the game's next save
 * writes the old progress over it. So whenever the game's save is replaced,
 * its resume states there go to the backups. */
static void drop_resume(const scan_ctx *c, const local_rom *r) {
    if (!r || !r->map->resume_states[0]) return;
    char dir[PATH_MAX_LEN], list[256], *save = NULL;
    if (!expected_dir(r, 1, dir, sizeof dir)) str_copy(dir, sizeof dir, r->map->state_dir);
    const char *vars[21];
    name_vars(r, "", vars);
    str_copy(list, sizeof list, r->map->resume_states);
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        char name[256], path[PATH_MAX_LEN];
        str_template(name, sizeof name, t, vars);
        if (!name[0] || name[0] == '.' || name[0] == '_' || strchr(name, '{')) continue;
        path_join(path, sizeof path, dir, name);
        if (!file_exists(path)) continue;
        backup_file(c, path, r->rom_id);
        if (unlink(path) == 0) {
            LOGI("%s: set aside %s's resume state %s, so the new save loads", path_basename(r->path),
                 r->map->profile_name, name);
        }
    }
}

/* The emulators a save went to in this sync, for its toast ("now in
 * RetroArch and Crux2"); bundles counts those also counted as downloads. */
static char g_shared_to[200];
static int g_shared, g_shared_bundles;

static void note_shared(const profile_map *to, int bundle) {
    g_shared++;
    g_shared_bundles += bundle;
    const char *name = to->profile_name;
    size_t l = strlen(name);
    if (!l) return;
    for (const char *p = g_shared_to; (p = strstr(p, name)); p += l)
        if ((p == g_shared_to || p[-1] == '|') && (p[l] == '|' || !p[l])) return;
    const size_t o = strlen(g_shared_to);
    snprintf(g_shared_to + o, sizeof g_shared_to - o, "%s%s", o ? "|" : "", name);
}

/* A PS2 save from RomM (sigil's card, or a zip of save folders) onto the slot
 * cards in place of the game's saves there. 1 when placed, -1 when not. The
 * bundle is listed again. */
static int ps2_place(const local_rom *r, bundle *b, const char *file) {
    if (!emulator_closed(r->map)) {
        say_save_waits(r);
        return -1;
    }
    size_t len = 0;
    char *data = read_file(file, &len);
    ps2_cards pc;
    ps2_cards_for(r, &pc);
    /* The card in slot 1 not there yet: made blank first, as the emulator would,
     * or sigil puts the save on the card in slot 2. */
    char slot1[PATH_MAX_LEN];
    if (pc.dir[0] && pc.slot[0][0] && !strchr(pc.slot[0], '/')) {
        path_join(slot1, sizeof slot1, pc.dir, pc.slot[0]);
        if (!file_exists(slot1) && !dir_exists(slot1) && ps2card_blank(slot1) == 0)
            LOGI("%s: made its memory card, %s", path_basename(r->path), pc.slot[0]);
    }
    int rc = data && pc.dir[0] && ps2card_restore(&pc, r->path, b->game_id, (const unsigned char *)data, len) == 0 ? 1 : -1;
    free(data);
    if (rc > 0) {
        char id[GAME_ID_MAX];
        str_copy(id, sizeof id, b->game_id);
        bundle_free(b);
        if (bundle_for_rom(r, id, b) != 0) rc = -1;
    }
    return rc;
}

/* A save this device has no record of (a fresh install, or the two meeting
 * for the first time) that is RomM's copy as it stands. RomM hashes the whole
 * file it keeps, our hash leaves out what isn't the save (DeSmuME's footer),
 * and without a record nothing says the two are one save; so it came down
 * again, backup and all, to change nothing. Taken as the file is on disk, and
 * as it would go up (hash, when the caller has that already). */
static int same_as_romm(const char *path, const char *hash, const char *server_hash) {
    char raw[33] = "", sent[33] = "";
    if (!server_hash || !server_hash[0] || !file_exists(path)) return 0;
    state_lock();
    const int known = state_entry("saves", path) != NULL;
    state_unlock();
    if (known || md5_file_hex(path, raw) != 0) return 0;
    if (!strcmp(raw, server_hash)) return 1;
    if (!hash) hash = save_md5(path, sent) == 0 ? sent : "";
    return !strcmp(hash, server_hash);
}

/* Written down as synced with RomM's save_id, nothing moved; and RomM told
 * this device has it, as a download's confirmation does, or the first change
 * made here would meet "a newer save since your last sync". */
static void synced_as_is(const scan_ctx *c, const local_file *f, int save_id, const char *hash) {
    char api[64];
    record_save(f, save_id, hash, hash);
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "device_id", c->device_id);
    cJSON_AddStringToObject(body, "content_hash", hash);
    snprintf(api, sizeof api, "/api/saves/%d/downloaded", save_id);
    long st = 0;
    cJSON_Delete(romm_call("POST", api, body, &st));
    cJSON_Delete(body);
    if (st != 200) LOGW("RomM didn't take the confirmation for save %d (HTTP %ld)", save_id, st);
    LOGI("%s is RomM's save %d already: synced, nothing moved", f->path, save_id);
}

/* Downloads a save zip and unpacks it over the game's current files. With
 * record set, the result counts as synced; a manual restore leaves it to upload.
 * -2: it came down, but none of it is the game's here (state "unplaced");
 * -3: that version did so before, and isn't tried again. A newer one is.
 * 1: never synced here, and it holds the very files here: synced as they are. */
static int do_download_bundle(const scan_ctx *c, int save_id, const local_rom *r, const char *slot, int session_id,
                              const char *server_hash, int record) {
    char id[GAME_ID_MAX], api[256], zip[PATH_MAX_LEN], tmpdir[PATH_MAX_LEN];
    bundle b;
    if (xbox_image(r) && !emulator_closed(r->map)) {
        /* xemu would go on writing to the disk it has open, and lose this one. */
        say_save_waits(r);
        return -1;
    }
    if (rom_game_id(r, id, sizeof id) == 0 && console_game_open(r, id)) {
        say_save_waits(r); /* the console writes its save data while the game runs */
        return -1;
    }
    if (rom_game_id(r, id, sizeof id) != 0 || bundle_for_rom(r, id, &b) != 0) {
        LOGE("no game id for %s, cannot place its save", path_basename(r->path));
        return -1;
    }
    if (bundle_waits(&b)) {
        /* Ryujinx gives a game its save folder the first time it runs it,
         * prospero-win its Wine prefix: RomM's save waits for that. Neither
         * Ryujinx's index nor a prefix is ours to make. */
        say_start_once(r);
        bundle_free(&b);
        return -3;
    }
    char unplaced[PATH_MAX_LEN + 32], version[64];
    snprintf(unplaced, sizeof unplaced, "%s#%s", b.dir, id);
    snprintf(version, sizeof version, "%d|%s", save_id, server_hash ? server_hash : "");
    if (record) {
        state_lock();
        const int tried = !strcmp(jget_str(state_entry("unplaced", unplaced), "save", ""), version);
        state_unlock();
        if (tried) {
            bundle_free(&b);
            return -3;
        }
    }
    char *dev = url_q(c->device_id);
    if (record) {
        /* optimistic=false: RomM counts the save as on this console once
         * /downloaded confirms it's written, not as soon as it's served. */
        int o = snprintf(api, sizeof api, "/api/saves/%d/content?device_id=%s&optimistic=false", save_id, dev);
        if (session_id) snprintf(api + o, sizeof api - (size_t)o, "&session_id=%d", session_id);
    } else {
        snprintf(api, sizeof api, "/api/saves/%d/content", save_id);
    }
    free(dev);
    snprintf(zip, sizeof zip, "%s/tmp/save-%d.zip", plat_data_dir(), save_id);
    snprintf(tmpdir, sizeof tmpdir, "%s/tmp/unpack-%d", plat_data_dir(), save_id);
    http_resp resp;
    int rc = -1;
    if (romm_download(api, zip, NULL, NULL, &resp) != 0) {
        LOGE("download of save %d failed: %s", save_id, resp.error);
        goto out;
    }
    if (r->map->console_games && !zip_has_save_image(zip)) {
        /* Another kind of save under the same title id (an emulator's, files
         * out in the open): the console can't read it, and it would take the
         * place of one it can. */
        LOGE("save %d isn't the console's own save data for %s: left on RomM", save_id, id);
        if (record) {
            state_lock();
            jset_str(state_entry_ensure("unplaced", unplaced), "save", version);
            state_unlock();
        }
        rc = -2;
        goto out;
    }
    char other[64];
    if (bundle_other_ids(&b, zip, tmpdir, other, sizeof other) == 0 && other[0]) {
        /* Folders under another title id: the game's too, from now on. Listed
         * again first, so what's here under that id is backed up below. */
        save_ids_learn(id, other);
        bundle_free(&b);
        if (bundle_for_rom(r, id, &b) != 0) goto out;
    }
    if (record && b.n > 0 && strcmp(r->map->save_layout, "ps2") != 0) {
        /* Never synced here, and RomM's zip is these very files: a fresh
         * install that hadn't learned the other title ids its saves go by
         * (just above). Nothing to back up, nothing to put in place. */
        char key[PATH_MAX_LEN + 32], theirs[33];
        snprintf(key, sizeof key, "%s#%s", b.dir, b.game_id);
        state_lock();
        const int known = state_entry("saves", key) != NULL;
        state_unlock();
        if (!known && zip_content_hash(zip, theirs) == 0) {
            local_file f;
            fill_bundle_file(&f, c, r, &b);
            if (!strcmp(f.hash, theirs)) {
                str_copy(f.slot, sizeof f.slot, slot);
                synced_as_is(c, &f, save_id, f.hash);
                rc = 1;
                goto out;
            }
        }
    }
    if (b.n > 0) { /* keep a copy of what's there now */
        char cur[PATH_MAX_LEN];
        snprintf(cur, sizeof cur, "%s/tmp/%s.zip", plat_data_dir(), id);
        if (bundle_zip(&b, cur) == 0) backup_file(c, cur, r->rom_id);
        unlink(cur);
    }
    int placed = !strcmp(r->map->save_layout, "gci") ? gc_place(r, &b, zip)
               : !strcmp(r->map->save_layout, "ps2") ? ps2_place(r, &b, zip)
                                                     : 0;
    if (placed < 0) goto out;
    const int replaced = placed ? 0 : bundle_replace(&b, zip, tmpdir);
    if (replaced == -1) {
        LOGE("save %d is not a usable zip", save_id);
        goto out;
    }
    if (replaced == -3) {
        LOGE("save %d could not be put in place in %s; the save there is in the backups", save_id, b.dir);
        goto out;
    }
    if (b.n == 0 || replaced == -2) {
        /* Unpacked, and still none of it counts as the game's: synced as is,
         * it'd come down again as "missing" on every sync. Forever. */
        LOGE("save %d came down, but none of its files are %s's here (%s)", save_id, id, b.dir);
        if (record) {
            state_lock();
            jset_str(state_entry_ensure("unplaced", unplaced), "save", version);
            state_unlock();
        }
        rc = -2;
        goto out;
    }
    rc = 0;
    LOGI("downloaded save %d into %s", save_id, b.dir);
    drop_resume(c, r);
    if (record) {
        local_file f;
        fill_bundle_file(&f, c, r, &b);
        str_copy(f.slot, sizeof f.slot, slot);
        if (!strcmp(r->map->save_layout, "ps2") && server_hash && server_hash[0]) {
            /* These saves are RomM's copy now, whatever timestamps they carry here. */
            ps2_note_synced(r, f.ps2_identity, server_hash);
            str_copy(f.hash, sizeof f.hash, server_hash);
        }
        record_save(&f, save_id, f.hash, server_hash);
        cJSON *body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "device_id", c->device_id);
        cJSON_AddStringToObject(body, "content_hash", server_hash && server_hash[0] ? server_hash : f.hash);
        snprintf(api, sizeof api, "/api/saves/%d/downloaded", save_id);
        long st = 0;
        cJSON_Delete(romm_call("POST", api, body, &st));
        if (st != 200) LOGW("RomM didn't take the confirmation for save %d (HTTP %ld); it may come down again", save_id, st);
        cJSON_Delete(body);
    }
out:
    unlink(zip);
    bundle_free(&b);
    return rc;
}

/* switch, ryujinx: whether RomM's save save_id (hash: RomM's content hash)
 * holds the game's user save, not only its device save. Looked inside once a
 * version; the answer stays with the game (state "save_parts"). One that's
 * no zip holds nothing of the kind. -1 when it couldn't be fetched. */
static int romm_has_user_save(const local_rom *r, const char *game_id, int save_id, const char *hash) {
    char key[16], api[64], zip[PATH_MAX_LEN], tmp[PATH_MAX_LEN];
    snprintf(key, sizeof key, "%d", r->rom_id);
    state_lock();
    const cJSON *e = state_entry("save_parts", key);
    const int known = e && hash[0] && (int)jget_num(e, "save_id", 0) == save_id && !strcmp(jget_str(e, "hash", ""), hash);
    const int had = known ? (int)jget_num(e, "user", 0) : -1;
    state_unlock();
    if (known) return had;
    bundle b;
    memset(&b, 0, sizeof b);
    str_copy(b.layout, sizeof b.layout, r->map->save_layout);
    str_copy(b.game_id, sizeof b.game_id, game_id);
    snprintf(api, sizeof api, "/api/saves/%d/content", save_id);
    snprintf(zip, sizeof zip, "%s/tmp/peek-%d.zip", plat_data_dir(), save_id);
    snprintf(tmp, sizeof tmp, "%s/tmp/unpack-peek-%d", plat_data_dir(), save_id);
    http_resp resp;
    int user = -1;
    if (romm_download(api, zip, NULL, NULL, &resp) == 0) user = bundle_zip_has_user(&b, zip, tmp) > 0;
    else LOGW("can't look into save %d: %s", save_id, resp.error);
    unlink(zip);
    if (user >= 0 && hash[0]) {
        state_lock();
        cJSON *s = state_entry_ensure("save_parts", key);
        jset_num(s, "save_id", save_id);
        jset_str(s, "hash", hash);
        jset_num(s, "user", user);
        state_unlock();
    }
    return user;
}

/* switch, ryujinx: a save just as its last sync left it but for its device
 * save, which 1.4.2 and older never put in the zip: the game's first sync
 * since the upgrade. Not a change of anyone's to argue about. */
static int only_device_new(const local_file *f) {
    if (!f->user_hash[0] || !strcmp(f->user_hash, f->hash)) return 0;
    state_lock();
    const cJSON *e = state_entry("saves", f->path);
    const int same = e && !strcmp(jget_str(e, "hash", ""), f->user_hash);
    state_unlock();
    return same;
}

/* A plain save's name on RomM: its file's, but a DuckStation card's as the
 * other clients name it (RomM pairs saves by slot, not by name). */
static const char *server_name_of(const local_file *f) {
    return f->rom && f->rom->duck_up[0] ? f->rom->duck_up : path_basename(f->path);
}

static int do_upload(const scan_ctx *c, const local_file *f, int session_id, int overwrite,
                     long *status_out) {
    char path[1024];
    char *slot = url_q(f->slot), *emu = url_q(f->map->emulator), *dev = url_q(c->device_id);
    int o = snprintf(path, sizeof path, "/api/saves?rom_id=%d&slot=%s&emulator=%s&device_id=%s&overwrite=%s",
                     f->rom_id, slot, emu, dev, overwrite ? "true" : "false");
    if (session_id) o += snprintf(path + o, sizeof path - (size_t)o, "&session_id=%d", session_id);
    if (c->server_versions > 0)
        snprintf(path + o, sizeof path - (size_t)o, "&autocleanup=true&autocleanup_limit=%d", c->server_versions);
    free(slot);
    free(emu);
    free(dev);
    long st = 0;
    cJSON *j;
    char card_up[PATH_MAX_LEN] = "", ps2_sent[33] = ""; /* ps2: the identity of the unit sent */
    if (!strcmp(f->gc_form, "gci")) {
        j = romm_upload("POST", path, "saveFile", f->gc_file, f->upload_name, &st);
    } else if (!strcmp(f->gc_form, "card")) {
        /* RomM's card with this console's saves for the game on it. */
        bundle b;
        unsigned char *card = NULL;
        size_t n = 0;
        snprintf(card_up, sizeof card_up, "%s/tmp/upload-%d.raw", plat_data_dir(), f->rom_id);
        if (bundle_reopen(f, &b) != 0 || gc_virtual_card(f->rom_id, &b, &card, &n) != 0 ||
            write_file_atomic(card_up, card, n) != 0) {
            bundle_free(&b);
            free(card);
            if (status_out) *status_out = 0;
            return -1;
        }
        bundle_free(&b);
        free(card);
        j = romm_upload("POST", path, "saveFile", card_up, f->upload_name, &st);
    } else if (f->is_bundle && !strcmp(f->map->save_layout, "ps2")) {
        /* sigil's card of the game's saves, as other clients send it. */
        char up[PATH_MAX_LEN], hash[33], name[256];
        unsigned char *unit = NULL;
        size_t n = 0;
        snprintf(up, sizeof up, "%s/tmp/upload-%d.ps2", plat_data_dir(), f->rom_id);
        if (ps2_unit(f->rom, f->game_id, &unit, &n, hash, name, ps2_sent) != 0 || !unit || mkdir_parent(up) != 0 ||
            write_file_atomic(up, unit, n) != 0) {
            free(unit);
            if (status_out) *status_out = 0;
            return -1;
        }
        free(unit);
        j = romm_upload("POST", path, "saveFile", up, f->upload_name, &st);
        unlink(up);
    } else if (f->is_bundle) {
        char zip[PATH_MAX_LEN];
        bundle b;
        snprintf(zip, sizeof zip, "%s/tmp/upload-%d.zip", plat_data_dir(), f->rom_id);
        int zipped = -1;
        if (bundle_reopen(f, &b) != 0 || (zipped = bundle_zip(&b, zip)) != 0) {
            bundle_free(&b);
            /* Too big for a zip is too big for RomM: the same as its 413. */
            if (status_out) *status_out = zipped == -2 ? 413 : 0;
            return -1;
        }
        bundle_free(&b);
        const int64_t limit = upload_limit(), size = file_size(zip);
        if (limit > 0 && size > limit) { /* RomM's 413, without sending it all first */
            LOGI("%s: %lld bytes zipped, over RomM's limit of %lld", f->path, (long long)size, (long long)limit);
            unlink(zip);
            if (status_out) *status_out = 413;
            return -1;
        }
        j = romm_upload("POST", path, "saveFile", zip, f->upload_name, &st);
        unlink(zip);
    } else if (!strcmp(f->map->save_format, "nds-dsv")) {
        /* DeSmuME's save without its footer, as everyone else keeps it. */
        char up[PATH_MAX_LEN], name[256];
        snprintf(up, sizeof up, "%s/tmp/upload-%d.sav", plat_data_dir(), f->rom_id);
        str_copy(name, sizeof name, path_basename(f->path));
        char *dot = strrchr(name, '.');
        if (dot) str_copy(dot, sizeof name - (size_t)(dot - name), ".sav");
        if (copy_file(f->path, up) != 0 || fit_save("nds-raw", up, NULL) != 0) {
            unlink(up);
            if (status_out) *status_out = 0;
            return -1;
        }
        j = romm_upload("POST", path, "saveFile", up, name, &st);
        unlink(up);
    } else {
        j = romm_upload("POST", path, "saveFile", f->path, server_name_of(f), &st);
    }
    if (status_out) *status_out = st;
    if (st == 404 && f->rom) forget_gone_rom(f->rom);
    if (st == 413) learn_upload_limit(j);
    int ok = (st == 200 || st == 201) && j;
    if (card_up[0]) { /* the card RomM has now is the one kept here */
        char cache[PATH_MAX_LEN];
        gc_card_cache(f->rom_id, cache, sizeof cache);
        if (ok) move_file(card_up, cache);
        else unlink(card_up);
    }
    if (ok) {
        record_save(f, (int)jget_num(j, "id", 0), jget_str(j, "content_hash", f->hash), jget_str(j, "content_hash", ""));
        if (ps2_sent[0]) ps2_note_synced(f->rom, ps2_sent, jget_str(j, "content_hash", f->hash));
        LOGI("uploaded %s (rom %d, slot %s)", f->path, f->rom_id, f->slot);
    }
    cJSON_Delete(j);
    return ok ? 0 : -1;
}

/* RomM turns away a save over its upload limit (HTTP 413), and would again
 * on every sync after. So the version refused is written down, and the save
 * goes up again only once it changes (and fits, when RomM said its limit).
 * The notification is for the first one; a game that saves every few
 * minutes would make a hobby of it otherwise. */
static int refused_as_too_big(const local_file *f) {
    state_lock();
    const cJSON *e = state_entry("too_big", f->path);
    const int same = e && f->hash[0] && !strcmp(jget_str(e, "hash", ""), f->hash);
    state_unlock();
    return same;
}

static void say_too_big(const local_file *f) {
    state_lock();
    const int first = state_entry("too_big", f->path) == NULL;
    jset_str(state_entry_ensure("too_big", f->path), "hash", f->hash);
    state_save();
    state_unlock();
    const long long limit = (long long)upload_limit();
    if (limit) LOGW("%s: over RomM's upload limit of %lld bytes; sent again once it changes", f->path, limit);
    else LOGW("%s: too big for the server; sent again once it changes", f->path);
    events_add("save", "failed", f->rom_id, f->path, emu_name(f->map), "Too big for RomM");
    if (!first || !notify_on() || !f->rom) return;
    char name[256];
    game_name(f->rom, name, sizeof name);
    /* RomM's limit is a setting, which is worth knowing; a proxy's isn't ours to name. */
    if (limit) plat_notify("%s: %s\nIts save is over RomM's %lld MB upload limit", plat_product(), name, limit >> 20);
    else plat_notify("%s: %s\nIts save is too big for the server", plat_product(), name);
}

/* Where a downloaded save goes when the game has no local save yet. */
static void active_core(const profile_map *m, char *out, size_t n);

/* The save name the emulator uses with the core it runs now. */
static void save_name_now(const profile_map *m, char *out, size_t n) {
    str_copy(out, n, m->save_name);
    if (!m->save_names_by_core[0]) return;
    char core[64], list[256], *save = NULL;
    active_core(m, core, sizeof core);
    str_copy(list, sizeof list, m->save_names_by_core);
    for (char *t = strtok_r(list, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(t, '=');
        if (!eq) continue;
        *eq = 0;
        if (!strcmp(t, core)) str_copy(out, n, eq + 1);
    }
}

static void download_target(const local_rom *r, const char *server_name, const char *slot,
                            const scan_ctx *c, char *out, size_t n) {
    char ext[32];
    /* "autosave-rtc" holds a .rtc file */
    size_t sl = strlen(c->slot);
    if (!strncmp(slot, c->slot, sl) && slot[sl] == '-') {
        snprintf(ext, sizeof ext, ".%s", slot + sl + 1);
        /* The slot is RomM's word: "autosave-x/../../y" stays a name in the folder. */
        for (char *p = ext; *p; p++)
            if (*p == '/' || *p == '\\') *p = '_';
    } else {
        char first[32];
        str_copy(first, sizeof first, r->map->save_exts);
        char *comma = strchr(first, ',');
        if (comma) *comma = 0;
        str_copy(ext, sizeof ext, first[0] ? first : path_ext(server_name));
    }
    const char *vars[21];
    name_vars(r, ext, vars);
    char name[512], dir[PATH_MAX_LEN], tmpl[128];
    save_name_now(r->map, tmpl, sizeof tmpl);
    if (!expected_dir(r, 0, dir, sizeof dir)) str_copy(dir, sizeof dir, r->map->save_dir);
    /* A name from a value this game lacks (no serial read) falls back to its own. */
    if (first_known_name(tmpl, vars, dir, name, sizeof name) != 0)
        str_template(name, sizeof name, "{rom_stem}{ext}", vars);
    path_join(out, n, dir, name);
}

/* Returns 0, -1 when it failed, or -2 when it would put a blank PS1 card over
 * one with saves on it (only with guard; the user choosing RomM's copy isn't). */
static int do_download(const scan_ctx *c, int save_id, const char *dest, const local_file *f,
                       const local_rom *game, int rom_id, const char *slot, int session_id, const char *server_hash,
                       const char *server_updated_at, int guard) {
    char path[512], tmp[PATH_MAX_LEN];
    char *dev = url_q(c->device_id);
    int o = snprintf(path, sizeof path, "/api/saves/%d/content?device_id=%s&optimistic=false", save_id, dev);
    if (session_id) snprintf(path + o, sizeof path - (size_t)o, "&session_id=%d", session_id);
    free(dev);
    snprintf(tmp, sizeof tmp, "%s/tmp/save-%d.bin", plat_data_dir(), save_id);
    http_resp r;
    if (romm_download(path, tmp, NULL, NULL, &r) != 0) {
        LOGE("download of save %d failed: %s", save_id, r.error);
        unlink(tmp);
        return -1;
    }
    if (guard && f && psx_card_saves(f->map, tmp) == 0 && psx_card_saves(f->map, dest) > 0) {
        LOGW("save %d is a blank memory card and %s has saves on it: not replacing it", save_id, dest);
        unlink(tmp);
        return -2;
    }
    char sent[33] = ""; /* what RomM has, before the footer goes on or off */
    md5_file_hex(tmp, sent);
    const profile_map *into = f ? f->map : game ? game->map : NULL;
    if (into && fit_save(into->save_format, tmp, dest) != 0) {
        LOGE("save %d: can't make it %s's", save_id, into->profile_name);
        unlink(tmp);
        return -1;
    }
    backup_file(c, dest, rom_id);
    if (move_file(tmp, dest) != 0) {
        LOGE("cannot write %s", dest);
        return -1;
    }
    time_t t = iso8601_parse(server_updated_at);
    if (t > 0) set_file_mtime(dest, t);
    mark_fresh(dest);

    local_file rec;
    memset(&rec, 0, sizeof rec);
    if (f) rec = *f;
    str_copy(rec.path, sizeof rec.path, dest);
    rec.rom_id = rom_id;
    str_copy(rec.slot, sizeof rec.slot, slot);
    char hash[33] = "";
    save_md5(dest, hash);
    /* Footer put on, taken off, or kept as RomM had it: whenever our hash
     * isn't RomM's, RomM's is written down, so the next sync sees the two in
     * step (one DeSmuME sent with its footer would otherwise come down again
     * every time, DeSmuME's own copy included). Once the file changes, its
     * own counts. */
    if (sent[0] && strcmp(hash, sent) != 0) str_copy(hash, sizeof hash, sent);
    str_copy(rec.hash, sizeof rec.hash, hash);
    record_save(&rec, save_id, hash, server_hash);

    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "device_id", c->device_id);
    cJSON_AddStringToObject(body, "content_hash", server_hash && server_hash[0] ? server_hash : hash);
    snprintf(path, sizeof path, "/api/saves/%d/downloaded", save_id);
    long st = 0;
    cJSON_Delete(romm_call("POST", path, body, &st));
    if (st != 200) LOGW("RomM didn't take the confirmation for save %d (HTTP %ld); it may come down again", save_id, st);
    cJSON_Delete(body);
    LOGI("downloaded save %d -> %s", save_id, dest);
    drop_resume(c, game);
    return 0;
}

static const local_file *find_save(const scan_ctx *c, int rom_id, const char *slot) {
    for (int i = 0; i < c->nsaves; i++)
        if (c->saves[i].rom_id == rom_id && !strcmp(c->saves[i].slot, slot ? slot : "")) return &c->saves[i];
    return NULL;
}

static const local_rom *find_rom(const scan_ctx *c, int rom_id, const char *emulator) {
    const local_rom *any = NULL;
    for (int i = 0; i < c->nroms; i++) {
        const local_rom *r = &c->roms[i];
        if (r->rom_id != rom_id || !r->rules.sync_saves) continue;
        if (emulator && str_ieq(r->map->emulator, emulator)) return r;
        if (!any) any = r;
    }
    return any;
}

/* The game here whose save RomM keeps in slot: a slot of a core twin's own
 * (profile_map.apart) is that twin's alone, and the others never go to one
 * (an arcade .srm is no MAME NVRAM zip). Else as find_rom. */
static const local_rom *rom_for_slot(const scan_ctx *c, int rom_id, const char *slot, const char *emulator) {
    const local_rom *any = NULL;
    for (int i = 0; i < c->nroms; i++) {
        const local_rom *r = &c->roms[i];
        if (r->rom_id != rom_id || !r->rules.sync_saves || !r->map->apart) continue;
        char own[48];
        bundle_slot(c, r->map, own, sizeof own);
        if (!strcmp(own, slot ? slot : "")) return r;
    }
    for (int i = 0; i < c->nroms; i++) {
        const local_rom *r = &c->roms[i];
        if (r->rom_id != rom_id || !r->rules.sync_saves || r->map->apart) continue;
        if (emulator && str_ieq(r->map->emulator, emulator)) return r;
        if (!any) any = r;
    }
    return any;
}

/* The core the emulator's log says it started last (the last "log_line"
 * in it), by "log_names"; 0 when it says none of them. */
static int logged_core(const profile_map *m, char *out, size_t n) {
    if (!m->core_log[0] || !m->core_log_line[0]) return 0;
    char *txt = read_file(m->core_log, NULL), name[64] = "";
    for (char *l = txt ? strstr(txt, m->core_log_line) : NULL; l; l = strstr(l + 1, m->core_log_line)) {
        size_t k = 0;
        for (const char *p = l + strlen(m->core_log_line); *p && *p != '\n' && *p != '\r' && k + 1 < sizeof name; p++)
            name[k++] = (char)tolower((unsigned char)*p);
        name[k] = 0;
    }
    free(txt);
    char list[256], *save = NULL;
    str_copy(list, sizeof list, m->core_log_names);
    for (char *t = strtok_r(list, ",", &save); t && name[0]; t = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(t, '=');
        if (!eq) continue;
        *eq = 0;
        for (char *c = t; *c; c++) *c = (char)tolower((unsigned char)*c);
        if (strstr(name, t)) {
            str_copy(out, n, eq + 1);
            return 1;
        }
    }
    return 0;
}

/* The core an emulator runs now, from its own settings file
 * ("state_core_setting"); the first listed value when the file says nothing.
 * Left to the emulator ("auto", or nothing set), its log says which. */
static void active_core(const profile_map *m, char *out, size_t n) {
    out[0] = 0;
    char value[32] = "";
    char *txt = m->core_key[0] ? read_file(m->core_file, NULL) : NULL;
    for (char *l = txt; l && *l;) {
        size_t kl = strlen(m->core_key);
        if (!strncmp(l, m->core_key, kl) && l[kl] == '=') {
            size_t v = 0;
            for (l += kl + 1; *l && *l != '\n' && *l != '\r' && v + 1 < sizeof value; l++) value[v++] = *l;
            value[v] = 0;
            break;
        }
        l = strchr(l, '\n');
        if (l) l++;
    }
    free(txt);
    if (m->core_auto[0] && (!value[0] || !strcmp(value, m->core_auto)) && logged_core(m, out, n)) return;
    char list[256];
    str_copy(list, sizeof list, m->core_values);
    char *save = NULL;
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(t, '=');
        if (!eq) continue;
        *eq = 0;
        if (!out[0] || !strcmp(t, value)) str_copy(out, n, eq + 1);
        if (!strcmp(t, value)) break;
    }
}

/* Whether an emulator can load a state RomM says `emulator` made. */
static int map_takes_state(const profile_map *m, const char *emulator) {
    char want[64], key[64];
    emulator_key(emulator ? emulator : "", want, sizeof want);
    if (!want[0]) return 0;
    if (m->core_values[0]) {
        char core[64];
        active_core(m, core, sizeof core);
        emulator_key(core, key, sizeof key);
        if (strcmp(key, want) != 0) return 0;
    }
    char list[256];
    str_copy(list, sizeof list, m->state_cores);
    char *save = NULL;
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        emulator_key(t, key, sizeof key);
        if (!strcmp(key, want)) return 1;
    }
    return 0;
}

/* The local copy of a game whose emulator can load a state from `emulator`. */
/* A game here whose emulator takes no save (or state): which, and why. 0 when
 * the game isn't here at all. */
static int why_no_sync(const scan_ctx *c, int rom_id, int states, char *err, int en) {
    for (int i = 0; i < c->nroms; i++) {
        const local_rom *r = &c->roms[i];
        if (r->rom_id != rom_id) continue;
        if (!r->rules.sync_saves) {
            const char *why = r->rules.sync_note[0] ? r->rules.sync_note : r->map->sync_note;
            snprintf(err, (size_t)en, "%s: saves don't sync.%s%s", r->map->profile_name, why[0] ? " " : "", why);
            return 1;
        }
        if (states && !r->map->sync_states) {
            snprintf(err, (size_t)en, "%s: save states don't sync.", r->map->profile_name);
            return 1;
        }
    }
    return 0;
}

static const local_rom *find_rom_for_state(const scan_ctx *c, int rom_id, const char *emulator) {
    for (int i = 0; i < c->nroms; i++) {
        const local_rom *r = &c->roms[i];
        if (r->rom_id == rom_id && r->rules.sync_saves && r->map->sync_states && map_takes_state(r->map, emulator)) return r;
    }
    return NULL;
}

/* The emulator as the log names it: "RetroArch (mGBA)", "PSXS5". */
static const char *emu_name(const profile_map *m) {
    static __thread char out[160];
    if (m->core_name[0]) snprintf(out, sizeof out, "%s (%s)", m->profile_name, m->core_name);
    else str_copy(out, sizeof out, m->profile_name);
    return out;
}

typedef struct {
    int rom_id, idx;
} rom_key;

static int rom_key_cmp(const void *a, const void *b) {
    const rom_key *x = a, *y = b;
    if (x->rom_id != y->rom_id) return x->rom_id < y->rom_id ? -1 : 1;
    return (x->idx > y->idx) - (x->idx < y->idx);
}

static int int_cmp(const void *a, const void *b) {
    const int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

/* roms by RomM id, then by place in roms: a game's copies (the same game in
 * several emulators) side by side, in their order in roms, so finding them
 * doesn't mean looking through every game for each one (with 25,000 games a
 * sync went quadratic). roms[i] is (*keys)[(*pos)[i]]. 0, or -1 out of memory. */
static int rom_groups(const scan_ctx *c, rom_key **keys, int **pos) {
    *keys = malloc(sizeof **keys * (size_t)(c->nroms ? c->nroms : 1));
    *pos = malloc(sizeof **pos * (size_t)(c->nroms ? c->nroms : 1));
    if (!*keys || !*pos) {
        free(*keys);
        free(*pos);
        *keys = NULL;
        *pos = NULL;
        return -1;
    }
    for (int i = 0; i < c->nroms; i++) (*keys)[i] = (rom_key){c->roms[i].rom_id, i};
    qsort(*keys, (size_t)c->nroms, sizeof **keys, rom_key_cmp);
    for (int p = 0; p < c->nroms; p++) (*pos)[(*keys)[p].idx] = p;
    return 0;
}

/* Saves from before RomM's sync slots (no slot), or kept in another device's
 * slot: this console's sync never brings them.
 * A game here with no save of its own gets the newest one, and from then on
 * syncs it in this console's slot. Never over a file that's there. */
static int fetch_slotless_saves(scan_ctx *c, int only_rom) {
    int want = 0;
    for (int i = 0; i < c->nroms && !want; i++) {
        const local_rom *r = &c->roms[i];
        want = r->rules.sync_saves && !r->map->save_layout[0] && (!only_rom || r->rom_id == only_rom) &&
               !find_save(c, r->rom_id, c->slot);
    }
    if (!want) return 0;
    long st = 0;
    char api[64] = "/api/saves";
    if (only_rom) snprintf(api, sizeof api, "/api/saves?rom_id=%d", only_rom);
    cJSON *all = romm_call("GET", api, NULL, &st);
    int n = 0;
    rom_key *keys = NULL;
    int *pos = NULL;
    if (st == 200) rom_groups(c, &keys, &pos); /* (without: the slow way) */
    /* The games RomM has a save for at all. In a big library that's a few of
     * thousands, and every other game would read RomM's whole list below just
     * to find nothing of its own. */
    int nhave = 0;
    int *have = st == 200 ? malloc(sizeof *have * (size_t)(cJSON_GetArraySize(all) + 1)) : NULL;
    const cJSON *sv;
    if (have) {
        cJSON_ArrayForEach(sv, all) have[nhave++] = (int)jget_num(sv, "rom_id", 0);
        qsort(have, (size_t)nhave, sizeof *have, int_cmp);
    }
    for (int i = 0; st == 200 && i < c->nroms; i++) {
        const local_rom *r = &c->roms[i];
        if (!r->rules.sync_saves || r->map->save_layout[0] || (only_rom && r->rom_id != only_rom) ||
            (have && !bsearch(&r->rom_id, have, (size_t)nhave, sizeof *have, int_cmp)) ||
            find_save(c, r->rom_id, c->slot))
            continue;
        /* Another emulator's copy of the game, earlier in roms, took it. */
        int done_before = 0;
        if (keys) done_before = pos[i] > 0 && keys[pos[i] - 1].rom_id == r->rom_id;
        else
            for (int k = 0; k < i; k++) done_before |= c->roms[k].rom_id == r->rom_id;
        if (done_before) continue;
        /* The newest of each kind: the save, and files beside it such as a
         * real-time clock (.rtc), each in the slot it would sync in. */
        struct { char slot[64]; const cJSON *s; } picks[4];
        int np = 0, slotted = 0;
        const cJSON *s;
        cJSON_ArrayForEach(s, all) {
            if ((int)jget_num(s, "rom_id", 0) != r->rom_id) continue;
            if (our_slot(c, jget_str(s, "slot", ""))) { /* the sync's own */
                slotted = 1;
                continue;
            }
            const char *name = jget_str(s, "file_name", "");
            if (!ext_in_list(name, r->map->save_exts)) continue;
            char sl[64];
            slot_for(c, r->map, name, sl, sizeof sl);
            int at = -1;
            for (int k = 0; k < np; k++)
                if (!strcmp(picks[k].slot, sl)) at = k;
            if (at < 0 && np < 4) {
                at = np++;
                str_copy(picks[at].slot, sizeof picks[at].slot, sl);
                picks[at].s = s;
            } else if (at >= 0 && strcmp(jget_str(s, "updated_at", ""), jget_str(picks[at].s, "updated_at", "")) > 0) {
                picks[at].s = s;
            }
        }
        if (slotted) continue; /* the sync's own job */
        for (int k = 0; k < np; k++) {
            if (find_save(c, r->rom_id, picks[k].slot)) continue;
            char dest[PATH_MAX_LEN];
            download_target(r, jget_str(picks[k].s, "file_name", ""), picks[k].slot, c, dest, sizeof dest);
            if (file_exists(dest)) continue;
            mkdir_parent(dest);
            if (do_download(c, (int)jget_num(picks[k].s, "id", 0), dest, NULL, r, r->rom_id, picks[k].slot, 0, "",
                            jget_str(picks[k].s, "updated_at", ""), 0) == 0) {
                n++;
                events_add("save", "downloaded", r->rom_id, dest, emu_name(r->map),
                           jget_str(picks[k].s, "slot", "")[0] ? "From another device" : "Older save with no slot");
            }
        }
    }
    cJSON_Delete(all);
    free(keys);
    free(pos);
    free(have);
    return n;
}

/* Saves synced before whose file is gone from this console (deleted, or lost
 * with the emulator): RomM sees nothing new, so negotiate never offers them.
 * The newest version of that slot comes back to where it was. To get rid of a
 * save for good, delete it on RomM too. */
/* RomM's saves of a game, asked once a sync whatever needs them (restoring
 * missing saves, sharing between emulators): one request a game, not one an
 * emulator. NULL when RomM didn't answer. slotless: the caller can use a save
 * uploaded on RomM's page too. */
static const cJSON *romm_saves_of(scan_ctx *c, int rom_id, int slotless) {
    char key[16], api[64];
    snprintf(key, sizeof key, "%d", rom_id);
    if (!c->romm_saves) c->romm_saves = cJSON_CreateObject();
    const cJSON *had = cJSON_GetObjectItemCaseSensitive(c->romm_saves, key);
    if (had) return cJSON_IsArray(had) ? had : NULL;
    /* Negotiate listed every game RomM has saves of in a slot: none for this
     * one. Not the saves uploaded on RomM's page, which have no slot. */
    if (!slotless && c->romm_has && !cJSON_GetObjectItemCaseSensitive(c->romm_has, key)) {
        cJSON *none = cJSON_CreateArray();
        cJSON_AddItemToObject(c->romm_saves, key, none);
        return none;
    }
    snprintf(api, sizeof api, "/api/saves?rom_id=%d", rom_id);
    long st = 0;
    cJSON *all = romm_call("GET", api, NULL, &st);
    if (st != 200 || !cJSON_IsArray(all)) {
        cJSON_Delete(all);
        cJSON_AddNullToObject(c->romm_saves, key); /* not asked again this sync */
        return NULL;
    }
    cJSON_AddItemToObject(c->romm_saves, key, all);
    return all;
}

static int restore_missing_saves(scan_ctx *c, int only_rom) {
    typedef struct { char path[PATH_MAX_LEN]; char slot[64]; int rom_id, save_id; } missing;
    missing *list = NULL;
    int nlist = 0, cap = 0;
    state_lock();
    const cJSON *e;
    cJSON_ArrayForEach(e, state_section("saves")) {
        const char *path = e->string;
        int rom_id = (int)jget_num(e, "rom_id", 0);
        if (!rom_id || (only_rom && rom_id != only_rom) || strchr(path, '#') || file_exists(path)) continue;
        if (nlist == cap) {
            cap = cap ? cap * 2 : 16;
            missing *grown = realloc(list, (size_t)cap * sizeof *list);
            if (!grown) break;
            list = grown;
        }
        str_copy(list[nlist].path, sizeof list[nlist].path, path);
        str_copy(list[nlist].slot, sizeof list[nlist].slot, jget_str(e, "slot", ""));
        list[nlist].save_id = (int)jget_num(e, "save_id", 0);
        list[nlist++].rom_id = rom_id;
    }
    state_unlock();
    int n = 0;
    for (int i = 0; i < nlist; i++) {
        const missing *m = &list[i];
        /* The emulator whose folder the file was in (melonDS's .sav or
         * DeSmuME's .dsv: they take the save in different forms), else the
         * game's first. */
        const local_rom *r = NULL, *first = NULL;
        for (int k = 0; k < c->nroms && !r; k++) {
            const local_rom *x = &c->roms[k];
            if (x->rom_id != m->rom_id || !x->rules.sync_saves || x->map->save_layout[0]) continue;
            if (!first) first = x;
            char dir[PATH_MAX_LEN];
            if (!expected_dir(x, 0, dir, sizeof dir)) str_copy(dir, sizeof dir, x->rules.save_dir);
            const size_t dl = strlen(dir);
            if (dl && !strncmp(m->path, dir, dl) && m->path[dl] == '/') r = x;
        }
        if (!r) r = first;
        if (!r || find_save(c, m->rom_id, m->slot) || file_exists(m->path)) continue; /* the game's gone, or it has a save */
        int done_before = 0; /* one file per slot: another name of the same save came back already */
        for (int k = 0; k < i; k++) done_before |= list[k].rom_id == m->rom_id && !strcmp(list[k].slot, m->slot) && file_exists(list[k].path);
        if (done_before) continue;
        const cJSON *all = romm_saves_of(c, m->rom_id, 0);
        const cJSON *s, *best = NULL;
        cJSON_ArrayForEach(s, all)
            if ((int)jget_num(s, "rom_id", 0) == m->rom_id && !strcmp(jget_str(s, "slot", ""), m->slot) &&
                (!best || strcmp(jget_str(s, "updated_at", ""), jget_str(best, "updated_at", "")) > 0))
                best = s;
        /* Two names for one slot (a PS1 card by serial and by file name): the
         * one that had RomM's newest version gets it. */
        int other = 0;
        const int best_id = best ? (int)jget_num(best, "id", 0) : 0;
        for (int k = i + 1; best && m->save_id != best_id && k < nlist; k++)
            other |= list[k].rom_id == m->rom_id && !strcmp(list[k].slot, m->slot) && list[k].save_id == best_id;
        if (best && !other) {
            mkdir_parent(m->path);
            if (do_download(c, (int)jget_num(best, "id", 0), m->path, NULL, r, m->rom_id, m->slot, 0,
                            jget_str(best, "content_hash", ""), jget_str(best, "updated_at", ""), 0) == 0) {
                n++;
                events_add("save", "downloaded", m->rom_id, m->path, emu_name(r->map), "Missing here");
            }
        }
    }
    free(list);
    return n;
}

/* A game whose saves are a folder or a card (GameCube, PSP, Wii, PS2) with
 * none of them in an emulator while RomM has some: a new emulator, files
 * deleted, or a second emulator of the game. RomM's newest in this console's
 * slot (or else anywhere) comes down. Each emulator is looked at on its own:
 * the sync sees the game's save in the first one, the same as RomM's, and
 * brings nothing to the second. One sharing a folder with the first finds the
 * saves already there. A Switch game with only its device save here (the
 * game started, nobody saved yet) is missing its user's save: RomM's comes
 * down when it has one, the device save backed up first. */
static int restore_missing_bundles(scan_ctx *c, int only_rom) {
    int n = 0;
    for (int i = 0; i < c->nroms; i++) {
        const local_rom *r = &c->roms[i];
        if (!r->rules.sync_saves || !bundle_supported(r->map->save_layout) || (only_rom && r->rom_id != only_rom)) continue;
        char id[GAME_ID_MAX], here[33] = "";
        bundle b = {0};
        if (rom_game_id(r, id, sizeof id) != 0 || bundle_for_rom(r, id, &b) != 0) continue;
        const int empty = b.n == 0, device_only = bundle_device_only(&b);
        if (device_only) bundle_hash(&b, here);
        bundle_free(&b);
        if (!empty && !device_only) continue;
        char slot[48];
        bundle_slot(c, r->map, slot, sizeof slot);
        const cJSON *all = romm_saves_of(c, r->rom_id, 1);
        const cJSON *s, *mine = NULL, *any = NULL;
        cJSON_ArrayForEach(s, all) {
            if ((int)jget_num(s, "rom_id", 0) != r->rom_id) continue;
            const char *up = jget_str(s, "updated_at", "");
            if (!any || strcmp(up, jget_str(any, "updated_at", "")) > 0) any = s;
            if (!strcmp(jget_str(s, "slot", ""), slot) && (!mine || strcmp(up, jget_str(mine, "updated_at", "")) > 0))
                mine = s;
        }
        /* A slot of its own takes nothing from the others: the arcade
         * entry's .srm isn't a MAME NVRAM zip. */
        const cJSON *pick = mine ? mine : r->map->apart ? NULL : any;
        if (!pick) continue;
        /* Device saves alone on both sides are the sync's to settle. */
        if (device_only && (!strcmp(jget_str(pick, "content_hash", ""), here) ||
                            romm_has_user_save(r, id, (int)jget_num(pick, "id", 0), jget_str(pick, "content_hash", "")) != 1))
            continue;
        const int rc = do_download_bundle(c, (int)jget_num(pick, "id", 0), r, slot, 0, jget_str(pick, "content_hash", ""), 1);
        if (rc == 0) {
            n++;
            events_add("save", "downloaded", r->rom_id, b.dir, emu_name(r->map), "Missing here");
        } else if (rc == -2) {
            events_add("save", "failed", r->rom_id, b.dir, emu_name(r->map), "RomM's save doesn't match this game here");
        }
    }
    return n;
}

/* The emulators of a game sharing its saves as cards or folders (PS2, PSP,
 * Wii U, 3DS; GameCube has share_bundles): when their copies differ, the one
 * saved last went up (scan_bundles), and the others get RomM's newest, what
 * they had backed up first. Copies are told apart by what's in them: a PS2
 * game's by its saves (identity), not the card's timestamps. */
static int same_bundle_group(const local_rom *a, const local_rom *b) {
    return a->rom_id == b->rom_id && !strcmp(a->map->save_layout, b->map->save_layout) && b->rules.sync_saves &&
           !b->map->own_slot && a->map->apart == b->map->apart && (!a->map->apart || !strcmp(a->map->emulator, b->map->emulator));
}

static int share_bundle_saves(scan_ctx *c, int only_rom) {
    int n = 0;
    for (int i = 0; i < c->nroms; i++) {
        const local_rom *a = &c->roms[i];
        if (!a->rules.sync_saves || a->map->own_slot || !bundle_supported(a->map->save_layout) ||
            !strcmp(a->map->save_layout, "gci") || (only_rom && a->rom_id != only_rom))
            continue;
        int first = 1;
        for (int k = 0; k < i && first; k++) first = !same_bundle_group(a, &c->roms[k]);
        char id[GAME_ID_MAX];
        if (!first || rom_game_id(a, id, sizeof id) != 0) continue;
        struct { const local_rom *r; char print[33], dir[PATH_MAX_LEN]; time_t mtime; int synced, device_only; } copies[4];
        int nc = 0, newest = -1;
        for (int k = i; k < c->nroms && nc < 4; k++) {
            const local_rom *r = &c->roms[k];
            bundle b;
            if (!same_bundle_group(a, r) || bundle_for_rom(r, id, &b) != 0) continue;
            if (b.n > 0) { /* none at all: restore_missing_bundles */
                local_file f;
                fill_bundle_file(&f, c, r, &b);
                const char *print = !strcmp(r->map->save_layout, "ps2") ? f.ps2_identity : f.hash;
                if (print[0]) {
                    copies[nc].r = r;
                    copies[nc].mtime = b.mtime;
                    copies[nc].synced = counts(f.path, r->map, b.mtime);
                    copies[nc].device_only = f.device_only;
                    str_copy(copies[nc].print, sizeof copies[nc].print, print);
                    str_copy(copies[nc].dir, sizeof copies[nc].dir, b.dir);
                    if (newest < 0 || (f.device_only != copies[newest].device_only
                                           ? !f.device_only
                                           : beats(copies[nc].synced, b.mtime, copies[newest].synced, copies[newest].mtime)))
                        newest = nc;
                    nc++;
                }
            }
            bundle_free(&b);
        }
        int differ = 0;
        for (int k = 0; k < nc; k++) differ |= strcmp(copies[k].print, copies[newest].print) != 0;
        if (nc < 2 || !differ) continue;
        char slot[48];
        bundle_slot(c, a->map, slot, sizeof slot);
        const cJSON *all = romm_saves_of(c, a->rom_id, 0);
        const cJSON *s, *pick = NULL;
        cJSON_ArrayForEach(s, all)
            if ((int)jget_num(s, "rom_id", 0) == a->rom_id && !strcmp(jget_str(s, "slot", ""), slot) &&
                (!pick || strcmp(jget_str(s, "updated_at", ""), jget_str(pick, "updated_at", "")) > 0))
                pick = s;
        for (int k = 0; pick && k < nc; k++) {
            if (k == newest || !strcmp(copies[k].print, copies[newest].print)) continue;
            if (do_download_bundle(c, (int)jget_num(pick, "id", 0), copies[k].r, slot, 0,
                                   jget_str(pick, "content_hash", ""), 1) == 0) {
                n++;
                LOGI("shared save: %s's saves from %s -> %s", id, copies[newest].r->map->profile_name,
                     copies[k].r->map->profile_name);
                note_shared(copies[k].r->map, 1);
                events_add("save", "downloaded", a->rom_id, copies[k].dir, emu_name(copies[k].r->map),
                           "Saved in another emulator");
            }
        }
    }
    return n;
}

static void record_conflict(const local_file *f, const cJSON *op) {
    state_lock();
    int is_new = state_entry("conflicts", f->path) == NULL;
    cJSON *e = state_entry_ensure("conflicts", f->path);
    jset_num(e, "rom_id", f->rom_id);
    jset_num(e, "save_id", jget_num(op, "save_id", 0));
    jset_str(e, "slot", f->slot);
    jset_str(e, "reason", jget_str(op, "reason", ""));
    jset_str(e, "server_updated_at", jget_str(op, "server_updated_at", ""));
    jset_str(e, "server_hash", jget_str(op, "server_content_hash", ""));
    jset_num(e, "local_mtime", (double)f->mtime);
    jset_num(e, "detected_at", (double)time(NULL));
    state_unlock();
    if (is_new) {
        LOGW("conflict for %s: %s", f->path, jget_str(op, "reason", ""));
        events_add("save", "conflict", f->rom_id, f->path, emu_name(f->map), "Changed in both places");
    }
}


/* Server states already brought down or sent up, by id, with the updated_at
 * we saw. Caller holds state_lock. */
static int same_time(const char *a, const char *b) {
    time_t ta = iso8601_parse(a), tb = iso8601_parse(b);
    return ta > 0 ? ta == tb : !strcmp(a, b);
}

static void mark_seen(int id, const char *updated_at) {
    char key[16];
    snprintf(key, sizeof key, "%d", id);
    cJSON *seen = state_section("states_seen");
    cJSON_DeleteItemFromObjectCaseSensitive(seen, key);
    cJSON_AddStringToObject(seen, key, updated_at);
}

static int was_seen(int id, const char *updated_at) {
    char key[16];
    snprintf(key, sizeof key, "%d", id);
    const char *at = jget_str(state_section("states_seen"), key, NULL);
    return at && same_time(at, updated_at);
}

/* The local file holding server state id, if we have one. */
static cJSON *state_record_for(int id, char *path, size_t n) {
    cJSON *e;
    cJSON_ArrayForEach(e, state_section("states")) {
        if ((int)jget_num(e, "state_id", 0) == id) {
            str_copy(path, n, e->string);
            return e;
        }
    }
    return NULL;
}

/* Name a state goes up under: the local name with this console's name in it,
 * so other devices' states (and RomM, which replaces a state of the same
 * name) never meet it. "Game.state1" -> "Game [PlayStation 5].state1". */
static void state_upload_name(const char *path, char *out, size_t n) {
    char device[64];
    config_lock();
    str_copy(device, sizeof device, g_cfg.device_name[0] ? g_cfg.device_name : plat_product());
    config_unlock();
    const char *base = path_basename(path), *ext = path_ext(base);
    snprintf(out, n, "%.*s [%s]%s", (int)(ext - base), base, device, ext);
}

/* A local state as RomM's web player loads it, in a temp file: RetroArch's
 * container, uncompressed. *core becomes the core a bare state comes from
 * when its signature says (PSXS5 runs several). */
static int state_for_romm(const char *path, char *tmp, size_t n, const char **core) {
    static int seq;
    snprintf(tmp, n, "%s/tmp/state-up-%d.bin", plat_data_dir(), __sync_add_and_fetch(&seq, 1));
    /* File to file, never whole in memory: states run to tens of MB (a
     * GameCube one), more than the PS4's payload can hold. */
    unsigned char head[64] = {0};
    FILE *f = fopen(path, "rb");
    size_t got = f ? fread(head, 1, sizeof head, f) : 0;
    if (f) fclose(f);
    state_kind kind = state_kind_of(head, got);
    if (kind == STATE_RAW) {
        const char *sig = state_core_of(head, got); /* a core's signature opens its state */
        if (sig && core) *core = sig;
    }
    int rc = kind == STATE_RZIP ? state_unrzip_file(path, tmp)
             : kind == STATE_RASTATE ? copy_file(path, tmp)
                                     : state_wrap_file(path, tmp);
    if (rc) LOGW("can't read the state %s", path);
    return rc ? -1 : 0;
}

static int sync_states_up(scan_ctx *c, int only_rom) {
    int uploaded = 0;
    for (int i = 0; i < c->nstates; i++) {
        local_file *f = &c->states[i];
        if (only_rom && f->rom_id != only_rom) continue;
        if (file_mtime_ns(f->path) != f->mtime_ns) { /* replaced by the download pass */
            f->mtime = file_mtime(f->path);
            f->mtime_ns = file_mtime_ns(f->path);
            f->size = file_size(f->path);
            md5_file_hex(f->path, f->hash);
        }
        state_lock();
        cJSON *e = state_entry("states", f->path);
        int same = e && !strcmp(jget_str(e, "hash", ""), f->hash);
        int state_id = e ? (int)jget_num(e, "state_id", 0) : 0;
        int mine = e && jget_num(e, "mine", 0);
        state_unlock();
        if (same) continue;

        char path[512];
        long st = 0;
        cJSON *j = NULL;
        const char *core = f->map->emulator; /* or the core a bare state's signature names */
        /* Only a state this console made is replaced on RomM. One that came
         * from elsewhere and was then saved over here goes up as a new one. */
        if (state_id && mine) {
            char tmp[PATH_MAX_LEN];
            if (state_for_romm(f->path, tmp, sizeof tmp, &core) == 0) {
                snprintf(path, sizeof path, "/api/states/%d", state_id);
                j = romm_upload("PUT", path, "stateFile", tmp, path_basename(f->path), &st);
                unlink(tmp);
            }
        }
        if (!state_id || !mine || st == 404) {
            cJSON_Delete(j);
            j = NULL;
            char name[300], tmp[PATH_MAX_LEN];
            state_upload_name(f->path, name, sizeof name);
            if (state_for_romm(f->path, tmp, sizeof tmp, &core) == 0) {
                char *emu = url_q(core);
                snprintf(path, sizeof path, "/api/states?rom_id=%d&emulator=%s", f->rom_id, emu);
                free(emu);
                j = romm_upload("POST", path, "stateFile", tmp, name, &st);
                unlink(tmp);
            }
        }
        if ((st == 200 || st == 201) && j) {
            int id = (int)jget_num(j, "id", state_id);
            state_lock();
            cJSON *ne = state_entry_ensure("states", f->path);
            jset_num(ne, "rom_id", f->rom_id);
            jset_str(ne, "hash", f->hash);
            jset_num(ne, "mtime", (double)f->mtime);
            char ns[24];
            snprintf(ns, sizeof ns, "%lld", (long long)file_mtime_ns(f->path));
            jset_str(ne, "mtime_ns", ns);
            jset_num(ne, "size", (double)f->size);
            jset_num(ne, "state_id", id);
            jset_num(ne, "mine", 1);
            jset_str(ne, "server_updated_at", jget_str(j, "updated_at", ""));
            jset_num(ne, "synced_at", (double)time(NULL));
            mark_seen(id, jget_str(j, "updated_at", ""));
            state_unlock();
            uploaded++;
            LOGI("uploaded state %s", f->path);
            events_add("state", "uploaded", f->rom_id, f->path, emu_name(f->map), NULL);
        }
        cJSON_Delete(j);
    }
    return uploaded;
}


/* Local file name for a state from the server. States made elsewhere may use
 * another name, so anything that doesn't start with the game's name gets it,
 * and so does one that isn't a plain file name ("Game.state1/../../x"). */
static void state_local_name(const local_rom *r, const char *server_name, char *out, size_t n) {
    for (int i = 0; i < r->nstems && name_is_plain(server_name); i++) {
        size_t l = strlen(r->stems[i]);
        if (!strncmp(server_name, r->stems[i], l) && server_name[l] == '.') {
            str_copy(out, n, server_name);
            return;
        }
    }
    const char *ext = path_ext(server_name), *vars[21];
    if (!strcmp(ext, ".state")) ext = r->map->state_slot0;
    name_vars(r, ext, vars);
    /* A name from a value this game lacks (no hash read): none at all. */
    if (first_known_name(r->map->state_name, vars, NULL, out, n) != 0) out[0] = 0;
}

/* A file there already, or one another server state is kept in. */
static int state_path_taken(const char *path, int id) {
    if (file_exists(path)) return 1;
    state_lock();
    const cJSON *e = state_entry("states", path);
    int taken = e && (int)jget_num(e, "state_id", 0) != id;
    state_unlock();
    return taken;
}

/* The next free numbered slot beside path ("Game.state" -> "Game.state1"),
 * for an emulator whose states are numbered. 0 if there's none. */
static int free_state_slot(const local_rom *r, char *path, size_t n, int id) {
    if (!strchr(r->map->state_exts, '*')) return 0;
    char base[PATH_MAX_LEN];
    str_copy(base, sizeof base, path);
    char *dot = strrchr(base, '.');
    if (!dot || strncmp(dot, ".state", 6) != 0) return 0;
    dot[6] = 0; /* "Game.state" */
    for (int slot = 1; slot < 100; slot++) {
        char p[PATH_MAX_LEN + 8];
        snprintf(p, sizeof p, "%s%d", base, slot);
        if (!state_path_taken(p, id)) {
            str_copy(path, n, p);
            return 1;
        }
    }
    return 0;
}

/* Downloads a state into place (backing up what was there) and records it. */
static int fetch_state(const scan_ctx *c, const cJSON *s, const char *path, const local_rom *r) {
    int rom_id = r->rom_id;
    char api[128], tmp[PATH_MAX_LEN];
    int id = (int)jget_num(s, "id", 0);
    snprintf(api, sizeof api, "/api/states/%d/content", id);
    snprintf(tmp, sizeof tmp, "%s/tmp/state-%d.bin", plat_data_dir(), id);
    http_resp resp;
    if (romm_download(api, tmp, NULL, NULL, &resp) != 0) {
        unlink(tmp);
        return -1;
    }
    if (!strcmp(r->map->state_format, "raw")) {
        /* File to file: a state can be tens of MB, more than the PS4 holds. */
        char raw[PATH_MAX_LEN + 8];
        snprintf(raw, sizeof raw, "%s.raw", tmp);
        if (state_unwrap_file(tmp, raw) != 0 || rename(raw, tmp) != 0) {
            LOGW("state %d: can't unpack it for %s", id, path);
            unlink(raw);
            unlink(tmp);
            return -1;
        }
    }
    backup_file(c, path, rom_id);
    if (move_file(tmp, path) != 0) return -1;
    time_t t = iso8601_parse(jget_str(s, "updated_at", ""));
    if (t > 0) set_file_mtime(path, t);
    char hash[33] = "";
    md5_file_hex(path, hash);
    state_lock();
    cJSON *e = state_entry_ensure("states", path);
    jset_num(e, "rom_id", rom_id);
    jset_str(e, "hash", hash);
    jset_num(e, "mtime", (double)file_mtime(path));
    char ns[24];
    snprintf(ns, sizeof ns, "%lld", (long long)file_mtime_ns(path));
    jset_str(e, "mtime_ns", ns);
    jset_num(e, "size", (double)file_size(path));
    jset_num(e, "state_id", id);
    jset_num(e, "mine", 0);
    jset_str(e, "server_updated_at", jget_str(s, "updated_at", ""));
    jset_num(e, "synced_at", (double)time(NULL));
    mark_seen(id, jget_str(s, "updated_at", ""));
    state_unlock();
    LOGI("downloaded state %s", path);
    return 0;
}

/* Logs, once per version, a state no emulator here can load: made by another
 * core, or by an app whose states only it reads. */
static void note_skipped_state(const scan_ctx *c, const cJSON *s) {
    int rom_id = (int)jget_num(s, "rom_id", 0), local = 0;
    for (int i = 0; i < c->nroms && !local; i++)
        local = c->roms[i].rom_id == rom_id && c->roms[i].rules.sync_saves && c->roms[i].map->sync_states;
    if (!local) return; /* game isn't on this console, or its emulator doesn't sync states */
    char key[16];
    snprintf(key, sizeof key, "%d", (int)jget_num(s, "id", 0));
    const char *up = jget_str(s, "updated_at", "");
    state_lock();
    cJSON *sk = state_section("states_skipped");
    int known = !strcmp(jget_str(sk, key, ""), up);
    if (!known) {
        cJSON_DeleteItemFromObjectCaseSensitive(sk, key);
        cJSON_AddStringToObject(sk, key, up);
    }
    state_unlock();
    if (!known) {
        const char *by = jget_str(s, "emulator", "")[0] ? jget_str(s, "emulator", "") : "an unknown emulator";
        LOGI("state %s skipped: made by %s, which no emulator here for rom %d can load", jget_str(s, "file_name", "?"), by,
             rom_id);
        char why[64] = "No suitable emulator on console";
        if (plat_info()->here) snprintf(why, sizeof why, "No suitable emulator on this %s", plat_here());
        events_add("state", "skipped", rom_id, jget_str(s, "file_name", ""), "", why);
    }
}

/* Pulls states that are new or changed on the server. Each server state keeps
 * one local file; a new one never replaces a file that's there (the player's
 * own slot, or another server state) but takes the next free slot. A state
 * changed here since it came down is kept; the upload pass sends it. */
static int sync_states_down(scan_ctx *c, int only_rom) {
    long st = 0;
    cJSON *list = romm_call("GET", "/api/states", NULL, &st);
    int n = 0;
    const cJSON *s;
    cJSON_ArrayForEach(s, list) {
        if (only_rom && (int)jget_num(s, "rom_id", 0) != only_rom) continue;
        int id = (int)jget_num(s, "id", 0);
        const char *server_up = jget_str(s, "updated_at", "");
        char path[PATH_MAX_LEN], rec_hash[33] = "", rec_up[64] = "";
        state_lock();
        int seen = was_seen(id, server_up);
        cJSON *e = state_record_for(id, path, sizeof path);
        /* One we kept whose file is gone from here comes back. */
        const int missing = e && !file_exists(path);
        if (missing) seen = 0;
        if (e && !seen && !missing) {
            str_copy(rec_hash, sizeof rec_hash, jget_str(e, "hash", ""));
            str_copy(rec_up, sizeof rec_up, jget_str(e, "server_updated_at", ""));
            /* Recorded before states_seen existed. */
            if (same_time(rec_up, server_up)) {
                mark_seen(id, server_up);
                seen = 1;
            }
        }
        state_unlock();
        if (seen) continue;

        const char *emulator = jget_str(s, "emulator", "");
        const local_rom *r = NULL;
        if (e) { /* a state kept here: the emulator whose folder it's in (two can play the game) */
            char folder[PATH_MAX_LEN], exp[PATH_MAX_LEN];
            str_copy(folder, sizeof folder, path);
            char *slash = strrchr(folder, '/');
            if (slash) *slash = 0;
            for (int k = 0; k < c->nroms && !r; k++)
                if (c->roms[k].rom_id == (int)jget_num(s, "rom_id", 0) && c->roms[k].rules.sync_saves &&
                    c->roms[k].map->sync_states && map_takes_state(c->roms[k].map, emulator) &&
                    expected_dir(&c->roms[k], 1, exp, sizeof exp) && !strcmp(exp, folder))
                    r = &c->roms[k];
        }
        if (!r) r = find_rom_for_state(c, (int)jget_num(s, "rom_id", 0), emulator);
        if (!r) {
            note_skipped_state(c, s);
            continue;
        }
        char dir[PATH_MAX_LEN], name[256];
        if (!expected_dir(r, 1, dir, sizeof dir)) continue;
        const char *server_name = jget_str(s, "file_name", "");
        /* A folder per game renames what comes down (slot1.state): any state will do. */
        const int per_game = strstr(r->rules.state_dir, "{game_id}") != NULL;
        const char *sx = path_ext(server_name);
        if (per_game ? strncmp(sx, ".state", 6) != 0 : !ext_in_list(server_name, r->map->state_exts)) continue;

        if (e) { /* a newer version of a state we keep */
            if (file_exists(path)) {
                char hash[33];
                md5_file_hex(path, hash);
                if (strcmp(hash, rec_hash) != 0) continue;
            }
        } else if (strstr(r->rules.state_dir, "{game_id}")) {
            /* A folder per game holding slot1.state, slot2.state...: the first free. */
            int k = 1;
            for (; k < 10; k++) {
                snprintf(name, sizeof name, "slot%d.state", k);
                path_join(path, sizeof path, dir, name);
                if (!state_path_taken(path, id)) break;
            }
            if (k == 10) {
                LOGI("state %d skipped: no free slot in %s", id, dir);
                continue;
            }
        } else {
            state_local_name(r, server_name, name, sizeof name);
            if (!name[0]) continue;
            path_join(path, sizeof path, dir, name);
            if (state_path_taken(path, id) && !free_state_slot(r, path, sizeof path, id)) {
                LOGI("state %d skipped: no free slot beside %s", id, path);
                continue;
            }
        }
        if (missing) mkdir_parent(path);
        if (fetch_state(c, s, path, r) == 0) {
            n++;
            events_add("state", "downloaded", r->rom_id, path, emu_name(r->map), missing ? "Missing here" : NULL);
        } else {
            events_add("state", "failed", r->rom_id, path, emu_name(r->map), "Download failed");
        }
    }
    /* Forget states that are gone from the server, and the records of states
     * gone from both sides. */
    if (st == 200 && cJSON_IsArray(list)) {
        static const char *const sections[] = {"states_seen", "states_skipped"};
        state_lock();
        cJSON *recs = state_section("states"), *rec = recs->child;
        while (rec) {
            cJSON *next = rec->next;
            int id = (int)jget_num(rec, "state_id", 0), there = 0;
            cJSON_ArrayForEach(s, list) if ((int)jget_num(s, "id", 0) == id) there = 1;
            if (!there && !file_exists(rec->string)) cJSON_Delete(cJSON_DetachItemViaPointer(recs, rec));
            rec = next;
        }
        for (int i = 0; i < 2; i++) {
            cJSON *sec = state_section(sections[i]), *k = sec->child;
            while (k) {
                cJSON *next = k->next;
                int there = 0;
                cJSON_ArrayForEach(s, list) if ((int)jget_num(s, "id", 0) == atoi(k->string)) there = 1;
                if (!there) cJSON_Delete(cJSON_DetachItemViaPointer(sec, k));
                k = next;
            }
        }
        state_unlock();
    }
    cJSON_Delete(list);
    return n;
}

typedef struct {
    int uploaded, downloaded, conflicts, skipped, failed, states_up, states_down, noop, deferred, cards, cards_down;
    int unreachable; /* failed because the server never answered */
    int server_error; /* RomM answered with a 5xx: usually a hiccup, gone by the next try */
    char error[256];
} sync_result;

/* A game played by several emulators that keep its save in the same format
 * (save_format) has one save: the newest of their copies goes to the others,
 * the copies replaced backed up first. Runs before the saves are scanned (so
 * one save goes up) and after the downloads (so a new one reaches them all). */
static int share_bundles(scan_ctx *c);

static int share_saves(scan_ctx *c) {
    int copied = share_bundles(c);
    rom_key *keys;
    int *pos;
    if (rom_groups(c, &keys, &pos) != 0) {
        LOGW("sharing saves skipped: out of memory");
        return copied;
    }
    for (int i = 0; i < c->nroms; i++) {
        const local_rom *a = &c->roms[i];
        if (!a->map->save_format[0] || a->map->own_slot || !a->rules.sync_saves || a->map->save_layout[0]) continue;
        /* The first member of each group does the work. */
        int first = 1;
        const char *family = profiles_save_family(a->map->save_format);
        for (int p = pos[i] - 1; p >= 0 && keys[p].rom_id == a->rom_id && first; p--) {
            const local_rom *r = &c->roms[keys[p].idx];
            if (!strcmp(profiles_save_family(r->map->save_format), family) && !r->map->own_slot && r->rules.sync_saves)
                first = 0;
        }
        if (!first) continue;
        char paths[8][PATH_MAX_LEN];
        const local_rom *whose[8];
        int n = 0, newest = -1, newest_blank = 0, newest_fresh = 0;
        time_t newest_t = 0;
        for (int p = pos[i]; p < c->nroms && keys[p].rom_id == a->rom_id && n < 8; p++) {
            const local_rom *r = &c->roms[keys[p].idx];
            if (strcmp(profiles_save_family(r->map->save_format), family) || r->map->own_slot || !r->rules.sync_saves)
                continue;
            download_target(r, "", c->slot, c, paths[n], sizeof paths[n]);
            time_t t = file_mtime(paths[n]);
            /* A blank card (an emulator made a fresh one) never beats one with
             * saves; then the save RomM just gave beats the others. */
            const int blank = psx_card_saves(r->map, paths[n]) == 0, fresh = is_fresh(paths[n]);
            if (t > 0 && (newest < 0 || (newest_blank && !blank) ||
                          (blank == newest_blank && (fresh != newest_fresh ? fresh : t > newest_t))))
                newest_t = t, newest = n, newest_blank = blank, newest_fresh = fresh;
            whose[n] = r;
            n++;
        }
        if (n < 2 || newest < 0) continue;
        char want[33];
        if (save_md5(paths[newest], want) != 0) continue;
        for (int k = 0; k < n; k++) {
            char have[33] = "", tmp[PATH_MAX_LEN];
            if (k == newest || (save_md5(paths[k], have) == 0 && !strcmp(have, want))) continue;
            /* In the form this one keeps it (DeSmuME's footer on or off). */
            snprintf(tmp, sizeof tmp, "%s/tmp/shared-%d.sav", plat_data_dir(), a->rom_id);
            if (mkdir_parent(tmp) != 0 || copy_file(paths[newest], tmp) != 0 ||
                fit_save(whose[k]->map->save_format, tmp, paths[k]) != 0) {
                unlink(tmp);
                continue;
            }
            if (file_exists(paths[k])) backup_file(c, paths[k], a->rom_id);
            mkdir_parent(paths[k]);
            if (move_file(tmp, paths[k]) == 0) {
                set_file_mtime(paths[k], newest_t);
                if (newest_fresh) mark_fresh(paths[k]); /* RomM's, there too */
                LOGI("shared save: %s -> %s", paths[newest], paths[k]);
                note_shared(whose[k]->map, 0);
                drop_resume(c, whose[k]);
                copied++;
            }
        }
    }
    free(keys);
    free(pos);
    return copied;
}

/* The same for a GameCube game two Dolphins play (GCI folders): the game's
 * .gci files from the one that saved last go to the other's folder. */
static int share_bundles(scan_ctx *c) {
    int copied = 0;
    for (int i = 0; i < c->nroms; i++) {
        const local_rom *a = &c->roms[i];
        if (strcmp(a->map->save_layout, "gci") != 0 || a->map->own_slot || !a->rules.sync_saves) continue;
        int first = 1;
        for (int k = 0; k < i && first; k++)
            if (c->roms[k].rom_id == a->rom_id && !strcmp(c->roms[k].map->save_layout, "gci") &&
                !c->roms[k].map->own_slot && c->roms[k].rules.sync_saves)
                first = 0;
        char id[GAME_ID_MAX];
        if (!first || rom_game_id(a, id, sizeof id) != 0) continue;
        bundle bs[4];
        const local_rom *whose[4];
        int n = 0, newest = -1;
        for (int k = i; k < c->nroms && n < 4; k++) {
            const local_rom *r = &c->roms[k];
            if (r->rom_id != a->rom_id || strcmp(r->map->save_layout, "gci") || r->map->own_slot || !r->rules.sync_saves)
                continue;
            if (bundle_for_rom(r, id, &bs[n]) != 0) continue;
            whose[n] = r;
            if (bs[n].n && (newest < 0 || bs[n].mtime > bs[newest].mtime)) newest = n;
            n++;
        }
        char want[33] = "";
        if (n >= 2 && newest >= 0) bundle_hash(&bs[newest], want);
        for (int k = 0; want[0] && k < n; k++) {
            char have[33];
            bundle_hash(&bs[k], have);
            if (k == newest || !strcmp(have, want)) continue;
            if (bs[k].n) { /* what was there, kept as a zip */
                char cur[PATH_MAX_LEN];
                snprintf(cur, sizeof cur, "%s/tmp/%s-shared.zip", plat_data_dir(), id);
                if (bundle_zip(&bs[k], cur) == 0) backup_file(c, cur, a->rom_id);
                unlink(cur);
            }
            for (int f = 0; f < bs[k].n; f++) unlink(bs[k].files[f].path);
            mkdir_p(bs[k].dir);
            for (int f = 0; f < bs[newest].n; f++) {
                char to[PATH_MAX_LEN];
                path_join(to, sizeof to, bs[k].dir, bs[newest].files[f].name);
                if (copy_file(bs[newest].files[f].path, to) == 0) set_file_mtime(to, file_mtime(bs[newest].files[f].path));
            }
            LOGI("shared save: %s's GameCube saves -> %s", id, bs[k].dir);
            note_shared(whose[k]->map, 0);
            drop_resume(c, whose[k]);
            copied++;
        }
        for (int k = 0; k < n; k++) bundle_free(&bs[k]);
    }
    return copied;
}

/* Game ids, save ids and what was synced belong to one RomM server (and one
 * device on it). Paired with another, they mean nothing there: they're
 * forgotten, and the games are matched again by name. */
static void server_id(char *out, size_t n) {
    config_lock();
    snprintf(out, n, "%s|%s", g_cfg.server_url, g_cfg.device_id);
    config_unlock();
}

/* keep_roms: other accounts here are paired with the same RomM, so the games
 * found on it are still those games. */
static void forget_server_records(int keep_roms) {
    static const char *const sections[] = {"roms", "saves", "states", "conflicts", "memcards", "too_big"};
    for (size_t i = keep_roms ? 1 : 0; i < sizeof sections / sizeof sections[0]; i++) {
        cJSON *sec = state_section(sections[i]);
        while (sec->child) cJSON_Delete(cJSON_DetachItemViaPointer(sec, sec->child));
    }
    cJSON_DeleteItemFromObjectCaseSensitive(state_section("server"), "upload_limit");
    cJSON_DeleteItemFromObjectCaseSensitive(state_section("server"), "upload_limit_at");
    __atomic_add_fetch(&g_forgot, 1, __ATOMIC_RELAXED);
}

void sync_new_pairing(void) {
    char id[700];
    server_id(id, sizeof id);
    config_lock();
    const int others = config_others_paired();
    config_unlock();
    state_lock();
    forget_server_records(others);
    jset_str(state_section("server"), "id", id);
    state_save();
    state_unlock();
    LOGI("new pairing: %s", others ? "what this account syncs starts over" : "the games are matched again");
}

/* Not while a sync runs: it would find the new address with the old id and
 * take it for another server. */
int sync_server_moved(const char *base, const char *username, const char *user_id) {
    char was[sizeof g_cfg.server_url], name[sizeof g_cfg.username], uid[sizeof g_cfg.user_id], id[700];
    if (pthread_mutex_trylock(&g_run_lock) != 0) return -2;
    config_lock();
    str_copy(was, sizeof was, g_cfg.server_url);
    str_copy(name, sizeof name, g_cfg.username);
    str_copy(uid, sizeof uid, g_cfg.user_id);
    str_copy(g_cfg.server_url, sizeof g_cfg.server_url, base);
    if (username[0]) str_copy(g_cfg.username, sizeof g_cfg.username, username);
    if (user_id[0]) str_copy(g_cfg.user_id, sizeof g_cfg.user_id, user_id);
    int rc = config_save() ? -1 : 0;
    if (rc) {
        str_copy(g_cfg.server_url, sizeof g_cfg.server_url, was);
        str_copy(g_cfg.username, sizeof g_cfg.username, name);
        str_copy(g_cfg.user_id, sizeof g_cfg.user_id, uid);
    }
    config_unlock();
    if (!rc) {
        server_id(id, sizeof id);
        state_lock();
        jset_str(state_section("server"), "id", id);
        state_save();
        state_unlock();
    }
    pthread_mutex_unlock(&g_run_lock);
    return rc;
}

/* The same check at every sync, for a config changed some other way. A state
 * from before servers were recorded belongs to the server paired now. */
static void forget_other_server(void) {
    char id[700];
    server_id(id, sizeof id);
    state_lock();
    cJSON *meta = state_section("server");
    const char *was = jget_str(meta, "id", NULL);
    if (was && strcmp(was, id) != 0) {
        forget_server_records(0);
        LOGI("paired with another RomM server: matching the games again");
    }
    jset_str(meta, "id", id);
    state_save();
    state_unlock();
}

/* gopher64's name for a game's save files (n64_gopher_name: a SHA-256 of
 * the whole ROM), kept in the state's roms entry while the file and the
 * naming rules stay the same. */
static int gopher_name(const local_rom *r, const char *file, char *out, size_t n) {
    const double size = (double)file_size(file), mtime = (double)file_mtime(file);
    state_lock();
    const cJSON *e = state_entry("roms", r->path);
    const int fresh = e && jget_num(e, "g64_size", -1) == size && jget_num(e, "g64_mtime", -1) == mtime &&
                      jget_num(e, "g64_rules", 1) == N64_GOPHER_RULES;
    str_copy(out, n, fresh ? jget_str(e, "g64_name", "") : "");
    state_unlock();
    if (out[0]) return 0;
    if (n64_gopher_name(file, out, n) != 0) return -1;
    state_lock();
    cJSON *w = state_entry("roms", r->path);
    if (w) {
        jset_str(w, "g64_name", out);
        jset_num(w, "g64_size", size);
        jset_num(w, "g64_mtime", mtime);
        jset_num(w, "g64_rules", N64_GOPHER_RULES);
    }
    state_unlock();
    return 0;
}

/* A .7z gopher64 plays but RommPS can't hash: said once a file, not every
 * sync. 1 the first time for this file as it is. */
static int seven_zip_news(const local_rom *r, const char *file) {
    const double size = (double)file_size(file), mtime = (double)file_mtime(file);
    state_lock();
    cJSON *w = state_entry("roms", r->path);
    const int news = w && (jget_num(w, "g64_7z_size", -1) != size || jget_num(w, "g64_7z_mtime", -1) != mtime);
    if (news) {
        jset_num(w, "g64_7z_size", size);
        jset_num(w, "g64_7z_mtime", mtime);
    }
    state_unlock();
    return news;
}

/* Mupen64Plus standalone's N64 saves (n64.h). A .srm newer than its
 * files (from RomM or another emulator) goes out to them, not while it runs:
 * it reads them as a game starts and writes them over as it saves. Then files
 * it saved since the last look go into the .srm the sync sees. */
static void n64_split_pass(const scan_ctx *c) {
    for (int i = 0; i < c->nroms; i++) {
        const local_rom *r = &c->roms[i];
        const profile_map *m = r->map;
        if (!m->n64_split_dir[0] || !r->rom_id || !r->rules.sync_saves || !r->n64_md5[0]) continue;
        char file[PATH_MAX_LEN], name[256], shadow[PATH_MAX_LEN];
        if (game_file(r, file, sizeof file) != 0) continue;
        if (!strcmp(m->emulator, "gopher64")) {
            if (gopher_name(r, file, name, sizeof name) != 0) {
                if (str_ieq(path_ext(file), ".7z") && seven_zip_news(r, file))
                    LOGI("not syncing %s saves for %s: it's a .7z file, and RommPS can't open .7z files to work out the save's name",
                         emu_name(m), path_basename(file));
                else
                    LOGD("%s: no name for its save (not an N64 ROM gopher64 reads)", path_basename(file));
                continue;
            }
        } else if (n64_mupen_name(m->n64_split_dir, m->n64_ini, file, r->n64_md5, name, sizeof name) != 0) {
            LOGD("%s: no name for its save (no %s)", path_basename(file), m->n64_ini);
            continue;
        }
        download_target(r, "", c->slot, c, shadow, sizeof shadow);
        const int console_order = !strcmp(m->emulator, "gopher64");
        if (emulator_closed(m) && n64_unfold(m->n64_split_dir, name, shadow, is_fresh(shadow), console_order) > 0)
            LOGI("%s's save is in %s's files now (%s)", path_basename(file), emu_name(m), name);
        if (!is_fresh(shadow) && n64_fold(m->n64_split_dir, name, shadow, console_order) > 0) LOGD("%s: %s's files joined into %s", name, emu_name(m), shadow);
    }
}

/* only_rom limits the transfers to one game; the rest wait for the next sync. */
static void run_sync(const char *reason, int only_rom, sync_result *res) {
    memset(res, 0, sizeof *res);
    /* Some of the saves in place may be another person's: nothing moves until
     * they're back where they were (users_tick). */
    if (saveswap_pending()) {
        snprintf(res->error, sizeof res->error, "saves are being put back in place");
        return;
    }
    g_shared_to[0] = 0;
    g_shared = g_shared_bundles = 0;
    forget_other_server();
    library_settle_installs(); /* before the scan: a game uninstalled on the console isn't one of ours any more */
    scan_ctx c;
    set_phase("scanning local files");
    int ready = scan_prepare(&c) == 0;
    /* Games RomM let go are matched again before anything moves, so their
     * saves sync with what they're matched to now, this time. */
    if (ready && !only_rom && forget_gone_roms() > 0) {
        scan_free(&c);
        ready = scan_prepare(&c) == 0;
    }
    if (!ready) {
        if (c.server_status == 0 && http_out_of_memory()) snprintf(res->error, sizeof res->error, "out of memory");
        else if (romm_trouble(res->error, sizeof res->error) != LINK_OK) LOGD("no sync: %s", res->error);
        else if (c.server_status) snprintf(res->error, sizeof res->error, "RomM answered with an error (HTTP %ld)", c.server_status);
        else snprintf(res->error, sizeof res->error, "cannot reach RomM server");
        res->unreachable = c.server_status == 0;
        res->server_error = c.server_status >= 500;
        scan_free(&c);
        return;
    }
    romm_update_device_name();
    const int who = romm_check_user();
    if (who) {
        snprintf(res->error, sizeof res->error, who == -1 ? "This pairing belongs to another RomM user, so nothing synced" : "RomM didn't say whose pairing this is, so nothing synced");
        res->unreachable = who == -2;
        scan_free(&c);
        return;
    }
    n64_split_pass(&c);
    share_saves(&c);
    scan_saves(&c);
    LOGI("sync (%s): %d local roms, %d saves, %d states", reason, c.nroms, c.nsaves, c.nstates);

    set_phase("negotiating with server");
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "device_id", c.device_id);
    cJSON *arr = cJSON_AddArrayToObject(body, "saves");
    for (int i = 0; i < c.nsaves; i++) {
        local_file *f = &c.saves[i];
        char ts[40];
        iso8601_utc(f->mtime, ts, sizeof ts);
        cJSON *s = cJSON_CreateObject();
        cJSON_AddNumberToObject(s, "rom_id", f->rom_id);
        cJSON_AddStringToObject(s, "file_name", f->is_bundle ? f->upload_name : server_name_of(f));
        cJSON_AddStringToObject(s, "slot", f->slot);
        cJSON_AddStringToObject(s, "emulator", f->map->emulator);
        cJSON_AddStringToObject(s, "content_hash", f->hash);
        cJSON_AddStringToObject(s, "updated_at", ts);
        cJSON_AddNumberToObject(s, "file_size_bytes", (double)f->size);
        cJSON_AddItemToArray(arr, s);
    }
    long st = 0;
    cJSON *neg = romm_call("POST", "/api/sync/negotiate", body, &st);
    cJSON_Delete(body);
    if (st != 200 || !neg) {
        char d[200];
        romm_error_detail(neg, d, sizeof d);
        snprintf(res->error, sizeof res->error, "negotiate failed (HTTP %ld) %s", st, d);
        res->unreachable = st == 0;
        res->server_error = st >= 500;
        cJSON_Delete(neg);
        scan_free(&c);
        return;
    }
    int session_id = (int)jget_num(neg, "session_id", 0);
    /* A running game would overwrite a downloaded save, so downloads wait until
     * it closes. The sync right after launch still downloads. */
    int upload_only = (g_game_running && strcmp(reason, "game started") != 0 && !only_rom) ||
                      !strcmp(reason, SYNC_LEAVING); /* their saves are about to be put away */

    const cJSON *op;
    int nops = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(neg, "operations")), k = 0;
    int last_rom = 0, roms_touched = 0;
    cJSON_ArrayForEach(op, cJSON_GetObjectItemCaseSensitive(neg, "operations")) {
        char ph[64];
        snprintf(ph, sizeof ph, "syncing saves (%d/%d)", ++k, nops);
        set_phase(ph);
        const char *action = jget_str(op, "action", "");
        int rom_id = (int)jget_num(op, "rom_id", 0);
        int save_id = (int)jget_num(op, "save_id", 0);
        const char *slot = jget_str(op, "slot", "");
        if (only_rom && rom_id != only_rom) continue;
        if (g_stop) {
            res->deferred++;
            continue;
        }
        if (!our_slot(&c, slot)) continue; /* another device's slot: its saves stay its own */
        const local_file *f = find_save(&c, rom_id, slot);

        const char *server_hash = jget_str(op, "server_content_hash", "");
        if (f && !f->is_bundle && save_id > 0 && strcmp(server_hash, f->hash) != 0 &&
            same_as_romm(f->path, f->hash, server_hash)) {
            /* Whatever RomM's clock says: the two are one save. */
            synced_as_is(&c, f, save_id, server_hash);
            res->noop++;
            continue;
        }
        if (!strcmp(action, "no_op") && f && server_hash[0] && strcmp(server_hash, f->hash) != 0) {
            /* RomM thinks in whole seconds, so a change right after a sync can
             * come back as "nothing to do" while the hashes disagree. Trust our
             * own record of which side moved instead. */
            state_lock();
            cJSON *e = state_entry("saves", f->path);
            int local_changed = !e || strcmp(jget_str(e, "hash", ""), f->hash) != 0;
            /* Neither moved: RomM's is the version synced last, and this one
             * is as that sync left it. Two forms of one save (a zip without
             * the device save kept here), downloaded again forever otherwise. */
            const int romm_same = e && !strcmp(jget_str(e, "server_hash", ""), server_hash);
            state_unlock();
            action = local_changed ? "upload" : romm_same ? "no_op" : "download";
        }
        if (!strcmp(action, "no_op")) {
            if (f) {
                state_lock();
                cJSON *e = state_entry("saves", f->path);
                int changed = !e || strcmp(jget_str(e, "hash", ""), f->hash);
                state_unlock();
                if (changed) record_save(f, save_id, NULL, server_hash);
                else {
                    state_lock();
                    state_entry_remove("conflicts", f->path);
                    state_unlock();
                }
            }
            res->noop++;
            continue;
        }

        int want_up = !strcmp(action, "upload"), want_down = !strcmp(action, "download");
        int overwrite = 0, is_conflict = !strcmp(action, "conflict");
        if (want_down && f) {
            /* With no sync history RomM just goes by timestamps, which is how you
             * lose a save. Unsynced local changes are never overwritten; call it
             * a conflict and let a human decide. */
            state_lock();
            cJSON *e = state_entry("saves", f->path);
            int local_dirty = !e || strcmp(jget_str(e, "hash", ""), f->hash) != 0;
            state_unlock();
            if (local_dirty && !only_device_new(f)) {
                is_conflict = 1;
                want_down = 0;
            }
        }
        if (is_conflict && f && only_device_new(f)) {
            /* Both moved, by RomM's clock; here only the device save, never synced before. */
            is_conflict = 0;
            want_down = 1;
        }
        if (want_up && f && save_id > 0 && server_hash[0] && strcmp(server_hash, f->hash) != 0) {
            /* The same trap the other way round: a file this device never synced,
             * against a save RomM already has. Its timestamp says nothing (a fresh
             * install, or an emulator's starter NVRAM, is "newer" than years of
             * progress), so it doesn't get to replace the server's on a hunch.
             * One saved while we watched its emulator run is progress: it goes. */
            state_lock();
            const int unknown = state_entry("saves", f->path) == NULL;
            state_unlock();
            if (unknown && !saved_in_last_run(f->map, f->mtime)) {
                is_conflict = 1;
                want_up = 0;
            }
        }
        if ((want_up || is_conflict) && f && f->device_only && save_id > 0) {
            /* The game's device save alone, and RomM's save may have the
             * user's too. Sent, it'd be RomM's newest; RommPS 1.4.2 and older
             * put whatever a zip holds in the user's folder, so their copy of
             * the user's save would go with it. Never sent over one: RomM's
             * comes down instead (this one backed up first), as a game with
             * its user's save missing here gets it (restore_missing_bundles). */
            const int has = romm_has_user_save(f->rom, f->game_id, save_id, server_hash);
            if (has < 0) {
                LOGW("%s: only its device save is here, and RomM's save can't be looked at: nothing sent", f->path);
                res->skipped++;
                continue;
            }
            if (has > 0) {
                LOGI("%s: only its device save is here, RomM's save comes down", f->path);
                want_up = overwrite = is_conflict = 0;
                want_down = 1;
            }
        }
        if (is_conflict && f) {
            conflict_policy p = c.policy;
            if (p == CONFLICT_NEWEST) {
                time_t srv = iso8601_parse(jget_str(op, "server_updated_at", ""));
                p = f->mtime >= srv ? CONFLICT_LOCAL : CONFLICT_SERVER;
            }
            if (p == CONFLICT_LOCAL) want_up = overwrite = 1;
            else if (p == CONFLICT_SERVER && upload_only) {
                res->deferred++;
                continue;
            } else if (p == CONFLICT_SERVER) want_down = 1;
            else {
                record_conflict(f, op);
                res->conflicts++;
                continue;
            }
        }

        if (want_up && f && refused_as_too_big(f)) {
            LOGD("%s: still too big for RomM, not sent", f->path);
            res->skipped++; /* said when it was refused */
            continue;
        }
        if (want_up && f) {
            long ust = 0;
            if (do_upload(&c, f, session_id, overwrite, &ust) == 0) {
                res->uploaded++;
                if (last_rom != rom_id) roms_touched++;
                last_rom = rom_id;
                char kept[48];
                snprintf(kept, sizeof kept, "Kept this %s's", plat_here());
                events_add("save", "uploaded", rom_id, f->path, emu_name(f->map), overwrite ? kept : NULL);
            } else if (ust == 409) {
                /* The server copy changed since negotiate. */
                record_conflict(f, op);
                res->conflicts++;
            } else if (ust == 413) {
                say_too_big(f);
                res->skipped++;
            } else {
                res->failed++;
                events_add("save", "failed", rom_id, f->path, emu_name(f->map), "Upload failed");
            }
        } else if (want_down && upload_only) {
            res->deferred++;
        } else if (want_down) {
            const local_rom *r = f ? f->rom : rom_for_slot(&c, rom_id, slot, jget_str(op, "emulator", NULL));
            if (!r) {
                res->skipped++; /* game isn't on this console */
                continue;
            }
            if (xbox_image(r) && !emulator_closed(r->map)) {
                res->deferred++; /* not onto a disk xemu has open */
                continue;
            }
            char gid[GAME_ID_MAX];
            if (r->map->save_layout[0] && rom_game_id(r, gid, sizeof gid) != 0) {
                say_unreadable(r); /* once; failing again every sync mends nothing */
                res->skipped++;
                continue;
            }
            if (r->map->save_layout[0] && console_game_open(r, gid)) {
                say_save_waits(r);
                res->deferred++; /* not onto save data the console has open */
                continue;
            }
            char dest[PATH_MAX_LEN];
            int ok;
            const char *why = "Download failed";
            if (r->map->save_layout[0]) {
                const int rc = do_download_bundle(&c, save_id, r, slot, session_id, jget_str(op, "server_content_hash", ""), 1);
                if (rc == -3) {
                    res->skipped++; /* came down before and wasn't the game's (said then) */
                    continue;
                }
                if (rc == 1) {
                    res->noop++; /* it's the files here already */
                    continue;
                }
                if (rc == -2) why = "RomM's save doesn't match this game here";
                ok = rc == 0;
            } else {
                if (f)
                    str_copy(dest, sizeof dest, f->path);
                else
                    download_target(r, jget_str(op, "file_name", ""), slot, &c, dest, sizeof dest);
                if (!f && same_as_romm(dest, NULL, server_hash)) {
                    /* A file the scan doesn't take for a save (another slot's,
                     * "autosave-rtc"), there already as RomM has it. */
                    local_file here;
                    memset(&here, 0, sizeof here);
                    str_copy(here.path, sizeof here.path, dest);
                    here.rom_id = rom_id;
                    str_copy(here.slot, sizeof here.slot, slot);
                    synced_as_is(&c, &here, save_id, server_hash);
                    res->noop++;
                    continue;
                }
                int rc = do_download(&c, save_id, dest, f, r, rom_id, slot, session_id, jget_str(op, "server_content_hash", ""),
                                     jget_str(op, "server_updated_at", ""), 1);
                if (rc == -2) {
                    record_conflict(f, op);
                    res->conflicts++;
                    events_add("save", "conflict", rom_id, dest, emu_name(r->map), "RomM's card is blank");
                    continue;
                }
                ok = rc == 0;
            }
            const char *where = r->map->save_layout[0] ? r->path : dest;
            if (ok) {
                res->downloaded++;
                events_add("save", "downloaded", rom_id, where, emu_name(r->map), is_conflict ? "Kept RomM's" : NULL);
            } else {
                res->failed++;
                events_add("save", "failed", rom_id, where, emu_name(r->map), why);
            }
        } else {
            res->skipped++;
        }
    }
    /* A save changed since its last sync that RomM gave no answer for stays
     * as it is: say so, or nobody ever knows why it didn't go up. */
    for (int i = 0; i < c.nsaves; i++) {
        const local_file *f = &c.saves[i];
        if (only_rom && f->rom_id != only_rom) continue;
        int answered = 0;
        cJSON_ArrayForEach(op, cJSON_GetObjectItemCaseSensitive(neg, "operations"))
            if ((int)jget_num(op, "rom_id", 0) == f->rom_id && !strcmp(jget_str(op, "slot", ""), f->slot)) answered = 1;
        if (answered) continue;
        state_lock();
        const cJSON *e = state_entry("saves", f->path);
        const int changed = !e || strcmp(jget_str(e, "hash", ""), f->hash) != 0;
        state_unlock();
        if (changed)
            LOGW("%s changed since its last sync, but RomM gave no answer for it (game %d, slot %s)", f->path, f->rom_id,
                 f->slot);
    }
    /* What went up just now changed RomM's lists: asked again from here. */
    cJSON_Delete(c.romm_saves);
    c.romm_saves = NULL;
    /* The games RomM has saves of: as negotiate said, those uploaded now,
     * and those synced here before. */
    if (!only_rom) {
        c.romm_has = cJSON_CreateObject();
        cJSON_ArrayForEach(op, cJSON_GetObjectItemCaseSensitive(neg, "operations")) {
            char key[16];
            snprintf(key, sizeof key, "%d", (int)jget_num(op, "rom_id", 0));
            if (!cJSON_GetObjectItemCaseSensitive(c.romm_has, key)) cJSON_AddTrueToObject(c.romm_has, key);
        }
        for (int i = 0; i < c.nsaves; i++) {
            char key[16];
            snprintf(key, sizeof key, "%d", c.saves[i].rom_id);
            if (!cJSON_GetObjectItemCaseSensitive(c.romm_has, key)) cJSON_AddTrueToObject(c.romm_has, key);
        }
        /* Negotiate leaves out what this device already synced and RomM
         * hasn't changed since: those games are known from the records. */
        state_lock();
        const cJSON *rec;
        cJSON_ArrayForEach(rec, state_section("saves")) {
            char key[16];
            snprintf(key, sizeof key, "%d", (int)jget_num(rec, "rom_id", 0));
            if (!cJSON_GetObjectItemCaseSensitive(c.romm_has, key)) cJSON_AddTrueToObject(c.romm_has, key);
        }
        state_unlock();
    }
    cJSON_Delete(neg);
    if (!upload_only) {
        set_phase("restoring missing saves");
        res->downloaded += restore_missing_saves(&c, only_rom);
        res->downloaded += restore_missing_bundles(&c, only_rom);
        set_phase("sharing saves between emulators");
        res->downloaded += share_bundle_saves(&c, only_rom);
        /* Saves put on RomM without a slot (its web page): looked for at
         * startup, by hand and every so often; not after a game closes or a
         * save changes here, which are about this console's own saves and
         * should be quick. */
        if (strcmp(reason, "game exited") != 0 && strcmp(reason, "save changed") != 0) {
            set_phase("saves from other devices");
            res->downloaded += fetch_slotless_saves(&c, only_rom);
        }
    }

    set_phase("finishing");
    cJSON *done = cJSON_CreateObject();
    cJSON_AddNumberToObject(done, "operations_completed", res->uploaded + res->downloaded + res->noop);
    cJSON_AddNumberToObject(done, "operations_failed", res->failed);
    pthread_mutex_lock(&g_req_lock);
    cJSON *ps = only_rom ? NULL : g_play_sessions;
    if (!only_rom) g_play_sessions = NULL;
    pthread_mutex_unlock(&g_req_lock);
    if (ps) {
        /* If one game's save changed, that's the game that was played. */
        cJSON *e;
        cJSON_ArrayForEach(e, ps) {
            cJSON_DeleteItemFromObjectCaseSensitive(e, "title_id");
            if (roms_touched == 1) cJSON_AddNumberToObject(e, "rom_id", last_rom);
            cJSON_AddStringToObject(e, "save_slot", c.slot);
        }
        cJSON_AddItemToObject(done, "play_sessions", ps);
    }
    char p[128];
    snprintf(p, sizeof p, "/api/sync/sessions/%d/complete", session_id);
    long cst = 0;
    cJSON_Delete(romm_call("POST", p, done, &cst));
    cJSON_Delete(done);
    if (cst != 200) LOGW("session complete returned HTTP %ld", cst);

    int do_states;
    config_lock();
    do_states = g_cfg.sync_states;
    config_unlock();
    if (do_states) {
        set_phase("syncing save states");
        if (do_states == 2 && !upload_only) res->states_down = sync_states_down(&c, only_rom);
        res->states_up = sync_states_up(&c, only_rom);
    }

    if (!only_rom) res->cards = memcard_sync(upload_only, &res->cards_down);
    /* A save that just came down reaches the other emulators that share it. */
    share_saves(&c);
    n64_split_pass(&c);

    /* BIOS files last: a first sync can bring hundreds of MB of them (Switch
     * firmware), and saves shouldn't wait on that. Not while a game runs: its
     * emulator may be reading the folder. */
    if (!only_rom && !upload_only) {
        set_phase("BIOS files");
        firmware_sync(c.maps, c.nmaps, c.platforms, 0, NULL);
    }

    state_lock();
    state_save();
    state_unlock();
    scan_free(&c);
}

/* Runs a sync and adds it to the history. */
static void run_and_record(const char *reason, int only_rom, sync_result *r) {
    pthread_mutex_lock(&g_run_lock);
    events_set_sync(reason);
    g_running = 1;
    char whose[200];
    if (users_verify(whose, sizeof whose)) {
        memset(r, 0, sizeof *r);
        str_copy(r->error, sizeof r->error, whose);
    } else {
        run_sync(reason, only_rom, r);
    }
    g_running = 0;
    g_last_run = time(NULL);
    set_phase("idle");
    pthread_mutex_unlock(&g_run_lock);
    events_save();

    cJSON *h = cJSON_CreateObject();
    g_sync_count++;
    cJSON_AddNumberToObject(h, "time", (double)g_last_run);
    cJSON_AddStringToObject(h, "reason", reason);
    cJSON_AddNumberToObject(h, "uploaded", r->uploaded);
    cJSON_AddNumberToObject(h, "downloaded", r->downloaded);
    cJSON_AddNumberToObject(h, "conflicts", r->conflicts);
    cJSON_AddNumberToObject(h, "skipped", r->skipped);
    cJSON_AddNumberToObject(h, "failed", r->failed);
    cJSON_AddNumberToObject(h, "states_uploaded", r->states_up);
    cJSON_AddNumberToObject(h, "states_downloaded", r->states_down);
    cJSON_AddNumberToObject(h, "deferred", r->deferred);
    cJSON_AddNumberToObject(h, "cards_uploaded", r->cards);
    cJSON_AddNumberToObject(h, "cards_downloaded", r->cards_down);
    if (r->error[0]) cJSON_AddStringToObject(h, "error", r->error);
    state_lock();
    state_history_add(h);
    state_save();
    state_unlock();
}

static int sync_summary(const sync_result *r, char *out, size_t n);

static int notify_on(void) {
    config_lock();
    int notify = g_cfg.notify;
    config_unlock();
    return notify;
}

/* The console can lose the server for a few minutes while the rest
 * of the LAN reaches it fine, and the sync a game launch asked for was then
 * gone until the next periodic one. A sync the server never answered is
 * tried again after 1, 2 and 4 minutes, quietly; only giving up gets a toast.
 * The retry only uploads while a game runs, like any sync but the launch one. */
#define RETRY_FIRST_SEC 60
#define MAX_RETRIES 3
/* XPSemu takes a while to go after it leaves the screen: its disk is read
 * again every 20 s, for 2 minutes, once nothing's in front. */
#define DISK_RETRY_SEC 20
#define MAX_DISK_RETRIES 6

static volatile time_t g_retry_at;
static int g_retries, g_disk_retries;

/* One notification an outage, not one a failed sync (every game start and
 * exit asks for one, and the clock does every few minutes): the user is told
 * once that syncing fails, and once more if it turns out to need them. A sync
 * that works ends the outage. One the user asked for always says how it went. */
enum { TOLD_NOTHING, TOLD_FAILING, TOLD_NEEDS_THEM };
static volatile int g_told;

/* Paired again, with another server or at another address: what was said of
 * the one before says nothing of this one. */
void sync_outage_over(void) { g_told = TOLD_NOTHING; }

static void notify_failed(romm_link link, const sync_result *r) {
    char why[256], ip[64] = "";
    if (link != LINK_SIGNED_OUT) {
        plat_notify("%s: couldn't sync\n%s", plat_product(),
                    romm_trouble(why, sizeof why) ? why : r->unreachable ? "Check your connection" : r->error);
        return;
    }
    if (plat_app_installed()) {
        plat_notify("%s: RomM signed this %s out\nPair it again in Settings", plat_product(), plat_here());
        return;
    }
    config_lock();
    const int port = g_cfg.web_port;
    config_unlock();
    plat_local_ip(ip, sizeof ip);
    plat_notify("%s: RomM signed this %s out\nPair it again at http://%s:%d", plat_product(), plat_here(),
                ip[0] ? ip : "127.0.0.1", port);
}

int sync_retry_due(void) {
    time_t at = g_retry_at;
    if (!at || time(NULL) < at) return 0;
    g_retry_at = 0;
    return 1;
}

static void *worker(void *arg) {
    (void)arg;
    for (;;) {
        char reason[64];
        pthread_mutex_lock(&g_req_lock);
        while (!g_req_reason[0]) pthread_cond_wait(&g_req_cond, &g_req_lock);
        str_copy(reason, sizeof reason, g_req_reason);
        g_req_reason[0] = 0;
        pthread_mutex_unlock(&g_req_lock);

        if (!config_is_paired()) continue;
        /* Only manual syncs run until setup is finished, and none at all
         * with save sync off (RomM is then only where games come from). */
        int ready, on;
        config_lock();
        ready = g_cfg.setup_complete;
        on = g_cfg.save_sync;
        config_unlock();
        if (!on) {
            LOGI("sync (%s) skipped: save sync is off", reason);
            continue;
        }
        if (!ready && strcmp(reason, "manual") != 0 && strcmp(reason, "first sync") != 0) {
            LOGI("sync (%s) skipped: setup not finished", reason);
            continue;
        }
        sync_result r;
        const unsigned mark = events_seq();
        g_disk_busy = 0;
        run_and_record(reason, 0, &r);

        int retry_in = 0;
        /* A 5xx gets the same quiet tries as no answer at all. RomM throws the
         * odd 500 for no reason it ever tells us, and it's gone a second later:
         * not worth a "couldn't sync" on screen unless it sticks around. */
        if (r.error[0] && (r.unreachable || r.server_error) && g_retries < MAX_RETRIES) {
            /* ROMM_SYNC_RETRY_SEC shortens the wait in tests. */
            const char *env = getenv("ROMM_SYNC_RETRY_SEC");
            retry_in = (env && atoi(env) > 0 ? atoi(env) : RETRY_FIRST_SEC) << g_retries++;
            g_retry_at = time(NULL) + retry_in;
        } else if (g_disk_busy && !g_game_running && g_disk_retries < MAX_DISK_RETRIES) {
            g_disk_retries++;
            g_retry_at = time(NULL) + DISK_RETRY_SEC;
            LOGI("Xbox saves wait for XPSemu to finish closing: looking again in %ds", DISK_RETRY_SEC);
        } else {
            g_retries = 0;
            if (!g_disk_busy || g_game_running) g_disk_retries = 0;
            g_retry_at = 0;
        }

        int notify = notify_on();
        if (r.error[0]) {
            if (retry_in) LOGE("sync failed: %s; trying again in %ds", r.error, retry_in);
            else LOGE("sync failed: %s", r.error);
            const romm_link link = romm_link_state();
            const int tell = link == LINK_NOT_ROMM || link == LINK_SIGNED_OUT ? TOLD_NEEDS_THEM : TOLD_FAILING;
            /* Nothing while it's still being tried again, unless the user asked. */
            if ((!retry_in && tell > g_told) || !strcmp(reason, "manual")) {
                if (notify) notify_failed(link, &r);
                if (tell > g_told) g_told = tell;
            }
        } else {
            g_told = TOLD_NOTHING;
            /* Issue #10 - Added notification and log file for memory card operations. */
            LOGI("sync done: %d up, %d down, %d conflicts, %d failed, %d states, %d cards up, %d cards down; largest free block %d MB",
                 r.uploaded, r.downloaded, r.conflicts, r.failed, r.states_up, r.cards, r.cards_down, mem_largest_mb());
            char text[200], games[400];
            if (notify && sync_summary(&r, text, sizeof text)) {
                if (events_games(mark, 3, games, sizeof games)) plat_notify("%s: %s\n%s", plat_product(), games, text);
                else plat_notify("%s: %s", plat_product(), text);
            }
        }
    }
    return NULL;
}

/* What a sync did, for its notification: "2 saves uploaded, 1 state downloaded, 1
 * conflict to resolve". 0 when it did nothing worth telling. */
static int sync_summary(const sync_result *r, char *out, size_t n) {
    /* Saves handed from one emulator to another aren't from RomM: said as
     * where they went. */
    const int down = r->downloaded - g_shared_bundles;
    struct { int count; const char *one, *many; } parts[] = {
        {r->uploaded, "save uploaded", "saves uploaded"},       {down, "save downloaded", "saves downloaded"},
        {r->states_up, "state uploaded", "states uploaded"},    {r->states_down, "state downloaded", "states downloaded"},
        {r->cards, "memory card uploaded", "memory cards uploaded"}, {r->cards_down, "memory card downloaded", "memory cards downloaded"},
        {r->conflicts, "conflict to resolve", "conflicts to resolve"}, {r->failed, "failed", "failed"}};
    size_t o = 0;
    out[0] = 0;
    for (size_t i = 0; i < sizeof parts / sizeof parts[0] && o < n; i++)
        if (parts[i].count > 0)
            o += (size_t)snprintf(out + o, n - o, "%s%d %s", o ? ", " : "", parts[i].count,
                                  parts[i].count == 1 ? parts[i].one : parts[i].many);
    if (g_shared && g_shared_to[0] && o < n) {
        /* "now in RetroArch and Crux2" */
        char names[200];
        str_copy(names, sizeof names, g_shared_to);
        int count = 1;
        for (char *p = names; *p; p++) count += *p == '|';
        o += (size_t)snprintf(out + o, n - o, "%snow in ", o ? ", " : "");
        int k = 0;
        char *save = NULL;
        for (char *t = strtok_r(names, "|", &save); t && o < n; t = strtok_r(NULL, "|", &save), k++)
            o += (size_t)snprintf(out + o, n - o, "%s%s", k == 0 ? "" : k == count - 1 ? " and " : ", ", t);
    }
    return o > 0;
}

void sync_init(void) {
    thread_start(worker, NULL);
}

static void plural(char *out, size_t n, int count, const char *what) {
    snprintf(out, n, "%d %s%s", count, what, count == 1 ? "" : "s");
}

void download_notice(char *out, size_t n, const char *name, const char *system) {
    if (system && system[0]) snprintf(out, n, "%s\nDownloaded for %s", name, system);
    else snprintf(out, n, "%s\nDownloaded", name);
}

int sync_game(int rom_id, const char *name, const char *system, const char *problem, sync_game_result *out) {
    memset(out, 0, sizeof *out);
    config_lock();
    int ready = g_cfg.setup_complete && g_cfg.save_sync;
    config_unlock();
    if (!config_is_paired() || !ready) return -1;

    sync_result r;
    run_and_record("game downloaded", rom_id, &r);
    out->saves = r.uploaded + r.downloaded;
    out->states = r.states_up + r.states_down;
    out->conflicts = r.conflicts;
    out->failed = r.failed || r.error[0];
    LOGI("saves for %s: %d saves, %d states, %d conflicts%s", name, out->saves, out->states, out->conflicts,
         out->failed ? ", some failed" : "");
    if (!notify_on()) return 0;
    char head[400];
    download_notice(head, sizeof head, name, system);
    if (problem && problem[0]) {
        plat_notify("%s: %s, but %s", plat_product(), head, problem);
    } else if (out->failed) {
        plat_notify("%s: %s, but its saves couldn't sync", plat_product(), head);
    } else if (out->conflicts) {
        plat_notify("%s: %s, with a save conflict to resolve", plat_product(), head);
    } else if (out->saves || out->states) {
        char saves[32] = "", states[32] = "";
        if (out->saves) plural(saves, sizeof saves, out->saves, "save");
        if (out->states) plural(states, sizeof states, out->states, "state");
        plat_notify("%s: %s, with %s%s%s", plat_product(), head, saves, out->saves && out->states ? " and " : "", states);
    } else {
        plat_notify("%s: %s", plat_product(), head);
    }
    return 0;
}

void sync_before_game(int rom_id) {
    config_lock();
    const int ready = g_cfg.setup_complete && g_cfg.save_sync;
    config_unlock();
    if (!config_is_paired() || !ready) return;
    sync_result r;
    run_and_record("game about to start", rom_id, &r);
    LOGI("saves before the game: %d up, %d down, %d conflicts%s%s", r.uploaded, r.downloaded, r.conflicts,
         r.error[0] ? ", " : "", r.error);
}

void sync_request(const char *reason) {
    pthread_mutex_lock(&g_req_lock);
    if (!g_req_reason[0]) str_copy(g_req_reason, sizeof g_req_reason, reason);
    pthread_cond_signal(&g_req_cond);
    pthread_mutex_unlock(&g_req_lock);
}

int sync_is_running(void) { return g_running; }

void sync_stop(int on) { g_stop = on; }
void sync_pause(void) { pthread_mutex_lock(&g_run_lock); }
void sync_resume(void) { pthread_mutex_unlock(&g_run_lock); }
time_t sync_last_run(void) { return g_last_run; }

void sync_add_play_session(time_t start, time_t end, const char *title_id) {
    /* The emulator's last run, for saves made in it (saved_in_last_run). */
    if (title_id && title_id[0]) {
        state_lock();
        cJSON *run = state_entry_ensure("runs", title_id);
        jset_num(run, "start", (double)start);
        jset_num(run, "end", (double)end);
        state_save();
        state_unlock();
    }
    if (end - start < 60) return;
    char a[40], b[40];
    iso8601_utc(start, a, sizeof a);
    iso8601_utc(end, b, sizeof b);
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "start_time", a);
    cJSON_AddStringToObject(e, "end_time", b);
    cJSON_AddNumberToObject(e, "duration_ms", (double)(end - start) * 1000.0);
    cJSON_AddStringToObject(e, "title_id", title_id ? title_id : "");
    pthread_mutex_lock(&g_req_lock);
    if (!g_play_sessions) g_play_sessions = cJSON_CreateArray();
    cJSON_AddItemToArray(g_play_sessions, e);
    pthread_mutex_unlock(&g_req_lock);
}

cJSON *sync_status_json(void) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "running", g_running);
    cJSON_AddStringToObject(j, "phase", g_phase);
    cJSON_AddNumberToObject(j, "last_run", (double)g_last_run);
    cJSON_AddNumberToObject(j, "sync_count", g_sync_count);
    state_lock();
    cJSON_AddItemToObject(j, "history", cJSON_Duplicate(state_section("history"), 1));
    cJSON *conf = cJSON_CreateArray();
    cJSON *e;
    cJSON_ArrayForEach(e, state_section("conflicts")) {
        cJSON *c = cJSON_Duplicate(e, 1);
        cJSON_AddStringToObject(c, "path", e->string);
        cJSON *rom = NULL, *r;
        cJSON_ArrayForEach(r, state_section("roms"))
            if ((int)jget_num(r, "rom_id", -1) == (int)jget_num(e, "rom_id", 0)) rom = r;
        cJSON_AddStringToObject(c, "rom_name", rom ? jget_str(rom, "name", "") : "");
        cJSON_AddItemToArray(conf, c);
    }
    cJSON_AddItemToObject(j, "conflicts", conf);
    cJSON_AddItemToObject(j, "unmatched", g_unmatched ? cJSON_Duplicate(g_unmatched, 1) : cJSON_CreateArray());
    cJSON_AddItemToObject(j, "strays", g_strays ? cJSON_Duplicate(g_strays, 1) : cJSON_CreateArray());
    int tracked = cJSON_GetArraySize(state_section("saves"));
    state_unlock();
    cJSON_AddNumberToObject(j, "tracked_saves", tracked);
    return j;
}

int sync_resolve_conflict(const char *path, const char *keep, char *err, int en) {
    int rc = -1;
    int local = !strcmp(keep, "local"), server = !strcmp(keep, "server");
    if (!local && !server) {
        snprintf(err, (size_t)en, "keep must be local or server");
        return -1;
    }
    pthread_mutex_lock(&g_run_lock);
    state_lock();
    cJSON *e = cJSON_Duplicate(state_entry("conflicts", path), 1);
    state_unlock();
    scan_ctx c;
    memset(&c, 0, sizeof c);
    if (!e) {
        snprintf(err, (size_t)en, "no such conflict");
        goto done;
    }
    if (scan_prepare(&c) != 0) {
        snprintf(err, (size_t)en, "cannot reach RomM");
        goto done;
    }
    scan_saves(&c);
    const local_file *f = NULL;
    for (int i = 0; i < c.nsaves && !f; i++)
        if (!strcmp(c.saves[i].path, path)) f = &c.saves[i];
    if (!f) {
        snprintf(err, (size_t)en, "the local save is gone");
        goto done;
    }
    if (local && f->device_only &&
        romm_has_user_save(f->rom, f->game_id, (int)jget_num(e, "save_id", 0), jget_str(e, "server_hash", "")) != 0) {
        /* Kept, RomM would have no user's save of the game left (run_sync). */
        snprintf(err, (size_t)en, "only the game's device save is here: keep RomM's");
    } else if (local) {
        long st = 0;
        rc = do_upload(&c, f, 0, 1, &st);
        if (rc && st == 413) snprintf(err, (size_t)en, "the save is too big for RomM");
        else if (rc) snprintf(err, (size_t)en, "upload failed (HTTP %ld)", st);
    } else if (f->is_bundle) {
        rc = do_download_bundle(&c, (int)jget_num(e, "save_id", 0), f->rom, f->slot, 0, jget_str(e, "server_hash", ""), 1);
        if (rc == 1) rc = 0; /* RomM's was these files already */
        if (rc) snprintf(err, (size_t)en, rc <= -2 ? "that save doesn't match this game here" : "download failed");
    } else {
        rc = do_download(&c, (int)jget_num(e, "save_id", 0), path, f, f->rom, f->rom_id, f->slot, 0, jget_str(e, "server_hash", ""),
                         jget_str(e, "server_updated_at", ""), 0);
        if (rc) snprintf(err, (size_t)en, "download failed");
    }
    if (rc == 0) {
        state_lock();
        state_entry_remove("conflicts", path);
        state_save();
        state_unlock();
        /* The save kept reaches the other emulators of the game now, before
         * an older copy of theirs comes back as a new conflict. */
        if (!f->is_bundle) {
            mark_fresh(path);
            share_saves(&c);
            n64_split_pass(&c);
        }
        events_set_sync("conflict resolved");
        char kept[48];
        snprintf(kept, sizeof kept, "Kept this %s's", plat_here());
        events_add("save", "resolved", f->rom_id, path, emu_name(f->map), local ? kept : "Kept RomM's");
        events_save();
    }
done:
    cJSON_Delete(e);
    scan_free(&c);
    pthread_mutex_unlock(&g_run_lock);
    return rc;
}

int sync_move_stray(const char *path, char *err, int en) {
    int rc = -1;
    pthread_mutex_lock(&g_run_lock);
    char dest[PATH_MAX_LEN] = "";
    int rom_id = 0;
    state_lock();
    const cJSON *e;
    cJSON_ArrayForEach(e, g_strays) {
        if (!strcmp(jget_str(e, "path", ""), path)) {
            str_copy(dest, sizeof dest, jget_str(e, "expected_path", ""));
            rom_id = (int)jget_num(e, "rom_id", 0);
        }
    }
    state_unlock();
    int keep;
    config_lock();
    keep = g_cfg.keep_backups;
    config_unlock();
    if (!dest[0]) {
        snprintf(err, (size_t)en, "not a stray save (run a sync first)");
    } else if (file_exists(dest)) {
        snprintf(err, (size_t)en, "the emulator already has a save at %s; not overwriting it", dest);
    } else if (!file_exists(path)) {
        snprintf(err, (size_t)en, "file no longer exists");
    } else {
        scan_ctx c;
        memset(&c, 0, sizeof c);
        c.keep_backups = keep > 0 ? keep : 1;
        backup_file(&c, path, rom_id);
        if (move_file(path, dest) == 0) {
            LOGI("moved stray save %s -> %s", path, dest);
            rc = 0;
        } else {
            snprintf(err, (size_t)en, "could not move to %s", dest);
        }
    }
    pthread_mutex_unlock(&g_run_lock);
    if (rc == 0) sync_request("stray moved");
    return rc;
}

void sync_set_game_running(int running) { g_game_running = running; }
int sync_game_running(void) { return g_game_running; }


static const char *rom_display_name(const local_rom *r, char *buf, size_t n) {
    state_lock();
    cJSON *e = state_entry("roms", r->path);
    str_copy(buf, n, e ? jget_str(e, "name", "") : "");
    state_unlock();
    if (!buf[0]) path_stem(buf, n, r->path);
    return buf;
}

static void preview_item(cJSON *arr, const char *game, const char *path, const char *note) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "game", game);
    cJSON_AddStringToObject(o, "path", path);
    if (note) cJSON_AddStringToObject(o, "note", note);
    cJSON_AddItemToArray(arr, o);
}

cJSON *sync_preview(char *err, int en) {
    pthread_mutex_lock(&g_run_lock);
    scan_ctx c;
    cJSON *out = NULL;
    if (scan_prepare(&c) != 0) {
        snprintf(err, (size_t)en, "cannot reach the RomM server");
        scan_free(&c);
        pthread_mutex_unlock(&g_run_lock);
        return NULL;
    }
    scan_saves(&c);

    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "device_id", c.device_id);
    cJSON *arr = cJSON_AddArrayToObject(body, "saves");
    for (int i = 0; i < c.nsaves; i++) {
        local_file *f = &c.saves[i];
        char ts[40];
        iso8601_utc(f->mtime, ts, sizeof ts);
        cJSON *s = cJSON_CreateObject();
        cJSON_AddNumberToObject(s, "rom_id", f->rom_id);
        cJSON_AddStringToObject(s, "file_name", f->is_bundle ? f->upload_name : server_name_of(f));
        cJSON_AddStringToObject(s, "slot", f->slot);
        cJSON_AddStringToObject(s, "emulator", f->map->emulator);
        cJSON_AddStringToObject(s, "content_hash", f->hash);
        cJSON_AddStringToObject(s, "updated_at", ts);
        cJSON_AddNumberToObject(s, "file_size_bytes", (double)f->size);
        cJSON_AddItemToArray(arr, s);
    }
    long st = 0;
    cJSON *neg = romm_call("POST", "/api/sync/negotiate", body, &st);
    cJSON_Delete(body);
    if (st != 200 || !neg) {
        char d[200];
        romm_error_detail(neg, d, sizeof d);
        snprintf(err, (size_t)en, "negotiate failed (HTTP %ld) %s", st, d);
        cJSON_Delete(neg);
        scan_free(&c);
        pthread_mutex_unlock(&g_run_lock);
        return NULL;
    }

    out = cJSON_CreateObject();
    cJSON *up = cJSON_AddArrayToObject(out, "uploads");
    cJSON *down = cJSON_AddArrayToObject(out, "downloads");
    cJSON *conf = cJSON_AddArrayToObject(out, "conflicts");
    int same = 0, elsewhere = 0;
    const cJSON *op;
    cJSON_ArrayForEach(op, cJSON_GetObjectItemCaseSensitive(neg, "operations")) {
        const char *action = jget_str(op, "action", "");
        int rom_id = (int)jget_num(op, "rom_id", 0);
        const char *slot = jget_str(op, "slot", "");
        if (!our_slot(&c, slot)) continue;
        const local_file *f = find_save(&c, rom_id, slot);
        char game[256] = "";
        if (f) rom_display_name(f->rom, game, sizeof game);
        const char *server_hash = jget_str(op, "server_content_hash", "");
        if (!strcmp(action, "no_op") || (f && !f->is_bundle && strcmp(server_hash, f->hash) != 0 &&
                                         same_as_romm(f->path, f->hash, server_hash))) {
            same++; /* as the sync takes it */
        } else if (!strcmp(action, "upload") && f) {
            preview_item(up, game, f->path, NULL);
        } else if (!strcmp(action, "conflict") && f) {
            preview_item(conf, game, f->path, jget_str(op, "reason", ""));
        } else if (!strcmp(action, "download")) {
            if (f) {
                state_lock();
                cJSON *e = state_entry("saves", f->path);
                int dirty = !e || strcmp(jget_str(e, "hash", ""), f->hash) != 0;
                state_unlock();
                char note[64];
                snprintf(note, sizeof note, "Different save on the server and on this %s", plat_here());
                if (dirty)
                    preview_item(conf, game, f->path, note);
                else
                    preview_item(down, game, f->path, "replaces the local save (a backup is kept)");
                continue;
            }
            const local_rom *r = rom_for_slot(&c, rom_id, slot, jget_str(op, "emulator", NULL));
            if (!r) {
                elsewhere++;
                continue;
            }
            char dest[PATH_MAX_LEN];
            if (r->map->save_layout[0]) {
                char bases[6][PATH_MAX_LEN], id[GAME_ID_MAX] = "";
                int nb = bundle_bases(r, bases, 6);
                /* "prefixes/{game_id}/drive_c/users/prospero": the game's own. */
                if (nb && strstr(bases[0], "{game_id}")) rom_game_id(r, id, sizeof id);
                const char *idv[] = {"game_id", id, NULL};
                str_template(dest, sizeof dest, nb ? bases[0] : r->rules.save_dir, idv);
            } else {
                download_target(r, jget_str(op, "file_name", ""), slot, &c, dest, sizeof dest);
            }
            rom_display_name(r, game, sizeof game);
            if (!r->map->save_layout[0] && same_as_romm(dest, NULL, jget_str(op, "server_content_hash", ""))) same++;
            else preview_item(down, game, dest, NULL);
        }
    }
    cJSON_AddNumberToObject(out, "in_sync", same);
    cJSON_AddNumberToObject(out, "not_on_console", elsewhere);
    cJSON_AddNumberToObject(out, "local_games", c.nroms);
    cJSON_AddNumberToObject(out, "local_saves", c.nsaves);
    state_lock();
    cJSON_AddItemToObject(out, "strays", cJSON_Duplicate(g_strays, 1));
    cJSON_AddItemToObject(out, "unmatched", cJSON_Duplicate(g_unmatched, 1));
    state_save();
    state_unlock();

    /* Close the session without doing anything. */
    char p[128];
    snprintf(p, sizeof p, "/api/sync/sessions/%d/complete", (int)jget_num(neg, "session_id", 0));
    cJSON *done = cJSON_CreateObject();
    cJSON_AddNumberToObject(done, "operations_completed", 0);
    cJSON_AddNumberToObject(done, "operations_failed", 0);
    cJSON_Delete(romm_call("POST", p, done, NULL));
    cJSON_Delete(done);
    cJSON_Delete(neg);
    scan_free(&c);
    pthread_mutex_unlock(&g_run_lock);
    return out;
}

int sync_scanned_dirs(char dirs[][1024], int *any_file, int max) {
    int n = 0;
    state_lock();
    const cJSON *lists[2] = {g_roots, g_bundle_roots};
    for (int k = 0; k < 2; k++) {
        const cJSON *d;
        cJSON_ArrayForEach(d, lists[k]) {
            if (n >= max) break;
            if (!cJSON_IsString(d)) continue;
            any_file[n] = k == 1;
            str_copy(dirs[n++], 1024, d->valuestring);
        }
    }
    state_unlock();
    return n;
}

cJSON *sync_history(int rom_id, char *err, int en) {
    char path[128];
    long st1 = 0, st2 = 0;
    snprintf(path, sizeof path, "/api/saves?rom_id=%d", rom_id);
    cJSON *saves = romm_call("GET", path, NULL, &st1);
    snprintf(path, sizeof path, "/api/states?rom_id=%d", rom_id);
    cJSON *states = romm_call("GET", path, NULL, &st2);
    if (st1 != 200 || st2 != 200) {
        snprintf(err, (size_t)en, "could not load history from RomM");
        cJSON_Delete(saves);
        cJSON_Delete(states);
        return NULL;
    }
    cJSON *out = cJSON_CreateObject();
    const char *kinds[2] = {"saves", "states"};
    cJSON *lists[2] = {saves, states};
    for (int k = 0; k < 2; k++) {
        cJSON *arr = cJSON_AddArrayToObject(out, kinds[k]);
        const cJSON *s;
        cJSON_ArrayForEach(s, lists[k]) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "id", jget_num(s, "id", 0));
            cJSON_AddStringToObject(o, "file_name", jget_str(s, "file_name", ""));
            cJSON_AddStringToObject(o, "slot", jget_str(s, "slot", ""));
            cJSON_AddStringToObject(o, "emulator", jget_str(s, "emulator", ""));
            cJSON_AddStringToObject(o, "updated_at", jget_str(s, "updated_at", ""));
            cJSON_AddNumberToObject(o, "size", jget_num(s, "file_size_bytes", 0));
            const char *device = "";
            const cJSON *d;
            cJSON_ArrayForEach(d, cJSON_GetObjectItemCaseSensitive(s, "device_syncs"))
                if (!strcmp(jget_str(d, "device_id", ""), jget_str(s, "origin_device_id", "-"))) device = jget_str(d, "device_name", "");
            cJSON_AddStringToObject(o, "device", device);
            cJSON_AddItemToArray(arr, o);
        }
    }
    cJSON_Delete(saves);
    cJSON_Delete(states);
    return out;
}

int sync_restore(const char *kind, int id, char *err, int en) {
    int is_state = !strcmp(kind, "state");
    if (!is_state && strcmp(kind, "save") != 0) {
        snprintf(err, (size_t)en, "kind must be save or state");
        return -1;
    }
    if (!is_state && sync_game_running()) {
        snprintf(err, (size_t)en, "close the game before restoring a save");
        return -1;
    }
    char api[128];
    snprintf(api, sizeof api, is_state ? "/api/states/%d" : "/api/saves/%d", id);
    long st = 0;
    cJSON *meta = romm_call("GET", api, NULL, &st);
    if (st != 200 || !meta) {
        snprintf(err, (size_t)en, "not found on RomM");
        cJSON_Delete(meta);
        return -1;
    }

    pthread_mutex_lock(&g_run_lock);
    scan_ctx c;
    int rc = -1;
    if (scan_prepare(&c) != 0) {
        snprintf(err, (size_t)en, "cannot reach RomM");
        goto done;
    }
    scan_saves(&c);
    int rom_id = (int)jget_num(meta, "rom_id", 0);
    const local_rom *r = is_state ? find_rom_for_state(&c, rom_id, jget_str(meta, "emulator", ""))
                                  : rom_for_slot(&c, rom_id, jget_str(meta, "slot", c.slot), jget_str(meta, "emulator", NULL));
    if (!r && is_state && find_rom(&c, rom_id, NULL)) {
        snprintf(err, (size_t)en, "made by %s, which this %s's emulator can't load",
                 jget_str(meta, "emulator", "")[0] ? jget_str(meta, "emulator", "") : "an unknown emulator", plat_here());
        goto done;
    }
    if (!r) {
        if (!why_no_sync(&c, rom_id, is_state, err, en)) snprintf(err, (size_t)en, "the game isn't on this %s", plat_here());
        goto done;
    }
    char dest[PATH_MAX_LEN], dir[PATH_MAX_LEN], name[256];
    if (is_state) {
        if (!expected_dir(r, 1, dir, sizeof dir)) {
            snprintf(err, (size_t)en, "unknown state folder");
            goto done;
        }
        state_local_name(r, jget_str(meta, "file_name", ""), name, sizeof name);
        path_join(dest, sizeof dest, dir, name);
        rc = fetch_state(&c, meta, dest, r);
        if (rc) snprintf(err, (size_t)en, "download failed");
    } else if (r->map->save_layout[0]) {
        const char *slot = jget_str(meta, "slot", c.slot);
        rc = do_download_bundle(&c, id, r, slot && slot[0] ? slot : c.slot, 0, "", 0);
        if (rc) snprintf(err, (size_t)en, rc == -2 ? "that save doesn't match this game here" : "download failed");
        str_copy(dest, sizeof dest, r->path);
    } else {
        const char *slot = jget_str(meta, "slot", c.slot);
        const local_file *f = find_save(&c, rom_id, slot && slot[0] ? slot : c.slot);
        if (f)
            str_copy(dest, sizeof dest, f->path);
        else
            download_target(r, jget_str(meta, "file_name", ""), slot ? slot : c.slot, &c, dest, sizeof dest);
        char tmp[PATH_MAX_LEN];
        snprintf(api, sizeof api, "/api/saves/%d/content", id);
        snprintf(tmp, sizeof tmp, "%s/tmp/restore-save-%d.bin", plat_data_dir(), id);
        http_resp resp;
        if (romm_download(api, tmp, NULL, NULL, &resp) != 0) {
            snprintf(err, (size_t)en, "download failed");
            unlink(tmp);
            goto done;
        }
        backup_file(&c, dest, rom_id);
        /* In the form of the emulator whose file it goes into. */
        const local_rom *into = f ? f->rom : r;
        rc = into && fit_save(into->map->save_format, tmp, dest) != 0 ? -1 : move_file(tmp, dest);
        if (rc) {
            unlink(tmp);
            snprintf(err, (size_t)en, "could not write %s", dest);
        } else {
            drop_resume(&c, into);
        }
        /* Not recorded as synced: the next sync uploads it as the newest version. */
    }
    if (rc == 0) {
        LOGI("restored %s %d to %s", kind, id, dest);
        events_add(is_state ? "state" : "save", "restored", rom_id, dest, r ? emu_name(r->map) : "", "Older version");
    }
done:
    scan_free(&c);
    pthread_mutex_unlock(&g_run_lock);
    cJSON_Delete(meta);
    if (rc == 0) sync_request("restore");
    return rc;
}

/* One tracked file for sync_tracked. */
static void tracked_file(cJSON *games, const cJSON *roms, const profile_map *maps, int nmaps, const char *kind,
                         const cJSON *e, const cJSON *conflicts) {
    int rom_id = (int)jget_num(e, "rom_id", 0);
    /* The game's record, one whose file is here first. */
    const cJSON *game = NULL, *g;
    int here = 0;
    cJSON_ArrayForEach(g, roms) if ((int)jget_num(g, "rom_id", -1) == rom_id && rom_id) {
        const int exists = file_exists(g->string) || dir_exists(g->string);
        if (!game || (exists && !here)) game = g;
        here |= exists;
    }
    const char *platform = game ? jget_str(game, "platform_dir", "") : "";
    const char *profile = game ? jget_str(game, "profile", "") : "";
    const char *emulator = "";
    for (int i = 0; i < nmaps; i++)
        if (!strcmp(maps[i].profile_id, profile) && (!platform[0] || !strcmp(maps[i].platform_dir, platform)))
            emulator = maps[i].profile_name;
    /* A record from an older version names its profile differently: by platform. */
    for (int i = 0; i < nmaps && !emulator[0] && platform[0]; i++)
        if (!strcmp(maps[i].platform_dir, platform)) emulator = maps[i].profile_name;

    char key[16];
    snprintf(key, sizeof key, "%d", rom_id);
    cJSON *entry = cJSON_GetObjectItemCaseSensitive(games, key);
    if (!entry) {
        entry = cJSON_AddObjectToObject(games, key);
        cJSON_AddNumberToObject(entry, "rom_id", rom_id);
        cJSON_AddStringToObject(entry, "name", game ? jget_str(game, "name", "") : "");
        cJSON_AddStringToObject(entry, "platform", platform);
        cJSON_AddStringToObject(entry, "emulator", emulator);
        cJSON_AddArrayToObject(entry, "files");
    }
    const char *path = e->string;
    const char *status = "synced";
    if (cJSON_GetObjectItemCaseSensitive(conflicts, path)) {
        status = "conflict";
    } else if (!here) { /* the game isn't on this console any more */
        status = "no_game";
    } else if (strchr(path, '#')) { /* a save folder synced as a zip */
        status = "synced";
    } else if (!file_exists(path)) {
        status = "missing";
    } else {
        char ns[24];
        snprintf(ns, sizeof ns, "%lld", (long long)file_mtime_ns(path));
        /* A newer time with the same content (emulators rewrite saves) is still in sync. */
        char hash[33] = "";
        if ((strcmp(ns, jget_str(e, "mtime_ns", "")) != 0 || file_size(path) != (int64_t)jget_num(e, "size", -1)) &&
            (save_md5(path, hash) != 0 || strcmp(hash, jget_str(e, "hash", "")) != 0))
            status = "changed";
    }
    cJSON *f = cJSON_CreateObject();
    cJSON_AddStringToObject(f, "kind", kind);
    cJSON_AddStringToObject(f, "path", path);
    cJSON_AddStringToObject(f, "status", status);
    cJSON_AddNumberToObject(f, "synced_at", jget_num(e, "synced_at", 0));
    cJSON_AddNumberToObject(f, "size", jget_num(e, "size", 0));
    if (!strcmp(kind, "save")) {
        cJSON_AddStringToObject(f, "slot", jget_str(e, "slot", ""));
        cJSON_AddNumberToObject(f, "server_id", jget_num(e, "save_id", 0));
    } else {
        cJSON_AddNumberToObject(f, "server_id", jget_num(e, "state_id", 0));
        cJSON_AddBoolToObject(f, "from_here", jget_num(e, "mine", 0) != 0);
    }
    cJSON_AddItemToArray(cJSON_GetObjectItemCaseSensitive(entry, "files"), f);
}

cJSON *sync_tracked(int only_rom) {
    profile_map *maps = NULL;
    config_lock();
    int nmaps = profiles_expand(g_cfg.profiles, &maps);
    config_unlock();
    cJSON *games = cJSON_CreateObject();
    state_lock();
    const cJSON *roms = state_section("roms"), *conflicts = state_section("conflicts"), *e;
    static const char *const kinds[][2] = {{"saves", "save"}, {"states", "state"}};
    for (int k = 0; k < 2; k++)
        cJSON_ArrayForEach(e, state_section(kinds[k][0])) {
            if (only_rom && (int)jget_num(e, "rom_id", 0) != only_rom) continue;
            tracked_file(games, roms, maps, nmaps, kinds[k][1], e, conflicts);
        }
    state_unlock();
    profiles_free(maps);

    /* {"platforms": [{"platform": "gba", "games": [...]}], "saves": n, "states": n, "conflicts": n} */
    cJSON *out = cJSON_CreateObject(), *plats = cJSON_AddArrayToObject(out, "platforms"), *gm;
    int n[3] = {0, 0, 0};
    while ((gm = games->child)) {
        cJSON_DetachItemViaPointer(games, gm);
        const char *pl = jget_str(gm, "platform", "");
        cJSON *p = NULL, *x;
        cJSON_ArrayForEach(x, plats) if (!strcmp(jget_str(x, "platform", ""), pl)) p = x;
        if (!p) {
            p = cJSON_CreateObject();
            cJSON_AddStringToObject(p, "platform", pl);
            cJSON_AddArrayToObject(p, "games");
            cJSON_AddItemToArray(plats, p);
        }
        cJSON_ArrayForEach(x, cJSON_GetObjectItemCaseSensitive(gm, "files")) {
            n[!strcmp(jget_str(x, "kind", ""), "state")]++;
            if (!strcmp(jget_str(x, "status", ""), "conflict")) n[2]++;
        }
        cJSON_AddItemToArray(cJSON_GetObjectItemCaseSensitive(p, "games"), gm);
    }
    cJSON_Delete(games);
    cJSON_AddNumberToObject(out, "saves", n[0]);
    cJSON_AddNumberToObject(out, "states", n[1]);
    cJSON_AddNumberToObject(out, "conflicts", n[2]);
    return out;
}
