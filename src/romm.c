#include "romm.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "platform.h"
#include "state.h"
#include "util.h"

static void current_auth(char *base, size_t bn, char *auth, size_t an) {
    config_lock();
    str_copy(base, bn, g_cfg.server_url);
    if (g_cfg.token[0])
        snprintf(auth, an, "Bearer %s", g_cfg.token);
    else
        auth[0] = 0;
    config_unlock();
}

/* What a game list carries that nothing here reads, and that makes it heavy:
 * RetroAchievements' lists alone are most of a page (1.1 of 1.3 MB for 16 PS1
 * games), and the PS4 payload can't hold that. Dropped as the page arrives. */
static const char *const LIST_DROP[] = {
    "merged_ra_metadata", "ra_metadata",        "ss_metadata",     "igdb_metadata",
    "hasheous_metadata",  "launchbox_metadata", "moby_metadata",   "flashpoint_metadata",
    "gamelist_metadata",  "merged_screenshots", "url_screenshots", "url_manual",
    NULL};

/* quiet: an answer of 400 or more isn't worth a line in the log. */
static cJSON *call_as(const char *base, const char *auth, const char *method, const char *path, const cJSON *body,
                      const char *const *drop, long *status, int quiet) {
    char url[2048];
    snprintf(url, sizeof url, "%s%s", base, path);
    char *payload = body ? cJSON_PrintUnformatted(body) : NULL;
    http_resp r;
    int rc = drop ? http_get_lean(url, auth, drop, &r)
                  : http_request(method, url, auth, payload ? "application/json" : NULL, payload,
                                 payload ? strlen(payload) : 0, &r);
    free(payload);
    if (status) *status = rc == 0 ? r.status : 0;
    cJSON *j = (rc == 0 && r.body) ? cJSON_Parse(r.body) : NULL;
    /* A big reply can't always be parsed where memory is tight (the PS4 payload
     * shares GoldHEN's process); romm_list pages lists to stay small. */
    if (rc == 0 && r.status < 300 && r.len && !j)
        LOGW("%s %s -> %ld, but the %zu-byte reply couldn't be read (out of memory? largest free block %d MB)", method,
             path, r.status, r.len, mem_largest_mb());
    if (rc == 0 && r.status >= 400) {
        char d[256];
        romm_error_detail(j, d, sizeof d);
        /* Normal until the user approves the pairing. */
        if (!quiet && strcmp(d, "authorization_pending") != 0) LOGW("%s %s -> %ld %s", method, path, r.status, d);
    }
    http_resp_free(&r);
    return j;
}

static cJSON *call(const char *base, const char *auth, const char *method, const char *path, const cJSON *body,
                   const char *const *drop, long *status) {
    return call_as(base, auth, method, path, body, drop, status, 0);
}

cJSON *romm_call_raw(const char *base, const char *auth, const char *method, const char *path,
                     const cJSON *body, long *status) {
    return call(base, auth, method, path, body, NULL, status);
}

/* A 401 from the paired server is looked into before it's believed: the
 * address may reach something else (a router's sign-in page, a proxy's), or
 * RomM may have let the token go (its device removed, the token deleted or
 * expired). Both stay that way until someone does something about it, so the
 * calls that follow are turned away here, unasked, and one a minute looks
 * again. */
#define LOOK_EVERY_SEC 60.0
static pthread_mutex_t g_link_lock = PTHREAD_MUTEX_INITIALIZER;
static romm_link g_refused = LINK_OK; /* LINK_OK, LINK_NOT_ROMM or LINK_SIGNED_OUT */
static double g_look_after;           /* no look before this (monotonic) */
static int g_looking;
static unsigned g_link_gen; /* a look begun before a new pairing or address says nothing of it */

