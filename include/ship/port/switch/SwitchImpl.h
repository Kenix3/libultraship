#pragma once

#ifdef __SWITCH__
#include <cstdint>
#include <string>

namespace Ship {
// SYSTEM_DEFAULT leaves the clocks alone (HOS / sys-clk decide); the others pin the CPU clock.
enum SwitchProfiles { MAXIMUM, HIGH, BOOST, STOCK, POWERSAVINGM1, POWERSAVINGM2, POWERSAVINGM3, SYSTEM_DEFAULT };

enum SwitchPhase { PreInitPhase, PostInitPhase };

static const char* const SWITCH_CPU_PROFILES[] = {
    "Maximum Performance", "High Performance",   "Boost Performance",  "Stock Performance",
    "Powersaving Mode 1",  "Powersaving Mode 2", "Powersaving Mode 3", "System Default (don't change)",
};

// CVar holding the selected SwitchProfiles value
#define CVAR_SWITCH_PERF_MODE "gEnhancements.SwitchPerfMode"

class Switch {
  public:
    static void Init(SwitchPhase phase);
    static void Exit();
    static void ImGuiProcessEvent(bool wantsTextInput);
    static bool IsRunning();
    static void GetDisplaySize(int* width, int* height);
    // Bit i set: player slot i has a controller (slot 0 includes the handheld Joy-Cons)
    static uint32_t GetConnectedPadSlots();
    static void ApplyOverclock();
    static void ThrowMissingOTR(const std::string& otrPath);
    // Moves the calling thread off the main core (all threads start on core 0 under libnx)
    // and optionally raises its priority. Used for the audio thread.
    static void PinCurrentThreadToCore(int core, bool raisePriority);
    // True if addr is inside a mapped executable image (stand-in for dladdr)
    static bool IsModuleAddress(uintptr_t addr);
    static void PrintErrorMessageToScreen(const char* str, ...);
};
} // namespace Ship
#endif
