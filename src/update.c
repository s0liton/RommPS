/* Updates from GitHub releases. The UI checks and installs when the user asks,
 * or it all happens by itself, for those who chose that in Settings, while
 * nothing is being played.
 *
 * On the PS5 and the Steam Deck (plat_info()->self_update off) the payload
 * comes with the app, so it's the app that's replaced (appswap.h): RommPS's
 * folder, or RommDeck's AppImage. The homebrew stores read the version in the
 * app's own folder, so they see it's up to date and leave it be. An app that
 * can't be replaced from here, or a release without a signed manifest for it,
 * is left to them.
 *
 * A release carries a payload, manifest and signature for each console, named in
 * plat_info(): romm-sync.elf, manifest.json and manifest.sig for the PS5,
 * romm-sync-ps4.elf, manifest-ps4.json and manifest-ps4.sig for the PS4
 * (RommDeck's releases the same for the Deck, and again with -aarch64). The
 * manifest is {version, file, size, sha512} and the signature is Ed25519 by one
 * of the keys in update_keys.h. The payload is only installed if all of that
 * checks out, including the manifest naming this console's payload.
 * tools/release-sign.c makes the manifest and signature in CI.
 *
 * ROMM_SYNC_UPDATE_URL points the check somewhere else, for tests. */
#include "update.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "appswap.h"
#include "autostart.h"
#include "config.h"
#include "http.h"
#include "launch.h"
#include "library.h"
#include "monocypher-ed25519.h"
#include "platform.h"
#include "state.h"
#include "sync.h"
#include "update_keys.h"
#include "util.h"

/* GitHub's latest release is never a pre-release, so the dev builds
 * (.github/workflows/dev.yml) don't reach anyone through here. */
#ifndef RELEASES_URL /* overridable for test builds */
#define RELEASES_URL "https://api.github.com/repos/s0liton/RommPS/releases/latest"
#endif
#define CHECK_EVERY_SEC (24 * 60 * 60)
/* A failed daily check (no network yet after boot, say) is retried sooner. */
#define RETRY_AFTER_SEC (60 * 60)
/* The new copy stops this one within a few seconds of starting. */
#define RESTART_TIMEOUT_SEC 60

/* U_PENDING: installed, but this console can't restart into it (PS4); it runs
 * from the next jailbreak. */
typedef enum { U_IDLE, U_CHECKING, U_DOWNLOADING, U_WAITING, U_INSTALLING, U_RESTARTING, U_ERROR, U_PENDING } ustate;
static const char *const STATE_NAMES[] = {"idle", "checking", "downloading", "waiting", "installing", "restarting", "error", "pending"};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static ustate g_state;
static char g_error[256], g_message[128];
static char g_latest[32], g_published[32], g_page_url[512];
static char g_elf_url[512], g_manifest_url[512], g_sig_url[512];
static char g_tried[32]; /* the version that was last installed by itself, or didn't: not again within a day */
static time_t g_tried_at;
static char *g_notes;
static time_t g_checked_at, g_auto_checked_at;
static char g_notified[32], g_pending[32];
static int64_t g_done, g_total;

static const char *release_url(void) {
    const char *u = getenv("ROMM_SYNC_UPDATE_URL");
    return u && *u ? u : RELEASES_URL;
}

/* "1.4.3" is newer than "1.4.3-dev.12", the dev build before it, so a dev
 * build is offered the release that replaces it. One that isn't a version
 * never is. */
static int newer_than(const char *a, const char *b) {
    return version_valid(a) && version_valid(b) && version_cmp(a, b) > 0;
}

/* Whether it's the app that's replaced here, and not the payload alone. */
static int app_route(void) {
    char place[PATH_MAX_LEN];
    return !plat_info()->self_update && plat_info()->app_asset && plat_app_place(place, sizeof place);
}

/* The release file to install, by name. */
static void asset_name(const char *version, char *out, size_t n) {
    const plat_info_t *p = plat_info();
    if (!app_route()) str_copy(out, n, p->payload);
    else if (p->app_asset_end) snprintf(out, n, "%s%s%s", p->app_asset, version, p->app_asset_end);
    else str_copy(out, n, p->app_asset);
}

