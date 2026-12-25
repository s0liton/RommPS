// RommPS: the release notes, a version at a time (/api/notes). Opened from
// Settings, and by itself once after an update, on the new version's.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rommps_app.hpp"
#include "rommps_look.hpp"
#include "core/input.hpp"
#include "core/tween.hpp"
#include "ui/feedback.hpp"
#include "ui/fonts.hpp"
#include "ui/glyphs.hpp"

#include <string>
#include <vector>

namespace rommps
{

// A line of a release's Markdown, as this page shows it.
struct NoteLine
{
    enum Kind
    {
        heading,
        bullet,
        text
    } kind = text;
    int depth = 0; // a bullet's, 0 at the edge
    std::string words;
};
// Headings, bullets and paragraphs. Links keep their words, emphasis goes.
std::vector<NoteLine> note_lines(const std::string &markdown);

class NotesPage
{
  public:
    // news: just updated, so it's about the version running.
    void open(App &app, bool news);
    bool active() const { return active_; }
    void update(App &app, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback);
    void draw(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, const App &app) const;
    std::vector<hui::ui::Hint> hints(const App &app) const;

  private:
    void show(int index);

    bool active_ = false, news_ = false;
    int index_ = 0;
    float age_ = 0.0f, hold_ = 0.0f;
    hui::tween::Spring scroll_;
    mutable float most_ = 0.0f; // how far it scrolls, from the last draw
};

} // namespace rommps
