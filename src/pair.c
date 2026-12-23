#include "pair.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "http.h"
#include "library.h"
#include "platform.h"
#include "romm.h"
#include "state.h"
#include "sync.h"
#include "users.h"
#include "util.h"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_status[16] = "idle"; /* idle | pending | ok | error */
static char g_message[256];
static char g_server[512];
static romm_device_flow g_flow;
static int g_generation; /* stops older poll threads */
static int g_other; /* it's for an account that isn't the one playing */
static char g_account[24]; /* whose pairing it is, when each account has its own */

static void set_status(const char *st, const char *msg) {
    pthread_mutex_lock(&g_lock);
    str_copy(g_status, sizeof g_status, st);
    str_copy(g_message, sizeof g_message, msg);
    pthread_mutex_unlock(&g_lock);
}

static void normalize_url(const char *in, char *out, size_t n) {
    while (*in == ' ') in++;
    if (strncmp(in, "http://", 7) && strncmp(in, "https://", 8))
        snprintf(out, n, "https://%s", in);
    else
        str_copy(out, n, in);
    size_t l = strlen(out);
    while (l && (out[l - 1] == '/' || out[l - 1] == ' ')) out[--l] = 0;
}

/* -2 if the server's certificate isn't trusted, so the caller doesn't fall back to http. */
static int check_server(const char *base, char *err, int en) {
    char version[32] = "";
    if (romm_heartbeat(base, version, sizeof version) != 0) {
        char refused[256];
        if (http_client_cert_refused(base, refused, sizeof refused)) {
            snprintf(err, (size_t)en, "%s", refused);
            return -2;
        }
        config_lock();
        int verify = g_cfg.tls_verify;
        config_unlock();
        if (verify && !strncmp(base, "https://", 8) && http_tls_untrusted(base)) {
            snprintf(err, (size_t)en, "%s has a certificate this %s doesn't trust (self-signed or from a private CA). "
                     "Tick \"Skip certificate checks\" to connect anyway.", base, plat_here());
            return -2;
        }
        snprintf(err, (size_t)en, "no RomM server answered at %s", base);
        return -1;
    }
    int major = 0, minor = 0;
    sscanf(version, "%d.%d", &major, &minor);
    if (major < 5 || (major == 5 && minor < 2)) {
        snprintf(err, (size_t)en, "RomM %s found; %s needs 5.2.0 or newer", version, plat_service_name());
        return -1;
    }
    LOGI("RomM %s at %s", version, base);
    config_lock();
    str_copy(g_cfg.server_version, sizeof g_cfg.server_version, version);
    config_unlock();
    return 0;
}

static void pairing_account(char *out, size_t n) {
    config_lock();
    str_copy(out, n, g_cfg.account);
    config_unlock();
}

/* For an account that isn't playing: kept with it until it is. */
static int finish_other(const char *token, const char *device_id, const char *account, const char *user_id, const char *username) {
    int rc = -1;
    config_lock();
    /* It plays now: its pairing isn't in users any more. */
    cJSON *u = strcmp(account, g_cfg.account) != 0 ? config_parked(account, "") : NULL;
    if (u) {
        jset_str(u, "token", token);
        jset_str(u, "device_id", device_id);
        jset_str(u, "username", username);
        jset_str(u, "user_id", user_id);
        jset_str(u, "romm_device_name", "");
        config_share(account, ""); /* one of their own now */
        rc = config_save();
    }
    config_unlock();
    if (rc) {
        set_status("error", u ? "Couldn't save the settings. Try again." : "That account signed in meanwhile. Start again.");
        return -1;
    }
    char msg[160];
    snprintf(msg, sizeof msg, "Paired as %s", username);
    LOGI("another account (%s) paired as RomM user %s", account, user_id);
    set_status("ok", msg);
    return 0;
}

/* account: who asked for it. Someone else signed in meanwhile keeps their own
 * pairing. Bound only since: still the same person. */
