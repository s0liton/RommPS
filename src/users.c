#include "users.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "config.h"
#include "detect.h"
#include "pair.h"
#include "platform.h"
#include "profiles.h"
#include "romm.h"
#include "saveswap.h"
#include "savelist.h"
#include "state.h"
#include "sync.h"
#include "util.h"

/* The last sync of who leaves gets this long before their saves are put away;
 * what it didn't send goes up when they're back. Nobody opens an emulator
 * sooner: signing in alone takes about as long. */
#define LAST_SYNC_SEC 15

static char g_seen[24], g_name[64]; /* who's in front, "" for nobody */
static int g_supported;
static volatile int g_waiting; /* the saves in place aren't those of who's in front */

/* An emulator can be more than one app (ProsperoEden and its Switch home
 * screen): the k-th of m's, NULL after the last. */
static const char *app_of(const profile_map *m, int k) {
    if (!k) return m->app_title;
    const cJSON *t = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(detect_catalog_entry(m->profile_id), "title_ids"), k);
    return cJSON_IsString(t) ? t->valuestring : NULL;
}
static int app_alive(const profile_map *m) {
    const char *t;
    for (int k = 0; (t = app_of(m, k)); k++) if (t[0] && plat_app_alive(t) == 1) return 1;
    return 0;
}
static int is_app(const profile_map *m, const char *title) {
    const char *t;
    for (int k = 0; (t = app_of(m, k)); k++) if (t[0] && !strcmp(t, title)) return 1;
    return 0;
}

/* No emulator has its saves open: none of their processes runs. */
static int emulators_closed(const char *title) {
    if (title[0] || sync_game_running()) return 0;
    profile_map *maps = NULL;
    config_lock();
    const int n = profiles_expand(g_cfg.profiles, &maps);
    config_unlock();
    int closed = 1;
    for (int i = 0; i < n && closed; i++) closed = !app_alive(&maps[i]);
    profiles_free(maps);
    return closed;
}

static int is_emulator(const char *title) {
    profile_map *maps = NULL;
    config_lock();
    const int n = profiles_expand(g_cfg.profiles, &maps);
    config_unlock();
    int is = 0;
    for (int i = 0; i < n && !is; i++) is = is_app(&maps[i], title);
    profiles_free(maps);
    return is;
}

/* Another account of the first one's owner. Under config_lock. */
static int same_person(const char *id) { return id[0] && ext_in_list(id, g_cfg.same_accounts); }

/* The accounts what's here can belong to, when it isn't id's. */
#define PEOPLE 16
static int owners(const char *id, plat_person *out) {
    const int n = plat_accounts(out, PEOPLE);
    int k = 0;
    for (int i = 0; i < n; i++)
        if (strcmp(out[i].id, id) != 0) out[k++] = out[i];
    return k;
}

static void active_account(char *out, size_t n) {
    config_lock();
    str_copy(out, n, g_cfg.account);
    config_unlock();
}

typedef struct { char from[24], from_name[64], to[24], to_name[64]; } change;

static int commit(void *arg) {
    const change *c = arg;
    config_lock();
    cJSON *had = g_cfg.players_had ? cJSON_Duplicate(g_cfg.players_had, 1) : NULL;
    int rc = config_switch_account(c->to, c->to_name) ? 0 : -1;
    if (!rc) config_players_take(c->to);
    if (!rc && config_save()) {
        config_switch_account(c->from, c->from_name);
        cJSON_Delete(g_cfg.players_had);
        g_cfg.players_had = had;
        had = NULL;
        rc = -1;
    }
    cJSON_Delete(had);
    config_unlock();
    if (rc) return -1;
    /* Cut short here, the start brings the records along (main.c). */
    state_lock();
    if (state_set_user(c->to)) state_save();
    state_unlock();
    return 0;
}

