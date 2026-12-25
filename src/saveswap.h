/* Several people on one console (#60): an emulator that keeps one save folder
 * for everybody has the active user's saves in it, and everyone else's wait in
 * <data>/users/<account>/saves/<the full path they came from>.
 *
 * A swap is written down before the first file moves (<data>/users/swap.json)
 * and counts from the moment the config names the new user: cut short before
 * that, everything goes back; after it, nothing is left to do but tidy.
 * Nothing is ever deleted or written over: a file in the way that no list
 * knows is set aside in <data>/users/kept/. Whose saves are in place is written
 * down too (<data>/users/here), apart from the config: syncs compare the two. */
#ifndef ROMM_SAVESWAP_H
#define ROMM_SAVESWAP_H

#include <stddef.h>

/* Puts from's saves (paths: files, or folders taken whole) away and brings
 * to's back, then calls commit, which makes to the active user in the config
 * and returns 0 once that's saved. The caller makes sure nothing reads or
 * writes the saves meanwhile: no emulator, no sync.
 * Refused (-1) when the saves in place are known not to be from's.
 * 0: done. -1: it couldn't, and everything is as it was. -2: it couldn't, and
 * not everything went back: nothing may sync until saveswap_recover() has. */
int saveswap_run(const char *from, const char *to, char *const *paths, int n, int (*commit)(void *), void *ctx);

/* A swap was cut short, and saveswap_recover() has to settle it first. */
int saveswap_pending(void);
/* active: the account the config names. 0 once it's settled (or nothing was
 * pending), -1 if something still can't be moved: try again later. */
int saveswap_recover(const char *active);

/* Before the first sync after a change of hands: anything of the one who
 * left that's back in an emulator's folder is set aside, never synced or
 * shared as the new one's. How many were found. */
int saveswap_audit(void);

/* The account whose saves are in place, "" when that was never written down. */
void saveswap_here(char *out, size_t n);
/* Says so, where nothing has moved yet. 0, or -1 when it couldn't be written. */
int saveswap_set_here(const char *account);

/* Where path goes while account isn't playing. 0, or -1 when it's too long. */
int saveswap_away(char *out, size_t n, const char *account, const char *path);
/* account has that file or folder put away. */
int saveswap_has(const char *account, const char *path);

/* account has played here and left, its saves with it. */
int saveswap_left(const char *account);

/* Deletes all that account has put away. Not while it plays, or in a swap. */
void saveswap_forget(const char *account);

/* Tests: called before each step that touches the disk; non-zero makes that
 * step fail. */
extern int (*saveswap_test_step)(void);

#endif
