// RommPS: multiple user support, set up in one go. Whose the saves here now
// are, who else plays, whose each emulator's players are, a last look before
// anything changes, then everyone's RomM user. Part of the setup's page.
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

void SetupPage::set_up_people(App &app, bool offer)
{
    editing_ = true;
    repairing_ = asking_ = changing_ = linking_ = showing_code_ = people_loaded_ = false;
    people_.clear();
    player_sets_.clear();
    error_.clear();
    busy_ = false;
    set_up_as_ = app.status().account_id;
    go(offer ? kOffer : kPeople);
    load_people(app);
}

void SetupPage::leave_people()
{
    showing_code_ = editing_ = false;
    go(kServer); // where the setup starts, should it be needed again
}

void SetupPage::load_people(App &app)
{
    App *a = &app;
    app.get("/api/users/people", [this, a](const Response &r) {
        if (!people_step())
            return; // left meanwhile
        Json j(r.ok() ? r.json() : nullptr, cJSON_Delete);
        if (!j)
        {
            error_ = r.message();
            return;
        }
        // After somebody was linked only their RomM user is news: what was
        // picked by hand stays.
        const bool again = people_loaded_;
        people_on_ = flag(j.get(), "on");
        std::string first;
        std::vector<Person> found;
        const cJSON *e, *p;
        cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(j.get(), "accounts"))
        {
            Person one;
            one.id = str(e, "id");
            one.name = plain_text(str(e, "name"));
            one.romm = plain_text(str(e, "romm"));
            one.playing = flag(e, "playing");
            one.same = flag(e, "same");
            if (const Person *was = person(one.id); again && was)
                one.same = was->same;
            if (flag(e, "first"))
                first = one.id;
            found.push_back(std::move(one));
        }
        people_ = std::move(found);
        people_loaded_ = true;
        if (again)
            return;
        // The one the RomM user here was paired by: the service takes no other.
        for (const Person &one : people_)
            if (first.empty() && !one.romm.empty())
                first = one.id;
        owner_known_ = !first.empty();
        owner_ = first;
        for (const Person &one : people_)
            if (owner_.empty() && one.playing)
                owner_ = one.id; // a guess to start from; the review says it again
        player_sets_.clear();
        cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(j.get(), "emulators"))
        {
            PlayerSet set;
            set.id = str(e, "id");
            set.name = plain_text(str(e, "name"));
            cJSON_ArrayForEach(p, cJSON_GetObjectItemCaseSensitive(e, "players"))
                set.players.push_back({str(p, "id"), plain_text(str(p, "name")), str(p, "account")});
            if (!set.players.empty())
                player_sets_.push_back(std::move(set));
        }
        suggest_players();
    });
}

// Where to start from: whose the emulator (or an earlier setup) says a player
// is, then a player named like the account or its RomM user, then the only
// player there is, for the owner. Anything else is left for them to pick.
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
        for (const Person &one : people_)
            for (const Player &player : set.players)
                if (same_name(player.name, one.name) || same_name(player.name, one.romm))
                    pick(one.id, player);
        if (set.players.size() == 1)
            pick(owner_, set.players[0]);
    }
}

