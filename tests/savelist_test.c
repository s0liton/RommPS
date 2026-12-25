/* Which files change hands with the console's account (savelist.c): every
 * layout's saves, and never a BIOS, a game or another player's folder.
 *   make build/host/savelist_test */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "profiles.h"
#include "savelist.h"
#include "state.h"
#include "util.h"

static char g_dir[64];
const char *plat_data_dir(void) { return g_dir; }
config_t g_cfg;
void config_lock(void) {}
void config_unlock(void) {}

/* {what's on the disk, whether it moves: with the folder it moves in} */
static const struct { const char *file, *moves; } files[] = {
    {"ra/saves/Snes9x/Zelda.srm", "ra/saves/Snes9x/Zelda.srm"},
    {"ra/saves/Snes9x/readme.txt", NULL},
    {"ra/states/Snes9x/Zelda.state1", "ra/states/Snes9x/Zelda.state1"},
    {"ra/states/Snes9x/Zelda.state1.png", "ra/states/Snes9x/Zelda.state1.png"},
    {"ra/saves/PPSSPP/PSP/SAVEDATA/ULUS1/DATA.BIN", "ra/saves/PPSSPP/PSP/SAVEDATA/ULUS1"},
    {"ra/saves/PPSSPP/PSP/GAME/HB/EBOOT.PBP", NULL},
    {"ra/system/PPSSPP/PSP/SAVEDATA/ULUS2/DATA.BIN", "ra/system/PPSSPP/PSP/SAVEDATA/ULUS2"},
    {"dc/data/dc_boot.bin", NULL},
    {"dc/data/dc_flash.bin", NULL},
    {"dc/data/vmu_save_A1.bin", "dc/data/vmu_save_A1.bin"},
    {"dc/data/MK-51000.A1.bin", "dc/data/MK-51000.A1.bin"},
    {"gc/User/GC/USA/IPL.bin", NULL},
    {"gc/User/GC/USA/Card A/01-GALE-x.gci", "gc/User/GC/USA/Card A/01-GALE-x.gci"},
    {"gc/User/GC/MemoryCardA.USA.raw", "gc/User/GC/MemoryCardA.USA.raw"},
    {"gc/states/GALE01/1.state", "gc/states/GALE01/1.state"},
    {"gc/User/Wii/title/00010000/52534245/data/save.bin", "gc/User/Wii/title/00010000/52534245/data"},
    {"gc/User/Wii/title/00010001/57414c45/content/00.app", NULL},
    {"gc/User/Wii/title/00010001/57414c45/data/save.bin", "gc/User/Wii/title/00010001/57414c45/data"},
    {"cemu/title/00040000/00033500/data/00000001/main", "cemu/title/00040000/00033500/data"},
    {"cemu/title/00040000/00033500/content/00.app", NULL},
    {"cemu/save/00050000/101c9400/user/80000001/a.sav", "cemu/save/00050000/101c9400/user"},
    {"cemu/save/00050000/101c9400/meta/meta.xml", NULL},
    /* The console's own: its Miis, its menu. */
    {"cemu/save/00050010/1004a100/user/common/db/FFL_ODB.dat", NULL},
    {"gc/User/Wii/title/00000001/00000002/data/setting.txt", NULL},
    {"xb/hdd/Partition1/UDATA/4d530004/s/a.bin", "xb/hdd/Partition1/UDATA/4d530004/s"},
    {"xb/hdd/Partition1/UDATA/4d530004/TitleMeta.xbx", NULL},
    {"xb/hdd/Partition1/TDATA/4d530004/a.bin", "xb/hdd/Partition1/TDATA/4d530004/a.bin"},
    {"xb/hdd/Partition1/Dashboard/xbox.xbe", NULL},
    {"xb/hdd/Partition2/xboxdash.xbe", NULL},
    {"ps2/memcards/Mcd001.ps2", "ps2/memcards/Mcd001.ps2"},
    {"ps2/memcards/Tekken 5.ps2/_pcsx2_superblock", "ps2/memcards/Tekken 5.ps2"},
    {"ps2/memcards/notes.txt", NULL},
    {"n64/saves/Mario.eep", "n64/saves/Mario.eep"},
    {"n64/saves/mupen.cfg", NULL},
    {"ps1/saves/SCUS-94194_1.mcd", "ps1/saves/SCUS-94194_1.mcd"},
    {"ps1/states/SCUS-94194.resume", "ps1/states/SCUS-94194.resume"},
    {"saturn/backup.bin", "saturn/backup.bin"},
    {"saturn/bios.bin", NULL},
    /* A Switch emulator's users: all of them the account's that plays, but one the emulator gave another account. */
    {"eden/save/0000/3FB0B04ECECE1774C2652E5F590614C9/0100/a.bin", "eden/save/0000/3FB0B04ECECE1774C2652E5F590614C9"},
    {"eden/save/0000/458ACB00000000000000000000000000/0100/b.srm", "eden/save/0000/458ACB00000000000000000000000000"},
    {"eden/save/0000/523A6CD39F970CEC2FF527E38E369863/0100/c.bin", NULL},
    {"eden/save/0000/notes/a.bin", NULL},
    /* An Xbox 360 emulator's players, and who's signed in; not what's installed for all of them. */
    {"trinity/content/E0005F7A522743A4/415607E1/00000001/a/s.bin", "trinity/content/E0005F7A522743A4"},
    {"trinity/content/E0300000611806B6/FFFE07D1/00010000/E0300000611806B6/Account", "trinity/content/E0300000611806B6"},
    {"trinity/content/0000000000000000/415607E1/00000002/dlc", NULL},
    {"trinity/content/local-players.txt", "trinity/content/local-players.txt"},
    /* Mariachii's numbered players, player 0 in its own folder; 2 waits for its account's first turn. */
    {"mari/active-player", "mari/active-player"},
    {"mari/config.ini", "mari/config.ini"},
    {"mari/play-diary.txt", "mari/play-diary.txt"},
    {"mari/save/0400486024DEC000/a.bin", "mari/save"},
    {"mari/profiles/1/save/0400486024DEC000/a.bin", "mari/profiles/1"},
    {"mari/profiles/2/save/0400486024DEC000/a.bin", NULL},
    {"mari/profiles/9/config.ini", NULL},
    {"mari/roms/Zelda.nup", NULL},
    {"mari/covers/a.png", NULL},
    {"mari/offline.mode", NULL},
    /* And when it's player 0 that waits. */
    {"mari0/active-player", "mari0/active-player"},
    {"mari0/config.ini", NULL},
    {"mari0/save/0400486024DEC000/a.bin", NULL},
    {"mari0/profiles/1/config.ini", "mari0/profiles/1"},
    {"wine/prefix/a.bin", NULL}, /* nobody knows whose: the first account's alone sync */
    {"elsewhere/Zelda.srm", "elsewhere/Zelda.srm"}, /* a game's own settings put it there */
};
#define FILES (sizeof files / sizeof files[0])

