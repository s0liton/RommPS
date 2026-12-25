// RommDeck, the Steam Deck app: RommPS's screens in an SDL3 window, drawn by the kit's
// OpenGL renderer. The sync service (platform/steamdeck) does the work; the
// app talks to it on 127.0.0.1, as RommPS talks to the payload on the PS5.
//
// Game Mode (gamescope) gets a full-screen window; Desktop Mode a window of
// the Deck's size that can be resized, or made full screen with F11. One copy
// runs per user; it leaves the way deck_life.hpp says.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "deck_kit.hpp"
#include "deck_life.hpp"
#include "deck_prelude.h"
#include "deck_touch.hpp"
#include "launch.hpp"
#include "rommps_api.hpp"

#include "app/concept.hpp"
#include "gfx/draw_list.hpp"
#include "gfx/gl_program.hpp"
#include "platform/ps5/system.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <cstdarg>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace ps5ui
{
std::unique_ptr<hui::app::Concept> make_screen(hui::app::Context &context);
}
extern "C" void rommps_set_renderer(void *renderer);
// The frame's cues in the interface sounds picked in Settings (rommps_look.cpp).
extern "C" void rommps_play_sounds(hui::ui::Feedback &feedback, hui::audio::Mixer &mixer, hui::audio::SoundBank &menu,
                                   hui::audio::SoundBank &kit, hui::audio::SoundSet design);

// RommPS's test-run switch (ps5/src/main.cpp on the PS5): never one here.
bool ps5TestRun = false;

extern "C" void say(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    std::fprintf(stderr, "[rommdeck %9.3f] ", now_seconds());
    std::vfprintf(stderr, format, args);
    va_end(args);
    std::fputc('\n', stderr);
}

extern "C" double now_seconds(void)
{
    return static_cast<double>(SDL_GetTicksNS()) / 1e9;
}

// The kit's own system calls (platform/ps5/system.hpp names them).
namespace hui::sys
{
std::int64_t monotonic_us()
{
    return static_cast<std::int64_t>(SDL_GetTicksNS() / 1000);
}
void log(const char *format, ...)
{
    char line[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    say("%s", line);
}
bool hide_splash_screen()
{
    return true;
}
void sleep_us(std::uint32_t microseconds)
{
    usleep(microseconds);
}
void park()
{
    for (;;)
        usleep(100000);
}
void quit()
{
    _exit(0); // never exit(): deck_life.hpp
}
} // namespace hui::sys

namespace
{

// The kit's fonts and sounds: ROMMPS_ASSETS, else assets/ beside the program.
std::string assets_dir()
{
    if (const char *env = std::getenv("ROMMPS_ASSETS"); env && *env)
        return env;
    const char *base = SDL_GetBasePath();
    return std::string(base ? base : "./") + "assets";
}

// The frame just drawn, as a binary PPM (top row first).
void save_frame(const std::string &path, int w, int h)
{
    std::vector<unsigned char> rgb(static_cast<size_t>(w) * h * 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, rgb.data());
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f)
        return;
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = h - 1; y >= 0; y--)
        std::fwrite(rgb.data() + static_cast<size_t>(y) * w * 3, 1, static_cast<size_t>(w) * 3, f);
    std::fclose(f);
    say("saved the frame to %s", path.c_str());
}

// Development: ROMMPS_PRESS="1.5:r1,3:cross,4:down" presses those buttons at
// those seconds, as the PS5's test runs do, to reach a screen for ROMMPS_SHOT.
struct Press
{
    double at;
    std::uint32_t bit;
    hui::Direction nav;
    bool done;
};

