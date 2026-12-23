// RommPS: a list of setting rows for the pad: switches, choices and actions.
// Settings and the setup's steps build their rows every frame from what the
// payload says, and react to what handle() reports.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

#include "core/input.hpp"
#include "core/tween.hpp"
#include "rommps_look.hpp"
#include "rommps_words.hpp"
#include "ui/feedback.hpp"
#include "ui/fonts.hpp"
#include "ui/motion.hpp"

#include <span>
#include <string>
#include <vector>

namespace rommps
{

enum class RowKind
{
    toggle, // Cross switches it
    choice, // left and right step through its options
    action, // Cross does it
    info,   // only shows something
    header // a section's name
};

struct Row
{
    RowKind kind = RowKind::action;
    std::string label;
    std::string value;  // a choice's option, an action's, info's or header's right-hand text
    std::string detail; // a second, smaller line
    bool on = false;    // a toggle's state
    bool enabled = true;
    bool danger = false; // an action that can't be undone
    bool big = false;    // a header that titles its own section, not a small caps label
    float progress = -1.0f; // a download's share done, a slim bar along the row's foot; below 0 for none
    int expander = 0;    // 1: closed, 2: open: a chevron before the label (Cross opens what's under it)
    // A small icon before the label (a platform's logo): the room is kept with
    // logo_slot even while its texture (0) is still loading.
    bool logo_slot = false;
    std::uint32_t logo = 0;
    float logo_aspect = 1.0f;
};

struct RowEvent
{
    int row = -1;
    int step = 0;           // a choice: -1 or +1
    bool activated = false; // a toggle or action: Cross
};

class RowList
{
  public:
    static constexpr float kRowHeight = 92.0f;

    // The touch screen's doing on the rows (RommDeck), before handle(): a
    // tapped row takes the focus and the input gets its Cross (or, on a
    // choice's left arrow, Left); a drag scrolls. What comes back is the input
    // to use from here on.
    hui::InputFrame touch(const hui::InputFrame &input, const std::vector<Row> &rows);
    RowEvent handle(const std::vector<Row> &rows, const hui::InputFrame &input, hui::ui::Feedback &feedback);
    void update(float dt, int count, float visible_height);
    void draw(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, const std::vector<Row> &rows,
              const hui::gfx::Rect &bounds, float clock) const;

    int focus() const { return focus_; }
    void set_focus(int row, bool snap = true);
    void refuse(hui::ui::Feedback &feedback);

  private:
    int focus_ = 0;
    // Scrolled by touch, away from the focus: the pad picks up from what's in view.
    bool free_ = false;
    float most_ = 0.0f, visible_ = 0.0f; // the scroll's end and the view's height, from update()
    hui::tween::Spring position_, scroll_;
    hui::ui::Pulse nudge_;
};

// One step up or down a list of count, wrapping round at either end. Only a
// fresh press wraps: a held direction stops at the end, or holding Down would
// spin you round the list forever, which nobody wants. -1 when there's nowhere to go.
inline int wrap_step(int at, int step, int count, bool repeat)
{
    if (count <= 0)
        return -1;
    const int next = at + step;
    if (next >= 0 && next < count)
        return next;
    if (repeat || count == 1)
        return -1;
    return step > 0 ? 0 : count - 1;
}

// The options the payload's settings take, as Settings and the setup show them.
struct Named
{
    const char *id;
    const char *label;
};
inline constexpr Named kPolicies[] = {
    {"ask", "Ask me"}, {"newest", "Keep the newest"}, {"local", "Keep this " ROMM_HERE "'s"}, {"server", "Keep RomM's"}};
inline constexpr Named kStates[] = {{"off", "Off"}, {"upload", "Back up to RomM"}, {"sync", "Back up and restore"}};
// When saves sync, for the four settings the payload has for it. "custom" is
// anything else, set on the web page or by an older version.
inline constexpr Named kSyncTimes[] = {{"auto", "Automatically"}, {"games", "When a game starts or closes"}, {"manual", "Only when I ask"}};

// What happens when there's a new version: update_check and update_install.
inline constexpr Named kUpdates[] = {{"install", "Install by itself"}, {"tell", "Tell me"}, {"off", "Don't check"}};

// Which of kSyncTimes the payload's four settings come to, or "custom".
std::string sync_times(int interval, bool on_exit, bool on_start, bool on_change);
const char *sync_times_label(const std::string &id);
const char *sync_times_detail(const std::string &id);
// The one before or after it. Anything custom starts from the first.
std::string step_times(const std::string &id, int step);

const char *label_of(std::span<const Named> options, const std::string &id);
// The option before (-1) or after (+1) id, wrapping round.
const char *step_option(std::span<const Named> options, const std::string &id, int step);

} // namespace rommps