static int busy(ustate s) { return s != U_IDLE && s != U_ERROR && s != U_PENDING; }

/* Call with g_lock held. */
static void set_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_error, sizeof g_error, fmt, ap);
    va_end(ap);
    g_state = U_ERROR;
    g_message[0] = 0;
    LOGE("update: %s", g_error);
}

static void set_message(ustate st, const char *msg) {
    pthread_mutex_lock(&g_lock);
    g_state = st;
    str_copy(g_message, sizeof g_message, msg);
    pthread_mutex_unlock(&g_lock);
}

static void asset_url(const cJSON *assets, const char *name, char *out, size_t n) {
    const cJSON *a;
    out[0] = 0;
    cJSON_ArrayForEach(a, assets) {
        if (!strcmp(jget_str(a, "name", ""), name)) str_copy(out, n, jget_str(a, "browser_download_url", ""));
    }
}

/* The three below: call with g_lock held. The latest release can be installed from here. */
static int installable(void) {
    return (plat_info()->self_update || app_route()) && g_elf_url[0] && g_manifest_url[0] && g_sig_url[0];
}

static int installs_itself(void) {
    config_lock();
    const int on = g_cfg.update_install;
    config_unlock();
    return on && installable() && (strcmp(g_tried, g_latest) != 0 || time(NULL) - g_tried_at >= CHECK_EVERY_SEC);
}

#define PENDING_APPIMAGE "Installed. It's there the next time RommDeck opens."

/* An AppImage that's in place while the old app is still open. Kept in a file:
 * this service, started again before the app is, would install it all over.
 * The file's size and time say it's still the one that was put there. */
static void pending_line(const char *version, const char *place, char *out, size_t n) {
    snprintf(out, n, "%s\n%s\n%lld %lld\n", version, place, (long long)file_size(place), (long long)file_mtime_ns(place));
}

static void pending_file(char *out, size_t n) { path_join(out, n, plat_data_dir(), "app-pending"); }

static void pending_keep(const char *version, const char *place) {
    char p[PATH_MAX_LEN], line[PATH_MAX_LEN + 128];
    pending_file(p, sizeof p);
    pending_line(version, place, line, sizeof line);
    if (write_file_atomic(p, line, strlen(line)) != 0) LOGW("update: can't write %s", p);
}

static int pending_kept(const char *version) {
    char p[PATH_MAX_LEN], place[PATH_MAX_LEN], line[PATH_MAX_LEN + 128];
    pending_file(p, sizeof p);
    char *txt = read_file(p, NULL);
    if (!txt) return 0;
    int same = 0;
    if (plat_app_place(place, sizeof place) && file_exists(place)) {
        pending_line(version, place, line, sizeof line);
        same = !strcmp(txt, line);
    }
    free(txt);
    return same;
}

