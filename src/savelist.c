#include "savelist.h"

#include <ctype.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "bundle.h"
#include "config.h"
#include "profiles.h"
#include "saveswap.h"
#include "state.h"
#include "util.h"

typedef struct {
    char **v;
    int n, cap, failed;
} list;

static int is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static void add(list *l, const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (l->n == l->cap) {
        const int cap = l->cap ? 2 * l->cap : 256;
        char **v = realloc(l->v, sizeof *v * (size_t)cap);
        if (!v) {
            l->failed = 1;
            return;
        }
        l->v = v;
        l->cap = cap;
    }
    if ((l->v[l->n] = strdup(path))) l->n++;
    else l->failed = 1;
}

/* fn for every entry of dir but . and .. */
typedef void (*entry_fn)(list *l, const char *path, const char *name, const void *arg);
static void each(list *l, const char *dir, entry_fn fn, const void *arg) {
    DIR *d = opendir(dir);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        char p[PATH_MAX_LEN];
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        path_join(p, sizeof p, dir, de->d_name);
        fn(l, p, de->d_name, arg);
    }
    if (d) closedir(d);
}

/* ---- Files by what they end in ---- */

typedef struct { const char *exts; int depth; } files_arg;

/* What an emulator writes beside a save or state: a state's picture, the one
 * it resumes from, a card kept for every game. */
static int beside_a_save(const char *name) {
    static const char *const ends[] = {".resume", ".resume.thumb", ".resume.png", ".thumb", ".mcr", ".rtc", NULL};
    for (int i = 0; ends[i]; i++)
        if (str_ends_with_ci(name, ends[i])) return 1;
    const size_t l = strlen(name);
    if (l > 4 && !strcasecmp(name + l - 4, ".png")) /* "Game.state1.png" */
        for (const char *s = name; *s; s++)
            if (!strncasecmp(s, ".state", 6)) return 1;
    return 0;
}

static void file_entry(list *l, const char *path, const char *name, const void *arg) {
    const files_arg *a = arg;
    if (is_dir(path)) {
        files_arg in = {a->exts, a->depth - 1};
        if (in.depth > 0) each(l, path, file_entry, &in);
        return;
    }
    /* ".bin" is Flycast's memory cards, and its BIOS in the same folder: cards
     * are "vmu_save_A1.bin" or "<game>.A1.bin". */
    if (str_ends_with_ci(name, ".bin")) {
        const size_t n = strlen(name);
        const int port = n > 7 && name[n - 7] == '.' && strchr("ABCDabcd", name[n - 6]) && strchr("12", name[n - 5]);
        if (strncasecmp(name, "vmu_save_", 9) != 0 && !port) return;
    }
    if (ext_in_list(name, a->exts) || beside_a_save(name)) add(l, path);
}

/* A folder per game ("states/{game_id}") is looked at from above it. */
static void files_in(list *l, const char *dir, const char *exts) {
    char d[PATH_MAX_LEN];
    files_arg a = {exts, 5};
    str_copy(d, sizeof d, dir);
    char *var = strstr(d, "/{");
    if (var) *var = 0;
    if (d[0] && exts[0]) each(l, d, file_entry, &a);
}

/* ---- Saves that are folders ---- */

static void whole(list *l, const char *path, const char *name, const void *arg) {
    (void)name, (void)arg;
    if (is_dir(path)) add(l, path);
}
static void sub(list *l, const char *path, const char *name, const void *arg) { /* <path>/<arg> */
    char p[PATH_MAX_LEN];
    (void)name;
    path_join(p, sizeof p, path, arg);
    if (is_dir(p)) add(l, p);
}
static void sub_each(list *l, const char *path, const char *name, const void *arg) { /* <path>/<any>/<arg> */
    (void)name;
    if (is_dir(path)) each(l, path, sub, arg);
}
/* <base>/<kind>/<title>/<arg>. The console's own titles (the Wii's menu, the
 * Wii U's Miis) are nobody's in particular: every game needs them. */
static void title_kind(list *l, const char *path, const char *name, const void *arg) {
    if (strcmp(name, "00000001") != 0 && strncmp(name, "0005001", 7) != 0) sub_each(l, path, name, arg);
}
static void gc_entry(list *l, const char *path, const char *name, const void *arg) {
    (void)arg;
    if (is_dir(path)) each(l, path, gc_entry, NULL);
    /* Not IPL.bin, the BIOS. */
    else if (str_ends_with_ci(name, ".gci") || !strncasecmp(name, "MemoryCard", 10)) add(l, path);
}
static void ps2_card(list *l, const char *path, const char *name, const void *arg) {
    (void)arg;
    if (str_ends_with_ci(name, ".ps2")) add(l, path); /* a file, or a folder card */
}

/* What's in a game's folder on E:, never the folder: the emulator makes it
 * once, and without it the game can't save (OGBox, Halo). */
