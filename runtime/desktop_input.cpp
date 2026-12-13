// The desktop frontend's device hook and mouse capture request: see desktop_input.h. The frontend side of both
// is in main.cpp; this half has no SDL in it, so that a game's sources link into every target.
#include "desktop_input.h"
#include <atomic>

namespace desktop {
namespace {
std::atomic<InputHook> g_hook{nullptr};
std::atomic<bool> g_capture{false};
}  // namespace

void set_input_hook(InputHook hook) { g_hook = hook; }
InputHook input_hook() { return g_hook; }
void capture_mouse(bool on) { g_capture = on; }
bool mouse_capture_wanted() { return g_capture; }

}  // namespace desktop