static void *check_thread(void *arg) {
    int notify = (int)(long)arg;
    http_resp r = {0};
    cJSON *j = NULL;
    char err[256] = "";
    int none = 0; /* a project before its first release: a fact, not a fault */
    if (http_get_verified(release_url(), &r) != 0) snprintf(err, sizeof err, "can't reach GitHub: %s", r.error);
    else if (r.status == 404) none = snprintf(err, sizeof err, "no releases published yet") > 0;
    else if (r.status != 200) snprintf(err, sizeof err, "GitHub answered with HTTP %ld", r.status);
    else if (!(j = cJSON_Parse(r.body)) || !jget_str(j, "tag_name", "")[0]) snprintf(err, sizeof err, "unexpected reply from GitHub");
    http_resp_free(&r);

    pthread_mutex_lock(&g_lock);
    g_checked_at = time(NULL);
    if (none) {
        str_copy(g_error, sizeof g_error, err);
        g_state = U_ERROR;
        g_message[0] = 0;
        LOGI("update check: %s", err);
    } else if (err[0]) {
        set_error("%s", err);
    } else {
        const cJSON *assets = cJSON_GetObjectItemCaseSensitive(j, "assets");
        const char *tag = jget_str(j, "tag_name", "");
        str_copy(g_latest, sizeof g_latest, tag[0] == 'v' ? tag + 1 : tag);
        str_copy(g_published, sizeof g_published, jget_str(j, "published_at", ""));
        str_copy(g_page_url, sizeof g_page_url, jget_str(j, "html_url", ""));
        char file[96];
        const int app = app_route();
        asset_name(g_latest, file, sizeof file);
        asset_url(assets, file, g_elf_url, sizeof g_elf_url);
        asset_url(assets, app ? plat_info()->app_manifest : plat_info()->manifest, g_manifest_url, sizeof g_manifest_url);
        asset_url(assets, app ? plat_info()->app_manifest_sig : plat_info()->manifest_sig, g_sig_url, sizeof g_sig_url);
        free(g_notes);
        g_notes = strdup(jget_str(j, "body", ""));
        g_state = U_IDLE;
        g_error[0] = g_message[0] = 0;
        int available = newer_than(g_latest, APP_VERSION);
        if (available && app && pending_kept(g_latest)) {
            str_copy(g_pending, sizeof g_pending, g_latest);
            str_copy(g_message, sizeof g_message, PENDING_APPIMAGE);
            g_state = U_PENDING;
            available = 0;
        }
        LOGI("update check: latest release %s, running %s", g_latest, APP_VERSION);
        if (notify && available && strcmp(g_notified, g_latest) != 0) {
            str_copy(g_notified, sizeof g_notified, g_latest);
            if (installs_itself()) ; /* and says so when it does */
            else if (installable()) plat_notify("%s %s is available\nUpdate it from Settings", plat_product(), g_latest);
            else plat_notify("%s %s is available\nUpdate it from %s", plat_product(), g_latest, plat_update_source());
        }
    }
    pthread_mutex_unlock(&g_lock);
    cJSON_Delete(j);
    return NULL;
}

