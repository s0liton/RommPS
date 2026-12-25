/* Several people on one console (#60): the active user's pairing (config.c)
 * and sync records (state.c) change hands whole, survive a restart, and a
 * console with one user keeps the files it had.
 *   make build/host/users_test */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "platform.h"
#include "profiles.h"
#include "state.h"
#include "util.h"

static int failures;
#define CHECK(x)                                                                 \
    do {                                                                         \
        if (!(x)) {                                                              \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);              \
            failures++;                                                          \
        }                                                                        \
    } while (0)

static char g_dir[] = "/tmp/romm-users-test-XXXXXX";
const char *plat_data_dir(void) { return g_dir; }
const plat_info_t *plat_info(void) {
    static const plat_info_t info = {.console = "PlayStation 5"};
    return &info;
}
void plat_console_name(char *out, size_t n) { str_copy(out, n, "Living Room"); }
cJSON *profiles_default(void) { return cJSON_CreateArray(); }
int profiles_drop_unsupported(cJSON *p) { (void)p; return 0; }

#define ANA "1cca6f81"
#define BEN "1cca6f82"

static int file_has(const char *file, const char *what) {
    char p[PATH_MAX_LEN];
    path_join(p, sizeof p, g_dir, file);
    char *t = read_file(p, NULL);
    const int has = t && strstr(t, what);
    free(t);
    return has;
}
static void put_save(const char *path, int id) { jset_num(state_entry_ensure("saves", path), "save_id", id); }
static int save_id(const char *path) { return (int)jget_num(state_entry("saves", path), "save_id", 0); }
/* As the service starts: both files read, the records brought to the config's user. */
static int restart(void) {
    cJSON_Delete(g_cfg.profiles);
    cJSON_Delete(g_cfg.users);
    config_load();
    state_load();
    return state_set_user(g_cfg.account);
}

int main(void) {
    if (!mkdtemp(g_dir)) return 1;
    state_lock();
    restart();

    /* One user: nothing about accounts in either file. */
    str_copy(g_cfg.server_url, sizeof g_cfg.server_url, "https://romm");
    str_copy(g_cfg.token, sizeof g_cfg.token, "rmm_ana");
    str_copy(g_cfg.device_id, sizeof g_cfg.device_id, "dev-ana");
    str_copy(g_cfg.username, sizeof g_cfg.username, "ana");
    put_save("/saves/Zelda.srm", 11);
    jset_num(state_entry_ensure("roms", "/games/Zelda.sfc"), "rom_id", 5);
    jset_str(state_section("server"), "id", "https://romm|dev-ana");
    jset_num(state_section("server"), "upload_limit", 100);
    cJSON_AddItemToArray(state_section("history"), cJSON_CreateString("ana's sync"));
    CHECK(!config_save() && !state_save());
    CHECK(!file_has("config.json", "account") && !file_has("config.json", "users") && !file_has("state.json", "account"));
    CHECK(config_switch_account(BEN, "Ben") == 0); /* nobody named yet: whose would these be? */
    CHECK(config_is_paired());

    /* Ana is named: hers is what's here. */
    char ana_client[sizeof g_cfg.client_device_identifier];
    str_copy(ana_client, sizeof ana_client, g_cfg.client_device_identifier);
    config_bind_account(ANA, "Ana");
    CHECK(state_set_user(ANA) == 0 && save_id("/saves/Zelda.srm") == 11);
    CHECK(config_switch_account(ANA, "Ana") == 0 && config_is_paired());

    /* Ben, for the first time: no pairing, nothing synced; the games are there. */
    CHECK(config_switch_account(BEN, "Ben") == 1);
    CHECK(state_set_user(BEN) == 1);
    CHECK(!config_is_paired() && !g_cfg.username[0] && !strcmp(g_cfg.server_url, "https://romm"));
    CHECK(strcmp(g_cfg.client_device_identifier, ana_client) != 0 && g_cfg.client_device_identifier[0]);
    CHECK(config_others_paired());
    CHECK(save_id("/saves/Zelda.srm") == 0 && !cJSON_GetArraySize(state_section("history")));
    CHECK(jget_num(state_entry("roms", "/games/Zelda.sfc"), "rom_id", 0) == 5);
    CHECK(!jget_str(state_section("server"), "id", NULL) && jget_num(state_section("server"), "upload_limit", 0) == 100);
    CHECK(state_set_user(BEN) == 0);

    /* He pairs and syncs a save of his own at the same path. */
    str_copy(g_cfg.token, sizeof g_cfg.token, "rmm_ben");
    str_copy(g_cfg.device_id, sizeof g_cfg.device_id, "dev-ben");
    put_save("/saves/Zelda.srm", 22);
    jset_str(state_section("server"), "id", "https://romm|dev-ben");
    CHECK(!config_save() && !state_save());

    /* The UI's copy of the config never carries anyone's token. */
    cJSON *ui = config_to_json(0);
    char *txt = cJSON_PrintUnformatted(ui);
    CHECK(txt && !strstr(txt, "rmm_ana") && !strstr(txt, "rmm_ben"));
    free(txt);
    cJSON_Delete(ui);

    /* A restart keeps Ben, and Ana comes back whole. */
    CHECK(restart() == 0);
    CHECK(!strcmp(g_cfg.account, BEN) && !strcmp(g_cfg.token, "rmm_ben") && save_id("/saves/Zelda.srm") == 22);
    CHECK(config_switch_account(ANA, "Ana") == 1);
    CHECK(!config_save());

    /* The power goes between the two files: the records catch up at the start. */
    CHECK(file_has("state.json", "\"account\":\"" BEN "\""));
    CHECK(restart() == 1);
    CHECK(!strcmp(g_cfg.token, "rmm_ana") && !strcmp(g_cfg.device_id, "dev-ana") && !strcmp(g_cfg.username, "ana"));
    CHECK(!strcmp(g_cfg.client_device_identifier, ana_client));
    CHECK(save_id("/saves/Zelda.srm") == 11 && cJSON_GetArraySize(state_section("history")) == 1);
    CHECK(!strcmp(jget_str(state_section("server"), "id", ""), "https://romm|dev-ana"));

    /* Back and forth: one record each, none left behind. */
    for (int i = 0; i < 10; i++) {
        const char *who = i % 2 ? ANA : BEN;
        CHECK(config_switch_account(who, "x") == 1 && state_set_user(who) == 1);
        CHECK(save_id("/saves/Zelda.srm") == (i % 2 ? 11 : 22));
        CHECK(!strcmp(g_cfg.token, i % 2 ? "rmm_ana" : "rmm_ben"));
        CHECK(cJSON_GetArraySize(g_cfg.users) == 1 && cJSON_GetArraySize(state_section("users")) == 1);
    }
    state_unlock();

    const char *files[] = {"config.json", "state.json"};
    for (int i = 0; i < 2; i++) {
        char p[PATH_MAX_LEN];
        path_join(p, sizeof p, g_dir, files[i]);
        remove(p);
    }
    remove(g_dir);
    if (failures) fprintf(stderr, "%d failed\n", failures);
    else printf("users_test: ok\n");
    return failures != 0;
}