static int finish_pairing(const char *base, const char *token, const char *device_id, const char *account, int for_other) {
    char was_user[sizeof g_cfg.user_id], auth[300], id[sizeof g_cfg.user_id], other[64] = "";
    /* Who it is comes first: two accounts as one RomM user would mix their saves there. */
    long st = 0;
    snprintf(auth, sizeof auth, "Bearer %s", token);
    cJSON *me = romm_call_raw(base, auth, "GET", "/api/users/me", NULL, &st);
    romm_user_id(st == 200 ? me : NULL, "id", id, sizeof id);
    config_lock();
    const int several = g_cfg.multi_user || for_other || cJSON_GetArraySize(g_cfg.users) > 0;
    int taken = config_user_taken(id, other, sizeof other);
    if (for_other && !taken && id[0] && g_cfg.token[0] && !strcmp(id, g_cfg.user_id)) {
        taken = 1;
        str_copy(other, sizeof other, g_cfg.account_name);
    }
    config_unlock();
    if (several && (taken || !id[0])) {
        char why[200];
        if (taken) snprintf(why, sizeof why, "That's %s's RomM user on this %s. Sign in to RomM as yourself and approve again.", other[0] ? other : "Another account", plat_here());
        else snprintf(why, sizeof why, "RomM didn't say who approved it. Try again.");
        LOGW("not paired: %s", why);
        set_status("error", why);
        cJSON_Delete(me);
        return -1;
    }
    if (for_other) {
        const int rc = finish_other(token, device_id, account, id, jget_str(me, "username", ""));
        cJSON_Delete(me);
        return rc;
    }
    config_lock();
    if (account[0] && strcmp(account, g_cfg.account) != 0) {
        config_unlock();
        LOGW("another account signed in while pairing: not paired");
        set_status("error", "Another account signed in meanwhile. Start again.");
        cJSON_Delete(me);
        return -1;
    }
    /* The server and device it already was (RomM signed it out, or the user
     * paired again for new permissions): what's synced with it still stands. */
    int again = g_cfg.token[0] && !strcmp(g_cfg.server_url, base) && !strcmp(g_cfg.device_id, device_id);
    /* Another server: its emulators and first sync are gone through again before anything moves. */
    if (g_cfg.token[0] && strcmp(g_cfg.server_url, base) != 0) g_cfg.setup_complete = 0;
    str_copy(was_user, sizeof was_user, g_cfg.user_id);
    str_copy(g_cfg.server_url, sizeof g_cfg.server_url, base);
    str_copy(g_cfg.token, sizeof g_cfg.token, token);
    str_copy(g_cfg.device_id, sizeof g_cfg.device_id, device_id);
    g_cfg.romm_device_name[0] = 0; /* told at the first sync: RomM keeps an existing device's old name */
    config_unlock();
    romm_link_reset();
    sync_outage_over();
    config_lock();
    if (st == 200) str_copy(g_cfg.username, sizeof g_cfg.username, jget_str(me, "username", ""));
    str_copy(g_cfg.user_id, sizeof g_cfg.user_id, id);
    if (was_user[0] && strcmp(was_user, g_cfg.user_id)) again = 0; /* as someone else */
    config_save();
    config_unlock();
    cJSON_Delete(me);
    char msg[160];
    snprintf(msg, sizeof msg, "Paired as %s", g_cfg.username[0] ? g_cfg.username : "(unknown user)");
    set_status("ok", msg);
    LOGI("paired with %s, device %s", base, device_id);
    if (!plat_app_installed()) plat_notify("%s: paired with RomM\n%s", plat_product(), base);
    if (!again) users_paired();
    if (again) LOGI("paired again with the same RomM: what's synced with it stays");
    else sync_new_pairing();
    sync_request("paired");
    return 0;
}

static void *poll_thread(void *arg) {
    int gen = (int)(long)arg;
    char base[512], code[128], account[24];
    pthread_mutex_lock(&g_lock);
    str_copy(account, sizeof account, g_account);
    str_copy(base, sizeof base, g_server);
    str_copy(code, sizeof code, g_flow.device_code);
    int interval = g_flow.interval, left = g_flow.expires_in;
    const int for_other = g_other;
    pthread_mutex_unlock(&g_lock);

    while (left > 0) {
        sleep((unsigned)interval);
        left -= interval;
        if (gen != g_generation) return NULL;
        char token[256] = "", device_id[64] = "";
        romm_poll r = romm_device_poll(base, code, token, sizeof token, device_id, sizeof device_id);
        if (gen != g_generation) return NULL;
        switch (r) {
        case POLL_OK:
            finish_pairing(base, token, device_id, account, for_other);
            return NULL;
        case POLL_PENDING: break;
        case POLL_SLOW_DOWN: interval += 5; break;
        case POLL_DENIED: set_status("error", "Pairing was denied in RomM"); return NULL;
        case POLL_EXPIRED: set_status("error", "Pairing code expired, start again"); return NULL;
        case POLL_ERROR: break; /* transient, keep trying */
        }
    }
    set_status("error", "Pairing code expired, start again");
    return NULL;
}

/* Checks the server. An address without a scheme is tried as https, then http. */
static int resolve_server(const char *server_url, char *base, size_t n, char *err, int en) {
    normalize_url(server_url, base, n);
    int rc = check_server(base, err, en);
    if (rc == 0) return 0;
    if (rc == -2) return -1;
    const char *s = server_url;
    while (*s == ' ') s++;
    if (!strncmp(s, "http://", 7) || !strncmp(s, "https://", 8)) return -1;
    char alt[512];
    snprintf(alt, sizeof alt, "http://%s", base + 8);
    if (check_server(alt, err, en) != 0) return -1;
    str_copy(base, n, alt);
    return 0;
}

