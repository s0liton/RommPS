/* How each emulator is started with a game. The commands are ES-DE's, which
 * everyone's games already start with, plus full screen where it has a switch.
 *
 * They're here and not in emulators.json on purpose: that file updates itself
 * from the internet, and nothing from there gets to say what this machine runs. */
#define _GNU_SOURCE /* FNM_CASEFOLD */
#include <dirent.h>
#include <fnmatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "platform.h"
#include "util.h"

#define RD_APP "net.retrodeck.retrodeck"
#define RA_APP "org.libretro.RetroArch"

/* args, split at spaces: {rom} the game's file, {dir} its folder, {stem} its
 * name without the extension, {title} its title id, {ares} ares' name for the
 * system. files: its AppImages and programs, anywhere in PLACES or the PATH. */
static const struct {
    const char *id, *flatpak, *files, *args;
} EMULATORS[] = {
    {"eden", "dev.eden_emu.eden", "", "-f -g {rom}"},
    {"eden-appimage", "", "Eden*.AppImage,eden", "-f -g {rom}"},
    {"citron", "", "citron*.AppImage,citron", "-f -g {rom}"},
    {"lichii", "", "lichii*.AppImage,lichii", "-f -g {rom}"},
    {"ryujinx", "io.github.ryubing.Ryujinx", "publish/Ryujinx.sh,publish/Ryujinx,ryujinx*.AppImage,Ryujinx.sh,ryujinx",
     "--fullscreen {rom}"},
    {"duckstation", "org.duckstation.DuckStation", "DuckStation*.AppImage,duckstation-qt", "-batch -fullscreen -- {rom}"},
    {"pcsx2", "net.pcsx2.PCSX2", "pcsx2*.AppImage,pcsx2-qt", "-batch -fullscreen -- {rom}"},
    {"dolphin", "org.DolphinEmu.dolphin-emu", "dolphin*.AppImage,dolphin-emu", "-b -e {rom}"},
    {"primehack", "io.github.shiiion.primehack", "primehack*.AppImage,primehack", "-b -e {rom}"},
    {"ppsspp", "org.ppsspp.PPSSPP", "PPSSPP*.AppImage,PPSSPPSDL,PPSSPPQt", "--fullscreen {rom}"},
    {"rpcs3", "net.rpcs3.RPCS3", "rpcs3*.AppImage,rpcs3", "--no-gui {rom}"},
    {"xenia", "", "xenia*.AppImage,xenia_canary,xenia_edge", "{rom}"},
    {"vita3k", "", "Vita3K/Vita3K,Vita3K*.AppImage,Vita3K", "-r {title}"},
    {"cemu", "info.cemu.Cemu", "Cemu*.AppImage,cemu,Cemu", "-f -g {rom}"},
    {"xemu", "app.xemu.xemu", "xemu*.AppImage,xemu", "-full-screen -dvd_path {rom}"},
    {"melonds", "net.kuribo64.melonDS", "melonDS*.AppImage,melonDS", "-f {rom}"},
    {"azahar", "org.azahar_emu.Azahar", "azahar*.AppImage,azahar", "{rom}"},
    {"citra", "io.github.lime3ds.Lime3DS,org.citra_emu.citra", "lime3ds*.AppImage,citra*.AppImage,lime3ds,citra-qt", "{rom}"},
    {"flycast", "org.flycast.Flycast", "flycast*.AppImage,flycast", "{rom}"},
    {"mgba", "io.mgba.mGBA", "mGBA*.AppImage,mgba-qt", "-f {rom}"},
    {"mame", "org.mamedev.MAME", "mame", "-rompath {dir} {stem}"},
    {"scummvm", "org.scummvm.ScummVM", "scummvm", "-f -p {rom} --auto-detect"},
    {"rmg", "com.github.Rosalie241.RMG", "RMG*.AppImage,RMG", "--nogui -f -q {rom}"},
    {"simple64", "io.github.simple64.simple64", "simple64-gui", "--nogui {rom}"},
    {"gopher64", "io.github.gopher64.gopher64", "gopher64*,gopher64", "-f {rom}"},
    {"ares", "dev.ares.ares", "ares*.AppImage,ares", "--fullscreen --system {ares} {rom}"},
    {"snes9x", "com.snes9x.Snes9x", "snes9x*.AppImage,snes9x-gtk", "{rom}"},
    {"bsnes", "dev.bsnes.bsnes", "bsnes", "--fullscreen {rom}"},
    {"desmume", "org.desmume.DeSmuME", "desmume", "{rom}"},
    {"stella", "io.github.stella_emu.Stella", "stella*.AppImage,stella", "{rom}"},
    {"dosbox-staging", "io.github.dosbox-staging", "dosbox-staging,dosbox", "{rom}"},
    {"shadps4", "net.shadps4.shadPS4", "Shadps4*.AppImage,shadps4", "-g {rom}"},
    {"supermodel", "com.supermodel3.Supermodel", "supermodel", "-fullscreen {rom}"},
    {"bigpemu", "", "BigPEmu/bigpemu,bigpemu", "{rom}"},
    /* EmuDeck's own scripts for the Windows ones: they pick the Proton and its prefix. */
    {"ed-xenia", "", "xenia.sh", "Z:{rom}"},
    {"model2", "", "model-2-emulator.sh", "{stem}"},
};

