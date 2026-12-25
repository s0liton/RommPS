/* Console-specific code. Each build links one platform/<name>/platform.c:
 * ps5 (etaHEN), ps4 (GoldHEN), or host (macOS and Linux, for development). */
#ifndef ROMM_PLATFORM_H
#define ROMM_PLATFORM_H

#include <stddef.h>

#include "cJSON.h"

/* What the shared code needs to know about the console it runs on. */
typedef struct {
    const char *name;     /* "ps5", "ps4" or "host" */
    const char *console;  /* sent to RomM as the device's platform: "PlayStation 5" */
    const char *client;   /* RomM "client" identifier: "romm-sync-ps5" */
    const char *loader;   /* what loads and autostarts payloads, for the UI: "etaHEN" */
    /* Release assets for this console: the payload, its manifest and signature. */
    const char *payload;
    const char *manifest;
    const char *manifest_sig;
    /* Autostart: the loader starts autostart_dir/payload at boot, when the file
     * autostart_flag (in the same folder) exists or is NULL. autostart_dir is
     * NULL if the loader can't. ROMM_SYNC_AUTOSTART overrides it, for tests. */
    const char *autostart_dir;
    const char *autostart_flag;
    /* Other loaders' payload folders (NULL-terminated, may be NULL). Autostart
     * is set up in every one whose loader is installed, so the payload starts
     * whichever loader the console runs. */
    const char *const *autostart_also;
    /* Copies other tools keep and start (a payload manager's autoload), kept
     * up to date when they exist but never created or removed. NULL-terminated,
     * may be NULL. ROMM_SYNC_PAYLOAD_COPIES (comma separated) overrides it. */
    const char *const *payload_copies;
    const char *autostart_hint; /* what the user does in the loader's menu, or NULL */
    const char *loader_dir;     /* present when the loader is installed; NULL: autostart_dir's parent */
    /* Folders to look in for emulators. homebrew_dirs hold one app per subfolder;
     * emulator_dirs are emulator folders themselves. Both end with NULL. */
    const char *const *homebrew_dirs;
    const char *const *emulator_dirs;
    /* Where the built-in emulator profiles point before setup finds the real folders. */
    const char *retroarch_root;
    const char *mednafen_root;
    /* Where the RetroArch found at root keeps its games, when not in its
     * content/ folder: a path where {esde} is the system's ES-DE folder name
     * ("psx", "gc"), or NULL for content/<system>. NULL: content/<system> for all. */
    const char *(*retroarch_rom_dir)(const char *root);
    /* What tells the RetroArch at root apart from the others in the same
     * kind of folder (two Flatpaks, each with config/retroarch): its id's
     * suffix ("emudeck": "retroarch-emudeck") and its name. 1 if it has one.
     * NULL, or 0: the folder's name. */
    int (*retroarch_label)(const char *root, char *label, size_t ln, char *name, size_t nn);
    /* Standalone emulators this console has, as a JSON array (detect.c), or NULL. */
    const char *emulator_catalog;
    /* plat_mounts_set works: an app can see another's folder through a mount
     * in its sandbox (bfs on the PS5 has no hard links or symlinks). */
    int can_mount;
    int detach;   /* main() must return to the loader: the app runs on a thread */
    int can_relaunch; /* plat_launch_elf works, so an update can restart in place */
    /* The payload updates itself from GitHub releases. Off where the app
     * carries the payload (PS5, Steam Deck): there the app is what's updated,
     * and the new one brings its payload along. */
    int self_update;
    /* The app in a release, "PPSA76677.zip", or with its version between
     * app_asset and app_asset_end ("RommDeck-", "-x86_64.AppImage"), and its
     * signed manifest. NULL where the app isn't updated from here. */
    const char *app_asset, *app_asset_end;
    const char *app_manifest, *app_manifest_sig;
    /* Fills a placeholder of the emulator catalog ("{rdhome}": where
     * RetroDECK keeps its games, which moves with it to the SD card) with
     * this machine's folder. 1 if it knows the name, 0 if not (the
     * placeholder stays, so that emulator isn't found). NULL: none. */
    int (*catalog_var)(const char *name, char *out, size_t n);
    /* Turns a folder an emulator names from inside its sandbox (a Flatpak's
     * /var/config) into the real one, for the emulator whose folder is root
     * (each Flatpak has its own /var/config). 1 if it did. NULL: paths are real. */
    int (*real_path)(const char *root, const char *path, char *out, size_t n);
    /* The app's name in messages ("RommDeck") and where its updates come
     * from ("GitHub"); NULL: "RommPS" and "your homebrew store". */
    const char *product;
    const char *update_source;
    /* Looks for the machine's folders again (an SD card mounted since, or
     * RetroDECK set up after this started): 1 if catalog_var's answers
     * changed. NULL: they never do. */
    int (*refresh)(void);
    /* Whether this starts with the machine some other way than the loader's
     * autostart (a systemd unit). NULL: through autostart_dir, as above. */
    int (*autostart_enabled)(void);
    /* What messages call this machine ("Deck": "this Deck") and the ones it
     * syncs with ("devices"); NULL: "console" and "consoles". */
    const char *here;
    const char *peers;
    /* The ES-DE installs here: each one's ROMs folder and the media folder
     * it shows artwork from (downloaded_media), up to max of them. Returns
     * how many. NULL: no ES-DE on this machine. */
    int (*esde_dirs)(char (*roms)[1024], char (*media)[1024], int max);
    /* The app runs the emulators, not this service: a systemd unit has no
     * screen to put them on (plat_play fills in what to run). */
    int app_plays;
} plat_info_t;

