// RommPS: the Users page. The console's users on the left, each one's RomM
// user on the right, and which of each emulator's own accounts is theirs. Part
// of the setup's page. One console account, one RomM user, one account in each
// emulator, nobody shares. RomM won't tell a paired device who its users are,
// so linking one means approving a code on RomM.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "setup_page.hpp"

#include "cJSON.h"
#include "touch.hpp"
#include "core/tween.hpp"

#include <algorithm>
#include <memory>
#include <strings.h>

namespace rommps
{

namespace
{

namespace tween = hui::tween;
using hui::Action;
using hui::audio::Cue;
using hui::gfx::Rect;
using Json = std::unique_ptr<cJSON, void (*)(cJSON *)>;

const Rect kRows{64, 400, 1792, 540};

const char *str(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}
bool flag(const cJSON *o, const char *key)
{
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, key));
}
bool same_name(const std::string &a, const std::string &b)
{
    return !a.empty() && strcasecmp(a.c_str(), b.c_str()) == 0;
}

} // namespace

const SetupPage::Person *SetupPage::person(const std::string &id) const
{
    for (const Person &p : people_)
        if (p.id == id)
            return &p;
    return nullptr;
}

static std::string shown(const std::string &id, const std::string &name)
{
    return name.empty() ? "Account " + id : name;
}

void SetupPage::set_up_people(App &app)
{
    editing_ = true;
    repairing_ = asking_ = changing_ = linking_ = showing_code_ = people_loaded_ = false;
    people_.clear();
    player_sets_.clear();
    error_.clear();
    set_up_as_ = app.status().account_id;
    go(kPeople);
    load_people(app);
}

void SetupPage::leave_people()
{
    showing_code_ = editing_ = false;
    go(kServer); // where the setup starts, should it be needed again
}

void SetupPage::load_people(App &app)
{
    people_loading_ = true;
    app.get("/api/users/people", [this](const Response &r) {
        people_loading_ = false;
        Json j(r.ok() ? r.json() : nullptr, cJSON_Delete);
        if (!j)
        {
            retry_in_ = 3.0f;
            if (people_step() || step_ == kWho)
                error_ = r.message();
            return;
        }
        people_loaded_ = true;
        me_ = str(j.get(), "me");
        all_ = flag(j.get(), "all");
        const cJSON *e, *p;
        people_.clear();
        cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(j.get(), "accounts"))
            people_.push_back({str(e, "id"), plain_text(str(e, "name")), plain_text(str(e, "romm"))});
        player_sets_.clear();
        cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(j.get(), "emulators"))
        {
            PlayerSet set;
            set.id = str(e, "id");
            set.name = plain_text(str(e, "name"));
            set.system = plain_text(str(e, "system"));
            cJSON_ArrayForEach(p, cJSON_GetObjectItemCaseSensitive(e, "players"))
                set.players.push_back({str(p, "id"), plain_text(str(p, "name")), str(p, "account")});
            if (!set.players.empty())
                player_sets_.push_back(std::move(set));
        }
        suggest_players();
        picks_opened_.clear();
        for (const PlayerSet &set : player_sets_)
            picks_opened_.push_back(set.picks);
    });
}

// Anything picked since the page opened that isn't saved yet. None and an
// untouched slot are the same thing.
bool SetupPage::players_changed() const
{
    if (picks_opened_.size() != player_sets_.size())
        return false;
    const auto same = [](const std::map<std::string, std::string> &a, const std::map<std::string, std::string> &b) {
        for (const auto &[account, id] : a)
            if (const auto it = b.find(account); id != (it == b.end() ? std::string() : it->second))
                return false;
        return true;
    };
    for (std::size_t i = 0; i < player_sets_.size(); ++i)
        if (!same(player_sets_[i].picks, picks_opened_[i]) || !same(picks_opened_[i], player_sets_[i].picks))
            return true;
    return false;
}

void SetupPage::restore_players()
{
    for (std::size_t i = 0; i < player_sets_.size() && i < picks_opened_.size(); ++i)
        player_sets_[i].picks = picks_opened_[i];
}

