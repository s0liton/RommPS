/* config.json */
#ifndef ROMM_CONFIG_H
#define ROMM_CONFIG_H

#include "cJSON.h"

typedef enum { CONFLICT_ASK, CONFLICT_NEWEST, CONFLICT_LOCAL, CONFLICT_SERVER } conflict_policy;

typedef struct {
    char server_url[512];     /* https://romm.example.com (no trailing slash) */
    char token[256];          /* rmm_... client API token */
    char device_id[64];       /* RomM device UUID */
    char device_name[64];     /* what this console is called on RomM and in names it uploads */
    int device_name_auto;     /* device_name follows the console's own name (saved as "") */
    char romm_device_name[64]; /* the name RomM has for the device, last we told it */
    char client_device_identifier[40]; /* sent when pairing */
    char username[64];
    char user_id[24]; /* RomM's id for that user, which a rename leaves alone; "" on a pairing from before it was kept */
    int tls_verify;
    char client_cert[256];          /* mTLS .p12, relative to the data folder (or absolute); "" for none */
    char client_cert_password[256]; /* its password, kept like the token */
    int web_port;

    int sync_interval_min;    /* periodic sync, 0 = off */
    int sync_on_game_exit;
    int sync_on_game_start;
    int save_sync;            /* 0: RomM only as a game source, no save or state sync */
    int sync_on_change;       /* upload saves as soon as they change */
    int exit_delay_sec;
    int sync_states;          /* 0 off, 1 upload, 2 upload and download */
    int notify;
    int update_check;         /* look for new releases once a day */
    int keep_backups;         /* local copies kept per save */
    int server_versions;      /* versions RomM keeps per save, 0 keeps all */
    int download_concurrency; /* library downloads running at once */
    conflict_policy conflicts;
    char slot[32];            /* RomM save slot */

    cJSON *profiles;
    int profiles_custom;      /* 0: built-in profiles, not written to config.json */
    int setup_complete;       /* background syncs wait for the setup wizard */
    char ps2_cards[16];       /* PS2's memory card method: "per_game", "shared" or "" (as its emulator keeps them) */
    int ps2_cards_checked;    /* memcard_keep_shared ran: from 1.4.0, one card per game is the default */
    char ui_theme[24];        /* web UI theme id (ui/themes/<id>.css) */
    int cover_cache;          /* keep every game's cover on the console (covers.h) */
    int esde_media;           /* give ES-DE the artwork of the games we download (esde.h) */
    char server_version[32];

    /* Several people on one console (#60). token, device_id, username,
     * user_id, client_device_identifier and romm_device_name above are always
     * the active user's: the console account in account, "" until a second one
     * matters. Everyone else waits in users, by account, with the same keys;
     * one with no token plays here and has no RomM user. */
    char account[24];
    char account_name[64];
    char first_account[24]; /* who had this console before there were others (users.h) */
    int multi_user;         /* a second account has played here: each one's saves apart (users.h) */
    /* Accounts that chose a RomM user another account has: {"<account>": "<that
     * account>"}. They play with its saves. NULL or an object. */
    cJSON *shares;
    cJSON *users; /* NULL or an array */
    /* Which of an emulator's own players is whose, as the setup was told:
     * {"<profile id>": {"<account>": "<player>"}}. NULL or an object. */
    cJSON *players;
    /* The same, for who has played as theirs since it was given to them. Until
     * then it waits among the first account's. Where players are only numbers,
     * the first account's next "player 1" is somebody else (profiles.c). */
    cJSON *players_had;
} config_t;

extern config_t g_cfg;

void config_lock(void);
void config_unlock(void);

int config_load(void);  /* loads or creates defaults */
/* The memory card method chosen for a system ("per_game", "shared"), or ""
 * for the one its main emulator keeps (profiles.c). Caller holds the lock. */
const char *config_card_mode(const char *system);
int config_save(void);

/* The config as JSON, with or without the token. */
cJSON *config_to_json(int include_secrets);
/* Applies the settings the UI is allowed to change. */
void config_apply_json(const cJSON *j);

const char *conflict_policy_name(conflict_policy p);
/* The paired server is at least this version. */
int config_server_at_least(int major, int minor, int patch);
int config_is_paired(void);

/* The three below: caller holds the lock and saves. Whoever has been using
 * this console is that account from here on; nothing else changes. */
void config_bind_account(const char *account, const char *name);
/* Makes that account the active user: the one before is put away, and this
 * one's pairing comes back, or none on its first time. 1 if it changed. The
 * sync records go with it: state_set_user() right after saving. */
int config_switch_account(const char *account, const char *name);
/* Another account here is paired as this RomM user: 1, and its name. */
int config_user_taken(const char *user_id, char *name, size_t n);
/* Another account's record in users, made (with a device identifier of its
 * own) when there's none. Not for the active one. NULL when out of memory. */
cJSON *config_parked(const char *account, const char *name);
/* The player account picked in that emulator, "" for none. */
const char *config_player(const char *profile_id, const char *account);
/* The account whose saves and RomM user it plays with: its own, unless it
 * chose another's. */
const char *config_plays_as(const char *account);
void config_share(const char *account, const char *with); /* with "": its own again */
void config_unshare_all(const char *with);
/* Everything kept for an account that isn't playing. */
void config_forget_account(const char *account);
/* account has had its turn as the player it was given. */
int config_player_had(const char *profile_id, const char *account);
/* Its turn is now: every player it was given is with it from here on. */
void config_players_take(const char *account);
/* The name an account had when it last played; as it was when not known. */
void config_account_name(const char *account, char *out, size_t n);
/* Whether anyone but the active user has a pairing here. */
int config_others_paired(void);

#endif