static double mono(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void server_host(const char *base, char *out, size_t n) {
    const char *host = strstr(base, "://");
    host = host ? host + 3 : base;
    snprintf(out, n, "%.*s", (int)strcspn(host, "/"), host);
}

/* Asks what answers at base, and whether it still takes the token. after_401:
 * a call was just refused (and not: it's time to see whether that's over). */
static void look(const char *base, const char *auth, unsigned gen, int after_401) {
    char host[256];
    long st = 0;
    int now = -1; /* -1: no telling (nothing answered, or a proxy's error) */
    cJSON *j = call_as(base, NULL, "GET", "/api/heartbeat", NULL, NULL, &st, 1);
    const int romm = st == 200 && cJSON_IsString(cJSON_GetObjectItemCaseSensitive(
                                      cJSON_GetObjectItemCaseSensitive(j, "SYSTEM"), "VERSION"));
    cJSON_Delete(j);
    const long beat = st;
    if (romm) {
        cJSON_Delete(call_as(base, auth, "GET", "/api/users/me", NULL, NULL, &st, 1));
        now = st == 401 ? LINK_SIGNED_OUT : st == 200 ? LINK_OK : -1;
    } else if (st && st < 500) {
        now = LINK_NOT_ROMM;
    }
    server_host(base, host, sizeof host);
    /* Paired again, or moved, while this asked: what it found is the old
     * pairing's. (The token is compared as well: a call can be on its way
     * with the old one when the new one comes, and get here after.) */
    char base_now[512], auth_now[300];
    current_auth(base_now, sizeof base_now, auth_now, sizeof auth_now);
    const int current = !strcmp(base, base_now) && !strcmp(auth, auth_now);
    pthread_mutex_lock(&g_link_lock);
    g_looking = 0;
    const romm_link was = g_refused;
    if (now >= 0 && current && gen == g_link_gen) g_refused = (romm_link)now;
    const romm_link is = g_refused;
    /* All well again: the next 401 is looked into at once. Not after a 401
     * that the token's own check doesn't share (one path's quirk), or every
     * call to that path would bring two more. ROMM_SYNC_LOOK_SEC shortens
     * the wait in tests. */
    const char *env = getenv("ROMM_SYNC_LOOK_SEC");
    g_look_after = is == LINK_OK && !after_401 ? 0 : mono() + (env && atof(env) > 0 ? atof(env) : LOOK_EVERY_SEC);
    pthread_mutex_unlock(&g_link_lock);
    if (is == was) return;
    if (is == LINK_SIGNED_OUT) LOGW("RomM at %s no longer takes this %s's pairing: it has to be paired again", host, plat_here());
    else if (is == LINK_NOT_ROMM) LOGW("%s answers, but not as RomM (its heartbeat: HTTP %ld)", host, beat);
    else LOGI("RomM at %s takes this %s's pairing again", host, plat_here());
}

/* 1 when the paired server isn't to be asked now (see above). */
static int turned_away(const char *base, const char *auth) {
    pthread_mutex_lock(&g_link_lock);
    int away = g_refused != LINK_OK;
    const int due = away && !g_looking && mono() >= g_look_after;
    const unsigned gen = g_link_gen;
    if (due) g_looking = 1;
    pthread_mutex_unlock(&g_link_lock);
    if (!due) return away;
    look(base, auth, gen, 0);
    pthread_mutex_lock(&g_link_lock);
    away = g_refused != LINK_OK;
    pthread_mutex_unlock(&g_link_lock);
    return away;
}

/* The paired server answered 401. */
static void refused(const char *base, const char *auth) {
    pthread_mutex_lock(&g_link_lock);
    const int go = !g_looking && mono() >= g_look_after;
    const unsigned gen = g_link_gen;
    if (go) g_looking = 1;
    pthread_mutex_unlock(&g_link_lock);
    if (go) look(base, auth, gen, 1);
}

static cJSON *paired_call(const char *method, const char *path, const cJSON *body, const char *const *drop,
                          long *status) {
    char base[512], auth[300];
    long st = 0;
    cJSON *j = NULL;
    current_auth(base, sizeof base, auth, sizeof auth);
    if (base[0] && auth[0] && turned_away(base, auth)) {
        st = 401;
    } else if (base[0]) {
        j = call(base, auth, method, path, body, drop, &st);
        if (st == 401 && auth[0]) refused(base, auth);
    }
    if (status) *status = st;
    return j;
}

void romm_link_reset(void) {
    pthread_mutex_lock(&g_link_lock);
    g_refused = LINK_OK;
    g_look_after = 0;
    g_link_gen++;
    pthread_mutex_unlock(&g_link_lock);
}

romm_link romm_link_state(void) {
    char base[512], ip[64] = "";
    config_lock();
    str_copy(base, sizeof base, g_cfg.server_url);
    config_unlock();
    if (!base[0]) return LINK_OK;
    if (http_down(base)) {
        plat_local_ip(ip, sizeof ip);
        return ip[0] ? LINK_NO_ANSWER : LINK_OFFLINE;
    }
    pthread_mutex_lock(&g_link_lock);
    const romm_link l = g_refused;
    pthread_mutex_unlock(&g_link_lock);
    return l;
}

const char *romm_link_name(romm_link l) {
    static const char *const names[] = {"ok", "offline", "no_answer", "not_romm", "signed_out"};
    return names[l];
}

static romm_link trouble_text(romm_link l, char *msg, int n) {
    char base[512], host[256];
    config_lock();
    str_copy(base, sizeof base, g_cfg.server_url);
    config_unlock();
    server_host(base, host, sizeof host);
    switch (l) {
    case LINK_OK: return LINK_OK;
    case LINK_OFFLINE: snprintf(msg, (size_t)n, "This %s isn't connected to a network", plat_here()); break;
    case LINK_NO_ANSWER: snprintf(msg, (size_t)n, "RomM at %s isn't answering", host); break;
    case LINK_NOT_ROMM: snprintf(msg, (size_t)n, "%s answers, but not as RomM. Check the server address", host); break;
    case LINK_SIGNED_OUT: snprintf(msg, (size_t)n, "RomM signed this %s out. Pair it again", plat_here()); break;
    }
    return l;
}

int romm_no_answer(char *msg, int n) {
    const romm_link l = romm_link_state();
    return (l == LINK_OFFLINE || l == LINK_NO_ANSWER) && trouble_text(l, msg, n) != LINK_OK;
}

romm_link romm_trouble(char *msg, int n) { return trouble_text(romm_link_state(), msg, n); }

static pthread_mutex_t g_check_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_checking;

static void *check_back(void *arg) {
    (void)arg;
    long st = 0;
    cJSON_Delete(romm_call("GET", "/api/heartbeat", NULL, &st));
    pthread_mutex_lock(&g_check_lock);
    g_checking = 0;
    pthread_mutex_unlock(&g_check_lock);
    return NULL;
}

void romm_check_back(void) {
    pthread_mutex_lock(&g_check_lock);
    const int start = !g_checking;
    g_checking = 1;
    pthread_mutex_unlock(&g_check_lock);
    if (start && thread_start(check_back, NULL) != 0) {
        pthread_mutex_lock(&g_check_lock);
        g_checking = 0;
        pthread_mutex_unlock(&g_check_lock);
    }
}

int romm_list(const char *path, int offset, int limit, romm_list_cb cb, void *ctx, long *status) {
    int seen = 0, page_size = strcmp(plat_info()->name, "ps4") ? 60 : 16;
    char why[160];
    if (status) *status = 0;
    while (seen < limit) {
        char url[2048];
        int want = limit - seen < page_size ? limit - seen : page_size;
        snprintf(url, sizeof url, "%s%soffset=%d&limit=%d", path, strchr(path, '?') ? "&" : "?", offset + seen, want);
        long st = 0;
        cJSON *page = paired_call("GET", url, NULL, LIST_DROP, &st);
        if (status) *status = st;
        /* A page too big to take in (games with a lot of metadata, where memory
         * is tight): the same games again, fewer at a time. Not when RomM
         * didn't answer at all, or memory is so short that a few games at a
         * time don't fit either: fewer games won't change that. */
        if ((st == 0 || (st == 200 && !page)) && want > 1 && !(st == 0 && romm_no_answer(why, sizeof why)) &&
            !(want <= 4 && http_out_of_memory())) {
            cJSON_Delete(page);
            page_size = want / 2;
            LOGI("%s: trying %d games at a time", path, page_size);
            continue;
        }
        if (st != 200 || !page) {
            cJSON_Delete(page);
            return -1;
        }
        const cJSON *items = cJSON_GetObjectItemCaseSensitive(page, "items"), *it;
        int got = cJSON_GetArraySize(items), stop = 0;
        cJSON_ArrayForEach(it, items) {
            if ((stop = cb(it, page, seen == 0, ctx)) != 0) break;
        }
        if (got == 0 && seen == 0) cb(NULL, page, 1, ctx); /* an empty list still has a total */
        cJSON_Delete(page);
        seen += got;
        if (stop || got < want) break;
    }
    return seen;
}

cJSON *romm_post_form(const char *path, const char *form, long *status) {
    char base[512], auth[300], url[1024];
    http_resp r;
    current_auth(base, sizeof base, auth, sizeof auth);
    *status = 0;
    if (!auth[0] || turned_away(base, auth)) return NULL;
    snprintf(url, sizeof url, "%s%s", base, path);
    cJSON *j = NULL;
    if (http_request("POST", url, auth, "application/x-www-form-urlencoded", form, strlen(form), &r) == 0) {
        *status = r.status;
        j = r.body ? cJSON_Parse(r.body) : NULL;
        if (r.status >= 400) LOGW("POST %s -> %ld", path, r.status);
    }
    http_resp_free(&r);
    return j;
}

cJSON *romm_call(const char *method, const char *path, const cJSON *body, long *status) {
    return paired_call(method, path, body, NULL, status);
}

cJSON *romm_get_lean(const char *path, const char *const *drop, long *status) {
    return paired_call("GET", path, NULL, drop, status);
}

void romm_error_detail(const cJSON *j, char *out, int n) {
    out[0] = 0;
    const cJSON *d = cJSON_GetObjectItemCaseSensitive(j, "detail");
    if (cJSON_IsString(d)) {
        str_copy(out, (size_t)n, d->valuestring);
    } else if (d) {
        char *s = cJSON_PrintUnformatted(d);
        str_copy(out, (size_t)n, s);
        free(s);
    }
}

int romm_heartbeat(const char *base, char *version, int vn) {
    long st = 0;
    cJSON *j = romm_call_raw(base, NULL, "GET", "/api/heartbeat", NULL, &st);
    const cJSON *sys = cJSON_GetObjectItemCaseSensitive(j, "SYSTEM");
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(sys, "VERSION");
    int ok = st == 200 && cJSON_IsString(v);
    if (ok && version) str_copy(version, (size_t)vn, v->valuestring);
    cJSON_Delete(j);
    return ok ? 0 : -1;
}

static cJSON *scopes_array(void) {
    static const char *scopes[] = {ROMM_SCOPES};
    return cJSON_CreateStringArray(scopes, (int)(sizeof scopes / sizeof scopes[0]));
}

int romm_device_init(const char *base, const char *identifier, romm_device_flow *flow) {
    cJSON *body = cJSON_CreateObject();
    config_lock();
    cJSON_AddStringToObject(body, "client_device_identifier", identifier);
    cJSON_AddStringToObject(body, "name", g_cfg.device_name);
    config_unlock();
    cJSON_AddStringToObject(body, "client", plat_info()->client);
    cJSON_AddStringToObject(body, "platform", plat_info()->console);
    cJSON_AddStringToObject(body, "client_version", APP_VERSION);
    cJSON_AddItemToObject(body, "requested_scopes", scopes_array());
    long st = 0;
    cJSON *j = romm_call_raw(base, NULL, "POST", "/api/auth/device/init", body, &st);
    cJSON_Delete(body);
    int rc = -1;
    if ((st == 200 || st == 201) && j) {
        memset(flow, 0, sizeof *flow);
        str_copy(flow->device_code, sizeof flow->device_code, jget_str(j, "device_code", ""));
        str_copy(flow->user_code, sizeof flow->user_code, jget_str(j, "user_code", ""));
        snprintf(flow->verification_url, sizeof flow->verification_url, "%s%s", base,
                 jget_str(j, "verification_path_complete", ""));
        const cJSON *iv = cJSON_GetObjectItemCaseSensitive(j, "interval");
        const cJSON *ex = cJSON_GetObjectItemCaseSensitive(j, "expires_in");
        flow->interval = cJSON_IsNumber(iv) && iv->valueint > 0 ? iv->valueint : 5;
        flow->expires_in = cJSON_IsNumber(ex) ? ex->valueint : 600;
        rc = flow->device_code[0] ? 0 : -1;
    }
    cJSON_Delete(j);
    return rc;
}

romm_poll romm_device_poll(const char *base, const char *device_code, char *token, int tn,
                           char *device_id, int dn) {
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "device_code", device_code);
    long st = 0;
    cJSON *j = romm_call_raw(base, NULL, "POST", "/api/auth/device/token", body, &st);
    cJSON_Delete(body);
    romm_poll res = POLL_ERROR;
    if (st == 200 && j) {
        str_copy(token, (size_t)tn, jget_str(j, "access_token", ""));
        const cJSON *d = cJSON_GetObjectItemCaseSensitive(j, "device_id");
        if (cJSON_IsString(d))
            str_copy(device_id, (size_t)dn, d->valuestring);
        else if (cJSON_IsNumber(d))
            snprintf(device_id, (size_t)dn, "%d", d->valueint);
        res = token[0] ? POLL_OK : POLL_ERROR;
    } else if (st >= 400 && st < 500) {
        char d[128];
        romm_error_detail(j, d, sizeof d);
        if (strstr(d, "authorization_pending")) res = POLL_PENDING;
        else if (strstr(d, "slow_down") || st == 429) res = POLL_SLOW_DOWN;
        else if (strstr(d, "access_denied")) res = POLL_DENIED;
        else if (strstr(d, "expired")) res = POLL_EXPIRED;
    }
    cJSON_Delete(j);
    return res;
}

