// A game about to start on a Steam Deck: the service says what to run, and the
// app's main loop runs it (platform/steamdeck/app/src/main.cpp), since that's
// who has the screen. The consoles' service starts games itself.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>
#include <vector>

namespace rommps
{

struct Launch
{
    std::vector<std::string> argv;
    std::string cwd;
    std::string emulator; // its name, for messages
};

// Moves the waiting one to out; false when there's none.
bool take_launch(Launch &out);
// The emulator closed: failed, when it never really got going.
void launch_over(bool failed);

// True once, when RommDeck's AppImage was replaced and it's time to start over.
bool take_restart();

} // namespace rommps