/* The emulators open as the player of who plays now. */
static void pick_players(void) {
    profile_map *maps = NULL;
    config_lock();
    const int n = profiles_expand(g_cfg.profiles, &maps);
    config_unlock();
    for (int i = 0; i < n; i++) {
        const int rc = profile_pick_player(&maps[i]);
        if (rc > 0) LOGI("%s opens as %s", maps[i].profile_name, maps[i].switch_user);
        else if (rc < 0) LOGW("%s: couldn't choose the player it opens as", maps[i].profile_name);
    }
    profiles_free(maps);
}

static int hand_over(const char *to, const char *to_name) {
    change c;
    char **list = NULL;
    config_lock();
    str_copy(c.from, sizeof c.from, g_cfg.account);
    str_copy(c.from_name, sizeof c.from_name, g_cfg.account_name);
    config_unlock();
    str_copy(c.to, sizeof c.to, to);
    str_copy(c.to_name, sizeof c.to_name, to_name);
    const int n = savelist(&list);
    if (n < 0) return -1;
    const int rc = saveswap_run(c.from, c.to, list, n, commit, &c);
    savelist_free(list, n);
    if (!rc) pick_players();
    return rc;
}

/* An emulator with users of its own lets anyone pick anyone's. Someone else's
 * has none of its owner's saves here (savelist.c), and what's played as them
 * syncs to nobody: whoever plays is told. */
#define PICKED_SEC 20 /* as it opens, the file may still say who played last */

static void watch_player(const char *title, const char *name) {
    static char open_title[64], file[PATH_MAX_LEN], others[600], told[40];
    static time_t since;
    if (strcmp(title, open_title) != 0) {
        str_copy(open_title, sizeof open_title, title);
        since = time(NULL);
        file[0] = others[0] = told[0] = 0;
        profile_map *maps = NULL;
        config_lock();
        const int n = title[0] ? profiles_expand(g_cfg.profiles, &maps) : 0;
        config_unlock();
        for (int i = 0; i < n; i++) {
            if (!maps[i].others_players[0] || !is_app(&maps[i], title)) continue;
            str_copy(file, sizeof file, maps[i].players_file);
            str_copy(others, sizeof others, maps[i].others_players);
            break;
        }
        profiles_free(maps);
    }
    if (!file[0] || time(NULL) - since < PICKED_SEC) return;
    char *txt = read_file(file, NULL), slot[4] = "";
    const int slots = !strcmp(path_basename(file), "active-player"); /* Mariachii: the number, or no file for player 0 */
    if (slots) snprintf(slot, sizeof slot, "%d", txt ? atoi(txt) % 10 : 0);
    cJSON *j = txt && !slots ? cJSON_Parse(txt) : NULL;
    free(txt);
    const char *now = slots ? slot : jget_str(cJSON_GetObjectItemCaseSensitive(j, "profiles"), "current", "");
    if ((!slots && strlen(now) != 32) || !strstr(others, now)) {
        if (j || slots) told[0] = 0;
    } else if (strcmp(told, now) != 0) {
        str_copy(told, sizeof told, now);
        LOGI("%s plays as another account's user (%s)", name, now);
        plat_notify("%s: that player belongs to another account\nTheir saves aren't here, and what you save won't sync. Pick your own player, or make one.", plat_product());
    }
    cJSON_Delete(j);
}

void users_init(void) {
    char active[24];
    active_account(active, sizeof active);
    if (saveswap_pending() && emulators_closed("")) saveswap_recover(active);
    /* Turned on before it was written down whose saves are in place. */
    char here[24];
    saveswap_here(here, sizeof here);
    config_lock();
    const int on = g_cfg.multi_user;
    config_unlock();
    if (on && !here[0] && !saveswap_pending()) saveswap_set_here(active);
}

int users_verify(char *err, int en) {
    char here[24], active[24], was[24];
    config_lock();
    const int on = g_cfg.multi_user;
    str_copy(active, sizeof active, g_cfg.account);
    config_unlock();
    if (!on) return 0;
    saveswap_here(here, sizeof here);
    state_lock();
    state_user(was, sizeof was);
    state_unlock();
    if (active[0] && !saveswap_pending() && !strcmp(here, active) && !strcmp(was, active)) return 0;
    LOGE("nothing syncs: the pairing is %s's, the saves %s's, the records %s's%s", active, here[0] ? here : "nobody", was[0] ? was : "nobody",
         saveswap_pending() ? ", and a change isn't finished" : "");
    snprintf(err, (size_t)en, "Not sure whose saves are here, so nothing synced");
    return -1;
}