int romm_pair_exchange(const char *base, const char *code, char *token, int tn) {
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "code", code);
    long st = 0;
    cJSON *j = romm_call_raw(base, NULL, "POST", "/api/client-tokens/exchange", body, &st);
    cJSON_Delete(body);
    int rc = -1;
    if (st == 200 && j) {
        str_copy(token, (size_t)tn, jget_str(j, "raw_token", ""));
        rc = token[0] ? 0 : -1;
    }
    cJSON_Delete(j);
    return rc;
}

void romm_update_device_name(void) {
    char name[64], id[64], path[128];
    config_lock();
    int same = !strcmp(g_cfg.device_name, g_cfg.romm_device_name);
    str_copy(name, sizeof name, g_cfg.device_name);
    str_copy(id, sizeof id, g_cfg.device_id);
    config_unlock();
    if (same || !name[0] || !id[0]) return;
    char *q = http_escape(id);
    snprintf(path, sizeof path, "/api/devices/%s", q);
    free(q);
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "name", name);
    long st = 0;
    cJSON_Delete(romm_call("PUT", path, body, &st));
    cJSON_Delete(body);
    /* No such device or no renaming on this RomM: nothing to retry. */
    if (st != 200 && st != 404 && st != 405) {
        if (st) LOGW("could not rename the device on RomM (HTTP %ld)", st);
        return;
    }
    if (st == 200) LOGI("device is called \"%s\" on RomM now", name);
    config_lock();
    str_copy(g_cfg.romm_device_name, sizeof g_cfg.romm_device_name, name);
    config_save();
    config_unlock();
}