// The next player nobody else has, or none.
void SetupPage::step_player(PlayerSet &set, const std::string &account, int step)
{
    std::vector<std::string> free{""};
    for (const Player &player : set.players)
    {
        bool taken = false;
        for (const auto &[who, id] : set.picks)
            if (const Person *other = person(who); other && !other->same && who != account && id == player.id)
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
        return "";
    for (const Player &player : set.players)
        if (player.id == it->second)
            return player.name.empty() ? "Player " + player.id : player.name;
    return "";
}

std::string SetupPage::people_body() const
{
    Json body(cJSON_CreateObject(), cJSON_Delete);
    cJSON_AddStringToObject(body.get(), "owner", owner_.c_str());
    cJSON *same = cJSON_AddArrayToObject(body.get(), "same"), *players = cJSON_AddObjectToObject(body.get(), "players");
    for (const Person &one : people_)
        if (one.same && one.id != owner_)
            cJSON_AddItemToArray(same, cJSON_CreateString(one.id.c_str()));
    for (const PlayerSet &set : player_sets_)
    {
        cJSON *picks = cJSON_AddObjectToObject(players, set.id.c_str());
        for (const auto &[account, id] : set.picks)
            if (const Person *one = person(account); one && !id.empty() && (!one->same || account == owner_))
                cJSON_AddStringToObject(picks, account.c_str(), id.c_str());
    }
    char *text = cJSON_PrintUnformatted(body.get());
    std::string out = text ? text : "{}";
    cJSON_free(text);
    return out;
}

// ids: what each row is: "c" continue, "x" turn off, "r" look again, "o" the
// owner, "p<account>", "e<emulator index> <account>", "" for nothing.
std::vector<Row> SetupPage::people_rows(const App &app, std::vector<std::string> *ids) const
{
    std::vector<Row> rows;
    const auto add = [&](Row row, const std::string &id) {
        rows.push_back(std::move(row));
        if (ids)
            ids->push_back(id);
    };
    const Person *owner = person(owner_);
    const std::string owner_name = owner ? shown(owner->id, owner->name) : "";
    if (step_ == kOffer)
    {
        add({RowKind::action, "Set it up now", "", "Match each account with its RomM user, and with its player in each emulator"}, "c");
        add({RowKind::action, "Not now", "", "It's in Settings whenever you want it"}, "n");
    }
    else if (!people_loaded_)
        add({RowKind::action, error_.empty() ? "Looking for accounts" : "Look again"}, "r");
    else if (step_ == kPeople && people_.size() < 2)
    {
        add({RowKind::info, "Only one account on this " ROMM_HERE, "",
             "Create another in the " ROMM_HERE "'s own Settings, under Users and Accounts, then come back"}, "");
        add({RowKind::action, "Look again"}, "r");
    }
    else if (step_ == kPeople)
    {
        Row whose{owner_known_ ? RowKind::info : RowKind::choice, "The saves here now belong to", owner ? owner_name : "Choose",
                  "They stay with that account" + (owner && !owner->romm.empty() ? ", linked to " + owner->romm + " on RomM" : std::string())};
        add(whose, "o");
        for (const Person &one : people_)
        {
            if (one.id == owner_)
                continue;
            // Linked to a RomM user of their own: somebody else, for sure.
            add({one.romm.empty() ? RowKind::choice : RowKind::info, shown(one.id, one.name),
                 one.same ? "Also " + owner_name : "Someone else",
                 one.same ? "Shares the saves and RomM user of " + owner_name
                          : "Their own saves" + (one.romm.empty() ? std::string(" and RomM user") : ", linked to " + one.romm + " on RomM")},
                "p" + one.id);
        }
        Row next{RowKind::action, "Continue"};
        next.enabled = owner != nullptr;
        add(next, "c");
        if (people_on_)
        {
            Row off{RowKind::action, "Turn off multiple user support", "", "Everyone shares the saves of " + owner_name + " again. The others' are kept"};
            off.danger = true;
            add(off, "x");
        }
    }
    else if (step_ == kPlayers)
    {
        for (std::size_t i = 0; i < player_sets_.size(); ++i)
        {
            const PlayerSet &set = player_sets_[i];
            add({RowKind::header, set.name}, "");
            for (const Person &one : people_)
            {
                if (one.same && one.id != owner_)
                    continue;
                const std::string player = player_name(set, one.id);
                add({RowKind::choice, shown(one.id, one.name), player.empty() ? "No player yet" : player}, "e" + std::to_string(i) + " " + one.id);
            }
        }
        add({RowKind::action, "Continue"}, "c");
    }
    else if (step_ == kReview)
    {
        for (const Person &one : people_)
        {
            std::string players;
            for (const PlayerSet &set : player_sets_)
                if (const std::string player = player_name(set, one.id); !player.empty())
                    players += (players.empty() ? "" : ", ") + set.name + ": " + player;
            const bool shares = one.same && one.id != owner_;
            add({RowKind::info, shown(one.id, one.name),
                 one.id == owner_ ? "Keeps the saves here now" : shares ? "Shares with " + owner_name : "Their own saves",
                 shares ? "" : players.empty() ? "No player in any emulator yet" : players}, "");
        }
        // Players nobody picked: said here, or somebody's saves go with the wrong person.
        std::string left;
        for (const PlayerSet &set : player_sets_)
        {
            std::string names;
            for (const Player &player : set.players)
            {
                const bool picked = std::any_of(people_.begin(), people_.end(), [&](const Person &one) {
                    const auto it = set.picks.find(one.id);
                    return (!one.same || one.id == owner_) && it != set.picks.end() && it->second == player.id;
                });
                if (!picked)
                    names += (names.empty() ? "" : ", ") + (player.name.empty() ? "Player " + player.id : player.name);
            }
            if (!names.empty())
                left += (left.empty() ? "" : "; ") + set.name + ": " + names;
        }
        if (!left.empty())
            add({RowKind::info, "Players nobody picked", "Stay with " + owner_name, left}, "");
        Row done{RowKind::action, busy_ ? "Setting it up" : people_on_ ? "Save" : "Set it up"};
        done.enabled = !busy_;
        add(done, "c");
    }
    else
    {
        for (const Person &one : people_)
        {
            if (one.same && one.id != owner_)
                continue;
            Row row{one.romm.empty() ? RowKind::action : RowKind::info, shown(one.id, one.name),
                    one.romm.empty() ? "Link RomM user" : one.romm, one.romm.empty() ? "Not linked: their saves stay on this " ROMM_HERE : "Linked"};
            row.enabled = !busy_;
            add(row, one.romm.empty() ? "p" + one.id : "");
        }
        add({RowKind::action, "Done"}, "c");
    }
    (void)app;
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
            if (s.pairing == "error" && s.pairing_for == link_key_)
                error_ = s.pairing_message.empty() ? "RomM didn't accept the pairing" : s.pairing_message;
            showing_code_ = false;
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
        if (step_ == kReview)
            go(player_sets_.empty() ? kPeople : kPlayers);
        else if (step_ == kPlayers)
            go(kPeople);
        else
            leave_people();
        return;
    }
    const std::string id = e.row >= 0 && e.row < static_cast<int>(ids.size()) ? ids[static_cast<std::size_t>(e.row)] : "";
    if (id.empty() || (!e.activated && !e.step))
        return;
    error_.clear();
    if (id == "n")
        leave_people();
    else if (id == "r")
        load_people(app);
    else if (id == "x")
    {
        app.set_accounts(false);
        leave_people();
    }
    else if (id == "o")
    {
        if (owner_known_ || people_.empty())
            return;
        std::size_t at = 0;
        for (std::size_t i = 0; i < people_.size(); ++i)
            if (people_[i].id == owner_)
                at = i;
        owner_ = people_[(at + (e.step < 0 ? people_.size() - 1 : 1)) % people_.size()].id;
        for (Person &one : people_)
            one.same = false; // it was said of the one before
        suggest_players();
    }
    else if (id[0] == 'p' && step_ == kPeople)
    {
        for (Person &one : people_)
            if (one.id == id.substr(1) && one.romm.empty())
            {
                one.same = !one.same;
                // Somebody again: a player given to another since isn't theirs.
                for (PlayerSet &set : player_sets_)
                    for (const auto &[who, player] : set.picks)
                        if (const Person *other = person(who); !one.same && other && !other->same && who != one.id && player == set.picks[one.id])
                        {
                            set.picks[one.id].clear();
                            break;
                        }
            }
    }
    else if (id[0] == 'e')
    {
        const std::size_t space = id.find(' ');
        step_player(player_sets_[static_cast<std::size_t>(std::stoi(id.substr(1, space - 1)))], id.substr(space + 1), e.step);
    }
    else if (id[0] == 'p')
    {
        // Somebody's RomM user: a code to approve, signed in to RomM as them.
        link_for_ = id.substr(1);
        const Person *one = person(link_for_);
        busy_ = true;
        app.pair_start_for(link_for_, one ? one->name : "", [this, a](const Response &r) {
            busy_ = false;
            if (!r.ok())
                error_ = r.message();
            else if (step_ != kLinks)
                a->pair_cancel(); // left meanwhile
            else
            {
                link_key_ = a->status().pairing_for;
                showing_code_ = true;
            }
        });
    }
    else if (step_ == kOffer)
        go(kPeople);
    else if (step_ == kPeople)
        go(player_sets_.empty() ? kReview : kPlayers);
    else if (step_ == kPlayers)
        go(kReview);
    else if (step_ == kReview)
    {
        busy_ = true;
        app.post("/api/users/setup", people_body(), [this, a](const Response &r) {
            busy_ = false;
            if (r.ok())
            {
                go(kLinks);
                load_people(*a);
            }
            else
                error_ = r.message();
            a->refresh_now();
        });
    }
    else
        leave_people();
}

