#include "favorites.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "library.h"
#include "platform.h"
#include "romm.h"
#include "state.h"
#include "util.h"

/* One change at a time: two hearts pressed in a row would each make the
 * collection when there isn't one yet. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static const char *const DROP[] = {"path_covers_small", "path_covers_large", NULL};

static void why(long st, int writing, char *err, int en) {
    if (st == 403)
        snprintf(err, (size_t)en, "This pairing can't %s favorites yet. Pair again in Settings, Server connection", writing ? "change" : "read");
    else if (!romm_trouble(err, en))
        snprintf(err, (size_t)en, "RomM couldn't %s your favorites (HTTP %ld)", writing ? "change" : "load", st);
}

/* The favorite collection of whoever this is paired as, detached from
 * RomM's list. NULL with status 200 when they have none. */
static cJSON *find(long *status) {
    char me[sizeof g_cfg.username];
    config_lock();
    str_copy(me, sizeof me, g_cfg.username);
    config_unlock();
    cJSON *list = romm_get_lean("/api/collections", DROP, status), *c, *mine = NULL, *named = NULL;
    if (*status == 200 && !cJSON_IsArray(list)) *status = 0; /* cut short, or not RomM at all */
    if (*status != 200) {
        cJSON_Delete(list);
        return NULL;
    }
    cJSON_ArrayForEach(c, list) {
        const char *owner = jget_str(c, "owner_username", "");
        if (me[0] && owner[0] && strcmp(owner, me) != 0) continue; /* RomM lists other people's public ones too */
        const char *name = jget_str(c, "name", "");
        if (!mine && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(c, "is_favorite"))) mine = c;
        /* One by that name that isn't marked: RomM won't make a second one, so it's this one. */
        if (!named && (str_ieq(name, "Favourites") || str_ieq(name, "Favorites"))) named = c;
    }
    if (!mine) mine = named;
    if (mine) cJSON_DetachItemViaPointer(list, mine);
    cJSON_Delete(list);
    return mine;
}

cJSON *favorites_list(long *status, char *err, int en) {
    cJSON *c = find(status);
    if (*status != 200) {
        why(*status, 0, err, en);
        return NULL;
    }
    cJSON *out = cJSON_CreateObject();
    char id[32] = "";
    if (c) snprintf(id, sizeof id, "%d", (int)jget_num(c, "id", 0));
    cJSON_AddStringToObject(out, "collection", id);
    cJSON *ids = c ? cJSON_DetachItemFromObjectCaseSensitive(c, "rom_ids") : NULL;
    if (!cJSON_IsArray(ids)) {
        cJSON_Delete(ids);
        ids = cJSON_CreateArray();
    }
    cJSON_AddItemToObject(out, "ids", ids);
    cJSON_Delete(c);
    return out;
}

int favorites_set(int rom_id, int on, long *status, char *err, int en) {
    int rc = -1;
    pthread_mutex_lock(&g_lock);
    cJSON *c = find(status);
    if (*status != 200) {
        why(*status, 0, err, en);
        goto out;
    }
    if (!c && !on) {
        rc = 0;
        goto out;
    }
    if (!c) { /* the name RomM's own heart gives it */
        c = romm_post_form("/api/collections?is_favorite=true", "name=Favourites&description=", status);
        if ((*status != 200 && *status != 201) || jget_num(c, "id", 0) <= 0) {
            why(*status, 1, err, en);
            goto out;
        }
    }
    char path[96];
    snprintf(path, sizeof path, "/api/collections/%d/roms", (int)jget_num(c, "id", 0));
    cJSON *body = cJSON_CreateObject();
    cJSON_AddItemToArray(cJSON_AddArrayToObject(body, "rom_ids"), cJSON_CreateNumber(rom_id));
    cJSON_Delete(romm_call(on ? "POST" : "DELETE", path, body, status));
    cJSON_Delete(body);
    if (*status < 200 || *status >= 300) {
        why(*status, 1, err, en);
        goto out;
    }
    library_pages_forget();
    LOGI("rom %d is %s", rom_id, on ? "a favorite now" : "no longer a favorite");
    rc = 0;
out:
    pthread_mutex_unlock(&g_lock);
    cJSON_Delete(c);
    return rc;
}
