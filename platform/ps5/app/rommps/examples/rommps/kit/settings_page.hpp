// RommPS: the Settings tab, in sections: the RomM connection and who plays,
// saves, games, the app itself, updates and help; an About panel beside them.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>

#include "credits.hpp"
#include "rommps_app.hpp"
#include "rows.hpp"

namespace rommps
{

class SettingsPage
{
  public:
    void enter(App &app);
    void update(App &app, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback);
    void draw(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, const App &app, float clock,
              float age) const;
    // What Cross does on the focused row, for the hints.
    const char *cross_hint(const App &app) const;
    // True once after Emulators was chosen: the screen opens that setup step.
    bool take_emulators_request()
    {
        const bool asked = emulators_asked_;
        emulators_asked_ = false;
        return asked;
    }
    // True once after Server connection was chosen: the screen opens its page.
    bool take_server_request()
    {
        const bool asked = server_asked_;
        server_asked_ = false;
        return asked;
    }
    // True once after Users was chosen: the screen opens that page.
    bool take_people_request()
    {
        const bool asked = people_asked_;
        people_asked_ = false;
        return asked;
    }
    // True once after Release notes was chosen: the screen opens them.
    bool take_notes_request()
    {
        const bool asked = notes_asked_;
        notes_asked_ = false;
        return asked;
    }
    // The Codec call behind the author's portrait; the screen draws it over everything.
    CodecCall &call() { return call_; }
    const CodecCall &call() const { return call_; }

  private:
    enum Id
    {
        kSaveSync,
        kLook,
        kSounds,
        kTimes, // when saves sync
        kStates,
        kPolicy,
        kConcurrency,
        kNotify,
        kUpdateCheck,
        kEsde, // the Deck only
        kUpdate,
        kNotes,
        kEmulators,
        kConnection,
        kDiagnostics,
        kAccounts, // PS5 only: the payload says if it can
        kCount,
        kHeader = -1 // a section's name
    };
    // The rows as shown, sections included; ids[i] is row i's Id.
    std::vector<Row> rows(const App &app, std::vector<int> *ids = nullptr) const;

    RowList list_;
    bool on_credits_ = false;
    bool emulators_asked_ = false; // the focus is on the author's portrait, below the rows
    bool server_asked_ = false;
    bool people_asked_ = false;
    bool notes_asked_ = false;
    CodecCall call_;
    // The diagnostic bundle: 0 not asked, 1 being made, 2 saved (where_), 3 failed.
    int diag_ = 0;
    std::string diag_where_;
};

} // namespace rommps