std::vector<Press> scripted_presses(double start)
{
    std::vector<Press> out;
    const char *env = std::getenv("ROMMPS_PRESS");
    for (const char *p = env; p && *p;)
    {
        char name[16] = "";
        double t = 0;
        int used = 0;
        if (std::sscanf(p, "%lf:%15[a-z0-9]%n", &t, name, &used) != 2)
            break;
        p += used + (p[used] == ',');
        const std::string n = name;
        Press press{start + t, 0, hui::Direction::none, false};
        if (n == "up")
            press.nav = hui::Direction::up;
        else if (n == "down")
            press.nav = hui::Direction::down;
        else if (n == "left")
            press.nav = hui::Direction::left;
        else if (n == "right")
            press.nav = hui::Direction::right;
        else if (n == "cross" || n == "a")
            press.bit = hui::action_bit(hui::Action::confirm);
        else if (n == "circle" || n == "b")
            press.bit = hui::action_bit(hui::Action::back);
        else if (n == "triangle" || n == "y")
            press.bit = hui::action_bit(hui::Action::north);
        else if (n == "square" || n == "x")
            press.bit = hui::action_bit(hui::Action::west);
        else if (n == "l1")
            press.bit = hui::action_bit(hui::Action::page_prev);
        else if (n == "r1")
            press.bit = hui::action_bit(hui::Action::page_next);
        else if (n == "l2")
            press.bit = hui::action_bit(hui::Action::jump_prev);
        else if (n == "r2")
            press.bit = hui::action_bit(hui::Action::jump_next);
        else if (n == "options")
            press.bit = hui::action_bit(hui::Action::menu);
        else
            continue;
        out.push_back(press);
    }
    return out;
}

// The touch screen and the mouse, in the canvas's coordinates: one pointer,
// the first finger down. The mouse's cursor shows while it moves and hides
// again for the pad, the keyboard or a finger.
class Pointer
{
  public:
    explicit Pointer(SDL_Window *window) : window_(window) {}

    void event(const SDL_Event &e)
    {
        switch (e.type)
        {
        case SDL_EVENT_FINGER_DOWN:
            cursor(false);
            if (fingered_)
                break;
            fingered_ = true;
            finger_ = e.tfinger.fingerID;
            rommps::touch::down(canvas_x(e.tfinger.x), canvas_y(e.tfinger.y));
            break;
        case SDL_EVENT_FINGER_MOTION:
            if (fingered_ && e.tfinger.fingerID == finger_)
                rommps::touch::move(canvas_x(e.tfinger.x), canvas_y(e.tfinger.y));
            break;
        case SDL_EVENT_FINGER_UP:
            if (fingered_ && e.tfinger.fingerID == finger_)
            {
                rommps::touch::move(canvas_x(e.tfinger.x), canvas_y(e.tfinger.y));
                rommps::touch::up();
                fingered_ = false;
            }
            break;
        case SDL_EVENT_FINGER_CANCELED:
            if (fingered_ && e.tfinger.fingerID == finger_)
            {
                rommps::touch::cancel();
                fingered_ = false;
            }
            break;
        // The mouse, but not the one SDL makes up from the touch screen
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            if (e.button.which != SDL_TOUCH_MOUSEID && e.button.button == SDL_BUTTON_LEFT && !fingered_)
            {
                mouse_down_ = true;
                rommps::touch::down(mouse_x(e.button.x), mouse_y(e.button.y));
            }
            break;
        case SDL_EVENT_MOUSE_MOTION:
            if (e.motion.which == SDL_TOUCH_MOUSEID)
                break;
            cursor(true);
            if (mouse_down_)
                rommps::touch::move(mouse_x(e.motion.x), mouse_y(e.motion.y));
            break;
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (e.button.which != SDL_TOUCH_MOUSEID && e.button.button == SDL_BUTTON_LEFT && mouse_down_)
            {
                mouse_down_ = false;
                rommps::touch::move(mouse_x(e.button.x), mouse_y(e.button.y));
                rommps::touch::up();
            }
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            if (e.wheel.which != SDL_TOUCH_MOUSEID)
                rommps::touch::wheel(mouse_x(e.wheel.mouse_x), mouse_y(e.wheel.mouse_y),
                                     e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.y : e.wheel.y);
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            rommps::touch::cancel();
            fingered_ = false;
            mouse_down_ = false;
            break;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN: cursor(false); break;
        default: break;
        }
    }

