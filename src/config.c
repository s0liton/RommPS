#include "config.h"

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform.h"
#include "profiles.h"
#include "util.h"

config_t g_cfg;
static pthread_mutex_t g_cfg_lock = PTHREAD_MUTEX_INITIALIZER;

void config_lock(void) { pthread_mutex_lock(&g_cfg_lock); }
void config_unlock(void) { pthread_mutex_unlock(&g_cfg_lock); }

static void config_path(char *out, size_t n) { path_join(out, n, plat_data_dir(), "config.json"); }

const char *conflict_policy_name(conflict_policy p) {
    switch (p) {
    case CONFLICT_NEWEST: return "newest";
    case CONFLICT_LOCAL: return "local";
    case CONFLICT_SERVER: return "server";
    default: return "ask";
    }
}

static conflict_policy parse_policy(const char *s) {
    if (!s) return CONFLICT_ASK;
    if (!strcmp(s, "newest")) return CONFLICT_NEWEST;
    if (!strcmp(s, "local")) return CONFLICT_LOCAL;
    if (!strcmp(s, "server")) return CONFLICT_SERVER;
    return CONFLICT_ASK;
}

static void get_str(const cJSON *j, const char *key, char *dst, size_t n) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, key);
    if (cJSON_IsString(v)) str_copy(dst, n, v->valuestring);
}

static void get_int(const cJSON *j, const char *key, int *dst) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, key);
    if (cJSON_IsNumber(v)) *dst = v->valueint;
    else if (cJSON_IsBool(v)) *dst = cJSON_IsTrue(v);
}

static void set_defaults(void) {
    memset(&g_cfg, 0, sizeof g_cfg);
    g_cfg.tls_verify = 1;
    g_cfg.web_port = 8780;
    g_cfg.sync_interval_min = 15;
    g_cfg.sync_on_game_exit = 1;
    g_cfg.sync_on_game_start = 1;
    g_cfg.sync_on_change = 1;
    g_cfg.save_sync = 1;
    g_cfg.exit_delay_sec = 5;
    g_cfg.sync_states = 1;
    g_cfg.notify = 1;
    g_cfg.update_check = 1;
    g_cfg.cover_cache = 1;
    g_cfg.esde_media = 1;
    g_cfg.keep_backups = 5;
    g_cfg.server_versions = 10;
    g_cfg.download_concurrency = 3;
    g_cfg.conflicts = CONFLICT_ASK;
    str_copy(g_cfg.slot, sizeof g_cfg.slot, "autosave");
    str_copy(g_cfg.ui_theme, sizeof g_cfg.ui_theme, "acrylic");
}

/* The console's own name, or else "PlayStation 4" or "PlayStation 5". */
static void auto_device_name(char *out, size_t n) {
    char name[128];
    plat_console_name(name, sizeof name);
    str_copy_utf8(out, n, name[0] ? name : plat_info()->console);
}

/* A device name given in a config, or "" to follow the console's. The
 * defaults older versions saved ("PlayStation 5" even on a PS4, where it
 * collided with a real PS5's states) count as never chosen. */
static void set_device_name(const char *name) {
    char autoname[64];
    auto_device_name(autoname, sizeof autoname);
    if (!name[0] || !strcmp(name, "PlayStation 5") || !strcmp(name, "PlayStation 4") ||
        (g_cfg.device_name_auto && !strcmp(name, autoname))) {
        g_cfg.device_name_auto = 1;
        str_copy(g_cfg.device_name, sizeof g_cfg.device_name, autoname);
    } else {
        g_cfg.device_name_auto = 0;
        str_copy_utf8(g_cfg.device_name, sizeof g_cfg.device_name, name); /* half a character: invalid JSON to RomM */
    }
}

/* What a user keeps in the config, by its key in config.json. */
static const struct { const char *key; size_t off, size; } user_keys[] = {
#define USER_KEY(k) {#k, offsetof(config_t, k), sizeof g_cfg.k}
    USER_KEY(account), USER_KEY(account_name), USER_KEY(token), USER_KEY(device_id), USER_KEY(username),
    USER_KEY(user_id), USER_KEY(client_device_identifier), USER_KEY(romm_device_name),
#undef USER_KEY
};
#define USER_KEYS (sizeof user_keys / sizeof user_keys[0])

