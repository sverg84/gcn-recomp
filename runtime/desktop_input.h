// The desktop frontend's devices, for a game project that wants more of them than the GameCube pad.
//
// The SDL frontend (main.cpp) builds the pad from the keyboard, the first game controller and controls.txt
// (input_map.h). A game whose controls on a PC go beyond that -- aiming with the mouse, a modern controller's
// layout -- installs one hook, from a static initializer in its SOURCES, and is called with what the frontend
// read, after that mapping, with the pad as built so far. It may change the pad, and keep anything else it wants
// for its own hooks.
//
// The hook runs on the frontend's thread, once each time it builds the pad, which is not the guest's timeline.
// What the game takes from it beyond the pad has to reach the guest thread through input_pose (input_log.h), read
// there, so that the input log has it and a replay gives the game the same values; deltas (the mouse's) are summed
// here and taken whole at each guest read. Without a hook nothing changes: the pad is built as it always was and
// the mouse is never captured.
//
// Free of SDL, so that a game's sources still link into the benchmark, which has no frontend and never calls the
// hook.
#pragma once
#include "hw/pad.h"
#include "vr_game.h"
#include <cstdint>

namespace desktop {

struct Input {
    // The keyboard, indexed by SDL scancode, which is the USB HID usage id (4 is A, 40 Return, 41 Escape):
    // `keys[sc]` is nonzero while the key is down. `key_count` entries. Null when the window has no keyboard.
    const uint8_t* keys = nullptr;
    int key_count = 0;

    // The first game controller, by position (vr::Gamepad: south, east, ..., sticks up positive, triggers 0..1).
    // All zero when there is none, or when controls.txt names it (the file's bindings are then its only use).
    bool has_gamepad = false;
    vr::Gamepad gamepad;

    // The mouse since the previous call: motion in pixels (right and down positive; unbounded while captured),
    // wheel clicks (away from the user positive), and the buttons held now.
    float mouse_dx = 0.0f, mouse_dy = 0.0f;
    int wheel = 0;
    enum : uint32_t { MouseLeft = 1u << 0, MouseMiddle = 1u << 1, MouseRight = 1u << 2, MouseX1 = 1u << 3, MouseX2 = 1u << 4 };
    uint32_t mouse_buttons = 0;

    // Whether the window has the keyboard's focus, and whether the mouse is captured (capture_mouse) right now.
    bool focused = false;
    bool mouse_captured = false;
};

// Called with each read of the devices, and the pad built from them (buttons added, sticks and triggers already
// set by the default mapping and controls.txt). One hook; null removes it.
using InputHook = void (*)(const Input& in, PadState& p);
void set_input_hook(InputHook hook);
InputHook input_hook();

// Asks for the mouse to be captured: the pointer hidden and held in the window, its motion unbounded, for a
// game that turns with the mouse. When is the game's choice (in play, say, and not in its menus); the frontend
// applies it on its thread, and only while the window has the focus. Off until asked; any thread.
void capture_mouse(bool on);
bool mouse_capture_wanted();

}  // namespace desktop