  private:
    // The canvas sits in the window as the renderer's present() puts it:
    // scaled to fit, centred.
    hui::gfx::Viewport viewport(int *w, int *h) const
    {
        SDL_GetWindowSizeInPixels(window_, w, h);
        return hui::gfx::fit_viewport(*w, *h, hui::gfx::kVirtualWidth, hui::gfx::kVirtualHeight);
    }
    // From 0..1 across the window
    float canvas_x(float nx) const
    {
        int w = 0, h = 0;
        const hui::gfx::Viewport v = viewport(&w, &h);
        return (nx * static_cast<float>(w) - v.offset_x) / v.scale;
    }
    float canvas_y(float ny) const
    {
        int w = 0, h = 0;
        const hui::gfx::Viewport v = viewport(&w, &h);
        return (ny * static_cast<float>(h) - v.offset_y) / v.scale;
    }
    // From the window's points
    float mouse_x(float x) const
    {
        int w = 0, h = 0;
        SDL_GetWindowSize(window_, &w, &h);
        return canvas_x(w > 0 ? x / static_cast<float>(w) : 0.0f);
    }
    float mouse_y(float y) const
    {
        int w = 0, h = 0;
        SDL_GetWindowSize(window_, &w, &h);
        return canvas_y(h > 0 ? y / static_cast<float>(h) : 0.0f);
    }
    void cursor(bool shown)
    {
        if (shown == cursor_)
            return;
        cursor_ = shown;
        if (shown)
            SDL_ShowCursor();
        else
            SDL_HideCursor();
    }

    SDL_Window *window_;
    SDL_FingerID finger_ = 0;
    bool fingered_ = false; // finger_ is down
    bool mouse_down_ = false;
    bool cursor_ = false;
};

// Development: ROMMPS_TOUCH="2:tap:960:700,3:drag:960:900:960:300,5:hold:400:500"
// touches the canvas (1920 wide) at those seconds: a tap, a quarter-second
// drag (a fling), or a finger resting a second and a half.
struct Stroke
{
    double at, ends;
    float x, y, x2, y2;
    bool down = false, done = false;
};

std::vector<Stroke> scripted_touches(double start)
{
    std::vector<Stroke> out;
    const char *env = std::getenv("ROMMPS_TOUCH");
    for (const char *p = env; p && *p;)
    {
        char kind[8] = "";
        double t = 0;
        float x = 0, y = 0, x2 = 0, y2 = 0;
        int used = 0;
        if (std::sscanf(p, "%lf:%7[a-z]:%f:%f%n", &t, kind, &x, &y, &used) != 4)
            break;
        p += used;
        const std::string k = kind;
        if (k == "drag")
        {
            if (std::sscanf(p, ":%f:%f%n", &x2, &y2, &used) != 2)
                break;
            p += used;
        }
        p += *p == ',';
        const double length = k == "tap" ? 0.05 : k == "hold" ? 1.5 : 0.25;
        out.push_back({start + t, start + t + length, x, y, k == "drag" ? x2 : x, k == "drag" ? y2 : y});
    }
    return out;
}

void play_touches(std::vector<Stroke> &strokes, double now)
{
    for (Stroke &s : strokes)
    {
        if (s.done || now < s.at)
            continue;
        const float f = static_cast<float>(std::min(1.0, (now - s.at) / (s.ends - s.at)));
        const float x = s.x + (s.x2 - s.x) * f, y = s.y + (s.y2 - s.y) * f;
        if (!s.down)
        {
            s.down = true;
            rommps::touch::down(s.x, s.y);
        }
        rommps::touch::move(x, y);
        if (now >= s.ends)
        {
            rommps::touch::up();
            s.done = true;
        }
    }
}

bool in_game_mode()
{
    const char *desktop = std::getenv("XDG_CURRENT_DESKTOP");
    return std::getenv("GAMESCOPE_WAYLAND_DISPLAY") || (desktop && !std::strcmp(desktop, "gamescope"));
}

// How hard to work. The whole frame rate while the window is seen and used;
// on the desktop, behind another window, ten frames a second; minimized or
// hidden, a check on the service now and then and no drawing at all. Nothing
// waits on the app meanwhile: downloads and syncs are the service's. In Game
// Mode gamescope says little about focus and the app is the game on screen,
// so there it always runs flat out.
enum class Pace
{
    full,
    background,
    hidden
};

