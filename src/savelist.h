/* Every save the emulators keep for whoever plays (#60): what saveswap.c moves
 * when the console changes hands. Only saves: a BIOS beside the memory cards,
 * or an installed game beside its save, is everyone's and stays. */
#ifndef ROMM_SAVELIST_H
#define ROMM_SAVELIST_H

#include <stddef.h>

/* Paths of files, and of folders to take whole, for a change of hands to that
 * account. How many; -1 out of memory. A player who waits here for its own
 * account isn't in it. When that's neither who leaves nor to, via is one such
 * account ("" for none): the saves go by way of it, or to would find them.
 * Not under config_lock or state_lock. savelist_free() them. */
int savelist(char ***out, const char *to, char *via, size_t n);
void savelist_free(char **list, int n);

#endif
