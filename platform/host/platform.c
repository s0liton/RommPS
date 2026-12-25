/* platform.h for macOS and Linux, used for development and tests.
 * ROMM_SYNC_DATA sets the data folder (default ./host-data). Writing a title id
 * to <data>/foreground pretends a game is running, and title ids in
 * <data>/alive apps whose processes run (plat_app_alive). It presents itself as a PS5,
 * so the end-to-end tests cover the PS5 paths and release assets.
 * ROMM_SYNC_MOUNTS=<folder> makes it a console that can mount, with apps in
 * that folder; plat_mounts_set writes its list to <data>/mounts.txt. */
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

#include "platform.h"
#include "util.h"

static char g_data[PATH_MAX_LEN];

static const char *HOMEBREW_DIRS[] = {NULL, NULL}; /* ROMM_SYNC_HOMEBREW; ROMM_SYNC_MOUNTS */
static const char *const EMULATOR_DIRS[] = {NULL};

static plat_info_t INFO = {
    .name = "host",
    .console = "PlayStation 5",
    .client = "romm-sync-ps5",
    .loader = "etaHEN",
    .payload = "romm-sync.elf",
    .manifest = "manifest.json",
    .manifest_sig = "manifest.sig",
    .autostart_dir = "./host-data/etaHEN/payloads", /* ROMM_SYNC_AUTOSTART in tests */
    .autostart_flag = "romm-sync.elf.auto_start",
    .homebrew_dirs = HOMEBREW_DIRS,
    .emulator_dirs = EMULATOR_DIRS,
    .retroarch_root = "/data/homebrew/PPSA99169",
    .mednafen_root = "/data/homebrew/Mednafen",
    .can_relaunch = 1,
    .self_update = 1, /* ROMM_SYNC_SELF_UPDATE=0 tests the PS5's way */
};

const plat_info_t *plat_info(void) { return &INFO; }

int plat_init(void) {
    signal(SIGPIPE, SIG_IGN);
    const char *su = getenv("ROMM_SYNC_SELF_UPDATE");
    if (su && *su) INFO.self_update = atoi(su);
    if (getenv("ROMM_SYNC_APP_DIR")) {
        INFO.app_asset = "PPSA76677.zip";
        INFO.app_manifest = "manifest-app.json";
        INFO.app_manifest_sig = "manifest-app.sig";
        if (str_ends_with_ci(getenv("ROMM_SYNC_APP_DIR"), ".AppImage")) { /* the Steam Deck's way */
            INFO.app_asset = "RommDeck-";
            INFO.app_asset_end = "-x86_64.AppImage";
        }
    }
    const char *mounts = getenv("ROMM_SYNC_MOUNTS");
    if (mounts && *mounts) {
        INFO.can_mount = 1;
        HOMEBREW_DIRS[0] = mounts;
    }
    const char *d = getenv("ROMM_SYNC_DATA");
    str_copy(g_data, sizeof g_data, d && *d ? d : "./host-data");
    mkdir_p(g_data);
    return 0;
}

void plat_notify(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[NOTIFY] %s\n", msg);
}

int plat_running_title(char *title_id, size_t n) {
    char p[PATH_MAX_LEN];
    path_join(p, sizeof p, g_data, "foreground");
    char *txt = read_file(p, NULL);
    if (!txt) return 0;
    txt[strcspn(txt, "\r\n")] = 0;
    str_copy(title_id, n, txt);
    free(txt);
    return title_id[0] ? 1 : 0;
}

/* Tests list the apps "running" in <data>/alive, a title id per line; without
 * the file it's unknown. */
int plat_app_alive(const char *title_id) {
    char p[PATH_MAX_LEN];
    path_join(p, sizeof p, g_data, "alive");
    char *txt = read_file(p, NULL);
    if (!txt) return -1;
    int found = title_id && title_id[0] && strstr(txt, title_id) != NULL;
    free(txt);
    return found;
}

/* Tests write the account in front to <data>/account: "<id> <name>", or an
 * empty file for nobody. */
int plat_account(char *id, size_t n, char *name, size_t nn) {
    char p[PATH_MAX_LEN];
    path_join(p, sizeof p, g_data, "account");
    char *txt = read_file(p, NULL);
    if (!txt) return -1;
    txt[strcspn(txt, "\r\n")] = 0;
    char *sp = strchr(txt, ' ');
    if (sp) *sp = 0;
    str_copy(id, n, txt);
    str_copy(name, nn, sp ? sp + 1 : "");
    free(txt);
    return id[0] != 0;
}

/* The file "accounts": "<id> <name>" a line. */
int plat_accounts(plat_person *out, int max) {
    char p[PATH_MAX_LEN], *save = NULL;
    int n = 0;
    path_join(p, sizeof p, g_data, "accounts");
    char *txt = read_file(p, NULL);
    for (char *l = txt ? strtok_r(txt, "\r\n", &save) : NULL; l && n < max; l = strtok_r(NULL, "\r\n", &save)) {
        char *sp = strchr(l, ' ');
        if (sp) *sp = 0;
        str_copy(out[n].id, sizeof out[n].id, l);
        str_copy(out[n++].name, sizeof out[0].name, sp ? sp + 1 : "");
    }
    free(txt);
    return n;
}

const char *plat_data_dir(void) { return g_data; }

int plat_fs_places(char (*places)[PATH_MAX_LEN], int max) {
    const char *home = getenv("HOME");
    if (max < 1 || !home || !*home || !dir_exists(home)) return 0;
    str_copy(places[0], PATH_MAX_LEN, home);
    return 1;
}