const plat_info_t *plat_info(void);

static inline const char *plat_product(void) { return plat_info()->product ? plat_info()->product : "RommPS"; }
/* What the service calls itself in messages: the product's name where it
 * has one (RommDeck, whose service has no name of its own to the user), else
 * "RomM Sync". */
static inline const char *plat_service_name(void) { return plat_info()->product ? plat_info()->product : "RomM Sync"; }
static inline const char *plat_here(void) { return plat_info()->here ? plat_info()->here : "console"; }
static inline const char *plat_update_source(void) {
    return plat_info()->update_source ? plat_info()->update_source : "your homebrew store";
}

/* Names the process, stops any older copy and raises privileges. 1 if another
 * copy is running and this one should quit, -1 on a problem, 0 otherwise. */
int plat_init(void);

/* Show a toast notification on screen (host: prints to stderr). */
void plat_notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Title id of the foreground app. 1 if one is running, 0 if not, -1 if unknown. */
int plat_running_title(char *title_id, size_t n);

/* Whether any process of the app with that title id runs, foreground or not
 * (a console resting with it open, where plat_running_title has none): 1 if
 * one does, 0 if none, -1 if unknown. */
int plat_app_alive(const char *title_id);

/* The console account in front: its id, the same as long as the account
 * exists, and its name. 1 if there's one, 0 while there's none (signing in, or
 * one account giving way to another), -1 where accounts aren't told apart. */
int plat_account(char *id, size_t n, char *name, size_t nn);

/* Every account on the console, signed in or not: up to max of them, "" for a
 * name it doesn't give. How many; 0 where accounts aren't told apart. */
typedef struct { char id[24], name[64]; } plat_person;
int plat_accounts(plat_person *out, int max);

/* Where config, state and logs are kept. */
const char *plat_data_dir(void);

/* CA bundle for libcurl, or NULL for the default. */
const char *plat_ca_bundle(void);

/* Removes the home-screen tile versions before 1.1.1 installed, when RommPS
 * is installed to take its place. */
void plat_remove_old_tile(void);

/* Whether the console has an app that speaks for RomM Sync (RommPS on the
 * PS5): then it tells the user what's going on, and RomM Sync keeps quiet. */
int plat_app_installed(void);
/* That app's version ("1.1.0"), or "" if it isn't installed or doesn't say. */
void plat_app_version(char *out, size_t n);