typedef struct { const char *root, *layout, *save, *state, *exts, *sexts, *bundles, *cards; int users; } emu;
static const emu emus[] = {
    {"ra", "", "saves", "states", ".srm,.sav,.rtc", ".state*", "", "", USERS_MOVE},
    {"ra", "psp", "saves", "", ".srm", "", "", "", USERS_MOVE}, /* the layout's own folders */
    {"dc", "", "data", "", ".bin", "", "", "", USERS_MOVE},
    {"gc", "gci", "", "states/{game_id}", "", ".state", "{root}/User/GC", "", USERS_MOVE},
    {"gc", "wii", "", "", "", "", "{root}/User/Wii", "", USERS_MOVE},
    {"cemu", "3ds", "", "", "", "", "{root}/title", "", USERS_MOVE},
    {"cemu", "wiiu", "", "", "", "", "{root}/save", "", USERS_MOVE},
    {"xb", "xbox", "", "", "", "", "{root}/hdd", "", USERS_MOVE},
    {"ps2", "ps2", "", "", "", "", "", "memcards/Mcd001.ps2", USERS_MOVE},
    {"n64", "", "none", "", ".srm", "", "", "", USERS_MOVE},
    {"ps1", "", "saves", "states", ".mcd", ".state*", "", "", USERS_MOVE},
    {"saturn", "", "", "", "", "", "", "backup.bin", USERS_MOVE},
    {"eden", "switch", "save", "", ".srm", "", "{root}/save/0000/{switch_user}", "", USERS_MOVE},
    {"trinity", "x360", "content", "", ".bin", "", "{root}/content/{xuid}", "", USERS_MOVE},
    {"mari", "nxslot", "roms", "", ".srm,.sav", "", "{player_dir}/save", "", USERS_MOVE},
    {"mari0", "nxslot", "roms", "", ".srm,.sav", "", "{player_dir}/save", "", USERS_MOVE},
    {"wine", "folder", "", "", "", "", "{root}/prefix", "", USERS_FIRST},
};
#define EMUS (sizeof emus / sizeof emus[0])