static void xbox_save(list *l, const char *path, const char *name, const void *arg) {
    (void)arg;
    if (!bundle_xbox_title_file(name)) add(l, path);
}
static void xbox_title(list *l, const char *path, const char *name, const void *arg) {
    (void)name, (void)arg;
    if (is_dir(path)) each(l, path, xbox_save, NULL);
}
static void xbox_entry(list *l, const char *path, const char *name, const void *arg) {
    (void)arg;
    if (!strcasecmp(name, "UDATA") || !strcasecmp(name, "TDATA")) each(l, path, xbox_title, NULL);
}

static void bundle_base(list *l, const char *layout, const char *base) {
    char p[PATH_MAX_LEN];
    if (!strcmp(layout, "psp") || !strcmp(layout, "ps3") || !strcmp(layout, "folder")) {
        each(l, base, whole, NULL);
    } else if (!strcmp(layout, "gci")) {
        each(l, base, gc_entry, NULL);
    } else if (!strcmp(layout, "wii")) {
        /* title/<kind>/<id>/data: its "content" is the installed game. */
        path_join(p, sizeof p, base, "title");
        each(l, p, title_kind, "data");
    } else if (!strcmp(layout, "3ds")) {
        each(l, base, sub_each, "data");
    } else if (!strcmp(layout, "wiiu")) {
        each(l, base, title_kind, "user");
    } else if (!strcmp(layout, "xbox")) {
        path_join(p, sizeof p, base, "Partition1"); /* E: */
        each(l, p, xbox_entry, NULL);
    }
}

/* Every folder under dir that ends in tail ("PSP/SAVEDATA"): RetroArch sorts
 * saves by core, by the game's folder, or both. */
static void under(list *l, const char *layout, const char *dir, const char *tail, int depth) {
    char p[PATH_MAX_LEN];
    path_join(p, sizeof p, dir, tail);
    if (is_dir(p)) bundle_base(l, layout, p);
    DIR *d = depth > 0 ? opendir(dir) : NULL;
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        path_join(p, sizeof p, dir, de->d_name);
        if (is_dir(p)) under(l, layout, p, tail, depth - 1);
    }
    if (d) closedir(d);
}

typedef struct { const char *waiting, *to; char *via; size_t n; } players_arg;

/* What's at path is that player's, waiting for its own account's first turn.
 * Not once the account has the same put away: then it's of whoever plays,
 * opened as somebody else's player. */
static int waits(const players_arg *a, const char *player, const char *path) {
    const size_t pl = strlen(player);
    for (const char *t = a->waiting; t && *t; t = strchr(t, ',') ? strchr(t, ',') + 1 : NULL) {
        char account[24];
        if (strncmp(t, player, pl) != 0 || t[pl] != '=') continue;
        snprintf(account, sizeof account, "%.*s", (int)strcspn(t + pl + 1, ","), t + pl + 1);
        if (saveswap_has(account, path)) return 0;
        if (strcmp(account, a->to) != 0 && !a->via[0]) str_copy(a->via, a->n, account);
        return 1;
    }
    return 0;
}

/* A Switch emulator lets whoever plays pick any of its users, so all of their
 * saves are the account's that plays: picked by someone else, a user has none
 * of them. */
static void switch_player(list *l, const char *path, const char *name, const void *arg) {
    if (strlen(name) == 32 && strspn(name, "0123456789abcdefABCDEF") == 32 && is_dir(path) && !waits(arg, name, path)) add(l, path);
}

/* Xbox 360 players, each a folder named by its XUID with the profile and its
 * saves in it: they go whole, so whoever plays next can't sign in as one of
 * them. All zeros is what's installed for everyone (updates, DLC). */
static void x360_player(list *l, const char *path, const char *name, const void *arg) {
    if (strlen(name) == 16 && strspn(name, "0123456789abcdefABCDEF") == 16 && strspn(name, "0") < 16 && is_dir(path) && !waits(arg, name, path)) add(l, path);
}

/* Mariachii's numbered players: whole folders, and player 0's own files. The
 * others wait for the first turn of the account they were given to. */
static void slot_player(list *l, const char *path, const char *name, const void *arg) {
    if (strlen(name) == 1 && *name >= '1' && *name < '0' + PLAYER_SLOTS && is_dir(path) && !waits(arg, name, path)) add(l, path);
}
static void slot_players(list *l, const profile_map *m, const players_arg *a) {
    char p[PATH_MAX_LEN];
    add(l, m->players_file);
    path_join(p, sizeof p, m->root, "profiles");
    each(l, p, slot_player, a);
    for (int i = 0; profile_slot0[i]; i++) {
        struct stat st;
        path_join(p, sizeof p, m->root, profile_slot0[i]);
        if (stat(p, &st) == 0 && !waits(a, "0", p)) add(l, p);
    }
}