void users_tick(const char *title) {
    static char leaving[24]; /* who the last sync was asked for */
    static time_t asked, failed;
    static char told_open[64]; /* the emulator whose user was told */
    static int told_failed;
    char id[24] = "", name[64] = "", active[24];
    const int rc = plat_account(id, sizeof id, name, sizeof name);
    config_lock();
    g_supported = rc >= 0;
    str_copy(g_seen, sizeof g_seen, rc > 0 ? id : "");
    str_copy(g_name, sizeof g_name, rc > 0 ? name : "");
    const int on = g_cfg.multi_user;
    if (on && rc > 0 && same_person(id)) {
        str_copy(id, sizeof id, g_cfg.first_account);
        config_account_name(id, name, sizeof name);
    }
    str_copy(active, sizeof active, g_cfg.account);
    char whose[64];
    str_copy(whose, sizeof whose, g_cfg.account_name);
    config_unlock();

    if (saveswap_pending() && emulators_closed(title)) {
        sync_pause();
        saveswap_recover(active);
        sync_resume();
        if (saveswap_pending()) return;
    }
    if (!on || rc <= 0 || !active[0] || !strcmp(id, active)) {
        g_waiting = 0;
        leaving[0] = 0;
        told_open[0] = 0;
        told_failed = 0;
        watch_player(on && rc > 0 ? title : "", name);
        return;
    }
    g_waiting = 1;
    if (!title[0]) told_open[0] = 0;
    if (!emulators_closed(title)) {
        /* Opened before the saves changed hands (or by a second account
         * signed in beside the first). */
        if (title[0] && strcmp(told_open, title) != 0) {
            str_copy(told_open, sizeof told_open, title);
            plat_notify("%s: these are %s's saves\nClose the emulator so %s's can take their place", plat_product(),
                        whose[0] ? whose : "someone else", name[0] ? name : "this account");
        }
        return;
    }
    const time_t now = time(NULL);
    if (failed && now - failed < 30) return;
    if (strcmp(leaving, active) != 0) {
        str_copy(leaving, sizeof leaving, active);
        asked = now;
        sync_request(SYNC_LEAVING);
        return; /* the next tick is soon enough: a few seconds */
    }
    if (sync_is_running() && now - asked < LAST_SYNC_SEC) return;
    /* A sync still at it ends the file it's on, and is given no more. */
    sync_stop(1);
    sync_pause();
    pair_cancel(); /* theirs, still waiting for RomM: not for who comes */
    char front[32] = "";
    /* One opened meanwhile, or opening: not now, and nothing went wrong. */
    const int opened = plat_running_title(front, sizeof front) > 0 && is_emulator(front);
    const int closed = !opened && emulators_closed("");
    const int done = closed ? hand_over(id, name) : -1;
    sync_resume();
    sync_stop(0);
    if (!closed) return;
    if (done) {
        failed = now;
        if (!told_failed) {
            told_failed = 1;
            plat_notify("%s: %s's saves couldn't be put away\nNothing changed: %s would still play with them", plat_product(),
                        whose[0] ? whose : "someone else", name[0] ? name : "this account");
        }
        return;
    }
    failed = 0;
    leaving[0] = 0;
    told_open[0] = 0;
    told_failed = 0;
    g_waiting = 0;
    romm_link_reset();
    sync_outage_over();
    LOGI("%s plays now", name);
    config_lock();
    const int paired = config_is_paired();
    config_unlock();
    if (paired) sync_request("account changed");
    else plat_notify("%s: %s has their own saves here\nLink a RomM user in RommPS to sync them", plat_product(), name[0] ? name : "This account");
}