/* Everyone on this console is on the same RomM: another server would leave
 * the others' pairings pointing at it. */
static int others_elsewhere(const char *base, char *err, int en) {
    config_lock();
    const int no = config_others_paired() && strcmp(base, g_cfg.server_url) != 0;
    if (no) snprintf(err, (size_t)en, "Other accounts on this %s are paired with %s: use the same server", plat_here(), g_cfg.server_url);
    config_unlock();
    return no;
}

static int start(const char *server_url, const char *account, int for_other, const char *identifier, char *err, int en) {
    char base[512];
    if (resolve_server(server_url, base, sizeof base, err, en) != 0) return -1;
    if (others_elsewhere(base, err, en)) return -1;
    romm_device_flow flow;
    if (romm_device_init(base, identifier, &flow) != 0) {
        snprintf(err, (size_t)en, "server refused the pairing request");
        return -1;
    }
    pthread_mutex_lock(&g_lock);
    g_flow = flow;
    str_copy(g_account, sizeof g_account, account);
    g_other = for_other;
    str_copy(g_server, sizeof g_server, base);
    str_copy(g_status, sizeof g_status, "pending");
    snprintf(g_message, sizeof g_message, "Approve code %s in RomM", flow.user_code);
    int gen = ++g_generation;
    pthread_mutex_unlock(&g_lock);
    thread_start(poll_thread, (void *)(long)gen);
    return 0;
}

int pair_start(const char *server_url, char *err, int en) {
    char account[24], identifier[sizeof g_cfg.client_device_identifier];
    pairing_account(account, sizeof account);
    config_lock();
    str_copy(identifier, sizeof identifier, g_cfg.client_device_identifier);
    config_unlock();
    return start(server_url, account, 0, identifier, err, en);
}

int pair_start_for(const char *account, const char *name, char *err, int en) {
    char server[sizeof g_cfg.server_url], identifier[sizeof g_cfg.client_device_identifier] = "";
    config_lock();
    const int mine = !strcmp(account, g_cfg.account), on = g_cfg.account[0] != 0;
    str_copy(server, sizeof server, g_cfg.server_url);
    cJSON *u = on && !mine ? config_parked(account, name) : NULL;
    const int linked = mine ? config_is_paired() : u && jget_str(u, "token", "")[0];
    if (u) str_copy(identifier, sizeof identifier, jget_str(u, "client_device_identifier", ""));
    config_unlock();
    if (!on || (!mine && !identifier[0]) || !server[0]) {
        snprintf(err, (size_t)en, "Choose whose saves are here first");
        return -1;
    }
    if (linked) { /* its records are that RomM user's */
        snprintf(err, (size_t)en, "Unlink %s first", name[0] ? name : "that account");
        return -1;
    }
    if (mine) return pair_start(server, err, en);
    return start(server, account, 1, identifier, err, en);
}

