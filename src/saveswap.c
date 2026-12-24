#include "saveswap.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "platform.h"
#include "util.h"

int (*saveswap_test_step)(void);
static int step_fails(void) { return saveswap_test_step && saveswap_test_step(); }

static void users_path(char *out, size_t n, const char *rest) {
    char dir[PATH_MAX_LEN];
    path_join(dir, sizeof dir, plat_data_dir(), "users");
    path_join(out, n, dir, rest);
}
static void journal_path(char *out, size_t n) { users_path(out, n, "swap.json"); }
/* What an account has put away, as it was listed: a folder goes back whole. */
static void items_path(char *out, size_t n, const char *account) {
    char rest[64];
    snprintf(rest, sizeof rest, "%s/items.json", account);
    users_path(out, n, rest);
}
/* 0, or -1 for a path too long to keep. */
int saveswap_away(char *out, size_t n, const char *account, const char *path) {
    char dir[PATH_MAX_LEN], rest[64];
    snprintf(rest, sizeof rest, "%s/saves", account);
    users_path(dir, sizeof dir, rest);
    return (size_t)snprintf(out, n, "%s%s", dir, path) < n ? 0 : -1;
}

static const char *str_of(const cJSON *j, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}

static int there(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static int copy_tree(const char *from, const char *to) {
    struct stat st;
    if (stat(from, &st)) return -1;
    if (S_ISDIR(st.st_mode)) {
        if (mkdir_p(to)) return -1;
        DIR *d = opendir(from);
        if (!d) return -1;
        struct dirent *de;
        int rc = 0;
        while (!rc && (de = readdir(d))) {
            char a[PATH_MAX_LEN], b[PATH_MAX_LEN];
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            path_join(a, sizeof a, from, de->d_name);
            path_join(b, sizeof b, to, de->d_name);
            rc = copy_tree(a, b);
        }
        closedir(d);
        if (rc) return -1;
    } else if (copy_file(from, to)) {
        return -1;
    }
    /* Still its emulator's own, or it couldn't write to it. */
    if (chown(to, st.st_uid, st.st_gid)) LOGD("%s isn't its emulator's: %s", to, strerror(errno));
    chmod(to, st.st_mode & 07777);
    /* The time says which of two saves is newer. */
    const struct timeval t[2] = {{st.st_atim.tv_sec, st.st_atim.tv_nsec / 1000}, {st.st_mtim.tv_sec, st.st_mtim.tv_nsec / 1000}};
    utimes(to, t); /* the PS4's SDK has no utimensat */
    return 0;
}

/* Names of ours beside a save, while it's copied to another drive. */
static int part_path(char *out, size_t n, const char *path) {
    return (size_t)snprintf(out, n, "%s.swap-part", path) < n ? 0 : -1;
}
static int gone_path(char *out, size_t n, const char *path) {
    return (size_t)snprintf(out, n, "%s.swap-gone", path) < n ? 0 : -1;
}

/* A folder only its emulator may write to (PPSSPP's PSP saves) can't change
 * place either: it's opened to everyone like the ones around it (util.h). */
static int rename_in(const char *from, const char *to) {
    if (rename_over(from, to) == 0) return 0;
    if (errno != EACCES && errno != EPERM) return -1;
    dir_share(from);
    return rename(from, to);
}

/* Moves a file or folder to where nothing is. In one go on one drive; to
 * another, a whole copy appears under its name before the original goes. */
static int move_to(const char *from, const char *to) {
    if (step_fails()) return -1;
    if (there(to)) return -1;
    mkdir_parent(to);
    if (rename_in(from, to) == 0) return 0;
    if (errno != EXDEV) {
        LOGE("can't move %s to %s: %s", from, to, strerror(errno));
        return -1;
    }
    char part[PATH_MAX_LEN];
    if (part_path(part, sizeof part, to)) return -1;
    remove_tree(part); /* half a copy of ours */
    if (step_fails() || copy_tree(from, part) || step_fails() || rename_in(part, to)) {
        LOGE("can't copy %s to %s: %s", from, to, strerror(errno));
        remove_tree(part);
        return -1;
    }
    /* The original goes under another name first: a folder half deleted must
     * never pass for the save. */
    char gone[PATH_MAX_LEN];
    gone_path(gone, sizeof gone, from);
    remove_tree(gone);
    if (step_fails() || rename_in(from, gone)) return -1; /* both whole: undo() takes either */
    if (step_fails()) return -1;
    remove_tree(gone);
    return 0;
}

/* What a cut left of an original already copied. */
static void sweep(const char *account, const cJSON *list) {
    const cJSON *e;
    char a[PATH_MAX_LEN], x[PATH_MAX_LEN];
    cJSON_ArrayForEach(e, list) {
        const char *ends[] = {e->valuestring, a};
        if (saveswap_away(a, sizeof a, account, e->valuestring)) continue;
        for (int i = 0; i < 2; i++) {
            gone_path(x, sizeof x, ends[i]);
            if (there(x)) remove_tree(x);
            part_path(x, sizeof x, ends[i]);
            if (there(x)) remove_tree(x);
        }
    }
}
static void sweep_all(const cJSON *j) {
    sweep(str_of(j, "from"), cJSON_GetObjectItemCaseSensitive(j, "out"));
    sweep(str_of(j, "to"), cJSON_GetObjectItemCaseSensitive(j, "in"));
}

/* Something no list knows, where a save has to go. */
static int set_aside(const char *path) {
    char rest[80], dir[PATH_MAX_LEN], to[PATH_MAX_LEN];
    int k = 0;
    do { /* a folder of its own, whatever was kept before in the same second */
        snprintf(rest, sizeof rest, "kept/%lld-%d", (long long)time(NULL), k);
        users_path(dir, sizeof dir, rest);
    } while (there(dir) && ++k < 10000);
    if ((size_t)snprintf(to, sizeof to, "%s%s", dir, path) >= sizeof to) return -1;
    LOGW("%s was in the way of a save: kept in %s", path, to);
    return move_to(path, to);
}

static cJSON *read_json(const char *path) {
    char *txt = read_file(path, NULL);
    cJSON *j = txt ? cJSON_Parse(txt) : NULL;
    free(txt);
    return j;
}

static int write_json(const char *path, const cJSON *j) {
    if (step_fails()) return -1;
    char *txt = cJSON_PrintUnformatted(j);
    const int rc = txt ? write_file_atomic(path, txt, strlen(txt)) : -1;
    free(txt);
    return rc;
}

/* One item to one of its two places. It's at exactly one of them, but for a
 * copy between drives cut short after the copy was whole: then both are. */
static int put(const char *account, const char *path, int away) {
    char a[PATH_MAX_LEN];
    if (saveswap_away(a, sizeof a, account, path)) return -1;
    const char *from = away ? path : a, *to = away ? a : path;
    if (!there(from)) return 0; /* already there, or gone before we came */
    LOGD("swap: %s's %s %s", account, path, away ? "away" : "back");
    return move_to(from, to);
}

/* What the one who just left had in place, and the one who came didn't get
 * back at the same path: none of it may be there at the first sync after.
 * On the PS5 a save the swap had put away was back in its folder a second
 * later, holding the old account's data, and the sync shared it around and
 * sent it to the new one's RomM. Whatever puts it back, it doesn't get past
 * saveswap_audit(). */
static pthread_mutex_t g_watch_lock = PTHREAD_MUTEX_INITIALIZER;
static cJSON *g_watch;
static char g_watch_from[64];

static void watch_set(const char *from, const cJSON *out, const cJSON *in) {
    cJSON *w = cJSON_CreateArray();
    const cJSON *e, *f;
    cJSON_ArrayForEach(e, out) {
        int back = 0;
        cJSON_ArrayForEach(f, in) back |= !strcmp(e->valuestring, f->valuestring);
        if (!back) cJSON_AddItemToArray(w, cJSON_CreateString(e->valuestring));
    }
    pthread_mutex_lock(&g_watch_lock);
    cJSON_Delete(g_watch);
    g_watch = w;
    str_copy(g_watch_from, sizeof g_watch_from, from);
    pthread_mutex_unlock(&g_watch_lock);
}

int saveswap_audit(void) {
    pthread_mutex_lock(&g_watch_lock);
    cJSON *w = g_watch;
    char from[64];
    str_copy(from, sizeof from, g_watch_from);
    g_watch = NULL;
    pthread_mutex_unlock(&g_watch_lock);
    int found = 0;
    const cJSON *e;
    char a[PATH_MAX_LEN];
    cJSON_ArrayForEach(e, w) {
        /* Theirs is put away, and something's at its place anyway. */
        if (saveswap_away(a, sizeof a, from, e->valuestring) || !there(a) || !there(e->valuestring)) continue;
        LOGE("%s was back in place after %s left: set aside, it doesn't sync", e->valuestring, from);
        set_aside(e->valuestring);
        found++;
    }
    cJSON_Delete(w);
    return found;
}

/* Everything back as it was before the swap. */
static int undo(cJSON *j) {
    const char *from = str_of(j, "from"), *to = str_of(j, "to");
    const cJSON *e;
    int rc = 0;
    char a[PATH_MAX_LEN], p[PATH_MAX_LEN];
    /* to's saves, put away again. They only came out once all of from's were in. */
    if (!strcmp(str_of(j, "phase"), "in")) {
        cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(j, "in")) {
            if (saveswap_away(a, sizeof a, to, e->valuestring)) continue;
            if (there(a)) {
                if (!there(e->valuestring)) continue; /* it never left */
                /* Both: a copy between drives cut short, each whole. The one
                 * put away is set aside (its own drive, one move), and the
                 * other takes its place. */
                if (set_aside(a)) {
                    rc = -1;
                    continue;
                }
            }
            if (put(to, e->valuestring, 1)) rc = -1;
        }
    }
    if (rc) return -1; /* they'd be in from's way */
    /* Said before from's come back to the same names: cut short after this,
     * what's there is from's own. */
    journal_path(p, sizeof p);
    if (!strcmp(str_of(j, "phase"), "in")) {
        cJSON_ReplaceItemInObjectCaseSensitive(j, "phase", cJSON_CreateString("out"));
        if (write_json(p, j)) {
            cJSON_ReplaceItemInObjectCaseSensitive(j, "phase", cJSON_CreateString("in"));
            return -1;
        }
    }
    cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(j, "out")) {
        if (saveswap_away(a, sizeof a, from, e->valuestring) || !there(a)) continue;
        /* Both: a copy between drives cut short, each whole. The one in the
         * emulator's folder stays. */
        if (there(e->valuestring) ? set_aside(a) : put(from, e->valuestring, 0)) rc = -1;
    }
    if (rc) return -1;
    sweep_all(j);
    items_path(p, sizeof p, from);
    unlink(p);
    journal_path(p, sizeof p);
    return unlink(p) && errno != ENOENT ? -1 : 0;
}

