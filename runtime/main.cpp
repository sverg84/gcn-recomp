// Entry point and SDL frontend: window, input, audio. The main thread executes GX
// batches produced by the guest thread.
#include "runtime.h"
#include "platform.h"
#include "input_script.h"
#include "input_log.h"
#include "input_map.h"
#include "desktop_input.h"
#include "frontend_config.h"
#include "gx/render_gl.h"
#include "gx/gl.h"
#include "hw/pad.h"
#include "vr_game.h"
#include "telemetry.h"
#include "record.h"
#ifdef GCN_OPENXR
#include "xr_desktop.h"
#endif
#ifdef _WIN32
// Console app: keep our own main() rather than SDL2main's WinMain shim.
#define SDL_MAIN_HANDLED
#endif
#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

uint32_t boot_load(const char* iso_path);
void debug_dump_threads();
void debug_sampler_start();
bool write_png(const char* path, const uint8_t* rgba, int w, int h);

// ---------------------------------------------------------------------------
// --eye renders through the stereo path into an offscreen target and shows that in the
// window instead of the flat frame: the eye sits where the game's camera is, looking
// straight ahead with a 90 degree field, so a VR change can be looked at here before it
// goes anywhere near a headset. --first-person puts the eye wherever the game project's
// eye hook says (render_set_first_person), on the player's vehicle for a racing game.
// --dump-dir/--dump-every write the eye's frames as PNGs.
// ---------------------------------------------------------------------------
static bool g_eye_mode = false;
static GLuint g_eye_fbo, g_eye_tex, g_eye_depth;
static const int kEyeW = 960, kEyeH = 720;
// The game's VR settings (eye_init), for the eye's planes and the HUD frame's placement.
static VrConfig g_eye_cfg;

