// RommPS: the release notes. See notes_page.hpp.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "notes_page.hpp"

#include "core/tween.hpp"
#include "touch.hpp"

#include <algorithm>
#include <cctype>

namespace rommps
{

namespace
{

namespace ui = hui::ui;
using hui::Action;
using hui::Direction;
using hui::audio::Cue;
using hui::gfx::Rect;

constexpr float kMargin = 96.0f;
const Rect kPage{kMargin, 330, 1728, kScreenH - 330 - 130};
constexpr float kText = 26.0f, kLine = 38.0f, kWidth = 1500.0f;

// "**Fceuxs5** ([#69](https://...))" as "Fceuxs5 (#69)".
std::string words(const std::string &s)
{
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i)
    {
        if (s.compare(i, 2, "**") == 0 || s.compare(i, 2, "__") == 0)
        {
            ++i;
            continue;
        }
        if (s[i] == '`')
            continue;
        if (s[i] == '[' || s.compare(i, 2, "![") == 0)
        {
            const std::size_t from = s.find('[', i) + 1, mid = s.find("](", from);
            const std::size_t end = mid == std::string::npos ? mid : s.find(')', mid);
            if (end != std::string::npos)
            {
                out += words(s.substr(from, mid - from));
                i = end;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

} // namespace

std::vector<NoteLine> note_lines(const std::string &markdown)
{
    std::vector<NoteLine> out;
    bool joins = false; // the next plain line carries on this one
    for (std::size_t at = 0; at < markdown.size();)
    {
        std::size_t end = markdown.find('\n', at);
        if (end == std::string::npos)
            end = markdown.size();
        std::string line = markdown.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back())))
            line.pop_back();
        const std::size_t in = line.find_first_not_of(" \t");
        if (in == std::string::npos)
        {
            joins = false;
            continue;
        }
        line.erase(0, in);
        NoteLine n;
        if (line[0] == '#')
        {
            n.kind = NoteLine::heading;
            line.erase(0, line.find_first_not_of("# \t") == std::string::npos ? line.size() : line.find_first_not_of("# \t"));
            joins = false;
        }
        else if ((line[0] == '-' || line[0] == '*' || line[0] == '+') && (line.size() == 1 || line[1] == ' '))
        {
            n.kind = NoteLine::bullet;
            n.depth = std::min(static_cast<int>(in) / 2, 3);
            line.erase(0, std::min<std::size_t>(2, line.size()));
            joins = true;
        }
        else if (joins)
        {
            out.back().words += " " + plain_text(words(line).c_str());
            continue;
        }
        else
            joins = true;
        n.words = plain_text(words(line).c_str());
        if (!n.words.empty()) // "- " with nothing after it happens
            out.push_back(std::move(n));
        else
            joins = false;
    }
    return out;
}

void NotesPage::show(int index)
{
    index_ = index;
    scroll_.snap(0.0f);
    age_ = 0.0f;
}

void NotesPage::open(App &app, bool news)
{
    active_ = true;
    news_ = news;
    show(0);
    if (!news)
        app.refresh_notes();
    // Its own version first; Settings starts at the newest.
    const std::vector<Notes::Release> &all = app.notes().releases;
    for (std::size_t i = 0; news && i < all.size(); ++i)
        if (all[i].version == app.notes().current)
            index_ = static_cast<int>(i);
    app.notes_seen();
}

void NotesPage::update(App &app, const hui::InputFrame &pad, float dt, hui::ui::Feedback &feedback)
{
    hui::InputFrame input = pad;
    age_ += dt;
    const touch::Touch t = touch::take(this);
    touch::scroll(scroll_, t, 1.0f, most_);
    const int count = static_cast<int>(app.notes().releases.size());
    index_ = std::clamp(index_, 0, std::max(0, count - 1));
    if (input.is_pressed(Action::back) || (news_ && input.is_pressed(Action::confirm)))
    {
        active_ = false;
        feedback.play(Cue::back);
        return;
    }
    if (input.nav == Direction::left || input.nav == Direction::right)
    {
        const int to = index_ + (input.nav == Direction::right ? 1 : -1);
        if (to >= 0 && to < count)
        {
            show(to);
            feedback.play(Cue::focus);
        }
    }
    if ((input.nav == Direction::up || input.nav == Direction::down) && most_ > 0.0f)
        scroll_.target = std::clamp(scroll_.target + (input.nav == Direction::down ? 3.0f : -3.0f) * kLine, 0.0f, most_);
    scroll_.update(dt, 14.0f);
}

void NotesPage::draw(hui::gfx::DrawList &list, const hui::ui::Fonts &fonts, const Look &look, const App &app) const
{
    const Notes &notes = app.notes();
    const int count = static_cast<int>(notes.releases.size());
    const Notes::Release *r = index_ < count ? &notes.releases[static_cast<std::size_t>(index_)] : nullptr;
    ui::text(list, fonts.display, news_ && r && r->version == notes.current ? "What's new in " ROMM_APP : "Release notes", kMargin, 240, 64,
             look.text);
    if (!r)
    {
        ui::text(list, fonts.regular, notes.known && !notes.loading ? (notes.error.empty() ? "None yet" : notes.error) : "Asking GitHub",
                 kMargin, 310, 28, look.muted);
        most_ = 0.0f;
        return;
    }
    float x = kMargin;
    x += ui::text(list, fonts.semibold, r->version, x, 300, 30, look.accent) + 24;
    std::string about = r->date;
    if (r->version == notes.current)
        about += std::string(about.empty() ? "" : "  \xC2\xB7  ") + "The one you have";
    ui::text(list, fonts.regular, about, x, 300, 26, look.muted);

    const float in = hui::tween::stagger(age_, 0, 0.0f, 0.35f);
    list.push_opacity(in);
    list.push_clip({kPage.x - 8, kPage.y, kPage.w, kPage.h});
    touch::zone(list, kPage, this, -1);
    const float top = kPage.y + 34;
    float y = top - scroll_.value + 16 * (1.0f - in);
    bool first = true;
    for (const NoteLine &n : note_lines(r->notes))
    {
        const bool head = n.kind == NoteLine::heading;
        const float indent = n.kind == NoteLine::bullet ? 34.0f + 34.0f * static_cast<float>(n.depth) : 0.0f;
        if (head)
            y += first ? 6.0f : 26.0f;
        if (n.kind == NoteLine::bullet)
            list.circle(kPage.x + indent - 20, y - 9, n.depth ? 3.0f : 4.5f, look.accent);
        ui::paragraph(list, head ? fonts.semibold : fonts.regular, n.words, kPage.x + indent, y, head ? 30.0f : kText, kWidth - indent, kLine,
                      look.text.with_alpha(head ? 1.0f : 0.88f));
        const auto lines = (head ? fonts.semibold : fonts.regular).font->wrap(n.words, head ? 30.0f : kText, kWidth - indent).size();
        y += static_cast<float>(lines) * kLine + (head ? 10.0f : 8.0f);
        first = false;
    }
    list.pop_clip();
    list.pop_opacity();
    most_ = std::max(0.0f, y + scroll_.value - top - kPage.h + 24);
    if (scroll_.value < most_ - 1.0f)
        list.triangle({kPage.x + kWidth + 40, kPage.y + kPage.h - 14, 18, 10}, look.text.with_alpha(0.6f), 0.0f, 3.14159f);
}

std::vector<ui::Hint> NotesPage::hints(const App &app) const
{
    std::vector<ui::Hint> out;
    const bool more = app.notes().releases.size() > 1;
    if (most_ > 0.0f || more)
        out.push_back({ui::Button::dpad, !more ? "Scroll" : most_ > 0.0f ? "Scroll, other versions" : "Other versions"});
    out.push_back(news_ ? ui::Hint{ui::Button::cross, "Continue"} : ui::Hint{ui::Button::circle, "Back"});
    return out;
}

} // namespace rommps