int users_enable(int on, char *err, int en) {
    int rc = 0;
    config_lock();
    if (on && !g_cfg.multi_user) {
        if (!g_supported || !g_seen[0]) {
            snprintf(err, (size_t)en, "This %s doesn't say who is signed in", plat_here());
            rc = -1;
        } else {
            if (!g_cfg.account[0]) config_bind_account(g_seen, g_name);
            str_copy(g_cfg.first_account, sizeof g_cfg.first_account, g_cfg.account);
            g_cfg.multi_user = 1;
        }
    } else if (!on && g_cfg.multi_user) {
        /* The saves in place stay in place, so they have to be the first one's. */
        if (strcmp(g_cfg.account, g_cfg.first_account) != 0) {
            snprintf(err, (size_t)en, "Sign in as the account that turned this on to turn it off");
            rc = -1;
        } else {
            g_cfg.multi_user = 0;
        }
    }
    if (!rc && on && saveswap_set_here(g_cfg.account)) {
        g_cfg.multi_user = 0;
        snprintf(err, (size_t)en, "could not write to %s", plat_data_dir());
        rc = -1;
    }
    if (!rc && config_save()) {
        snprintf(err, (size_t)en, "could not save config");
        rc = -1;
    }
    char account[24];
    str_copy(account, sizeof account, g_cfg.account);
    /* Turned on by, or for, someone other than whose saves are in place. */
    if (!rc && on && g_seen[0] && strcmp(g_seen, account) != 0 && !same_person(g_seen)) g_waiting = 1;
    config_unlock();
    if (rc) return rc;
    state_lock();
    state_set_user(account);
    state_save();
    state_unlock();
    LOGI("multiple user support: %s", on ? "on" : "off");
    return 0;
}

int users_answer(const char *account, int me, const char *owner, char *err, int en) {
    plat_person who[PEOPLE];
    const int n = owners(account, who);
    int rc = 0, on = 0;
    config_lock();
    if (g_cfg.multi_user || !account[0] || strcmp(account, g_seen) != 0) {
        snprintf(err, (size_t)en, "Another account signed in meanwhile. Try again.");
        rc = -1;
    } else if (me) {
        const size_t at = strlen(g_cfg.same_accounts);
        if (!g_cfg.account[0]) {
            config_bind_account(g_seen, g_name);
        } else if (strcmp(g_cfg.account, account) != 0 && !same_person(account)) {
            if (at + strlen(account) + 2 > sizeof g_cfg.same_accounts) {
                snprintf(err, (size_t)en, "Too many accounts");
                rc = -1;
            } else {
                snprintf(g_cfg.same_accounts + at, sizeof g_cfg.same_accounts - at, "%s%s", at ? "," : "", account);
            }
        }
    } else if (!strcmp(g_cfg.account, account) || same_person(account)) {
        snprintf(err, (size_t)en, "This account said it's %s", g_cfg.username);
        rc = -1;
    } else {
        if (!g_cfg.account[0]) {
            int k = n == 1 && !owner[0] ? 0 : -1;
            for (int i = 0; i < n; i++) if (owner[0] && !strcmp(who[i].id, owner)) k = i;
            if (k < 0) {
                snprintf(err, (size_t)en, "Choose whose saves are here now");
                rc = -1;
            } else {
                config_bind_account(who[k].id, who[k].name);
            }
        }
        on = !rc;
    }
    if (!rc && !on && config_save()) {
        snprintf(err, (size_t)en, "could not save config");
        rc = -1;
    }
    config_unlock();
    return on ? users_enable(1, err, en) : rc;
}

void users_paired(void) {
    config_lock();
    if (!g_cfg.multi_user && !g_cfg.account[0] && g_seen[0]) {
        config_bind_account(g_seen, g_name);
        config_save();
    }
    config_unlock();
}

static int person(const plat_person *who, int n, const char *id) {
    for (int i = 0; i < n; i++) if (id[0] && !strcmp(who[i].id, id)) return i;
    return -1;
}