void romm_user_id(const cJSON *j, const char *key, char *out, size_t n) {
    double id = jget_num(j, key, 0);
    if (id > 0) snprintf(out, n, "%.0f", id);
    else if (n) out[0] = 0;
}

int romm_check_user(void) {
    char id[sizeof g_cfg.user_id];
    config_lock();
    const int known = g_cfg.user_id[0] != 0, several = g_cfg.multi_user;
    config_unlock();
    if (known && !several) return 0;
    long st = 0;
    cJSON *me = romm_call("GET", "/api/users/me", NULL, &st);
    romm_user_id(me, "id", id, sizeof id);
    cJSON_Delete(me);
    if (st != 200 || !id[0]) return several ? -2 : 0;
    config_lock();
    if (known) {
        const int same = !strcmp(g_cfg.user_id, id);
        config_unlock();
        if (!same) LOGE("the token here is RomM user %s's, not this account's", id);
        return same ? 0 : -1;
    }
    str_copy(g_cfg.user_id, sizeof g_cfg.user_id, id);
    config_save();
    config_unlock();
    return 0;
}

int romm_register_device(const char *base, const char *token, char *device_id, int dn) {
    char auth[300], ip[64] = "";
    snprintf(auth, sizeof auth, "Bearer %s", token);
    plat_local_ip(ip, sizeof ip);
    cJSON *body = cJSON_CreateObject();
    config_lock();
    cJSON_AddStringToObject(body, "name", g_cfg.device_name);
    config_unlock();
    cJSON_AddStringToObject(body, "platform", plat_info()->console);
    cJSON_AddStringToObject(body, "client", plat_info()->client);
    cJSON_AddStringToObject(body, "client_version", APP_VERSION);
    if (ip[0]) cJSON_AddStringToObject(body, "ip_address", ip);
    cJSON_AddStringToObject(body, "sync_mode", "api");
    cJSON_AddBoolToObject(body, "allow_existing", 1);
    long st = 0;
    cJSON *j = romm_call_raw(base, auth, "POST", "/api/devices", body, &st);
    cJSON_Delete(body);
    int rc = -1;
    const cJSON *d = cJSON_GetObjectItemCaseSensitive(j, "device_id");
    if (!d) d = cJSON_GetObjectItemCaseSensitive(j, "id");
    if ((st == 200 || st == 201) && d) {
        if (cJSON_IsString(d))
            str_copy(device_id, (size_t)dn, d->valuestring);
        else
            snprintf(device_id, (size_t)dn, "%d", d->valueint);
        rc = 0;
    }
    cJSON_Delete(j);
    return rc;
}