constexpr Sint32 kBackgroundFrameMs = 100;
constexpr Sint32 kHiddenTickMs = 500;

Pace pace_of(SDL_Window *window, bool game_mode)
{
    if (game_mode)
        return Pace::full;
    const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
    if (flags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED))
        return Pace::hidden;
    return (flags & SDL_WINDOW_INPUT_FOCUS) ? Pace::full : Pace::background;
}

// Another launch knocked: this window comes forward instead. On X11 a
// minimized window is an unmapped one, and showing it is how it comes back.
// Wayland's KWin may only flash the task bar (focus stealing prevention);
// gamescope shows the game it shows. Either way the second copy is gone.
void come_forward(SDL_Window *window)
{
    say("launched again: coming forward");
    SDL_ShowWindow(window);
    if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED)
        SDL_RestoreWindow(window);
    SDL_RaiseWindow(window);
}

// A game: its emulator runs as this app's child, so Steam sees one game from
// start to end, and the app sits still meanwhile. No drawing, no sound, and
// what the gamepad does is none of its business.
void run_game(const rommps::Launch &game, deck::Kit &kit, SDL_Window *window)
{
    std::vector<char *> argv;
    for (const std::string &a : game.argv)
        argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);
    say("starting %s: %s", game.emulator.c_str(), game.argv.back().c_str());
    const double began = now_seconds();
    const pid_t pid = fork();
    if (pid == 0)
    {
        // AppImages believe an APPDIR that's already set, and it's ours.
        for (const char *name : {"APPDIR", "APPIMAGE", "ARGV0", "OWD"})
            unsetenv(name);
        if (chdir(game.cwd.c_str()) != 0 && chdir("/") != 0)
            _exit(127);
        for (int fd = 3; fd < 1024; ++fd)
            close(fd);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    int status = 0;
    if (pid > 0)
    {
        kit.set_background(true);
        SDL_Event e;
        while (waitpid(pid, &status, WNOHANG) == 0)
        {
            deck::knocked(); // still here, for a second copy that asks
            for (bool got = SDL_WaitEventTimeout(&e, 200); got; got = SDL_PollEvent(&e))
            {
                if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                    deck::leave(kit, "closed while a game ran");
                kit.event(e);
            }
        }
        SDL_FlushEvents(SDL_EVENT_KEY_DOWN, SDL_EVENT_GAMEPAD_SENSOR_UPDATE);
        kit.input(); // whatever was pressed on the way out
        kit.set_background(false);
        SDL_RaiseWindow(window);
    }
    const bool bad = pid < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0;
    say("%s closed after %d seconds%s", game.emulator.c_str(), static_cast<int>(now_seconds() - began),
        bad ? ", with an error" : "");
    rommps::launch_over(bad && now_seconds() - began < 5.0);
}

// The AppImage this runs from, or nothing. $APPIMAGE alone won't do: started
// from another AppImage (a launcher, a terminal), it's that one's, and the
// update would go right over it.
std::string own_appimage()
{
    const char *image = getenv("APPIMAGE"), *dir = getenv("APPDIR");
    char exe[PATH_MAX], root[PATH_MAX];
    if (!image || image[0] != '/' || !dir || !realpath("/proc/self/exe", exe) || !realpath(dir, root))
        return "";
    const size_t n = std::strlen(root);
    return n > 1 && !std::strncmp(exe, root, n) && exe[n] == '/' ? image : "";
}

// The AppImage this runs from, for the service to replace when there's a new
// version (src/update.c). The tarball's app has none, and says that too.
void tell_appimage()
{
    const std::string path = rommps::service_dir() + "/appimage", part = path + ".part";
    const std::string image = own_appimage();
    if (image.empty())
    {
        unlink(path.c_str());
        return;
    }
    mkdir(rommps::service_dir().c_str(), 0755); // the first launch can be ahead of the service
    if (std::FILE *f = std::fopen(part.c_str(), "w"))
    {
        std::fprintf(f, "%s\n", image.c_str());
        if (std::fclose(f) == 0)
            std::rename(part.c_str(), path.c_str());
    }
}