void config_bind_account(const char *account, const char *name) {
    str_copy(g_cfg.account, sizeof g_cfg.account, account);
    str_copy_utf8(g_cfg.account_name, sizeof g_cfg.account_name, name);
}

int config_switch_account(const char *account, const char *name) {
    if (!account[0] || !g_cfg.account[0] || !strcmp(account, g_cfg.account)) return 0;
    cJSON *was = cJSON_CreateObject(), *u, *mine = NULL;
    if (!g_cfg.users) g_cfg.users = cJSON_CreateArray();
    if (!was || !g_cfg.users) {
        cJSON_Delete(was);
        return 0;
    }
    for (size_t i = 0; i < USER_KEYS; i++) {
        if (!cJSON_AddStringToObject(was, user_keys[i].key, (char *)&g_cfg + user_keys[i].off)) {
            cJSON_Delete(was); /* out of memory: a pairing half put away would be lost */
            return 0;
        }
    }
    cJSON_ArrayForEach(u, g_cfg.users) {
        const cJSON *a = cJSON_GetObjectItemCaseSensitive(u, "account");
        if (cJSON_IsString(a) && !strcmp(a->valuestring, account)) mine = u;
    }
    if (mine) cJSON_DetachItemViaPointer(g_cfg.users, mine);
    cJSON_AddItemToArray(g_cfg.users, was);
    for (size_t i = 0; i < USER_KEYS; i++) {
        char *dst = (char *)&g_cfg + user_keys[i].off;
        dst[0] = 0;
        get_str(mine, user_keys[i].key, dst, user_keys[i].size);
    }
    cJSON_Delete(mine);
    config_bind_account(account, name);
    /* RomM takes one identifier for one device: each user's is their own. */
    if (!g_cfg.client_device_identifier[0]) random_uuid(g_cfg.client_device_identifier);
    return 1;
}

int config_user_taken(const char *user_id, char *name, size_t n) {
    const cJSON *u;
    cJSON_ArrayForEach(u, g_cfg.users) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(u, "user_id"), *t = cJSON_GetObjectItemCaseSensitive(u, "token");
        if (!user_id[0] || !cJSON_IsString(id) || strcmp(id->valuestring, user_id) != 0 || !cJSON_IsString(t) || !t->valuestring[0]) continue;
        name[0] = 0;
        get_str(u, "account_name", name, n);
        return 1;
    }
    return 0;
}

cJSON *config_parked(const char *account, const char *name) {
    cJSON *u;
    if (!account[0] || !strcmp(account, g_cfg.account)) return NULL;
    cJSON_ArrayForEach(u, g_cfg.users) {
        const cJSON *a = cJSON_GetObjectItemCaseSensitive(u, "account");
        if (cJSON_IsString(a) && !strcmp(a->valuestring, account)) return u;
    }
    if (!g_cfg.users) g_cfg.users = cJSON_CreateArray();
    char uuid[sizeof g_cfg.client_device_identifier];
    random_uuid(uuid);
    u = cJSON_CreateObject();
    for (size_t i = 0; u && i < USER_KEYS; i++) {
        const char *k = user_keys[i].key;
        const char *v = !strcmp(k, "account") ? account : !strcmp(k, "account_name") ? name : !strcmp(k, "client_device_identifier") ? uuid : "";
        if (cJSON_AddStringToObject(u, k, v)) continue;
        cJSON_Delete(u);
        u = NULL;
    }
    if (u && !cJSON_AddItemToArray(g_cfg.users, u)) {
        cJSON_Delete(u);
        u = NULL;
    }
    return u;
}

const char *config_player(const char *profile_id, const char *account) {
    const cJSON *p = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(g_cfg.players, profile_id), account);
    return cJSON_IsString(p) ? p->valuestring : "";
}

const char *config_plays_as(const char *account) {
    const cJSON *as = cJSON_GetObjectItemCaseSensitive(g_cfg.shares, account);
    return cJSON_IsString(as) && as->valuestring[0] ? as->valuestring : account;
}