// Where to start from: whose the emulator says a player is, or somebody picked
// before. Where nobody has, a player named like the account or its RomM user,
// and the only one there is for whoever has the saves here.
void SetupPage::suggest_players()
{
    for (PlayerSet &set : player_sets_)
    {
        set.picks.clear();
        std::set<std::string> taken;
        const auto pick = [&](const std::string &account, const Player &player) {
            if (set.picks.count(account) || taken.count(player.id))
                return;
            set.picks[account] = player.id;
            taken.insert(player.id);
        };
        for (const Player &player : set.players)
            if (person(player.account))
                pick(player.account, player);
        if (!set.picks.empty())
            continue;
        for (const Person &one : people_)
            for (const Player &player : set.players)
                if (same_name(player.name, one.name) || same_name(player.name, one.romm))
                    pick(one.id, player);
        if (set.players.size() == 1 && person(me_))
            pick(me_, set.players[0]);
    }
}

// The next player nobody else has, or none.
void SetupPage::step_player(PlayerSet &set, const std::string &account, int step)
{
    std::vector<std::string> free{""};
    for (const Player &player : set.players)
    {
        // One that's put away with its account is nobody else's to have.
        bool taken = player.id.find('@') != std::string::npos && player.account != account;
        for (const auto &[who, id] : set.picks)
            if (person(who) && who != account && id == player.id)
                taken = true;
        if (!taken)
            free.push_back(player.id);
    }
    const auto now = std::find(free.begin(), free.end(), set.picks[account]);
    const int n = static_cast<int>(free.size());
    const int at = now == free.end() ? 0 : static_cast<int>(now - free.begin());
    set.picks[account] = free[static_cast<std::size_t>((at + (step < 0 ? n - 1 : 1)) % n)];
}

std::string SetupPage::player_name(const PlayerSet &set, const std::string &account) const
{
    const auto it = set.picks.find(account);
    if (it == set.picks.end() || it->second.empty())
        return "None";
    for (const Player &player : set.players)
        if (player.id == it->second)
            return player.name.empty() ? "Player " + player.id : player.name;
    return "None";
}

std::string SetupPage::players_body() const
{
    Json body(cJSON_CreateObject(), cJSON_Delete);
    cJSON *players = cJSON_AddObjectToObject(body.get(), "players");
    for (const PlayerSet &set : player_sets_)
    {
        cJSON *picks = cJSON_AddObjectToObject(players, set.id.c_str());
        for (const auto &[account, id] : set.picks)
            if (person(account) && !id.empty() && (all_ || account == me_))
                cJSON_AddStringToObject(picks, account.c_str(), id.c_str());
    }
    char *text = cJSON_PrintUnformatted(body.get());
    std::string out = text ? text : "{}";
    cJSON_free(text);
    return out;
}

std::vector<Row> SetupPage::romm_rows(const std::string &account, std::vector<std::string> *ids) const
{
    std::vector<Row> rows;
    const auto add = [&](Row row, const std::string &id) {
        row.enabled = !busy_;
        rows.push_back(std::move(row));
        if (ids)
            ids->push_back(id);
    };
    const Person *one = person(account);
    if (!one)
        return rows;
    if (!one->romm.empty())
    {
        Row unlink{RowKind::action, "Unlink " + one->romm, unlink_armed_ ? "Press again to confirm" : "",
                   account == me_ ? "The saves in the emulators stay"
                                  : "Deletes this user's saves from the " ROMM_HERE ", even ones RomM doesn't have"};
        unlink.danger = true;
        add(unlink, "x");
        return rows;
    }
    // Not linked: its saves stay on this console until it is. A RomM user
    // somebody else here has already is refused by the service.
    add({RowKind::action, "Link a RomM user", "", "Until then, saves stay on this " ROMM_HERE}, "n");
    return rows;
}