/* RetroDECK's own emulators, as the commands it takes (run_game.sh's -e). */
static const struct {
    const char *id, *command;
} RETRODECK[] = {
    {"rd-duckstation", "%EMULATOR_DUCKSTATION% -batch %ROM%"},
    {"rd-pcsx2", "%EMULATOR_PCSX2% -batch %ROM%"},
    {"rd-dolphin", "%EMULATOR_DOLPHIN% -b -e %ROM%"},
    {"rd-ppsspp", "%EMULATOR_PPSSPP% %ROM%"},
    {"rd-rpcs3", "%EMULATOR_RPCS3% --no-gui %ROM%"},
    {"rd-vita3k", "%EMULATOR_VITA3K% -r {title}"},
    {"rd-melonds", "%EMULATOR_MELONDS% -f %ROM%"},
    {"rd-azahar", "%EMULATOR_AZAHAR% %ROM%"},
    {"rd-cemu", "%EMULATOR_CEMU% -g %ROM%"},
    {"rd-xemu", "%EMULATOR_XEMU% -dvd_path %ROM%"},
    {"rd-primehack", "%EMULATOR_PRIMEHACK% -b -e %ROM%"},
    {"rd-mame", "%EMULATOR_MAME% -rompath %GAMEDIR% %BASENAME%"},
};

static const struct {
    const char *system, *name;
} ARES[] = {
    {"nes", "Famicom"}, {"snes", "Super Famicom"}, {"n64", "Nintendo 64"}, {"gb", "Game Boy"},
    {"gbc", "Game Boy Color"}, {"gba", "Game Boy Advance"}, {"genesis", "Mega Drive"}, {"megadrive", "Mega Drive"},
    {"mastersystem", "Master System"}, {"gamegear", "Game Gear"}, {"sg-1000", "SG-1000"}, {"pcengine", "PC Engine"},
    {"supergrafx", "SuperGrafx"}, {"ngp", "Neo Geo Pocket"}, {"ngpc", "Neo Geo Pocket Color"},
    {"wonderswan", "WonderSwan"}, {"wonderswancolor", "WonderSwan Color"}, {"fds", "Famicom Disk System"},
};

static const char *home(void) {
    const char *h = getenv("HOME");
    return h && *h ? h : "/home/deck";
}

static int flatpak_there(const char *id) {
    char p[PATH_MAX_LEN];
    const char *sys = getenv("ROMM_SYNC_FLATPAK");
    snprintf(p, sizeof p, "%s/app/%s", sys && *sys ? sys : "/var/lib/flatpak", id);
    if (dir_exists(p)) return 1;
    snprintf(p, sizeof p, "%s/.local/share/flatpak/app/%s", home(), id);
    return dir_exists(p);
}

static int runs(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode) && access(p, X_OK) == 0;
}

/* The last by name of the programs that match in a folder: the newest
 * version, for the ones that put it in their name. */