const char *plat_ca_bundle(void) {
    const char *c = getenv("ROMM_SYNC_CA");
    return c && *c ? c : NULL;
}

void plat_remove_old_tile(void) {}

int plat_uninstall_app(const char *title_id, char *err, size_t en) {
    char p[PATH_MAX_LEN], dirs[PATH_MAX_LEN], *save = NULL;
    path_join(p, sizeof p, g_data, "uninstalls");
    FILE *f = fopen(p, "a");
    if (!f) {
        snprintf(err, en, "cannot write %s", p);
        return -1;
    }
    fprintf(f, "%s\n", title_id);
    fclose(f);
    const char *env = getenv("ROMM_SYNC_APP_DIRS");
    str_copy(dirs, sizeof dirs, env ? env : "");
    for (char *d = strtok_r(dirs, ",", &save); d; d = strtok_r(NULL, ",", &save)) {
        path_join(p, sizeof p, d, title_id);
        remove_tree(p);
    }
    return 0;
}

int plat_install_package(const char *path, const char *name, char *err, size_t en) {
    char p[PATH_MAX_LEN];
    (void)name;
    path_join(p, sizeof p, g_data, "install_fail");
    char *why = read_file(p, NULL);
    if (why) {
        why[strcspn(why, "\r\n")] = 0;
        snprintf(err, en, "%s", why);
        free(why);
        return -1;
    }
    path_join(p, sizeof p, g_data, "installs");
    FILE *f = fopen(p, "a");
    if (!f) return -1;
    fprintf(f, "%s\n", path);
    fclose(f);
    return 0;
}

int plat_app_installed(void) {
    const char *e = getenv("ROMM_SYNC_APP_INSTALLED");
    return e && *e == '1';
}

void plat_app_version(char *out, size_t n) {
    const char *e = getenv("ROMM_SYNC_APP_VERSION");
    str_copy(out, n, e ? e : "");
}

int plat_launch_elf(const void *elf, size_t len) {
    char p[PATH_MAX_LEN];
    path_join(p, sizeof p, g_data, "launched.elf");
    return write_file_atomic(p, elf, len);
}

/* RetroArch and nothing else, as on the PS5. */
int plat_can_play(const plat_game *g) { return !g || g->core[0]; }

int plat_play(const plat_game *g, cJSON *run, char *err, int en) {
    (void)run;
    char p[PATH_MAX_LEN];
    path_join(p, sizeof p, g_data, "play_fail");
    char *why = read_file(p, NULL);
    if (why) {
        snprintf(err, (size_t)en, "%s", why);
        free(why);
        return -1;
    }
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "emulator", g->emulator);
    cJSON_AddStringToObject(j, "core", g->core);
    cJSON_AddStringToObject(j, "system", g->system);
    cJSON_AddStringToObject(j, "path", g->path);
    char *txt = cJSON_PrintUnformatted(j);
    path_join(p, sizeof p, g_data, "played.json");
    const int rc = txt ? write_file_atomic(p, txt, strlen(txt)) : -1;
    free(txt);
    cJSON_Delete(j);
    return rc;
}

int plat_show_app(void) {
    char p[PATH_MAX_LEN], title[32] = "";
    if (plat_running_title(title, sizeof title) == 1) return plat_is_app(title) ? 0 : -1;
    path_join(p, sizeof p, g_data, "app_shown");
    return write_file_atomic(p, "1", 1);
}

int plat_close_app(void) {
    char p[PATH_MAX_LEN], title[32] = "";
    path_join(p, sizeof p, g_data, "foreground");
    return plat_running_title(title, sizeof title) == 1 && !strcmp(title, "PPSA76677") && unlink(p) == 0;
}

int plat_app_place(char *out, size_t n) {
    const char *d = getenv("ROMM_SYNC_APP_DIR");
    str_copy(out, n, d ? d : "");
    return dir_exists(out) || file_exists(out);
}

int plat_is_app(const char *title_id) { return !strcmp(title_id, "PPSA76677"); }

int plat_is_mount(const char *path) { (void)path; return 0; }

void plat_mounts_set(const plat_mount *mounts, int n) {
    char p[PATH_MAX_LEN], tmp[PATH_MAX_LEN + 8];
    path_join(p, sizeof p, g_data, "mounts.txt");
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    for (int i = 0; i < n; i++) fprintf(f, "%s|%s|%s\n", mounts[i].title, mounts[i].from, mounts[i].into);
    fclose(f);
    rename(tmp, p);
}

const char *plat_name(void) { return INFO.name; }

void plat_describe(char *buf, size_t n) {
    struct utsname u;
    if (uname(&u)) snprintf(buf, n, "host build");
    else snprintf(buf, n, "host build on %s %s %s", u.sysname, u.release, u.machine);
}

void plat_console_name(char *buf, size_t n) {
    const char *env = getenv("ROMM_SYNC_CONSOLE_NAME");
    snprintf(buf, n, "%s", env ? env : "");
}

void plat_local_ip(char *buf, size_t n) {
    buf[0] = 0;
    /* Tests take the network away with a file. */
    char off[PATH_MAX_LEN];
    path_join(off, sizeof off, g_data, "no_network");
    if (access(off, F_OK) == 0) return;
    struct ifaddrs *ifs, *i;
    if (getifaddrs(&ifs) != 0) return;
    for (i = ifs; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        const struct sockaddr_in *a = (const struct sockaddr_in *)i->ifa_addr;
        if (ntohl(a->sin_addr.s_addr) >> 24 == 127) continue;
        inet_ntop(AF_INET, &a->sin_addr, buf, (socklen_t)n);
        break;
    }
    freeifaddrs(ifs);
}
