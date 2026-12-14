// The desktop frontend's options, chosen by a game project.
//
// The SDL frontend (main.cpp) has options a player may want to set once rather than type on the command line each
// time: the internal scale, fullscreen, which display, vsync, how the finished frame is scaled to the window, and
// texture anisotropy. A game project that keeps its own settings file installs one hook, from a static initializer
// in its SOURCES. The frontend calls the hook once, after SDL starts and before it creates the window, with every
// field at the value that keeps today's behaviour. The hook changes what it wants. A command-line flag (--scale,
// --fullscreen) still wins over the hook.
//
// None of this reaches the guest: these are the host's choices about how the game is shown. (The internal scale
// reaches it in one place, a copy the game reads back with the CPU; see docs/graphics.md.)
//
// Free of SDL, so that a game's sources still link into the benchmark, which never calls the hook.
#pragma once

namespace desktop {

struct FrontendConfig {
    // The EFB's supersampling, 1 to gx::kMaxInternalScale. 0 is the frontend's default (2). -1 is chosen from the
    // display the window opens on: the smallest scale whose 4:3 picture is at least as tall as the display.
    int internal_scale = 0;
    // -1 leaves it to the command line (windowed unless --fullscreen). 0 windowed, 1 borderless fullscreen.
    int fullscreen = -1;
    // The display the window opens on, by SDL's index. -1 is the one SDL picks.
    int display = -1;
    // The swap interval: 0 presents as soon as a frame is drawn (no vsync, the old behaviour), 1 waits for the
    // display's refresh, -1 waits unless the frame is late (adaptive; 1 where the driver has no adaptive vsync).
    int swap_interval = 0;
    // How the finished frame is scaled to the window (gx::OutputFilter): 0 bilinear (the old behaviour), 1 area,
    // 2 sharp.
    int output_filter = 0;
    // The most anisotropic filtering a texture is sampled with. 1 is none (the old behaviour).
    float anisotropy = 1.0f;
    // The frontend's built-in keyboard map onto the pad (Return Start, X A, Z B, Q L, W R, the arrows the stick, and
    // the rest). A game whose own keyboard controls use those keys turns it off. controls.txt still applies.
    bool keyboard_defaults = true;
};

// The one hook; null removes it.
using FrontendConfigHook = void (*)(FrontendConfig& cfg);
void set_frontend_config_hook(FrontendConfigHook hook);
FrontendConfigHook frontend_config_hook();

}  // namespace desktop
