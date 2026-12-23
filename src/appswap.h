/* Putting a new version of the app in place of the installed one (update.c):
 * RommPS's folder on a PS5, RommDeck's AppImage on a Steam Deck.
 *
 * A folder goes file by file: the console keeps the app's folder mounted, so
 * a new folder with the old one's name would never be looked at. A list is
 * kept while it happens, and a power cut halfway is made up for at the next
 * start. Files the new version doesn't have stay: the app keeps its shader
 * cache and its settings in there. */
#ifndef ROMM_APPSWAP_H
#define ROMM_APPSWAP_H

#include <stddef.h>

/* Unpacks the app's zip in the data folder, and checks it's the app, whole,
 * with the service of version want inside. 0, or -1 and why. */
int appswap_unpack(const char *zip, const char *want, char *err, int en);
/* The service the unpacked app brings, malloc'd. */
unsigned char *appswap_service(size_t *len);
/* The unpacked app, of that version, over the one in dest. */
int appswap_folder(const char *dest, const char *version, char *err, int en);
/* One file (an AppImage) over another; from is used up. */
int appswap_file(const char *from, const char *dest, char *err, int en);
/* Finishes a swap that was cut short, or drops it when the app is newer by
 * now, and clears up. -1 when it's still half done, and why. */
int appswap_finish(char *err, int en);
/* The same, at startup. */
void appswap_resume(void);

#endif
