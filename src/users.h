/* Several people on one console (#60): whoever is signed in on it is the
 * active user, with their own saves in the emulators and their own RomM user.
 * It starts by itself the first time a second account signs in. The saves
 * that were there stay with the account they're linked to, the first one, and
 * so do those of emulators that can't keep two people's apart. An account
 * nobody has linked starts with none, and what it saves stays on the console. */
#ifndef ROMM_USERS_H
#define ROMM_USERS_H

#include "cJSON.h"

/* At the start, before anything syncs: settles a change of user cut short. */
void users_init(void);
/* From the main loop, every few seconds. title: the game in front, "" for none. */
void users_tick(const char *title);
/* Paired before accounts were known, on a console with several: whose the
 * saves here are ("ask" in the status). 0, or -1 with why not in err. */
int users_owner(const char *account, char *err, int en);
/* A first pairing, just made: it's the account's in front. */
void users_paired(void);
/* Every account here with its RomM user, and every emulator here with players
 * of its own:
 * {"me", "all", "accounts": [{"id", "name", "romm", "shares", "playing"}],
 *  "emulators": [{"id", "name", "players": [{"id", "name", "account", "away"}]}]}.
 * shares: the account whose RomM user and saves it plays with, "" for its
 * own. all: whoever plays (me) is the first account, and can give everyone
 * their player. */
cJSON *users_people(void);
/* account plays with the RomM user and saves of with, or with "" its own
 * again. Its own link comes from pair_start_for(). */
int users_link(const char *account, const char *with, char *err, int en);
/* Takes an account off the console: its link, its records, and the saves of
 * its that are put away. The one playing keeps the saves in the emulators. */
int users_unlink(const char *account, char *err, int en);
/* Whose an emulator's players are: {"<emulator>": {"<account>": "<player>"}},
 * all of them from the first account, their own from anybody else. All of it,
 * or nothing and -1 with why not in err. */
int users_players(const cJSON *players, char *err, int en);
/* The saves in place are about to change hands. */
int users_changing(void);
/* Someone else's saves and pairing are still in place: 1, and why in err. */
int users_waiting(char *err, int en);
/* Before a sync: the saves in place, what was synced before and the pairing
 * are all the same person's. 0, or -1 with why not in err: then nothing may
 * sync. Always 0 before a second account played. */
int users_verify(char *err, int en);
/* {"supported", "on", "account", "id", "waiting", "ask", "people"} (how many
 * accounts) for the status. */
cJSON *users_status(void);

#endif