void config_share(const char *account, const char *with) {
    cJSON_DeleteItemFromObjectCaseSensitive(g_cfg.shares, account);
    if (!with[0]) return;
    if (!g_cfg.shares) g_cfg.shares = cJSON_CreateObject();
    cJSON_AddStringToObject(g_cfg.shares, account, with);
}

/* Nobody plays with that account's saves any more. */
void config_unshare_all(const char *with) {
    cJSON *s, *next;
    for (s = g_cfg.shares ? g_cfg.shares->child : NULL; s; s = next) {
        next = s->next;
        if (cJSON_IsString(s) && !strcmp(s->valuestring, with)) cJSON_Delete(cJSON_DetachItemViaPointer(g_cfg.shares, s));
    }
}

void config_forget_account(const char *account) {
    cJSON *u, *e;
    cJSON_ArrayForEach(u, g_cfg.users) {
        const cJSON *a = cJSON_GetObjectItemCaseSensitive(u, "account");
        if (cJSON_IsString(a) && !strcmp(a->valuestring, account)) break;
    }
    if (u) cJSON_Delete(cJSON_DetachItemViaPointer(g_cfg.users, u));
    cJSON_ArrayForEach(e, g_cfg.players) cJSON_DeleteItemFromObjectCaseSensitive(e, account);
    cJSON_ArrayForEach(e, g_cfg.players_had) cJSON_DeleteItemFromObjectCaseSensitive(e, account);
    config_share(account, "");
    config_unshare_all(account);
}

int config_player_had(const char *profile_id, const char *account) {
    const cJSON *p = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(g_cfg.players_had, profile_id), account);
    return cJSON_IsString(p) && !strcmp(p->valuestring, config_player(profile_id, account));
}

void config_players_take(const char *account) {
    const cJSON *e;
    cJSON_ArrayForEach(e, g_cfg.players) {
        const char *p = config_player(e->string, account);
        if (!p[0]) continue;
        if (!g_cfg.players_had) g_cfg.players_had = cJSON_CreateObject();
        cJSON *had = cJSON_GetObjectItemCaseSensitive(g_cfg.players_had, e->string);
        if (!had) had = cJSON_AddObjectToObject(g_cfg.players_had, e->string);
        cJSON_DeleteItemFromObjectCaseSensitive(had, account);
        cJSON_AddStringToObject(had, account, p);
    }
}

void config_account_name(const char *account, char *out, size_t n) {
    const cJSON *u;
    if (!strcmp(account, g_cfg.account)) str_copy(out, n, g_cfg.account_name);
    else cJSON_ArrayForEach(u, g_cfg.users) {
        const cJSON *a = cJSON_GetObjectItemCaseSensitive(u, "account");
        if (cJSON_IsString(a) && !strcmp(a->valuestring, account)) get_str(u, "account_name", out, n);
    }
}

int config_others_paired(void) {
    const cJSON *u;
    cJSON_ArrayForEach(u, g_cfg.users) {
        const cJSON *t = cJSON_GetObjectItemCaseSensitive(u, "token");
        if (cJSON_IsString(t) && t->valuestring[0]) return 1;
    }
    return 0;
}