int update_check(int notify) {
    pthread_mutex_lock(&g_lock);
    if (busy(g_state)) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    g_state = U_CHECKING;
    g_message[0] = 0;
    pthread_mutex_unlock(&g_lock);
    if (thread_start(check_thread, (void *)(long)notify) != 0) {
        pthread_mutex_lock(&g_lock);
        set_error("cannot start the update check");
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    return 0;
}

/* Restarting mid-sync or mid-game could miss a save, so an update waits for a
 * quiet moment. By itself, it also waits for the app to be closed: nobody
 * likes the screen going away while they're looking at it. */
static const char *not_now(int by_itself) {
    char title[32] = "";
    const int other = launch_other_open();
    if (sync_game_running() || other == 1 || (by_itself && other < 0)) return "Waiting for the game to close";
    if (launch_busy()) return "Waiting for the game that's starting";
    if (sync_is_running()) return "Waiting for the sync to finish";
    if (library_busy()) return "Waiting for downloads to finish";
    if (by_itself && plat_running_title(title, sizeof title) == 1 && plat_is_app(title)) return "Waiting for the app to close";
    return NULL;
}

static int start_install(int by_itself, char *err, int en);

void update_tick(void) {
    /* Always looks: update_check is a leftover from when "Don't check" was a
     * choice. All that's left to choose is whether it installs by itself. */
    const int on = 1;
    time_t now = time(NULL);
    pthread_mutex_lock(&g_lock);
    time_t every = g_state == U_ERROR ? RETRY_AFTER_SEC : CHECK_EVERY_SEC;
    const int install = on && g_state == U_IDLE && newer_than(g_latest, APP_VERSION) && strcmp(g_pending, g_latest) != 0 &&
                        installs_itself() && !not_now(1);
    if (install) {
        str_copy(g_tried, sizeof g_tried, g_latest);
        g_tried_at = now;
    }
    pthread_mutex_unlock(&g_lock);
    if (install) {
        char err[256] = "";
        if (start_install(1, err, sizeof err) != 0) LOGW("update: %s", err);
        return;
    }
    if (!on || now - g_auto_checked_at < every) return;
    g_auto_checked_at = now;
    update_check(1);
}

/* SHA-512 of a file, read in pieces: RommPS's zip is no small thing to hold in
 * a payload's memory twice. */
static int hash_file(const char *path, char hex[129], int64_t *size) {
    enum { CHUNK = 1 << 18 };
    FILE *f = fopen(path, "rb");
    unsigned char *buf = f ? malloc(CHUNK) : NULL;
    crypto_sha512_ctx ctx;
    uint8_t hash[64];
    size_t got;
    int ok = buf != NULL;
    crypto_sha512_init(&ctx);
    *size = 0;
    while (ok && (got = fread(buf, 1, CHUNK, f)) > 0) {
        crypto_sha512_update(&ctx, buf, got);
        *size += (int64_t)got;
    }
    if (f) {
        if (ferror(f)) ok = 0;
        fclose(f);
    }
    free(buf);
    crypto_sha512_final(&ctx, hash);
    for (int i = 0; i < 64; i++) snprintf(hex + 2 * i, 3, "%02x", hash[i]);
    return ok ? 0 : -1;
}

/* The manifest must carry a valid signature by a trusted key, name the release
 * being installed and the file it's for, and match the download byte for byte. */
static int verify(const http_resp *man, const http_resp *sig, const char *path, const char *file, const char *want,
                  char *err, size_t en) {
    int trusted = 0;
    if (sig->len != 64) {
        snprintf(err, en, "the release signature is missing or malformed");
        return -1;
    }
    for (size_t i = 0; i < sizeof UPDATE_KEYS / sizeof UPDATE_KEYS[0] && !trusted; i++)
        trusted = crypto_ed25519_check((const uint8_t *)sig->body, UPDATE_KEYS[i], (const uint8_t *)man->body, man->len) == 0;
    if (!trusted) {
        snprintf(err, en, "the release signature doesn't match; not installing it");
        return -1;
    }
    cJSON *m = cJSON_ParseWithLength(man->body, man->len);
    int rc = -1;
    int64_t size = 0;
    char hex[129], magic[4] = "";
    FILE *f = fopen(path, "rb");
    if (f) {
        if (fread(magic, 1, 4, f) != 4) magic[0] = 0;
        fclose(f);
    }
    if (!m) snprintf(err, en, "the release manifest is not valid JSON");
    else if (strcmp(jget_str(m, "file", ""), file) != 0) snprintf(err, en, "the manifest is for %s, not %s", jget_str(m, "file", "?"), file);
    else if (strcmp(jget_str(m, "version", ""), want) != 0) snprintf(err, en, "the manifest is for version %s, not %s", jget_str(m, "version", "?"), want);
    else if (!newer_than(want, APP_VERSION)) snprintf(err, en, "%s is not newer than this version", want);
    else if (hash_file(path, hex, &size) != 0) snprintf(err, en, "can't read the download");
    else if (jget_num(m, "size", -1) != (double)size) snprintf(err, en, "the download is incomplete");
    else if (strcmp(jget_str(m, "sha512", ""), hex) != 0) snprintf(err, en, "the download doesn't match the signed checksum");
    else if ((str_ends_with_ci(file, ".elf") || str_ends_with_ci(file, ".AppImage")) && memcmp(magic, "\x7f" "ELF", 4) != 0)
        snprintf(err, en, "the download is not a program");
    else rc = 0;
    cJSON_Delete(m);
    return rc;
}

static int progress_cb(void *ud, int64_t done, int64_t total) {
    (void)ud;
    pthread_mutex_lock(&g_lock);
    g_done = done;
    g_total = total;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* Installed, and only in use after something we can't do ourselves. */
static void set_pending(const char *version, const char *msg) {
    pthread_mutex_lock(&g_lock);
    g_state = U_PENDING;
    str_copy(g_pending, sizeof g_pending, version);
    str_copy(g_message, sizeof g_message, msg);
    pthread_mutex_unlock(&g_lock);
}

static void *install_thread(void *arg) {
    const int by_itself = (int)(long)arg, app = app_route();
    char want[32], url[512], man_url[512], sig_url[512], path[PATH_MAX_LEN], place[PATH_MAX_LEN] = "", file[96], err[256] = "";
    pthread_mutex_lock(&g_lock);
    str_copy(want, sizeof want, g_latest);
    str_copy(url, sizeof url, g_elf_url);
    str_copy(man_url, sizeof man_url, g_manifest_url);
    str_copy(sig_url, sizeof sig_url, g_sig_url);
    pthread_mutex_unlock(&g_lock);
    asset_name(want, file, sizeof file);

    path_join(path, sizeof path, plat_data_dir(), app ? "tmp/update.app" : "tmp/update.elf");
    http_resp man = {0}, sig = {0}, dl = {0};
    unsigned char *elf = NULL;
    size_t elf_len = 0;
    int was_open = 0;
    LOGI("update: downloading %s", want);
    if (http_get_verified(man_url, &man) != 0 || man.status != 200)
        snprintf(err, sizeof err, "can't download the release manifest: %s", man.error);
    else if (http_get_verified(sig_url, &sig) != 0 || sig.status != 200)
        snprintf(err, sizeof err, "can't download the release signature: %s", sig.error);
    else if (http_download_verified(url, path, progress_cb, NULL, &dl) != 0)
        snprintf(err, sizeof err, "can't download %s: %s", file, dl.error);
    else if (verify(&man, &sig, path, file, want, err, sizeof err) == 0)
        LOGI("update: %s verified (%s)", want, file);
    http_resp_free(&man);
    http_resp_free(&sig);
    http_resp_free(&dl);
    if (!err[0] && app && !plat_app_place(place, sizeof place)) snprintf(err, sizeof err, "%s isn't where it was", plat_product());
    const int folder = app && !err[0] && dir_exists(place);
    if (folder) {
        set_message(U_INSTALLING, "Unpacking");
        appswap_unpack(path, want, err, sizeof err);
    }
    if (!err[0] && (!app || folder)) {
        elf = folder ? appswap_service(&elf_len) : (unsigned char *)read_file(path, &elf_len);
        if (!elf) snprintf(err, sizeof err, "can't read the download");
    }
    if (!app || folder || err[0]) unlink(path);
    if (err[0]) goto fail;

    for (const char *why; (why = not_now(by_itself));) {
        set_message(U_WAITING, why);
        sleep(2);
    }

    if (app && !folder) {
        /* The AppImage. The app runs on from the old one until it starts over,
         * and it's what installs the service it brings. */
        set_message(U_INSTALLING, "Installing");
        const int swapped = appswap_file(path, place, err, sizeof err);
        unlink(path);
        if (swapped != 0) goto fail;
        LOGI("update: %s is in %s", want, place);
        if (by_itself) plat_notify("%s %s is installed\nYou'll have it the next time it opens", plat_product(), want);
        pending_keep(want, place);
        set_pending(want, PENDING_APPIMAGE);
        return NULL;
    }
    if (folder) {
        set_message(U_INSTALLING, "Installing. RommPS closes for a moment");
        sleep(2); /* so the app gets to show that */
        was_open = plat_close_app();
        if (appswap_folder(place, want, err, sizeof err) != 0) goto fail;
        LOGI("update: %s is in %s", want, place);
    }

    set_message(U_INSTALLING, "Installing");
    int persisted = autostart_replace(elf, elf_len, err, sizeof err);
    if (persisted < 0) goto fail;

    if (!plat_info()->can_relaunch) {
        if (!persisted) {
            snprintf(err, sizeof err, "%s isn't in %s's payload folder, so there's nowhere to install the update. Set up autostart first.",
                     plat_info()->payload, plat_info()->loader);
            goto fail;
        }
        free(elf);
        LOGI("update: %s installed, starts with the next jailbreak", want);
        plat_notify("%s %s is installed\nIt starts with the next jailbreak", plat_product(), want);
        set_pending(want, "Installed. It starts with the next jailbreak.");
        return NULL;
    }

    set_message(U_RESTARTING, persisted ? "Restarting" : "Restarting (until the next reboot, autostart isn't set up)");
    plat_notify("Updating %s to %s", plat_product(), want);
    sleep(1); /* lets the UI see the restart coming */
    if (was_open) plat_show_app();
    was_open = 0;
    if (plat_launch_elf(elf, elf_len) != 0) {
        snprintf(err, sizeof err, "couldn't start the new version (%s).%s", strerror(errno),
                 persisted ? " It starts with the next reboot." : "");
        goto fail;
    }
    free(elf);
    LOGI("update: started %s, waiting to be replaced", want);
    sleep(RESTART_TIMEOUT_SEC);
    pthread_mutex_lock(&g_lock);
    set_error("the new version didn't start. %s", persisted ? "It starts with the next reboot." : "Send the payload to the console again.");
    pthread_mutex_unlock(&g_lock);
    return NULL;

fail:
    free(elf);
    if (was_open) plat_show_app();
    pthread_mutex_lock(&g_lock);
    set_error("%s", err);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static int start_install(int by_itself, char *err, int en) {
    pthread_mutex_lock(&g_lock);
    int rc = -1;
    if (!plat_info()->self_update && !app_route())
        snprintf(err, (size_t)en, "update %s from %s: it brings the new %s with it", plat_product(), plat_update_source(),
                 plat_info()->product ? "background service" : "RomM Sync");
    else if (busy(g_state)) snprintf(err, (size_t)en, "an update check or install is already running");
    else if (!g_latest[0] || !newer_than(g_latest, APP_VERSION)) snprintf(err, (size_t)en, "no newer version found, check again first");
    else if (!strcmp(g_pending, g_latest)) snprintf(err, (size_t)en, "%s is already installed", g_latest);
    else if (!g_elf_url[0] || !g_manifest_url[0] || !g_sig_url[0])
        snprintf(err, (size_t)en, "release %s isn't signed for in-app updates, download it from GitHub instead", g_latest);
    else rc = 0;
    if (rc == 0) {
        g_state = U_DOWNLOADING;
        g_error[0] = 0;
        str_copy(g_message, sizeof g_message, "Downloading");
        g_done = g_total = 0;
    }
    pthread_mutex_unlock(&g_lock);
    if (rc == 0 && thread_start(install_thread, (void *)(long)by_itself) != 0) {
        pthread_mutex_lock(&g_lock);
        set_error("cannot start the update");
        pthread_mutex_unlock(&g_lock);
        snprintf(err, (size_t)en, "cannot start the update");
        return -1;
    }
    return rc;
}

int update_install(char *err, int en) { return start_install(0, err, en); }

cJSON *update_status(void) {
    cJSON *j = cJSON_CreateObject();
    cJSON *as = autostart_status();
    cJSON_AddStringToObject(j, "current", APP_VERSION);
    const int app = app_route();
    pthread_mutex_lock(&g_lock);
    /* false: updates come with the app, from wherever it was installed from. */
    cJSON_AddBoolToObject(j, "self_update", plat_info()->self_update || (app && (!newer_than(g_latest, APP_VERSION) || installable())));
    cJSON_AddBoolToObject(j, "app", app);
    cJSON_AddStringToObject(j, "state", STATE_NAMES[g_state]);
    cJSON_AddStringToObject(j, "message", g_message);
    cJSON_AddStringToObject(j, "error", g_error);
    cJSON_AddStringToObject(j, "latest", g_latest);
    cJSON_AddBoolToObject(j, "available", g_latest[0] && newer_than(g_latest, APP_VERSION) && strcmp(g_pending, g_latest) != 0);
    cJSON_AddStringToObject(j, "pending", g_pending);
    cJSON_AddBoolToObject(j, "signed", g_manifest_url[0] && g_sig_url[0] && g_elf_url[0]);
    cJSON_AddStringToObject(j, "notes", g_notes ? g_notes : "");
    cJSON_AddStringToObject(j, "published_at", g_published);
    cJSON_AddStringToObject(j, "release_url", g_page_url);
    cJSON_AddNumberToObject(j, "checked_at", (double)g_checked_at);
    cJSON_AddNumberToObject(j, "done", (double)g_done);
    cJSON_AddNumberToObject(j, "total", (double)g_total);
    pthread_mutex_unlock(&g_lock);
    /* On, not just installed: what "starts with the console" means. */
    cJSON_AddBoolToObject(j, "autostart", cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(as, "enabled")));
    cJSON_AddBoolToObject(j, "autostart_supported", cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(as, "supported")));
    /* false: no loader here to start it, so that's someone else's job. */
    cJSON_AddBoolToObject(j, "autostart_loader", cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(as, "loader_found")));
    cJSON_Delete(as);
    return j;
}