// The new AppImage, in this one's place: the same process, so Steam doesn't
// see the app close.
void start_over(char **argv)
{
    const std::string image = own_appimage();
    if (image.empty())
        return;
    say("starting over, from the new %s", image.c_str());
    for (const char *name : {"APPDIR", "APPIMAGE", "ARGV0", "OWD"})
        unsetenv(name);
    argv[0] = const_cast<char *>(image.c_str());
    for (int fd = 3; fd < 1024; ++fd)
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    execv(image.c_str(), argv);
    say("couldn't: %s", std::strerror(errno));
    setenv("APPIMAGE", image.c_str(), 1);
}

} // namespace

int main(int argc, char **argv)
{
    deck::catch_quit_signals();
    if (!deck::first_instance())
        return 0;
    tell_appimage();
    const bool game_mode = in_game_mode();
    bool fullscreen = game_mode;
    for (int i = 1; i < argc; i++)
    {
        if (!std::strcmp(argv[i], "--fullscreen"))
            fullscreen = true;
        else if (!std::strcmp(argv[i], "--windowed"))
            fullscreen = false;
    }
    // The window's class (and Wayland app_id): the AppStream id, which every
    // menu entry names in StartupWMClass so the window gets its icon.
    SDL_SetAppMetadata("RommDeck", nullptr, "io.github.s0liton.RommDeck");
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_AUDIO))
    {
        say("SDL: %s", SDL_GetError());
        return 1;
    }
    deck::wake_on_knocks();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_Window *window = SDL_CreateWindow("RommDeck", 1280, 800,
                                          SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                                              (fullscreen ? SDL_WINDOW_FULLSCREEN : 0));
    // The Deck does 4.6. Mesa's software renderer (a VM, a desktop without its
    // GPU driver, AppImageHub's test machine) stops at 4.5, and the kit's
    // shaders want 4.3 at the least (uniform locations). Newest that works wins,
    // and the shaders get compiled for that.
    static constexpr struct
    {
        int major, minor;
        const char *glsl;
    } gl_versions[] = {{4, 6, "#version 460 core\n"}, {4, 5, "#version 450 core\n"}, {4, 3, "#version 430 core\n"}};
    SDL_GLContext gl = nullptr;
    for (const auto &v : gl_versions)
    {
        if (!window)
            break;
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, v.major);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, v.minor);
        if ((gl = SDL_GL_CreateContext(window)))
        {
            hui::gfx::set_glsl_prefix(v.glsl);
            break;
        }
    }
    if (!gl)
    {
        say("OpenGL 4.3 or newer: %s", SDL_GetError());
        return 1;
    }
    SDL_GL_SetSwapInterval(1);
    SDL_HideCursor();
    say("OpenGL %s on %s, %s", reinterpret_cast<const char *>(glGetString(GL_VERSION)),
        reinterpret_cast<const char *>(glGetString(GL_RENDERER)), fullscreen ? "full screen" : "windowed");

    deck::Kit kit;
    if (!kit.init(assets_dir()))
        return 1;
    rommps_set_renderer(static_cast<hui::gfx::Renderer *>(&kit.renderer));

    hui::Settings choices;
    hui::app::Telemetry telemetry;
    hui::app::Context context{kit.fonts, kit.catalog, telemetry, choices};
    std::unique_ptr<hui::app::Concept> screen = ps5ui::make_screen(context);
    screen->enter();
    kit.apply(choices);
    hui::ui::Feedback feedback;
    feedback.play(hui::audio::Cue::welcome);
    hui::app::Frame frame;

    // Development: ROMMPS_SHOT=<file.ppm> saves the frame drawn ROMMPS_SHOT_AFTER
    // seconds in (3 by default) and quits, to see the screens without a display.
    struct
    {
        std::string path;
        double at = 0.0;
    } shot;
    if (const char *p = std::getenv("ROMMPS_SHOT"); p && *p)
    {
        shot.path = p;
        const char *a = std::getenv("ROMMPS_SHOT_AFTER");
        shot.at = now_seconds() + (a && *a ? std::atof(a) : 3.0);
    }

    std::vector<Press> presses = scripted_presses(now_seconds());
    Pointer pointer(window);
    std::vector<Stroke> strokes = scripted_touches(now_seconds());
    const bool scripted = !shot.path.empty() || !presses.empty() || !strokes.empty(); // never slowed

    Uint64 last = SDL_GetTicksNS();
    float options_held = 0.0f; // holding the menu button a second closes, as on the PS5
    for (;;)
    {
        // Out of sight or out of focus, the loop sleeps until something
        // happens or the next frame is due
        Pace pace = scripted ? Pace::full : pace_of(window, game_mode);
        SDL_Event e;
        bool got = pace == Pace::full
                       ? SDL_PollEvent(&e)
                       : SDL_WaitEventTimeout(&e, pace == Pace::hidden ? kHiddenTickMs : kBackgroundFrameMs);
        for (; got; got = SDL_PollEvent(&e))
        {
            // The window's close button: out, now, without waiting on the
            // quit event SDL may or may not send after it
            if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                deck::leave(kit, "the window was closed");
            if (e.type == SDL_EVENT_QUIT)
                deck::leave(kit, "SDL asked to quit");
            if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_F11 && !e.key.repeat)
                SDL_SetWindowFullscreen(window, !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
            kit.event(e);
            pointer.event(e);
        }
        if (deck::knocked())
            come_forward(window);
        pace = scripted ? Pace::full : pace_of(window, game_mode);
        kit.set_background(pace != Pace::full);
        const Uint64 now = SDL_GetTicksNS();
        const float dt = std::min(static_cast<float>(now - last) / 1e9f, 0.05f);
        last = now;

        play_touches(strokes, now_seconds());
        rommps::touch::frame(dt);
        hui::InputFrame input = rommps::touch::buttons(kit.input());
        for (Press &p : presses)
            if (!p.done && now_seconds() >= p.at)
            {
                p.done = true;
                input.pressed |= p.bit;
                input.held |= p.bit;
                if (p.nav != hui::Direction::none)
                    input.nav = p.nav;
                break; // one a frame
            }
        options_held = (input.held & hui::action_bit(hui::Action::menu)) ? options_held + dt : 0.0f;
        if (options_held >= 1.0f)
            deck::leave(kit, "the menu button was held");
        if (rommps::take_restart())
            start_over(argv);
        if (rommps::Launch game; rommps::take_launch(game))
        {
            run_game(game, kit, window);
            last = SDL_GetTicksNS();
            continue;
        }
        telemetry.push(dt * 1000.0f);
        screen->update(input, dt, feedback);
        if (context.settings_changed)
        {
            context.settings_changed = false;
            kit.apply(choices);
        }
        // The sounds picked in Settings take the cues; the kit's play is left the rumble.
        rommps_play_sounds(feedback, kit.mixer, kit.sounds, kit.recorded, screen->info().sounds);
        kit.play(feedback, screen->info().sounds, choices.haptics);
        feedback.clear();
        kit.tick(dt);
        if (pace == Pace::hidden)
            continue; // nobody to draw for

        frame.reset();
        frame.glass_texture = kit.renderer.glass_texture();
        rommps::touch::clear_zones();
        screen->draw(frame);
        kit.renderer.begin();
        kit.renderer.backdrop(frame.backdrop);
        kit.renderer.draw(frame.scene);
        if (frame.glass)
            kit.renderer.glass();
        kit.renderer.draw(frame.overlay);
        kit.renderer.backdrop(frame.post);

        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, w, h);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        kit.renderer.present(0, w, h, hui::gfx::kVirtualWidth, hui::gfx::kVirtualHeight);
        if (!shot.path.empty() && now_seconds() >= shot.at)
        {
            save_frame(shot.path, w, h);
            deck::leave(kit, "the frame is saved");
        }
        SDL_GL_SwapWindow(window);
        if (scripted)
        {
            // Without a display nothing else paces it, and the frames pile up.
            glFinish();
            SDL_Delay(12);
        }
    }
}