void config_apply_json(const cJSON *j) {
    char pol[16] = "";
    get_str(j, "server_url", g_cfg.server_url, sizeof g_cfg.server_url);
    size_t l = strlen(g_cfg.server_url);
    while (l && g_cfg.server_url[l - 1] == '/') g_cfg.server_url[--l] = 0;
    const cJSON *dn = cJSON_GetObjectItemCaseSensitive(j, "device_name");
    if (cJSON_IsString(dn)) set_device_name(dn->valuestring);
    get_int(j, "tls_verify", &g_cfg.tls_verify);
    get_int(j, "web_port", &g_cfg.web_port);
    get_int(j, "sync_interval_min", &g_cfg.sync_interval_min);
    get_int(j, "sync_on_game_exit", &g_cfg.sync_on_game_exit);
    get_int(j, "sync_on_game_start", &g_cfg.sync_on_game_start);
    get_int(j, "sync_on_change", &g_cfg.sync_on_change);
    get_int(j, "save_sync", &g_cfg.save_sync);
    get_int(j, "exit_delay_sec", &g_cfg.exit_delay_sec);
    get_int(j, "sync_states", &g_cfg.sync_states); /* older configs: true/false */
    char states[16] = "";
    get_str(j, "states", states, sizeof states);
    if (!strcmp(states, "off")) g_cfg.sync_states = 0;
    else if (!strcmp(states, "upload")) g_cfg.sync_states = 1;
    else if (!strcmp(states, "sync")) g_cfg.sync_states = 2;
    get_int(j, "notify", &g_cfg.notify);
    get_int(j, "update_check", &g_cfg.update_check);
    get_int(j, "cover_cache", &g_cfg.cover_cache);
    get_int(j, "esde_media", &g_cfg.esde_media);
    get_int(j, "keep_backups", &g_cfg.keep_backups);
    get_int(j, "server_versions", &g_cfg.server_versions);
    if (g_cfg.server_versions < 0) g_cfg.server_versions = 0;
    if (g_cfg.server_versions > 100) g_cfg.server_versions = 100;
    get_int(j, "download_concurrency", &g_cfg.download_concurrency);
    if (g_cfg.download_concurrency < 1) g_cfg.download_concurrency = 1;
    if (g_cfg.download_concurrency > 8) g_cfg.download_concurrency = 8;
    get_str(j, "slot", g_cfg.slot, sizeof g_cfg.slot);
    get_str(j, "ps2_cards", g_cfg.ps2_cards, sizeof g_cfg.ps2_cards);
    get_int(j, "ps2_cards_checked", &g_cfg.ps2_cards_checked);
    /* Before 1.3: "backup" (the shared cards, backed up) or "per_game". */
    if (!strcmp(g_cfg.ps2_cards, "backup")) str_copy(g_cfg.ps2_cards, sizeof g_cfg.ps2_cards, "shared");
    else if (strcmp(g_cfg.ps2_cards, "shared") != 0 && strcmp(g_cfg.ps2_cards, "per_game") != 0) g_cfg.ps2_cards[0] = 0;
    /* Written into the page as an attribute, so only [a-z0-9-] gets through. */
    char theme[sizeof g_cfg.ui_theme] = "";
    get_str(j, "ui_theme", theme, sizeof theme);
    if (theme[0] && strspn(theme, "abcdefghijklmnopqrstuvwxyz0123456789-") == strlen(theme))
        str_copy(g_cfg.ui_theme, sizeof g_cfg.ui_theme, theme);
    get_str(j, "conflict_policy", pol, sizeof pol);
    if (pol[0]) g_cfg.conflicts = parse_policy(pol);
    if (!g_cfg.slot[0]) str_copy(g_cfg.slot, sizeof g_cfg.slot, "autosave");
    const cJSON *p = cJSON_GetObjectItemCaseSensitive(j, "profiles");
    if (cJSON_IsArray(p)) {
        cJSON_Delete(g_cfg.profiles);
        g_cfg.profiles = cJSON_Duplicate(p, 1);
        g_cfg.profiles_custom = 1;
    }
    const cJSON *reset = cJSON_GetObjectItemCaseSensitive(j, "reset_profiles");
    if (cJSON_IsTrue(reset)) {
        cJSON_Delete(g_cfg.profiles);
        g_cfg.profiles = profiles_default();
        g_cfg.profiles_custom = 0;
    }
}