/* A transfer cut off halfway (RomM restarted, paused, the Wi-Fi dropped)
 * picks up where it stopped, for as long as each go gets further. One that
 * gets nothing more ends it: RomM is away, and the download waits for it. */
#define DOWNLOAD_TRIES 5

int romm_download(const char *path, const char *dest, http_progress_fn cb, void *ud,
                  http_resp *resp) {
    char base[512], auth[300], url[2048], part[PATH_MAX_LEN];
    current_auth(base, sizeof base, auth, sizeof auth);
    snprintf(url, sizeof url, "%s%s", base, path);
    snprintf(part, sizeof part, "%s.part", dest);
    int rc = -1;
    for (int go = 1; go <= DOWNLOAD_TRIES; go++) {
        const int64_t before = file_size(part);
        rc = http_download(url, auth, dest, 1, cb, ud, resp);
        if (rc != 0 && resp->status == 404)
            /* RomM still lists it, its disk doesn't have it: renamed or moved since its last scan. */
            snprintf(resp->error, sizeof resp->error,
                     "RomM lists this game, but %.120s is missing from its server. If it was moved or renamed, "
                     "rescan the platform in RomM",
                     path_basename(dest));
        if (rc == 0 || resp->status || resp->no_answer || resp->aborted) break;
        const int64_t after = file_size(part);
        if (after <= (before > 0 ? before : 0)) break;
        LOGI("download of %s cut off at %lld bytes (%s): carrying on", path_basename(dest), (long long)after,
             resp->error);
        sleep(2);
    }
    return rc;
}

cJSON *romm_upload(const char *method, const char *path, const char *field, const char *file,
                   const char *upload_name, long *status) {
    char base[512], auth[300], url[2048];
    current_auth(base, sizeof base, auth, sizeof auth);
    snprintf(url, sizeof url, "%s%s", base, path);
    http_resp r;
    int rc = http_upload_file(method, url, auth, field, file, upload_name, &r);
    if (status) *status = rc == 0 ? r.status : 0;
    cJSON *j = (rc == 0 && r.body) ? cJSON_Parse(r.body) : NULL;
    if (rc == 0 && r.status >= 400) {
        char d[256];
        romm_error_detail(j, d, sizeof d);
        LOGW("%s %s -> %ld %s", method, path, r.status, d);
    }
    http_resp_free(&r);
    return j;
}