/* Hands a package on the console's own storage (a .pkg, by its full path) to
 * the console's installer, named as its downloads list will show it. 0 once
 * the console took it: it installs in the background from then on, and the
 * file has to stay until it's done. -1 with why in err, also where there's
 * no installer to hand it to (anything but the PS5).
 * Host: adds the path to <data>/installs, or fails with what <data>/install_fail says. */
int plat_install_package(const char *path, const char *name, char *err, size_t en);

/* Uninstalls one of the console's own games by its title id ("CUSA01728"):
 * the game goes, its saves stay. 0, or -1 with why in err (also where there's
 * nothing to ask: anything but the PS5).
 * Host: adds the id to <data>/uninstalls and removes its folder from ROMM_SYNC_APP_DIRS. */
int plat_uninstall_app(const char *title_id, char *err, size_t en);

/* Starts a payload through the console's loader on loopback, if can_relaunch.
 * The new copy
 * stops this one when it starts (plat_init). -1 with errno set on failure.
 * Host: writes <data>/launched.elf. */
int plat_launch_elf(const void *elf, size_t len);

/* A game to start (launch.h). */
typedef struct {
    const char *emulator, *name; /* the profile's id and its name */
    const char *root;
    const char *core, *cores_dir; /* RetroArch's core ("snes9x"), "" for other emulators */
    const char *system;           /* ES-DE's name for it ("snes") */
    const char *path;
    const char *title_id;         /* a PS Vita game's */
} plat_game;

/* Whether this emulator can be handed a game here; NULL: whether any can. */
int plat_can_play(const plat_game *g);
/* Starts it. 0 on success, with "argv" and "cwd" in run when the app has to
 * (app_plays); -1 with why in err. Host: writes <data>/played.json. */
int plat_play(const plat_game *g, cJSON *run, char *err, int en);
/* RommPS, back in front, unless something else is (-1). Host: writes <data>/app_shown. */
int plat_show_app(void);
/* Closes the app if it's the one open: 1 if it was, 0 if not. */
int plat_close_app(void);
/* The installed app, for an update to replace: its folder, or its AppImage.
 * 1, or 0 when there's none we can replace. */
int plat_app_place(char *out, size_t n);
/* Whether a running title is RommPS. */
int plat_is_app(const char *title_id);

/* A folder shown inside an app's sandbox while the app runs: "from" (a real
 * folder) mounted on "into" (relative to the sandbox: "app0/games" is what
 * the app sees as /app0/games), or on a real folder ("/data/PSXS5/games")
 * for an app that leaves its sandbox to read its files. */
typedef struct {
    char title[16];
    char name[64]; /* the emulator, for messages */
    char from[1024];
    char into[256];
} plat_mount;

/* Replaces the list of mounts. Each app's go on when it starts, before it
 * reads its folders, and come off the moment its process exits: one left on
 * when the system takes the sandbox down crashes the console. A list changed
 * while the app runs applies from its next launch. No-op unless can_mount. */
void plat_mounts_set(const plat_mount *mounts, int n);

/* Whether a folder has something mounted on it (one of plat_mounts_set's
 * on the real folder: what's in it then is another folder's). */
int plat_is_mount(const char *path);

/* The folder picker's shortcuts, the places worth going straight to (home,
 * cards, drives), each an absolute folder that's there now; the picker adds
 * "/" for everything else. Every platform names its own: there's no shared
 * default, because the last one was the PS5's and the Deck got it.
 * places[i] holds PATH_MAX_LEN (1024). How many it wrote, at most max. */
int plat_fs_places(char (*places)[1024], int max);

/* plat_info()->name. */
const char *plat_name(void);

/* The console's LAN address, or "". */
void plat_local_ip(char *buf, size_t n);

/* The name the console was given in its settings (Console Name), or "" when
 * it can't be read. ROMM_SYNC_CONSOLE_NAME stands in for it on the host. */
void plat_console_name(char *buf, size_t n);

/* One line for logs and diagnostics: firmware, and the process the payload
 * runs in. */
void plat_describe(char *buf, size_t n);

#endif