int config_load(void) {
    char path[PATH_MAX_LEN];
    set_defaults();
    config_path(path, sizeof path);
    char *txt = read_file(path, NULL);
    if (txt) {
        cJSON *j = cJSON_Parse(txt);
        free(txt);
        if (j) {
            config_apply_json(j);
            get_str(j, "token", g_cfg.token, sizeof g_cfg.token);
            get_str(j, "device_id", g_cfg.device_id, sizeof g_cfg.device_id);
            get_str(j, "username", g_cfg.username, sizeof g_cfg.username);
            get_str(j, "user_id", g_cfg.user_id, sizeof g_cfg.user_id);
            get_str(j, "server_version", g_cfg.server_version, sizeof g_cfg.server_version);
            /* Not in config_apply_json: set with the certificate upload, or here by hand. */
            get_str(j, "client_cert", g_cfg.client_cert, sizeof g_cfg.client_cert);
            get_str(j, "client_cert_password", g_cfg.client_cert_password, sizeof g_cfg.client_cert_password);
            get_str(j, "romm_device_name", g_cfg.romm_device_name, sizeof g_cfg.romm_device_name);
            get_str(j, "client_device_identifier", g_cfg.client_device_identifier,
                    sizeof g_cfg.client_device_identifier);
            get_str(j, "account", g_cfg.account, sizeof g_cfg.account);
            get_str(j, "account_name", g_cfg.account_name, sizeof g_cfg.account_name);
            get_str(j, "first_account", g_cfg.first_account, sizeof g_cfg.first_account);
            get_int(j, "multi_user", &g_cfg.multi_user);
            const cJSON *shares = cJSON_GetObjectItemCaseSensitive(j, "shares");
            if (cJSON_IsObject(shares)) g_cfg.shares = cJSON_Duplicate(shares, 1);
            const cJSON *users = cJSON_GetObjectItemCaseSensitive(j, "users");
            if (cJSON_IsArray(users)) g_cfg.users = cJSON_Duplicate(users, 1);
            const cJSON *players = cJSON_GetObjectItemCaseSensitive(j, "players");
            if (cJSON_IsObject(players)) g_cfg.players = cJSON_Duplicate(players, 1);
            const cJSON *had = cJSON_GetObjectItemCaseSensitive(j, "players_had");
            if (cJSON_IsObject(had)) g_cfg.players_had = cJSON_Duplicate(had, 1);
            /* Installs paired before the wizard existed are already set up. */
            const cJSON *sc = cJSON_GetObjectItemCaseSensitive(j, "setup_complete");
            g_cfg.setup_complete = sc ? cJSON_IsTrue(sc) : (g_cfg.token[0] && g_cfg.device_id[0]);
            /* Older versions saved the default profiles; only keep edited ones. */
            const cJSON *pc = cJSON_GetObjectItemCaseSensitive(j, "profiles_custom");
            if (!cJSON_IsTrue(pc) && g_cfg.profiles) {
                cJSON_Delete(g_cfg.profiles);
                g_cfg.profiles = NULL;
                g_cfg.profiles_custom = 0;
            }
            cJSON_Delete(j);
        } else {
            LOGE("config.json is not valid JSON; using defaults");
        }
    }
    if (!g_cfg.device_name[0]) set_device_name("");
    if (!g_cfg.profiles) g_cfg.profiles = profiles_default();
    else profiles_drop_unsupported(g_cfg.profiles);
    if (!g_cfg.client_device_identifier[0]) random_uuid(g_cfg.client_device_identifier);
    return config_save();
}

