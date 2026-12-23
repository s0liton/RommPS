/* Several people on one console (#60), when "Separate saves for each account"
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
/* The saves in place are about to change hands. */
int users_changing(void);
/* Someone else's saves and pairing are still in place: 1, and why in err. */
int users_waiting(char *err, int en);
/* {"supported", "on", "account", "first", "waiting"} for the status. */
cJSON *users_status(void);

#endif
