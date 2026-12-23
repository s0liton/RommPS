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

static void active_account(char *out, size_t n) {
    config_lock();
    str_copy(out, n, g_cfg.account);
    config_unlock();
}

typedef struct { char from[24], from_name[64], to[24], to_name[64]; } change;

static int commit(void *arg) {
    const change *c = arg;
    config_lock();
    int rc = config_switch_account(c->to, c->to_name) ? 0 : -1;
    if (!rc && config_save()) {
        config_switch_account(c->from, c->from_name);
        rc = -1;
    }
    config_unlock();
    if (rc) return -1;
    /* Cut short here, the start brings the records along (main.c). */
    state_lock();
    if (state_set_user(c->to)) state_save();
    state_unlock();
    return 0;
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
    char *txt = read_file(file, NULL);
    cJSON *j = txt ? cJSON_Parse(txt) : NULL;
    free(txt);
    const char *now = jget_str(cJSON_GetObjectItemCaseSensitive(j, "profiles"), "current", "");
    if (strlen(now) != 32 || !strstr(others, now)) {
        if (j) told[0] = 0;
    } else if (strcmp(told, now) != 0) {
        str_copy(told, sizeof told, now);
        LOGI("%s plays as another account's user (%s)", name, now);
        plat_notify("%s: that player belongs to another account\nTheir saves aren't here, and what you save won't sync. Pick your own player.", plat_product());
    }
    cJSON_Delete(j);
}

void users_init(void) {
    char active[24];
    active_account(active, sizeof active);
    if (saveswap_pending() && emulators_closed("")) saveswap_recover(active);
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
    else plat_notify("%s: %s's saves are kept apart\nPair with RomM in RommPS to sync them", plat_product(), name[0] ? name : "This account");
}

int users_enable(int on, char *err, int en) {
    int rc = 0;
    config_lock();
    if (on && !g_cfg.multi_user) {
        if (!g_supported || !g_seen[0]) {
            snprintf(err, (size_t)en, "This %s doesn't say who is signed in", plat_here());
            rc = -1;
        } else if (!g_cfg.account[0]) {
            config_bind_account(g_seen, g_name);
            str_copy(g_cfg.first_account, sizeof g_cfg.first_account, g_seen);
        }
        if (!rc) g_cfg.multi_user = 1;
    } else if (!on && g_cfg.multi_user) {
        /* The saves in place stay in place, so they have to be the first one's. */
        if (strcmp(g_cfg.account, g_cfg.first_account) != 0) {
            snprintf(err, (size_t)en, "Sign in as the account that turned this on to turn it off");
            rc = -1;
        } else {
            g_cfg.multi_user = 0;
        }
    }
    if (!rc && config_save()) {
        snprintf(err, (size_t)en, "could not save config");
        rc = -1;
    }
    char account[24];
    str_copy(account, sizeof account, g_cfg.account);
    config_unlock();
    if (rc) return rc;
    state_lock();
    state_set_user(account);
    state_save();
    state_unlock();
    LOGI("separate saves for each account: %s", on ? "on" : "off");
    return 0;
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
    config_lock();
    cJSON_AddBoolToObject(j, "supported", g_supported);
    cJSON_AddBoolToObject(j, "on", g_cfg.multi_user);
    cJSON_AddStringToObject(j, "account", g_cfg.multi_user ? g_cfg.account_name : g_name);
    cJSON_AddBoolToObject(j, "first", !g_cfg.multi_user || !strcmp(g_cfg.account, g_cfg.first_account));
    cJSON_AddBoolToObject(j, "waiting", g_waiting);
    config_unlock();
    return j;
}
