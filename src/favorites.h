/* The user's favorites: RomM keeps them as one of their collections, marked
 * as the favorite one. */
#ifndef ROMM_FAVORITES_H
#define ROMM_FAVORITES_H

#include "cJSON.h"

/* {"collection": its id ("" before there is one), "ids": [...]}, or NULL with
 * err set. status gets RomM's answer: 403 when the pairing can't read them. */
cJSON *favorites_list(long *status, char *err, int en);
/* Puts a game in or takes it out, making the collection the first time. 0, or
 * -1 with err set, and status 403 when the pairing isn't allowed to. */
int favorites_set(int rom_id, int on, long *status, char *err, int en);

#endif
