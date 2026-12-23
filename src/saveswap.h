/* Several people on one console (#60): an emulator that keeps one save folder
 * for everybody has the active user's saves in it, and everyone else's wait in
 * <data>/users/<account>/saves/<the full path they came from>.
 *
 * A swap is written down before the first file moves (<data>/users/swap.json)
 * and counts from the moment the config names the new user: cut short before
 * that, everything goes back; after it, nothing is left to do but tidy.
 * Nothing is ever deleted or written over: a file in the way that no list
 * knows is set aside in <data>/users/kept/. */
#ifndef ROMM_SAVESWAP_H
#define ROMM_SAVESWAP_H

/* Puts from's saves (paths: files, or folders taken whole) away and brings
 * to's back, then calls commit, which makes to the active user in the config
 * and returns 0 once that's saved. The caller makes sure nothing reads or
 * writes the saves meanwhile: no emulator, no sync.
 * 0: done. -1: it couldn't, and everything is as it was. -2: it couldn't, and
 * not everything went back: nothing may sync until saveswap_recover() has. */
int saveswap_run(const char *from, const char *to, char *const *paths, int n, int (*commit)(void *), void *ctx);

/* A swap was cut short, and saveswap_recover() has to settle it first. */
int saveswap_pending(void);
/* active: the account the config names. 0 once it's settled (or nothing was
 * pending), -1 if something still can't be moved: try again later. */
int saveswap_recover(const char *active);

/* Tests: called before each step that touches the disk; non-zero makes that
 * step fail. */
extern int (*saveswap_test_step)(void);

#endif