int pair_with_code(const char *server_url, const char *code, char *err, int en) {
    char base[512], token[256] = "", device_id[64] = "", account[24];
    pairing_account(account, sizeof account);
    if (resolve_server(server_url, base, sizeof base, err, en) != 0) return -1;
    if (others_elsewhere(base, err, en)) return -1;
    if (romm_pair_exchange(base, code, token, sizeof token) != 0) {
        snprintf(err, (size_t)en, "pairing code rejected (they expire after a minute)");
        return -1;
    }
    if (romm_register_device(base, token, device_id, sizeof device_id) != 0) {
        snprintf(err, (size_t)en, "token accepted but device registration failed (needs devices.write scope)");
        return -1;
    }
    g_generation++;
    if (finish_pairing(base, token, device_id, account, 0)) {
        pthread_mutex_lock(&g_lock);
        snprintf(err, (size_t)en, "%s", g_message);
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    return 0;
}

/* Whether the server at base is the one paired with: it takes our token, as
 * the same user, and knows this device as that user's. The user goes by
 * RomM's id (user_id), which a rename leaves alone; by name on a pairing from
 * before the id was kept. name and id get who the token is there. Asked only
 * of a server that passed resolve_server. */
static int same_server(const char *base, const char *auth, const char *user, const char *user_id, const char *device,
                       char *name, size_t nn, char *id, size_t in, char *err, int en) {
    char path[160], owner[sizeof g_cfg.user_id];
    long st = 0;
    cJSON *j = romm_call_raw(base, auth, "GET", "/api/users/me", NULL, &st);
    str_copy(name, nn, jget_str(j, "username", ""));
    romm_user_id(j, "id", id, in);
    int same = st == 200 && (user_id[0] ? !strcmp(id, user_id) : !user[0] || !strcmp(name, user));
    cJSON_Delete(j);
    if (same) {
        char *q = http_escape(device);
        snprintf(path, sizeof path, "/api/devices/%s", q);
        free(q);
        j = romm_call_raw(base, auth, "GET", path, NULL, &st);
        romm_user_id(j, "user_id", owner, sizeof owner);
        same = st == 200 && !strcmp(jget_str(j, "id", ""), device) && (!owner[0] || !id[0] || !strcmp(owner, id));
        cJSON_Delete(j);
    }
    if (same) return 0;
    if (!st) {
        snprintf(err, (size_t)en, "no RomM server answered at %s", base);
        return -1;
    }
    if (st >= 500) {
        snprintf(err, (size_t)en, "RomM at %s answered with an error (HTTP %ld)", base, st);
        return -1;
    }
    snprintf(err, (size_t)en, "That isn't the RomM server this %s is paired with", plat_here());
    return -2;
}

int pair_move_busy(void) { return sync_is_running() || library_busy(); }

static int move_busy(char *err, int en) {
    snprintf(err, (size_t)en, "Syncing or downloading right now. Try again when it's done.");
    return -3;
}

int pair_move(const char *server_url, int tls_verify, char *err, int en) {
    char base[512], auth[300], user[64], user_id[sizeof g_cfg.user_id], device[64], version[sizeof g_cfg.server_version];
    char name[sizeof g_cfg.username], id[sizeof g_cfg.user_id];
    if (pair_move_busy()) return move_busy(err, en);
    config_lock();
    int paired = config_is_paired(), verify = g_cfg.tls_verify;
    snprintf(auth, sizeof auth, "Bearer %s", g_cfg.token);
    str_copy(user, sizeof user, g_cfg.username);
    str_copy(user_id, sizeof user_id, g_cfg.user_id);
    str_copy(device, sizeof device, g_cfg.device_id);
    str_copy(version, sizeof version, g_cfg.server_version);
    /* In place before the server is first contacted, saved only if it is ours. */
    if (paired && tls_verify >= 0) g_cfg.tls_verify = tls_verify;
    config_unlock();
    if (!paired) {
        snprintf(err, (size_t)en, "not paired with a RomM server yet");
        return -1;
    }
    if (tls_verify >= 0) http_set_tls_verify(tls_verify);
    int rc = resolve_server(server_url, base, sizeof base, err, en);
    if (!rc) rc = same_server(base, auth, user, user_id, device, name, sizeof name, id, sizeof id, err, en);
    if (!rc) {
        /* A sync or download that began while the server was asked: refused, not waited for. */
        rc = pair_move_busy() ? -2 : sync_server_moved(base, name, id);
        if (rc == -2) rc = move_busy(err, en);
        else if (rc) snprintf(err, (size_t)en, "could not save config");
    }
    if (rc) {
        config_lock();
        g_cfg.tls_verify = verify;
        str_copy(g_cfg.server_version, sizeof g_cfg.server_version, version);
        config_unlock();
        http_set_tls_verify(verify);
        return rc;
    }
    romm_link_reset();
    sync_outage_over();
    LOGI("RomM is at %s now, the pairing stays", base);
    sync_request("server address changed");
    return 0;
}

void pair_cancel(void) {
    g_generation++;
    set_status("idle", "");
}

void pair_forget(void) {
    g_generation++;
    romm_link_reset();
    sync_outage_over();
    config_lock();
    g_cfg.token[0] = 0;
    g_cfg.device_id[0] = 0;
    g_cfg.username[0] = 0;
    g_cfg.user_id[0] = 0;
    config_save();
    config_unlock();
    /* Sync records belong to the old device. Game matches are kept. */
    state_lock();
    cJSON *s = state_section("saves");
    while (s->child) cJSON_DeleteItemFromObjectCaseSensitive(s, s->child->string);
    cJSON *c = state_section("conflicts");
    while (c->child) cJSON_DeleteItemFromObjectCaseSensitive(c, c->child->string);
    state_save();
    state_unlock();
    set_status("idle", "");
}

cJSON *pair_status(void) {
    cJSON *j = cJSON_CreateObject();
    pthread_mutex_lock(&g_lock);
    cJSON_AddStringToObject(j, "status", g_status);
    cJSON_AddStringToObject(j, "message", g_message);
    cJSON_AddStringToObject(j, "account", g_other ? g_account : ""); /* "" for whoever plays */
    if (!strcmp(g_status, "pending")) {
        cJSON_AddStringToObject(j, "user_code", g_flow.user_code);
        cJSON_AddStringToObject(j, "verification_url", g_flow.verification_url);
    }
    pthread_mutex_unlock(&g_lock);
    return j;
}