static void in_root(char *out, size_t n, const char *root, const char *rel) {
    if (rel[0]) snprintf(out, n, "%s/%s", root, rel);
}
/* Nothing handed to another emulator here: users_switch_e2e covers that. */
cJSON *profiles_excluded(const cJSON *p) { (void)p; return cJSON_CreateArray(); }
int profiles_expand(const cJSON *p, profile_map **out) {
    if (cJSON_IsArray(p) && !cJSON_GetArraySize(p)) { /* profiles_excluded's */
        *out = NULL;
        return 0;
    }
    profile_map *m = calloc(EMUS, sizeof *m);
    for (size_t i = 0; i < EMUS; i++) {
        const emu *e = &emus[i];
        snprintf(m[i].root, sizeof m[i].root, "%s/%s", g_dir, e->root);
        str_copy(m[i].save_layout, sizeof m[i].save_layout, e->layout);
        in_root(m[i].save_dir, sizeof m[i].save_dir, m[i].root, e->save);
        in_root(m[i].state_dir, sizeof m[i].state_dir, m[i].root, e->state);
        in_root(m[i].bios_dir, sizeof m[i].bios_dir, m[i].root, "system");
        in_root(m[i].memcards, sizeof m[i].memcards, m[i].root, e->cards);
        str_copy(m[i].save_exts, sizeof m[i].save_exts, e->exts);
        str_copy(m[i].state_exts, sizeof m[i].state_exts, e->sexts);
        str_copy(m[i].bundle_dirs, sizeof m[i].bundle_dirs, e->bundles);
        if (!strcmp(e->root, "ps2")) snprintf(m[i].pc_dirs, sizeof m[i].pc_dirs, "%s/memcards", m[i].root);
        if (!strcmp(e->root, "n64")) snprintf(m[i].n64_split_dir, sizeof m[i].n64_split_dir, "%s/saves", m[i].root);
        m[i].users = e->users;
        if (!strcmp(e->root, "eden")) str_copy(m[i].waiting_players, sizeof m[i].waiting_players, "523A6CD39F970CEC2FF527E38E369863=1cca6f82");
        if (!strcmp(e->layout, "nxslot")) {
            str_copy(m[i].waiting_players, sizeof m[i].waiting_players, strcmp(e->root, "mari") ? "0=1cca6f82" : "2=1cca6f82");
            in_root(m[i].players_file, sizeof m[i].players_file, m[i].root, "active-player");
        }
        if (!strcmp(e->root, "trinity")) in_root(m[i].players_file, sizeof m[i].players_file, m[i].root, "content/local-players.txt");
    }
    *out = m;
    return (int)EMUS;
}
const char *const profile_slot0[] = {"config.ini", "play-diary.txt", "save", "backups", NULL};
void profiles_free(profile_map *m) { free(m); }
void profile_card_dir(const profile_map *m, char *out, size_t n) { str_copy(out, n, m->pc_dirs); }
const char *profile_bundle_defaults(const char *layout) {
    return strcmp(layout, "psp") ? "" : "{save_path}/PSP/SAVEDATA,{save_root}/PPSSPP/PSP/SAVEDATA,{bios}/PPSSPP/PSP/SAVEDATA";
}

int main(void) {
    int failures = 0, want = 0;
    char p[PATH_MAX_LEN], **list = NULL;
    snprintf(g_dir, sizeof g_dir, "/tmp/romm-savelist-test-%d", (int)getpid());
    for (size_t i = 0; i < FILES; i++) {
        path_join(p, sizeof p, g_dir, files[i].file);
        if (write_file_atomic(p, "x", 1)) return 1;
    }
    state_load();
    state_lock();
    const char *synced[] = {"elsewhere/Zelda.srm", "eden/save/0000/458ACB00000000000000000000000000/0100/b.srm", "ra/saves/Gone.srm"};
    for (int i = 0; i < 3; i++) {
        path_join(p, sizeof p, g_dir, synced[i]);
        state_entry_ensure("saves", p);
    }
    state_entry_ensure("saves", "/x/SAVEDATA#ULUS1");
    state_unlock();
    char via[24];
    /* The account they wait for comes itself, then somebody else does. */
    int n = savelist(&list, "1cca6f82", via, sizeof via);
    savelist_free(list, n);
    if (via[0]) fprintf(stderr, "by way of %s, who's coming\n", via), failures++;
    n = savelist(&list, "1cca6f83", via, sizeof via);
    if (strcmp(via, "1cca6f82") != 0) fprintf(stderr, "by way of \"%s\"\n", via), failures++;
    for (size_t i = 0; i < FILES; i++) {
        path_join(p, sizeof p, g_dir, files[i].moves ? files[i].moves : files[i].file);
        int hits = 0;
        for (int k = 0; k < n; k++) {
            const size_t l = strlen(list[k]);
            /* What stays must not go with a folder that moves, either. */
            hits += files[i].moves ? !strcmp(list[k], p) : !strncmp(p, list[k], l) && (!p[l] || p[l] == '/');
        }
        if (hits != (files[i].moves != NULL)) {
            fprintf(stderr, "%s: %d, should %s\n", files[i].file, hits, files[i].moves ? "move once" : "stay");
            failures++;
        }
        want += files[i].moves != NULL;
    }
    if (n != want) {
        fprintf(stderr, "%d listed, %d should be\n", n, want);
        for (int k = 0; k < n; k++) fprintf(stderr, "  %s\n", list[k]);
        failures++;
    }
    savelist_free(list, n);
    remove_tree(g_dir);
    if (failures) fprintf(stderr, "%d failed\n", failures);
    else printf("savelist_test: ok (%d of %d files move)\n", want, (int)FILES);
    return failures != 0;
}
