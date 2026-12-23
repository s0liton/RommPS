// RommPS: the Settings tab. See settings_page.hpp.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "settings_page.hpp"

#include "cJSON.h"
#include "core/tween.hpp"
#include "touch.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>

namespace rommps
{

namespace
{

namespace ui = hui::ui;
namespace tween = hui::tween;
using hui::gfx::Rect;

constexpr float kMargin = 96.0f;
const Rect kRows{kMargin - 32, 290, 1150, 640};
const Rect kAbout{1300, 290, 524, 690};

std::string flag_json(const char *key, bool on)
{
    return std::string("\"") + key + "\":" + (on ? "true" : "false");
}

std::string int_json(const char *key, int value)
{
    return std::string("\"") + key + "\":" + std::to_string(value);
}

std::string str_json(const char *key, const char *value)
{
    return std::string("\"") + key + "\":\"" + value + "\"";
}

const char *update_choice(const Config &c)
{
    return !c.update_check ? "off" : c.update_install ? "install" : "tell";
}

} // namespace

void SettingsPage::enter(App &app)
{
    app.refresh_config();
    app.refresh_update();
    on_credits_ = false;
}

std::vector<Row> SettingsPage::rows(const App &app, std::vector<int> *ids) const
{
    const Config &c = app.config();
    const Update &u = app.update();
    std::vector<Row> r(kCount);
    const Look &l = look(current_look());
    r[kSaveSync] = {RowKind::toggle, "Save sync", "", c.save_sync ? "" : "RomM is only for games",
                    c.save_sync};
    r[kLook] = {RowKind::choice, "Theme", l.name, l.family};
    r[kSounds] = {RowKind::choice, "Interface sounds", sounds_name(ui_sounds()), ""};
    const std::string times = sync_times(c.sync_interval_min, c.sync_on_game_exit, c.sync_on_game_start, c.sync_on_change);
    r[kTimes] = {RowKind::choice, "When to sync", sync_times_label(times), sync_times_detail(times)};
    r[kStates] = {RowKind::choice, "Save states", label_of(rommps::kStates, c.states), ""};
    r[kPolicy] = {RowKind::choice, "Resolving save conflicts", label_of(kPolicies, c.conflict_policy),
                  "When a save changed both on this " ROMM_HERE " and on RomM"};
    r[kConcurrency] = {RowKind::choice, "Concurrent Game Downloads", std::to_string(c.download_concurrency), ""};
    r[kNotify] = {RowKind::toggle, "Notifications", "", "", c.notify};
    r[kUpdateCheck] = {RowKind::choice, "New versions", label_of(kUpdates, update_choice(c)),
                       !c.update_check ? "" : !c.update_install ? "Looks once a day"
                                                               : "Once a day, while " ROMM_APP " is closed and nothing is being played"};
    r[kNotes] = {RowKind::action, "Release notes", "", ""};
    r[kEsde] = {RowKind::toggle, "Artwork for ES-DE", "", "Covers, boxes and logos of the games you download",
                c.esde_media};

    Row &update = r[kUpdate];
    update.kind = RowKind::action;
    update.label = ROMM_APP " " + (u.current.empty() ? app.status().version : u.current);
    if (!u.self_update)
    {
        // The app brings its background service with it: the store updates both.
        update.label = std::string(ROMM_APP " ") + App::kMinPayload;
        update.value = u.state == "checking" ? "Checking" : "Check for updates";
        update.enabled = u.state != "checking";
        update.detail = u.available           ? ROMM_APP " " + u.latest + " is out: update it " ROMM_UPDATE_IN
                        : u.state == "error"  ? (u.error.empty() ? u.message : u.error)
                        : u.latest.empty()    ? "Updates come from " ROMM_STORE
                                              : "Up to date";
    }
    else if (u.busy())
    {
        update.value = u.message.empty() ? "Working" : u.message;
        if (u.total > 0)
        {
            char text[32];
            std::snprintf(text, sizeof text, "  %d%%", static_cast<int>(100.0 * u.done / u.total));
            update.value += text;
        }
        update.enabled = false;
    }
    else if (u.available)
    {
        update.value = "Install " + u.latest;
        update.detail = ROMM_APP " closes for a moment and comes back";
    }
    else
    {
        update.value = "Check for updates";
        update.detail = u.state == "error" ? (u.error.empty() ? u.message : u.error)
                        : u.state == "pending" ? u.message
                        : u.latest.empty()   ? ""
                                               : "Up to date";
    }

    r[kEmulators] = {RowKind::action, "Configure Emulators", "", ""};
    r[kConnection] = {RowKind::action, "Server connection", app.status().signed_out() ? "Signed out" : "",
                      app.status().signed_out() ? "RomM signed this " ROMM_HERE " out. Pair again" : app.status().server};
    r[kDiagnostics] = {RowKind::action, "Diagnostic bundle", diag_ == 1 ? "Making" : "",
                       diag_ == 2 ? "Saved to " + diag_where_
                       : diag_ == 3 ? "Couldn't make it"
                                    : "Gather logs to report an issue. The bundle does not collect any personally identifiable information."};
    r[kDiagnostics].enabled = diag_ != 1;
    {
        const Status &s = app.status();
        r[kAccounts] = {RowKind::action, "Users", s.account,
                        s.accounts_waiting ? "Close any open emulator to change user" : "Who plays here, and as whom on RomM"};
    }
    if (!c.known)
        for (int i = kTimes; i <= kEsde; ++i)
            r[static_cast<std::size_t>(i)].enabled = false;

    // In sections.
    static const struct
    {
        const char *name;
        int ids[5];
    } kSections[] = {
        {"RomM", {kConnection, kAccounts, -1}},
        {"Saves", {kSaveSync, kTimes, kPolicy, kStates, -1}},
#if defined(ROMMPS_DECK)
        {"Games", {kEmulators, kConcurrency, kEsde, -1}},
#else
        {"Games", {kEmulators, kConcurrency, -1}},
#endif
        {"App", {kLook, kSounds, kNotify, -1}},
        {"Updates", {kUpdate, kUpdateCheck, kNotes, -1}},
        {"Help", {kDiagnostics, -1}},
    };
    std::vector<Row> out;
    if (ids)
        ids->clear();
    for (const auto &section : kSections)
    {
        out.push_back({RowKind::header, section.name});
        if (ids)
            ids->push_back(kHeader);
        for (int id : section.ids)
        {
            if (id < 0)
                break;
            // Save sync off: just the switch to turn it back on.
            if (!c.save_sync && id >= kTimes && id <= kPolicy)
                continue;
            if (id == kAccounts && !app.status().accounts_supported)
                continue;
            out.push_back(r[static_cast<std::size_t>(id)]);
            if (ids)
                ids->push_back(id);
        }
    }
    return out;
}

const char *SettingsPage::cross_hint(const App &app) const
{
    if (on_credits_)
        return "Answer";
    const std::vector<Row> r = rows(app);
    const Row &row = r[static_cast<std::size_t>(std::clamp(list_.focus(), 0, static_cast<int>(r.size()) - 1))];
    switch (row.kind)
    {
    case RowKind::toggle:
        return "Switch";
    case RowKind::choice:
        return "Change";
    default:
        return "Choose";
    }
}

void SettingsPage::update(App &app, const hui::InputFrame &pad, float dt, hui::ui::Feedback &feedback)
{
    hui::InputFrame input = pad;
    avatar_texture(static_cast<hui::gfx::Renderer *>(rommps_renderer()));
    std::vector<int> ids;
    const std::vector<Row> r = rows(app, &ids);
    const int count = static_cast<int>(r.size());
    // The portrait touched: its call. A row touched instead: back to the rows.
    if (const touch::Touch t = touch::take(&on_credits_); t.pressed)
    {
        on_credits_ = true;
        input = touch::with(input, t);
    }
    else if (on_credits_ && touch::pending(&list_))
        on_credits_ = false;
    // Below the last row: the author's portrait, and the call behind it.
    if (on_credits_)
    {
        list_.update(dt, count, kRows.h);
        if (input.nav == hui::Direction::up || input.is_pressed(hui::Action::back))
        {
            on_credits_ = false;
            feedback.play(hui::audio::Cue::focus);
        }
        else if (input.nav == hui::Direction::down && !input.nav_repeat)
        {
            // The very end: round to the top, like every other list.
            on_credits_ = false;
            list_.set_focus(0);
            feedback.play(hui::audio::Cue::focus);
        }
        else if (input.is_pressed(hui::Action::confirm))
        {
            call_.start();
            feedback.play(hui::audio::Cue::modal_open);
        }
        else if (input.nav != hui::Direction::none && !input.nav_repeat)
            list_.refuse(feedback);
        return;
    }
    if (input.nav == hui::Direction::down && !input.nav_repeat && list_.focus() == count - 1)
    {
        on_credits_ = true;
        feedback.play(hui::audio::Cue::focus);
        return;
    }
    input = list_.touch(input, r);
    const RowEvent e = list_.handle(r, input, feedback);
    list_.update(dt, count, kRows.h);
    if (e.row < 0)
        return;
    const int id = ids[static_cast<std::size_t>(e.row)];
    const Config &c = app.config();
    switch (id)
    {
    case kSaveSync:
        app.set_config(flag_json("save_sync", !c.save_sync), [](Config &k) { k.save_sync = !k.save_sync; });
        break;
    case kLook:
        set_look((current_look() + e.step + look_count()) % look_count());
        break;
    case kSounds:
    {
        const int n = static_cast<int>(Sounds::count);
        set_ui_sounds(static_cast<Sounds>((static_cast<int>(ui_sounds()) + e.step + n) % n));
        // A taste of the new ones (played after this, so in them) instead of
        // the step's tick. Off is its own demonstration.
        if (!feedback.cues.empty() && feedback.cues.back().cue == hui::audio::Cue::slider)
            feedback.cues.pop_back();
        feedback.play(hui::audio::Cue::select);
        break;
    }
    case kTimes:
        app.set_sync_times(step_times(sync_times(c.sync_interval_min, c.sync_on_game_exit, c.sync_on_game_start, c.sync_on_change), e.step));
        break;
    case kStates:
    {
        const std::string id = step_option(rommps::kStates, c.states, e.step);
        app.set_config(str_json("states", id.c_str()), [id](Config &k) { k.states = id; });
        break;
    }
    case kPolicy:
    {
        const std::string id = step_option(kPolicies, c.conflict_policy, e.step);
        app.set_config(str_json("conflict_policy", id.c_str()), [id](Config &k) { k.conflict_policy = id; });
        break;
    }
    case kConcurrency:
    {
        const int n = (c.download_concurrency - 1 + e.step + 4) % 4 + 1;
        app.set_config(int_json("download_concurrency", n), [n](Config &k) { k.download_concurrency = n; });
        break;
    }
    case kNotify:
        app.set_config(flag_json("notify", !c.notify), [](Config &k) { k.notify = !k.notify; });
        break;
    case kUpdateCheck:
    {
        const std::string id = step_option(kUpdates, update_choice(c), e.step);
        const bool check = id != "off", install = id == "install";
        app.set_config(flag_json("update_check", check) + "," + flag_json("update_install", install), [check, install](Config &k) {
            k.update_check = check;
            k.update_install = install;
        });
        break;
    }
    case kNotes:
        notes_asked_ = true;
        break;
    case kEsde:
        app.set_config(flag_json("esde_media", !c.esde_media), [](Config &k) { k.esde_media = !k.esde_media; });
        break;
    case kUpdate:
        if (app.update().available && app.update().self_update)
            app.install_update();
        else
            app.check_update();
        break;
    case kEmulators:
        emulators_asked_ = true;
        break;
    case kConnection:
        server_asked_ = true;
        break;
    case kAccounts:
        people_asked_ = true;
        break;
    case kDiagnostics:
        diag_ = 1;
        app.post("/api/diagnostics", "{}", [this](const Response &r) {
            std::unique_ptr<cJSON, void (*)(cJSON *)> j(r.ok() ? r.json() : nullptr, cJSON_Delete);
            const cJSON *usb = cJSON_GetObjectItemCaseSensitive(j.get(), "usb"),
                        *path = cJSON_GetObjectItemCaseSensitive(j.get(), "path");
            const cJSON *at = cJSON_IsString(usb) ? usb : path;
            diag_ = cJSON_IsString(at) ? 2 : 3;
            diag_where_ = cJSON_IsString(at) ? at->valuestring : "";
        });
        break;
    default:
        break;
    }
}

void SettingsPage::draw(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, const App &app,
                        float clock, float age) const
{
    const float in = tween::stagger(age, 1, 0.08f, 0.6f);
    list.push_opacity(in);
    ui::text(list, fonts.display, "Settings", kMargin, 240, 64, look.text);
    list_.draw(list, fonts, look, rows(app), {kRows.x, kRows.y + 24 * (1.0f - in), kRows.w, kRows.h}, clock);

    // About
    const float appear = tween::stagger(age, 3, 0.08f, 0.6f);
    list.push_opacity(appear);
    const Rect panel{kAbout.x, kAbout.y + 24 * (1.0f - appear), kAbout.w, kAbout.h};
    draw_panel(list, look, panel);
    const Status &s = app.status();
    const float x = panel.x + 36;
    float y = panel.y + 64;
    auto item = [&](const char *label, const std::string &value) {
        ui::text(list, fonts.semibold, label, x, y, 16, look.panel_muted, hui::gfx::Align::left, 3.0f);
        // The server's address is as it was typed
        ui::text(list, fonts.regular, fonts.regular.font->fit(value.empty() ? "-" : plain_text(value.c_str()), 24, panel.w - 72), x,
                 y + 36, 24, look.panel_text);
        y += 80;
    };
    item("ROMM SERVER", s.server);
    item("SIGNED IN AS", s.user);
    item("ROMM VERSION", s.server_version);
    char web[96];
    std::snprintf(web, sizeof web, "http://%s:%d", s.ip.c_str(), s.port);
    item("ALSO ON YOUR PHONE OR COMPUTER", s.ip.empty() ? "" : web);
    const Update &u = app.update();
    item("STARTS WITH THE " ROMM_HERE_UPPER,
         !u.known ? "" : u.autostart ? "Yes" : !u.autostart_loader ? "Up to your payload loader (no HEN found)" : "No: reopen " ROMM_APP " to set it up");
    list.line(panel.x + 36, panel.y + panel.h - 196, panel.x + panel.w - 36, panel.y + panel.h - 196, 1.5f, look.outline);
    draw_credits(list, fonts, look, {x, panel.y + panel.h - 168, panel.w - 72, 136}, on_credits_, clock);
    touch::zone(list, {x - 12, panel.y + panel.h - 180, 380, 160}, &on_credits_, 0, touch::kButton); // the portrait
    list.pop_opacity();
    list.pop_opacity();
}

} // namespace rommps