static int match_in(const char *dir, const char *pat, char *out, size_t n) {
    char sub[PATH_MAX_LEN], best[256] = "";
    const char *slash = strrchr(pat, '/');
    if (slash) snprintf(sub, sizeof sub, "%s/%.*s", dir, (int)(slash - pat), pat);
    else str_copy(sub, sizeof sub, dir);
    DIR *d = opendir(sub);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        char p[PATH_MAX_LEN];
        if (fnmatch(slash ? slash + 1 : pat, de->d_name, FNM_CASEFOLD) != 0 || strcmp(de->d_name, best) < 0) continue;
        path_join(p, sizeof p, sub, de->d_name);
        if (!runs(p)) continue;
        str_copy(best, sizeof best, de->d_name);
        str_copy(out, n, p);
    }
    if (d) closedir(d);
    return best[0] != 0;
}

static int find_program(const char *files, char *out, size_t n) {
    static const char *const PLACES[] = {"Applications", "AppImages", ".local/bin", "bin", ".local/share/applications"};
    char list[256], dir[PATH_MAX_LEN], tools[PATH_MAX_LEN], *save = NULL;
    const char *path = getenv("PATH");
    str_copy(list, sizeof list, files);
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        if (str_ends_with_ci(t, ".sh") && plat_info()->catalog_var("edtools", tools, sizeof tools)) {
            path_join(dir, sizeof dir, tools, "launchers");
            if (match_in(dir, t, out, n)) return 1;
        }
        for (size_t i = 0; i < sizeof PLACES / sizeof *PLACES; i++) {
            path_join(dir, sizeof dir, home(), PLACES[i]);
            if (match_in(dir, t, out, n)) return 1;
        }
        if (strpbrk(t, "*/")) continue;
        /* A systemd unit's PATH, the usual places if it has none. */
        char dirs[2048], *more = NULL;
        str_copy(dirs, sizeof dirs, path && *path ? path : "/usr/local/bin:/usr/bin:/bin");
        for (char *p = strtok_r(dirs, ":", &more); p; p = strtok_r(NULL, ":", &more)) {
            path_join(out, n, p, t);
            if (runs(out)) return 1;
        }
    }
    out[0] = 0;
    return 0;
}

/* What starts this emulator: a program, or a Flatpak's id. The Flatpak when
 * the emulator's folder is one's; else whichever is here, programs first. */
static int find_emulator(const char *flatpaks, const char *files, const char *root, char *prog, size_t n, char *app, size_t an) {
    char list[160], mark[128], *save = NULL;
    prog[0] = app[0] = 0;
    str_copy(list, sizeof list, flatpaks);
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        if (!flatpak_there(t)) continue;
        snprintf(mark, sizeof mark, "/.var/app/%s/", t);
        if (!app[0] || strstr(root, mark)) str_copy(app, an, t);
        if (strstr(root, mark)) return 1;
    }
    if (files[0] && find_program(files, prog, n)) {
        app[0] = 0;
        return 1;
    }
    return app[0] != 0;
}

static void arg(cJSON *argv, const char *s) { cJSON_AddItemToArray(argv, cJSON_CreateString(s)); }

static int is_retrodeck(const plat_game *g) {
    return !strncmp(g->emulator, "rd-", 3) || strstr(g->root, "/.var/app/" RD_APP "/") != NULL;
}

static const char *retrodeck_command(const plat_game *g, char *buf, size_t n) {
    if (g->core[0]) {
        snprintf(buf, n, "%%EMULATOR_RETROARCH%% -L %%CORE_RETROARCH%%/%s_libretro.so %%ROM%%", g->core);
        return buf;
    }
    for (size_t i = 0; i < sizeof RETRODECK / sizeof *RETRODECK; i++) {
        if (strcmp(RETRODECK[i].id, g->emulator) != 0) continue;
        const char *vars[] = {"title", g->title_id ? g->title_id : "", NULL};
        str_template(buf, n, RETRODECK[i].command, vars);
        return buf;
    }
    return NULL;
}

