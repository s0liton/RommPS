// RommPS: the setup, on the console. The same steps as the web page's wizard:
//
//   1. the RomM server's address, typed on the kit's on-screen keyboard;
//   2. the code to approve in RomM (its device pairing), until it's approved;
//   3. the emulators found on the console, then each system they play: which
//      one plays it when several can, and its folders (the ones found, or
//      folders the user picks);
//   4. what the first sync would do, and a word about backups;
//   5. when to sync, then the first sync.
//
// The step follows the payload: unpaired is step 1 or 2, paired but not set
// up is 3 onwards. Circle on step 3 goes back to step 1, for another server
// or the same one at a new address: the same one keeps its pairing, another
// is paired with.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rommps_app.hpp"
#include "rows.hpp"
#include "ui/components/keyboard.hpp"

#include <array>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace rommps
{

class SetupPage
{
  public:
    SetupPage();
    SetupPage(const SetupPage &) = delete;
    SetupPage &operator=(const SetupPage &) = delete;
    // Starts over from where the payload is (each time the setup appears).
    void enter();
    // Settings' Emulators: just this step, from the emulators set up now;
    // Save or Circle goes back to Settings.
    void edit_emulators();
    // Settings' Server connection: its address, pairing again and unpairing.
    // Circle goes back to Settings.
    void edit_connection();
    // RomM signed the console out: a new code to approve, at the address it
    // already has, then back to where the app was.
    void pair_again(App &app);
    // Paired before accounts were known, and several here: whose are the saves?
    // Asked each time RommPS opens until it's answered.
    void ask_who();
    // The Users page, from Settings or after the first setup.
    void set_up_people(App &app);
    bool editing() const { return editing_; }
    void update(App &app, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback);
    void draw(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, const App &app, float clock) const;
    // The hints for the step on screen.
    std::vector<hui::ui::Hint> hints() const;

  private:
    enum Step
    {
        kServer,
        kApprove,
        kEmulators,
        kPreview,
        kFinish,
        kWho, // an account that isn't linked yet: before the steps, or instead of them
        // The Users page (people_steps.cpp).
        kPeople, // the console's users, and each one's RomM user
        kPick,   // the RomM user for one of them
        kPlayers, // whose each emulator's players are
        kConnection // the server's address, its pairing: from Settings
    };
    struct System
    {
        std::string key, label; // label: the emulator, and its core when it has one
        std::vector<std::string> slugs; // every RomM slug it plays
    };
    // A system on the RomM server no emulator here plays: off, or the folders picked for it.
    struct Own
    {
        std::vector<std::string> slugs;
        std::string name;
        int games = -1; // the server's count, -1 for an emulator's system
        bool on = false;
        std::string folder[3]; // games, saves, states
        std::string id;        // for an emulator with no preset: its profile, "<emulator>-<system>"
    };
    struct Emulator
    {
        std::string root, name, kind, id;
        std::vector<std::string> cores;
        std::vector<System> systems;
        bool on = true;
        std::string sync = "all"; // its save sync: "all", "saves" (no states) or "off"
        bool ready = true; // false: found, no preset yet (set up by its folders, like a system with no emulator)
        std::string note;
        // Its folders for each system when left as they are (detection's
        // "dirs"): games, saves, states; and which it doesn't let you change.
        std::map<std::string, std::array<std::string, 3>> dirs;
        std::map<std::string, int> games; // games already in its folder, by system
        std::set<std::string> fixed; // "rom_dir", "save_dir", "state_dir"
        std::set<std::string> no_saves; // its systems that keep no saves at all (the preset's "no_saves")
        bool ps2_game_saves = false; // RomM Sync gives each PS2 game its own card (PS5SX2: save_layout "ps2")
    };
    // What a row of the emulator step does.
    struct RowRef
    {
        enum Kind
        {
            kNone,
            kEmulator,
            kEmuSync, // an emulator's save sync (unused since save sync is per platform)
            kSysSync, // a platform's save sync
            kMain,
            kAlso,
            kPs2,
            kOwn,
            kOwnFolder,
            kFolders,   // a system's folders in an emulator: as found, or picked
            kSysFolder, // one of them (emulator: 0 games, 1 saves, 2 states)
            kOwnMove,   // an extra's games of its own: to the main emulator
            kOwnDelete, // or deleted
            kContinue
        } kind = kNone;
        int emulator = -1; // or, for kOwnFolder, which folder (0 games, 1 saves, 2 states)
        std::string key, root;
    };
    struct Option
    {
        std::string root, label;
        bool retroarch = false;
    };
    struct Conflict
    {
        std::string key;
        std::vector<Option> options;
    };
    struct Preview
    {
        bool loaded = false, loading = false;
        std::string error;
        int games = 0, saves = 0, up = 0, down = 0, both = 0, in_sync = 0;
    };

    void go(Step step);
    void follow_status(App &app);
    // The address typed is tried as the paired server's new one.
    void move_server(App &app);
    void update_server(App &app, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback);
    void update_emulators(App &app, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback);
    void update_preview(App &app, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback);
    void update_finish(App &app, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback);
    std::vector<Row> connection_rows(const App &app) const;
    void update_connection(App &app, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback);
    void update_who(App &app, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback);
    // What kWho asks: whose the saves here are, or the RomM user of an account
    // that has none.
    enum Question
    {
        kWhose,
        kLink,
        kGettingReady // the other account's saves are being put away
    };
    Question question(const App &app) const;
    std::vector<Row> who_rows(const App &app, std::vector<std::string> *ids = nullptr) const;

    // The Users page (people_steps.cpp).
    struct Person
    {
        std::string id, name, romm; // romm: their RomM user, "" when not linked
    };
    struct Player
    {
        std::string id, name, account; // account: whose it is, as far as the emulator says or somebody picked
    };
    struct PlayerSet // an emulator with players of its own
    {
        std::string id, name, system; // system: the console it plays, "Switch" or "Xbox 360"
        std::vector<Player> players;
        std::map<std::string, std::string> picks; // account -> player
    };
    bool people_step() const { return step_ > kWho && step_ < kConnection; }
    void load_people(App &app);
    void suggest_players();
    void step_player(PlayerSet &set, const std::string &account, int step);
    const Person *person(const std::string &id) const;
    std::string player_name(const PlayerSet &set, const std::string &account) const;
    std::string players_body() const; // what /api/users/players takes
    // One account's choices, and what each is: "n" link a RomM user, "x" unlink.
    std::vector<Row> romm_rows(const std::string &account, std::vector<std::string> *ids) const;
    void choose_romm(App &app, const std::string &account, const std::string &id);
    std::vector<Row> people_rows(const App &app, std::vector<std::string> *ids = nullptr) const;
    void update_people(App &app, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback);
    void draw_people(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, const App &app, float clock) const;
    void leave_people();
    void load_emulators(App &app);
    // Whether each extra plays the main emulator's games through a mount, or
    // why not (/api/paths), by "system|root".
    void load_mounts(App &app);
    void load_preview(App &app);
    std::vector<Conflict> conflicts() const; // systems several emulators on play
    std::vector<Conflict> systems() const;   // every system an emulator on plays, by name
    // The root of the emulator that keeps a system: the one picked ("" when
    // it's off), else RetroArch, else the first.
    std::string chosen(const Conflict &conflict) const;
    // Whether an emulator plays a system, as the main one or an extra.
    bool used(const Emulator &e) const;
    // Rows above the emulators': their heading, or a message instead of them.
    int lead() const { return 1; }
    std::vector<Row> emulator_rows(const App &app, std::vector<RowRef> *refs = nullptr) const;
    // Settings' Emulators: what Save sends, whether it differs from what was
    // saved, and saving it.
    std::string save_body() const;
    bool dirty() const;
    void save_emulators(App &app, hui::ui::Feedback &feedback);
    // Leaving with changes not saved: Save, Discard or Keep editing.
    std::vector<Row> leave_rows() const;
    // ids: what each row is (the steps' rows depend on save_sync_).
    std::vector<Row> preview_rows(std::vector<int> *ids = nullptr) const;
    std::vector<Row> finish_rows(std::vector<int> *ids = nullptr) const;
    bool has_ps2() const;
    bool has_ps2_game_saves() const;
    // The server's systems no ticked emulator plays, in the server's order.
    std::vector<std::string> uncovered() const;
    // The folder picker (/api/fs), for one of a system's folders.
    void open_picker(App &app, const std::string &key, int which, const std::string &root = "");
    void browse(App &app, const std::string &path);
    void update_picker(App &app, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback);
    void draw_picker(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, float clock) const;

    void draw_steps(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look) const;
    void draw_server(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, const App &app,
                     float clock) const;
    void draw_approve(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, const App &app,
                      float clock) const;
    void draw_heading(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, const char *title,
                      const std::string &text) const;

    struct MountStatus
    {
        bool mounted = false;
        std::string note;
        int own = 0; // games of its own in the way
    };
    std::map<std::string, MountStatus> mounts_;
    // Each system's memory card method (/api/paths): "shared" or "per_game",
    // and why an emulator's cards don't sync (it keeps the other).
    struct CardMethod
    {
        std::string method;
        std::string note;
    };
    std::map<std::string, CardMethod> cards_;
    std::string confirm_delete_; // "system|root" after the first Cross on Delete

    Step step_ = kServer;
    float step_age_ = 0.0f;
    RowList rows_;
    bool busy_ = false; // a step's request is out
    std::string error_;

    // 1-2
    hui::ui::Keyboard keys_;
    std::string url_;
    bool url_known_ = false;
    bool tls_verify_ = true;
    bool changing_ = false; // paired, and back at steps 1-2 for another server

    // 3
    std::vector<Emulator> emulators_;
    bool emulators_loaded_ = false;
    float retry_in_ = 0.0f; // after an error: looking again (the service may have been restarting)
    std::map<std::string, std::string> choices_; // system key -> the root of its main emulator ("": off)
    std::map<std::string, std::string> sync_;    // system key -> its save sync: "all", "saves" or "off"
    std::string expanded_;                       // the system whose details show
    int focus_expander_ = 0;                     // the focused row's chevron (for the hint): 0, 1 closed, 2 open
    std::map<std::string, std::set<std::string>> also_; // system key -> roots of its extra emulators
    // Folders picked for a system in an emulator, instead of the ones found:
    // system key -> emulator root -> games, saves, states ("" keeps that one).
    std::map<std::string, std::map<std::string, std::array<std::string, 3>>> custom_dirs_;
    bool editing_ = false;
    bool repairing_ = false; // editing_, and it's the pairing that's asked for again
    bool connection_ = false; // editing_ came from the connection page: Circle goes back there
    bool other_server_ = false; // another RomM answered at the address typed: the next press pairs with it
    bool unpair_armed_ = false; // Unpair pressed once
    std::string saved_;      // save_body() + ps2_cards_ as last saved (Settings' Emulators)
    bool leaving_ = false;   // asking whether to save before going back
    RowList leave_list_;
    std::string ps2_cards_ = "per_game";
    std::map<std::string, Own> own_;    // by system key (first slug)
    // Each platform's logo (texture, width over height) for the emulator rows,
    // asked for in update, where the app can fetch them.
    std::map<std::string, std::pair<std::uint32_t, float>> logos_;
    std::vector<std::string> own_order_; // the server's order
    std::vector<std::string> manual_;    // own_ keys of emulators with no preset, in the order found
    bool picking_ = false;
    std::string pick_key_;
    std::string pick_root_; // set: the folder is for custom_dirs_[pick_key_][pick_root_], not own_
    int pick_which_ = 0;
    std::string fs_path_, fs_parent_;
    std::vector<std::string> fs_folders_;
    bool fs_loading_ = false;
    std::string fs_error_;
    RowList pick_rows_;

    // The Users page
    std::vector<Person> people_;
    std::vector<PlayerSet> player_sets_;
    std::string me_;       // the account whose saves are in place
    bool all_ = true;      // it can give everyone their player, not only itself
    bool people_loaded_ = false, people_loading_ = false;
    bool unlink_armed_ = false; // Unlink pressed once
    // Accounts in emulators: the picks as the page opened with them, and
    // whether Back with changes is asking Save, Discard or Keep editing.
    std::vector<std::map<std::string, std::string>> picks_opened_;
    bool asking_leave_ = false;
    bool players_changed() const;
    void restore_players();
    std::string pick_for_; // kPick: whose RomM user
    bool showing_code_ = false; // somebody's code to approve
    std::string link_for_, link_key_; // whose, and what the service calls them in the pairing
    std::string set_up_as_;   // who was signed in when it was opened

    // Before the steps
    bool asking_ = false; // kWho over a console that's set up (ask_who)
    bool linking_ = false; // the code is for one more account, not for the console
    bool later_ = false;  // None: their saves stay here

    // 4
    Preview preview_;
    bool backed_up_ = false;
    bool save_sync_ = true; // false: RomM only as a game source, the sync steps skipped

    // 5
    Config finish_;
    bool finish_known_ = false;
#if defined(ROMMPS_DECK)
    bool steam_armed_ = false; // Add to Steam pressed once: the next press restarts Steam
#endif
};

} // namespace rommps
