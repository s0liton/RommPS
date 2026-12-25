/* See notes.h. */
#include "notes.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "config.h"
#include "http.h"
#include "state.h"
#include "platform.h"
#include "util.h"

/* docs/releases/v<version>.md, or "" for a build that isn't a release. */
#ifndef RELEASE_NOTES_H
#define RELEASE_NOTES_H "release_notes.h"
#endif
#include RELEASE_NOTES_H

#ifndef RELEASES_URL /* the latest one's, as in update.c */
#define RELEASES_URL "https://api.github.com/repos/s0liton/RommPS/releases/latest"
#endif
#define ASK_AGAIN_SEC (60 * 60)
#define MAX_RELEASES 30

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static cJSON *g_releases; /* [{version, date, notes}], newest first */
static time_t g_asked_at;
static int g_loading, g_fresh;
static char g_error[160];

static void data_file(char *out, size_t n, const char *name) { path_join(out, n, plat_data_dir(), name); }

/* This version's notes: ours, or the ones a test hands us. */
static char *own_notes(void) {
    const char *f = getenv("ROMM_SYNC_NOTES_FILE");
    char *txt = f && *f ? read_file(f, NULL) : NULL;
    return txt ? txt : strdup(RELEASE_NOTES);
}

void notes_init(void) {
    char p[PATH_MAX_LEN], *own = own_notes();
    data_file(p, sizeof p, "notes-seen");
    char *seen = read_file(p, NULL);
    if (seen) seen[strcspn(seen, "\r\n")] = 0;
    /* Before 1.5.0 nobody wrote that down: a console that's already paired
     * had an older version. A new one starts with setup, not with news. */
    const int older = seen ? version_valid(seen) && version_valid(APP_VERSION) && version_cmp(APP_VERSION, seen) > 0 : config_is_paired();
    pthread_mutex_lock(&g_lock);
    g_fresh = older && own && own[0];
    pthread_mutex_unlock(&g_lock);
    if (!older && !seen) notes_seen();
    free(seen);
    free(own);
    data_file(p, sizeof p, "notes.json");
    char *txt = read_file(p, NULL);
    cJSON *j = txt ? cJSON_Parse(txt) : NULL;
    free(txt);
    pthread_mutex_lock(&g_lock);
    if (cJSON_IsArray(j)) g_releases = j;
    else cJSON_Delete(j);
    pthread_mutex_unlock(&g_lock);
}

int notes_fresh(void) {
    pthread_mutex_lock(&g_lock);
    const int f = g_fresh;
    pthread_mutex_unlock(&g_lock);
    return f;
}

void notes_seen(void) {
    char p[PATH_MAX_LEN];
    data_file(p, sizeof p, "notes-seen");
    pthread_mutex_lock(&g_lock);
    g_fresh = 0;
    pthread_mutex_unlock(&g_lock);
    write_file_atomic(p, APP_VERSION "\n", strlen(APP_VERSION) + 1);
}

/* The list's address is the latest release's, without its last part. */
static void list_url(char *out, size_t n) {
    const char *u = getenv("ROMM_SYNC_NOTES_URL");
    if (u && *u) {
        str_copy(out, n, u);
        return;
    }
    static const char LATEST[] = "/latest";
    const size_t l = sizeof RELEASES_URL - sizeof LATEST;
    snprintf(out, n, "%.*s?per_page=%d", (int)l, RELEASES_URL, MAX_RELEASES);
}

static void *ask_thread(void *arg) {
    (void)arg;
    char url[512], err[160] = "";
    http_resp r = {0};
    cJSON *in = NULL, *out = NULL;
    list_url(url, sizeof url);
    if (http_get_verified(url, &r) != 0) snprintf(err, sizeof err, "Can't reach GitHub");
    else if (r.status != 200) snprintf(err, sizeof err, "GitHub answered with HTTP %ld", r.status);
    else if (!cJSON_IsArray(in = cJSON_Parse(r.body))) snprintf(err, sizeof err, "GitHub sent something else than its releases");
    http_resp_free(&r);
    if (!err[0]) {
        const cJSON *e;
        out = cJSON_CreateArray();
        cJSON_ArrayForEach(e, in) {
            const char *tag = jget_str(e, "tag_name", ""), *v = tag[0] == 'v' ? tag + 1 : tag;
            if (!version_valid(v) || cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(e, "prerelease")) ||
                cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(e, "draft"))) continue;
            char date[11];
            str_copy(date, sizeof date, jget_str(e, "published_at", ""));
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "version", v);
            cJSON_AddStringToObject(o, "date", date);
            cJSON_AddStringToObject(o, "notes", jget_str(e, "body", ""));
            /* GitHub sorts by date, and a fix for an old version is no news. */
            int at = 0;
            const cJSON *x;
            cJSON_ArrayForEach(x, out) {
                if (version_cmp(v, jget_str(x, "version", "")) > 0) break;
                at++;
            }
            if (at < cJSON_GetArraySize(out)) cJSON_InsertItemInArray(out, at, o);
            else cJSON_AddItemToArray(out, o);
        }
        char p[PATH_MAX_LEN], *txt = cJSON_PrintUnformatted(out);
        data_file(p, sizeof p, "notes.json");
        if (txt) write_file_atomic(p, txt, strlen(txt));
        free(txt);
    } else {
        LOGW("release notes: %s", err);
    }
    cJSON_Delete(in);
    pthread_mutex_lock(&g_lock);
    if (out) {
        cJSON_Delete(g_releases);
        g_releases = out;
    }
    str_copy(g_error, sizeof g_error, err);
    g_loading = 0;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

cJSON *notes_status(void) {
    const time_t now = time(NULL);
    char *own = own_notes();
    pthread_mutex_lock(&g_lock);
    /* What failed is asked again with the next look, a minute apart. */
    const int ask = !g_loading && (now - g_asked_at >= ASK_AGAIN_SEC || now < g_asked_at || (g_error[0] && now - g_asked_at >= 60));
    if (ask) {
        g_loading = 1;
        g_asked_at = now;
    }
    pthread_mutex_unlock(&g_lock);
    if (ask && thread_start(ask_thread, NULL) != 0) {
        pthread_mutex_lock(&g_lock);
        g_loading = 0;
        pthread_mutex_unlock(&g_lock);
    }
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "current", APP_VERSION);
    pthread_mutex_lock(&g_lock);
    cJSON_AddBoolToObject(j, "fresh", g_fresh);
    cJSON_AddBoolToObject(j, "loading", g_loading);
    cJSON_AddStringToObject(j, "error", g_error);
    cJSON *list = g_releases ? cJSON_Duplicate(g_releases, 1) : cJSON_CreateArray();
    pthread_mutex_unlock(&g_lock);
    /* This version's own, when GitHub hasn't told us (or can't). */
    int at = 0, have = 0;
    const cJSON *x;
    cJSON_ArrayForEach(x, list) {
        const int c = version_cmp(jget_str(x, "version", ""), APP_VERSION);
        have |= c == 0;
        at += c > 0;
    }
    if (!have && own && own[0]) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "version", APP_VERSION);
        cJSON_AddStringToObject(o, "date", "");
        cJSON_AddStringToObject(o, "notes", own);
        if (at < cJSON_GetArraySize(list)) cJSON_InsertItemInArray(list, at, o);
        else cJSON_AddItemToArray(list, o);
    }
    cJSON_AddItemToObject(j, "releases", list);
    free(own);
    return j;
}