/* Everyone on the console, by the name it gives or the one they last played as. */
static int people(plat_person *who) {
    int n = plat_accounts(who, PEOPLE);
    config_lock();
    if (person(who, n, g_seen) < 0 && g_seen[0] && n < PEOPLE) str_copy(who[n++].id, sizeof who[0].id, g_seen);
    for (int i = 0; i < n; i++) {
        if (!strcmp(who[i].id, g_seen)) str_copy(who[i].name, sizeof who[i].name, g_name);
        else if (!who[i].name[0]) config_account_name(who[i].id, who[i].name, sizeof who[i].name);
    }
    config_unlock();
    return n;
}

/* The account in decimal, as ProsperoEden has it in "users". */
static void emulators_own(const profile_map *m, const char *player, char *out, size_t n) {
    char *txt = str_ends_with_ci(m->players_file, ".json") ? read_file(m->players_file, NULL) : NULL;
    cJSON *j = txt ? cJSON_Parse(txt) : NULL;
    const cJSON *u;
    cJSON_ArrayForEach(u, cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(j, "profiles"), "users"))
        if (cJSON_IsString(u) && !strcmp(u->valuestring, player)) snprintf(out, n, "%08lx", strtoul(u->string, NULL, 10));
    cJSON_Delete(j);
    free(txt);
}

/* A player that's put away with its account, as the setup knows it. A number
 * can be somebody else's here meanwhile, so that one says whose it is. */
static void away_id(const profile_map *m, const char *player, const char *account, char *out, size_t n) {
    if (!strcmp(m->save_layout, "nxslot")) snprintf(out, n, "%s@%s", player, account);
    else str_copy(out, n, player);
}

/* account has any of that player's files put away: in at, the first of them. */
static int put_away(const profile_map *m, const char *player, const char *account, char *at, size_t n) {
    char (*p)[PATH_MAX_LEN] = malloc(8 * sizeof *p);
    int is = 0;
    const int k = p ? profile_player_paths(m, player, p, 8) : 0;
    for (int i = 0; i < k && !is; i++)
        if (saveswap_has(account, p[i])) is = !saveswap_away(at, n, account, p[i]);
    free(p);
    return is;
}

/* The players that aren't here because their account isn't: left out, a second
 * look at the setup would take them from it. Under config_lock. */
static void add_away(const profile_map *m, cJSON *players) {
    const cJSON *u, *o;
    cJSON_ArrayForEach(u, cJSON_GetObjectItemCaseSensitive(g_cfg.players, m->profile_id)) {
        char id[64], at[PATH_MAX_LEN], name[64] = "";
        int listed = 0;
        if (!cJSON_IsString(u) || !strcmp(u->string, g_cfg.account)) continue;
        if (!strcmp(m->save_layout, "nxslot") && !config_player_had(m->profile_id, u->string)) continue;
        if (!put_away(m, u->valuestring, u->string, at, sizeof at)) continue;
        away_id(m, u->valuestring, u->string, id, sizeof id);
        cJSON_ArrayForEach(o, players) listed |= !strcmp(jget_str(o, "id", ""), id);
        if (listed) continue;
        if (!strcmp(m->save_layout, "nxslot")) {
            char ini[PATH_MAX_LEN];
            if (!strcmp(u->valuestring, "0")) str_copy(ini, sizeof ini, at); /* config.ini is its first */
            else path_join(ini, sizeof ini, at, "config.ini");
            profile_slot_name(ini, name, sizeof name);
        }
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "id", id);
        cJSON_AddStringToObject(p, "name", name);
        cJSON_AddStringToObject(p, "account", u->string);
        cJSON_AddBoolToObject(p, "away", 1);
        cJSON_AddItemToArray(players, p);
    }
}