void SetupPage::draw_people(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, const App &app, float clock) const
{
    if (step_ == kLinks && showing_code_)
    {
        draw_approve(list, fonts, look, app, clock);
        return;
    }
    const char *title = step_ == kOffer     ? "Does anyone else play here?"
                        : step_ == kPeople  ? "Who plays on this " ROMM_HERE "?"
                        : step_ == kPlayers ? "Whose player is it?"
                        : step_ == kReview  ? "Is this right?"
                                            : "Everyone's RomM user";
    const std::string text = !error_.empty()       ? error_
                             : step_ == kOffer     ? "This " ROMM_HERE " has " + std::to_string(app.status().people) + " accounts. Each can have its own saves and RomM user."
                             : step_ == kPeople    ? "Each person gets their own saves and their own user on your RomM server."
                             : step_ == kPlayers   ? "These emulators have players of their own. Pick the one each person uses, so nobody opens someone else's saves."
                             : step_ == kReview    ? "Nothing has changed yet. Saves only change hands when someone else signs in."
                                                   : "Each person approves a code signed in to RomM as themselves. It can wait: their saves stay on this " ROMM_HERE " until then.";
    draw_heading(list, fonts, look, title, text);
    const float in = tween::stagger(step_age_, 2, 0.08f, 0.6f);
    list.push_opacity(in);
    rows_.draw(list, fonts, look, people_rows(app), {kRows.x, kRows.y + 24 * (1.0f - in), kRows.w, kRows.h}, clock);
    list.pop_opacity();
}

} // namespace rommps