// Somebody's RomM user, picked from romm_rows.
void SetupPage::choose_romm(App &app, const std::string &account, const std::string &id)
{
    App *a = &app;
    const Person *one = person(account);
    if (id == "x" && !unlink_armed_)
    {
        unlink_armed_ = true;
        return;
    }
    busy_ = true;
    if (id == "n")
    {
        link_for_ = account;
        app.pair_start_for(account, one ? one->name : "", [this, a](const Response &r) {
            busy_ = false;
            if (!r.ok())
                error_ = r.message();
            else if (step_ != kPick)
                a->pair_cancel(); // left meanwhile
            else
            {
                link_key_ = a->status().pairing_for;
                showing_code_ = true;
            }
        });
        return;
    }
    if (id != "x")
    {
        busy_ = false;
        return;
    }
    Json body(cJSON_CreateObject(), cJSON_Delete);
    cJSON_AddStringToObject(body.get(), "account", account.c_str());
    char *text = cJSON_PrintUnformatted(body.get());
    const std::string send = text ? text : "{}";
    cJSON_free(text);
    app.post("/api/users/unlink", send, [this, a, account](const Response &r) {
        busy_ = unlink_armed_ = false;
        if (!r.ok())
            error_ = r.message();
        else if (step_ == kPick)
        {
            // Whoever's here has no RomM user now: that's asked on its own.
            if (account == me_)
                leave_people();
            else
            {
                go(kPeople);
                load_people(*a);
            }
        }
        a->refresh_now();
    });
}

// ids: what each row is: "a<account>" its RomM user, "e" the accounts in
// emulators, "r" look again, "s" save, "d" discard, "k" keep editing,
// "p<emulator index> <account>",
// "" for nothing.
std::vector<Row> SetupPage::people_rows(const App &app, std::vector<std::string> *ids) const
{
    (void)app;
    std::vector<Row> rows;
    const auto add = [&](Row row, const std::string &id) {
        rows.push_back(std::move(row));
        if (ids)
            ids->push_back(id);
    };
    if (step_ == kPick)
        return romm_rows(pick_for_, ids);
    if (!people_loaded_)
        add({RowKind::action, error_.empty() ? "Loading" : "Try again"}, "r");
    else if (step_ == kPeople)
    {
        add({RowKind::header, ROMM_HERE " users", "RomM users"}, "");
        for (const Person &one : people_)
            add({RowKind::action, shown(one.id, one.name), one.romm.empty() ? "None" : one.romm}, "a" + one.id);
        if (!player_sets_.empty())
        {
            add({RowKind::header, ""}, "");
            add({RowKind::action, "Accounts in emulators", "", "Which of each emulator's own accounts is whose"}, "e");
        }
    }
    else if (asking_leave_)
    {
        Row save{RowKind::action, busy_ ? "Saving" : "Save changes"};
        save.enabled = !busy_;
        add(save, "s");
        add({RowKind::action, "Discard changes", "", "Puts back what was there when you opened this"}, "d");
        add({RowKind::action, "Keep editing"}, "k");
    }
    else
    {
        // One section per emulator, titled big enough to tell where one ends.
        for (std::size_t i = 0; i < player_sets_.size(); ++i)
        {
            const PlayerSet &set = player_sets_[i];
            if (i > 0)
                add({RowKind::header, ""}, "");
            Row title{RowKind::header, set.name, set.system};
            title.big = true;
            add(title, "");
            for (const Person &one : people_)
                if (all_ || one.id == me_)
                    add({RowKind::choice, shown(one.id, one.name), player_name(set, one.id)}, "p" + std::to_string(i) + " " + one.id);
        }
        add({RowKind::header, ""}, "");
        Row save{RowKind::action, busy_ ? "Saving" : "Save"};
        save.enabled = !busy_;
        add(save, "s");
    }
    return rows;
}