static void bundles(list *l, const profile_map *m, const char *to, char *via, size_t n) {
    const players_arg players = {m->waiting_players, to, via, n};
    char dirs[2048], *save = NULL;
    if (!strcmp(m->save_layout, "nxslot")) {
        slot_players(l, m, &players);
        return;
    }
    str_copy(dirs, sizeof dirs, m->bundle_dirs[0] ? m->bundle_dirs : profile_bundle_defaults(m->save_layout));
    for (char *t = strtok_r(dirs, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        char base[PATH_MAX_LEN];
        if (!strncmp(t, "{save_path}/", 12)) {
            under(l, m->save_layout, m->save_dir, t + 12, 2);
            continue;
        }
        const char *vars[] = {"save_root", m->save_dir, "bios", m->bios_dir, "root", m->root, NULL};
        str_template(base, sizeof base, t, vars);
        if (!strcmp(m->save_layout, "switch")) {
            char *user = strstr(base, "/{switch_user}");
            if (user) *user = 0;
            if (user) each(l, base, switch_player, &players);
            continue;
        }
        if (!strcmp(m->save_layout, "x360")) {
            char *user = strstr(base, "/{xuid}");
            if (user) *user = 0;
            if (user) each(l, base, x360_player, &players);
            if (m->players_file[0]) add(l, m->players_file);
            continue;
        }
        bundle_base(l, m->save_layout, base);
    }
}

static int by_path(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* Everything of one emulator's platform that's whoever plays. Whether it
 * syncs or not: with sync off it's still someone's. */
static void map_saves(list *l, const profile_map *m, const char *to, char *via, size_t via_n) {
    if (m->users != USERS_MOVE) return;
    char dir[PATH_MAX_LEN], cards[sizeof m->memcards], *save = NULL;
    if (!m->save_layout[0]) files_in(l, m->in_content[0] ? m->rom_dir : m->save_dir, m->save_exts);
    files_in(l, m->in_content[1] ? m->rom_dir : m->state_dir, m->state_exts);
    if (m->n64_split_dir[0]) files_in(l, m->n64_split_dir, ".eep,.sra,.fla,.mpk");
    if (m->save_layout[0]) bundles(l, m, to, via, via_n);
    if (m->pc_dirs[0]) {
        profile_card_dir(m, dir, sizeof dir);
        if (dir[0]) each(l, dir, ps2_card, NULL);
    }
    str_copy(cards, sizeof cards, m->memcards);
    for (char *t = strtok_r(cards, ",", &save); t; t = strtok_r(NULL, ",", &save))
        if (t[0] == '/') add(l, t);
}

int savelist(char ***out, const char *to, char *via, size_t via_n) {
    list l = {0};
    profile_map *maps = NULL, *handed = NULL;
    via[0] = 0;
    config_lock();
    const int n = profiles_expand(g_cfg.profiles, &maps);
    cJSON *excluded = profiles_excluded(g_cfg.profiles);
    const int hn = profiles_expand(excluded, &handed);
    config_unlock();
    cJSON_Delete(excluded);
    for (int i = 0; i < n; i++) map_saves(&l, &maps[i], to, via, via_n);
    /* A system handed to another emulator still has the saves people made in
     * this one before, or since: ECAM's Eden keeps its own next to
     * ProsperoEden's. Nothing syncs them, so nothing else would ever keep
     * them apart. */
    for (int i = 0; i < hn; i++) map_saves(&l, &handed[i], to, via, via_n);
    profiles_free(handed);
    /* What was synced from folders only a game's own settings name. */
    static const char *const sections[] = {"saves", "states"};
    state_lock();
    for (int s = 0; s < 2; s++) {
        const cJSON *e;
        cJSON_ArrayForEach(e, state_section(sections[s])) {
            if (!e->string || e->string[0] != '/' || strchr(e->string, '#')) continue;
            int fixed = 0; /* never one of an emulator whose saves stay */
            for (int i = 0; i < n && !fixed; i++) {
                const size_t rl = strlen(maps[i].root);
                fixed = maps[i].users != USERS_MOVE && rl > 6 && !strncmp(e->string, maps[i].root, rl) && e->string[rl] == '/';
            }
            if (!fixed) add(&l, e->string);
        }
    }
    state_unlock();
    profiles_free(maps);

    /* Each once, and nothing inside a folder that goes whole. */
    if (l.n) qsort(l.v, (size_t)l.n, sizeof *l.v, by_path);
    int k = 0;
    for (int i = 0; i < l.n; i++) {
        int in = 0;
        for (int j = k - 1; j >= 0 && !in; j--) {
            const size_t pl = strlen(l.v[j]);
            in = !strncmp(l.v[i], l.v[j], pl) && (!l.v[i][pl] || l.v[i][pl] == '/');
            if (strncmp(l.v[i], l.v[j], 1 + strcspn(l.v[i] + 1, "/")) != 0) break;
            if (!in && k - j > 64) break; /* sorted: a parent is near */
        }
        if (in) free(l.v[i]);
        else l.v[k++] = l.v[i];
    }
    l.n = k;
    if (l.failed) {
        savelist_free(l.v, l.n);
        *out = NULL;
        return -1;
    }
    *out = l.v;
    return l.n;
}

void savelist_free(char **v, int n) {
    for (int i = 0; i < n; i++) free(v[i]);
    free(v);
}
