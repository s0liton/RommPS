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

/* Starts one: way is an id of launch_ways, "" for the best. back: the app
 * comes back once the game is closed. 0 when it's on its way (launch_status
 * says how it goes), or -1 with why in err. */
int launch_start(int rom_id, const char *way, int back, char *err, int en);
/* {"state": "idle", "saves", "ready", "started" or "failed", "rom_id", "error",
 * "name"}. "ready" is for the app to run: "argv" and "cwd", given once. */
cJSON *launch_status(void);

#endif