int plat_can_play(const plat_game *g) {
    char prog[PATH_MAX_LEN], app[128], buf[256];
    if (!g) return 1;
    if (is_retrodeck(g)) return flatpak_there(RD_APP) && retrodeck_command(g, buf, sizeof buf);
    if (g->core[0]) return find_emulator(RA_APP, "RetroArch*.AppImage,retroarch", g->root, prog, sizeof prog, app, sizeof app);
    for (size_t i = 0; i < sizeof EMULATORS / sizeof *EMULATORS; i++)
        if (!strcmp(EMULATORS[i].id, g->emulator))
            return find_emulator(EMULATORS[i].flatpak, EMULATORS[i].files, g->root, prog, sizeof prog, app, sizeof app);
    return 0;
}

int plat_play(const plat_game *g, cJSON *run, char *err, int en) {
    char prog[PATH_MAX_LEN], app[128], buf[PATH_MAX_LEN], dir[PATH_MAX_LEN], stem[256];
    const char *args = NULL, *flatpaks = RA_APP, *files = "RetroArch*.AppImage,retroarch", *ares = "";
    str_copy(dir, sizeof dir, g->path);
    if (!dir_exists(dir) && strrchr(dir, '/')) *strrchr(dir, '/') = 0;
    path_stem(stem, sizeof stem, path_basename(g->path));

    cJSON *argv = cJSON_AddArrayToObject(run, "argv");
    cJSON_AddStringToObject(run, "cwd", dir);
    if ((!strcmp(g->emulator, "vita3k") || !strcmp(g->emulator, "rd-vita3k")) && !g->title_id[0]) {
        snprintf(err, (size_t)en, "the game doesn't say its title id, which is how Vita3K finds it");
        return -1;
    }
    if (is_retrodeck(g)) {
        const char *command = retrodeck_command(g, buf, sizeof buf);
        if (!command || !flatpak_there(RD_APP)) {
            snprintf(err, (size_t)en, "RetroDECK can't be started with it");
            return -1;
        }
        const char *list[] = {"flatpak", "run", RD_APP, "-s", g->system, "-e", command, g->path};
        for (size_t i = 0; i < sizeof list / sizeof *list; i++) arg(argv, list[i]);
        return 0;
    }
    for (size_t i = 0; !g->core[0] && i < sizeof EMULATORS / sizeof *EMULATORS; i++)
        if (!strcmp(EMULATORS[i].id, g->emulator)) {
            args = EMULATORS[i].args;
            flatpaks = EMULATORS[i].flatpak;
            files = EMULATORS[i].files;
        }
    if ((!args && !g->core[0]) || !find_emulator(flatpaks, files, g->root, prog, sizeof prog, app, sizeof app)) {
        snprintf(err, (size_t)en, "%s isn't installed where it can be started from", g->name);
        return -1;
    }
    if (!strcmp(g->emulator, "shadps4") && str_ends_with_ci(g->path, ".pkg")) {
        snprintf(err, (size_t)en, "install its .pkg in shadPS4 first");
        return -1;
    }
    if (app[0]) {
        /* Most Flatpaks see no games outside their own folder. This one run does. */
        char see[PATH_MAX_LEN + 16];
        snprintf(see, sizeof see, "--filesystem=%s", dir);
        arg(argv, "flatpak");
        arg(argv, "run");
        arg(argv, see);
        arg(argv, app);
    } else {
        arg(argv, prog);
    }
    if (g->core[0]) {
        snprintf(buf, sizeof buf, "%s/%s_libretro.so", g->cores_dir, g->core);
        arg(argv, "-f");
        arg(argv, "-L");
        arg(argv, buf);
        arg(argv, g->path);
        return 0;
    }
    for (size_t i = 0; i < sizeof ARES / sizeof *ARES; i++)
        if (!strcmp(ARES[i].system, g->system)) ares = ARES[i].name;
    const char *vars[] = {"rom", g->path, "dir", dir, "stem", stem, "title", g->title_id, "ares", ares, NULL};
    char list[128], *save = NULL;
    str_copy(list, sizeof list, args);
    for (char *t = strtok_r(list, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
        str_template(buf, sizeof buf, t, vars);
        arg(argv, buf);
    }
    return 0;
}

int plat_show_app(void) { return -1; } /* it never left */
int plat_is_app(const char *title_id) { return (void)title_id, 0; }