static void eye_init() {
    glGenTextures(1, &g_eye_tex);
    glBindTexture(GL_TEXTURE_2D, g_eye_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kEyeW, kEyeH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenRenderbuffers(1, &g_eye_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, g_eye_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, kEyeW, kEyeH);
    glGenFramebuffers(1, &g_eye_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_eye_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_eye_tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_eye_depth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fatal("eye fbo incomplete");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    // The game's VR settings as a headset would have them -- its defaults, then ./vr.txt --
    // so the preview shows what the game's hooks do: its world pitch, its depth layers and
    // what its eye filter leaves out.
    const VrConfig& c = g_eye_cfg = vr::load_config(".");
    gx::render_set_world_pitch(c.world_pitch_deg * 3.14159265f / 180.0f);
    gx::render_set_depth_layers(c.background_band, c.foreground_band, c.foreground_scale, c.hud_band, c.hud_band_scale);
    gx::render_set_hud_push(c.hud_push_below, c.hud_push_to);
    gx::render_set_view_space_world(c.view_space_world);
    gx::render_set_eye_filter(vr::game_hooks().eye_filter);
    gx::render_set_vr_morph(1.0f, nullptr);
}

// Column-major, as glUniformMatrix4fv takes them. The view is the identity: the eye is
// wherever the renderer's world transform puts it.
static void eye_matrices(float* proj, float* view, float* hud) {
    const float fov = 1.0f;   // tan(45 deg): a 90 degree vertical field
    const float aspect = (float)kEyeW / (float)kEyeH;
    const float u = g_eye_cfg.units_per_metre;
    const float n = g_eye_cfg.near_m * u, f = g_eye_cfg.far_m * u;
    memset(proj, 0, 16 * sizeof(float));
    proj[0] = 1.0f / (fov * aspect);
    proj[5] = 1.0f / fov;
    proj[10] = -(f + n) / (f - n);
    proj[11] = -1.0f;
    proj[14] = -(2.0f * f * n) / (f - n);
    memset(view, 0, 16 * sizeof(float));
    view[0] = view[5] = view[10] = view[15] = 1.0f;
    gx::render_hud_frame(g_eye_cfg.hud_distance_m * u, fov, g_eye_cfg.hud_scale, g_eye_cfg.hud_height_m * u,
                         g_eye_cfg.hud_pitch_deg * 3.14159265f / 180.0f, hud);
}

static void eye_dump(uint32_t n) {
    std::vector<uint8_t> px((size_t)kEyeW * kEyeH * 4), fl(px.size());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_eye_fbo);
    glReadPixels(0, 0, kEyeW, kEyeH, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    const size_t stride = (size_t)kEyeW * 4;
    for (int y = 0; y < kEyeH; y++) memcpy(&fl[y * stride], &px[(size_t)(kEyeH - 1 - y) * stride], stride);
    for (size_t i = 3; i < fl.size(); i += 4) fl[i] = 255;
    char path[512];
    snprintf(path, sizeof(path), "%s/eye_%05u.png", gx::g_dump_dir, n);
    write_png(path, fl.data(), kEyeW, kEyeH);
}

// Stringify, to quote the required GL version in a message without a format argument.
#define GCN_STR_(x) #x
#define GCN_STR(x) GCN_STR_(x)

static void on_interrupt() {
    // GCN_RAM_DUMP=<path>: the guest RAM at the interrupt, for reading the game's state offline.
    if (const char* path = getenv("GCN_RAM_DUMP")) {
        FILE* f = fopen(path, "wb");
        if (!f) perror("GCN_RAM_DUMP");
        else { fwrite(g_mem, 1, RAM_SIZE, f); fclose(f); fprintf(stderr, "RAM written to %s\n", path); }
    }
    plat_watchdog(2, 2);  // never hang in here (stdio locks may be held by other threads)
    input_log_end();
    input_map_shutdown();  // a wheel left pushing is a wheel pushing at nobody
    debug_dump_threads();
    plat_exit_now(1);
}

static void on_fault(const void* fault_addr, int code) {
    if (const char* path = getenv("GCN_RAM_DUMP")) {
        if (FILE* f = fopen(path, "wb")) { fwrite(g_mem, 1, RAM_SIZE, f); fclose(f); fprintf(stderr, "RAM written to %s\n", path); }
    }
    uintptr_t a = (uintptr_t)fault_addr;
    if (a >= (uintptr_t)g_mem && a < (uintptr_t)g_mem + 0x40000000)
        fprintf(stderr, "\nFAULT: guest memory access at (addr & 0x3FFFFFFF) = %08lX\n", (unsigned long)(a - (uintptr_t)g_mem));
    else
        fprintf(stderr, "\nFAULT: host address %p (code %d)\n", fault_addr, code);
    plat_watchdog(2, 2);
    input_log_end();
    input_map_shutdown();
    plat_backtrace_print();
    debug_dump_threads();
    plat_exit_now(1);
}

bool audio_open();

// ---------------------------------------------------------------------------
// Input: keyboard + first game controller -> GC pad 1, and controls.txt (input_map.h)
// ---------------------------------------------------------------------------
static SDL_GameController* g_ctrl;

static uint8_t axis_to_u8(int v, bool invert) {
    float f = v / 32767.0f;
    if (invert) f = -f;
    int r = 128 + (int)(f * 100.0f);
    return (uint8_t)std::clamp(r, 0, 255);
}

// The mouse since the game's hook last saw it (desktop_input.h), summed from the window's events.
static float g_mouse_dx, g_mouse_dy;
static int g_wheel;

// The game's device hook, if it installed one, with what the frontend read; and the mouse captured or let go as
// the game asks, while the window has the focus.
static void desktop_input_hook(const uint8_t* keys, PadState& p) {
    desktop::Input in;
    in.focused = SDL_GetKeyboardFocus() != nullptr;
    const bool capture = desktop::mouse_capture_wanted() && in.focused;
    if (capture != (SDL_GetRelativeMouseMode() == SDL_TRUE)) SDL_SetRelativeMouseMode(capture ? SDL_TRUE : SDL_FALSE);
    const desktop::InputHook hook = desktop::input_hook();
    if (hook) {
        int nkeys = 0;
        SDL_GetKeyboardState(&nkeys);
        in.keys = keys;
        in.key_count = nkeys;
        in.mouse_dx = g_mouse_dx;
        in.mouse_dy = g_mouse_dy;
        in.wheel = g_wheel;
        // SDL's button masks are desktop::Input's: left, middle, right, X1, X2 in bits 0-4.
        in.mouse_buttons = SDL_GetMouseState(nullptr, nullptr) & 0x1F;
        in.mouse_captured = capture;
        if (g_ctrl) {
            using G = vr::Gamepad;
            in.has_gamepad = true;
            auto b = [&](SDL_GameControllerButton btn) { return SDL_GameControllerGetButton(g_ctrl, btn) != 0; };
            auto ax = [&](SDL_GameControllerAxis a) { return std::max(-1.0f, SDL_GameControllerGetAxis(g_ctrl, a) / 32767.0f); };
            G& g = in.gamepad;
            if (b(SDL_CONTROLLER_BUTTON_A)) g.buttons |= G::South;
            if (b(SDL_CONTROLLER_BUTTON_B)) g.buttons |= G::East;
            if (b(SDL_CONTROLLER_BUTTON_X)) g.buttons |= G::West;
            if (b(SDL_CONTROLLER_BUTTON_Y)) g.buttons |= G::North;
            if (b(SDL_CONTROLLER_BUTTON_LEFTSHOULDER)) g.buttons |= G::LeftShoulder;
            if (b(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) g.buttons |= G::RightShoulder;
            if (b(SDL_CONTROLLER_BUTTON_LEFTSTICK)) g.buttons |= G::LeftStick;
            if (b(SDL_CONTROLLER_BUTTON_RIGHTSTICK)) g.buttons |= G::RightStick;
            if (b(SDL_CONTROLLER_BUTTON_DPAD_UP)) g.buttons |= G::Up;
            if (b(SDL_CONTROLLER_BUTTON_DPAD_DOWN)) g.buttons |= G::Down;
            if (b(SDL_CONTROLLER_BUTTON_DPAD_LEFT)) g.buttons |= G::Left;
            if (b(SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) g.buttons |= G::Right;
            if (b(SDL_CONTROLLER_BUTTON_START)) g.buttons |= G::Start;
            if (b(SDL_CONTROLLER_BUTTON_BACK)) g.buttons |= G::Select;
            g.lx = ax(SDL_CONTROLLER_AXIS_LEFTX);
            g.ly = -ax(SDL_CONTROLLER_AXIS_LEFTY);
            g.rx = ax(SDL_CONTROLLER_AXIS_RIGHTX);
            g.ry = -ax(SDL_CONTROLLER_AXIS_RIGHTY);
            g.lt = ax(SDL_CONTROLLER_AXIS_TRIGGERLEFT);
            g.rt = ax(SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        }
        hook(in, p);
    }
    g_mouse_dx = g_mouse_dy = 0.0f;
    g_wheel = 0;
}

// The keyboard, the first game controller and controls.txt, merged into `p`: buttons are
// added, and a stick or trigger is taken over only while it is pushed, so that they can
// share the pad with a headset's controllers (xr_desktop.cpp).
// The frontend's own keyboard map (FrontendConfig::keyboard_defaults), on unless the game turned it off.
static bool g_keyboard_defaults = true;

static void merge_desktop_pad(PadState& p) {
    const uint8_t* k = SDL_GetKeyboardState(nullptr);
    if (g_keyboard_defaults) {
    if (k[SDL_SCANCODE_RETURN]) p.buttons |= PAD_START;
    if (k[SDL_SCANCODE_X]) p.buttons |= PAD_A;
    if (k[SDL_SCANCODE_Z]) p.buttons |= PAD_B;
    if (k[SDL_SCANCODE_C]) p.buttons |= PAD_X;
    if (k[SDL_SCANCODE_S]) p.buttons |= PAD_Y;
    if (k[SDL_SCANCODE_D]) p.buttons |= PAD_Z;
    if (k[SDL_SCANCODE_Q]) { p.buttons |= PAD_L; p.trig_l = 255; }
    if (k[SDL_SCANCODE_W]) { p.buttons |= PAD_R; p.trig_r = 255; }
    if (k[SDL_SCANCODE_I]) p.buttons |= PAD_UP;
    if (k[SDL_SCANCODE_K]) p.buttons |= PAD_DOWN;
    if (k[SDL_SCANCODE_J]) p.buttons |= PAD_LEFT;
    if (k[SDL_SCANCODE_L]) p.buttons |= PAD_RIGHT;
    int sx = 0, sy = 0;
    if (k[SDL_SCANCODE_LEFT]) sx -= 100;
    if (k[SDL_SCANCODE_RIGHT]) sx += 100;
    if (k[SDL_SCANCODE_UP]) sy += 100;
    if (k[SDL_SCANCODE_DOWN]) sy -= 100;
    if (sx || sy) {
        p.stick_x = (uint8_t)(128 + sx);
        p.stick_y = (uint8_t)(128 + sy);
    }
    }
    if (g_ctrl) {
        auto b = [&](SDL_GameControllerButton btn) { return SDL_GameControllerGetButton(g_ctrl, btn); };
        if (b(SDL_CONTROLLER_BUTTON_A)) p.buttons |= PAD_A;
        if (b(SDL_CONTROLLER_BUTTON_X)) p.buttons |= PAD_B;
        if (b(SDL_CONTROLLER_BUTTON_B)) p.buttons |= PAD_X;
        if (b(SDL_CONTROLLER_BUTTON_Y)) p.buttons |= PAD_Y;
        if (b(SDL_CONTROLLER_BUTTON_START)) p.buttons |= PAD_START;
        if (b(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) p.buttons |= PAD_Z;
        if (b(SDL_CONTROLLER_BUTTON_DPAD_UP)) p.buttons |= PAD_UP;
        if (b(SDL_CONTROLLER_BUTTON_DPAD_DOWN)) p.buttons |= PAD_DOWN;
        if (b(SDL_CONTROLLER_BUTTON_DPAD_LEFT)) p.buttons |= PAD_LEFT;
        if (b(SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) p.buttons |= PAD_RIGHT;
        int lx = SDL_GameControllerGetAxis(g_ctrl, SDL_CONTROLLER_AXIS_LEFTX);
        int ly = SDL_GameControllerGetAxis(g_ctrl, SDL_CONTROLLER_AXIS_LEFTY);
        if (abs(lx) > 4000 || abs(ly) > 4000) { p.stick_x = axis_to_u8(lx, false); p.stick_y = axis_to_u8(ly, true); }
        int rx = SDL_GameControllerGetAxis(g_ctrl, SDL_CONTROLLER_AXIS_RIGHTX);
        int ry = SDL_GameControllerGetAxis(g_ctrl, SDL_CONTROLLER_AXIS_RIGHTY);
        if (abs(rx) > 1000 || abs(ry) > 1000) { p.cstick_x = axis_to_u8(rx, false); p.cstick_y = axis_to_u8(ry, true); }
        int lt = SDL_GameControllerGetAxis(g_ctrl, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        int rt = SDL_GameControllerGetAxis(g_ctrl, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        if (lt > 1000) { p.trig_l = std::max(p.trig_l, (uint8_t)(lt * 255 / 32767)); if (lt > 30000) p.buttons |= PAD_L; }
        if (rt > 1000) { p.trig_r = std::max(p.trig_r, (uint8_t)(rt * 255 / 32767)); if (rt > 30000) p.buttons |= PAD_R; }
    }
    input_map_apply(p);
    desktop_input_hook(k, p);
    // The pad's rumble motor on the gamepad, renewed while it runs.
    static bool rumbling = false;
    const bool motor = pad_motor(0);
    if (g_ctrl && (motor || rumbling)) SDL_GameControllerRumble(g_ctrl, motor ? 0x6000 : 0, motor ? 0xA000 : 0, motor ? 200 : 0);
    rumbling = motor;
}

static void update_pad() {
    PadState p;
    p.connected = true;
    merge_desktop_pad(p);
    input_script_apply(p);
    pad_set_state(0, p);
}

// The window's first size and place: the largest 4:3 picture that fits, with its frame,
// in the usable part of the display it opens on (the taskbar or dock left clear), less a
// margin. A fixed size in pixels is too small on a dense display, and one in points can
// be taller than a scaled display, which puts the bottom of the picture off the screen.
static void fit_window_to_display(SDL_Window* win) {
    int disp = SDL_GetWindowDisplayIndex(win);
    SDL_Rect ub;
    if (disp < 0 || SDL_GetDisplayUsableBounds(disp, &ub) != 0) return;
    int top = 0, left = 0, bottom = 0, right = 0;
    SDL_GetWindowBordersSize(win, &top, &left, &bottom, &right);
    const int avail_w = ub.w - left - right, avail_h = ub.h - top - bottom;
    int h = avail_h * 9 / 10, w = h * 4 / 3;
    if (w > avail_w * 9 / 10) { w = avail_w * 9 / 10; h = w * 3 / 4; }
    if (w < 320 || h < 240) return;
    SDL_SetWindowSize(win, w, h);
    SDL_SetWindowPosition(win, ub.x + left + (avail_w - w) / 2, ub.y + top + (avail_h - h) / 2);
}

// Borderless fullscreen on the window's display; the picture keeps its 4:3 shape inside it.
static void toggle_fullscreen(SDL_Window* win) {
    if (!win) return;
    const bool on = (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN_DESKTOP;
    SDL_SetWindowFullscreen(win, on ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
}

// The window's events. False once the user has asked to quit. F11 switches fullscreen.
static bool pump_events() {
    SDL_Event e;
    bool running = true;
    while (SDL_PollEvent(&e)) {
        input_map_event(e);
        if (e.type == SDL_MOUSEMOTION) {
            g_mouse_dx += (float)e.motion.xrel;
            g_mouse_dy += (float)e.motion.yrel;
        } else if (e.type == SDL_MOUSEWHEEL) {
            g_wheel += e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.y : e.wheel.y;
        }
        if (e.type == SDL_QUIT) running = false;
        // A device controls.txt binds is the file's alone.
        else if (e.type == SDL_CONTROLLERDEVICEADDED && !g_ctrl && !input_map_binds_index(e.cdevice.which))
            g_ctrl = SDL_GameControllerOpen(e.cdevice.which);
        else if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_ESCAPE) running = false;
        else if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.scancode == SDL_SCANCODE_F11)
            toggle_fullscreen(SDL_GetWindowFromID(e.key.windowID));
    }
    return running;
}

// GCN_PRESENT_DUMP=<dir>: the finished image as the window gets it -- letterboxed, scaled by the output filter --
// which the frame dumps (taken from the EFB, before that) never show. The frame is drawn into a target of the
// window's size and blitted to the window from there, so a hidden window is captured too. GCN_PRESENT_SIZE=WxH draws
// at that size instead of the window's, to see a filter at a display size the window does not have.
// GCN_PRESENT_DUMP_EVERY=N (default --dump-every, else every frame) and GCN_DUMP_RANGE=a-b pick the frames, counted
// as the frame dumps count them.
// GCN_PRESENT_LOG=1: every two seconds, the intervals between buffer swaps -- mean, the shortest and longest, and how
// many ran longer than one and a half fields -- for comparing vsync modes.
namespace present_tap {
const char* g_dir = nullptr;
int g_every = 1, g_lo = -1, g_hi = -1, g_fixed_w = 0, g_fixed_h = 0;
GLuint g_fbo, g_tex;
int g_w, g_h;
bool g_log;
bool g_log_each;
std::vector<double> g_intervals;
std::chrono::steady_clock::time_point g_last;

void init() {
    g_dir = getenv("GCN_PRESENT_DUMP");
    g_log = getenv("GCN_PRESENT_LOG") != nullptr;
    g_log_each = g_log && atoi(getenv("GCN_PRESENT_LOG")) >= 2;
    if (!g_dir) return;
    plat_make_dirs(g_dir);
    if (const char* e = getenv("GCN_PRESENT_DUMP_EVERY")) g_every = atoi(e);
    else if (gx::g_dump_every > 0) g_every = gx::g_dump_every;
    if (g_every < 1) g_every = 1;
    if (const char* r = getenv("GCN_DUMP_RANGE")) {
        g_lo = atoi(r);
        const char* dash = strchr(r, '-');
        g_hi = dash ? atoi(dash + 1) : g_lo;
    }
    if (const char* sz = getenv("GCN_PRESENT_SIZE")) sscanf(sz, "%dx%d", &g_fixed_w, &g_fixed_h);
}

// The size the renderer is to draw the finished frame at, and where: the capture target when capturing.
void target(int& w, int& h) {
    if (!g_dir) return;
    if (g_fixed_w > 0 && g_fixed_h > 0) { w = g_fixed_w; h = g_fixed_h; }
    if (!g_fbo || w != g_w || h != g_h) {
        if (!g_fbo) { glGenFramebuffers(1, &g_fbo); glGenTextures(1, &g_tex); }
        glBindTexture(GL_TEXTURE_2D, g_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_tex, 0);
        g_w = w;
        g_h = h;
    }
    gx::render_set_output_fbo(g_fbo);
}

// After a presented frame: write it if it is one to keep, and put it on the window.
void presented(int win_w, int win_h) {
    if (!g_dir || !g_fbo) return;
    const int n = (int)gx::present_count();
    if (n % g_every == 0 && (g_lo < 0 || (n >= g_lo && n <= g_hi))) {
        std::vector<uint8_t> px((size_t)g_w * g_h * 4), rows((size_t)g_w * g_h * 4);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadPixels(0, 0, g_w, g_h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        for (int y = 0; y < g_h; y++) {
            memcpy(&rows[(size_t)y * g_w * 4], &px[(size_t)(g_h - 1 - y) * g_w * 4], (size_t)g_w * 4);
            for (int x = 0; x < g_w; x++) rows[((size_t)y * g_w + x) * 4 + 3] = 255;
        }
        char path[512];
        snprintf(path, sizeof(path), "%s/present_%05d.png", g_dir, n);
        write_png(path, rows.data(), g_w, g_h);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glBlitFramebuffer(0, 0, g_w, g_h, 0, 0, win_w, win_h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
}

void swapped() {
    if (!g_log) return;
    const auto now = std::chrono::steady_clock::now();
    if (g_last.time_since_epoch().count()) g_intervals.push_back(std::chrono::duration<double, std::milli>(now - g_last).count());
    g_last = now;
    if (g_log_each) {
        static const auto origin = now;
        fprintf(stderr, "[swap] at=%.3f\n", std::chrono::duration<double, std::milli>(now - origin).count());
    }
    double total = 0.0;
    for (double d : g_intervals) total += d;
    if (total < 2000.0) return;
    const double field = 1000.0 / 59.94;
    double lo = 1e9, hi = 0.0;
    int late = 0;
    for (double d : g_intervals) {
        lo = std::min(lo, d);
        hi = std::max(hi, d);
        if (d > field * 1.5) late++;
    }
    fprintf(stderr, "[present] %zu swaps, mean %.2f ms, min %.2f, max %.2f, %d over 1.5 fields\n", g_intervals.size(),
            total / g_intervals.size(), lo, hi, late);
    g_intervals.clear();
}
}  // namespace present_tap

// ---------------------------------------------------------------------------
int main(int argc, char** argv) {
    // The game resetting the console starts it again in a fresh process, as a power cycle
    // would -- except in a replay, which would only replay itself from the start again.
    static char** s_argv = argv;
    set_reset_handler([](uint32_t, uint32_t) {
        if (input_replay_active()) return;
        plat_relaunch(s_argv);
    });
    // Default: the image the build was configured with, else the first image in ./rom
    std::string iso_default = GCN_DEFAULT_ISO;
    if (!plat_readable(iso_default.c_str())) iso_default = plat_find_file("rom", ".iso");
    if (iso_default.empty()) iso_default = plat_find_file("rom", ".ciso");
    const char* iso = iso_default.c_str();
    bool headless = false, hidden = false, input_log = true, first_person = false, fast = false, vr = false;
    bool fullscreen = false;
    std::string input_log_dir, replay_dir;
    // --record=<file>[ --record-size=WxH]: a movie of the window with the game's audio (record.h).
    const char* record_to = nullptr;
    int record_w = 2560, record_h = 1440;
    const char* controls = "controls.txt";
    bool test_ffb = false;
    // --telemetry[=host:port]: the game's motion to a motion platform (telemetry.h).
    const char* telemetry_to = getenv("GCN_TELEMETRY");
    int scale = 0;   // 0: not on the command line (the game's choice, else 2)
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--log-all")) for (auto& e : g_log_enabled) e = true;
        else if (!strncmp(argv[i], "--log=", 6)) {
            if (!log_enable_list(argv[i] + 6)) { fprintf(stderr, "--log: unknown category in %s (cpu,os,hw,dvd,gx,vi,si,exi,dsp,ai,thr)\n", argv[i] + 6); return 1; }
        }
        else if (!strcmp(argv[i], "--eye")) g_eye_mode = true;
        else if (!strcmp(argv[i], "--vr")) vr = true;
        else if (!strcmp(argv[i], "--list-controls")) return input_map_probe();
        else if (!strcmp(argv[i], "--test-ffb")) test_ffb = true;
        else if (!strncmp(argv[i], "--controls=", 11)) controls = argv[i] + 11;
        else if (!strcmp(argv[i], "--telemetry")) telemetry_to = "";
        else if (!strncmp(argv[i], "--telemetry=", 12)) telemetry_to = argv[i] + 12;
        else if (!strcmp(argv[i], "--first-person")) first_person = true;
        else if (!strcmp(argv[i], "--no-input-log")) input_log = false;
        else if (!strncmp(argv[i], "--input-log=", 12)) input_log_dir = argv[i] + 12;
        else if (!strncmp(argv[i], "--replay=", 9)) replay_dir = argv[i] + 9;
        else if (!strcmp(argv[i], "--sample")) debug_sampler_start();
        else if (!strcmp(argv[i], "--no-music")) { void audio_mute_music(bool); audio_mute_music(true); }
        else if (!strncmp(argv[i], "--record=", 9)) record_to = argv[i] + 9;
        else if (!strncmp(argv[i], "--record-size=", 14)) sscanf(argv[i] + 14, "%dx%d", &record_w, &record_h);
        else if (!strcmp(argv[i], "--headless")) headless = true;
        else if (!strcmp(argv[i], "--hidden")) hidden = true;
        else if (!strcmp(argv[i], "--fullscreen")) fullscreen = true;
        else if (!strcmp(argv[i], "--fast")) fast = true;
        else if (!strcmp(argv[i], "--cull-swap")) gx::g_cull_swap = true;
        else if (!strncmp(argv[i], "--scale=", 8)) scale = atoi(argv[i] + 8);
        else if (!strncmp(argv[i], "--dump-dir=", 11)) gx::g_dump_dir = argv[i] + 11;
        else if (!strncmp(argv[i], "--dump-every=", 13)) gx::g_dump_every = atoi(argv[i] + 13);
        else if (argv[i][0] != '-') iso = argv[i];
    }
    if (test_ffb) return input_map_test_ffb(controls);
    plat_install_crash_handlers(on_interrupt, on_fault);
    if (record_to && !record::start(record_to, record_w, record_h, 60)) return 1;
    if (telemetry_to && !telemetry::configure(telemetry_to)) {
        fprintf(stderr, "--telemetry: could not set up the telemetry socket\n");
        return 1;
    }
#ifndef GCN_OPENXR
    if (vr) {
        fprintf(stderr, "--vr: this build has no OpenXR frontend (GCN_OPENXR is off, or this platform has none).\n");
        return 1;
    }
#endif

    if (!plat_readable(iso)) {
        fprintf(stderr, "No game image found. Put your " GCN_GAME_TITLE " .iso or .ciso in rom/ or pass its path.\n");
        return 1;
    }
    mem_init();
    timing_init();
    if (fast) clock_set_scale(0);  // run as fast as the host allows; the game sees 60 Hz regardless
    input_script_init();

    // Every run records what the guest read from the controller, so that a route to
    // wherever something went wrong can be played back with --replay=<dir>. See
    // input_log.h. --no-input-log turns it off; --input-log=<dir> names the directory.
    // The memory card is snapshotted into the log, and a replay runs on a scratch copy
    // of that snapshot rather than the real card.
    std::string replay_card;
    if (!replay_dir.empty()) {
        if (!input_replay_load(replay_dir, replay_card)) return 1;
        if (!replay_card.empty()) g_memcard_path = replay_card.c_str();
    }
    if (input_log) {
        if (input_log_dir.empty()) {
            char stamp[64];
            time_t now = time(nullptr);
            strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&now));
            input_log_dir = std::string("saves/inputs/") + stamp;
        }
        input_log_start(input_log_dir, replay_card.empty() ? "saves/memcard_a.raw" : replay_card);
    }

    if (headless) {
        uint32_t entry = boot_load(iso);
        threads_start_boot(entry);
        for (;;) {
            PadState p;
            p.connected = true;
            input_script_apply(p);
            pad_set_state(0, p);
            auto b = gx::take_batch(5);  // discard
            (void)b;
        }
    }

#ifdef _WIN32
    SDL_SetMainReady();
#endif
    // Joysticks are read without the window's focus: in --vr the headset has it, and a
    // wheel or pedals have no reason to stop when another window is clicked.
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
#ifdef _WIN32
    // Without this, Windows treats the window as 96 dpi and stretches it by the display's
    // scale: the picture is blurred, and the window is sized for a display it is not on.
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_HAPTIC) != 0) fatal("SDL_Init: %s", SDL_GetError());
    input_map_load(controls);
    // The game's choice of the frontend's options (frontend_config.h); the command line wins where it says.
    desktop::FrontendConfig fcfg;
    const desktop::FrontendConfigHook fhook = desktop::frontend_config_hook();
    if (fhook) fhook(fcfg);
    g_keyboard_defaults = fcfg.keyboard_defaults;
    if (fcfg.fullscreen == 1) fullscreen = true;
    const int fdisplay = fcfg.display >= 0 && fcfg.display < SDL_GetNumVideoDisplays() ? fcfg.display : -1;
    if (scale == 0) scale = fcfg.internal_scale;
    if (scale < 0) {
        // Auto: the smallest scale at which the game's frame (448 rows of a 4:3 picture) is as tall as the display.
        SDL_Rect db;
        scale = SDL_GetDisplayBounds(fdisplay >= 0 ? fdisplay : 0, &db) == 0 ? (db.h + 447) / 448 : 2;
        scale = std::clamp(scale, 1, gx::kMaxInternalScale);
    }
    if (scale == 0) scale = 2;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    const bool gl_debug = getenv("GCN_GL_DEBUG") != nullptr;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG |
                                                  (gl_debug ? SDL_GL_CONTEXT_DEBUG_FLAG : 0));
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    const int wpos = fdisplay >= 0 ? (int)SDL_WINDOWPOS_CENTERED_DISPLAY(fdisplay) : (int)SDL_WINDOWPOS_CENTERED;
    SDL_Window* win = SDL_CreateWindow(GCN_APP_LABEL, wpos, wpos,
                                       1280, 960, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
                                       SDL_WINDOW_HIDDEN);
    if (!win) fatal("SDL_CreateWindow: %s", SDL_GetError());
    fit_window_to_display(win);
    if (fullscreen) SDL_SetWindowFullscreen(win, SDL_WINDOW_FULLSCREEN_DESKTOP);
    if (!hidden) SDL_ShowWindow(win);
    // Ask for the newest core profile first: the renderer needs only GCN_GL_MAJOR.MINOR, but an
    // OpenXR runtime may want more of the context it shares (Meta's wants 4.0), and drivers
    // hand back exactly the version asked for.
    SDL_GLContext ctx = nullptr;
    static const int kTry[][2] = {{4, 6}, {4, 5}, {4, 3}, {4, 1}, {4, 0}};
    for (const auto& v : kTry) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, v[0]);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, v[1]);
        if ((ctx = SDL_GL_CreateContext(win))) break;
    }
    if (!ctx) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, GCN_GL_MAJOR);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, GCN_GL_MINOR);
        ctx = SDL_GL_CreateContext(win);
    }
    static const char* kGLHelp =
        "  The renderer needs an OpenGL " GCN_STR(GCN_GL_MAJOR) "." GCN_STR(GCN_GL_MINOR)
        " core profile. If this host only\n"
        "  offers legacy OpenGL (\"GDI Generic\" 1.1, typical for a VM with no GL driver),\n"
        "  install a GL implementation that provides it -- see docs/dev/graphics.md.";
    if (!ctx) fatal("SDL_GL_CreateContext: %s\n%s", SDL_GetError(), kGLHelp);
    // Vsync as the game chose: off unless asked. Adaptive falls back to plain vsync where the driver has none.
    int swap = fcfg.swap_interval < -1 ? -1 : (fcfg.swap_interval > 1 ? 1 : fcfg.swap_interval);
    if (SDL_GL_SetSwapInterval(swap) != 0 && swap == -1) {
        swap = 1;
        SDL_GL_SetSwapInterval(swap);
    }
    // A legacy driver still "loads": it resolves the GL 1.1 exports and leaves every
    // 2.0+ entry point null, so check the version before handing off to the renderer.
    int glver = gl_load_with(SDL_GL_GetProcAddress);
    if (glver < GCN_GL_VERSION_MIN) {
        fatal("OpenGL %d.%d is too old (got \"%s\" / \"%s\")\n%s",
              glver / 10, glver % 10, glGetString(GL_VERSION) ? (const char*)glGetString(GL_VERSION) : "?",
              glGetString(GL_RENDERER) ? (const char*)glGetString(GL_RENDERER) : "?", kGLHelp);
    }
    LOG(LOG_GX, "GL: %s / %s", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    if (gl_debug) gl_debug_enable(SDL_GL_GetProcAddress);
    // Beside the memory card: both are state this machine accumulates for this game.
    plat_make_dirs("saves");
    gx::render_set_shader_cache("saves/shaders.bin");
#ifdef GCN_OPENXR
    // --vr: the headset takes over from here, the window staying up as a mirror.
    if (vr) {
        const int rc = xr_desktop_main({win, pump_events, merge_desktop_pad}, iso);
        record::finish();
        input_log_end();
        input_map_shutdown();
        threads_request_quit();
        plat_exit_now(rc);
    }
#endif
    gx::render_set_output_filter(fcfg.output_filter);
    gx::render_set_max_anisotropy(fcfg.anisotropy);
    gx::render_init(scale);
    if (fhook) {
        static const char* kFilters[] = {"bilinear", "area", "sharp"};
        fprintf(stderr, "[frontend] scale %d, %s, display %d, vsync %s, output %s, anisotropy %g, keyboard map %s\n", scale,
                fullscreen ? "fullscreen" : "windowed", fdisplay, swap == 0 ? "off" : (swap == 1 ? "on" : "adaptive"),
                kFilters[fcfg.output_filter >= 0 && fcfg.output_filter <= 2 ? fcfg.output_filter : 0], fcfg.anisotropy,
                g_keyboard_defaults ? "on" : "off");
    }
    if (g_eye_mode) eye_init();
    if (first_person) gx::render_set_first_person(true);
    if (gx::g_dump_dir) plat_make_dirs(gx::g_dump_dir);
    present_tap::init();

    audio_open();

    // GCN_REDRAW_PAIRS=1, with GCN_REDRAW: the redraw also moves draws paired across frames
    // (gx::render_set_redraw_pairs). The front end keeps what the pairing needs from the start.
    const bool redraw_pairs = !g_eye_mode && getenv("GCN_REDRAW") && atoi(getenv("GCN_REDRAW")) &&
                              getenv("GCN_REDRAW_PAIRS") && atoi(getenv("GCN_REDRAW_PAIRS"));
    if (redraw_pairs) gx::set_collect_pairs(true);
    uint32_t entry = boot_load(iso);
    threads_start_boot(entry);

    bool running = true;
    uint32_t frames = 0;
    const float theater_stereo_m = getenv("GCN_THEATER_STEREO") ? (float)atof(getenv("GCN_THEATER_STEREO")) : 0.0f;
    // GCN_REDRAW=1: display-rate redraw (gx::render_redraw). Every display refresh gets a frame: the
    // game's last one drawn again through a camera interpolated from the frame before it to its own,
    // `t` of the way through the game's frame interval since it came. With vsync on the display
    // paces it; with vsync off, GCN_REDRAW_HZ (default 120) does. The flat view only: not with
    // --eye or GCN_THEATER_STEREO. The game's frames are still drawn, dumped and copied as before.
    const int redraw_mode = (g_eye_mode || theater_stereo_m > 0.0f || !getenv("GCN_REDRAW")) ? 0 : atoi(getenv("GCN_REDRAW"));
    const double redraw_hz = getenv("GCN_REDRAW_HZ") ? atof(getenv("GCN_REDRAW_HZ")) : 120.0;
    if (redraw_mode) {
        gx::render_set_redraw(true);
        if (redraw_pairs) {
            gx::render_set_redraw_pairs(true);
            fprintf(stderr, "[redraw] pairs on: paired draws are moved between their poses\n");
        }
        fprintf(stderr, "[redraw] display-rate redraw on: interpolated camera, %s\n",
                swap != 0 ? "paced by vsync" : (std::to_string(redraw_hz) + " Hz without vsync").c_str());
    }
    // GCN_REDRAW_T=0.5[,1,...]: for analysis, each game frame is redrawn at exactly these points of
    // its interval, with no pacing, so the redraws (GCN_REDRAW_DUMP) do not depend on the clock.
    std::vector<float> redraw_fixed_t;
    if (redraw_mode && getenv("GCN_REDRAW_T")) {
        for (const char* s = getenv("GCN_REDRAW_T"); *s;) {
            char* end = nullptr;
            const float v = strtof(s, &end);
            if (end == s) break;
            redraw_fixed_t.push_back(v);
            s = *end == ',' ? end + 1 : end;
        }
    }
    std::unique_ptr<gx::Batch> redraw_last;
    auto redraw_arrival = std::chrono::steady_clock::now(), redraw_next = redraw_arrival;
    bool redraw_game_frame = false;
    auto t0 = std::chrono::steady_clock::now();
    while (running) {
        running = pump_events();
        update_pad();
        int dw, dh;
        SDL_GL_GetDrawableSize(win, &dw, &dh);
        const int win_w = dw, win_h = dh;
        present_tap::target(dw, dh);
        gx::render_set_window_size(dw, dh);
        if (redraw_mode && !redraw_fixed_t.empty()) {
            auto b = gx::take_batch(4);
            if (!b) continue;
            if (!gx::render_execute(*b)) continue;
            for (float t : redraw_fixed_t) {
                float view[16];
                gx::render_redraw_camera(t, view);
                if (!gx::render_redraw(*b, view)) break;
            }
            present_tap::presented(win_w, win_h);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            SDL_GL_SwapWindow(win);
            present_tap::swapped();
            continue;
        }
        if (redraw_mode) {
            using clk = std::chrono::steady_clock;
            const double period_ms = redraw_hz > 1.0 ? 1000.0 / redraw_hz : 1000.0 / 120.0;
            // Once there is a frame to redraw, the loop polls rather than sleeps: a sleep is only as
            // fine as the system timer, and Windows 11 keeps a hidden or occluded window's timer at
            // its coarse default whatever the process asks for, which made the slots late.
            auto b = gx::take_batch(redraw_last ? 0 : 4);
            // The camera is timed from when the frame was ready, not from when this loop took it:
            // a swap can hold the loop for a few milliseconds (more when the GPU has clocked
            // down), and the frame would seem to arrive that much later, unevenly.
            const auto ready = b && b->ready_ns
                ? clk::time_point(std::chrono::duration_cast<clk::duration>(std::chrono::nanoseconds(b->ready_ns)))
                : clk::now();
            if (b && gx::render_execute(*b)) {
                redraw_last = std::move(b);
                redraw_arrival = ready;
                redraw_game_frame = true;
            }
            if (!redraw_last) continue;
            if (swap == 0 && clk::now() < redraw_next) {
                // Paced here: poll for the game's next frame until the slot.
                std::this_thread::yield();
                continue;
            }
            const auto now = clk::now();
            const float t = (float)(std::chrono::duration<double, std::milli>(now - redraw_arrival).count() / (1000.0 / 59.94));
            float view[16];
            gx::render_redraw_camera(t, view);
            // A frame it cannot redraw is shown as the game drew it (render_execute put it on the
            // output already), once.
            const bool game_frame = redraw_game_frame;
            redraw_game_frame = false;
            if (!gx::render_redraw(*redraw_last, view) && !game_frame) {
                SDL_Delay(1);
                continue;
            }
            static const bool pace_log = getenv("GCN_REDRAW_LOG") != nullptr;
            if (pace_log)
                fprintf(stderr, "[redraw-pace] t=%.3f game_frame=%d late=%.3f\n", t, (int)game_frame,
                        std::chrono::duration<double, std::milli>(now - redraw_next).count());
            present_tap::presented(win_w, win_h);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            if (record::active()) {
                int rw, rh;
                SDL_GL_GetDrawableSize(win, &rw, &rh);
                record::frame(0, rw, rh);
            }
            SDL_GL_SwapWindow(win);
            present_tap::swapped();
            if (swap == 0) {
                const auto step = std::chrono::duration_cast<clk::duration>(std::chrono::duration<double, std::milli>(period_ms));
                redraw_next += step;
                if (redraw_next < now) redraw_next = now + step;
            }
            frames++;
            const double secs = std::chrono::duration<double>(clk::now() - t0).count();
            if (secs >= 2.0) {
                char title[128];
                snprintf(title, sizeof(title), GCN_APP_LABEL " - %.1f fps", frames / secs);
                SDL_SetWindowTitle(win, title);
                frames = 0;
                t0 = clk::now();
            }
            continue;
        }
        auto b = gx::take_batch(4);
        if (!b) continue;
        // GCN_STEREOLOG=1: what the game's stereo hook (vr_game.h) would have a headset
        // show, whenever the answer changes, numbered as the frame dumps are.
        static const bool stereolog = getenv("GCN_STEREOLOG") != nullptr;
        if (stereolog && vr::game_hooks().wants_stereo) {
            static int last = -1;
            const int want = vr::game_hooks().wants_stereo(*b) ? 1 : 0;
            if (want != last) {
                last = want;
                fprintf(stderr, "[stereo] frame %u: %s\n", gx::present_count(), want ? "stereo" : "theater");
            }
        }
        bool presented;
        if (g_eye_mode) {
            float P[16], V[16], H[16];
            eye_matrices(P, V, H);
            gx::render_set_vr_eye(P, V, H);
            presented = gx::render_execute_eye(*b, g_eye_fbo, kEyeW, kEyeH, true);
            static uint32_t eye_frames = 0;
            eye_frames++;
            if (gx::g_dump_dir && gx::g_dump_every && eye_frames % gx::g_dump_every == 0) eye_dump(eye_frames);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, g_eye_fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            glBlitFramebuffer(0, 0, kEyeW, kEyeH, 0, 0, dw, dh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        } else if (theater_stereo_m > 0.0f &&
                   (!vr::game_hooks().wants_panel_pair || vr::game_hooks().wants_panel_pair(*b))) {
            // GCN_THEATER_STEREO=<metres>: the flat frame as the stereo pair a headset
            // would hang on its panel, the eyes that far apart; the window shows the right
            // eye's, and the frame dumps come in pairs (_l, _r). The panel is the headset
            // frontend's, 3.2 m wide (kQuadW there), in the game's units. A frame the game
            // wants flat (wants_panel_pair) is drawn flat, as the headset does.
            static const float u = [] {
                VrConfig d;
                if (vr::game_hooks().config_defaults) vr::game_hooks().config_defaults(d);
                gx::render_set_panel_band(d.panel_band);
                return d.units_per_metre;
            }();
            presented = gx::render_execute_stereo_pair(*b, 0, 0, theater_stereo_m * u, 3.2f * u);
        } else {
            presented = gx::render_execute(*b);
        }
        if (presented) {
            present_tap::presented(win_w, win_h);
            // macOS (GL on Metal) only presents correctly with the window framebuffer bound.
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            if (record::active()) {
                int rw, rh;
                SDL_GL_GetDrawableSize(win, &rw, &rh);
                record::frame(0, rw, rh);
            }
            SDL_GL_SwapWindow(win);
            present_tap::swapped();
            frames++;
            auto now = std::chrono::steady_clock::now();
            double secs = std::chrono::duration<double>(now - t0).count();
            if (secs >= 2.0) {
                char title[128];
                snprintf(title, sizeof(title), GCN_APP_LABEL " - %.1f fps", frames / secs);
                SDL_SetWindowTitle(win, title);
                frames = 0;
                t0 = now;
            }
        }
    }
    record::finish();
    input_log_end();
    input_map_shutdown();
    threads_request_quit();
    plat_exit_now(0);
}