void saveswap_here(char *out, size_t n) {
    char p[PATH_MAX_LEN];
    users_path(p, sizeof p, "here");
    char *t = read_file(p, NULL);
    str_copy(out, n, t ? t : "");
    free(t);
}

int saveswap_has(const char *account, const char *path) {
    char a[PATH_MAX_LEN];
    return !saveswap_away(a, sizeof a, account, path) && there(a);
}

int saveswap_left(const char *account) {
    char p[PATH_MAX_LEN];
    items_path(p, sizeof p, account);
    return file_exists(p);
}

void saveswap_forget(const char *account) {
    char p[PATH_MAX_LEN];
    if (!account[0] || strspn(account, "0123456789abcdefABCDEF") != strlen(account)) return; /* a folder of ours, never "kept" or ".." */
    users_path(p, sizeof p, account);
    remove_tree(p);
}

int saveswap_set_here(const char *account) {
    char p[PATH_MAX_LEN];
    users_path(p, sizeof p, "here");
    return write_file_atomic(p, account, strlen(account));
}

/* The config names to: its saves are out, and its list has nothing left. */
static int finish(const cJSON *j) {
    char p[PATH_MAX_LEN];
    if (saveswap_set_here(str_of(j, "to"))) return -1; /* the journal stays, and it's tried again */
    sweep_all(j);
    items_path(p, sizeof p, str_of(j, "to"));
    unlink(p);
    journal_path(p, sizeof p);
    return unlink(p) && errno != ENOENT ? -1 : 0;
}

