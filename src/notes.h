/* Release notes in the app: every release's, from GitHub, and this version's
 * own from the build itself, so they're there without a connection and can be
 * shown once after an update. */
#ifndef ROMM_NOTES_H
#define ROMM_NOTES_H

#include "cJSON.h"

/* At startup, with the config loaded: whether this version is news here. */
void notes_init(void);
/* {current, fresh, loading, error, releases: [{version, date, notes}]}, newest
 * first. Asks GitHub in the background when the list is an hour old. */
cJSON *notes_status(void);
/* This version was just installed over an older one, and nobody read its notes yet. */
int notes_fresh(void);
void notes_seen(void);

#endif