cJSON *users_people(void) {
    plat_person who[PEOPLE];
    const int n = people(who);
    cJSON *j = cJSON_CreateObject(), *accounts = cJSON_AddArrayToObject(j, "accounts"), *emus = cJSON_AddArrayToObject(j, "emulators"), *p;
    profile_map *maps = NULL;
    config_lock();
    cJSON_AddBoolToObject(j, "on", g_cfg.multi_user);
    const char *first = g_cfg.multi_user ? g_cfg.first_account : g_cfg.account;
    for (int i = 0; i < n; i++) {
        const cJSON *u;
        const char *romm = "";
        if (!strcmp(who[i].id, g_cfg.account)) romm = config_is_paired() ? g_cfg.username : "";
        else cJSON_ArrayForEach(u, g_cfg.users)
            if (!strcmp(jget_str(u, "account", ""), who[i].id) && jget_str(u, "token", "")[0]) romm = jget_str(u, "username", "");
        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "id", who[i].id);
        cJSON_AddStringToObject(a, "name", who[i].name);
        cJSON_AddStringToObject(a, "romm", romm);
        cJSON_AddBoolToObject(a, "playing", !strcmp(who[i].id, g_seen));
        cJSON_AddBoolToObject(a, "first", !strcmp(who[i].id, first));
        cJSON_AddBoolToObject(a, "same", same_person(who[i].id));
        cJSON_AddItemToArray(accounts, a);
    }
    const int maps_n = profiles_expand(g_cfg.profiles, &maps);
    for (int i = 0; i < maps_n; i++) {
        cJSON *players = profile_players(&maps[i]);
        if (!players) continue;
        const cJSON *u;
        cJSON_ArrayForEach(p, players) {
            char whose[24] = "";
            const char *id = jget_str(p, "id", "");
            cJSON_ArrayForEach(u, cJSON_GetObjectItemCaseSensitive(g_cfg.players, maps[i].profile_id))
                if (cJSON_IsString(u) && !strcmp(u->valuestring, id) &&
                    (strcmp(maps[i].save_layout, "nxslot") != 0 || !strcmp(u->string, g_cfg.account) || !config_player_had(maps[i].profile_id, u->string)))
                    str_copy(whose, sizeof whose, u->string);
            if (!whose[0]) emulators_own(&maps[i], id, whose, sizeof whose);
            cJSON_AddStringToObject(p, "account", whose);
        }
        add_away(&maps[i], players);
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "id", maps[i].profile_id);
        cJSON_AddStringToObject(e, "name", maps[i].profile_name);
        cJSON_AddItemToObject(e, "players", players);
        cJSON_AddItemToArray(emus, e);
    }
    config_unlock();
    profiles_free(maps);
    return j;
}

/* Every player given is one of that emulator's, and one account's only. */
static int players_ok(const cJSON *given, const char *owner, const plat_person *who, int n, char *err, int en) {
    const cJSON *e, *a, *b, *p;
    profile_map *maps = NULL;
    config_lock();
    const int maps_n = profiles_expand(g_cfg.profiles, &maps);
    config_unlock();
    int rc = 0;
    cJSON_ArrayForEach(e, given) {
        cJSON *players = NULL;
        const profile_map *m = NULL;
        const char *name = e->string;
        for (int i = 0; i < maps_n && !players; i++)
            if (!strcmp(maps[i].profile_id, e->string) && (players = profile_players(&maps[i]))) {
                m = &maps[i];
                name = m->profile_name;
            }
        if (m) {
            config_lock();
            add_away(m, players);
            config_unlock();
        }
        cJSON_ArrayForEach(a, e) {
            const char *dir = NULL, *away = NULL;
            char at[PATH_MAX_LEN];
            const int w = person(who, n, a->string);
            cJSON_ArrayForEach(p, players)
                if (cJSON_IsString(a) && !strcmp(jget_str(p, "id", ""), a->valuestring)) {
                    dir = jget_str(p, "dir", "");
                    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(p, "away"))) away = jget_str(p, "account", "");
                }
            for (b = a->next; b && dir; b = b->next)
                if (cJSON_IsString(b) && !strcmp(b->valuestring, a->valuestring)) {
                    snprintf(err, (size_t)en, "Two accounts have the same player in %s", name);
                    rc = -1;
                }
            if (rc) break;
            if (w < 0 || !dir) {
                snprintf(err, (size_t)en, "%s's players changed. Look again", name);
                rc = -1;
            } else if (away) {
                if (strcmp(away, a->string) != 0) {
                    const int o = person(who, n, away);
                    snprintf(err, (size_t)en, "That player in %s is %s's, with saves of their own", name, o >= 0 && who[o].name[0] ? who[o].name : "another account");
                    rc = -1;
                }
            } else if (!strcmp(m->save_layout, "nxslot")) {
                /* Two sets under one number would meet the day they're both here:
                 * nobody who isn't playing may have one put away. */
                for (int i = 0; i < n && !rc && strcmp(a->string, owner) != 0; i++)
                    if (put_away(m, a->valuestring, who[i].id, at, sizeof at)) {
                        snprintf(err, (size_t)en, "%s already has a player with that number in %s. Make a new one there for this account",
                                 who[i].name[0] ? who[i].name : "Another account", name);
                        rc = -1;
                    }
            } else if (saveswap_has(a->string, dir)) {
                /* Played as that player before: two sets, and only they can say which counts. */
                const char *had = config_player(e->string, a->string);
                if (strcmp(had, a->valuestring) != 0) {
                    snprintf(err, (size_t)en, "%s already has saves of their own as that player in %s", who[w].name[0] ? who[w].name : "That account", name);
                    rc = -1;
                }
            }
            if (rc) break;
        }
        cJSON_Delete(players);
        if (rc) break;
    }
    profiles_free(maps);
    return rc;
}