cJSON *config_to_json(int include_secrets) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "server_url", g_cfg.server_url);
    /* Saved as "" while it follows the console, so a new Console Name is picked up. */
    cJSON_AddStringToObject(j, "device_name", include_secrets && g_cfg.device_name_auto ? "" : g_cfg.device_name);
    if (include_secrets) cJSON_AddStringToObject(j, "romm_device_name", g_cfg.romm_device_name);
    cJSON_AddStringToObject(j, "device_id", g_cfg.device_id);
    cJSON_AddStringToObject(j, "username", g_cfg.username);
    cJSON_AddStringToObject(j, "user_id", g_cfg.user_id);
    cJSON_AddStringToObject(j, "client_device_identifier", g_cfg.client_device_identifier);
    if (include_secrets) cJSON_AddStringToObject(j, "token", g_cfg.token);
    /* Only once accounts matter: a console with one user keeps the file it had. */
    if (g_cfg.account[0]) {
        cJSON_AddStringToObject(j, "account", g_cfg.account);
        cJSON_AddStringToObject(j, "account_name", g_cfg.account_name);
        cJSON_AddStringToObject(j, "first_account", g_cfg.first_account);
        cJSON_AddBoolToObject(j, "multi_user", g_cfg.multi_user);
        if (g_cfg.players) cJSON_AddItemToObject(j, "players", cJSON_Duplicate(g_cfg.players, 1));
        if (g_cfg.players_had) cJSON_AddItemToObject(j, "players_had", cJSON_Duplicate(g_cfg.players_had, 1));
        if (g_cfg.shares && g_cfg.shares->child) cJSON_AddItemToObject(j, "shares", cJSON_Duplicate(g_cfg.shares, 1));
    }
    if (include_secrets && g_cfg.users) cJSON_AddItemToObject(j, "users", cJSON_Duplicate(g_cfg.users, 1));
    cJSON_AddBoolToObject(j, "tls_verify", g_cfg.tls_verify);
    cJSON_AddStringToObject(j, "client_cert", g_cfg.client_cert);
    if (include_secrets) cJSON_AddStringToObject(j, "client_cert_password", g_cfg.client_cert_password);
    cJSON_AddNumberToObject(j, "web_port", g_cfg.web_port);
    cJSON_AddNumberToObject(j, "sync_interval_min", g_cfg.sync_interval_min);
    cJSON_AddBoolToObject(j, "sync_on_game_exit", g_cfg.sync_on_game_exit);
    cJSON_AddBoolToObject(j, "sync_on_game_start", g_cfg.sync_on_game_start);
    cJSON_AddBoolToObject(j, "sync_on_change", g_cfg.sync_on_change);
    cJSON_AddBoolToObject(j, "save_sync", g_cfg.save_sync);
    cJSON_AddNumberToObject(j, "exit_delay_sec", g_cfg.exit_delay_sec);
    cJSON_AddStringToObject(j, "states", g_cfg.sync_states == 2 ? "sync" : g_cfg.sync_states ? "upload" : "off");
    cJSON_AddBoolToObject(j, "notify", g_cfg.notify);
    cJSON_AddBoolToObject(j, "update_check", g_cfg.update_check);
    cJSON_AddBoolToObject(j, "cover_cache", g_cfg.cover_cache);
    cJSON_AddBoolToObject(j, "esde_media", g_cfg.esde_media);
    cJSON_AddNumberToObject(j, "keep_backups", g_cfg.keep_backups);
    cJSON_AddNumberToObject(j, "server_versions", g_cfg.server_versions);
    cJSON_AddNumberToObject(j, "download_concurrency", g_cfg.download_concurrency);
    cJSON_AddStringToObject(j, "conflict_policy", conflict_policy_name(g_cfg.conflicts));
    cJSON_AddStringToObject(j, "slot", g_cfg.slot);
    cJSON_AddStringToObject(j, "ps2_cards", g_cfg.ps2_cards);
    cJSON_AddBoolToObject(j, "ps2_cards_checked", g_cfg.ps2_cards_checked);
    cJSON_AddStringToObject(j, "ui_theme", g_cfg.ui_theme);
    cJSON_AddStringToObject(j, "server_version", g_cfg.server_version);
    cJSON_AddBoolToObject(j, "profiles_custom", g_cfg.profiles_custom);
    cJSON_AddBoolToObject(j, "setup_complete", g_cfg.setup_complete);
    if (g_cfg.profiles_custom || !include_secrets)
        cJSON_AddItemToObject(j, "profiles", cJSON_Duplicate(g_cfg.profiles, 1));
    return j;
}

int config_save(void) {
    char path[PATH_MAX_LEN];
    config_path(path, sizeof path);
    cJSON *j = config_to_json(1);
    char *txt = cJSON_Print(j);
    cJSON_Delete(j);
    int rc = txt ? write_file_atomic(path, txt, strlen(txt)) : -1;
    free(txt);
    if (rc != 0) LOGE("failed to write %s", path);
    return rc;
}

const char *config_card_mode(const char *system) { return !strcmp(system, "ps2") ? g_cfg.ps2_cards : ""; }

int config_is_paired(void) { return g_cfg.server_url[0] && g_cfg.token[0] && g_cfg.device_id[0]; }

int config_server_at_least(int major, int minor, int patch) {
    int a = 0, b = 0, c = 0;
    config_lock();
    sscanf(g_cfg.server_version, "%d.%d.%d", &a, &b, &c);
    config_unlock();
    if (a != major) return a > major;
    if (b != minor) return b > minor;
    return c >= patch;
}
