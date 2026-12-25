/* Web UI and its JSON API. */
#ifndef ROMM_WEB_H
#define ROMM_WEB_H

#include <stddef.h>
#include <time.h>

int web_start(int port);

/* Foreground title shown on the status page. */
void web_set_foreground(const char *title_id);

/* A web address on this machine (loopback only) that serves the file at
 * path, ranges included, for the console's own installer. 0, or -1 when the
 * web server isn't up. */
int web_offer_file(const char *path, char *url, size_t n);

/* How much of an offered file has gone out (every range added up), and when
 * the last of it did. -1 for a file that isn't on offer (since this start). */
int web_offer_progress(const char *path, long long *sent, time_t *last);

/* 1 once after the listener had to be reopened (e.g. after rest mode), else 0. */
int web_take_reopened(void);

#endif