/* The setup's players as they're kept: one that's put away by its own number,
 * with its account still, and every other one waiting for its account's turn. */
static cJSON *players_kept(const cJSON *given, cJSON *had) {
    cJSON *kept = cJSON_Duplicate(given, 1), *e, *a;
    cJSON_ArrayForEach(e, kept) cJSON_ArrayForEach(a, e) {
        char *at = strchr(a->valuestring, '@');
        if (at) {
            *at = 0;
            continue;
        }
        cJSON_DeleteItemFromObjectCaseSensitive(cJSON_GetObjectItemCaseSensitive(had, e->string), a->string);
    }
    return kept;
}

int users_setup(const cJSON *j, char *err, int en) {
    plat_person who[PEOPLE];
    const int n = people(who);
    const char *owner = jget_str(j, "owner", "");
    const cJSON *players = cJSON_GetObjectItemCaseSensitive(j, "players"), *same = cJSON_GetObjectItemCaseSensitive(j, "same"), *s;
    char list[sizeof g_cfg.same_accounts] = "", seen[24];
    int rc = 0;
    const int o = person(who, n, owner);
    if (saveswap_pending() || g_waiting) {
        snprintf(err, (size_t)en, "Saves are changing hands. Close any open emulator, then try again in a moment.");
        return -1;
    }
    if (n < 2) {
        snprintf(err, (size_t)en, "Add another account to this %s first", plat_here());
        return -1;
    }
    if (o < 0) {
        snprintf(err, (size_t)en, "Choose whose saves are here now");
        return -1;
    }
    cJSON_ArrayForEach(s, same) {
        const size_t at = strlen(list);
        if (!cJSON_IsString(s) || person(who, n, s->valuestring) < 0 || !strcmp(s->valuestring, owner) || at + 10 > sizeof list) {
            snprintf(err, (size_t)en, "The accounts changed. Look again");
            return -1;
        }
        snprintf(list + at, sizeof list - at, "%s%s", at ? "," : "", s->valuestring);
    }
    config_lock();
    str_copy(seen, sizeof seen, g_seen);
    /* Players are given out while all the saves are in place: the owner's turn. */
    if (g_cfg.multi_user && (strcmp(g_cfg.account, g_cfg.first_account) != 0 || strcmp(owner, g_cfg.first_account) != 0)) {
        snprintf(err, (size_t)en, "Sign in as the account that had this %s first to change this", plat_here());
        rc = -1;
    } else if (!g_cfg.multi_user && g_cfg.account[0] && strcmp(g_cfg.account, owner) != 0) {
        snprintf(err, (size_t)en, "%s is linked to the saves here already", g_cfg.account_name[0] ? g_cfg.account_name : "Another account");
        rc = -1;
    }
    /* Someone with saves of their own already isn't also the owner. */
    cJSON_ArrayForEach(s, same) {
        const cJSON *u;
        cJSON_ArrayForEach(u, g_cfg.users)
            if (!rc && !strcmp(jget_str(u, "account", ""), s->valuestring) && jget_str(u, "token", "")[0]) {
                snprintf(err, (size_t)en, "%s has a RomM user of their own", jget_str(u, "account_name", "That account"));
                rc = -1;
            }
    }
    config_unlock();
    if (rc || (players && players_ok(players, owner, who, n, err, en))) return -1;
    if (!seen[0]) {
        snprintf(err, (size_t)en, "Nobody is signed in");
        return -1;
    }
    config_lock();
    cJSON *had = g_cfg.players, *had_turn = g_cfg.players_had;
    char had_same[sizeof list];
    str_copy(had_same, sizeof had_same, g_cfg.same_accounts);
    g_cfg.players_had = had_turn ? cJSON_Duplicate(had_turn, 1) : NULL;
    g_cfg.players = cJSON_IsObject(players) ? players_kept(players, g_cfg.players_had) : had ? cJSON_Duplicate(had, 1) : NULL;
    str_copy(g_cfg.same_accounts, sizeof g_cfg.same_accounts, list);
    if (!g_cfg.account[0]) config_bind_account(who[o].id, who[o].name);
    config_players_take(owner); /* the owner's are here already */
    const int on = g_cfg.multi_user;
    rc = on ? config_save() : 0;
    if (rc) snprintf(err, (size_t)en, "could not save config");
    config_unlock();
    if (!rc && !on) rc = users_enable(1, err, en);
    config_lock();
    if (rc) {
        cJSON_Delete(g_cfg.players);
        g_cfg.players = had;
        cJSON_Delete(g_cfg.players_had);
        g_cfg.players_had = had_turn;
        str_copy(g_cfg.same_accounts, sizeof g_cfg.same_accounts, had_same);
    } else {
        cJSON_Delete(had);
        cJSON_Delete(had_turn);
    }
    config_unlock();
    return rc;
}

