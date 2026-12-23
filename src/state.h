/* state.json: local games and their RomM ids, what was last synced, and open
 * conflicts. Hold state_lock() while using it. */
#ifndef ROMM_STATE_H
#define ROMM_STATE_H

#include "cJSON.h"

/* Sections, keyed by local path (bundles use "<folder>#<game id>"):
 *   roms       rom_id, name, profile, platform_dir, stems, fs_name, md5, game_id;
 *              with (a Switch update or DLC: the game it came with), gone_id
 *              (the game RomM let go, until the file is matched again),
 *              title_id (a Switch file's own, read from inside it when its
 *              name has none: an update's or DLC's tells it from a game)
 *   saves      rom_id, slot, hash, mtime, mtime_ns, size, save_id, synced_at
 *   states     rom_id, hash, mtime, mtime_ns, size, state_id, server_updated_at, synced_at
 *   memcards   card_id, hash, version_id, backed_up_at
 *   too_big    by save: hash, of the version RomM refused as too big (HTTP
 *              413), not sent again until the save changes. The limit the 413
 *              gave is in "server": upload_limit, upload_limit_at
 *   conflicts  rom_id, save_id, slot, reason, server_updated_at, server_hash, local_mtime
 *   save_ids   by game id: also, the other title ids its saves go by (bundle.also)
 *   unplaced   by bundle: save, "<save id>|<content hash>" of RomM's version
 *              that came down and turned out not to be the game's
 *   history    recent sync summaries, newest last */
int state_load(void);
int state_save(void);
void state_lock(void);
void state_unlock(void);

/* The sync records are the active user's (config.h, account). This puts the
 * ones before away under "users" and brings that account's back; games,
 * firmware and covers are everyone's and stay. The first account named takes
 * the records there are. Already that account's: nothing happens, so it's also
 * how a start after a power cut between saving the config and this catches
 * up. 1 if they changed hands. Take state_lock around it, and save. */
int state_set_user(const char *account);
/* Whose records these are, "" for nobody in particular. Under state_lock. */
void state_user(char *out, size_t n);

cJSON *state_section(const char *name);           /* object, created on demand */
cJSON *state_entry(const char *section, const char *key); /* NULL if missing */
cJSON *state_entry_ensure(const char *section, const char *key);
void state_entry_remove(const char *section, const char *key);
/* For many lookups in one section (scan_rom_dir looks up every game): the
 * records by a hash of their keys, so a lookup doesn't walk the whole section
 * as state_entry() does (25,000 games made each sync take ten minutes on a
 * PS5). Use it under state_lock(), like state_entry(). It builds itself again
 * when another thread took state_lock() since, or a record was removed or
 * moved here; a key it doesn't have is looked up the slow way (a record added
 * since). Records removed other than through these functions, on the same
 * thread, aren't noticed: don't keep an index across such code. */
typedef struct state_index state_index;
state_index *state_index_new(const char *section); /* NULL: out of memory */
cJSON *state_index_get(state_index *ix, const char *key); /* ix not NULL; NULL if missing */
void state_index_free(state_index *ix);
/* Records under from (games, saves, states, conflicts) follow it to to: a
 * folder that moved. How many moved; take state_lock around it. */
int state_rekey(const char *from, const char *to);
/* The same, for an emulator that moved its own folder: a record already at
 * the new name, or one whose file stayed at the old name, isn't moved. */
int state_rekey_moved(const char *from, const char *to);

/* Get and set values on an entry. */
void jset_num(cJSON *o, const char *k, double v);
void jset_str(cJSON *o, const char *k, const char *v);
double jget_num(const cJSON *o, const char *k, double def);
const char *jget_str(const cJSON *o, const char *k, const char *def);

void state_history_add(cJSON *summary); /* takes ownership, keeps last 30 */

#endif
