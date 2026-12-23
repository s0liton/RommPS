/* Pairing with a RomM server. */
#ifndef ROMM_PAIR_H
#define ROMM_PAIR_H

#include "cJSON.h"

/* Shows a code to approve in RomM. */
int pair_start(const char *server_url, char *err, int en);
/* The same for another account of the console, with the server everyone's on:
 * it waits in the config until they play. Multiple user support only. */
int pair_start_for(const char *account, const char *name, char *err, int en);
/* Uses a pairing code from RomM's Client API Tokens page. */
int pair_with_code(const char *server_url, const char *code, char *err, int en);
/* Gives up a pairing still waiting for RomM's approval; the one in place stays. */
void pair_cancel(void);
void pair_forget(void);
/* The same RomM server at another address: the pairing moves there, nothing is
 * paired or matched again. tls_verify: 0 or 1 to set it as well, -1 to leave
 * it. -1 when the address can't be used, -2 when another server answers there,
 * -3 while something is syncing or downloading (nothing changes in any of them). */
int pair_move(const char *server_url, int tls_verify, char *err, int en);
/* A sync is running, or a download is queued or running: no move for now. */
int pair_move_busy(void);
cJSON *pair_status(void);

#endif