int users_changing(void) { return g_waiting; }

int users_waiting(char *err, int en) {
    if (!g_waiting) return 0;
    config_lock();
    snprintf(err, (size_t)en, "%s's saves are still in place. Close any open emulator, then try again in a moment.",
             g_cfg.account_name[0] ? g_cfg.account_name : "Another account");
    config_unlock();
    return 1;
}

cJSON *users_status(void) {
    cJSON *j = cJSON_CreateObject();
    int whose = 0;
    char seen[24];
    config_lock();
    const int ask = !g_cfg.multi_user && g_seen[0] && config_is_paired() && g_cfg.setup_complete &&
                    strcmp(g_seen, g_cfg.account) != 0 && !same_person(g_seen);
    whose = ask && !g_cfg.account[0];
    str_copy(seen, sizeof seen, g_seen);
    cJSON_AddStringToObject(j, "id", g_seen);
    cJSON_AddBoolToObject(j, "ask", ask);
    cJSON_AddBoolToObject(j, "supported", g_supported);
    cJSON_AddBoolToObject(j, "on", g_cfg.multi_user);
    cJSON_AddStringToObject(j, "account", g_cfg.multi_user ? g_cfg.account_name : g_name);
    cJSON_AddBoolToObject(j, "first", !g_cfg.multi_user || !strcmp(g_cfg.account, g_cfg.first_account));
    cJSON_AddBoolToObject(j, "waiting", g_waiting);
    plat_person all[PEOPLE];
    cJSON_AddNumberToObject(j, "people", plat_accounts(all, PEOPLE));
    config_unlock();
    if (whose) {
        plat_person who[PEOPLE];
        const int n = owners(seen, who);
        cJSON *list = cJSON_AddArrayToObject(j, "owners");
        for (int i = 0; i < n; i++) {
            cJSON *p = cJSON_CreateObject();
            cJSON_AddStringToObject(p, "id", who[i].id);
            cJSON_AddStringToObject(p, "name", who[i].name);
            cJSON_AddItemToArray(list, p);
        }
    }
    return j;
}
