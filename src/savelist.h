/* Every save the emulators keep for whoever plays (#60): what saveswap.c moves
 * when the console changes hands. Only saves: a BIOS beside the memory cards,
 * or an installed game beside its save, is everyone's and stays. */
#ifndef ROMM_SAVELIST_H
#define ROMM_SAVELIST_H

/* Paths of files, and of folders to take whole. How many; -1 out of memory.
 * Not under config_lock or state_lock. savelist_free() them. */
int savelist(char ***out);
void savelist_free(char **list, int n);

#endif
