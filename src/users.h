/* Several people on one console (#60), when "Multiple user support"
 * is on: whoever is signed in on the console is the active user. The account
 * that turned it on is the first one: the saves there were are theirs, and
 * so are those of emulators that can't keep two people's apart. */
#ifndef ROMM_USERS_H
#define ROMM_USERS_H

#include "cJSON.h"

/* At the start, before anything syncs: settles a change of user cut short. */
void users_init(void);
/* From the main loop, every few seconds. title: the game in front, "" for none. */
void users_tick(const char *title);
/* Turns it on or off. 0, or -1 with why not in err. */
int users_enable(int on, char *err, int en);
/* While it's off, an account nobody has seen here opens RommPS: is it whose
 * RomM user this is? me: yes, and nothing changes. No: it's turned on, and
 * what's here stays with owner, the account that was here first ("" when it's
 * known, or the only other one). account: who was asked. 0, or -1 with why not. */
int users_answer(const char *account, int me, const char *owner, char *err, int en);
/* A first pairing, just made: it's the account's in front. */
void users_paired(void);
/* The setup: every account here with its RomM user, and every emulator here
 * with players of its own:
 * {"accounts": [{"id", "name", "romm", "playing", "first", "same"}],
 *  "emulators": [{"id", "name", "players": [{"id", "name", "account"}]}]}. */
cJSON *users_people(void);
/* What the setup found out, checked again here: {"owner": "<account>",
 * "same": ["<account>"], "players": {"<emulator>": {"<account>": "<player>"}}}.
 * Turns it on. All of it, or nothing and -1 with why not in err. */
int users_setup(const cJSON *j, char *err, int en);
/* The saves in place are about to change hands. */
int users_changing(void);
/* Someone else's saves and pairing are still in place: 1, and why in err. */
int users_waiting(char *err, int en);
/* Before a sync: the saves in place, what was synced before and the pairing
 * are all the same person's. 0, or -1 with why not in err: then nothing may
 * sync. Always 0 while multiple user support is off. */
int users_verify(char *err, int en);
/* {"supported", "on", "account", "id", "first", "waiting", "ask", "people"} (how many accounts) for the
 * status, and with ask, when nobody knows whose the RomM user is, "owners":
 * [{"id", "name"}], the accounts it can be. */
cJSON *users_status(void);

#endif