int saveswap_pending(void) {
    char p[PATH_MAX_LEN];
    journal_path(p, sizeof p);
    return file_exists(p);
}

int saveswap_recover(const char *active) {
    char p[PATH_MAX_LEN];
    if (!saveswap_pending()) return 0;
    journal_path(p, sizeof p);
    cJSON *j = read_json(p);
    if (!j) {
        LOGE("%s can't be read: saves stay where they are", p);
        return -1;
    }
    const int done = !strcmp(str_of(j, "to"), active);
    const int rc = done ? finish(j) : undo(j);
    LOGI("a change of user cut short: %s", rc ? "not settled yet" : done ? "it had finished" : "everything is back");
    cJSON_Delete(j);
    return rc;
}

int saveswap_run(const char *from, const char *to, char *const *paths, int n, int (*commit)(void *), void *ctx) {
    char p[PATH_MAX_LEN], a[PATH_MAX_LEN];
    if (!from[0] || !to[0] || !strcmp(from, to) || saveswap_pending()) return -1;
    char here[64];
    saveswap_here(here, sizeof here);
    if (here[0] && strcmp(here, from) != 0) {
        LOGE("no change of user: the saves in place are %s's, not %s's", here, from);
        return -1;
    }
    items_path(p, sizeof p, to);
    cJSON *j = cJSON_CreateObject(), *out = cJSON_AddArrayToObject(j, "out"), *e;
    cJSON *in = file_exists(p) ? read_json(p) : cJSON_CreateArray();
    if (!out || !cJSON_IsArray(in)) { /* to's list can't be read: better not to start */
        LOGE("no change of user: %s can't be read", p);
        cJSON_Delete(in);
        cJSON_Delete(j);
        return -1;
    }
    cJSON_AddStringToObject(j, "from", from);
    cJSON_AddStringToObject(j, "to", to);
    cJSON_AddStringToObject(j, "phase", "out");
    cJSON_AddItemToObject(j, "in", in);
    int rc = 0;
    for (int i = 0; i < n && !rc; i++) {
        if (!there(paths[i])) continue;
        if (saveswap_away(a, sizeof a, from, paths[i])) rc = -1;
        /* Left from no swap we know of. */
        else if (there(a) && set_aside(a)) rc = -1;
        else cJSON_AddItemToArray(out, cJSON_CreateString(paths[i]));
    }
    char ip[PATH_MAX_LEN], jp[PATH_MAX_LEN];
    items_path(ip, sizeof ip, from);
    journal_path(jp, sizeof jp);
    /* The journal first: from here a cut is undone. */
    if (rc || write_json(jp, j)) {
        unlink(jp);
        cJSON_Delete(j);
        return -1;
    }
    rc = write_json(ip, out);
    cJSON_ArrayForEach(e, out) {
        if (rc) break;
        rc = put(from, e->valuestring, 1);
    }
    /* Where to's go and something still is, no list knew it. */
    cJSON_ArrayForEach(e, in) {
        if (rc) break;
        if (saveswap_away(a, sizeof a, to, e->valuestring) || !there(a)) continue;
        if (there(e->valuestring)) rc = set_aside(e->valuestring);
    }
    if (!rc) {
        cJSON_ReplaceItemInObjectCaseSensitive(j, "phase", cJSON_CreateString("in"));
        rc = write_json(jp, j);
        /* Not written: the disk still says "out", and none has come out. */
        if (rc) cJSON_ReplaceItemInObjectCaseSensitive(j, "phase", cJSON_CreateString("out"));
    }
    cJSON_ArrayForEach(e, in) {
        if (rc) break;
        rc = put(to, e->valuestring, 0);
    }
    if (!rc) rc = step_fails() ? -1 : commit(ctx);
    if (!rc) {
        watch_set(from, out, in);
        finish(j); /* if it can't tidy, saveswap_recover() does */
        LOGI("saves changed hands: %d away, %d back", cJSON_GetArraySize(out), cJSON_GetArraySize(in));
    } else {
        rc = undo(j) ? -2 : -1;
        LOGE("saves didn't change hands: %s", rc == -1 ? "everything is as it was" : "not everything went back yet");
    }
    cJSON_Delete(j);
    return rc;
}
