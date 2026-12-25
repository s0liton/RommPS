/* Starting a game from the app: which emulators here can be handed it, its
 * saves brought down first, then the emulator with the game.
 *
 * A game can be played in more than one way (two emulators, or two of
 * RetroArch's cores). The first is the one picked last time for that game,
 * else the one holding its newest save, else the system's main emulator. */
#ifndef ROMM_LAUNCH_H
#define ROMM_LAUNCH_H

#include "cJSON.h"

/* [{"id", "name"}], the best first; empty when nothing here can start it. */
cJSON *launch_ways(int rom_id);
/* Adds "play": true to each of a list's games ("id") that has a way. Nothing
 * on a machine where the service can't start them itself (the Deck's app does). */
void launch_mark(cJSON *games);

/* A game kept as a folder of several discs: [{"id", "name", "picked"}], the
 * discs it can be started from. "all" (first, when there's an .m3u) starts
 * them all, swapped in game; any other id is a disc under the game's folder.
 * picked: the one chosen last time. Empty for a game with one disc or none,
 * like a game whose discs are different games (Gran Turismo 2's Arcade and
 * Simulation) needs. */
cJSON *launch_discs(int rom_id);
/* Starts one: way is an id of launch_ways, "" for the best; disc one of
 * launch_discs, "" for the one picked last time (or the playlist, or the
 * first). back: the app comes back once the game is closed. 0 when it's on
 * its way (launch_status says how it goes), or -1 with why in err. */
int launch_start(int rom_id, const char *way, const char *disc, int back, char *err, int en);
/* {"state": "idle", "saves", "ready", "started" or "failed", "rom_id", "error",
 * "name"}. "ready" is for the app to run: "argv" and "cwd", given once. */
cJSON *launch_status(void);
/* A game is on its way, or was closed and the app isn't back yet. */
int launch_busy(void);
/* What's in front is neither the app nor the system's own (its Settings, the
 * store): 1 or 0, or -1 when there's something and no telling what. */
int launch_other_open(void);

#endif