void SetupPage::update_people(App &app, const hui::InputFrame &pad, float dt, hui::ui::Feedback &feedback)
{
    const Status &s = app.status();
    App *a = &app;
    // Someone else signed in meanwhile: what's on screen was asked of the one before.
    if (!set_up_as_.empty() && !s.account_id.empty() && s.account_id != set_up_as_)
    {
        if (showing_code_)
            app.pair_cancel();
        busy_ = false;
        leave_people();
        return;
    }
    if (showing_code_)
    {
        // Over: approved, refused, or given up on the web page.
        if (s.pairing != "pending" || s.pairing_for != link_key_)
        {
            const bool refused = s.pairing == "error" && s.pairing_for == link_key_;
            showing_code_ = false;
            if (!refused)
                go(kPeople);
            else
                error_ = s.pairing_message.empty() ? "RomM didn't accept the pairing" : s.pairing_message;
            load_people(app);
        }
        else if (pad.is_pressed(Action::back))
        {
            feedback.play(Cue::back);
            showing_code_ = false;
            app.pair_cancel();
        }
        return;
    }
    std::vector<std::string> ids;
    const std::vector<Row> rows = people_rows(app, &ids);
    const hui::InputFrame input = rows_.touch(pad, rows);
    const RowEvent e = rows_.handle(rows, input, feedback);
    rows_.update(dt, static_cast<int>(rows.size()), kRows.h);
    if (busy_)
        return;
    if (input.is_pressed(Action::back))
    {
        feedback.play(Cue::back);
        error_.clear();
        if (step_ == kPeople)
            leave_people();
        else if (step_ == kPlayers && asking_leave_)
        {
            asking_leave_ = false; // Back on the question: Keep editing
            rows_.set_focus(0);
        }
        else if (step_ == kPlayers && players_changed())
        {
            // Changed and not saved: ask, instead of quietly throwing it away.
            asking_leave_ = true;
            rows_.set_focus(0);
        }
        else
            go(kPeople);
        return;
    }
    const std::string id = e.row >= 0 && e.row < static_cast<int>(ids.size()) ? ids[static_cast<std::size_t>(e.row)] : "";
    if (id.empty() || (!e.activated && !e.step))
        return;
    error_.clear();
    if (step_ == kPick)
        choose_romm(app, pick_for_, id);
    else if (id == "r")
        load_people(app);
    else if (id == "e")
        go(kPlayers);
    else if (id == "k")
    {
        asking_leave_ = false;
        rows_.set_focus(0);
    }
    else if (id == "d")
    {
        restore_players();
        go(kPeople);
    }
    else if (id[0] == 'a')
    {
        pick_for_ = id.substr(1);
        go(kPick);
    }
    else if (id[0] == 'p')
    {
        const std::size_t space = id.find(' ');
        step_player(player_sets_[static_cast<std::size_t>(std::stoi(id.substr(1, space - 1)))], id.substr(space + 1), e.step);
    }
    else if (id == "s")
    {
        busy_ = true;
        app.post("/api/users/players", players_body(), [this, a](const Response &r) {
            busy_ = false;
            if (!r.ok())
                error_ = r.message();
            else if (step_ == kPlayers)
            {
                go(kPeople);
                load_people(*a);
            }
        });
    }
}

void SetupPage::draw_people(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, const App &app, float clock) const
{
    if (showing_code_)
    {
        draw_approve(list, fonts, look, app, clock);
        return;
    }
    const Person *one = person(pick_for_);
    const std::string title = step_ == kPeople ? "Users" : step_ == kPlayers ? "Accounts in emulators" : (one ? shown(one->id, one->name) : "This account") + "'s RomM user";
    draw_heading(list, fonts, look, title.c_str(),
                 !error_.empty() ? error_
                 : step_ == kPeople && people_loaded_ && people_.size() < 2 ? "Add more in the " ROMM_HERE "'s Settings."
                 : step_ == kPlayers && asking_leave_ ? "You changed some emulator accounts. Save them before going back?"
                 : step_ == kPlayers ? "Link each " ROMM_HERE " user to their own profile in these emulators, which support more than one. "
                                       "Without a RomM user, saves are still swapped for them, just not synced."
                                                                            : "");
    const float in = tween::stagger(step_age_, 2, 0.08f, 0.6f);
    list.push_opacity(in);
    rows_.draw(list, fonts, look, people_rows(app), {kRows.x, kRows.y + 24 * (1.0f - in), kRows.w, kRows.h}, clock);
    list.pop_opacity();
}

} // namespace rommps
