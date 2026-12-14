// The game's hook on the frontend's options: see frontend_config.h. The frontend side is in main.cpp.
#include "frontend_config.h"
#include <atomic>

namespace desktop {
namespace {
std::atomic<FrontendConfigHook> g_hook{nullptr};
}  // namespace

void set_frontend_config_hook(FrontendConfigHook hook) { g_hook = hook; }
FrontendConfigHook frontend_config_hook() { return g_hook; }

}  // namespace desktop
